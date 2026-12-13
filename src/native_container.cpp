#include "native_container.hpp"

#include "tracker_archive.hpp"
#include "workspace_storage.hpp"

#include <QByteArrayView>
#include <QFileDevice>
#include <QIODevice>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

constexpr qsizetype END_BYTES = 22;
constexpr qsizetype ZIP64_LOCATOR_BYTES = 20;
constexpr qsizetype ZIP64_END_BYTES = 56;
constexpr qsizetype CENTRAL_BYTES = 46;
constexpr qsizetype LOCAL_BYTES = 30;
constexpr quint64 MAX_EXTRA_BYTES = 0xffff;
constexpr quint64 MIN_DESCRIPTOR_BYTES = 12; // For a size of up to 32 bits.
constexpr quint64 MIN_WIDE_DESCRIPTOR_BYTES = 20;
constexpr quint64 MAX_DESCRIPTOR_BYTES = 24;

constexpr quint32 END_SIGNATURE = 0x06054b50;
constexpr quint32 ZIP64_LOCATOR_SIGNATURE = 0x07064b50;
constexpr quint32 ZIP64_END_SIGNATURE = 0x06064b50;
constexpr quint32 CENTRAL_SIGNATURE = 0x02014b50;
constexpr quint32 LOCAL_SIGNATURE = 0x04034b50;
constexpr quint32 DESCRIPTOR_SIGNATURE = 0x08074b50;

constexpr quint16 DESCRIPTOR_FLAG = 0x0008;
constexpr quint16 UTF8_FLAG = 0x0800;        // It means nothing here, since every name is ASCII.
constexpr quint16 ENCRYPTION_FLAGS = 0x2041; // Encrypted, strongly encrypted, and masked header values.
constexpr quint16 ZIP64_FIELD = 0x0001;
constexpr quint16 STRONG_ENCRYPTION_FIELD = 0x0017;
constexpr quint16 AES_FIELD = 0x9901;

/// A 32-bit field with this value means that the number is in the ZIP64 field.
constexpr quint32 IN_ZIP64 = 0xffffffff;

constexpr qint64 SAVE_ID_BYTES = 36;
constexpr quint64 MAX_ENTRIES = quint64{2} + MAX_CONTAINER_ARCHIVES + MAX_CONTAINER_MEDIA;
constexpr qsizetype BLOCK_BYTES = qsizetype{1024} * 1024;

constexpr std::string_view DAMAGED_DIRECTORY = "its list of contents is damaged or incomplete";
constexpr std::string_view TOO_MANY = "it has too many files inside";
constexpr std::string_view ARCHIVES_TOO_LARGE = "the Tracker files inside are too large";
constexpr std::string_view ENCRYPTED = "a file inside is encrypted";
constexpr std::string_view OVERLAP = "the files inside overlap";
constexpr std::string_view UNREADABLE = "it could not be read";
constexpr std::string_view DAMAGED_PROJECT = "its project data is damaged";
constexpr std::string_view UNEXPLAINED = "it has unknown data between the files inside";

std::string refusal(std::string_view reason)
{
    return "This MoTrack project file cannot be opened: " + std::string(reason) + ".";
}

[[noreturn]] void refuse(std::string_view reason)
{
    throw ProjectError(refusal(reason));
}

[[noreturn]] void failToRead()
{
    throw ContainerReadError(refusal(UNREADABLE));
}

void require(bool valid, std::string_view reason)
{
    if (!valid)
    {
        refuse(reason);
    }
}

void requireRunning(const std::atomic_bool* cancelled)
{
    if (cancelled != nullptr && cancelled->load())
    {
        throw ProjectError("The reading of the project file was canceled.");
    }
}

/// The caller checks that `bytes` holds the number.
template <typename Number> Number number(QByteArrayView bytes, qsizetype offset)
{
    return qFromLittleEndian<Number>(bytes.sliced(offset, sizeof(Number)).data());
}

