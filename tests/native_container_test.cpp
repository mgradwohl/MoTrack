#include "native_container.hpp"

#include "archive_fixture.hpp"
#include "legacy_project.hpp"
#include "tracker_archive.hpp"
#include "utf8_thread_locale.hpp"
#include "workspace_storage.hpp"

#include <QFile>
#include <QIODevice>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QtEndian>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <archive.h>
#include <archive_entry.h>

namespace
{

using motrack::ContainerDirectory;
using motrack::ContainerEntryKind;

constexpr auto SAVE_ID = "0f8fad5b-d9cb-469f-a165-70867728950e";
constexpr auto PROJECT = R"({"format":"MoTrack","version":8})";
constexpr quint64 FOUR_GIB = quint64{1} << 32U;

void put(QByteArray& bytes, auto value)
{
    std::array<char, sizeof(value)> buffer{};
    qToLittleEndian(value, buffer.data());
    bytes.append(buffer.data(), static_cast<qsizetype>(buffer.size()));
}

quint32 crcOf(const QByteArray& bytes)
{
    quint32 crc = 0xffffffffU;
    for (const auto byte : bytes)
    {
        crc ^= static_cast<unsigned char>(byte);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc >> 1U) ^ ((crc & 1U) != 0 ? 0xedb88320U : 0U);
        }
    }
    return crc ^ 0xffffffffU;
}

/// A seekable file in memory. Only some pieces are stored, and all other bytes are 0. So it can be larger than 4 GiB on
/// every platform. It counts the reads, and can do something at each one.
class SparseDevice final : public QIODevice
{
  public:
    std::map<qint64, QByteArray> pieces;
    qint64 length = 0;
    int reads = 0;
    std::function<bool(int)> onRead; ///< Gets the number of the read, from 1. False makes it fail.
    bool sequential = false;

    void add(const QByteArray& bytes)
    {
        if (!bytes.isEmpty())
        {
            pieces.emplace(length, bytes);
        }
        length += bytes.size();
    }
    [[nodiscard]] qint64 size() const override
    {
        return length;
    }
    [[nodiscard]] bool isSequential() const override
    {
        return sequential;
    }

  protected:
    qint64 readData(char* data, qint64 maximum) override
    {
        ++reads;
        if (onRead && !onRead(reads))
        {
            return -1;
        }
        const auto start = pos();
        const auto count = (std::min)(maximum, length - start);
        if (count <= 0)
        {
            return 0;
        }
        std::memset(data, 0, static_cast<std::size_t>(count));
        auto piece = pieces.upper_bound(start);
        if (piece != pieces.begin())
        {
            --piece;
        }
        for (; piece != pieces.end() && piece->first < start + count; ++piece)
        {
            const auto first = (std::max)(start, piece->first);
            const auto last = (std::min)(start + count, piece->first + piece->second.size());
            if (first < last)
            {
                std::memcpy(
                    data + (first - start), piece->second.constData() + (first - piece->first), static_cast<std::size_t>(last - first));
            }
        }
        return count;
    }
    qint64 writeData(const char* /*data*/, qint64 /*size*/) override
    {
        return -1;
    }
};

enum class Descriptor : std::uint8_t
{
    None,
    Short,
    ShortSigned,
    Long,
    LongSigned
};

QByteArray descriptorBytes(Descriptor form, quint32 crc, quint64 size)
{
    QByteArray bytes;
    if (form == Descriptor::None)
    {
        return bytes;
    }
    if (form == Descriptor::ShortSigned || form == Descriptor::LongSigned)
    {
        put(bytes, quint32{0x08074b50});
    }
    put(bytes, crc);
    for (int i = 0; i < 2; ++i)
    {
        if (form == Descriptor::Short || form == Descriptor::ShortSigned)
        {
            put(bytes, static_cast<quint32>(size));
        }
        else
        {
            put(bytes, size);
        }
    }
    return bytes;
}

QByteArray extraField(quint16 id, const QByteArray& value)
{
    QByteArray bytes;
    put(bytes, id);
    put(bytes, static_cast<quint16>(value.size()));
    return bytes + value;
}

QByteArray zip64Field(const std::vector<quint64>& values)
{
    QByteArray bytes;
    for (const auto value : values)
    {
        put(bytes, value);
    }
    return extraField(0x0001, bytes);
}

struct Header
{
    quint32 signature = 0;
    quint16 flags = 0;
    quint16 method = 0;
    quint32 crc = 0;
    quint32 stored = 0;
    quint32 size = 0;
    QByteArray name;
    QByteArray extra;
    std::optional<quint16> extraSize; ///< Instead of the real one.
};

struct Member
{
    QByteArray content;
    quint64 zeros = 0; ///< More content that is not stored by the test. The CRC-32 is then only a made-up number.
    Header local;
    Header central;
    QByteArray descriptor;
    QByteArray after; ///< Other bytes before the next entry.
    quint16 commentSize = 0;
    quint16 disk = 0;
    quint32 attributes = 0100600U << 16U;
    quint32 offset = 0;
};

Member member(const QByteArray& name, const QByteArray& content, Descriptor form = Descriptor::None, quint64 zeros = 0)
{
    Member result{.content = content, .zeros = zeros};
    const auto size = static_cast<quint64>(content.size()) + zeros;
    const bool wide = size >= 0xffffffffU;
    result.central = {.signature = 0x02014b50,
                      .flags = static_cast<quint16>(form == Descriptor::None ? 0 : 8),
                      .crc = crcOf(content),
                      .stored = wide ? 0xffffffffU : static_cast<quint32>(size),
                      .size = wide ? 0xffffffffU : static_cast<quint32>(size),
                      .name = name};
    if (wide)
    {
        result.central.extra = zip64Field({size, size});
    }
    result.local = result.central;
    result.local.signature = 0x04034b50;
    if (form != Descriptor::None)
    {
        result.local.crc = result.local.stored = result.local.size = 0;
        result.local.extra = wide ? zip64Field({}) : QByteArray(); // As libarchive writes it.
    }
    result.descriptor = descriptorBytes(form, result.central.crc, size);
    return result;
}

struct Zip64End
{
    quint32 signature = 0x06064b50;
    quint64 recordSize = 44;
    quint32 disk = 0;
    quint32 directoryDisk = 0;
    quint64 countHere = 0;
    quint64 count = 0;
    quint64 size = 0;
    quint64 offset = 0;
    quint32 locatorSignature = 0x07064b50;
    quint32 locatorDisk = 0;
    quint64 locatorOffset = 0;
    quint32 disks = 1;
};

/// Every field of a ZIP. `seal` fills in the positions, and a test can then make any of them wrong.
struct Zip
{
    QByteArray before;
    std::vector<Member> members;
    QByteArray beforeDirectory;
    QByteArray afterDirectory;
    bool useZip64 = false;
    Zip64End zip64;
    quint32 endSignature = 0x06054b50;
    quint16 disk = 0;
    quint16 directoryDisk = 0;
    quint16 countHere = 0;
    quint16 count = 0;
    quint32 size = 0;
    quint32 offset = 0;
    quint16 commentSize = 0;
    QByteArray after;
};

quint64 localBytes(const Member& item)
{
    return 30 +
           static_cast<quint64>(item.local.name.size() + item.local.extra.size() + item.content.size() + item.descriptor.size() +
                                item.after.size()) +
           item.zeros;
}

Zip seal(Zip zip)
{
    auto position = static_cast<quint64>(zip.before.size());
    quint64 directory = 0;
    for (auto& item : zip.members)
    {
        item.offset = static_cast<quint32>(std::min<quint64>(position, 0xffffffffU));
        if (position > 0xffffffffU)
        {
            // The position comes after the sizes, in the same field.
            const bool wide = item.central.size == 0xffffffffU;
            auto& extra = item.central.extra;
            QByteArray values = wide ? extra.sliced(4) : QByteArray();
            put(values, position);
            extra = extraField(0x0001, values);
        }
        position += localBytes(item);
        directory += 46 + static_cast<quint64>(item.central.name.size() + item.central.extra.size());
    }
    position += static_cast<quint64>(zip.beforeDirectory.size());
    const auto count = zip.members.size();
    zip.useZip64 = zip.useZip64 || position > 0xffffffffU;
    zip.countHere = zip.count = static_cast<quint16>(std::min<std::size_t>(count, 0xffff));
    zip.size = static_cast<quint32>(directory);
    zip.offset = static_cast<quint32>(std::min<quint64>(position, 0xffffffffU));
    zip.zip64.countHere = zip.zip64.count = count;
    zip.zip64.size = directory;
    zip.zip64.offset = position;
    zip.zip64.locatorOffset = position + directory;
    return zip;
}

