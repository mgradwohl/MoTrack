#include "tracker_archive.hpp"

#include "model/commands.hpp"
#include "utf8_thread_locale.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QStringDecoder>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <archive.h>
#include <archive_entry.h>

namespace motrack
{
namespace
{

constexpr std::size_t READ_BLOCK_BYTES = std::size_t{64} * 1024;
constexpr int MAX_MEMBERS = 4096;

void require(bool valid)
{
    if (!valid)
    {
        throw ProjectError("Invalid or unsupported Tracker archive.");
    }
}

/// A member name that is not UTF-8. Tracker's java.util.zip refuses the whole archive too (#275).
[[noreturn]] void refuseNonUtf8Name()
{
    throw ProjectError(QCoreApplication::translate("TrackerArchive",
                                                   "A member name in this Tracker archive is not valid UTF-8 text, so the archive "
                                                   "cannot be opened. Tracker cannot open it either.")
                           .toStdString());
}

bool safeMember(const QString& path)
{
    static const QRegularExpression forbidden(R"([\\:*?"<>|])");
    static const QRegularExpression device(R"(^(CON|CONIN\$|CONOUT\$|PRN|AUX|NUL|COM[0-9¹²³]|LPT[0-9¹²³])$)",
                                           QRegularExpression::CaseInsensitiveOption);
    if (path.size() > 512 || path.contains(QChar::ReplacementCharacter) || path.contains(forbidden) ||
        std::ranges::any_of(path, [](QChar character) { return character.unicode() < 32; }))
    {
        return false;
    }
    const auto parts = path.split('/');
    return std::ranges::none_of(parts,
                                [](const QString& part)
                                {
                                    return part.isEmpty() || part.endsWith('.') || part.endsWith(' ') ||
                                           part.section('.', 0, 0).trimmed().contains(device) ||
                                           // Names are stored as UTF-8 and read back.
                                           QString::fromUtf8(part.toUtf8()) != part;
                                });
}

/// Platform-independent comparison form shared by duplicate detection and media lookup: '\' read as '/',
/// the leading '/' run kept, empty and '.' segments dropped, '..' resolved against a preceding segment,
/// then the member identity (NFC) and case folding. A safe name changes only in Unicode form and case.
QString memberKey(QString member)
{
    member.replace('\\', '/');
    qsizetype root = 0;
    while (root < member.size() && member[root] == '/')
        ++root;
    QStringList segments;
    for (const auto& segment : member.sliced(root).split('/', Qt::SkipEmptyParts))
    {
        if (segment == QStringLiteral("."))
            continue;
        if (segment == QStringLiteral("..") && !segments.isEmpty() && segments.constLast() != QStringLiteral(".."))
            segments.removeLast();
        else
            segments.push_back(segment);
    }
    return archiveMemberKey(QString(root, '/') + segments.join('/')).toCaseFolded();
}

/// The final name segment, whichever separator the name uses.
QString fileName(const QString& member)
{
    return member.mid((std::max)(member.lastIndexOf('/'), member.lastIndexOf('\\')) + 1);
}

/// Finder metadata never holds a Tracker project, even when its name copies a project's ".trk" suffix.
bool appleDouble(const QString& member, const QByteArray& head)
{
    static const auto magic = QByteArray::fromHex("00051607");
    return head.startsWith(magic) || (fileName(member).startsWith("._") && member.split('/').contains(QStringLiteral("__MACOSX")));
}

/// A member as Tracker's java.util.zip.ZipInputStream reads it: by the name in its local record (#378).
struct StoredMember
{
    quint64 size = 0;
    QString name;
    std::optional<QString> unicodePath; ///< The name in an Info-ZIP Unicode Path field (0x7075) of the local record.
    bool msDos = false;                 ///< libarchive reads a name with '\\' and no '/' with '/'.
};

/// The number at @p offset, or 0 where @p bytes end before it. Every caller has checked that they hold it.
template <typename Number> Number littleEndian(const QByteArray& bytes, qsizetype offset)
{
    if (offset < 0 || offset > bytes.size() - static_cast<qsizetype>(sizeof(Number)))
        return 0;
    std::uint64_t value = 0;
    for (std::size_t i = sizeof(Number); i-- > 0;)
        value = (value << 8) | static_cast<unsigned char>(bytes[offset + static_cast<qsizetype>(i)]);
    return static_cast<Number>(value);
}

std::optional<QByteArray> readBytes(QFile& file, quint64 offset, quint64 size)
{
    const auto length = static_cast<quint64>(file.size());
    if (offset > length || size > length - offset || !file.seek(static_cast<qint64>(offset)))
        return std::nullopt;
    auto bytes = file.read(static_cast<qint64>(size));
    if (bytes.size() != static_cast<qsizetype>(size))
        return std::nullopt;
    return bytes;
}

/// The members of the ZIP at @p path in the order of libarchive's seekable reader: by the offset of their local record,
/// the lowest first, and only the first record of an offset. The directory is found as libarchive finds it. Each name
/// is the one in the local record, which ZipInputStream reads, decoded with QString::fromUtf8 as libarchive's names are.
/// A name that is not strict UTF-8 refuses the archive, as java.util.zip refuses it (a CESU-8 surrogate pair too). Null
/// where the records cannot be read like this; the caller then keeps libarchive's names.
std::optional<std::vector<StoredMember>> storedMembers(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return std::nullopt;
    // libarchive takes the last end record in the final 16 KiB, wherever it ends.
    const auto fileSize = static_cast<quint64>(file.size());
    const quint64 tailOffset = fileSize - std::min<quint64>(fileSize, quint64{16} * 1024);
    const auto tail = readBytes(file, tailOffset, fileSize - tailOffset);
    if (!tail)
        return std::nullopt;
    qsizetype end = -1;
    for (qsizetype i = tail->size() - 22; i > 0 && end < 0; --i)
    {
        if (littleEndian<quint32>(*tail, i) == 0x06054b50U)
            end = i;
    }
    if (end < 0)
        return std::nullopt;
    // libarchive's checks of the classic end record (read_eocd) and of the ZIP64 records (read_zip64_eocd), and no more:
    // it does not check the ZIP64 signature. An accepted ZIP64 end record wins, and its directory offset is used as it
    // is. Otherwise bytes before the archive move every recorded offset by the same amount. Without either, libarchive
    // opens nothing.
    const quint64 position = tailOffset + static_cast<quint64>(end);
    const quint64 size = littleEndian<quint32>(*tail, end + 12);
    const quint64 recorded = littleEndian<quint32>(*tail, end + 16);
    const bool classic = littleEndian<quint16>(*tail, end + 4) == 0 && littleEndian<quint16>(*tail, end + 6) == 0 &&
                         littleEndian<quint16>(*tail, end + 8) == littleEndian<quint16>(*tail, end + 10) && recorded + size <= position;
    std::optional<quint64> zip64Start;
    const qsizetype locator = end - 20;
    if (locator >= 0 && littleEndian<quint32>(*tail, locator) == 0x07064b50U && littleEndian<quint32>(*tail, locator + 4) == 0 &&
        littleEndian<quint32>(*tail, locator + 16) == 1)
    {
        const auto at = littleEndian<quint64>(*tail, locator + 8);
        const auto head = readBytes(file, at, 56);
        const quint64 length = head ? littleEndian<quint64>(*head, 4) : 0;
        if (head && length >= 44 && length <= 16384 - 12 && readBytes(file, at, length + 12) && littleEndian<quint32>(*head, 16) == 0 &&
            littleEndian<quint32>(*head, 20) == 0 && littleEndian<quint64>(*head, 24) == littleEndian<quint64>(*head, 32))
        {
            zip64Start = littleEndian<quint64>(*head, 48);
        }
    }
    quint64 start = 0;
    quint64 correction = 0;
    if (zip64Start)
    {
        start = *zip64Start;
    }
    else if (classic)
    {
        start = position - size;
        correction = start - recorded;
    }
    else
    {
        return std::nullopt;
    }
    struct Record
    {
        quint64 offset = 0;
        quint64 size = 0;
    };
    std::vector<Record> records;
    // libarchive walks the directory to its end record and does not use the count.
    for (quint64 position = start;;)
    {
        const auto head = readBytes(file, position, 4);
        if (!head)
            return std::nullopt;
        const auto signature = littleEndian<quint32>(*head, 0);
        if (signature == 0x06054b50U || signature == 0x06064b50U)
            break;
        const auto central = readBytes(file, position, 46);
        if (signature != 0x02014b50U || !central || records.size() >= MAX_MEMBERS)
            return std::nullopt;
        const quint64 nameSize = littleEndian<quint16>(*central, 28);
        const quint64 extraSize = littleEndian<quint16>(*central, 30);
        quint64 size = littleEndian<quint32>(*central, 24);
        quint64 compressed = littleEndian<quint32>(*central, 20);
        quint64 offset = littleEndian<quint32>(*central, 42);
        const auto extra = readBytes(file, position + 46 + nameSize, extraSize);
        if (!extra)
            return std::nullopt;
        for (qsizetype field = 0; field + 4 <= extra->size();)
        {
            const auto tag = littleEndian<quint16>(*extra, field);
            const auto length = littleEndian<quint16>(*extra, field + 2);
            qsizetype value = field + 4;
            // The ZIP64 values follow in this order, each only where the record holds 0xffffffff.
            const auto next = [&](quint64& number)
            {
                if (number == 0xffffffffU && value + 8 <= field + 4 + length)
                {
                    number = littleEndian<quint64>(*extra, value);
                    value += 8;
                }
            };
            if (tag == 0x0001)
            {
                next(size);
                next(compressed);
                next(offset);
            }
            field += 4 + length;
        }
        if (offset > fileSize - correction)
            return std::nullopt;
        records.push_back({.offset = offset + correction, .size = size});
        position += 46 + nameSize + extraSize + littleEndian<quint16>(*central, 32);
    }
    std::ranges::stable_sort(records, {}, &Record::offset);
    const auto [first, last] = std::ranges::unique(records, {}, &Record::offset);
    records.erase(first, last);
    std::vector<StoredMember> members;
    members.reserve(records.size());
    for (const auto& record : records)
    {
        const auto local = readBytes(file, record.offset, 30);
        if (!local || littleEndian<quint32>(*local, 0) != 0x04034b50U)
            return std::nullopt;
        const quint64 nameSize = littleEndian<quint16>(*local, 26);
        const auto bytes = readBytes(file, record.offset + 30, nameSize);
        const auto extra = readBytes(file, record.offset + 30 + nameSize, littleEndian<quint16>(*local, 28));
        if (!bytes || !extra)
            return std::nullopt;
        QStringDecoder strict(QStringConverter::Utf8, QStringConverter::Flag::Stateless | QStringConverter::Flag::ConvertInitialBom);
        static_cast<void>(QString(strict(*bytes)));
        if (strict.hasError())
            refuseNonUtf8Name();
        StoredMember member{.size = record.size,
                            .name = archiveMemberKey(QString::fromUtf8(*bytes)),
                            .unicodePath = std::nullopt,
                            .msDos = static_cast<unsigned char>((*local)[5]) == 0};
        for (qsizetype field = 0; field + 4 <= extra->size();)
        {
            const auto tag = littleEndian<quint16>(*extra, field);
            const auto length = littleEndian<quint16>(*extra, field + 2);
            if (tag == 0x7075 && length >= 5 && field + 4 + length <= extra->size())
                member.unicodePath = archiveMemberKey(QString::fromUtf8(extra->mid(field + 9, length - 5)));
            field += 4 + length;
        }
        members.push_back(std::move(member));
    }
    return members;
}

/// The name of a member that Tracker reads, given libarchive's name and its type. Only the two differences that the
/// stored record explains change it: libarchive cut the name at a NUL, or took it from an Info-ZIP Unicode Path field
/// (#378). Everything else keeps libarchive's name, such as its '/' for '\' and for a folder.
QString trackerName(const QString& libarchiveName, unsigned type, const StoredMember* stored)
{
    if (!stored || type != AE_IFREG || libarchiveName == stored->name || stored->name.endsWith('/'))
        return libarchiveName;
    // libarchive turns '\\' into '/' after it cut the name or took it from the field.
    const auto spelled = [stored](QString name)
    {
        if (stored->msDos && !name.contains('/'))
            name.replace('\\', '/');
        return name;
    };
    const auto nul = stored->name.indexOf(QChar(0));
    if ((nul >= 0 && libarchiveName == spelled(stored->name.left(nul))) ||
        (stored->unicodePath && libarchiveName == spelled(*stored->unicodePath)))
        return spelled(stored->name);
    return libarchiveName;
}

using ArchiveReader = std::unique_ptr<archive, decltype(&archive_read_free)>;

/// A reader of the ZIP at @p path, set up as Tracker reads archives, or null. The caller holds a ScopedUtf8ThreadLocale
/// for as long as it reads names.
ArchiveReader openZipReader(const QString& path)
{
    ArchiveReader reader(archive_read_new(), &archive_read_free);
    // Tracker reads archives with java.util.zip, which decodes every member name as UTF-8 whether or not the
    // name's UTF-8 flag (general-purpose bit 11) is set, and refuses a name that is not UTF-8. libarchive would
    // otherwise decode an unflagged name through the C locale or the OEM code page, which differ between motrack,
    // the test binaries and the user's system (#275; CONTRIBUTING.md, "Tracker compatibility exceptions").
    // macOS builds of libarchive hide "__MACOSX/" members by default, bypassing every check below and
    // differing from the raw records the writer copies. Read the same entries on every platform.
    if (!reader || archive_read_support_format_zip_seekable(reader.get()) != ARCHIVE_OK ||
        archive_read_set_format_option(reader.get(), "zip", "hdrcharset", "UTF-8") != ARCHIVE_OK ||
        archive_read_set_options(reader.get(), "zip:!mac-ext") != ARCHIVE_OK)
        return {nullptr, &archive_read_free};
#ifdef _WIN32
    const auto opened = archive_read_open_filename_w(reader.get(), QDir::toNativeSeparators(path).toStdWString().c_str(), READ_BLOCK_BYTES);
#else
    const auto opened = archive_read_open_filename(reader.get(), QFile::encodeName(path).constData(), READ_BLOCK_BYTES);
#endif
    if (opened != ARCHIVE_OK)
        return {nullptr, &archive_read_free};
    return reader;
}

/// Whether the header libarchive has just returned with @p status holds a member or link name that is not UTF-8.
/// With hdrcharset=UTF-8 libarchive decodes every name as UTF-8, flagged or not, and reports one it cannot decode
/// as a header warning on every platform, leaving that name unset. Nothing else marks such a name: a U+FFFD in a
/// name libarchive did return was stored as valid UTF-8 (EF BF BD), which java.util.zip reads as well.
bool nonUtf8Name(archive* reader, int status)
{
    const auto* warning = status == ARCHIVE_WARN ? archive_error_string(reader) : nullptr;
    return warning != nullptr && detail::isNameConversionWarning(warning);
}

/// The identity (archiveMemberKey) of the member whose header libarchive returned without a problem. Every archive
/// member name enters MoTrack here: libarchive has decoded the stored bytes as UTF-8 and normalized them, to NFD on
/// macOS and to NFC elsewhere, so the identity is the same on every platform (#275, #308).
QString memberIdentity(archive_entry* entry)
{
    const auto* utf8 = archive_entry_pathname_utf8(entry);
    return archiveMemberKey(QString::fromUtf8(utf8 ? utf8 : archive_entry_pathname(entry)));
}

QByteArray snapshotArchive(const QString& path, const QString& destination, const std::atomic_bool* cancelled)
{
    require(!cancelled || !*cancelled);
    QFile input(path);
    require(QFileInfo(path).isFile() && input.open(QIODevice::ReadOnly));
    const auto expected = input.size();
    require(expected > 0 && expected <= MAX_TRACKER_ARCHIVE_BYTES);
    QFile output(destination);
    require(output.open(QIODevice::WriteOnly | QIODevice::NewOnly));
    std::array<char, READ_BLOCK_BYTES> buffer{};
    QCryptographicHash digest(QCryptographicHash::Sha256);
    qint64 copied = 0;
    for (;;)
    {
        require(!cancelled || !*cancelled);
        const auto count = input.read(buffer.data(), static_cast<qint64>(buffer.size()));
        require(count >= 0 && count <= MAX_TRACKER_ARCHIVE_BYTES - copied);
        if (count == 0)
        {
            break;
        }
        require(output.write(buffer.data(), count) == count);
        digest.addData(QByteArrayView(buffer.data(), count));
        copied += count;
    }
    require(copied == expected && output.flush());
    return digest.result();
}

} // namespace