/// Nothing if the file is shorter now. The caller checks first that the bytes are inside the file, and so bounds the
/// memory.
std::optional<QByteArray> readAt(QIODevice& input, quint64 offset, qsizetype size, const std::atomic_bool* cancelled)
{
    auto bytes = detail::readPart(input, static_cast<qint64>(offset), size, cancelled);
    return bytes.size() == size ? std::optional(std::move(bytes)) : std::nullopt;
}

/// For what the file cannot be opened without.
QByteArray readNeeded(QIODevice& input, quint64 offset, qsizetype size, const std::atomic_bool* cancelled)
{
    auto bytes = readAt(input, offset, size, cancelled);
    if (!bytes)
    {
        refuse(UNREADABLE);
    }
    return std::move(*bytes);
}

quint32 crc32(QByteArrayView bytes)
{
    static constexpr auto TABLE = []
    {
        std::array<quint32, 256> values{};
        for (quint32 i = 0; i < values.size(); ++i)
        {
            auto value = i;
            for (int bit = 0; bit < 8; ++bit)
            {
                value = (value >> 1U) ^ ((value & 1U) != 0 ? 0xedb88320U : 0U);
            }
            values[i] = value;
        }
        return values;
    }();
    quint32 crc = 0xffffffffU;
    for (const auto byte : bytes)
    {
        crc = (crc >> 8U) ^ TABLE[(crc ^ static_cast<unsigned char>(byte)) & 0xffU];
    }
    return crc ^ 0xffffffffU;
}

/// The `n` of a name, if it is written as the writer writes it and is less than `limit`.
std::optional<int> canonicalIndex(QByteArrayView digits, int limit)
{
    // Nine digits always fit in an int.
    if (digits.isEmpty() || digits.size() > 9 || (digits.size() > 1 && digits.front() == '0') ||
        !std::ranges::all_of(digits, [](char digit) { return digit >= '0' && digit <= '9'; }))
    {
        return std::nullopt;
    }
    int index = 0;
    for (const auto digit : digits)
    {
        index = (index * 10) + (digit - '0');
    }
    require(index < limit, TOO_MANY);
    return index;
}

/// An entry with only its name, kind and index.
ContainerEntry entryNamed(QByteArrayView name)
{
    constexpr QByteArrayView ARCHIVE_START("tracker/");
    constexpr QByteArrayView ARCHIVE_END(".trz");
    constexpr QByteArrayView MEDIA_START("media/");
    ContainerEntry entry;
    entry.name = name.toByteArray();
    if (name == QByteArrayView("save"))
    {
        entry.kind = ContainerEntryKind::Save;
        return entry;
    }
    if (name == QByteArrayView("project.json"))
    {
        entry.kind = ContainerEntryKind::ProjectJson;
        return entry;
    }
    std::optional<int> index;
    if (name.startsWith(ARCHIVE_START) && name.endsWith(ARCHIVE_END))
    {
        entry.kind = ContainerEntryKind::Archive;
        index = canonicalIndex(name.sliced(ARCHIVE_START.size()).chopped(ARCHIVE_END.size()), MAX_CONTAINER_ARCHIVES);
    }
    else if (name.startsWith(MEDIA_START))
    {
        entry.kind = ContainerEntryKind::Media;
        index = canonicalIndex(name.sliced(MEDIA_START.size()), MAX_CONTAINER_MEDIA);
    }
    if (!index)
    {
        refuse("it has an unknown file inside");
    }
    entry.index = *index;
    return entry;
}

struct ExtraFields
{
    bool valid = false; ///< The fields fill their space exactly, and the ZIP64 field has exactly the numbers it must have.
    bool encrypted = false;
};