QByteArray headerBytes(const Header& header)
{
    QByteArray bytes;
    put(bytes, quint16{20});
    put(bytes, header.flags);
    put(bytes, header.method);
    put(bytes, quint32{0});
    put(bytes, header.crc);
    put(bytes, header.stored);
    put(bytes, header.size);
    put(bytes, static_cast<quint16>(header.name.size()));
    put(bytes, header.extraSize.value_or(static_cast<quint16>(header.extra.size())));
    return bytes;
}

std::unique_ptr<SparseDevice> write(const Zip& zip)
{
    auto device = std::make_unique<SparseDevice>();
    device->add(zip.before);
    for (const auto& item : zip.members)
    {
        QByteArray local;
        put(local, item.local.signature);
        device->add(local + headerBytes(item.local) + item.local.name + item.local.extra + item.content);
        device->length += static_cast<qint64>(item.zeros);
        device->add(item.descriptor + item.after);
    }
    device->add(zip.beforeDirectory);
    QByteArray end;
    for (const auto& item : zip.members)
    {
        put(end, item.central.signature);
        put(end, quint16{(3U << 8U) + 20U});
        end += headerBytes(item.central);
        put(end, item.commentSize);
        put(end, item.disk);
        put(end, quint16{0});
        put(end, item.attributes);
        put(end, item.offset);
        end += item.central.name + item.central.extra;
    }
    end += zip.afterDirectory;
    if (zip.useZip64)
    {
        put(end, zip.zip64.signature);
        put(end, zip.zip64.recordSize);
        put(end, quint16{45});
        put(end, quint16{45});
        put(end, zip.zip64.disk);
        put(end, zip.zip64.directoryDisk);
        put(end, zip.zip64.countHere);
        put(end, zip.zip64.count);
        put(end, zip.zip64.size);
        put(end, zip.zip64.offset);
        put(end, zip.zip64.locatorSignature);
        put(end, zip.zip64.locatorDisk);
        put(end, zip.zip64.locatorOffset);
        put(end, zip.zip64.disks);
    }
    put(end, zip.endSignature);
    put(end, zip.disk);
    put(end, zip.directoryDisk);
    put(end, zip.countHere);
    put(end, zip.count);
    put(end, zip.size);
    put(end, zip.offset);
    put(end, zip.commentSize);
    device->add(end + zip.after);
    device->open(QIODevice::ReadOnly | QIODevice::Unbuffered);
    return device;
}

constexpr std::size_t SAVE = 0;
constexpr std::size_t ARCHIVE = 1;
constexpr std::size_t MEDIA = 2;
constexpr std::size_t PROJECT_JSON = 3;

Zip sample(Descriptor form = Descriptor::None)
{
    return {.members = {member("save", SAVE_ID, form),
                        member("tracker/0.trz", "an archive", form),
                        member("media/0", "a movie", form),
                        member("project.json", PROJECT, form)}};
}

/// The message of the refusal, or empty.
std::string refusal(QIODevice& device)
{
    try
    {
        static_cast<void>(motrack::readContainerDirectory(device));
    }
    catch (const motrack::ProjectError& error)
    {
        return error.what();
    }
    return {};
}

std::string refusal(const Zip& zip)
{
    return refusal(*write(zip));
}

ContainerDirectory read(const Zip& zip)
{
    return motrack::readContainerDirectory(*write(zip));
}

QByteArray contentAt(QIODevice& device, const motrack::ContainerEntry& entry)
{
    return entry.dataPosition && device.seek(*entry.dataPosition) ? device.read(entry.size) : QByteArray("damaged");
}

void expectSample(QIODevice& device)
{
    const auto directory = motrack::readContainerDirectory(device);
    EXPECT_EQ(directory.saveId.toByteArray(QUuid::WithoutBraces), SAVE_ID);
    EXPECT_EQ(directory.save.name, "save");
    EXPECT_EQ(directory.project.name, "project.json");
    EXPECT_EQ(directory.project.kind, ContainerEntryKind::ProjectJson);
    ASSERT_EQ(directory.archives.size(), 1U);
    ASSERT_EQ(directory.media.size(), 1U);
    const auto& archive = directory.archives.front();
    EXPECT_EQ(archive.name, "tracker/0.trz");
    EXPECT_EQ(archive.kind, ContainerEntryKind::Archive);
    EXPECT_EQ(archive.index, 0);
    EXPECT_EQ(contentAt(device, archive), "an archive");
    const auto& media = directory.media.front();
    EXPECT_EQ(media.name, "media/0");
    EXPECT_EQ(media.kind, ContainerEntryKind::Media);
    EXPECT_EQ(media.size, 7);
    EXPECT_EQ(media.crc32, crcOf("a movie"));
    EXPECT_EQ(contentAt(device, media), "a movie");
    EXPECT_EQ(motrack::readContainerProject(device, directory), PROJECT);
    EXPECT_EQ(motrack::readContainerSaveId(device, directory), directory.saveId);
}

struct Case
{
    const char* name;
    std::function<void(Zip&)> before; ///< Before the positions are filled in, so they stay right.
    std::function<void(Zip&)> after;
    const char* message;
};

/// Each case must give its own message, so that another rule cannot hide one that is missing.
void expectRefused(const std::vector<Case>& cases, Descriptor form = Descriptor::None)
{
    for (const auto& item : cases)
    {
        SCOPED_TRACE(item.name);
        auto zip = sample(form);
        ASSERT_EQ(refusal(seal(zip)), "");
        if (item.before)
        {
            item.before(zip);
        }
        zip = seal(zip);
        if (item.after)
        {
            item.after(zip);
        }
        const auto message = refusal(zip);
        EXPECT_NE(message.find(item.message), std::string::npos) << "got: " << message;
    }
}

constexpr auto DIRECTORY = "list of contents is damaged";
constexpr auto OVERLAP = "overlap";
constexpr auto UNEXPLAINED = "unknown data between";
constexpr auto PROJECT_DAMAGED = "its project data is damaged";

TEST(NativeContainer, ReadsEveryFormOfEntry)
{
    for (const auto form : {Descriptor::None, Descriptor::Short, Descriptor::ShortSigned, Descriptor::Long, Descriptor::LongSigned})
    {
        SCOPED_TRACE(static_cast<int>(form));
        expectSample(*write(seal(sample(form))));
        auto zip = sample(form);
        zip.useZip64 = true;
        expectSample(*write(seal(zip)));
    }
}

TEST(NativeContainer, ReadsWhatTheWritersLibarchiveWrites)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("stored.motrack");
    ASSERT_TRUE(motrack::test::writeArchive(path,
                                            {{.name = "save", .bytes = SAVE_ID},
                                             {.name = "tracker/0.trz", .bytes = "an archive"},
                                             {.name = "media/0", .bytes = "a movie"},
                                             {.name = "project.json", .bytes = PROJECT}}));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto head = file.read(30);
    // The case happened: the entry has a data descriptor, and the local header has no sizes and no CRC-32.
    EXPECT_NE(qFromLittleEndian<quint16>(head.constData() + 6) & 8U, 0U);
    EXPECT_EQ(head.sliced(14, 12), QByteArray(12, '\0'));
    expectSample(file);
}

