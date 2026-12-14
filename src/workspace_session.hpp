#pragma once

#include "archive_group_session.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace motrack
{

enum class WorkspaceActivation : std::uint8_t
{
    SelectNew,
    KeepCurrent
};

enum class WorkspaceDiscard : std::uint8_t
{
    RejectModified,
    Confirmed
};

enum class WorkspaceJob : std::uint8_t
{
    Frame,
    MediaIndex,
    AutoTrack,
    Playback
};

struct WorkspaceJobToken
{
    QUuid document;
    WorkspaceJob kind = WorkspaceJob::Frame;
    std::shared_ptr<std::atomic_bool> cancelled;
};

struct WorkspaceOperation
{
    QUuid source;
    QUuid id;
    std::shared_ptr<std::atomic_bool> cancelled;
};

struct WorkspaceDocumentSnapshot
{
    WorkspaceDocument document;
    QString mediaProjectPath;
    DocumentSession::SaveCheckpoint checkpoint;
};

struct WorkspaceSaveRequest
{
    WorkspaceOperation operation;
    std::variant<WorkspaceDocumentSnapshot, ArchiveGroupSession::SaveRequest> snapshot;
    /// The conflicts of an earlier refused save that the user agreed to replace (TargetConflict::found).
    std::vector<TargetConflict> consent = {};
    bool nameChosen = false; ///< The user has just chosen the name in a file dialog (SaveExpectation::nameChosen).
};

/// For writing only a Tracker file (writeWorkspaceTracker). It is no WorkspaceSaveRequest, because its result must not
/// complete a save of the project.
struct WorkspaceTrackerRequest
{
    WorkspaceOperation operation;
    std::variant<WorkspaceDocumentSnapshot, ArchiveGroupSession::SaveRequest> snapshot;
    std::shared_ptr<SessionFiles> files; ///< Shared with the session, so that the writer sees what is opened meanwhile.
    TrackerSaveOptions options = {};
};

struct WorkspaceRecoveryRequest
{
    WorkspaceOperation operation;
    std::variant<DocumentSession::SaveCheckpoint, ArchiveGroupSession::SaveCheckpoint> checkpoint;
    QString path;
    QString transaction;
    QString replacing = {}; ///< The Tracker file of the save that the user agreed to after this (RecoveryConsent).
};

class WorkspaceSets;
struct MediaExportRequest;
struct StoredDocumentMedia;

/// Owner-thread document registry, independent of widgets and worker pools. Views borrow records only
/// while their source remains owned; workers receive snapshots/tokens, never pointers to live records.
class WorkspaceSession
{
  public:
    struct OpenedSource
    {
        QUuid source;
        std::vector<QUuid> documents;
    };

    /// For prepareWorkspaceInput, which registers there what it is about to read.
    [[nodiscard]] const std::shared_ptr<SessionFiles>& files() const noexcept
    {
        return m_Files;
    }

    /// The sources that are saved together in one version-8 file. A source in a set belongs to it here too: `isModified` and
    /// `nativeSavePath` are the ones of the set, because its file is only written as a whole. `beginSave` throws for it,
    /// and `releaseSource` refuses it: the functions of the set do that.
    [[nodiscard]] WorkspaceSets& sets() noexcept;
    [[nodiscard]] const WorkspaceSets& sets() const noexcept;
    /// Where the media of this document is, if that is inside a project file. Only a source of a set can have this.
    /// **Then the references are no paths.** The pointer changes when the media must be opened again in another file.
    [[nodiscard]] std::shared_ptr<const StoredDocumentMedia> storedMedia(QUuid document) const;

    /// For **Save the media as a file…** (media_export.hpp). Nothing if the media of this document is not inside a project file.
    /// It captures everything that a worker needs, so the document can change or be closed meanwhile.
    [[nodiscard]] std::optional<MediaExportRequest> mediaExport(QUuid document) const;

    /// A file that was opened but is no source, as a tabset: the Tracker writer does not replace it until this session
    /// ends. WorkspaceContext does this already for a tabset that it opens, with the state that its worker read; then this
    /// changes nothing. Otherwise it only keeps the name, so a file that is moved away is not recognized. Neither function
    /// asks the file system or waits for it, so both are safe on the GUI thread, also for a network drive.
    void addOriginal(const QString& path);
    /// The same with the state of the file from a worker (readSourceTarget), which also finds it under another name.
    void addOriginal(const KnownTarget& file);

    /// Transfer a prepared idle session. All allocations/validation precede ownership transfer.
    /// The media base is the original experiment path (the extracted XML path for an archive member).
    /// Caller must finish old standalone jobs/saves before adoption. Histories and pending journals survive.
    [[nodiscard]] OpenedSource addDocument(std::unique_ptr<DocumentSession>& incoming,
                                           const QString& mediaProjectPath,
                                           WorkspaceActivation activation = WorkspaceActivation::SelectNew);
    [[nodiscard]] OpenedSource addGroup(std::unique_ptr<ArchiveGroupSession>& incoming,
                                        WorkspaceActivation activation = WorkspaceActivation::SelectNew);
    [[nodiscard]] QUuid
    appendMember(QUuid source, std::unique_ptr<DocumentSession>& incoming, WorkspaceActivation activation = WorkspaceActivation::SelectNew);

    [[nodiscard]] const WorkspaceDocument& document(QUuid id) const;
    /// The record's live typed document. Edit only through this record's history; do not reset source/member
    /// bindings or history.
    [[nodiscard]] model::TrackerDocument& project(QUuid id);
    [[nodiscard]] TrackEdits& history(QUuid id);
    /// The read-only legacy view of the record's live document, cached by its owner per document revision.
    [[nodiscard]] std::shared_ptr<const LegacyProject> legacyView(QUuid id) const;
    [[nodiscard]] QUuid sourceId(QUuid document) const;
    [[nodiscard]] std::vector<QUuid> sources() const;
    [[nodiscard]] std::vector<QUuid> sourceDocuments(QUuid source) const;
    [[nodiscard]] bool hasPendingOperations(QUuid source) const;
    /// Restore a hidden experiment from its known saved baseline. Refuses visible views, pending
    /// source writes and unresolved/mismatched paired files; retains every other record and job.
    [[nodiscard]] bool restoreSavedDocument(QUuid document);
    /// Checks saved model/recovery/operation state. A view may still be attached for this preflight;
    /// restoreSavedDocument additionally requires it hidden and destroyed.
    [[nodiscard]] bool canRestoreSavedDocument(QUuid document) const;
    [[nodiscard]] const QString& sourcePath(QUuid source) const;
    [[nodiscard]] QString mediaProjectPath(QUuid document) const;
    /// View identity/revision only; writes still require whole-source beginSave/completeSave routing.
    [[nodiscard]] DocumentSession::SaveCheckpoint documentCheckpoint(QUuid document) const;
    /// Adopt derived media metadata only for the current index job; never clears edit history.
    /// `timeBase` is the stream time base the frame times were quantized to (unknown when not reported).
    [[nodiscard]] bool applyMovieIndex(const WorkspaceJobToken& token,
                                       std::vector<double> frameTimes,
                                       int frameCount,
                                       std::shared_ptr<const MovieTimeline> timeline = {},
                                       FrameTimeBase timeBase = {});
    [[nodiscard]] bool isModified(QUuid source) const;
    [[nodiscard]] bool requiresPairedSave(QUuid source) const;
    [[nodiscard]] const QString& nativeSavePath(QUuid source) const;
    [[nodiscard]] const QString& standardSavePath(QUuid source) const;
    [[nodiscard]] const QString& recoveryPath(QUuid source) const;

    [[nodiscard]] const std::vector<QUuid>& tabs() const noexcept;
    [[nodiscard]] std::optional<QUuid> activeDocument() const noexcept;
    void showDocument(QUuid id);
    /// Hide a view, retaining its record/history/jobs and its contribution to later group saves.
    /// This is not a user-facing discard operation; the UI must separately implement its close policy.
    void hideDocument(QUuid id);
    void moveDocument(QUuid id, std::size_t position);
    /// Requires all views hidden and destroyed, no pending save/recovery, and clean or confirmed discard.
    /// Cancels only this source's jobs. Does not delete any files or pending recovery records.
    [[nodiscard]] bool releaseSource(QUuid id, WorkspaceDiscard discard = WorkspaceDiscard::RejectModified);

    /// Supersedes only the same document/job kind. Selection and tab order never cancel jobs.
    [[nodiscard]] WorkspaceJobToken beginJob(QUuid document, WorkspaceJob kind);
    /// A desktop reader has identified a movie source. Mark its derived media kind before indexing,
    /// so unindexed movies cannot be mistaken for portable image sequences while the worker runs.
    [[nodiscard]] WorkspaceJobToken beginMovieIndex(QUuid document);
    [[nodiscard]] bool accepts(const WorkspaceJobToken& token) const;
    [[nodiscard]] bool finishJob(const WorkspaceJobToken& token);
    void cancelJobs(QUuid document);
    /// Stop tracking/playback for a close decision, retaining in-flight frame/index requests so
    /// a canceled/failed close leaves the visible experiment usable.
    void stopActivity(QUuid document);
    /// Cancels its jobs and all operations that write it, also the save of its set and a copy that has other sources too.
    void cancelSourceWork(QUuid source);

    /// At most two pending save/recovery operations across this workspace; busy returns nullopt
    /// before copying models. Capture only when ready to dispatch. Every request needs a completion,
    /// including failed/cancelled work, so its source cannot be destroyed while a write is outstanding.
    /// `consent`: the `conflicts` of the save that this one repeats, after the user agreed to replace those files.
    [[nodiscard]] std::optional<WorkspaceSaveRequest> beginSave(QUuid document, std::vector<TargetConflict> consent = {});
    /// The same for writing only a Tracker file, as a copy: the project keeps its paths, its changes and its saved state,
    /// whatever the result is. It counts as one of the two pending operations. The session remembers the file, so that
    /// any of its projects can replace it later if nobody else changed it.
    [[nodiscard]] std::optional<WorkspaceTrackerRequest> beginTrackerSave(QUuid document, TrackerSaveOptions options = {});
    /// Ends the operation, after any result. False if it is not pending here, as after the session was replaced: then the
    /// result does not belong to a project that is open.
    [[nodiscard]] bool completeTrackerSave(const WorkspaceTrackerRequest& request);
    [[nodiscard]] std::optional<WorkspaceRecoveryRequest> beginRecovery(QUuid document);
    [[nodiscard]] SaveOutcome completeSave(const WorkspaceSaveRequest& request, const QString& destination, const NativeSaveResult& result);
    [[nodiscard]] SaveOutcome completePairedSave(const WorkspaceSaveRequest& request, const PairedSaveResult& result);
    [[nodiscard]] SaveOutcome completeRecovery(const WorkspaceRecoveryRequest& request, const PairedSaveResult& result);

    /// Optional owner-thread notification. The observer must post/defer work, never mutate the
    /// registry or views synchronously; cancellation may be part of a larger source operation.
    explicit WorkspaceSession(std::function<void(QUuid)> jobsCancelled = {});
    WorkspaceSession(const WorkspaceSession&) = delete;
    WorkspaceSession& operator=(const WorkspaceSession&) = delete;
    WorkspaceSession(WorkspaceSession&&) = delete;
    WorkspaceSession& operator=(WorkspaceSession&&) = delete;
    ~WorkspaceSession();

  private:
    friend class WorkspaceSets;
    struct Source
    {
        QUuid id;
        QUuid set = {};     ///< Nil for a source with a file of its own.
        QUuid groupId = {}; ///< Of a group, in the file of its set. Nil until the first save there.
        std::unique_ptr<DocumentSession> standalone;
        std::unique_ptr<ArchiveGroupSession> group;
        QString mediaProjectPath;
    };
    struct Entry
    {
        QUuid id;
        Source* source = nullptr; // Stable owner node; removed only after its entries and views.
        QUuid member;
        std::array<std::shared_ptr<std::atomic_bool>, 4> jobs{};
        QUuid savedId = {}; ///< In the file of the set. Nil until the first save there.
        std::shared_ptr<const StoredDocumentMedia> stored = {};
    };
    enum class OperationKind : std::uint8_t
    {
        Save,
        Recovery,
        TrackerFile,
        Set, ///< A save of a set. Its `WorkspaceOperation::source` is the set.
        SetCopy
    };
    struct PendingOperation
    {
        WorkspaceOperation token;
        OperationKind kind = OperationKind::Save;
        std::vector<QUuid> copied = {}; ///< Only for SetCopy: its sources.
    };
    [[nodiscard]] bool isBusy() const noexcept;
    [[nodiscard]] Entry& findDocument(QUuid id);
    [[nodiscard]] const Entry& findDocument(QUuid id) const;
    [[nodiscard]] Source& findSource(QUuid id);
    [[nodiscard]] const Source& findSource(QUuid id) const;
    void reserveAddition(std::size_t count);
    void selectAdded(QUuid id, WorkspaceActivation activation);
    [[nodiscard]] Source* operationSource(const WorkspaceOperation& token, OperationKind kind);
    void finishOperation(const WorkspaceOperation& token);
    /// The changes of this source alone, also if it is in a set.
    [[nodiscard]] static bool ownChanges(const Source& source);
    [[nodiscard]] static std::variant<WorkspaceDocumentSnapshot, ArchiveGroupSession::SaveRequest> snapshot(const Source& source);
    /// Tells m_Files where this source saves to now.
    void updateSavePaths(const Source& source);

    std::vector<std::unique_ptr<Source>> m_Sources;
    std::vector<std::unique_ptr<Entry>> m_Documents;
    std::vector<QUuid> m_Tabs;
    std::optional<QUuid> m_Active;
    std::vector<PendingOperation> m_Operations;
    std::shared_ptr<SessionFiles> m_Files = std::make_shared<SessionFiles>();
    std::function<void(QUuid)> m_JobsCancelled;
    std::unique_ptr<WorkspaceSets> m_Sets;
};

/// Synchronous worker adapters. They operate only on owned snapshots and cancellation flags;
/// completion must return to the owner thread even if cancellation arrives after a physical commit.
[[nodiscard]] NativeSaveResult
writeWorkspaceNative(const WorkspaceSaveRequest& request, const QString& path, const PairedSaveObserver& observer = {});
[[nodiscard]] PairedSaveResult
writeWorkspacePair(const WorkspaceSaveRequest& request, const QString& path, const PairedSaveObserver& observer = {});
/// Writes only the Tracker file (writeTrackerFile): .trk for a document, .trz for a document from an archive or a group.
[[nodiscard]] TrackerSaveResult
writeWorkspaceTracker(const WorkspaceTrackerRequest& request, const QString& path, const PairedSaveObserver& observer = {});
[[nodiscard]] PairedSaveResult recoverWorkspacePair(const WorkspaceRecoveryRequest& request, const PairedSaveObserver& observer = {});

} // namespace motrack