/// Reads the extra fields of a header. Each of `numbers` that is IN_ZIP64 is replaced by the next one in the ZIP64 field.
/// Without that field it stays, because the pinned libarchive writes a position of exactly 0xffffffff like this.
ExtraFields readExtraFields(QByteArrayView extra, std::initializer_list<quint64*> numbers)
{
    ExtraFields result;
    bool hasZip64 = false;
    while (!extra.isEmpty())
    {
        if (extra.size() < 4 || number<quint16>(extra, 2) > extra.size() - 4)
        {
            return result;
        }
        const auto id = number<quint16>(extra, 0);
        auto value = extra.sliced(4, number<quint16>(extra, 2));
        extra = extra.sliced(4 + value.size());
        result.encrypted = result.encrypted || id == STRONG_ENCRYPTION_FIELD || id == AES_FIELD;
        if (id != ZIP64_FIELD)
        {
            continue;
        }
        if (hasZip64)
        {
            return result;
        }
        hasZip64 = true;
        for (auto* const target : numbers)
        {
            if (*target != IN_ZIP64)
            {
                continue;
            }
            if (value.size() < 8)
            {
                return result;
            }
            *target = number<quint64>(value, 0);
            value = value.sliced(8);
        }
        if (!value.isEmpty())
        {
            return result;
        }
    }
    result.valid = true;
    return result;
}

struct DirectoryRange
{
    quint64 offset = 0;
    quint64 size = 0;
    quint64 count = 0;
};

/// Finds the central directory. There is no comment, so the end record is at the end of the file and cannot be mistaken.
DirectoryRange findDirectory(QIODevice& input, quint64 fileSize, const std::atomic_bool* cancelled)
{
    require(fileSize >= END_BYTES, DAMAGED_DIRECTORY);
    constexpr qsizetype ALL_END_BYTES = ZIP64_END_BYTES + ZIP64_LOCATOR_BYTES + END_BYTES;
    const auto tailBytes = static_cast<qsizetype>(std::min<quint64>(fileSize, ALL_END_BYTES));
    const auto tail = readNeeded(input, fileSize - static_cast<quint64>(tailBytes), tailBytes, cancelled);
    const auto end = QByteArrayView(tail).last(END_BYTES);
    require(number<quint32>(end, 0) == END_SIGNATURE, DAMAGED_DIRECTORY);
    require(number<quint16>(end, 20) == 0, DAMAGED_DIRECTORY);
    require(number<quint16>(end, 4) == 0 && number<quint16>(end, 6) == 0, DAMAGED_DIRECTORY);
    quint64 countHere = number<quint16>(end, 8);
    DirectoryRange range{.offset = number<quint32>(end, 16), .size = number<quint32>(end, 12), .count = number<quint16>(end, 10)};
    auto directoryEnd = fileSize - END_BYTES;
    if (tail.size() == ALL_END_BYTES && number<quint32>(tail, ZIP64_END_BYTES) == ZIP64_LOCATOR_SIGNATURE)
    {
        directoryEnd = fileSize - ALL_END_BYTES;
        const auto locator = QByteArrayView(tail).sliced(ZIP64_END_BYTES, ZIP64_LOCATOR_BYTES);
        require(number<quint32>(locator, 4) == 0 && number<quint32>(locator, 16) == 1, DAMAGED_DIRECTORY);
        require(number<quint64>(locator, 8) == directoryEnd, DAMAGED_DIRECTORY);
        const auto zip64 = QByteArrayView(tail).first(ZIP64_END_BYTES);
        // A longer record would be version 2, which is for encrypted directories.
        require(number<quint32>(zip64, 0) == ZIP64_END_SIGNATURE && number<quint64>(zip64, 4) == ZIP64_END_BYTES - 12, DAMAGED_DIRECTORY);
        require(number<quint32>(zip64, 16) == 0 && number<quint32>(zip64, 20) == 0, DAMAGED_DIRECTORY);
        // The end record has the same number, or the highest one that fits if that is too small.
        const auto widen = [](quint64& value, quint64 wide, quint64 highest)
        {
            require(value == std::min(wide, highest), DAMAGED_DIRECTORY);
            value = wide;
        };
        widen(countHere, number<quint64>(zip64, 24), 0xffff);
        widen(range.count, number<quint64>(zip64, 32), 0xffff);
        widen(range.size, number<quint64>(zip64, 40), 0xffffffff);
        widen(range.offset, number<quint64>(zip64, 48), 0xffffffff);
    }
    require(countHere == range.count, DAMAGED_DIRECTORY);
    require(range.count <= MAX_ENTRIES, TOO_MANY);
    require(range.size <= MAX_CONTAINER_DIRECTORY_BYTES, "its list of contents is too large");
    require(range.offset <= directoryEnd && range.size == directoryEnd - range.offset, DAMAGED_DIRECTORY);
    return range;
}

