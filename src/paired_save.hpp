#pragma once

#include "protected_originals.hpp"
#include "save_targets.hpp"
#include "session_files.hpp"
#include "workspace_document.hpp"

#include <QHash>
#include <QString>
#include <QStringList>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace motrack
{

struct ArchiveGroup;

enum class SaveDestinationConflict : std::uint8_t
{
    Busy,
    PendingRecovery
};

/// Structured adapter failure so desktop callers can provide translated recovery/retry guidance.
class SaveDestinationError final : public ProjectError
{
  public:
    explicit SaveDestinationError(SaveDestinationConflict conflict);
    [[nodiscard]] SaveDestinationConflict conflict() const noexcept
    {
        return m_Conflict;
    }

  private:
    SaveDestinationConflict m_Conflict;
};

enum class PairedSaveStatus : std::uint8_t
{
    Saved,
    Cancelled,
    Failed,
    RecoveryRequired,
    RecoveryNotNeeded // The journal is absent under the lock; no output was changed.
};

enum class PairedSaveProgress : std::uint8_t
{
    StandardPrepared,
    NativePrepared,
    RecoveryRecorded,
    StandardSaved,
    NativeSaved
};

struct PairedSaveResult
{
    PairedSaveStatus status = PairedSaveStatus::Failed;
    QString standardPath;
    QString nativePath;
    QString recoveryPath;
    QString observedRecoveryPath;                    // Journal path observed under the lock, retained even after successful cleanup.
    std::shared_ptr<const QString> recoveryIdentity; // Process-local filesystem slot identity; never serialized.
    QString transactionId;                           // Persistent UUID identifies this journal instance, independent of its reusable path.
    QString diagnostic;
    /// Set when an output was refused because it is, or could be, the original of a damaged project that is open.
    /// Nothing is replaced, unless the file became protected after the first output was. A recovery record stays.
    std::optional<DestinationCheck> refusal;
    QString refusedPath;
    /// Set when a target is not as the session knows it (SaveExpectation). Then neither file was replaced, and this save
    /// left no recovery record. It lists every such target, so one answer of the user can cover both.
    std::vector<TargetConflict> conflicts = {};
    /// The files of the record that was found: of an earlier save that stopped this one, or of a recovery. Empty if it
    /// could not be read, and for the record that this save itself left.
    QStringList recorded = {};
    /// Set when the project, or a member of the group, is damaged (`hasDamage`). Nothing is written, and no record is read.
    bool damaged = false;
    bool standardCurrent = false;
    bool nativeCurrent = false;
    // Process-local order shared with native writes, assigned before releasing the journal lock; never persisted.
    std::uint64_t observation = 0;
    // Resolved original-reference bindings from this write's snapshot, for successful live-session adoption.
    // Runtime-only: never serialized in the recovery record or used to reconstruct a recovered snapshot.
    QHash<QString, QString> mediaLocations = {};
};

/// The two files that a pair at `standardPath` consists of, with links to folders resolved.
[[nodiscard]] std::array<QString, 2> pairedPaths(const QString& standardPath);

/// The user agreed to finish an interrupted save, and then to replace its files with a pair at `standardPath`.
struct RecoveryConsent
{
    std::shared_ptr<SaveTargets> targets = {};
    QString standardPath = {};
};

/// Worker-only progress observer; it must not access widgets or mutate the supplied document.
using PairedSaveObserver = std::function<void(PairedSaveProgress)>;

/// Prepare one audited standard file and its same-stem native companion, then commit standard first.
/// A partial commit retains recovery data; never reports the whole pair saved. Does not update a live session.
/// `expectation`: the files that the session knows are compared before any work and directly before each replacement,
/// both before the first one. If one changed before the first replacement, nothing is replaced (`conflicts`). A change
/// after it leaves an interrupted save, as for any other failure. The writer records what it wrote in the expectation.
[[nodiscard]] PairedSaveResult writePairedDocuments(const QString& standardPath,
                                                    const WorkspaceDocument& document,
                                                    const QString& mediaProjectPath,
                                                    const std::atomic_bool* cancelled = nullptr,
                                                    const PairedSaveObserver& observer = {},
                                                    const SaveExpectation& expectation = {});
/// Prepare all retained group edits as one .trz and one same-stem version-6 native snapshot.
/// Uses the same locks, observations and recovery journal as standalone paired saving.
/// Does not update live group/session checkpoints; recovery uses recoverPairedDocuments.
/// The caller retains an immutable worker snapshot throughout this synchronous call.
[[nodiscard]] PairedSaveResult writePairedArchiveGroup(const QString& standardPath,
                                                       const ArchiveGroup& group,
                                                       const std::atomic_bool* cancelled = nullptr,
                                                       const PairedSaveObserver& observer = {},
                                                       const SaveExpectation& expectation = {});
/// Write a prepared/rebased native snapshot under the same destination lock as paired saving.
/// Refuses pending recovery. Replacement and the returned observation are ordered under that lock.
/// The worker-only observer receives NativeSaved after replacement, before stamping/releasing the lock.
/// It must not access widgets or mutate the snapshot; no live session is changed by this adapter.
/// Observer exceptions after replacement are ignored so the committed result still reaches its session.
/// `expectation`: a file that the session knows is compared under the lock and again directly before its replacement. If
/// it changed, the result is not saved and holds the conflict.
NativeSaveResult writeNativeDocument(const QString& path,
                                     const WorkspaceDocument& document,
                                     const std::atomic_bool* cancelled = nullptr,
                                     const PairedSaveObserver& observer = {},
                                     const SaveExpectation& expectation = {});
/// Atomically store a group under the same destination lock, refusing pending paired recovery.
/// The result carries an ordered observation, with no per-document media-location changes.
NativeSaveResult writeNativeArchiveGroup(const QString& path,
                                         const ArchiveGroup& group,
                                         const std::atomic_bool* cancelled = nullptr,
                                         const PairedSaveObserver& observer = {},
                                         const SaveExpectation& expectation = {});

/// Why writing only the Tracker file ended. Everything but Saved means that nothing was replaced.
enum class TrackerSaveStatus : std::uint8_t
{
    Saved,
    Cancelled,
    Failed,   ///< For another reason, as for a full drive or an edit that Tracker files cannot hold: `diagnostic`.
    Conflict, ///< The file is not as the session left it, or nobody was asked about it: `conflicts`.
    Original, ///< This file was opened in this session, also if it is closed now. MoTrack never changes it.
    /// Nobody can say that this is not such a file.
    PossiblyOriginal,
    SessionFile,    ///< A project of this session saves to this file, or did.
    Protected,      ///< It is, or could be, the original of a damaged project that is open: `refusal`.
    Damaged,        ///< The project, or a member of the group, has lost data (`hasDamage`).
    Busy,           ///< Another save is writing to files with this name.
    PendingRecovery ///< An interrupted paired save must be finished first.
};

struct TrackerSaveResult
{
    TrackerSaveStatus status = TrackerSaveStatus::Failed;
    QString path;                               ///< The file itself, with links resolved. Empty if that failed.
    QString diagnostic;                         ///< Not translated. Empty if it was saved.
    std::vector<TargetConflict> conflicts = {}; ///< Pass it as consent if the user agrees to replace what was found.
    std::optional<DestinationCheck> refusal = {};
    /// After it was saved: the `.motrack` file with the same name beside it, if there is one. It was not read or changed.
    /// It can be the project's own file, hold other work, or be newer.
    QString nativeBeside;
};

struct TrackerSaveOptions
{
    std::vector<TargetConflict> consent = {}; ///< As in SaveExpectation.
    /// The user has just chosen the name in a file dialog, which has asked about a file that is there. Without it, a file
    /// that the session did not write is a conflict.
    bool nameChosen = false;
};

/// Writes only the Tracker file, with the bytes that the pair would have, and replaces it in one step. There is no native
/// companion and no recovery record. A document is written as .trk, and one from an archive as .trz. It changes no session,
/// and `files` only remembers what was written.
/// Worker only. `files` is asked before any work and again directly before the replacement. `cancelled` counts until then.
/// The observer gets StandardPrepared and, directly after the replacement, StandardSaved. Then no file can begin to open
/// (SessionFiles::replacing), so it must not wait for that, and not for protectOriginal either.
[[nodiscard]] TrackerSaveResult writeTrackerFile(const QString& path,
                                                 const WorkspaceDocument& document,
                                                 const QString& mediaProjectPath,
                                                 SessionFiles& files,
                                                 const TrackerSaveOptions& options = {},
                                                 const std::atomic_bool* cancelled = nullptr,
                                                 const PairedSaveObserver& observer = {});
/// The same for all members of a group, as one .trz.
[[nodiscard]] TrackerSaveResult writeTrackerFile(const QString& path,
                                                 const ArchiveGroup& group,
                                                 SessionFiles& files,
                                                 const TrackerSaveOptions& options = {},
                                                 const std::atomic_bool* cancelled = nullptr,
                                                 const PairedSaveObserver& observer = {});

/// Export a standalone image archive copy under the same per-stem destination lock as paired saving.
/// Refuses pending journals and file aliases; no session checkpoints or companion files are changed.
/// Implemented by the image-package adapter, which depends on the project library.
void writeTrackerImagePackageCopy(const QString& path,
                                  const WorkspaceDocument& document,
                                  const QString& mediaProjectPath,
                                  const std::atomic_bool* cancelled = nullptr);

/// Export an audited linked MOV archive copy under the same destination lock and recovery rules.
/// Implemented by the media-package adapter; no companion or session save checkpoints are changed.
void writeTrackerMoviePackageCopy(const QString& path,
                                  const WorkspaceDocument& document,
                                  const QString& mediaProjectPath,
                                  const std::atomic_bool* cancelled = nullptr);

/// Whether a file with this name is a project or a Tracker file. Such files with the same base name share one save lock, which other
/// versions of MoTrack know too. Every other file or folder is a copy of media, and has a lock of its own.
[[nodiscard]] bool isProjectFileName(const QString& name);

/// Whether MoTrack uses such a name beside a project or a copy of media, for its lock or its record of temporary files. No file of
/// the student should get it, because it would be in the way, or be deleted as a lock.
[[nodiscard]] bool isSaveHelperName(const QString& name);

/// Invoke a writer synchronously with its canonical physical destination while holding the sibling save lock.
/// Refuses pending recovery records. The callback must finish its write before returning and must not
/// re-enter this destination's save operations; it cannot retain the borrowed path or change session state.
void withSaveDestinationLock(const QString& path, const std::atomic_bool* cancelled, const std::function<void(const QString&)>& write);

/// Only the lock, for work that does not write the file at `path`: it also works while a paired save waits for its recovery,
/// and for a protected file. Throws SaveDestinationError if a save to it is running, and ProjectError if the lock cannot be
/// made, as in a folder where the user may not write.
void withSaveDestinationLockOnly(const QString& path, const std::function<void(const QString&)>& work);

/// The file that exists while a save to `path` has its lock, and also after one was killed. Empty if no save to it is possible.
[[nodiscard]] QString saveDestinationLockPath(const QString& path);

/// Explicitly resume a locally initiated pair. Refuses altered destinations, stages, aliases and escaping paths.
/// Recovery is never implicitly triggered by opening imported project/archive content.
/// When expectedTransaction is supplied, check it while holding the journal lock, before any output changes.
/// A different transaction is returned as RecoveryRequired for explicit reconfirmation; an absent one is RecoveryNotNeeded.
/// An explicitly supplied empty ID means unidentified: observe a valid ID without committing, requiring reconfirmation.
/// Omitting expectedTransaction is an unrestricted explicit adapter recovery. Absence can reconcile either form.
/// `consent`: if this call finishes the interrupted save, the session knows what that put in place, and may replace exactly
/// this now or later. An older version of the file that somebody puts back is a change. That is only for the files that the agreed save
/// replaces.
[[nodiscard]] PairedSaveResult recoverPairedDocuments(const QString& recoveryPath,
                                                      const std::atomic_bool* cancelled = nullptr,
                                                      const PairedSaveObserver& observer = {},
                                                      const std::optional<QString>& expectedTransaction = std::nullopt,
                                                      const RecoveryConsent& consent = {});

} // namespace motrack
