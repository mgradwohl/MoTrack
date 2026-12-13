#pragma once

#include "archive_group.hpp"
#include "document_session.hpp"

#include <QHash>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace motrack
{

enum class ArchiveGroupSource : std::uint8_t
{
    Native,
    Tracker
};

/// Owner-thread records for one archive, independent of visible tabs. Closing a view does not remove a record.
/// Workers receive owned snapshots; only the owner thread applies completion actions.
class ArchiveGroupSession
{
  public:
    struct MemberCheckpoint
    {
        QUuid id;
        DocumentSession::SaveCheckpoint session;
    };
    struct SaveCheckpoint
    {
        SaveState::Checkpoint group;
        std::vector<MemberCheckpoint> members;
    };
    struct SaveRequest
    {
        ArchiveGroup snapshot;
        SaveCheckpoint checkpoint;
    };

    /// Install a prepared on-disk baseline. Tracker groups require .trz or .zip, native groups .motrack.
    /// A .zip baseline has no standard save target (SaveState::reset); its first paired save chooses a .trz.
    /// This is for freshly loaded input, not transferring edited live sessions (use promote/append).
    /// Invalid input leaves the current group untouched.
    /// `opened`: the state of the source file, taken before it was read (SaveState::reset).
    void replace(ArchiveGroup incoming,
                 const QString& path,
                 ArchiveGroupSource source = ArchiveGroupSource::Native,
                 std::optional<KnownTarget> opened = std::nullopt);
    /// Transfer an idle standalone archive session, preserving history and member runtime identity.
    /// The caller must finish/cancel standalone jobs before transfer and route future saves through this group.
    /// Pending recovery is refused. On failure, incoming retains ownership; on success it becomes null.
    [[nodiscard]] QUuid promote(std::unique_ptr<DocumentSession>& incoming);
    /// Adopt another member from this exact archive owner. It remains retained after its view closes.
    [[nodiscard]] QUuid append(std::unique_ptr<DocumentSession>& incoming);
    /// Explicitly install a newly prepared version of the same member; invalidate membership save points.
    void replaceMember(QUuid id, WorkspaceDocument incoming);

    /// Only a set saves this group from now on (DocumentSession::joinSet).
    void joinSet(SetContent content);

    [[nodiscard]] const QUuid& groupId() const noexcept
    {
        return m_Id;
    }
    [[nodiscard]] std::vector<QUuid> memberIds() const;
    [[nodiscard]] const WorkspaceDocument& document(QUuid id) const;
    /// The member's live typed document, edited only through its history. Do not reset history or mutate
    /// source/member bindings.
    [[nodiscard]] model::TrackerDocument& project(QUuid id);
    [[nodiscard]] TrackEdits& history(QUuid id);
    /// Installs a member's typed document changed outside history (DocumentSession::updateProject).
    void updateProject(QUuid id, model::TrackerDocument next);
    /// Restore one retained member without replacing the group, other histories or output identities.
    /// The caller must destroy its view and refuse all outstanding source writes first.
    [[nodiscard]] bool restoreSavedMember(QUuid id);
    [[nodiscard]] bool canRestoreSavedMember(QUuid id) const;
    [[nodiscard]] bool isModified() const;
    /// Whether the members themselves are others than in the last native save, without their edits.
    [[nodiscard]] bool hasUnsavedMembership() const;
    [[nodiscard]] bool requiresPairedSave() const;
    [[nodiscard]] const QString& sourcePath() const;
    [[nodiscard]] const std::vector<KnownTarget>& openedFiles() const noexcept; ///< SaveState::openedFiles
    [[nodiscard]] const QString& nativeSavePath() const;
    [[nodiscard]] const QString& standardSavePath() const;
    [[nodiscard]] const QString& recoveryPath() const;
    [[nodiscard]] SaveCheckpoint saveCheckpoint() const;
    /// Capture membership, all member revisions and frozen values in one owner-thread operation.
    [[nodiscard]] SaveRequest prepareSave() const;
    [[nodiscard]] SaveOutcome completeSave(const SaveCheckpoint& checkpoint,
                                           const QString& destination,
                                           const NativeSaveResult& result,
                                           const ArchiveGroup* snapshot = nullptr);
    [[nodiscard]] SaveOutcome
    completePairedSave(const SaveCheckpoint& checkpoint, const PairedSaveResult& result, const ArchiveGroup* snapshot = nullptr);
    [[nodiscard]] SaveOutcome completePairedRecovery(const SaveCheckpoint& checkpoint, const QString& path, const PairedSaveResult& result);

    ArchiveGroupSession() = default;
    ArchiveGroupSession(const ArchiveGroupSession&) = delete;
    ArchiveGroupSession& operator=(const ArchiveGroupSession&) = delete;
    ArchiveGroupSession(ArchiveGroupSession&&) = delete;
    ArchiveGroupSession& operator=(ArchiveGroupSession&&) = delete;
    ~ArchiveGroupSession() = default;

  private:
    friend class WorkspaceSession; // Registry media-index completion may update derived metadata, never source ownership.
    friend std::shared_ptr<const LegacyProject> legacyView(const ArchiveGroupSession& group, QUuid member);
    struct Member
    {
        QUuid id;
        std::string member;
        std::unique_ptr<DocumentSession> session;
    };
    [[nodiscard]] const Member& findMember(QUuid id) const;
    [[nodiscard]] Member& findMember(QUuid id);
    using SavedProjects = QHash<QUuid, std::shared_ptr<const model::TrackerDocument>>;
    [[nodiscard]] SavedProjects captureSavedProjects(const SaveCheckpoint& checkpoint, const ArchiveGroup* snapshot) const;
    SaveOutcome applyUpdate(const SaveCheckpoint& checkpoint, const SaveUpdate& update, const SavedProjects& snapshots = {});

    QUuid m_Id;
    std::shared_ptr<const TrackerArchive> m_Archive;
    std::vector<Member> m_Members;
    SaveState m_SaveState;
    std::uint64_t m_MembershipRevision = 0;
    std::array<std::optional<std::uint64_t>, 2> m_SavedMembership{};
    bool m_InheritedPairedSaving = false;
};

/// The read-only legacy view of one member's live document (see `legacyView(const DocumentSession&)`).
[[nodiscard]] std::shared_ptr<const LegacyProject> legacyView(const ArchiveGroupSession& group, QUuid member);

} // namespace motrack