QString archiveMemberKey(QStringView member)
{
    return member.toString().normalized(QString::NormalizationForm_C);
}

std::string archiveMemberKey(std::string_view member)
{
    return archiveMemberKey(QString::fromUtf8(member.data(), static_cast<qsizetype>(member.size()))).toStdString();
}

bool isTrackerArchivePath(const QString& path)
{
    return path.endsWith(".trz", Qt::CaseInsensitive) || isTrackerZipPath(path);
}

bool isTrackerZipPath(const QString& path)
{
    return path.endsWith(".zip", Qt::CaseInsensitive);
}

std::optional<QSet<QString>> trackerArchiveProjectNames(const QString& path)
{
    const QFileInfo info(path);
    if (!info.isFile() || info.size() <= 0 || info.size() > MAX_TRACKER_ARCHIVE_BYTES)
        return std::nullopt;
    const ScopedUtf8ThreadLocale utf8Names;
    const auto reader = openZipReader(path);
    if (!reader)
        return std::nullopt;
    std::optional<std::vector<StoredMember>> stored;
    try
    {
        stored = storedMembers(path);
    }
    catch (const ProjectError&)
    {
        return std::nullopt;
    }
    std::size_t next = 0;
    QSet<QString> names;
    int members = 0;
    archive_entry* entry = nullptr;
    // Headers only: libarchive skips each member's data when the next header is read.
    for (auto status = archive_read_next_header(reader.get(), &entry); status != ARCHIVE_EOF;
         status = archive_read_next_header(reader.get(), &entry))
    {
        // As TrackerArchive::open, any header problem (a name that is not UTF-8 among them) refuses the archive.
        if (status != ARCHIVE_OK || ++members > MAX_MEMBERS || !entry)
            return std::nullopt;
        // As TrackerArchive::open, with the name that Tracker reads (#378).
        const auto* record = stored && next < stored->size() ? &(*stored)[next] : nullptr;
        ++next;
        if (record && archive_entry_size_is_set(entry) && std::cmp_not_equal(archive_entry_size(entry), record->size))
            record = nullptr;
        const auto type = archive_entry_filetype(entry);
        if (type != AE_IFREG)
            continue;
        const auto member = trackerName(memberIdentity(entry), type, record);
        if (member.endsWith(".trk", Qt::CaseInsensitive) && !appleDouble(member, {}))
            names.insert(member);
    }
    return names;
}

