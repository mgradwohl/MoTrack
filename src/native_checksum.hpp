#pragma once

#include "workspace_storage.hpp"

#include <QByteArray>
#include <QJsonObject>

#include <atomic>
#include <cstdint>

namespace motrack::detail
{

/// What the checksum of a native file says about it (docs/native-format.md, "Checksum").
enum class ChecksumResult : std::uint8_t
{
    Matches,     ///< Also for versions 1-6, which have no checksum.
    DoesNotMatch ///< Also when a version-7 file has no valid checksum.
};

struct NativeContents
{
    /// Without its checksum, which says nothing about the project.
    QJsonObject object;
    ChecksumResult checksum = ChecksumResult::DoesNotMatch;
};

/// How many bytes `sealNativeJson` and `sealEnvelopeJson` add.
inline constexpr qint64 NATIVE_CHECKSUM_BYTES = 78;

/// Adds the checksum to the JSON object of a version-7 file. It covers these exact bytes and the archive they are
/// stored with, if any. The limit of the JSON's size applies to the result. Throws ProjectError, also when cancelled.
[[nodiscard]] QByteArray sealNativeJson(const QByteArray& json, const TrackerArchive* archive, const std::atomic_bool* cancelled = nullptr);

/// Parses the JSON of a native file and checks its checksum. Everything that reads a native file parses it with this,
/// and gives the result to the decoder. It works on the exact bytes, so it does not depend on how Qt reads or writes
/// them. Throws ProjectError for text nested too deeply, for a checksum in a file of version 1-6, for a second
/// checksum that differs, and when cancelled. A cancelled check has no result.
[[nodiscard]] NativeContents parseNativeStorage(const WorkspaceStorage& storage, const std::atomic_bool* cancelled = nullptr);

/// The same as `sealNativeJson` for the envelope of a version-8 file. The archives need no argument, because the
/// envelope has their digests.
[[nodiscard]] QByteArray sealEnvelopeJson(const QByteArray& json, const std::atomic_bool* cancelled = nullptr);

/// Checks the checksum of a version-8 file. `json` has the file's exact bytes, and `object` was parsed from them. Removes
/// the checksum from `object`. Throws ProjectError for a second checksum that differs, and when cancelled.
[[nodiscard]] ChecksumResult takeEnvelopeChecksum(const QByteArray& json, QJsonObject& object, const std::atomic_bool* cancelled = nullptr);

} // namespace motrack::detail
