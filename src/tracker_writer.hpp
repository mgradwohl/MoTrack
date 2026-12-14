#pragma once

#include "legacy_project.hpp"

#include <QString>

#include <atomic>
#include <span>

namespace motrack
{
struct WorkspaceDocument;

/// Patch audited media-free track, clip/calibration and unit edits, including creation and deletion with saved-view cleanup.
/// Unsupported edits are refused before output. Native-only relationships are not silently discarded.
/// Requires known source bindings. Unknown XML objects/properties are retained; the baseline stays unchanged.
[[nodiscard]] std::string renderTrackerProject(const LegacyProject& project, const TrackerSource& source);
/// Atomically write validated standard .trk XML. Does not write .trz or mark a native session saved.
void writeTrackerProject(const QString& path, const LegacyProject& project, const TrackerSource& source);
/// Atomically export a standalone document. mediaProjectPath is the absolute current project file path;
/// local image references use its physical parent directory, resolving existing filesystem aliases before rebasing.
/// The source/native snapshot remains unchanged. Audited constant-rate linked movies permit existing mass/mark and clip-range edits
/// after native timestamp indexing; their original timing, calibration and other fields stay unchanged.
/// Archives, filters, movie rename/membership edits and numeric media timing edits are refused.
/// All linked files must be readable. Symbolic-link output files and unsafe generated references are refused.
/// No media is copied and no session save checkpoint is changed.
void writeTrackerDocument(const QString& path, const WorkspaceDocument& document, const QString& mediaProjectPath);
/// Export the selected original archive member, retaining all other members and embedded media.
/// Requires the owned source payload; replacing embedded media or the selected source is refused.
/// Audited image sequences and fully indexed constant-rate MOV files retain the standalone writer's edit limits.
void writeTrackerArchiveDocument(const QString& path, const WorkspaceDocument& document, const std::atomic_bool* cancelled = nullptr);
/// Export all supplied member snapshots in one atomic archive replacement. Every snapshot must
/// retain the same original archive digest and a distinct member; separate native reopenings are allowed.
/// Uses the same edit/media safeguards as the single-member writer. No session checkpoint changes.
/// The caller must supply the complete set of edits to retain against the original archive baseline.
void writeTrackerArchiveDocuments(const QString& path,
                                  std::span<const WorkspaceDocument> documents,
                                  const std::atomic_bool* cancelled = nullptr);

} // namespace motrack