bool detail::isNameConversionWarning(std::string_view libarchiveError) noexcept
{
    // libarchive's ZIP reader: "Pathname cannot be converted from UTF-8 to current locale." and the same for
    // "Symlink". CRC, size and truncation problems keep the generic message.
    return libarchiveError.starts_with("Pathname cannot be converted") || libarchiveError.starts_with("Symlink cannot be converted");
}

TrackerArchive TrackerArchive::open(const QString& path, const std::atomic_bool* cancelled)
{
    TrackerArchive result;
    require(result.m_Directory.isValid() && result.m_SourceDirectory.isValid());
    result.m_CanonicalRoot = QFileInfo(result.m_Directory.path()).canonicalFilePath();
    require(!result.m_CanonicalRoot.isEmpty());
    result.m_SourceDigest = snapshotArchive(path, result.sourcePath(), cancelled);
    // libarchive converts names through the thread's LC_CTYPE on POSIX; outlives the reader below.
    const ScopedUtf8ThreadLocale utf8Names;
    const auto reader = openZipReader(result.sourcePath());
    require(reader != nullptr);
    const auto stored = storedMembers(result.sourcePath());
    std::size_t next = 0;
    // The record of the member that libarchive returned, if it reads it as libarchive does.
    const auto storedFor = [&](archive_entry* member) -> const StoredMember*
    {
        const auto* record = stored && next < stored->size() ? &(*stored)[next] : nullptr;
        ++next;
        return record && (!archive_entry_size_is_set(member) || std::cmp_equal(archive_entry_size(member), record->size)) ? record
                                                                                                                          : nullptr;
    };
    const QDir destination(result.m_Directory.path());
    QSet<QString> seen;
    std::array<char, READ_BLOCK_BYTES> buffer{};
    qint64 remaining = MAX_TRACKER_EXTRACTED_BYTES;
    int members = 0;
    archive_entry* entry = nullptr;
    QByteArray head;
    // Bounded, cancellable read of the current member: SHA-256, first bytes, and an optional copy.
    const auto readMember = [&](QFile* output)
    {
        require(archive_entry_size(entry) >= 0 && archive_entry_size(entry) <= remaining);
        QCryptographicHash digest(QCryptographicHash::Sha256);
        head.clear();
        for (;;)
        {
            require(!cancelled || !*cancelled);
            const auto read = archive_read_data(reader.get(), buffer.data(), buffer.size());
            if (read == 0)
            {
                return digest.result();
            }
            require(read > 0 && read <= remaining && (!output || output->write(buffer.data(), read) == read));
            digest.addData(QByteArrayView(buffer.data(), read));
            if (head.size() < 4)
            {
                head.append(buffer.data(), std::min<qsizetype>(4 - head.size(), read));
            }
            remaining -= read;
        }
    };
    std::vector<std::pair<QString, QByteArray>> skippedFiles;
    for (auto status = archive_read_next_header(reader.get(), &entry); status != ARCHIVE_EOF;
         status = archive_read_next_header(reader.get(), &entry))
    {
        if (nonUtf8Name(reader.get(), status))
        {
            refuseNonUtf8Name();
        }
        if (status != ARCHIVE_OK)
        {
            const auto* error = archive_error_string(reader.get());
            throw ProjectError(std::string("Could not read Tracker archive member: ") + (error ? error : "unknown archive error"));
        }
        require((!cancelled || !*cancelled) && ++members <= MAX_MEMBERS && entry && archive_entry_is_encrypted(entry) == 0 &&
                !archive_entry_hardlink(entry));
        const auto type = archive_entry_filetype(entry);
        require(type == AE_IFREG || type == AE_IFDIR);
        // From here on the member is known by its identity, so every platform lists, extracts and looks up the same
        // names (#308). Names that differ only in normalization share an identity and are refused as duplicates
        // below. A name holding U+FFFD is valid UTF-8 and unsafe: safeMember() rejects it like any other.
        auto member = trackerName(memberIdentity(entry), type, storedFor(entry));
        if (type == AE_IFDIR && member.endsWith('/'))
        {
            member.chop(1);
        }
        // Every name, extracted or not, takes part in duplicate detection: an unsafe spelling of a safe
        // member's name (such as "videos\a.mp4" or "./videos/a.mp4") would leave the archive ambiguous.
        const auto key = memberKey(member);
        require(!seen.contains(key));
        seen.insert(key);
        if (!safeMember(member))
        {
            // Tracker would list an unsafe .trk as a tab; MoTrack refuses instead of extracting it by that name.
            if (type == AE_IFREG && member.endsWith(".trk", Qt::CaseInsensitive))
            {
                throw ProjectError(
                    QCoreApplication::translate(
                        "TrackerArchive",
                        "This Tracker archive contains a project with an unsafe member name, which MoTrack does not extract.")
                        .toStdString());
            }
            // Never extracted, opened or followed. Only its digest is read, to recognize redundant copies.
            result.m_SkippedMembers.append(member);
            result.m_SkippedKeys.insert(key);
            if (type == AE_IFREG)
            {
                skippedFiles.emplace_back(member, readMember(nullptr));
            }
            continue;
        }
        if (type == AE_IFDIR)
        {
            require(destination.mkpath(member));
            continue;
        }
        require(destination.mkpath(QFileInfo(member).path()));
        QFile file(destination.absoluteFilePath(member));
        require(file.open(QIODevice::WriteOnly | QIODevice::NewOnly));
        result.m_MemberDigests.insert(member, readMember(&file));
        require(file.flush());
        if (member.endsWith(".trk", Qt::CaseInsensitive) && !appleDouble(member, head))
        {
            result.m_Projects.append(member);
        }
    }
    if (result.m_Projects.isEmpty())
    {
        // Tracker warns "Not a Tracker file" for a ZIP or TRZ without a .trk member and opens nothing (#224).
        throw ProjectError(QCoreApplication::translate("TrackerArchive",
                                                       "This archive contains no Tracker project (.trk file), so it is not a Tracker "
                                                       "experiment.")
                               .toStdString());
    }
    // Standard saves drop only skipped members that duplicate an extracted member with the same file name
    // (the OSP JarTool absolute copies). Every other skipped member, Finder icons included, is kept.
    QSet<std::pair<QString, QByteArray>> extracted;
    for (auto member = result.m_MemberDigests.cbegin(); member != result.m_MemberDigests.cend(); ++member)
    {
        extracted.insert({fileName(member.key()), member.value()});
    }
    for (const auto& member : std::as_const(result.m_SkippedMembers))
    {
        const auto file = std::ranges::find(skippedFiles, member, &std::pair<QString, QByteArray>::first);
        if (file != skippedFiles.end() && extracted.contains({fileName(member), file->second}))
        {
            result.m_OmittedOnSave.append(member);
        }
    }
    result.m_Projects.sort();
    return result;
}

