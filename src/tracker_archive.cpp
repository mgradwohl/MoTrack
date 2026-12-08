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

/// A member as Tracker's java.util.zip.ZipInputStream reads it: by the name in its local header (#378).
struct StoredMember
{
    qint64 offset = 0;
    QString name;
    quint64 size = 0;
};

template <typename Number> Number littleEndian(const QByteArray& bytes, qsizetype offset)
{
    require(offset >= 0 && offset <= bytes.size() - static_cast<qsizetype>(sizeof(Number)));
    std::uint64_t value = 0;
    for (std::size_t i = sizeof(Number); i-- > 0;)
    {
        value = (value << 8) | static_cast<unsigned char>(bytes[offset + static_cast<qsizetype>(i)]);
    }
    return static_cast<Number>(value);
}

QByteArray readBytes(QFile& file, qint64 offset, qint64 size)
{
    require(offset >= 0 && size >= 0 && offset <= file.size() && size <= file.size() - offset && file.seek(offset));
    auto bytes = file.read(size);
    require(bytes.size() == size);
    return bytes;
}

/// The members of the ZIP at @p path in the order in which libarchive's seekable reader returns them: by the offset
/// of their local header, the lowest first, and only the first record of an offset. Each name is the one that
/// ZipInputStream reads, so neither an Info-ZIP Unicode Path field (0x7075) nor a NUL in the name changes it, as
/// they do in libarchive. Like the libarchive name, it is decoded with QString::fromUtf8, and only a name that is not
/// strict UTF-8 is refused, as java.util.zip refuses it (also a CESU-8 surrogate pair). Leading bytes before the
/// archive are allowed as libarchive allows them.
std::vector<StoredMember> storedMembers(const QString& path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly));
    const qint64 tailOffset = std::max(qint64{0}, file.size() - 65557);
    const auto tail = readBytes(file, tailOffset, file.size() - tailOffset);
    qsizetype end = -1;
    for (qsizetype i = tail.size() - 22; i >= 0 && end < 0; --i)
    {
        if (littleEndian<quint32>(tail, i) == 0x06054b50 && i + 22 + littleEndian<quint16>(tail, i + 20) == tail.size())
        {
            end = i;
        }
    }
    require(end >= 0);
    quint64 count = littleEndian<quint16>(tail, end + 10);
    quint64 size = littleEndian<quint32>(tail, end + 12);
    quint64 start = littleEndian<quint32>(tail, end + 16);
    qint64 directoryEnd = tailOffset + end;
    if (end >= 20 && littleEndian<quint32>(tail, end - 20) == 0x07064b50)
    {
        // ZIP64: the end record of the locator holds the full numbers, and the directory ends where it starts.
        directoryEnd = tailOffset + end - 20 - 56;
        const auto record = readBytes(file, directoryEnd, 56);
        require(littleEndian<quint32>(record, 0) == 0x06064b50);
        count = littleEndian<quint64>(record, 32);
        size = littleEndian<quint64>(record, 40);
        start = littleEndian<quint64>(record, 48);
    }
    require(directoryEnd >= 0 && std::cmp_less_equal(count, MAX_MEMBERS) && std::cmp_less_equal(size, directoryEnd) &&
            std::cmp_less_equal(start, directoryEnd - static_cast<qint64>(size)));
    // Bytes before the archive move every recorded offset by the same amount.
    const qint64 correction = directoryEnd - static_cast<qint64>(start + size);
    const auto directory = readBytes(file, static_cast<qint64>(start) + correction, static_cast<qint64>(size));
    struct Record
    {
        qint64 offset = 0;
        quint64 size = 0;
    };
    std::vector<Record> records;
    records.reserve(static_cast<std::size_t>(count));
    qsizetype position = 0;
    for (quint64 i = 0; i < count; ++i)
    {
        require(littleEndian<quint32>(directory, position) == 0x02014b50);
        const auto nameSize = littleEndian<quint16>(directory, position + 28);
        const auto extraSize = littleEndian<quint16>(directory, position + 30);
        const auto commentSize = littleEndian<quint16>(directory, position + 32);
        quint64 uncompressed = littleEndian<quint32>(directory, position + 24);
        const quint64 compressed = littleEndian<quint32>(directory, position + 20);
        quint64 offset = littleEndian<quint32>(directory, position + 42);
        const auto extra = directory.mid(position + 46 + nameSize, extraSize);
        require(extra.size() == extraSize);
        for (qsizetype field = 0; field + 4 <= extra.size();)
        {
            const auto tag = littleEndian<quint16>(extra, field);
            const auto length = littleEndian<quint16>(extra, field + 2);
            require(field + 4 + length <= extra.size());
            if (tag == 0x0001)
            {
                // The ZIP64 values follow in this order, each only where the record holds 0xffffffff.
                qsizetype value = field + 4;
                const auto next = [&]
                {
                    require(value + 8 <= field + 4 + length);
                    const auto number = littleEndian<quint64>(extra, value);
                    value += 8;
                    return number;
                };
                if (uncompressed == 0xffffffff)
                    uncompressed = next();
                if (compressed == 0xffffffff)
                    next();
                if (offset == 0xffffffff)
                    offset = next();
            }
            field += 4 + length;
        }
        records.push_back({.offset = static_cast<qint64>(offset) + correction, .size = uncompressed});
        position += qsizetype{46} + nameSize + extraSize + commentSize;
    }
    std::ranges::stable_sort(records, {}, &Record::offset);
    const auto [first, last] = std::ranges::unique(records, {}, &Record::offset);
    records.erase(first, last);
    std::vector<StoredMember> members;
    members.reserve(records.size());
    for (const auto& record : records)
    {
        const auto local = readBytes(file, record.offset, 30);
        require(littleEndian<quint32>(local, 0) == 0x04034b50);
        const auto bytes = readBytes(file, record.offset + 30, littleEndian<quint16>(local, 26));
        QStringDecoder strict(QStringConverter::Utf8, QStringConverter::Flag::Stateless | QStringConverter::Flag::ConvertInitialBom);
        static_cast<void>(QString(strict(bytes)));
        if (strict.hasError())
        {
            refuseNonUtf8Name();
        }
        members.push_back({.offset = record.offset, .name = archiveMemberKey(QString::fromUtf8(bytes)), .size = record.size});
    }
    return members;
}

