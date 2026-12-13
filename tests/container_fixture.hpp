#pragma once

#include <QByteArray>
#include <QIODevice>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace motrack::test
{

// Builds the container of a version-8 file, right or wrong in any field, without the code under test.

inline void put(QByteArray& bytes, auto value)
{
    std::array<char, sizeof(value)> buffer{};
    qToLittleEndian(value, buffer.data());
    bytes.append(buffer.data(), static_cast<qsizetype>(buffer.size()));
}

inline quint32 crcOf(const QByteArray& bytes)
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
/// every platform. It counts the reads and their bytes, and can do something at each one.
class SparseDevice final : public QIODevice
{
  public:
    std::map<qint64, QByteArray> pieces;
    qint64 length = 0;
    int reads = 0;
    qint64 bytesRead = 0;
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
        bytesRead += count;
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

inline QByteArray descriptorBytes(Descriptor form, quint32 crc, quint64 size)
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

inline QByteArray extraField(quint16 id, const QByteArray& value)
{
    QByteArray bytes;
    put(bytes, id);
    put(bytes, static_cast<quint16>(value.size()));
    return bytes + value;
}

inline QByteArray zip64Field(const std::vector<quint64>& values)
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

inline Member member(const QByteArray& name, const QByteArray& content, Descriptor form = Descriptor::None, quint64 zeros = 0)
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

inline quint64 localBytes(const Member& item)
{
    return 30 +
           static_cast<quint64>(item.local.name.size() + item.local.extra.size() + item.content.size() + item.descriptor.size() +
                                item.after.size()) +
           item.zeros;
}

inline Zip seal(Zip zip)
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

inline QByteArray headerBytes(const Header& header)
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

inline std::unique_ptr<SparseDevice> write(const Zip& zip)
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

} // namespace motrack::test
