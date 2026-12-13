#include "archive_members.hpp"

#include <QDir>
#include <QFile>
#include <QRegularExpression>
#include <QStringDecoder>
#include <QStringList>

#include <algorithm>
#include <cstdint>
#include <utility>

#include <archive.h>
#include <archive_entry.h>

namespace motrack
{

QString archiveMemberKey(QStringView member)
{
    return member.toString().normalized(QString::NormalizationForm_C);
}

std::string archiveMemberKey(std::string_view member)
{
    return archiveMemberKey(QString::fromUtf8(member.data(), static_cast<qsizetype>(member.size()))).toStdString();
}

bool detail::isNameConversionWarning(std::string_view libarchiveError) noexcept
{
    // libarchive's ZIP reader: "Pathname cannot be converted from UTF-8 to current locale." and the same for
    // "Symlink". CRC, size and truncation problems keep the generic message.
    return libarchiveError.starts_with("Pathname cannot be converted") || libarchiveError.starts_with("Symlink cannot be converted");
}

namespace archive_members
{
namespace
{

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

} // namespace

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

QString fileName(const QString& member)
{
    return member.mid((std::max)(member.lastIndexOf('/'), member.lastIndexOf('\\')) + 1);
}

bool appleDouble(const QString& member, const QByteArray& head)
{
    static const auto magic = QByteArray::fromHex("00051607");
    return head.startsWith(magic) || (fileName(member).startsWith("._") && member.split('/').contains(QStringLiteral("__MACOSX")));
}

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
            throw NonUtf8MemberName();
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

ArchiveReader openZipReader(const QString& path)
{
    // text-api: allowed (the caller holds the ScopedUtf8ThreadLocale, because names are read after this returns)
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

bool nonUtf8Name(archive* reader, int status)
{
    const auto* warning = status == ARCHIVE_WARN ? archive_error_string(reader) : nullptr;
    return warning != nullptr && detail::isNameConversionWarning(warning);
}

QString memberIdentity(archive_entry* entry)
{
    const auto* utf8 = archive_entry_pathname_utf8(entry);
    return archiveMemberKey(QString::fromUtf8(utf8 ? utf8 : archive_entry_pathname(entry)));
}

} // namespace archive_members
} // namespace motrack
