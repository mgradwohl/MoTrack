#pragma once

#include "archive_group.hpp"
#include "native_checksum.hpp"

#include <QJsonObject>

namespace motrack::detail
{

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
