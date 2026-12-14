#pragma once

#include "native_replacement.hpp"
#include "native_set_input.hpp"
#include "save_state.hpp"
#include "stored_media.hpp"
#include "workspace_session.hpp"

#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace motrack
{

struct OpenedSet
{
    QUuid set;
    std::vector<WorkspaceSession::OpenedSource> sources;
};

/// What would be lost if a set were closed now. The window asks once about all of it.
struct SetChanges
{
    std::vector<QUuid> documents; ///< Experiments with edits that are not saved, also hidden ones.
    bool membership = false;      ///< A source was added or removed since the last save, or a member of a group.
    /// The last save is in doubt: the drive could not confirm it, or nobody can say what is in the file now.
    bool unconfirmed = false;
    /// What these answers are about. After another edit, also one that is undone, the changes are no longer equal.
    std::uint64_t membershipRevision = 0;
    std::vector<std::pair<QUuid, std::uint64_t>> revisions;

    [[nodiscard]] bool any() const noexcept
    {
        return !documents.empty() || membership || unconfirmed;
    }
    bool operator==(const SetChanges&) const = default;
};

/// One experiment of a captured source.
struct SetExperiment
{
    QUuid document;
    QUuid id; ///< In the file.
    std::shared_ptr<const StoredDocumentMedia> stored;
};

struct SetSourceSnapshot
{
    QUuid source;
    QUuid groupId; ///< In the file. Nil for a standalone document.
    /// A group keeps the IDs that it has in the session here.
    std::variant<WorkspaceDocumentSnapshot, ArchiveGroupSession::SaveRequest> snapshot;
    std::vector<SetExperiment> experiments; ///< For a group in the order of its snapshot.
};

/// Everything that one file gets, as it was at one moment.
struct SetSnapshot
{
    std::vector<SetSourceSnapshot> sources; ///< In the order that the format needs.
    EnvelopeView view;
};

/// For `writeNativeSet` (native_set_save.hpp).
struct SetSaveRequest
{
    WorkspaceOperation operation;
    SetSnapshot content;
    SaveState::Checkpoint checkpoint; ///< With the membership as its revision. The sources have their own ones.
    std::vector<TargetConflict> consent;
    bool nameChosen = false;
    /// Sources that the new file will not have, with the user's consent. Then it must be no file of the session.
    std::vector<StoppedSource> leftOut;
    KnownTarget opened; ///< The file that the set was opened from. With `leftOut`, only this one has those sources.
    std::shared_ptr<SessionFiles> files;
    std::shared_ptr<SaveClaim> claim;  ///< On the file that the save writes, from the writer until `completeSave`.
    std::weak_ptr<const void> session; ///< Ends with the session, and the unsaved changes with it.
};

/// For `writeNativeSetCopy`. Its result says nothing about any project.
struct SetCopyRequest
{
    WorkspaceOperation operation;
    SetSnapshot content;
    std::shared_ptr<SessionFiles> files;
    std::vector<TargetConflict> consent;
    bool nameChosen = false;
    std::weak_ptr<const void> session;
};

struct SetSaveOptions
{
    /// The conflict of the save that this one repeats, after the user agreed to replace that file (NativeSaveReport).
    std::vector<TargetConflict> consent = {};
    bool nameChosen = false; ///< The user has just chosen the name in a file dialog.
    /// The user was warned that the new file will not have these sources (StoppedSource::id), and chose another file. It
    /// counts only if these are exactly the ones of `blockingSave`. Not for copies.
    std::vector<QUuid> leaveOut = {};
};

/// A save of a set would lose sources that could not be read.
class UnreadableSourcesError : public ProjectError
{
  public:
    explicit UnreadableSourcesError(std::vector<StoppedSource> sources);
    [[nodiscard]] const std::vector<StoppedSource>& sources() const noexcept
    {
        return m_Sources;
    }

  private:
    std::vector<StoppedSource> m_Sources;
};

/// Keeps a damaged file protected as long as a project of the session uses it. Shared with the worker that protects it.
class DamagedFile
{
  public:
    void protect(std::shared_ptr<const ProtectedOriginal> original);

  private:
    std::mutex m_Mutex;
    std::shared_ptr<const ProtectedOriginal> m_Original;
};

/// For `protectDamagedFile`.
struct ProtectionRequest
{
    StoredMediaDamage damage;
    NativeContents contents;         ///< What the damaged version held when it was opened or saved.
    std::weak_ptr<DamagedFile> file; ///< Ends when the last project that uses the file is closed.
};

enum class ProtectionAnswer : std::uint8_t
{
    Protected,
    Changed, ///< It is another file by now, so it is not protected. The window says that the file changed.
    Closed   ///< Nobody needs it any more, or it was cancelled.
};

/// Protects the damaged file until its projects are closed. Run it on the save worker, so that the next save finds the
/// protection, and so that it does not wait for a save that does. It reads the archives of the file, and never its media. If
/// the system cannot read them now, the file is protected by what is known about it.
[[nodiscard]] ProtectionAnswer protectDamagedFile(const ProtectionRequest& request, const std::atomic_bool* cancelled = nullptr);

/// The sets of a workspace session (docs/workspace-sessions.md, "Several experiments in one .motrack"). **A set is the
/// sources of one version-8 file, which are always saved together.** Each source keeps its own records and histories, as
/// any other one. The set has the target, the save ID, the membership and its revision. It is up to date only if all of its
/// sources are. Owner thread only, and nothing here asks the file system. Unknown IDs throw ProjectError.
class WorkspaceSets
{
  public:
    /// `WorkspaceSession` makes the only one.
    explicit WorkspaceSets(WorkspaceSession& session) noexcept : m_Session(session)
    {}

    /// Takes over all sources of a file, or throws and takes none. Its tabs get the stored order. If no shown experiment
    /// could be opened, the first other one is shown.
    [[nodiscard]] OpenedSet adopt(PreparedSet& incoming, WorkspaceActivation activation = WorkspaceActivation::SelectNew);

    [[nodiscard]] std::vector<QUuid> sets() const;
    /// The set of a source, or nothing if it has a file of its own.
    [[nodiscard]] std::optional<QUuid> setOf(QUuid source) const;
    /// In the order of the file, and then the added ones.
    [[nodiscard]] std::vector<QUuid> sources(QUuid set) const;
    /// The file that the set was opened from.
    [[nodiscard]] const QString& sourcePath(QUuid set) const;
    /// Where it saves to. Empty if its file is damaged, until it was saved to another one.
    [[nodiscard]] const QString& savePath(QUuid set) const;
    /// The save ID of the file that the set was opened from or last saved to. It can show that the file changed, but never
    /// that two files are the same.
    [[nodiscard]] QUuid saveId(QUuid set) const;
    /// The sources that could not be opened. They are only in the file that the set was opened from. Once the set was saved
    /// without unreadable ones, they are no part of it any more.
    [[nodiscard]] const std::vector<StoppedSource>& stopped(QUuid set) const;

    /// Moves an open source with its histories into the set. Its own file stays as it is, and the source does not save there
    /// any more. False if it cannot join now: a save or recovery of it is pending or an interrupted save is unfinished, it
    /// is in a set already, or the set is full.
    [[nodiscard]] bool add(QUuid set, QUuid source);
    /// Removes a source with all of its experiments from the set and closes it. The file changes only with the next save.
    /// All views must be hidden and destroyed. False if there is one, if the source has changes and `discard` does not
    /// confirm that, if it is the last one of the set, or while something other than a save of the set uses it.
    [[nodiscard]] bool remove(QUuid source, WorkspaceDiscard discard = WorkspaceDiscard::RejectModified);

    [[nodiscard]] bool isModified(QUuid set) const;
    [[nodiscard]] SetChanges changes(QUuid set) const;
    /// Whether hiding this document leaves its set without a view. That is when the window asks about `changes`. Hiding
    /// removes nothing from the set.
    [[nodiscard]] bool isLastView(QUuid document) const;
    /// Closes the set. All views must be hidden and destroyed. False if there is one, while a save is pending, or if there
    /// are changes other than `agreed`, which the user wants to lose. So an edit after the question is never lost.
    [[nodiscard]] bool release(QUuid set, const std::optional<SetChanges>& agreed = {});

    /// Empty if the set can be saved. Otherwise, at least one source could only not be read: it is not damaged, so opening the
    /// file again can give it back, and a save would lose it. Only a save under a new name is possible, with
    /// `SetSaveOptions::leaveOut`. These are all sources that the new file would not have, also damaged ones. Only this
    /// function decides it.
    [[nodiscard]] std::vector<StoppedSource> blockingSave(QUuid set) const;
    /// Captures all sources of the set, also hidden ones. It counts as one of the two pending operations of the session, and
    /// returns nothing if there are two. Throws UnreadableSourcesError as `blockingSave` says. Every request needs
    /// `completeSave`.
    [[nodiscard]] std::optional<SetSaveRequest> beginSave(QUuid set, SetSaveOptions options = {});
    /// Takes over what a save did. `destination` is the path as the user named it. Only what the file surely has now is
    /// marked as saved: not an edit, an added or a removed source since `beginSave`. The answer:
    /// - Saved: the set has no changes any more, unless an older save is in doubt.
    /// - Stale: the file is replaced and is the set's file now, but the set still has changes, or the drive could not confirm
    ///   the save (`NativeSaveOutcome::SavedNotConfirmed`).
    /// - Failed: the set keeps its file and its changes. If the report says that the file could have been replaced
    ///   (`Unclear`, `SavedNotAsExpected`), it counts as changed until another save is confirmed.
    /// - Superseded: a later save of the set is already complete. Replaced: the set does not exist any more.
    [[nodiscard]] SaveOutcome completeSave(const SetSaveRequest& request, const QString& destination, const NativeSaveReport& report);

    /// **The one function for damage that was found after the project was opened:** while a frame, a picture or an index was
    /// read (`damage` in their results), or during a save (`NativeSaveReport::damage`, after `completeSave` or
    /// `completeCopy`). From now on, the sets that use the damaged file have no save path, so they can only be saved under
    /// another name. Nothing else changes: marks and results stay, and reading goes on.
    ///
    /// Give the request to `protectDamagedFile`, so that no other project replaces the file either. There is none if the file
    /// is protected already, if no project uses it, or if a save of this session has replaced that version since then.
    [[nodiscard]] std::optional<ProtectionRequest> mediaDamaged(const StoredMediaDamage& damage);

    /// The sources that a copy of everything would miss, because they could not be opened. Then there is no such copy. Only
    /// this function decides it.
    [[nodiscard]] std::vector<StoppedSource> missingForCopy() const;
    /// Captures every open source, in a set or not and also hidden ones, for one new file. **The session does not change,**
    /// whatever the result is: no path, no mark and no membership. Otherwise as `beginSave`.
    [[nodiscard]] std::optional<SetCopyRequest> beginCopy(SetSaveOptions options = {});
    /// The same for one experiment, or for the whole archive group if it is a member of one.
    [[nodiscard]] std::optional<SetCopyRequest> beginCopy(QUuid document, SetSaveOptions options = {});
    /// Ends the operation, after any result. False if it is not pending here.
    [[nodiscard]] bool completeCopy(const SetCopyRequest& request);

  private:
    friend class WorkspaceSession;
    using Source = WorkspaceSession::Source;
    using Entry = WorkspaceSession::Entry;
    struct Set
    {
        QUuid id;
        SaveState state;
        QUuid saveId;
        std::uint64_t membership = 0;
        std::optional<std::uint64_t> savedMembership = 0;
        std::vector<StoppedSource> stopped;
        std::shared_ptr<const ProtectedOriginal> original; ///< Also if its sources are gone.
        struct Damaged
        {
            QString place;
            QUuid saveId;
            std::shared_ptr<DamagedFile> file;
        };
        std::vector<Damaged> damaged;   ///< Files whose damage was found later.
        QUuid selected;                 ///< The document that was last selected.
        std::uint64_t saved = 0;        ///< The observation of the last good save.
        std::uint64_t doubt = 0;        ///< The one of a save in doubt, until a later one is confirmed.
        std::uint64_t newFileDoubt = 0; ///< The same for a save to a new file, while the set still has its old one.
    };

    [[nodiscard]] Set& find(QUuid set);
    [[nodiscard]] const Set& find(QUuid set) const;
    [[nodiscard]] std::vector<const Entry*> entries(QUuid set) const;
    [[nodiscard]] bool isShown(QUuid document) const;
    void erase(QUuid source);
    [[nodiscard]] std::vector<const Source*> sourcesInTabOrder(std::vector<const Source*> sources) const;
    /// `fileId` gives each source and experiment its ID in the file.
    [[nodiscard]] SetSnapshot capture(const std::vector<const Source*>& sources,
                                      const std::optional<QUuid>& selected,
                                      const std::function<QUuid(QUuid wished)>& fileId);
    [[nodiscard]] std::optional<SetCopyRequest>
    beginCopy(std::vector<const Source*> sources, const std::optional<QUuid>& selected, SetSaveOptions options);
    void giveFileIds(QUuid set);
    /// Its file is damaged, so nothing is saved there.
    void saveElsewhere(Set& set);
    [[nodiscard]] bool isPending(const WorkspaceOperation& operation, WorkspaceSession::OperationKind kind) const;
    [[nodiscard]] SaveOutcome
    applySave(Set& set, const SetSaveRequest& request, const QString& destination, const NativeSaveReport& report);
    /// Lets the experiments read their stored media from the new file. With `onlyFromThere`, just those that read it from
    /// the same place before.
    void switchMedia(const SetSaveRequest& request, const CheckedNativeFile& file, const QString& path, bool onlyFromThere);
    /// The session tells which document was selected.
    void selected(QUuid document);

    WorkspaceSession& m_Session;
    std::vector<std::unique_ptr<Set>> m_Sets;
    /// The versions that a finished save of this session wrote.
    std::vector<QUuid> m_Written;
    /// Files with sources that a set was saved without. Nothing may replace them until the session ends.
    std::vector<std::shared_ptr<const ProtectedOriginal>> m_OnlyCopies;
    std::shared_ptr<const void> m_Alive = std::make_shared<const int>(0);
};

} // namespace motrack
