#include "native_checksum.hpp"

#include "legacy_project.hpp"
#include "native_document.hpp"
#include "tracker_archive.hpp"

#include <QByteArrayView>
#include <QCryptographicHash>

#include <algorithm>
#include <optional>
#include <utility>

namespace motrack::detail
{
namespace
{

// A sealed file starts with PREFIX, the digest and SUFFIX. These replace the first character of the JSON object, "{".
constexpr QByteArrayView PREFIX(R"({"checksum":")");
constexpr QByteArrayView SUFFIX("\",");
constexpr qsizetype DIGEST_SIZE = 64;
constexpr qsizetype START_SIZE = PREFIX.size() + DIGEST_SIZE + SUFFIX.size();
static_assert(START_SIZE - 1 == NATIVE_CHECKSUM_BYTES);
constexpr qsizetype BLOCK_BYTES = qsizetype{1024} * 1024;

/// The digest of the JSON object whose bytes after its "{" are `rest`. The text before the object has a fixed start
/// and one of two forms of fixed length, so two different pairs of an archive and an object never give the same input.
QByteArray checksum(QByteArrayView rest, const TrackerArchive* archive, const std::atomic_bool* cancelled)
{
    QCryptographicHash digest(QCryptographicHash::Sha256);
    digest.addData(QByteArrayView("MoTrack native checksum 1\n"));
    digest.addData(archive != nullptr ? archive->sourceDigest().toHex() : QByteArray("none"));
    digest.addData(QByteArrayView("\n{"));
    for (qsizetype at = 0; at < rest.size(); at += BLOCK_BYTES)
    {
        if (cancelled != nullptr && cancelled->load())
        {
            throw ProjectError("The check of the project's checksum was canceled.");
        }
        digest.addData(rest.sliced(at, std::min(BLOCK_BYTES, rest.size() - at)));
    }
    return digest.result().toHex();
}

/// The checksum at the start of a sealed file, in exactly the form that `sealNativeJson` writes.
std::optional<QByteArrayView> storedChecksum(QByteArrayView json)
{
    if (json.size() <= START_SIZE || !json.startsWith(PREFIX) || json.sliced(START_SIZE - SUFFIX.size(), SUFFIX.size()) != SUFFIX)
    {
        return std::nullopt;
    }
    const auto digest = json.sliced(PREFIX.size(), DIGEST_SIZE);
    const bool valid = std::ranges::all_of(
        digest, [](char character) { return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f'); });
    return valid ? std::optional(digest) : std::nullopt;
}

} // namespace

QByteArray sealNativeJson(const QByteArray& json, const TrackerArchive* archive, const std::atomic_bool* cancelled)
{
    // An object with at least one member, so that a comma can follow the checksum.
    if (json.size() <= 2 || !json.startsWith("{\"") || json.size() > MAX_WORKSPACE_JSON_BYTES - NATIVE_CHECKSUM_BYTES)
    {
        throw ProjectError("This project cannot be saved: its data is too large or is not a native document.");
    }
    const auto rest = QByteArrayView(json).sliced(1);
    const auto digest = checksum(rest, archive, cancelled);
    QByteArray result;
    result.reserve(json.size() + NATIVE_CHECKSUM_BYTES);
    result.append(PREFIX).append(digest).append(SUFFIX).append(rest);
    return result;
}

NativeContents parseNativeStorage(const WorkspaceStorage& storage, const std::atomic_bool* cancelled)
{
    NativeContents result{.object = parseWorkspaceJson(storage.json), .checksum = ChecksumResult::Matches};
    auto& object = result.object;
    const auto version = object.value("version").toInt();
    if (version > NATIVE_DOCUMENT_VERSION)
    {
        // The decoders refuse it, and say that a newer MoTrack saved it, whatever its checksum is.
        object.remove("checksum");
        return result;
    }
    if (version < NATIVE_DOCUMENT_VERSION)
    {
        // Damage could otherwise turn a version-7 file into an older one, which would be read without a check.
        if (object.contains("checksum"))
        {
            throw ProjectError("Invalid MoTrack project: only version 7 has a checksum.");
        }
        return result;
    }
    const QByteArrayView json(storage.json);
    const auto stored = storedChecksum(json);
    if (stored)
    {
        // Qt keeps one value of a repeated key, which need not be the first.
        if (object.value("checksum").toString() != QString::fromLatin1(*stored))
        {
            throw ProjectError("Invalid MoTrack project: the document has two checksums.");
        }
        result.checksum = checksum(json.sliced(START_SIZE), storage.archive.get(), cancelled) == *stored ? ChecksumResult::Matches
                                                                                                         : ChecksumResult::DoesNotMatch;
    }
    else
    {
        result.checksum = ChecksumResult::DoesNotMatch;
    }
    object.remove("checksum");
    return result;
}

} // namespace motrack::detail
