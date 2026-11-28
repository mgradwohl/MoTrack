#include "document_session.hpp"

#include "model/commands.hpp"

#include <algorithm>
#include <utility>

namespace motrack
{

void DocumentSession::replace(WorkspaceDocument incoming, const QString& source, DocumentSourceKind kind)
{
    SaveState state;
    state.reset(source, kind);
    const auto baseline = std::make_shared<const model::TrackerDocument>(incoming.project);
    // The history installs the typed document, so that both revisions advance and no cached view survives. It either
    // installs the document or throws before anything changed; the rest only moves.
    history.replace(document.project, std::move(incoming.project));
    incoming.project.swap(document.project);
    document = std::move(incoming);
    m_SaveState = std::move(state);
    m_SavedProjects.fill(baseline);
    // The first legacy view is built here, on the thread that prepares the session (the open worker).
    static_cast<void>(history.view(document.project));
}

void DocumentSession::updateProject(model::TrackerDocument next)
{
    history.update(document.project, std::move(next));
}

std::shared_ptr<const LegacyProject> legacyView(const DocumentSession& session)
{
    return session.history.view(session.document.project);
}

const QString& DocumentSession::sourcePath() const
{
    return m_SaveState.sourcePath();
}

const QString& DocumentSession::nativeSavePath() const
{
    return m_SaveState.nativeSavePath();
}

const QString& DocumentSession::standardSavePath() const
{
    return m_SaveState.standardSavePath();
}

const QString& DocumentSession::recoveryPath() const
{
    return m_SaveState.recoveryPath();
}

bool DocumentSession::requiresPairedSave() const
{
    return m_SaveState.requiresPairedSave();
}

bool DocumentSession::isModified() const
{
    return history.isModified() || (requiresPairedSave() && (history.isModified(SaveTarget::Tracker) || !recoveryPath().isEmpty()));
}

DocumentSession::SaveCheckpoint DocumentSession::saveCheckpoint() const
{
    return m_SaveState.saveCheckpoint(history.revision());
}

DocumentSession::SavedProject DocumentSession::captureSavedProject(const SaveCheckpoint& checkpoint,
                                                                   const model::TrackerDocument* snapshot) const
{
    if (checkpoint.identity != saveCheckpoint().identity)
        return {};
    // Legacy callers may omit the snapshot only when its model still equals the live revision.
    if (!snapshot)
    {
        if (checkpoint.revision != history.revision())
            return {};
        snapshot = &document.project;
    }
    return std::make_shared<const model::TrackerDocument>(*snapshot);
}

void DocumentSession::applySavedProject(const SaveUpdate& update, const SavedProject& snapshot)
{
    const auto apply = [&](std::size_t index, bool accepted, SaveChange change)
    {
        if (accepted)
            m_SavedProjects[index] = snapshot;
        else if (change == SaveChange::Invalidated)
            m_SavedProjects[index].reset();
    };
    apply(0, update.nativeSnapshotAccepted, update.native);
    apply(1, update.trackerSnapshotAccepted, update.tracker);
}

bool DocumentSession::canRestoreSavedProject(bool requireTracker) const
{
    if (!recoveryPath().isEmpty() || !m_SavedProjects[0])
        return false;
    const bool matching = m_SavedProjects[1] && *m_SavedProjects[0] == *m_SavedProjects[1];
    return !(requireTracker || requiresPairedSave()) || matching;
}

bool DocumentSession::restoreSavedProject(bool requireTracker)
{
    if (!canRestoreSavedProject(requireTracker))
        return false;
    const bool matching = m_SavedProjects[1] && *m_SavedProjects[0] == *m_SavedProjects[1];
    auto restored = *m_SavedProjects[0]; // Allocate before changing any live model/history.
    // Indexing can discover the full movie after opening an older saved clip. That derived extent
    // belongs to the retained media, not the edits being discarded; keep the saved clip selection.
    const auto& live = document.project.media();
    if (const auto knownFrames = live.sourceFrameCount; document.movie && knownFrames && restored.media().references == live.references)
    {
        const auto extent = std::max(restored.media().sourceFrameCount.value_or(0), *knownFrames);
        restored = model::adoptMediaExtent(std::move(restored), extent);
    }
    // Like ordinary undo, reverting cannot recycle identities allocated by discarded edits: the assignment keeps the
    // counter's high-water mark, clears the history and advances both revisions.
    history.assign(document.project, std::move(restored));
    if (!matching)
        history.invalidateSaved(SaveTarget::Tracker);
    return true;
}

SaveOutcome
DocumentSession::applySaveUpdate(const SaveUpdate& update, const QHash<QString, QString>& mediaLocations, const SavedProject& snapshot)
{
    if (update.adoptMediaLocations)
        document.mediaLocations = mediaLocations;
    const auto apply = [this](SaveChange change, SaveTarget target)
    {
        if (change == SaveChange::Saved)
            history.markSaved(target);
        else if (change == SaveChange::Invalidated)
            history.invalidateSaved(target);
    };
    apply(update.native, SaveTarget::Native);
    apply(update.tracker, SaveTarget::Tracker);
    applySavedProject(update, snapshot);
    return update.outcome;
}

SaveOutcome DocumentSession::completeSave(const SaveCheckpoint& checkpoint,
                                          const QString& destination,
                                          const NativeSaveResult& result,
                                          const model::TrackerDocument* snapshot)
{
    SavedProject saved;
    if (result.saved)
        saved = captureSavedProject(checkpoint, snapshot);
    return applySaveUpdate(m_SaveState.completeSave(checkpoint, history.revision(), destination, result), result.mediaLocations, saved);
}

SaveOutcome DocumentSession::completePairedSave(const SaveCheckpoint& checkpoint,
                                                const PairedSaveResult& result,
                                                const model::TrackerDocument* snapshot)
{
    SavedProject saved;
    if (result.nativeCurrent || result.standardCurrent)
        saved = captureSavedProject(checkpoint, snapshot);
    return applySaveUpdate(m_SaveState.completePairedSave(checkpoint, history.revision(), result), result.mediaLocations, saved);
}

SaveOutcome DocumentSession::completePairedRecovery(const SaveCheckpoint& checkpoint,
                                                    const QString& requestedRecoveryPath,
                                                    const PairedSaveResult& result)
{
    return applySaveUpdate(m_SaveState.completePairedRecovery(checkpoint, requestedRecoveryPath, result), result.mediaLocations);
}

} // namespace motrack