struct DirectoryEntry
{
    ContainerEntry entry;
    quint64 offset = 0; ///< Of the local header.
    quint64 size = 0;
    quint16 flags = 0;
};

std::vector<DirectoryEntry> readEntries(QIODevice& input, const DirectoryRange& range, const std::atomic_bool* cancelled)
{
    const auto bytes = readNeeded(input, range.offset, static_cast<qsizetype>(range.size), cancelled);
    QByteArrayView rest(bytes);
    std::vector<DirectoryEntry> entries;
    entries.reserve(static_cast<std::size_t>(range.count));
    for (quint64 i = 0; i < range.count; ++i)
    {
        require(rest.size() >= CENTRAL_BYTES && number<quint32>(rest, 0) == CENTRAL_SIGNATURE, DAMAGED_DIRECTORY);
        const auto fixed = rest.first(CENTRAL_BYTES);
        const qsizetype nameSize = number<quint16>(fixed, 28);
        const qsizetype extraSize = number<quint16>(fixed, 30);
        require(nameSize + extraSize <= rest.size() - CENTRAL_BYTES, DAMAGED_DIRECTORY);
        const auto name = rest.sliced(CENTRAL_BYTES, nameSize);
        const auto extra = rest.sliced(CENTRAL_BYTES + nameSize, extraSize);
        rest = rest.sliced(CENTRAL_BYTES + nameSize + extraSize);
        require(number<quint16>(fixed, 32) == 0, DAMAGED_DIRECTORY); // A comment. MoTrack writes none.
        require(number<quint16>(fixed, 34) == 0, DAMAGED_DIRECTORY); // Another disk.

        const auto flags = number<quint16>(fixed, 8);
        require((flags & ENCRYPTION_FLAGS) == 0, ENCRYPTED);
        require((flags & ~(DESCRIPTOR_FLAG | UTF8_FLAG)) == 0, DAMAGED_DIRECTORY);
        quint64 stored = number<quint32>(fixed, 20);
        quint64 size = number<quint32>(fixed, 24);
        quint64 offset = number<quint32>(fixed, 42);
        const auto fields = readExtraFields(extra, {&size, &stored, &offset});
        require(!fields.encrypted, ENCRYPTED);
        require(fields.valid, DAMAGED_DIRECTORY);
        require(number<quint16>(fixed, 10) == 0, "a file inside is compressed");
        require(stored == size, DAMAGED_DIRECTORY);

        const auto attributes = number<quint32>(fixed, 38);
        // The Unix file type, or none, whatever system the entry names. Then the DOS bits for a directory and a volume.
        const auto type = attributes >> 28U;
        require((type == 0 || type == 8) && (attributes & 0x18U) == 0, "it has a link or a folder inside");

        DirectoryEntry entry{.entry = entryNamed(name), .offset = offset, .size = size, .flags = flags};
        entry.entry.crc32 = number<quint32>(fixed, 16);
        entries.push_back(std::move(entry));
    }
    require(rest.isEmpty(), DAMAGED_DIRECTORY);
    return entries;
}

void append(QByteArray& bytes, auto value)
{
    std::array<char, sizeof(value)> buffer{};
    qToLittleEndian(value, buffer.data());
    bytes.append(buffer.data(), static_cast<qsizetype>(buffer.size()));
}