/// The name of a member that Tracker reads, given libarchive's name for it. libarchive reads a name with '\\' and no
/// '/' in an MS-DOS archive with '/', and MoTrack keeps that, so only names that libarchive cut at a NUL or took from an
/// Info-ZIP Unicode Path field change (#378).
QString trackerName(const QString& libarchiveName, const StoredMember& stored)
{
    if (libarchiveName == stored.name || (!stored.name.contains('/') && QString(stored.name).replace('\\', '/') == libarchiveName))
    {
        return libarchiveName;
    }
    return stored.name;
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
    std::vector<StoredMember> stored;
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
        if (status != ARCHIVE_OK || ++members > MAX_MEMBERS || !entry || next >= stored.size())
            return std::nullopt;
        const auto& record = stored[next++];
        if (archive_entry_size_is_set(entry) && std::cmp_not_equal(archive_entry_size(entry), record.size))
            return std::nullopt;
        if (archive_entry_filetype(entry) != AE_IFREG)
            continue;
        // The name that Tracker reads, as in TrackerArchive::open (#378).
        const auto member = trackerName(memberIdentity(entry), record);
        if (member.endsWith(".trk", Qt::CaseInsensitive) && !appleDouble(member, {}))
            names.insert(member);
    }
    if (next != stored.size())
        return std::nullopt;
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
        require(next < stored.size());
        const auto& record = stored[next++];
        require(!archive_entry_size_is_set(entry) || std::cmp_equal(archive_entry_size(entry), record.size));
        auto member = memberIdentity(entry);
        if (trackerName(member, record) != member)
        {
            // libarchive cut the name at a NUL or took it from an Info-ZIP Unicode Path field. Tracker reads the stored
            // name, and Java decides by its final '/' whether a member is a folder (#378).
            require(type == AE_IFREG && !record.name.endsWith('/'));
            member = record.name;
        }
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
    require(next == stored.size());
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
