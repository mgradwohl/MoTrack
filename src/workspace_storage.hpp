#pragma once

#include "protected_originals.hpp"

#include <QByteArray>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace motrack
{

class ProjectError;
class TrackerArchive;
inline constexpr qint64 MAX_WORKSPACE_JSON_BYTES = qint64{128} * 1024 * 1024;
/// The most nested objects and arrays, the outermost included. Qt parses and writes JSON recursively: it parses up to
/// 1024 levels and has no limit for writing. Worker threads can have a stack of only 1 MB (Windows) or 512 KB (macOS),
/// so both directions are checked without recursion before Qt sees the data.
inline constexpr int MAX_WORKSPACE_JSON_DEPTH = 128;

struct WorkspaceStorage
{
    QByteArray json;
    std::shared_ptr<const TrackerArchive> archive;
};

/// Parses a JSON object that MoTrack stored, after checking its depth. Empty for text that is not a JSON object; throws
/// ProjectError for text nested too deeply. Every read of a native file or recovery record goes through this.
[[nodiscard]] QJsonObject parseWorkspaceJson(const QByteArray& json);
/// Throws ProjectError when an object is nested too deeply to be written. Call it before turning it into text.
void requireWorkspaceJsonDepth(const QJsonObject& object);
/// The refusal of a native file whose version this build does not know.
[[nodiscard]] ProjectError newerVersionError(int version);
/// The refusal of a native file that requires a feature this build does not have.
[[nodiscard]] ProjectError missingFeatureError(const std::string& feature);
/// Read legacy/plain JSON or a bounded native ZIP with exactly project.json and tracker/source.trz. Any other ZIP is
/// refused. If its project.json says that a newer MoTrack saved it, the refusal says so; nothing else of it is used.
[[nodiscard]] WorkspaceStorage readWorkspaceStorage(const QString& path, const std::atomic_bool* cancelled);
/// Protects a file in which `storage` was found to be damaged, until the last copy of the result is gone. It protects
/// the file first, and then reads it again, so it fails if the file is no longer the one that was read: then the
/// protection would be of another file. This needs no temporary space: an archive is hashed and not extracted again.
/// Throws ProjectError, or DestinationCheckCancelled.
[[nodiscard]] std::shared_ptr<const ProtectedOriginal>
protectWorkspaceStorage(const QString& path, const WorkspaceStorage& storage, const std::atomic_bool* cancelled);
enum class WorkspaceWriteProgress : std::uint8_t
{
    ArchiveChunkWritten,
    ReadyToCommit
};

/// Atomically replace with JSON, or a streamed ZIP retaining the exact owned Tracker archive snapshot.
/// Optional progress runs synchronously on the writing thread and may set cancellation before the next boundary. If it
/// throws, nothing is replaced. `beforeReplacement` runs after everything else, also after the replacement permit was
/// taken, and can stop the replacement by throwing too. Returns what was written, from the bytes themselves and not from reading the file
/// again.
FileContents writeWorkspaceStorage(const QString& path,
                                   const QByteArray& json,
                                   const std::shared_ptr<const TrackerArchive>& archive,
                                   const std::atomic_bool* cancelled = nullptr,
                                   const std::function<void(WorkspaceWriteProgress)>& progress = {},
                                   const std::function<void()>& beforeReplacement = {});

} // namespace motrack