/// Each correct data descriptor for an entry: 32 or 64 bits, with or without its signature.
std::vector<QByteArray> descriptors(quint32 crc, quint64 size)
{
    std::vector<QByteArray> result;
    for (const bool wide : {false, true})
    {
        if (!wide && size > 0xffffffff)
        {
            continue;
        }
        QByteArray values;
        append(values, crc);
        for (int i = 0; i < 2; ++i)
        {
            if (wide)
            {
                append(values, size);
            }
            else
            {
                append(values, static_cast<quint32>(size));
            }
        }
        QByteArray withSignature;
        append(withSignature, DESCRIPTOR_SIGNATURE);
        withSignature += values;
        result.push_back(std::move(values));
        result.push_back(std::move(withSignature));
    }
    return result;
}

/// Where the content of an entry starts, or nothing if only this entry is damaged. `room` is what the directory leaves
/// for the extra fields of the local header and for the descriptor. Other bytes in it are damage too, because one wrong
/// bit in the length of the extra fields looks the same. Throws ContainerReadError if the system cannot read it, and
/// otherwise only if the directory alone shows an error.
std::optional<quint64> findData(QIODevice& input, const DirectoryEntry& item, quint64 room, const std::atomic_bool* cancelled)
{
    const bool hasDescriptor = (item.flags & DESCRIPTOR_FLAG) != 0;
    // The directory alone shows that there is no place for the descriptor. So this is not only a damaged entry.
    require(!hasDescriptor || room >= (item.size > 0xffffffff ? MIN_WIDE_DESCRIPTOR_BYTES : MIN_DESCRIPTOR_BYTES), OVERLAP);
    // No header explains more than this, not even a damaged one.
    require(room <= MAX_EXTRA_BYTES + (hasDescriptor ? MAX_DESCRIPTOR_BYTES : 0), UNEXPLAINED);
    const auto& name = item.entry.name;
    const auto header = readAt(input, item.offset, LOCAL_BYTES + name.size(), cancelled);
    if (!header || number<quint32>(*header, 0) != LOCAL_SIGNATURE || number<quint16>(*header, 6) != item.flags ||
        number<quint16>(*header, 8) != 0 || number<quint16>(*header, 26) != name.size() || !header->endsWith(name))
    {
        return std::nullopt;
    }
    const quint64 extraSize = number<quint16>(*header, 28);
    if (extraSize > room)
    {
        return std::nullopt;
    }
    const auto extraOffset = item.offset + static_cast<quint64>(header->size());
    const auto extra = readAt(input, extraOffset, static_cast<qsizetype>(extraSize), cancelled);
    quint64 stored = number<quint32>(*header, 18);
    quint64 size = number<quint32>(*header, 22);
    if (!extra)
    {
        return std::nullopt;
    }
    const auto fields = readExtraFields(*extra, {&size, &stored});
    if (!fields.valid || fields.encrypted)
    {
        return std::nullopt;
    }
    const auto position = extraOffset + extraSize;
    const auto after = room - extraSize;
    if (!hasDescriptor)
    {
        const bool matches = number<quint32>(*header, 14) == item.entry.crc32 && stored == item.size && size == item.size;
        return matches && after == 0 ? std::optional(position) : std::nullopt;
    }
    if (after > MAX_DESCRIPTOR_BYTES)
    {
        return std::nullopt;
    }
    // The header's own sizes and CRC-32 mean nothing then. The descriptor has the real ones.
    const auto found = readAt(input, position + item.size, static_cast<qsizetype>(after), cancelled);
    const bool matches = found && std::ranges::contains(descriptors(item.entry.crc32, item.size), *found);
    return matches ? std::optional(position) : std::nullopt;
}

