#pragma once

#include "native_checksum.hpp"
#include "native_container.hpp"

#include <QByteArray>
#include <QByteArrayView>
#include <QJsonObject>
#include <QString>
#include <QUuid>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace motrack
{

// The envelope of a version-8 native file: its `project.json` (docs/native-format.md, "Envelope"). This part does not
// decode the documents, does not read archives or media, and writes no file.

inline constexpr int NATIVE_ENVELOPE_VERSION = 8;
inline constexpr int MAX_ENVELOPE_SOURCES = 256;
/// Standalone documents and members of archive groups together.
inline constexpr int MAX_ENVELOPE_EXPERIMENTS = 4096;
/// The last block of a media file can be shorter.
inline constexpr qint64 MEDIA_BLOCK_BYTES = 262'144;
/// The size of a SHA-256. Digests and block tables are raw bytes here and hexadecimal digits in the file.
inline constexpr qsizetype MEDIA_HASH_BYTES = 32;

/// One embedded Tracker archive, `tracker/<n>.trz`.
struct ArchiveRecord
{
    qint64 size = 0;   ///< In bytes.
    QByteArray sha256; ///< Empty if the file has no valid digest. Then it differs from the digest of every archive.

    bool operator==(const ArchiveRecord&) const = default;
};

enum class MediaDamage : std::uint8_t
{
    None,
    Record,    ///< The digest and the block table do not match, so one of them is wrong. Trust neither alone.
    Entry,     ///< The record is right, but the header or descriptor of `media/<n>` is wrong.
    Unreadable ///< **Not damage.** The record is right, but the system could not read the header or descriptor of
               ///< `media/<n>`. Do not protect the file or call it damaged. Opening it again can succeed.
};

/// One stored media file, `media/<n>`, or one that was left out.
struct MediaRecord
{
    qint64 size = 0;      ///< In bytes.
    QByteArray digest;    ///< The identity of the media, unless `damage` is `Record`. Empty if it is unknown.
    QByteArray blocks;    ///< The SHA-256 of each block, one after the other. Empty with `missing`, or if it is not a table.
    bool missing = false; ///< The media was left out because it was damaged. The file has no entry for it.
    MediaDamage damage = MediaDamage::None;

    bool operator==(const MediaRecord&) const = default;
};

/// One document, not decoded.
struct EnvelopeExperiment
{
    QUuid id;
    QString member; ///< Exactly as stored, so compare it with `archiveMemberKey`. Empty for a standalone document.
    /// The version-7 body without `format`, `version` and `checksum`, and without `stored` in its `media`. The decoder of
    /// version 7 needs the first two.
    QJsonObject body;
    /// For each of the document's references, the index of its media record. Nothing if the media is linked or in the
    /// archive.
    std::optional<std::vector<int>> stored;

    bool operator==(const EnvelopeExperiment&) const = default;
};

/// Why a source cannot be opened.
struct SourceProblem
{
    enum class Kind : std::uint8_t
    {
        Refused,   ///< The content shows it: something is damaged, or this build does not know it.
        Unreadable ///< **Not damage.** The system could not read its archive, or the header or descriptor of it, or had
                   ///< no temporary space for it. Do not protect the file or call it damaged. Opening it again can
                   ///< succeed, unless the reason says that this computer cannot store one of its names.
    };
    Kind kind = Kind::Refused;
    std::string reason;

    bool operator==(const SourceProblem&) const = default;
};

/// A standalone document, or an archive group with its members.
struct EnvelopeSource
{
    std::optional<QUuid> groupId; ///< Nothing for a standalone document. It has one experiment, whose ID is the source's.
    std::optional<int> archive;   ///< The index of its archive. A group always has one.
    std::vector<EnvelopeExperiment> experiments;
    /// The IDs and the archive index are right even with a problem, but do not use the rest.
    std::optional<SourceProblem> problem;

    bool operator==(const EnvelopeSource&) const = default;
};

struct EnvelopeView
{
    std::vector<QUuid> shown; ///< Experiments in the order of their tabs.
    std::optional<QUuid> selected;

    bool operator==(const EnvelopeView&) const = default;
};

struct NativeEnvelope
{
    QUuid saveId;
    std::vector<ArchiveRecord> archives;
    std::vector<MediaRecord> media;
    /// In the order of their first tab, and then those without one.
    std::vector<EnvelopeSource> sources;
    EnvelopeView view;

    bool operator==(const NativeEnvelope&) const = default;
};

struct EnvelopeContents
{
    NativeEnvelope envelope;
    /// If it does not match, every document is unverified.
    detail::ChecksumResult checksum = detail::ChecksumResult::DoesNotMatch;
};

/// Reads the exact bytes of `project.json` and compares them with the directory of the same open file. Throws
/// ProjectError if the file is refused, and when cancelled. Damage to one source or one media file does not refuse the
/// file: see `EnvelopeSource::problem` and `MediaRecord::damage`. Both also say if the system could not read an entry, and
/// that is not damage.
///
/// **The caller must still check** (`readNativeSources` in native_sources.hpp does all but the last):
/// - the SHA-256 of each archive. A difference marks only its source;
/// - each document, with the rules of version 7, and a group's members against its archive. A refusal stops only its
///   source;
/// - that `stored` has one index for each of the document's references, and that these are names without a folder.
///   Otherwise only the source stops;
/// - `usesEveryMediaRecord`, but only if the checksum matches and every document could be read. Then an unused record
///   refuses the file. Otherwise it is only a sign of damage, and a save to another file leaves it out;
/// - each block of the media when it is read, with `matchesMediaBlock`.
[[nodiscard]] EnvelopeContents
readNativeEnvelope(const QByteArray& json, const ContainerDirectory& directory, const std::atomic_bool* cancelled = nullptr);

/// The bytes of `project.json`, with the checksum. It reads them back and compares the result. Throws ProjectError if a
/// rule, a limit or the depth does not allow the envelope, if any part of it is damaged or could not be read, and when
/// cancelled. Nothing
/// checks here that the archives, the media and the documents' references match it.
[[nodiscard]] QByteArray writeNativeEnvelope(const NativeEnvelope& envelope, const std::atomic_bool* cancelled = nullptr);

/// Whether a document uses each media record, also those with `missing`. This means nothing while a source has a problem.
[[nodiscard]] bool usesEveryMediaRecord(const NativeEnvelope& envelope);

/// How many blocks a media file of `size` bytes has. `size` must be at least 1.
[[nodiscard]] qint64 mediaBlockCount(qint64 size);

/// The identity of a media file, from its size and the SHA-256 of each block. Throws ProjectError when cancelled.
[[nodiscard]] QByteArray mediaDigest(qint64 size, QByteArrayView blocks, const std::atomic_bool* cancelled = nullptr);

/// The record of the same media when a save leaves it out. Its digest is unknown if it could be the wrong part. Media that
/// could only not be read is not left out: its record stays the same, and `writeNativeEnvelope` refuses it.
[[nodiscard]] MediaRecord mediaLeftOut(const MediaRecord& media);

/// Whether `bytes` are the whole block with this index, from 0. Always false if the record is damaged. The
/// record is right with `Entry` and `Unreadable`.
[[nodiscard]] bool matchesMediaBlock(const MediaRecord& media, qint64 index, QByteArrayView bytes);

} // namespace motrack