const QStringList& TrackerArchive::projects() const
{
    return m_Projects;
}

QString TrackerArchive::projectPath(const QString& member) const
{
    const auto key = archiveMemberKey(member);
    require(m_Projects.contains(key));
    return m_Directory.filePath(key);
}

QString TrackerArchive::root() const
{
    return m_Directory.path();
}

QString TrackerArchive::sourcePath() const
{
    return m_SourceDirectory.filePath("source.trz");
}

FileContents TrackerArchive::sourceContents() const
{
    return {.size = QFileInfo(sourcePath()).size(), .sha256 = sourceDigest()};
}

const QByteArray& TrackerArchive::sourceDigest() const
{
    return m_SourceDigest;
}

const QStringList& TrackerArchive::skippedMembers() const
{
    return m_SkippedMembers;
}

const QStringList& TrackerArchive::omittedOnSave() const
{
    return m_OmittedOnSave;
}

const QHash<QString, QByteArray>& TrackerArchive::memberDigests() const
{
    return m_MemberDigests;
}

bool TrackerArchive::memberMatchesSource(const QString& member, const std::atomic_bool* cancelled) const
{
    require(!cancelled || !*cancelled);
    const auto key = archiveMemberKey(member);
    const auto expected = m_MemberDigests.constFind(key);
    if (expected == m_MemberDigests.cend())
        return false;
    QFile input(m_Directory.filePath(key));
    const QFileInfo info(input);
    if (!info.isFile() || !info.canonicalFilePath().startsWith(m_CanonicalRoot + '/') || !input.open(QIODevice::ReadOnly) ||
        input.size() > MAX_TRACKER_EXTRACTED_BYTES)
        return false;
    QCryptographicHash digest(QCryptographicHash::Sha256);
    std::array<char, READ_BLOCK_BYTES> buffer{};
    qint64 remaining = MAX_TRACKER_EXTRACTED_BYTES;
    for (;;)
    {
        require(!cancelled || !*cancelled);
        const auto count = input.read(buffer.data(), static_cast<qint64>(buffer.size()));
        if (count < 0 || count > remaining)
            return false;
        if (count == 0)
            return digest.result() == *expected;
        digest.addData(QByteArrayView(buffer.data(), count));
        remaining -= count;
    }
}