/// Checks that the entries fill the file up to the directory, and finds the content of each one. There are at least two.
void locateEntries(QIODevice& input, std::vector<DirectoryEntry>& entries, quint64 directoryOffset, const std::atomic_bool* cancelled)
{
    std::ranges::sort(entries, {}, &DirectoryEntry::offset);
    require(entries.front().offset == 0, UNEXPLAINED);
    require(entries.back().offset <= directoryOffset, OVERLAP);
    for (std::size_t i = 0; i < entries.size(); ++i)
    {
        auto& item = entries[i];
        const auto next = i + 1 < entries.size() ? entries[i + 1].offset : directoryOffset;
        // Subtract only what was compared first, so that nothing can overflow. The offsets are sorted.
        const auto space = next - item.offset;
        const auto headerSize = static_cast<quint64>(LOCAL_BYTES + item.entry.name.size());
        require(headerSize <= space && item.size <= space - headerSize, OVERLAP);
        item.entry.size = static_cast<qint64>(item.size);
        try
        {
            if (const auto position = findData(input, item, space - headerSize - item.size, cancelled))
            {
                item.entry.dataPosition = static_cast<qint64>(*position);
            }
        }
        catch (const ContainerReadError&)
        {
            item.entry.unreadable = true;
        }
    }
}

/// Where the content of `save` or `project.json` starts.
quint64 requireData(const ContainerEntry& entry)
{
    if (entry.unreadable)
    {
        failToRead();
    }
    if (!entry.dataPosition)
    {
        refuse(DAMAGED_PROJECT);
    }
    return static_cast<quint64>(*entry.dataPosition);
}

/// The whole content of `save` or `project.json`. Their sizes were checked with the directory.
QByteArray readContent(QIODevice& input, const ContainerEntry& entry, const std::atomic_bool* cancelled)
{
    return readNeeded(input, requireData(entry), static_cast<qsizetype>(entry.size), cancelled);
}

} // namespace

QByteArray detail::readPart(QIODevice& input, qint64 offset, qint64 size, const std::atomic_bool* cancelled)
{
    requireRunning(cancelled);
    if (!input.seek(offset)) // This also clears an earlier error of a file.
    {
        failToRead();
    }
    const auto* const file = qobject_cast<const QFileDevice*>(&input);
    QByteArray bytes(size, Qt::Uninitialized);
    qint64 done = 0;
    while (done < size)
    {
        const auto count = input.read(bytes.data() + done, std::min<qint64>(BLOCK_BYTES, size - done));
        requireRunning(cancelled);
        // As in detail::readBytes() of the movie reader: Qt can return the bytes of a read that failed, with the error set,
        // and a read of nothing before the end is a failure too. The file can be shorter now, so its size is asked again.
        if (count < 0 || (file != nullptr && file->error() != QFileDevice::NoError) || (count == 0 && offset + done < input.size()))
        {
            failToRead();
        }
        if (count == 0)
        {
            break;
        }
        done += count;
    }
    bytes.truncate(done);
    return bytes;
}

std::optional<QUuid> readFirstSaveId(QIODevice& input, const std::atomic_bool* cancelled)
{
    const QByteArrayView name("save");
    const auto start = detail::readPart(input, 0, LOCAL_BYTES + name.size(), cancelled);
    if (start.size() != LOCAL_BYTES + name.size() || number<quint32>(start, 0) != LOCAL_SIGNATURE ||
        (number<quint16>(start, 6) & ENCRYPTION_FLAGS) != 0 || number<quint16>(start, 8) != 0 ||
        number<quint16>(start, 26) != name.size() || !start.endsWith(name))
    {
        return std::nullopt;
    }
    const auto text = detail::readPart(input, start.size() + number<quint16>(start, 28), SAVE_ID_BYTES, cancelled);
    const auto id = QUuid::fromString(QLatin1StringView(text));
    return id.isNull() || id.toByteArray(QUuid::WithoutBraces) != text ? std::nullopt : std::optional(id);
}