TEST(NativeContainer, TheOrderOfTheEntriesDoesNotMatter)
{
    auto zip = sample();
    std::ranges::reverse(zip.members);
    expectSample(*write(seal(zip)));
    // Nor does the order of the directory, which can differ from the one of the entries.
    auto sealed = seal(sample());
    std::swap(sealed.members[SAVE].central, sealed.members[PROJECT_JSON].central);
    std::swap(sealed.members[SAVE].offset, sealed.members[PROJECT_JSON].offset);
    expectSample(*write(sealed));
}

TEST(NativeContainer, SortsByNumberAndAllowsGapsOnlyForMedia)
{
    Zip zip{.members = {member("save", SAVE_ID), member("project.json", PROJECT)}};
    for (const auto* const name : {"media/10", "tracker/1.trz", "media/9", "media/0", "tracker/0.trz"})
    {
        zip.members.push_back(member(name, name));
    }
    const auto device = write(seal(zip));
    const auto directory = motrack::readContainerDirectory(*device);
    std::vector<int> media;
    std::ranges::transform(directory.media, std::back_inserter(media), &motrack::ContainerEntry::index);
    EXPECT_EQ(media, (std::vector{0, 9, 10}));
    ASSERT_EQ(directory.archives.size(), 2U);
    EXPECT_EQ(contentAt(*device, directory.archives[1]), "tracker/1.trz");
    EXPECT_EQ(contentAt(*device, directory.media[2]), "media/10");

    zip.members.back() = member("tracker/2.trz", "x");
    EXPECT_NE(refusal(seal(zip)).find("Tracker file inside is missing"), std::string::npos);
    // Neither kind is needed.
    EXPECT_EQ(refusal(seal({.members = {member("save", SAVE_ID), member("project.json", PROJECT)}})), "");
}

TEST(NativeContainer, RefusesAWrongEndRecord)
{
    expectRefused({
        {.name = "signature", .before = {}, .after = [](Zip& zip) { ++zip.endSignature; }, .message = DIRECTORY},
        {.name = "comment", .before = {}, .after = [](Zip& zip) { zip.commentSize = 1; }, .message = DIRECTORY},
        {.name = "bytes at the end", .before = {}, .after = [](Zip& zip) { zip.after = "x"; }, .message = DIRECTORY},
        {.name = "libarchive's padding", .before = {}, .after = [](Zip& zip) { zip.after = QByteArray(9000, '\0'); }, .message = DIRECTORY},
        {.name = "a real comment", .before = {}, .after = [](Zip& zip) { zip.commentSize = 1, zip.after = "x"; }, .message = DIRECTORY},
        {.name = "disk", .before = {}, .after = [](Zip& zip) { zip.disk = 1; }, .message = DIRECTORY},
        {.name = "directory's disk", .before = {}, .after = [](Zip& zip) { zip.directoryDisk = 1; }, .message = DIRECTORY},
        {.name = "count on this disk", .before = {}, .after = [](Zip& zip) { --zip.countHere; }, .message = DIRECTORY},
        {.name = "count too low", .before = {}, .after = [](Zip& zip) { zip.countHere = --zip.count; }, .message = DIRECTORY},
        {.name = "count too high", .before = {}, .after = [](Zip& zip) { zip.countHere = ++zip.count; }, .message = DIRECTORY},
        {.name = "size", .before = {}, .after = [](Zip& zip) { --zip.size; }, .message = DIRECTORY},
        {.name = "offset", .before = {}, .after = [](Zip& zip) { ++zip.offset; }, .message = DIRECTORY},
        {.name = "offset outside of the file", .before = {}, .after = [](Zip& zip) { zip.offset = 0xfffffffe; }, .message = DIRECTORY},
        // The sum of both wraps around in 32 bits to the right end.
        {.name = "overflow",
         .before = {},
         .after = [](Zip& zip) { zip.offset += zip.size + 1, zip.size = 0xffffffffU; },
         .message = "too large"},
        {.name = "bytes after the directory", .before = {}, .after = [](Zip& zip) { zip.afterDirectory = "x"; }, .message = DIRECTORY},
        // A whole directory that also has the bytes after its entries.
        {.name = "bytes in the directory",
         .before = {},
         .after = [](Zip& zip) { zip.afterDirectory = "x", ++zip.size; },
         .message = DIRECTORY},
        {.name = "no entries", .before = [](Zip& zip) { zip.members.clear(); }, .after = {}, .message = "project data is missing"},
    });
    SparseDevice empty;
    ASSERT_TRUE(empty.open(QIODevice::ReadOnly));
    EXPECT_NE(refusal(empty).find(DIRECTORY), std::string::npos);
    const auto whole = write(seal(sample()));
    --whole->length;
    EXPECT_NE(refusal(*whole).find(DIRECTORY), std::string::npos);
}

TEST(NativeContainer, RefusesAWrongZip64EndRecord)
{
    const auto zip64 = [](Zip& zip)
    {
        zip.useZip64 = true;
    };
    expectRefused({
        {.name = "signature", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.signature; }, .message = DIRECTORY},
        {.name = "record size", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.recordSize; }, .message = DIRECTORY},
        {.name = "disk", .before = zip64, .after = [](Zip& zip) { zip.zip64.disk = 1; }, .message = DIRECTORY},
        {.name = "directory's disk", .before = zip64, .after = [](Zip& zip) { zip.zip64.directoryDisk = 1; }, .message = DIRECTORY},
        {.name = "count on this disk", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.countHere; }, .message = DIRECTORY},
        {.name = "count", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.count; }, .message = DIRECTORY},
        {.name = "size", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.size; }, .message = DIRECTORY},
        {.name = "offset", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.offset; }, .message = DIRECTORY},
        {.name = "both counts differ from the end record",
         .before = zip64,
         .after = [](Zip& zip) { zip.countHere = zip.count = 5; },
         .message = DIRECTORY},
        {.name = "end record's size", .before = zip64, .after = [](Zip& zip) { ++zip.size; }, .message = DIRECTORY},
        {.name = "end record's offset", .before = zip64, .after = [](Zip& zip) { ++zip.offset; }, .message = DIRECTORY},
        // The end record can have the highest number only if the real one does not fit.
        {.name = "needless marker", .before = zip64, .after = [](Zip& zip) { zip.offset = 0xffffffff; }, .message = DIRECTORY},
        {.name = "size that wraps around to the right end",
         .before = zip64,
         .after =
             [](Zip& zip)
         {
             zip.zip64.offset = ~quint64{0};
             zip.zip64.size = zip.zip64.locatorOffset + 1;
             zip.offset = 0xffffffff;
             zip.size = static_cast<quint32>(zip.zip64.size);
         },
         .message = DIRECTORY},
        {.name = "offset that overflows",
         .before = zip64,
         .after = [](Zip& zip) { zip.zip64.offset = ~quint64{0}, zip.offset = 0xffffffff; },
         .message = DIRECTORY},
        {.name = "locator signature", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.locatorSignature; }, .message = DIRECTORY},
        {.name = "locator disk", .before = zip64, .after = [](Zip& zip) { zip.zip64.locatorDisk = 1; }, .message = DIRECTORY},
        {.name = "locator offset", .before = zip64, .after = [](Zip& zip) { ++zip.zip64.locatorOffset; }, .message = DIRECTORY},
        {.name = "disks", .before = zip64, .after = [](Zip& zip) { zip.zip64.disks = 2; }, .message = DIRECTORY},
        {.name = "bytes before the record",
         .before = zip64,
         .after = [](Zip& zip) { zip.afterDirectory = "x", ++zip.zip64.locatorOffset; },
         .message = DIRECTORY},
        // ZIP64 without its records.
        {.name = "no record", .before = {}, .after = [](Zip& zip) { zip.offset = 0xffffffff; }, .message = DIRECTORY},
    });
}

