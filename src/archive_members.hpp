#pragma once

#include <QByteArray>
#include <QString>
#include <QStringView>
#include <QtTypes>

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Of libarchive. Only the files that read archives include its headers.
struct archive;
struct archive_entry;

/// How MoTrack reads the members of a Tracker archive: their names, what makes a name safe, and the bounds. One rule for
/// the workspace (`TrackerArchive`) and the Library Browser, so that neither refuses a file that the other opens (I6.20).
namespace motrack
{

inline constexpr qint64 MAX_TRACKER_ARCHIVE_BYTES = qint64{544} * 1024 * 1024;
inline constexpr qint64 MAX_TRACKER_EXTRACTED_BYTES = qint64{512} * 1024 * 1024;

/// Archive member names have two spellings (#308):
///
/// - The **stored name** is the member's bytes in the ZIP. Tracker uses them as they are: java.util.zip never
///   normalizes Unicode, and OSP finds a media file only when the reference in the experiment spells the stored
///   name exactly. "é" stored precomposed (U+00E9) and decomposed ("e" + U+0301, as macOS spells file names) are
///   different names to Tracker. MoTrack never changes a stored name, and never respells a reference to one: saving
///   into an archive copies every name's bytes and leaves the experiment's media references as its XML has them.
/// - The **identity** is the NFC form of the stored name, which this function returns. libarchive normalizes the
///   names it reads (to NFD on macOS, to NFC elsewhere), so the stored form never reaches MoTrack; the identity is
///   the same on every platform. Everything inside MoTrack names a member by its identity: TrackerArchive's lists,
///   digests, extraction paths and lookups, the in-place writer's matching, group membership and native companions.
///   A name from outside (a media reference, a saved companion, a tabset entry) goes through this function before
///   it is compared. Two stored names with one identity make the archive ambiguous, and it is refused.
[[nodiscard]] QString archiveMemberKey(QStringView member);
[[nodiscard]] std::string archiveMemberKey(std::string_view member);

namespace detail
{
/// Whether a libarchive header warning is a member or link name that is not UTF-8 (hdrcharset=UTF-8), as opposed
/// to another recoverable header problem.
[[nodiscard]] bool isNameConversionWarning(std::string_view libarchiveError) noexcept;
} // namespace detail

namespace archive_members
{

inline constexpr std::size_t READ_BLOCK_BYTES = std::size_t{64} * 1024;
inline constexpr int MAX_MEMBERS = 4096;

/// `storedMembers` found a member name that is not UTF-8, so the archive cannot be opened.
class NonUtf8MemberName final : public std::exception
{
  public:
    [[nodiscard]] const char* what() const noexcept override
    {
        return "An archive member name is not valid UTF-8.";
    }
};

/// Whether a member of this name may be extracted, listed or used.
[[nodiscard]] bool safeMember(const QString& path);
/// Platform-independent comparison form shared by duplicate detection and media lookup: '\' read as '/',
/// the leading '/' run kept, empty and '.' segments dropped, '..' resolved against a preceding segment,
/// then the member identity (NFC) and case folding. A safe name changes only in Unicode form and case.
[[nodiscard]] QString memberKey(QString member);
/// The final name segment, whichever separator the name uses.
[[nodiscard]] QString fileName(const QString& member);
/// Finder metadata never holds a Tracker project, even when its name copies a project's ".trk" suffix.
[[nodiscard]] bool appleDouble(const QString& member, const QByteArray& head);

/// A member as Tracker's java.util.zip.ZipInputStream reads it: by the name in its local record (#378).
struct StoredMember
{
    quint64 size = 0;
    QString name;
    std::optional<QString> unicodePath; ///< The name in an Info-ZIP Unicode Path field (0x7075) of the local record.
    bool msDos = false;                 ///< libarchive reads a name with '\\' and no '/' with '/'.
};

/// The members of the ZIP at @p path in the order of libarchive's seekable reader: by the offset of their local record,
/// the lowest first, and only the first record of an offset. The directory is found as libarchive finds it. Each name
/// is the one in the local record, which ZipInputStream reads, decoded with QString::fromUtf8 as libarchive's names are.
/// A name that is not strict UTF-8 refuses the archive, as java.util.zip refuses it (a CESU-8 surrogate pair too). Null
/// where the records cannot be read like this; the caller then keeps libarchive's names.
[[nodiscard]] std::optional<std::vector<StoredMember>> storedMembers(const QString& path);
/// The name of a member that Tracker reads, given libarchive's name and its type. Only the two differences that the
/// stored record explains change it: libarchive cut the name at a NUL, or took it from an Info-ZIP Unicode Path field
/// (#378). Everything else keeps libarchive's name, such as its '/' for '\' and for a folder.
[[nodiscard]] QString trackerName(const QString& libarchiveName, unsigned type, const StoredMember* stored);

using ArchiveReader = std::unique_ptr<archive, int (*)(archive*)>;

/// A reader of the ZIP at @p path, set up as Tracker reads archives, or null. The caller holds a ScopedUtf8ThreadLocale
/// for as long as it reads names.
[[nodiscard]] ArchiveReader openZipReader(const QString& path);
/// Whether the header libarchive has just returned with @p status holds a member or link name that is not UTF-8.
/// With hdrcharset=UTF-8 libarchive decodes every name as UTF-8, flagged or not, and reports one it cannot decode
/// as a header warning on every platform, leaving that name unset. Nothing else marks such a name: a U+FFFD in a
/// name libarchive did return was stored as valid UTF-8 (EF BF BD), which java.util.zip reads as well.
[[nodiscard]] bool nonUtf8Name(archive* reader, int status);
/// The identity (archiveMemberKey) of the member whose header libarchive returned without a problem. Every archive
/// member name enters MoTrack here: libarchive has decoded the stored bytes as UTF-8 and normalized them, to NFD on
/// macOS and to NFC elsewhere, so the identity is the same on every platform (#275, #308).
[[nodiscard]] QString memberIdentity(archive_entry* entry);

} // namespace archive_members
} // namespace motrack
