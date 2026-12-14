#include "document_session.hpp"

#include "legacy_view.hpp"
#include "model/commands.hpp"

#include <algorithm>
#include <utility>

namespace motrack
{
namespace
{

/// Whether two saved baselines hold the same saved state: their sources, associations and legacy views are equal.
/// The baselines are the snapshots this session's saves captured (or the opened document), never file contents, so the
/// comparison is the same whichever native version the session's files have. Native version 7 stores the whole typed
/// state, but the Tracker output of a pair stores only what the legacy view shows, so typed equality would compare
/// state one of the two files cannot hold: the countdown low-water mark, and the baseline nodes that retained frames
/// keep. It would refuse Revert between two saves that wrote the same content (for example after placing axes and
/// undoing, or after removing a mark and marking the frame again), where it is offered today. The comparison therefore
/// stays as it was (B2.5 revisited it); the derived graph is never compared.
bool sameSavedState(const std::shared_ptr<const model::TrackerDocument>& first, const std::shared_ptr<const model::TrackerDocument>& second)
{
    if (!first || !second)
    {
        return false;
    }
    if (first == second || *first == *second)
    {
        return true;
    }
    const auto& a = first->baseline();
    const auto& b = second->baseline();
    const bool sameBaseline = a == b || (a && b && a->bytes() == b->bytes());
    return sameBaseline && first->associations() == second->associations() && legacyProject(*first) == legacyProject(*second);
}

} // namespace

void DocumentSession::replace(WorkspaceDocument incoming, const QString& source, DocumentSourceKind kind, std::optional<KnownTarget> opened)
{
    SaveState state;
    state.reset(source, kind, saveLimits(incoming), std::move(opened));
    const auto baseline = std::make_shared<const model::TrackerDocument>(incoming.project);
    // The history installs the typed document, so that both revisions advance and no cached view survives. Everything
    // that allocates (the save state, the baseline, the installed value) has run or throws before the session changes;
    // what follows only swaps and moves. Those moves do not throw with libc++ or libstdc++; MSVC's STL can allocate when
    // it moves a hash table, and a failure there would leave the new project with the previous document's other fields.
    history.replace(document.project, std::move(incoming.project));
    incoming.project.swap(document.project);
    document = std::move(incoming);
    m_SaveState = std::move(state);
    m_SavedProjects.fill(baseline);
    // The first legacy view is built here, on the thread that prepares the session: the open worker for the workspace,
    // the GUI thread for the standalone editor. If building it fails, the session is replaced and the view is built on
    // the next request.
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

const std::vector<KnownTarget>& DocumentSession::openedFiles() const noexcept
{
    return m_SaveState.openedFiles();
}

void DocumentSession::addOpenedFile(KnownTarget file)
{
    m_SaveState.addOpenedFile(std::move(file));
}

void DocumentSession::joinSet(SetContent content)
{
    m_SaveState.saveNowhere();
    if (content == SetContent::LacksThis)
    {
        history.invalidateSaved(SaveTarget::Native);
        m_SavedProjects.fill({});
    }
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
    const bool matching = sameSavedState(m_SavedProjects[0], m_SavedProjects[1]);
    return !(requireTracker || requiresPairedSave()) || matching;
}

bool DocumentSession::restoreSavedProject(bool requireTracker)
{
    if (!canRestoreSavedProject(requireTracker))
        return false;
    const bool matching = sameSavedState(m_SavedProjects[0], m_SavedProjects[1]);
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
