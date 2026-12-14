#pragma once

#include "save_state.hpp"
#include "track_edits.hpp"
#include "workspace_document.hpp"

#include <QHash>
#include <QString>

#include <array>
#include <memory>
#include <optional>
#include <vector>

namespace motrack
{

/// What a session with this document must not save to.
[[nodiscard]] inline SaveLimits saveLimits(const WorkspaceDocument& document)
{
    return {.protectedSource = document.protectedOriginal != nullptr, .damaged = hasDamage(document)};
}

/// One live document, its undo history and per-output save checkpoints. GUI-thread owned; workers receive copies.
/// The session is the live owner of `document.project`: its history holds the revisions, and nothing but the history's
/// commands, `replace`, `restoreSavedProject` and `updateProject` changes the typed document.
class DocumentSession
{
  public:
    using SaveCheckpoint = SaveState::Checkpoint;

    WorkspaceDocument document;
    TrackEdits history;

    /// Installs a typed document changed outside history, such as `model::adoptMediaExtent`'s result for a completed
    /// index: the document revision advances, the history, its revision and the save heads stay, so the session is not
    /// marked modified.
    void updateProject(model::TrackerDocument next);

    /// Install a successfully prepared document, clearing only this session's old history/save target.
    /// `opened`: the state of the source file, taken before it was read (SaveState::reset).
    void replace(WorkspaceDocument incoming,
                 const QString& source,
                 DocumentSourceKind kind = DocumentSourceKind::Project,
                 std::optional<KnownTarget> opened = std::nullopt);
    [[nodiscard]] const QString& sourcePath() const;
    [[nodiscard]] const std::vector<KnownTarget>& openedFiles() const noexcept; ///< SaveState::openedFiles
    void addOpenedFile(KnownTarget file);                                       ///< SaveState::addOpenedFile
    /// Only a set saves this document from now on (SaveState::saveNowhere). The caller has finished its own saves and
    /// recoveries. With `LacksThis`, there is also nothing to revert to until the set was saved.
    void joinSet(SetContent content);
    [[nodiscard]] const QString& nativeSavePath() const;
    [[nodiscard]] const QString& standardSavePath() const;
    /// First unresolved record; later destinations never discard earlier interrupted saves.
    [[nodiscard]] const QString& recoveryPath() const;
    [[nodiscard]] bool requiresPairedSave() const;
    [[nodiscard]] bool isModified() const;
    [[nodiscard]] SaveCheckpoint saveCheckpoint() const;
    /// Restore only a known saved model. Paired sessions require matching native/Tracker baselines
    /// and no unresolved journal. The owner must first destroy its view and refuse outstanding saves.
    /// Copies before mutation, retains source/output identities and clears this document's history.
    [[nodiscard]] bool restoreSavedProject(bool requireTracker = false);
    [[nodiscard]] bool canRestoreSavedProject(bool requireTracker = false) const;
    /// Failed/replaced/superseded writes leave this session untouched. A current stale write stays dirty.
    [[nodiscard]] SaveOutcome completeSave(const SaveCheckpoint& checkpoint,
                                           const QString& destination,
                                           const NativeSaveResult& result,
                                           const model::TrackerDocument* snapshot = nullptr);
    /// Apply a new paired-write result, marking only outputs confirmed current for this revision.
    [[nodiscard]] SaveOutcome
    completePairedSave(const SaveCheckpoint& checkpoint, const PairedSaveResult& result, const model::TrackerDocument* snapshot = nullptr);
    /// Capture a fresh checkpoint before starting recovery; it identifies the pending transaction.
    /// Recovery may belong to an older snapshot, even after restart. Never marks the live document clean.
    /// Successful recovery clears the pending record but requires a fresh save of the current snapshot.
    [[nodiscard]] SaveOutcome
    completePairedRecovery(const SaveCheckpoint& checkpoint, const QString& requestedRecoveryPath, const PairedSaveResult& result);

    DocumentSession() = default;
    DocumentSession(const DocumentSession&) = delete;
    DocumentSession& operator=(const DocumentSession&) = delete;
    DocumentSession(DocumentSession&&) = delete;
    DocumentSession& operator=(DocumentSession&&) = delete;
    ~DocumentSession() = default;

  private:
    friend class ArchiveGroupSession;
    using SavedProject = std::shared_ptr<const model::TrackerDocument>;
    [[nodiscard]] SavedProject captureSavedProject(const SaveCheckpoint& checkpoint, const model::TrackerDocument* snapshot) const;
    void applySavedProject(const SaveUpdate& update, const SavedProject& snapshot);
    SaveOutcome applySaveUpdate(const SaveUpdate& update, const QHash<QString, QString>& mediaLocations, const SavedProject& snapshot = {});
    SaveState m_SaveState;
    /// The typed values the native and the Tracker output hold, immutable and shared with nothing that edits them.
    std::array<SavedProject, 2> m_SavedProjects{};
};

/// The read-only legacy view of the session's live document, for index-based consumers until B3. The session's
/// history caches it by (runtime identity, document revision); the first one is built where the session is prepared:
/// on the open worker for the workspace (`prepareWorkspaceInput`), on the GUI thread for the standalone editor, whose
/// `MainWindow::applyProject` replaces its session there. Owner thread only; the returned view is immutable.
[[nodiscard]] std::shared_ptr<const LegacyProject> legacyView(const DocumentSession& session);

} // namespace motrack
