#pragma once

#include "archive_group.hpp"
#include "native_checksum.hpp"

#include <QJsonObject>
#include <QUuid>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace motrack::detail
{

/// Decodes the members of one group in their order, for every envelope that holds groups. Everything throws ProjectError.
class ArchiveGroupDecoder
{
  public:
    /// `count` members will follow. An archive cannot have more members than projects.
    ArchiveGroupDecoder(const QUuid& id,
                        std::shared_ptr<const TrackerArchive> archive,
                        std::size_t count,
                        ChecksumResult checksum,
                        const std::atomic_bool* cancelled);
    /// `member` can be in any normalization form. Returns the document, until the next call, or null if it lost too much:
    /// `finish` then reports that for all members together.
    const WorkspaceDocument* add(const QUuid& id, std::string_view member, const QJsonObject& document);
    /// What the members until now have lost, if it was too much.
    [[nodiscard]] const std::vector<MissingData>& lost() const noexcept
    {
        return m_Refused;
    }
    /// Checks the whole group. Throws MissingDataError if a member lost too much.
    [[nodiscard]] ArchiveGroup finish();

  private:
    ArchiveGroup m_Group;
    std::vector<MissingData> m_Refused;
    ChecksumResult m_Checksum;
    const std::atomic_bool* m_Cancelled;
};

/// Decode group metadata of version 6 (version-5 bodies) or 7 (version-7 bodies) against one already-extracted
/// immutable source owner. A higher version is refused with a message naming a newer MoTrack.
/// Shared by the dedicated group reader and complete workspace input dispatch.
[[nodiscard]] ArchiveGroup decodeArchiveGroup(const QJsonObject& input,
                                              std::shared_ptr<const TrackerArchive> archive,
                                              ChecksumResult checksum,
                                              const std::atomic_bool* cancelled);

/// The same for a group: one damaged member protects the file, through every member.
void protectDamagedOriginal(ArchiveGroup& group, const QString& path, const WorkspaceStorage& storage, const std::atomic_bool* cancelled);

} // namespace motrack::detail