bool isContainer(QIODevice& input, const std::atomic_bool* cancelled)
{
    const QByteArrayView name("save");
    const auto start = detail::readPart(input, 0, LOCAL_BYTES + name.size(), cancelled);
    // With the length of the name, because the first file of another ZIP can be `save.txt`.
    if (start.size() == LOCAL_BYTES + name.size() && number<quint32>(start, 0) == LOCAL_SIGNATURE &&
        number<quint16>(start, 26) == name.size() && start.endsWith(name))
    {
        return true;
    }
    try
    {
        const auto entries = readEntries(input, findDirectory(input, static_cast<quint64>(input.size()), cancelled), cancelled);
        return std::ranges::any_of(entries, [](const DirectoryEntry& item) { return item.entry.kind == ContainerEntryKind::Save; });
    }
    catch (const ContainerReadError&)
    {
        throw;
    }
    catch (const ProjectError&)
    {
        requireRunning(cancelled);
        return false;
    }
}

QUuid readContainerSaveId(QIODevice& input, const ContainerDirectory& directory, const std::atomic_bool* cancelled)
{
    const auto text = readContent(input, directory.save, cancelled);
    require(crc32(text) == directory.save.crc32, DAMAGED_PROJECT);
    const auto id = QUuid::fromString(QLatin1StringView(text));
    require(!id.isNull() && id.toByteArray(QUuid::WithoutBraces) == text, "its save ID is not valid");
    return id;
}

QByteArray readContainerProject(QIODevice& input, const ContainerDirectory& directory, const std::atomic_bool* cancelled)
{
    return readContent(input, directory.project, cancelled);
}

ContainerDirectory readContainerDirectory(QIODevice& input, const std::atomic_bool* cancelled)
{
    require(input.isReadable() && !input.isSequential() && !input.isTextModeEnabled(), UNREADABLE);
    const auto range = findDirectory(input, static_cast<quint64>(input.size()), cancelled);
    auto entries = readEntries(input, range, cancelled);

    const auto order = [](const DirectoryEntry& item)
    {
        return std::pair(item.entry.kind, item.entry.index);
    };
    std::ranges::sort(entries, {}, order);
    require(std::ranges::adjacent_find(entries, {}, order) == entries.end(), "a file inside is there twice");
    const auto count = [&entries](ContainerEntryKind kind)
    {
        return std::ranges::count(entries, kind, [](const DirectoryEntry& item) { return item.entry.kind; });
    };
    require(count(ContainerEntryKind::Save) == 1 && count(ContainerEntryKind::ProjectJson) == 1, "its project data is missing");

    quint64 archiveBytes = 0;
    for (const auto& item : entries)
    {
        if (item.entry.kind == ContainerEntryKind::Archive)
        {
            // Compared before it is added, so the sum cannot overflow.
            require(item.size <= MAX_TRACKER_ARCHIVE_BYTES, ARCHIVES_TOO_LARGE);
            archiveBytes += item.size;
            require(archiveBytes <= MAX_CONTAINER_ARCHIVE_BYTES, ARCHIVES_TOO_LARGE);
        }
    }

    locateEntries(input, entries, range.offset, cancelled);
    std::ranges::sort(entries, {}, order);
    ContainerDirectory result;
    result.archives.reserve(static_cast<std::size_t>(count(ContainerEntryKind::Archive)));
    result.media.reserve(static_cast<std::size_t>(count(ContainerEntryKind::Media)));
    for (auto& item : entries)
    {
        switch (item.entry.kind)
        {
        case ContainerEntryKind::Save:
            result.save = std::move(item.entry);
            break;
        case ContainerEntryKind::Archive:
            require(std::cmp_equal(item.entry.index, result.archives.size()), "a Tracker file inside is missing");
            result.archives.push_back(std::move(item.entry));
            break;
        case ContainerEntryKind::Media:
            result.media.push_back(std::move(item.entry));
            break;
        case ContainerEntryKind::ProjectJson:
            result.project = std::move(item.entry);
            break;
        }
    }
    std::ignore = requireData(result.project);
    require(result.save.size == SAVE_ID_BYTES, "its save ID is not valid");
    require(result.project.size <= MAX_WORKSPACE_JSON_BYTES, "its project data is too large");
    result.saveId = readContainerSaveId(input, result, cancelled);
    return result;
}

} // namespace motrack