TEST(NativeContainer, RefusesWrongEntriesInTheDirectory)
{
    const auto entry = [](std::function<void(Member&)> change)
    {
        return [change = std::move(change)](Zip& zip)
        {
            change(zip.members[MEDIA]);
        };
    };
    const auto both = [](std::function<void(Header&)> change)
    {
        return [change = std::move(change)](Zip& zip)
        {
            change(zip.members[MEDIA].local);
            change(zip.members[MEDIA].central);
        };
    };
    // "both" changes the local header too, so that only the rule for the directory can refuse it.
    std::vector<Case> cases{
        {.name = "signature", .before = {}, .after = entry([](Member& item) { ++item.central.signature; }), .message = DIRECTORY},
        {.name = "comment", .before = {}, .after = entry([](Member& item) { item.commentSize = 1; }), .message = DIRECTORY},
        {.name = "disk", .before = {}, .after = entry([](Member& item) { item.disk = 1; }), .message = DIRECTORY},
        {.name = "encrypted", .before = both([](Header& header) { header.flags |= 0x0001; }), .after = {}, .message = "encrypted"},
        {.name = "strongly encrypted", .before = both([](Header& header) { header.flags |= 0x0040; }), .after = {}, .message = "encrypted"},
        {.name = "masked headers", .before = both([](Header& header) { header.flags |= 0x2000; }), .after = {}, .message = "encrypted"},
        {.name = "strong encryption field",
         .before = both([](Header& header) { header.extra = extraField(0x0017, "12345678"); }),
         .after = {},
         .message = "encrypted"},
        {.name = "AES field",
         .before = both([](Header& header) { header.extra = extraField(0x9901, "1234567"); }),
         .after = {},
         .message = "encrypted"},
        {.name = "another flag", .before = both([](Header& header) { header.flags |= 0x0020; }), .after = {}, .message = DIRECTORY},
        {.name = "deflated", .before = both([](Header& header) { header.method = 8; }), .after = {}, .message = "compressed"},
        {.name = "AES method", .before = both([](Header& header) { header.method = 99; }), .after = {}, .message = "compressed"},
        {.name = "two sizes", .before = both([](Header& header) { ++header.size; }), .after = {}, .message = DIRECTORY},
        {.name = "cut field", .before = both([](Header& header) { header.extra = "abc"; }), .after = {}, .message = DIRECTORY},
        {.name = "field longer than its space",
         .before = both([](Header& header) { header.extra = extraField(0x5455, "abc").chopped(1); }),
         .after = {},
         .message = DIRECTORY},
        {.name = "ZIP64 field twice",
         .before = both([](Header& header) { header.extra = zip64Field({}) + zip64Field({}); }),
         .after = {},
         .message = DIRECTORY},
        {.name = "needless ZIP64 number",
         .before = both([](Header& header) { header.extra = zip64Field({7}); }),
         .after = {},
         .message = DIRECTORY},
        {.name = "empty ZIP64 field",
         .before = both(
             [](Header& header)
             {
                 header.stored = header.size = 0xffffffff;
                 header.extra = zip64Field({});
             }),
         .after = {},
         .message = DIRECTORY},
        {.name = "cut ZIP64 number",
         .before = both(
             [](Header& header)
             {
                 header.stored = header.size = 0xffffffff;
                 header.extra = zip64Field({7});
             }),
         .after = {},
         .message = DIRECTORY},
        {.name = "last entry is cut",
         .before = {},
         .after = [](Zip& zip) { zip.members.back().central.extraSize = 1; },
         .message = DIRECTORY},
        {.name = "link",
         .before = {},
         .after = entry([](Member& item) { item.attributes = 0120777U << 16U; }),
         .message = "link or a folder"},
        {.name = "folder",
         .before = {},
         .after = entry([](Member& item) { item.attributes = 0040755U << 16U; }),
         .message = "link or a folder"},
        {.name = "device",
         .before = {},
         .after = entry([](Member& item) { item.attributes = 0020600U << 16U; }),
         .message = "link or a folder"},
        {.name = "DOS folder", .before = {}, .after = entry([](Member& item) { item.attributes = 0x10; }), .message = "link or a folder"},
        {.name = "DOS volume", .before = {}, .after = entry([](Member& item) { item.attributes = 0x08; }), .message = "link or a folder"},
        {.name = "no save",
         .before = [](Zip& zip) { zip.members.erase(zip.members.begin()); },
         .after = {},
         .message = "project data is missing"},
        {.name = "no project.json", .before = [](Zip& zip) { zip.members.pop_back(); }, .after = {}, .message = "project data is missing"},
    };
    for (const auto* const name : {"save", "tracker/0.trz", "media/0", "project.json"})
    {
        cases.push_back({.name = name,
                         .before = [name](Zip& zip) { zip.members.push_back(member(name, "again")); },
                         .after = {},
                         .message = "there twice"});
    }
    for (const auto* const name : {"",
                                   "other",
                                   "Save",
                                   "save/",
                                   "/save",
                                   "PROJECT.JSON",
                                   "project.json ",
                                   "media/",
                                   "media/00",
                                   "media/01",
                                   "media/-1",
                                   "media/+1",
                                   "media/1 ",
                                   "media/1a",
                                   "media/0/",
                                   "media/0.mp4",
                                   "Media/0",
                                   "media\\0",
                                   "media/../save",
                                   "media/\xd9\xa1",
                                   "media/9999999999",
                                   "tracker/",
                                   "tracker/.trz",
                                   "tracker/0",
                                   "tracker/0.TRZ",
                                   "tracker/00.trz",
                                   "tracker/01.trz",
                                   "tracker/source.trz",
                                   "tracker.trz",
                                   "tracker/a.trz",
                                   "./media/0",
                                   "media//0",
                                   "tracker/0.trz/",
                                   "tracker/1.trz.trz",
                                   "media/4294967296"})
    {
        cases.push_back(
            {.name = name, .before = both([name](Header& header) { header.name = name; }), .after = {}, .message = "unknown file inside"});
    }
    cases.push_back({.name = "NUL in a name",
                     .before = both([](Header& header) { header.name = QByteArray("media/0\0", 8); }),
                     .after = {},
                     .message = "unknown file inside"});
    expectRefused(cases);

    // Attributes without a Unix type are a file.
    auto zip = seal(sample());
    zip.members[MEDIA].attributes = 0;
    EXPECT_EQ(refusal(zip), "");
}