void TrackerArchive::resolveMedia(LegacyProject& project, const QString& projectMember) const
{
    project.clip.mediaReferences = resolvedMedia(project.clip.mediaReferences, projectMember);
}

void TrackerArchive::resolveMedia(model::TrackerDocument& document, const QString& projectMember) const
{
    auto references = resolvedMedia(document.media().references, projectMember);
    document = model::resolveArchiveMedia(std::move(document), std::move(references));
}

std::vector<std::string> TrackerArchive::resolvedMedia(const std::vector<std::string>& references, const QString& projectMember) const
{
    const auto parent = projectMember.isEmpty() ? QString(".") : QFileInfo(projectMember).path();
    auto resolved = references;
    for (auto& reference : resolved)
    {
        auto value = QString::fromStdString(reference).replace('\\', '/');
        const auto separator = value.lastIndexOf("!/");
        // Local and URL paths are never opened; such a path can only match a skipped member below.
        const bool external = separator < 0 && (value.startsWith('/') || value.contains(':'));
        if (separator >= 0)
        {
            value = value.mid(separator + 2);
        }
        else if (!external)
        {
            value = parent + '/' + value;
        }
        const auto member = archiveMemberKey(QDir::cleanPath(value));
        if (m_SkippedKeys.contains(memberKey(value)))
        {
            throw ProjectError(QCoreApplication::translate(
                                   "TrackerArchive",
                                   "This Tracker project refers to an archive member with an unsafe name, which MoTrack does not extract.")
                                   .toStdString());
        }
        reference = !external && m_MemberDigests.contains(member) ? member.toStdString() : std::string{};
    }
    return resolved;
}

} // namespace motrack