TEST(NativeContainer, RefusesOverlapsAndUnexplainedBytes)
{
    const auto huge = [](quint64 size)
    {
        return [size](Zip& zip)
        {
            auto& central = zip.members[MEDIA].central;
            central.stored = central.size = 0xffffffff;
            central.extra = zip64Field({size, size});
        };
    };
    const auto position = [](quint64 value)
    {
        // The end record follows the new size, and the marker is set after the position was filled in.
        return std::pair<std::function<void(Zip&)>, std::function<void(Zip&)>>{[value](Zip& zip)
                                                                               { zip.members[MEDIA].central.extra = zip64Field({value}); },
                                                                               [](Zip& zip) { zip.members[MEDIA].offset = 0xffffffff; }};
    };
    for (const auto form : {Descriptor::None, Descriptor::ShortSigned, Descriptor::LongSigned})
    {
        expectRefused(
            {
                {.name = "bytes before the first entry", .before = [](Zip& zip) { zip.before = "x"; }, .after = {}, .message = UNEXPLAINED},
                {.name = "many bytes after an entry",
                 .before = [](Zip& zip) { zip.members[MEDIA].after = QByteArray(100'000, 'x'); },
                 .after = {},
                 .message = UNEXPLAINED},
                {.name = "the same position twice",
                 .before = {},
                 .after = [](Zip& zip) { zip.members[MEDIA].offset = zip.members[ARCHIVE].offset; },
                 .message = OVERLAP},
                {.name = "an entry inside another one",
                 .before = {},
                 .after = [](Zip& zip) { zip.members[MEDIA].offset -= 20; },
                 .message = OVERLAP},
                {.name = "a size that reaches the next entry",
                 .before = {},
                 .after = [](Zip& zip)
                 { zip.members[MEDIA].central.stored = zip.members[MEDIA].central.size = 7 + 1 + (zip.members[MEDIA].descriptor.size()); },
                 .message = OVERLAP},
                {.name = "a size that reaches the directory",
                 .before = {},
                 .after = [](Zip& zip) { zip.members.back().central.stored = zip.members.back().central.size = 1000; },
                 .message = OVERLAP},
                {.name = "a position in the directory",
                 .before = {},
                 .after = [](Zip& zip) { zip.members[MEDIA].offset = zip.offset + 1; },
                 .message = OVERLAP},
                {.name = "a position where the directory starts",
                 .before = {},
                 .after = [](Zip& zip) { zip.members[MEDIA].offset = zip.offset; },
                 .message = OVERLAP},
                {.name = "a position outside of the file",
                 .before = {},
                 .after = [](Zip& zip) { zip.members[MEDIA].offset = 0x7fffffff; },
                 .message = OVERLAP},
                {.name = "a size of 2^64 - 1", .before = huge(~quint64{0}), .after = {}, .message = OVERLAP},
                {.name = "a size that wraps around to the right one", .before = huge(quint64{0} - 37), .after = {}, .message = OVERLAP},
                {.name = "a negative size", .before = huge(quint64{1} << 63U), .after = {}, .message = OVERLAP},
                {.name = "a position of 2^64 - 1",
                 .before = position(~quint64{0}).first,
                 .after = position(~quint64{0}).second,
                 .message = OVERLAP},
                {.name = "a negative position",
                 .before = position(quint64{1} << 63U).first,
                 .after = position(quint64{1} << 63U).second,
                 .message = OVERLAP},
            },
            form);
    }
    // The shortest descriptor has 12 bytes, or 20 for a large size. Less room than that is an error of the directory.
    for (const auto& [content, shortest] : {std::pair{quint64{7}, 12}, {FOUR_GIB, 20}})
    {
        auto tight = sample(Descriptor::LongSigned);
        tight.members[MEDIA] = member("media/0", "a movie", Descriptor::LongSigned, content - 7);
        // Not in the local header, which would need the same room.
        tight.members[MEDIA].local.extra.clear();
        tight.members[MEDIA].descriptor = QByteArray(shortest, 'x');
        EXPECT_FALSE(read(seal(tight)).media.front().dataPosition);
        tight.members[MEDIA].descriptor.chop(1);
        EXPECT_NE(refusal(seal(tight)).find(OVERLAP), std::string::npos);
    }
    // A damaged local header explains some bytes, since it has the length of its extra fields, but never more than 65,535.
    auto zip = sample();
    ++zip.members[MEDIA].local.signature;
    zip.members[MEDIA].after = QByteArray(0xffff, 'x');
    EXPECT_FALSE(read(seal(zip)).media.front().dataPosition);
    zip.members[MEDIA].after += 'x';
    EXPECT_NE(refusal(seal(zip)).find(UNEXPLAINED), std::string::npos);
    // With a descriptor there are up to 24 bytes more.
    zip = sample(Descriptor::LongSigned);
    ++zip.members[MEDIA].local.signature;
    zip.members[MEDIA].after = QByteArray(0xffff, 'x');
    EXPECT_FALSE(read(seal(zip)).media.front().dataPosition);
    zip.members[MEDIA].after += 'x';
    EXPECT_NE(refusal(seal(zip)).find(UNEXPLAINED), std::string::npos);
}

TEST(NativeContainer, ExtraFieldsCannotReachIntoTheContent)
{
    auto zip = sample();
    // The zeros look like an empty field, so only the length is wrong.
    zip.members[MEDIA] = member("media/0", QByteArray(7, '\0'));
    zip.members[MEDIA].local.extraSize = 4;
    EXPECT_FALSE(read(seal(zip)).media.front().dataPosition);
}

TEST(NativeContainer, AWrongLocalHeaderDamagesOnlyItsEntry)
{
    struct Damage
    {
        const char* name;
        Descriptor form;
        std::function<void(Member&)> change;
    };
    const std::vector<Damage> damages{
        {.name = "signature", .form = Descriptor::None, .change = [](Member& item) { ++item.local.signature; }},
        {.name = "flags", .form = Descriptor::None, .change = [](Member& item) { item.local.flags = 0x0800; }},
        {.name = "descriptor flag", .form = Descriptor::None, .change = [](Member& item) { item.local.flags = 8; }},
        {.name = "method", .form = Descriptor::None, .change = [](Member& item) { item.local.method = 8; }},
        {.name = "name", .form = Descriptor::None, .change = [](Member& item) { item.local.name.back() = '7'; }},
        // The same total length, so that only the length of the name is wrong.
        {.name = "length of the name",
         .form = Descriptor::None,
         .change =
             [](Member& item)
         {
             item.local.extraSize = 0;
             item.local.name += extraField(0x5455, "abc");
         }},
        {.name = "CRC-32", .form = Descriptor::None, .change = [](Member& item) { ++item.local.crc; }},
        {.name = "stored size", .form = Descriptor::None, .change = [](Member& item) { ++item.local.stored; }},
        {.name = "size", .form = Descriptor::None, .change = [](Member& item) { ++item.local.size; }},
        {.name = "length of the extra fields", .form = Descriptor::None, .change = [](Member& item) { item.local.extraSize = 5; }},
        {.name = "longest extra fields", .form = Descriptor::None, .change = [](Member& item) { item.local.extraSize = 0xffff; }},
        {.name = "broken extra fields", .form = Descriptor::None, .change = [](Member& item) { item.local.extra = "abc"; }},
        {.name = "strong encryption field",
         .form = Descriptor::None,
         .change = [](Member& item) { item.local.extra = extraField(0x0017, "12345678"); }},
        {.name = "AES field",
         .form = Descriptor::ShortSigned,
         .change = [](Member& item) { item.local.extra = extraField(0x9901, "1234567"); }},
        {.name = "needless ZIP64 number", .form = Descriptor::None, .change = [](Member& item) { item.local.extra = zip64Field({7}); }},
        {.name = "descriptor CRC-32",
         .form = Descriptor::Short,
         .change = [](Member& item) { item.descriptor[0] = static_cast<char>(item.descriptor[0] + 1); }},
        {.name = "descriptor stored size", .form = Descriptor::Short, .change = [](Member& item) { item.descriptor[4] = 8; }},
        {.name = "descriptor size", .form = Descriptor::Short, .change = [](Member& item) { item.descriptor[8] = 8; }},
        {.name = "descriptor signature", .form = Descriptor::ShortSigned, .change = [](Member& item) { item.descriptor[0] = 'Q'; }},
        {.name = "signed descriptor CRC-32", .form = Descriptor::ShortSigned, .change = [](Member& item) { item.descriptor[4] = 0; }},
        {.name = "long descriptor, last byte", .form = Descriptor::Long, .change = [](Member& item) { item.descriptor[19] = 1; }},
        {.name = "long signed descriptor, last byte",
         .form = Descriptor::LongSigned,
         .change = [](Member& item) { item.descriptor[23] = 1; }},
        {.name = "cut descriptor", .form = Descriptor::ShortSigned, .change = [](Member& item) { item.descriptor.chop(1); }},
        {.name = "directory CRC-32", .form = Descriptor::ShortSigned, .change = [](Member& item) { ++item.central.crc; }},
    };
    for (const auto& damage : damages)
    {
        SCOPED_TRACE(damage.name);
        for (const auto index : {ARCHIVE, MEDIA})
        {
            auto zip = sample(damage.form);
            damage.change(zip.members[index]);
            const auto device = write(seal(zip));
            const auto directory = motrack::readContainerDirectory(*device);
            ASSERT_EQ(directory.archives.size(), 1U);
            ASSERT_EQ(directory.media.size(), 1U);
            EXPECT_EQ(directory.archives[0].dataPosition.has_value(), index != ARCHIVE);
            EXPECT_EQ(directory.media[0].dataPosition.has_value(), index != MEDIA);
            EXPECT_EQ(contentAt(*device, directory.archives[0]), index == ARCHIVE ? "damaged" : "an archive");
            EXPECT_EQ(contentAt(*device, directory.media[0]), index == MEDIA ? "damaged" : "a movie");
            EXPECT_EQ(directory.media[0].size, 7);
            EXPECT_EQ(motrack::readContainerProject(*device, directory), PROJECT);
        }
        for (const auto index : {SAVE, PROJECT_JSON})
        {
            auto zip = sample(damage.form);
            damage.change(zip.members[index]);
            EXPECT_NE(refusal(seal(zip)).find(PROJECT_DAMAGED), std::string::npos);
        }
    }
}

TEST(NativeContainer, AFewOtherBytesDamageOnlyTheEntryBeforeThem)
{
    for (const auto form : {Descriptor::None, Descriptor::Short, Descriptor::ShortSigned, Descriptor::LongSigned})
    {
        for (const auto* bytes : {"x", "thirty bytes, 24 are the limit"})
        {
            auto zip = sample(form);
            zip.members[MEDIA].after = bytes;
            const auto directory = read(seal(zip));
            EXPECT_FALSE(directory.media[0].dataPosition);
            EXPECT_TRUE(directory.archives[0].dataPosition);
            zip = sample(form);
            zip.members.back().after = bytes; // Between project.json and the directory.
            EXPECT_NE(refusal(seal(zip)).find(PROJECT_DAMAGED), std::string::npos);
        }
    }
}

TEST(NativeContainer, OneWrongBitBesideTheContentDamagesOnlyItsEntry)
{
    for (const auto form : {Descriptor::None, Descriptor::Short, Descriptor::ShortSigned, Descriptor::LongSigned})
    {
        auto zip = sample(form);
        // As libarchive writes them: times and owner, and for large files an empty ZIP64 field.
        zip.members[MEDIA].local.extra = extraField(0x5455, "times") + extraField(0x7875, "an owner") + zip64Field({});
        const auto valid = seal(zip);
        const auto device = write(valid);
        ASSERT_TRUE(device->seek(0));
        const auto bytes = device->readAll();
        const auto first = static_cast<qsizetype>(valid.members[MEDIA].offset);
        const auto last = static_cast<qsizetype>(valid.members[PROJECT_JSON].offset);
        const auto content = bytes.indexOf("a movie", first);
        ASSERT_GT(content, first);
        int damaged = 0;
        for (auto at = first; at < last; ++at)
        {
            if (at >= content && at < content + 7)
            {
                continue;
            }
            for (int bit = 0; bit < 8; ++bit)
            {
                SCOPED_TRACE(std::to_string(at - first) + " " + std::to_string(bit));
                auto changed = bytes;
                changed[at] = static_cast<char>(changed[at] ^ (1 << bit));
                SparseDevice file;
                file.add(changed);
                ASSERT_TRUE(file.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
                const auto directory = motrack::readContainerDirectory(file);
                EXPECT_EQ(contentAt(file, directory.archives[0]), "an archive");
                EXPECT_EQ(motrack::readContainerProject(file, directory), PROJECT);
                // Some fields mean nothing here, such as the time.
                const auto found = contentAt(file, directory.media[0]);
                EXPECT_TRUE(found == "damaged" || found == "a movie") << found.toStdString();
                damaged += found == "damaged" ? 1 : 0;
            }
        }
        EXPECT_GT(damaged, 100);
    }
}

TEST(NativeContainer, ReadsExtraFieldsOfTheLocalHeader)
{
    for (const auto form : {Descriptor::None, Descriptor::ShortSigned})
    {
        auto zip = sample(form);
        // They can differ from those in the directory, as libarchive's do.
        zip.members[MEDIA].local.extra = extraField(0x5455, "time") + extraField(0x7875, "");
        zip.members[MEDIA].central.extra = extraField(0x5455, "t");
        expectSample(*write(seal(zip)));
    }
}

TEST(NativeContainer, AnEntryThatCannotBeReadIsDamaged)
{
    const auto device = write(seal(sample()));
    const auto whole = motrack::readContainerDirectory(*device);
    const auto reads = device->reads;
    // Only one read fails, each time another one.
    int damaged = 0;
    int refused = 0;
    for (int failing = 1; failing <= reads; ++failing)
    {
        device->reads = 0;
        device->onRead = [failing](int read)
        {
            return read != failing;
        };
        try
        {
            const auto directory = motrack::readContainerDirectory(*device);
            EXPECT_NE(directory.archives[0].dataPosition.has_value(), directory.media[0].dataPosition.has_value());
            ++damaged;
        }
        catch (const motrack::ProjectError&)
        {
            ++refused;
        }
        EXPECT_GE(device->reads, failing);
    }
    EXPECT_EQ(damaged, 2); // The headers of the archive and the movie.
    EXPECT_EQ(refused, reads - 2);
    device->onRead = [](int)
    {
        return false;
    };
    EXPECT_THROW(static_cast<void>(motrack::readContainerProject(*device, whole)), motrack::ProjectError);
}

TEST(NativeContainer, AFileThatShrinksWhileItIsReadIsRefused)
{
    const auto device = write(seal(sample()));
    device->onRead = [&device](int read)
    {
        if (read == 4)
        {
            device->length = 10;
        }
        return true;
    };
    EXPECT_NE(refusal(*device), "");
    EXPECT_GE(device->reads, 4);
}

TEST(NativeContainer, ChecksTheSaveId)
{
    const auto with = [](const QByteArray& text)
    {
        auto zip = sample();
        zip.members[SAVE] = member("save", text);
        return refusal(seal(zip));
    };
    const QByteArray valid(SAVE_ID);
    EXPECT_EQ(with(valid), "");
    const std::vector<QByteArray> wrong{"",
                                        valid.chopped(1),
                                        valid + '\n',
                                        '{' + valid + '}',
                                        valid.toUpper(),
                                        "00000000-0000-0000-0000-000000000000",
                                        "0f8fad5b-d9cb-469f-a165-70867728950g",
                                        "0f8fad5bd-9cb-469f-a165-70867728950e",
                                        "{0f8fad5b-d9cb-469f-a165-7086772895}",
                                        "0f8fad5b-d9cb-469f-a165-70867728950\xc3",
                                        valid.chopped(1) + '\0',
                                        QByteArray(36, ' ')};
    for (const auto& text : wrong)
    {
        SCOPED_TRACE(text.toStdString());
        EXPECT_NE(with(text).find("save ID is not valid"), std::string::npos);
    }
}

TEST(NativeContainer, RefusesALongSaveIdBeforeReadingIt)
{
    auto zip = sample();
    // It has a wrong CRC-32, which would be found first if it were read.
    zip.members[SAVE] = member("save", SAVE_ID, Descriptor::None, FOUR_GIB);
    EXPECT_NE(refusal(seal(zip)).find("save ID is not valid"), std::string::npos);
}

TEST(NativeContainer, ChecksTheCrcOfTheSaveIdOnly)
{
    auto zip = sample();
    zip.members[SAVE].content.back() = 'f'; // Still a valid ID.
    EXPECT_NE(refusal(seal(zip)).find(PROJECT_DAMAGED), std::string::npos);

    zip = sample();
    zip.members[PROJECT_JSON].content.back() = ' ';
    // The checksum of the envelope finds this. Nothing here reads the movie.
    zip.members[MEDIA].content.back() = ' ';
    const auto device = write(seal(zip));
    const auto directory = motrack::readContainerDirectory(*device);
    EXPECT_EQ(motrack::readContainerProject(*device, directory), QByteArray(PROJECT).chopped(1) + ' ');

    // The file changes after it was opened.
    const auto changed = write(seal(sample()));
    const auto before = motrack::readContainerDirectory(*changed);
    changed->pieces.begin()->second.back() = 'f';
    EXPECT_THROW(static_cast<void>(motrack::readContainerSaveId(*changed, before)), motrack::ProjectError);
}

TEST(NativeContainer, RefusesADeviceItCannotUse)
{
    const auto device = write(seal(sample()));
    device->sequential = true;
    EXPECT_NE(refusal(*device).find("could not be read"), std::string::npos);
    device->sequential = false;
    EXPECT_EQ(refusal(*device), "");
    device->setTextModeEnabled(true);
    EXPECT_NE(refusal(*device).find("could not be read"), std::string::npos);
    device->close();
    EXPECT_NE(refusal(*device).find("could not be read"), std::string::npos);
}

/// Runs `work` on a thread that asks for a 512 KB stack. Windows gives the program's 1 MB.
void onSmallStack(const std::function<void()>& work)
{
    std::exception_ptr failure;
    const std::unique_ptr<QThread> thread(QThread::create(
        [&]
        {
            try
            {
                work();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }));
    thread->setStackSize(512U * 1024U);
    thread->start();
    thread->wait();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

TEST(NativeContainer, LimitsTheNumberOfEntries)
{
    Zip zip{.members = {member("save", SAVE_ID), member("project.json", PROJECT)}};
    for (int i = 0; i < 256; ++i)
    {
        zip.members.push_back(member("tracker/" + QByteArray::number(i) + ".trz", "x"));
    }
    for (int i = 0; i < 20'000; ++i)
    {
        zip.members.push_back(member("media/" + QByteArray::number(i), "x", Descriptor::ShortSigned));
    }
    const auto full = seal(zip);
    onSmallStack(
        [&full]
        {
            const auto device = write(full);
            const auto directory = motrack::readContainerDirectory(*device);
            EXPECT_EQ(directory.archives.size(), 256U);
            EXPECT_EQ(directory.media.size(), 20'000U);
            EXPECT_EQ(contentAt(*device, directory.media.back()), "x");
        });
    // One more entry is refused before the directory is read.
    auto more = full;
    more.members.push_back(member("media/0", "x"));
    const auto device = write(seal(more));
    EXPECT_NE(refusal(*device).find("too many files"), std::string::npos);
    EXPECT_EQ(device->reads, 1);

    // The numbers have the same limits, also in a small file.
    for (const auto& [name, message] : {std::pair{"media/19999", ""},
                                        {"media/20000", "too many files"},
                                        {"tracker/255.trz", "Tracker file inside is missing"},
                                        {"tracker/256.trz", "too many files"}})
    {
        SCOPED_TRACE(name);
        const auto text = refusal(seal({.members = {member("save", SAVE_ID), member(name, "x"), member("project.json", PROJECT)}}));
        EXPECT_EQ(text.empty(), QByteArray(message).isEmpty()) << text;
        EXPECT_NE(text.find(message), std::string::npos) << text;
    }
}

TEST(NativeContainer, LimitsTheBytesOfTheDirectory)
{
    const auto sized = [](qsizetype total)
    {
        auto zip = sample();
        qsizetype used = 0;
        for (const auto& item : zip.members)
        {
            used += 46 + item.central.name.size();
        }
        for (int i = 1; used < total; ++i)
        {
            auto item = member("media/" + QByteArray::number(i), "x");
            const auto fixed = 46 + item.central.name.size() + 4;
            // Always leave enough for another entry.
            const auto space = total - used <= 65'000 ? total - used : std::min<qsizetype>(65'000, total - used - 1000);
            item.central.extra = extraField(0x5455, QByteArray(space - fixed, 'x'));
            used += space;
            zip.members.push_back(item);
        }
        auto sealed = seal(zip);
        EXPECT_EQ(sealed.size, total);
        return sealed;
    };
    EXPECT_EQ(refusal(sized(motrack::MAX_CONTAINER_DIRECTORY_BYTES)), "");
    const auto device = write(sized(motrack::MAX_CONTAINER_DIRECTORY_BYTES + 1));
    EXPECT_NE(refusal(*device).find("list of contents is too large"), std::string::npos);
    EXPECT_EQ(device->reads, 1);
}

TEST(NativeContainer, LimitsTheTrackerFiles)
{
    const auto sized = [](const std::vector<qint64>& sizes)
    {
        Zip zip{.members = {member("save", SAVE_ID), member("project.json", PROJECT)}};
        for (std::size_t i = 0; i < sizes.size(); ++i)
        {
            zip.members.push_back(
                member("tracker/" + QByteArray::number(i) + ".trz", "x", Descriptor::ShortSigned, static_cast<quint64>(sizes[i]) - 1));
        }
        return refusal(seal(zip));
    };
    constexpr qint64 EACH = motrack::MAX_TRACKER_ARCHIVE_BYTES;
    constexpr qint64 REST = motrack::MAX_CONTAINER_ARCHIVE_BYTES - (3 * EACH);
    EXPECT_EQ(sized({EACH}), "");
    EXPECT_NE(sized({EACH + 1}).find("Tracker files inside are too large"), std::string::npos);
    EXPECT_EQ(sized({EACH, EACH, EACH, REST}), "");
    EXPECT_NE(sized({EACH, EACH, EACH, REST + 1}).find("Tracker files inside are too large"), std::string::npos);
}

TEST(NativeContainer, LimitsTheProject)
{
    const auto sized = [](quint64 size)
    {
        auto zip = sample();
        zip.members[PROJECT_JSON] = member("project.json", "{", Descriptor::None, size - 1);
        return seal(zip);
    };
    EXPECT_EQ(read(sized(motrack::MAX_WORKSPACE_JSON_BYTES)).project.size, motrack::MAX_WORKSPACE_JSON_BYTES);
    EXPECT_NE(refusal(sized(motrack::MAX_WORKSPACE_JSON_BYTES + 1)).find("project data is too large"), std::string::npos);
}

TEST(NativeContainer, StopsAtEveryReadWhenCancelled)
{
    const auto device = write(seal(sample(Descriptor::ShortSigned)));
    const auto directory = motrack::readContainerDirectory(*device);
    const auto reads = device->reads;
    ASSERT_GT(reads, 8);
    for (int last = 0; last <= reads; ++last)
    {
        std::atomic_bool cancelled = last == 0;
        device->reads = 0;
        device->onRead = [&cancelled, last](int read)
        {
            cancelled = read >= last;
            return true;
        };
        try
        {
            static_cast<void>(motrack::readContainerDirectory(*device, &cancelled));
            ADD_FAILURE() << last;
        }
        catch (const motrack::ProjectError& error)
        {
            EXPECT_NE(std::string(error.what()).find("canceled"), std::string::npos);
        }
        EXPECT_EQ(device->reads, last);
    }
    std::atomic_bool cancelled = true;
    device->onRead = {};
    EXPECT_THROW(static_cast<void>(motrack::readContainerSaveId(*device, directory, &cancelled)), motrack::ProjectError);
}

TEST(NativeContainer, StopsInTheMiddleOfTheProject)
{
    const auto json = QByteArray(qsizetype{5} * 1024 * 1024, ' ');
    auto zip = sample();
    zip.members[PROJECT_JSON] = member("project.json", json);
    const auto device = write(seal(zip));
    const auto directory = motrack::readContainerDirectory(*device);
    std::atomic_bool cancelled = false;
    EXPECT_EQ(motrack::readContainerProject(*device, directory, &cancelled), json);
    device->reads = 0;
    device->onRead = [&cancelled](int read)
    {
        cancelled = read == 2;
        return true;
    };
    EXPECT_THROW(static_cast<void>(motrack::readContainerProject(*device, directory, &cancelled)), motrack::ProjectError);
    EXPECT_EQ(device->reads, 2);
}

/// A movie of more than 4 GiB, and an entry after it.
Zip largeSample(Descriptor form, quint64 size = FOUR_GIB + 5)
{
    return {.members = {member("save", SAVE_ID, form),
                        member("media/0", "movie", form, size - 5),
                        member("media/1", "after", form),
                        member("project.json", PROJECT, form)}};
}

void expectLargeSample(QIODevice& device, quint64 size = FOUR_GIB + 5)
{
    const auto directory = motrack::readContainerDirectory(device);
    ASSERT_EQ(directory.media.size(), 2U);
    EXPECT_EQ(directory.media[0].size, static_cast<qint64>(size));
    EXPECT_TRUE(directory.media[0].dataPosition.has_value());
    EXPECT_GT(directory.media[1].dataPosition.value_or(0), static_cast<qint64>(size));
    EXPECT_EQ(contentAt(device, directory.media[1]), "after");
    EXPECT_EQ(motrack::readContainerProject(device, directory), PROJECT);
}

TEST(NativeContainer, ReadsSizesAndPositionsBeyondFourGib)
{
    for (const auto form : {Descriptor::None, Descriptor::Long, Descriptor::LongSigned})
    {
        SCOPED_TRACE(static_cast<int>(form));
        const auto zip = seal(largeSample(form));
        ASSERT_TRUE(zip.useZip64);
        EXPECT_EQ(zip.members[1].central.size, 0xffffffffU);
        EXPECT_EQ(zip.members[2].offset, 0xffffffffU);
        expectLargeSample(*write(zip));
    }
    // A descriptor with 32 bits cannot have this size, even if it has the right lower half.
    const auto cut = read(seal(largeSample(Descriptor::ShortSigned)));
    EXPECT_FALSE(cut.media[0].dataPosition);
    EXPECT_TRUE(cut.media[1].dataPosition);
    // A size of exactly 2^32 - 1 is in a ZIP64 field, but fits in either descriptor.
    for (const auto form : {Descriptor::None, Descriptor::ShortSigned, Descriptor::LongSigned})
    {
        expectLargeSample(*write(seal(largeSample(form, 0xffffffffU))), 0xffffffffU);
    }
}

la_ssize_t addBlock(archive* /*writer*/, void* context, const void* data, std::size_t size)
{
    auto& device = *static_cast<SparseDevice*>(context);
    const QByteArray bytes(static_cast<const char*>(data), static_cast<qsizetype>(size));
    if (!bytes.isEmpty() && bytes.front() == 0 && std::memcmp(bytes.constData(), bytes.constData() + 1, size - 1) == 0)
    {
        device.length += bytes.size();
    }
    else
    {
        device.add(bytes);
    }
    return static_cast<la_ssize_t>(size);
}

struct Content
{
    const char* name;
    QByteArray start;
    quint64 size = 0; ///< The rest are zeros.
};

/// Writes a file with the pinned libarchive, in the way that the writer of version 8 must use it.
void writeWithLibarchive(SparseDevice& device, const std::vector<Content>& contents)
{
    const motrack::ScopedUtf8ThreadLocale utf8Names;
    const std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(), &archive_write_free);
    ASSERT_EQ(archive_write_set_format_zip(writer.get()), ARCHIVE_OK);
    ASSERT_EQ(archive_write_set_options(writer.get(), "zip:compression=store"), ARCHIVE_OK);
    // Otherwise libarchive adds zeros after the end record, up to a multiple of 10,240 bytes, and the file is refused.
    ASSERT_EQ(archive_write_set_bytes_in_last_block(writer.get(), 1), ARCHIVE_OK);
    ASSERT_EQ(archive_write_open(writer.get(), &device, nullptr, &addBlock, nullptr), ARCHIVE_OK);
    const QByteArray zeros(qsizetype{1024} * 1024, '\0');
    for (const auto& [name, content, size] : contents)
    {
        const std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(), &archive_entry_free);
        archive_entry_set_pathname_utf8(entry.get(), name);
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), 0600);
        archive_entry_set_size(entry.get(), static_cast<la_int64_t>(size));
        ASSERT_EQ(archive_write_header(writer.get(), entry.get()), ARCHIVE_OK);
        ASSERT_EQ(archive_write_data(writer.get(), content.constData(), static_cast<std::size_t>(content.size())), content.size());
        for (auto rest = size - static_cast<quint64>(content.size()); rest > 0;)
        {
            const auto count = (std::min)(rest, static_cast<quint64>(zeros.size()));
            ASSERT_EQ(archive_write_data(writer.get(), zeros.constData(), static_cast<std::size_t>(count)), static_cast<la_ssize_t>(count));
            rest -= count;
        }
    }
    ASSERT_EQ(archive_write_close(writer.get()), ARCHIVE_OK);
    ASSERT_TRUE(device.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
}

TEST(NativeContainer, ReadsWhatLibarchiveWritesBeyondFourGib)
{
    SparseDevice device;
    ASSERT_NO_FATAL_FAILURE(writeWithLibarchive(device,
                                                {{"save", SAVE_ID, 36},
                                                 {"media/0", "movie", FOUR_GIB + 5},
                                                 {"media/1", "after", 5},
                                                 {"project.json", PROJECT, static_cast<quint64>(QByteArray(PROJECT).size())}}));
    expectLargeSample(device);
}

TEST(NativeContainer, ReadsALargeEntryThatLibarchiveStartsAtTheMarker)
{
    // The position of media/1 is exactly 2^32 - 1, and its size is in a ZIP64 field.
    const auto with = [](SparseDevice& device, quint64 first, quint64 second)
    {
        writeWithLibarchive(device,
                            {{.name = "save", .start = SAVE_ID, .size = 36},
                             {.name = "media/0", .start = "movie", .size = first},
                             {.name = "media/1", .start = "after", .size = second},
                             {.name = "project.json", .start = PROJECT, .size = static_cast<quint64>(QByteArray(PROJECT).size())}});
    };
    SparseDevice probe;
    ASSERT_NO_FATAL_FAILURE(with(probe, 1000, 5));
    // The local header of media/1 has 30 bytes, its name and no other field.
    const auto start = static_cast<quint64>(motrack::readContainerDirectory(probe).media[1].dataPosition.value_or(0)) - 37;
    SparseDevice device;
    ASSERT_NO_FATAL_FAILURE(with(device, 1000 + quint64{0xffffffffU} - start, FOUR_GIB + 5));
    const auto directory = motrack::readContainerDirectory(device);
    ASSERT_EQ(directory.media.size(), 2U);
    EXPECT_EQ(directory.media[1].size, static_cast<qint64>(FOUR_GIB + 5));
    ASSERT_TRUE(directory.media[1].dataPosition);
    ASSERT_TRUE(device.seek(directory.media[1].dataPosition.value_or(0)));
    EXPECT_EQ(device.read(5), "after");
    ASSERT_TRUE(device.seek(0xffffffffU));
    EXPECT_EQ(device.read(4), QByteArray("PK\x03\x04", 4));
}

TEST(NativeContainer, ReadsPositionsOfExactlyTheMarkerWithoutZip64)
{
    // The pinned libarchive writes a ZIP64 number only for a position above 2^32 - 1. The marker is then the real one.
    const auto start = [](std::size_t index)
    {
        auto zip = largeSample(Descriptor::ShortSigned, 1000);
        quint64 position = 0;
        for (std::size_t i = 0; i < index; ++i)
        {
            position += localBytes(zip.members[i]);
        }
        zip = largeSample(Descriptor::ShortSigned, 1000 + quint64{0xffffffffU} - position);
        return seal(zip);
    };
    const auto entry = start(3);
    EXPECT_EQ(entry.members[3].offset, 0xffffffffU);
    EXPECT_TRUE(entry.members[3].central.extra.isEmpty());
    EXPECT_EQ(refusal(entry), "");
    const auto directory = start(4);
    EXPECT_EQ(directory.offset, 0xffffffffU);
    EXPECT_FALSE(directory.useZip64);
    EXPECT_EQ(refusal(directory), "");
}

TEST(NativeContainer, ReadsARealFileBeyondFourGib)
{
#ifdef _WIN32
    GTEST_SKIP() << "Windows fills the file with 4 GiB of zeros. The test in memory covers the same positions.";
#else
    const QTemporaryDir directory;
    if (QStorageInfo(directory.path()).bytesAvailable() < static_cast<qint64>(FOUR_GIB + FOUR_GIB / 8))
    {
        GTEST_SKIP() << "There is not enough space if the file is not sparse.";
    }
    const auto device = write(seal(largeSample(Descriptor::LongSigned)));
    QFile file(directory.filePath("large.motrack"));
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    if (!file.resize(device->length))
    {
        GTEST_SKIP() << "The file system has no files of this size.";
    }
    for (const auto& [position, bytes] : device->pieces)
    {
        ASSERT_TRUE(file.seek(position));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }
    ASSERT_TRUE(file.flush());
    expectLargeSample(file);
#endif
}

} // namespace
