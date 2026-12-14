#include "video_reader.hpp"

#include "science/motion/timestamp_precision.hpp"
#include "stored_media.hpp"
#include "video_reader_detail.hpp"
#include "workspace_document.hpp"

#include <QByteArray>
#include <QByteArrayView>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QTransform>
#include <QtEndian>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace motrack
{
namespace
{

constexpr int IO_BUFFER_SIZE = 32 * 1024;
constexpr std::int64_t MAX_PIXELS = std::int64_t{32} * 1024 * 1024;

/// Qt can return the bytes of a read that failed, with the error set. Other devices only report it with the result.
bool hasFileError(const QIODevice& device)
{
    const auto* const file = qobject_cast<const QFileDevice*>(&device);
    return file != nullptr && file->error() != QFileDevice::NoError;
}

std::optional<QTransform> displayOrientation(const std::uint8_t* data, std::size_t size)
{
    std::array<std::int32_t, 9> matrix{};
    if (!data || size < sizeof(matrix))
    {
        return std::nullopt;
    }
    std::memcpy(matrix.data(), data, sizeof(matrix));
    constexpr std::int32_t UNIT = 1 << 16;
    const auto a = matrix.at(0);
    const auto b = matrix.at(1);
    const auto c = matrix.at(3);
    const auto d = matrix.at(4);
    const auto unitOrZero = [](std::int32_t value)
    {
        return value == 0 || value == UNIT || value == -UNIT;
    };
    // Quarter turns and reflections keep a one-to-one mapping of tracking pixels.
    if (matrix.at(2) != 0 || matrix.at(5) != 0 || matrix.at(8) != (1 << 30) || !unitOrZero(a) || !unitOrZero(b) || !unitOrZero(c) ||
        !unitOrZero(d) || std::abs(a) + std::abs(b) != UNIT || std::abs(c) + std::abs(d) != UNIT || std::abs(a) + std::abs(c) != UNIT)
    {
        return std::nullopt;
    }
    return QTransform(
        static_cast<double>(a) / UNIT, static_cast<double>(b) / UNIT, static_cast<double>(c) / UNIT, static_cast<double>(d) / UNIT, 0, 0);
}

std::string errorText(int result)
{
    std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
    av_strerror(result, message.data(), message.size());
    return message.data();
}

void requireSuccess(int result, std::string_view operation)
{
    if (result < 0)
    {
        throw VideoError(std::string(operation) + ": " + errorText(result));
    }
}

struct CloseIo
{
    void operator()(AVIOContext* context) const
    {
        av_free(context->buffer);
        context->buffer = nullptr;
        avio_context_free(&context);
    }
};

struct CloseFormat
{
    void operator()(AVFormatContext* context) const
    {
        avformat_close_input(&context);
    }
};

struct FreeCodec
{
    void operator()(AVCodecContext* context) const
    {
        avcodec_free_context(&context);
    }
};

struct FreePacket
{
    void operator()(AVPacket* packet) const
    {
        av_packet_free(&packet);
    }
};

struct FreeFrame
{
    void operator()(AVFrame* frame) const
    {
        av_frame_free(&frame);
    }
};

struct FreeBuffer
{
    void operator()(std::uint8_t* data) const
    {
        av_free(data);
    }
};

void freeImageBuffer(void* data)
{
    av_free(data);
}

/// FFmpeg deprecates the JPEG-range formats in favour of the limited-range format plus a full color_range.
/// swscale maps them itself while initialising a context, logging a warning and rewriting its format option.
std::optional<AVPixelFormat> limitedRangeFormat(AVPixelFormat format)
{
    switch (format)
    {
    case AV_PIX_FMT_YUVJ420P:
        return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVJ411P:
        return AV_PIX_FMT_YUV411P;
    case AV_PIX_FMT_YUVJ422P:
        return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_YUVJ440P:
        return AV_PIX_FMT_YUV440P;
    case AV_PIX_FMT_YUVJ444P:
        return AV_PIX_FMT_YUV444P;
    default:
        return std::nullopt;
    }
}

/// The swscale coefficients of a YCbCr matrix, which sws_getCoefficients() also returns for these colorspaces.
int swscaleMatrix(AVColorSpace space)
{
    switch (space)
    {
    case AVCOL_SPC_BT709:
        return SWS_CS_ITU709;
    case AVCOL_SPC_FCC:
        return SWS_CS_FCC;
    case AVCOL_SPC_SMPTE240M:
        return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        return SWS_CS_BT2020;
    default:
        // BT.601 (BT470BG, SMPTE170M), unspecified, and matrices swscale has no coefficients for, such as YCgCo.
        return SWS_CS_DEFAULT;
    }
}

// Follows the range rules of swscale's frame API (sanitize_fmt in libswscale/format.c): JPEG-range formats
// are full range, other YUV frames say which range they use, and integer gray frames are full range. swscale
// ignores the range of RGB sources.
detail::RgbaFrameConverter::Key swscaleKey(const AVFrame& frame)
{
    auto format = static_cast<AVPixelFormat>(frame.format);
    const auto* descriptor = av_pix_fmt_desc_get(format);
    bool fullRange = true;
    int matrix = SWS_CS_DEFAULT;
    constexpr auto RGB_LIKE = AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BAYER | AV_PIX_FMT_FLAG_XYZ;
    if (const auto limited = limitedRangeFormat(format))
    {
        format = *limited;
        matrix = swscaleMatrix(frame.colorspace);
    }
    else if (descriptor != nullptr && (descriptor->flags & RGB_LIKE) == 0)
    {
        if (descriptor->nb_components >= 3)
        {
            fullRange = frame.color_range == AVCOL_RANGE_JPEG;
            matrix = swscaleMatrix(frame.colorspace);
        }
        else
        {
            fullRange = (descriptor->flags & AV_PIX_FMT_FLAG_FLOAT) == 0;
        }
    }
    // FFmpeg n9.0.2's unscaled YUV-to-RGB C converter, used on AArch64 for widths that are not multiples of 16
    // and on CPUs without SSSE3, never writes the last column of an odd-width row. SWS_ACCURATE_RND disables
    // the unscaled converters. swscale forces full horizontal chroma for odd RGB widths anyway, so requesting
    // it changes nothing. FFmpeg master fixed this in 72f8c33; drop this when the pin has it.
    const int flags = (frame.width & 1) == 0 ? SWS_BILINEAR : SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT;
    return {.width = frame.width,
            .height = frame.height,
            .sourceFormat = format,
            .fullRange = fullRange,
            .matrix = matrix,
            .destinationFormat = AV_PIX_FMT_RGBA,
            .flags = flags};
}

/// Where a frame ends, in ticks of the time base, when its timestamp and duration are known.
std::optional<std::int64_t> endTicks(std::optional<std::int64_t> ticks, std::int64_t duration) noexcept
{
    if (!ticks || duration <= 0 || *ticks > std::numeric_limits<std::int64_t>::max() - duration)
    {
        return std::nullopt;
    }
    return *ticks + duration;
}

/// The latest that a frame can end. Its duration may or may not include its repeated fields, so this adds them to
/// it, at half the duration for each, and one tick for rounding.
std::optional<std::int64_t> latestEndTicks(const detail::EndFrame& frame) noexcept
{
    const auto end = endTicks(frame.ticks, frame.duration);
    if (!end || frame.repeatedFields <= 0)
    {
        return end;
    }
    if (frame.duration > std::numeric_limits<std::int64_t>::max() / frame.repeatedFields)
    {
        return std::nullopt;
    }
    return endTicks(end, (frame.duration * frame.repeatedFields / 2) + 1);
}

// What a container's own structure shows about the end of its file (#415). FFmpeg reads a file that was cut short
// as one that ends there, and marks only a packet whose data is cut (AV_PKT_FLAG_CORRUPT), and not in every
// container. These checks read only the container's structure, at most once for each reader, and only once the
// demuxer has reached the end of the file. They report a cut only where the file itself shows one. Bytes that do
// not belong to the container show nothing, so a complete file followed by other data stays complete.
//
// Each check follows the parts of the file through one FileBytes, which limits its reads. Once that has failed,
// every read returns nothing, so every loop ends.

using detail::FileBytes;

struct ContainerEnd
{
    /// The file ends inside a structure that can hold frames, or before frames that the container promises.
    bool cut = false;
    /// If so, the last packet is still known to hold all of its frame's data, unless it is marked as corrupt.
    bool lastFrameWhole = true;
};

unsigned byteAt(QByteArrayView bytes, qsizetype at)
{
    return static_cast<unsigned char>(bytes.at(at));
}

/// Where a check can start instead of at the first part: the place in FFmpeg's index that holds the last key frame,
/// whose packet is at `lastKey` (-1 if there is none). Every reader reads that frame on its way to the end, so they
/// all start at the same place. The index can have later places, but not in every reader: FFmpeg reads a Matroska
/// file's own index only when it first seeks. Callers check that what they expect is there, because what FFmpeg's
/// index points at depends on the container.
std::optional<qint64> lastKeyPlace(AVStream* stream, std::int64_t lastKey)
{
    for (int number = avformat_index_get_entries_count(stream) - 1; number >= 0; --number)
    {
        const auto* entry = avformat_index_get_entry(stream, number);
        if (entry != nullptr && entry->pos <= lastKey)
        {
            return entry->pos;
        }
    }
    return std::nullopt;
}

/// MP4 and QuickTime. The index gives the place of every frame, so a frame beyond the end of the file is missing.
/// FFmpeg marks a frame that is cut.
bool indexedFrameMissing(const FileBytes& file, AVStream* stream)
{
    for (int number = 0; number < avformat_index_get_entries_count(stream); ++number)
    {
        const auto* entry = avformat_index_get_entry(stream, number);
        if (entry != nullptr && entry->pos > file.size() - entry->size)
        {
            return true;
        }
    }
    return false;
}

/// A fragmented MP4 describes its frames fragment by fragment. So it is also cut short when the file ends inside a
/// box that starts another fragment.
bool fragmentedMp4Cut(FileBytes& file)
{
    constexpr qint64 BOX_HEADER = 8;
    constexpr std::array<QByteArrayView, 5> FRAGMENT_BOXES{"moof", "styp", "sidx", "prft", "emsg"};
    bool fragmented = false;
    for (qint64 at = 0; at < file.size();)
    {
        const auto header = file.read(at, 2 * BOX_HEADER);
        // At least one letter of the type, because a size starts with zeros and may be padding.
        const auto type =
            QByteArrayView(header).sliced(std::min<qsizetype>(4, header.size())).first(std::clamp<qsizetype>(header.size() - 4, 0, 4));
        const bool startsFragment =
            !type.isEmpty() && std::ranges::any_of(FRAGMENT_BOXES, [type](QByteArrayView box) { return box.startsWith(type); });
        if (header.size() < BOX_HEADER)
        {
            return fragmented && startsFragment;
        }
        auto length = static_cast<quint64>(qFromBigEndian<quint32>(header.constData()));
        if (length == 1)
        {
            if (header.size() < 2 * BOX_HEADER)
            {
                return fragmented && startsFragment;
            }
            length = qFromBigEndian<quint64>(header.constData() + BOX_HEADER);
        }
        if (length < BOX_HEADER)
        {
            return false; // 0: the last box goes on to the end of the file. Otherwise this is not a box.
        }
        fragmented = fragmented || type == "moof";
        if (std::cmp_greater(length, file.size() - at))
        {
            return fragmented && startsFragment;
        }
        at += static_cast<qint64>(length);
    }
    return false;
}

struct EbmlElement
{
    quint32 id = 0;
    qint64 content = 0;
    /// Nothing when the element's size is unknown, as in a file that was not finished or is streamed.
    std::optional<qint64> end;
};

enum class EbmlError : std::uint8_t
{
    /// The file ends inside the element's header.
    Incomplete,
    /// There is no element here.
    Invalid,
};

/// Reads the header of the Matroska element at an offset: its ID and its size. Each is a number whose length in
/// bytes is one more than how many zero bits it starts with. An ID keeps its first one bit, and a size does not; a
/// size with only one bits after it is unknown.
std::expected<EbmlElement, EbmlError> ebmlElement(FileBytes& file, qint64 at)
{
    constexpr int LONGEST_ID = 4;
    constexpr int LONGEST_SIZE = 8;
    const auto bytes = file.read(at, LONGEST_ID + LONGEST_SIZE);
    const auto lengthAt = [&bytes](qsizetype offset, int longest) -> std::expected<int, EbmlError>
    {
        if (offset >= bytes.size())
        {
            return std::unexpected(EbmlError::Incomplete);
        }
        const auto length = std::countl_zero(static_cast<std::uint8_t>(byteAt(bytes, offset))) + 1;
        if (length > longest)
        {
            return std::unexpected(EbmlError::Invalid);
        }
        return length;
    };
    const auto idLength = lengthAt(0, LONGEST_ID);
    if (!idLength)
    {
        return std::unexpected(idLength.error());
    }
    const auto sizeLength = lengthAt(*idLength, LONGEST_SIZE);
    if (!sizeLength)
    {
        return std::unexpected(sizeLength.error());
    }
    const qsizetype headerLength = *idLength + *sizeLength;
    if (bytes.size() < headerLength)
    {
        return std::unexpected(EbmlError::Incomplete);
    }
    EbmlElement element{.id = 0, .content = at + headerLength, .end = {}};
    for (qsizetype offset = 0; offset < *idLength; ++offset)
    {
        element.id = (element.id << 8) | byteAt(bytes, offset);
    }
    const auto unknown = (std::uint64_t{1} << (7 * *sizeLength)) - 1;
    std::uint64_t size = byteAt(bytes, *idLength) & (0xFFU >> *sizeLength);
    for (qsizetype offset = *idLength + 1; offset < headerLength; ++offset)
    {
        size = (size << 8) | byteAt(bytes, offset);
    }
    // At most 56 bits, so this cannot overflow for any offset in a file.
    if (size != unknown)
    {
        element.end = element.content + static_cast<qint64>(size);
    }
    return element;
}

/// Matroska and WebM. The file holds one segment, whose frames are in clusters, with its index and tags before or
/// after them. A segment normally gives its size. When the file ends before that, or when the segment or a cluster
/// was never given a size, this reads the elements to the end of the file, from `indexed` on if a cluster is there
/// (the one with the last key frame). The index, tags and seek head can also come between clusters, so a complete one
/// is passed over; only when the file ends in or right after such an element that follows the clusters are no frames
/// missing.
bool matroskaMovieCut(FileBytes& file, std::optional<qint64> indexed)
{
    constexpr quint32 EBML_HEADER = 0x1A45DFA3;
    constexpr quint32 SEGMENT = 0x18538067;
    constexpr quint32 CLUSTER = 0x1F43B675;
    // Cluster timestamp, silent tracks, position, previous size, block, block group, encrypted block; then the
    // elements that can be anywhere: padding and a checksum.
    constexpr std::array<quint32, 9> IN_CLUSTER{0xE7, 0x5854, 0xA7, 0xAB, 0xA3, 0xA0, 0xAF, 0xEC, 0xBF};
    // Seek head, information, tracks, index, attachments, chapters and tags.
    constexpr std::array<quint32, 7> OTHER{0x114D9B74, 0x1549A966, 0x1654AE6B, 0x1C53BB6B, 0x1941A469, 0x1043A770, 0x1254C367};
    const auto header = ebmlElement(file, 0);
    if (!header || header->id != EBML_HEADER || !header->end)
    {
        return false;
    }
    const auto segment = ebmlElement(file, *header->end);
    if (!segment || segment->id != SEGMENT || (segment->end && *segment->end <= file.size()))
    {
        return false;
    }
    const bool promisesMore = segment->end.has_value();
    auto at = segment->content;
    if (indexed)
    {
        const auto cluster = ebmlElement(file, *indexed);
        if (cluster && cluster->id == CLUSTER)
        {
            at = *indexed;
        }
    }
    bool clusters = false;
    // The last element was one of OTHER, after clusters: if the file ends there, it is in what follows the frames.
    bool afterFrames = false;
    while (at < file.size())
    {
        const auto element = ebmlElement(file, at);
        if (!element)
        {
            // Too few bytes for a header. Without a segment size, they must at least start a cluster, a block group,
            // a block or a cluster timestamp.
            const auto start = file.read(at, 4);
            constexpr std::array<QByteArrayView, 4> WITH_FRAMES{"\x1F\x43\xB6\x75", "\xA0", "\xA3", "\xE7"};
            const bool startsFrames =
                !start.isEmpty() &&
                std::ranges::any_of(WITH_FRAMES,
                                    [&start](QByteArrayView id)
                                    { return id.startsWith(QByteArrayView(start).first(std::min(id.size(), start.size()))); });
            return (promisesMore && !afterFrames) || (clusters && element.error() == EbmlError::Incomplete && startsFrames);
        }
        if (element->id == CLUSTER)
        {
            clusters = true;
            afterFrames = false;
            if (!element->end)
            {
                at = element->content;
                continue;
            }
        }
        else if (std::ranges::contains(OTHER, element->id))
        {
            if (clusters)
            {
                afterFrames = true;
                if (!element->end || *element->end > file.size())
                {
                    return false; // The file ends inside what follows the frames.
                }
            }
        }
        else if (!std::ranges::contains(IN_CLUSTER, element->id))
        {
            return promisesMore;
        }
        if (!element->end)
        {
            return promisesMore;
        }
        if (*element->end > file.size())
        {
            return promisesMore || clusters;
        }
        at = *element->end;
    }
    return promisesMore && !afterFrames;
}

/// AVI. The frames are in a list that gives its size, and an OpenDML file has several, each in its own RIFF list.
/// The index comes after the frames, so a cut inside it loses none of them.
bool aviMovieCut(FileBytes& file)
{
    constexpr qint64 LIST_HEADER = 12;
    constexpr qint64 CHUNK_HEADER = 8;
    // Sizes that FFmpeg and others write when they cannot come back to fill them in.
    const auto unknown = [](quint32 size)
    {
        return size == 0 || size >= 0x7FFFFFFFU;
    };
    for (qint64 riff = 0;;)
    {
        const auto header = file.read(riff, LIST_HEADER);
        const auto name = QByteArrayView(header).first(std::min<qsizetype>(4, header.size()));
        if (name.isEmpty() || !QByteArrayView("RIFF").startsWith(name))
        {
            return false;
        }
        if (header.size() < LIST_HEADER)
        {
            return riff > 0;
        }
        const auto riffSize = qFromLittleEndian<quint32>(header.constData() + 4);
        const auto riffEnd = unknown(riffSize) ? file.size() : riff + CHUNK_HEADER + riffSize + (riffSize & 1U);
        for (auto at = riff + LIST_HEADER; at < riffEnd;)
        {
            const auto chunk = file.read(at, LIST_HEADER);
            if (chunk.size() < LIST_HEADER)
            {
                return riff > 0;
            }
            if (chunk.startsWith('\0'))
            {
                return false; // Not a chunk.
            }
            const auto size = qFromLittleEndian<quint32>(chunk.constData() + 4);
            if (chunk.startsWith("LIST") && chunk.endsWith("movi"))
            {
                if (unknown(size))
                {
                    return false;
                }
                if (size > file.size() - at - CHUNK_HEADER)
                {
                    return true;
                }
                break;
            }
            at += CHUNK_HEADER + size + (size & 1U);
        }
        if (unknown(riffSize))
        {
            return false;
        }
        riff = riffEnd;
    }
}

/// ASF (Windows Media). The data object gives its size, and holds data packets of one fixed size, each with whole
/// frames or parts of them. A live broadcast gives no size for the data. Nothing then follows the packets, so it is
/// cut short when the file ends inside one. FFmpeg shortens a frame at a cut without marking it, so the last frame
/// is known to be whole only when the file ends between two packets.
ContainerEnd asfMovieEnd(FileBytes& file)
{
    constexpr char PACKET_START = '\x82'; // Two bytes of error correction data follow, as in every usual packet.
    constexpr qint64 OBJECT_HEADER = 24;
    constexpr qint64 FIRST_HEADER_OBJECT = 30;
    constexpr qint64 DATA_HEADER = 50;
    constexpr qint64 FLAGS = 88;
    constexpr quint32 BROADCAST = 1;
    constexpr quint64 SMALLEST_DATA = 100; // As in FFmpeg. A smaller size was never filled in.
    const auto isObject = [](QByteArrayView bytes, const char* id)
    {
        return bytes.size() >= OBJECT_HEADER && bytes.first(16) == QByteArray::fromHex(id);
    };
    const auto sizeOf = [](const QByteArray& object)
    {
        return qFromLittleEndian<quint64>(object.constData() + 16);
    };
    const auto header = file.read(0, FIRST_HEADER_OBJECT);
    if (!isObject(header, "3026b2758e66cf11a6d900aa0062ce6c") || sizeOf(header) >= static_cast<quint64>(file.size()))
    {
        return {};
    }
    const auto headerEnd = static_cast<qint64>(sizeOf(header));
    quint32 packetSize = 0;
    bool broadcast = false;
    for (auto at = FIRST_HEADER_OBJECT; at < headerEnd;)
    {
        const auto object = file.read(at, FLAGS + 12);
        if (object.size() < OBJECT_HEADER || sizeOf(object) < OBJECT_HEADER || sizeOf(object) > static_cast<quint64>(headerEnd - at))
        {
            return {};
        }
        // The file properties: flags, then the smallest and the largest packet size, which are equal.
        if (isObject(object, "a1dcab8c47a9cf118ee400c00c205365") && object.size() == FLAGS + 12)
        {
            broadcast = (qFromLittleEndian<quint32>(object.constData() + FLAGS) & BROADCAST) != 0;
            packetSize = qFromLittleEndian<quint32>(object.constData() + FLAGS + 8);
        }
        at += static_cast<qint64>(sizeOf(object));
    }
    const auto data = file.read(headerEnd, OBJECT_HEADER);
    const auto packets = file.size() - headerEnd - DATA_HEADER;
    if (!isObject(data, "3626b2758e66cf11a6d900aa0062ce6c") || packets <= 0)
    {
        return {};
    }
    const auto unfinished = packetSize > 0 ? packets % packetSize : 0;
    const bool sizeKnown = !broadcast && sizeOf(data) >= SMALLEST_DATA;
    const bool cut = sizeKnown ? sizeOf(data) > static_cast<quint64>(file.size() - headerEnd)
                               : unfinished > 0 && file.read(file.size() - unfinished, 1).startsWith(PACKET_START);
    return {.cut = cut, .lastFrameWhole = packetSize > 0 && unfinished == 0};
}

// The header of a Flash Video tag: its type, the length of its content (3 bytes), a time (4) and the stream ID (3).
constexpr qint64 FLASH_TAG_HEADER = 11;
constexpr unsigned FLASH_VIDEO = 9;
constexpr std::array FLASH_TAG_TYPES{8U, FLASH_VIDEO, 18U}; // Audio, video and script data.

/// The type of the Flash Video tag that has this header, or 0 if this is not a whole header. The stream ID is always
/// 0. Other data after a movie rarely has that, but 3 of 32 random bytes have a tag's type, and a random length
/// usually goes beyond the end of the file.
unsigned flashTagType(const QByteArray& header)
{
    if (header.size() != FLASH_TAG_HEADER || !header.endsWith(QByteArray(3, '\0')))
    {
        return 0;
    }
    const auto type = byteAt(header, 0) & 0x1FU; // The upper bits are reserved or mark encryption.
    return std::ranges::contains(FLASH_TAG_TYPES, type) ? type : 0U;
}

/// Whether the last bytes of a file, too few for a header, start a Flash Video tag. Such a short piece of other data
/// can look like one more easily, so this asks for more: at least two bytes, a type without its upper bits, a
/// length below 1 MiB, and only zeros in the part of the stream ID that is there.
bool startsFlashTag(const QByteArray& bytes)
{
    constexpr qsizetype STREAM_ID = 8;
    return bytes.size() >= 2 && std::ranges::contains(FLASH_TAG_TYPES, byteAt(bytes, 0)) && byteAt(bytes, 1) < 0x10U &&
           std::ranges::all_of(bytes.sliced(std::min(bytes.size(), STREAM_ID)), [](char byte) { return byte == '\0'; });
}

/// Flash Video. The file is a series of tags, and each is followed by its length. FFmpeg marks a frame that is cut,
/// but does not say that the file ends inside another kind of tag, a tag's header or the length after it. This
/// reads the tags to the end of the file, from `indexed` on if a video tag is there (the last key frame).
bool flashMovieCut(FileBytes& file, std::optional<qint64> indexed)
{
    constexpr qint64 LENGTH_FIELD = 4;
    const auto header = file.read(0, 9);
    if (header.size() < 9 || !header.startsWith("FLV"))
    {
        return false;
    }
    auto at = static_cast<qint64>(qFromBigEndian<quint32>(header.constData() + 5)) + LENGTH_FIELD;
    if (indexed && flashTagType(file.read(*indexed, FLASH_TAG_HEADER)) == FLASH_VIDEO)
    {
        at = *indexed;
    }
    for (auto tag = file.read(at, FLASH_TAG_HEADER);;)
    {
        if (tag.size() < FLASH_TAG_HEADER)
        {
            return startsFlashTag(tag);
        }
        if (flashTagType(tag) == 0)
        {
            return false;
        }
        const auto length = FLASH_TAG_HEADER + (qFromBigEndian<quint32>(tag.constData()) & 0xFFFFFFU);
        if (length > file.size() - at)
        {
            return true;
        }
        at += length;
        // The length after this tag and the header of the next one, in one read.
        const auto next = file.read(at, LENGTH_FIELD + FLASH_TAG_HEADER);
        if (next.size() < LENGTH_FIELD)
        {
            std::array<char, LENGTH_FIELD> expected{};
            qToBigEndian(static_cast<quint32>(length), expected.data());
            return !next.isEmpty() && QByteArrayView(expected).startsWith(next);
        }
        at += LENGTH_FIELD;
        tag = next.sliced(LENGTH_FIELD);
    }
}

/// MPEG program stream. Following its parts from the start would read the whole of a large file, so this looks only
/// near its end. A picture can go on in the next packet, so the last one is never known to be whole.
bool programStreamCut(FileBytes& file)
{
    constexpr qint64 TAIL = qint64{256} * 1024; // Longer than any packet (65541 bytes) with the pack around it.
    const auto tail = file.read(std::max<qint64>(0, file.size() - TAIL), TAIL);
    return detail::checkProgramStreamTail(tail).cut;
}

/// MPEG transport stream: its last 256 KiB decide (detail::checkTransportStreamTail).
ContainerEnd transportStreamEnd(FileBytes& file, int videoId)
{
    constexpr qint64 TAIL = qint64{256} * 1024;
    const auto tail = detail::checkTransportStreamTail(file.read(std::max<qint64>(0, file.size() - TAIL), TAIL), videoId);
    return {.cut = tail.cut, .lastFrameWhole = tail.lastPictureWhole};
}

} // namespace

namespace detail
{

FileBytes::FileBytes(QIODevice& file) : FileBytes(file, file.size())
{}

FileBytes::FileBytes(QIODevice& file, qint64 size) : m_File(file), m_Size(size), m_Position(file.pos())
{}

FileBytes::~FileBytes()
{
    static_cast<void>(restore());
}

bool FileBytes::restore()
{
    // After a failed read, the reader does not use the file again (#477), so it is not moved back either. A move back that
    // fails would leave FFmpeg reading at the wrong place, so it is a failed read too.
    if (!std::exchange(m_Restored, true) && !m_ReadFailed && !m_File.seek(m_Position))
    {
        m_ReadFailed = true;
    }
    return !m_ReadFailed;
}

QByteArray FileBytes::read(qint64 offset, qint64 count)
{
    const auto available = std::min(count, m_Size - offset);
    if (m_Failed || offset < 0 || available <= 0)
    {
        return {};
    }
    if (m_Reads == MAX_READS)
    {
        m_Failed = true;
        return {};
    }
    ++m_Reads;
    auto bytes = m_File.seek(offset) ? m_File.read(available) : QByteArray();
    // As in readBytes(): Qt can return the bytes of a read that failed, with the error set (#477).
    if (bytes.size() != available || hasFileError(m_File))
    {
        m_Failed = true;
        m_ReadFailed = true;
        return {};
    }
    return bytes;
}

bool partsShowCut(PartsOf container, FileBytes& file)
{
    switch (container)
    {
    case PartsOf::FragmentedMp4:
        return fragmentedMp4Cut(file);
    case PartsOf::Matroska:
        return matroskaMovieCut(file, std::nullopt);
    case PartsOf::Avi:
        return aviMovieCut(file);
    case PartsOf::Asf:
        return asfMovieEnd(file).cut;
    case PartsOf::Flash:
        return flashMovieCut(file, std::nullopt);
    }
    return false;
}

TransportStreamTail checkTransportStreamTail(QByteArrayView view, int videoId)
{
    constexpr qsizetype PACKET = 188;
    constexpr qsizetype PACKET_HEADER = 4;
    constexpr qsizetype PES_START = 6; // Start code, stream and length, which does not count these bytes.
    struct Layout
    {
        qsizetype size = 0;
        /// How many bytes come before the packet itself.
        qsizetype prefix = 0;
    };
    // Plain packets, packets after a timestamp (Blu-ray and AVCHD), and packets followed by a checksum.
    constexpr std::array LAYOUTS{Layout{.size = 188}, Layout{.size = 192, .prefix = 4}, Layout{.size = 204}};
    constexpr char SYNC = 0x47;
    constexpr int CHECKED = 5;
    constexpr int FEWEST = 3;
    const auto packetsEndAt = [view](qsizetype end, const Layout& layout)
    {
        int found = 0;
        for (auto at = end - layout.size; at >= 0 && found < CHECKED; at -= layout.size)
        {
            if (view.at(at + layout.prefix) != SYNC)
            {
                return false;
            }
            ++found;
        }
        return found >= FEWEST;
    };
    const auto packetId = [](QByteArrayView packet)
    {
        return static_cast<int>(((byteAt(packet, 1) & 0x1FU) << 8U) | byteAt(packet, 2));
    };
    const auto startsPes = [](QByteArrayView packet)
    {
        return (byteAt(packet, 1) & 0x40U) != 0;
    };
    for (const auto& layout : LAYOUTS)
    {
        for (qsizetype rest = 0; rest < layout.size; ++rest)
        {
            const auto end = view.size() - rest;
            if (!packetsEndAt(end, layout))
            {
                continue;
            }
            // Back to where the last PES packet of the video starts, counting its bytes.
            bool pesComplete = false;
            qsizetype held = 0;
            for (auto at = end - layout.size; at >= 0; at -= layout.size)
            {
                const auto packet = view.sliced(at + layout.prefix, PACKET);
                if (packetId(packet) != videoId || (byteAt(packet, 3) & 0x10U) == 0)
                {
                    continue; // Another stream, or no data.
                }
                const auto skipped = (byteAt(packet, 3) & 0x20U) != 0 ? 1 + static_cast<qsizetype>(byteAt(packet, PACKET_HEADER)) : 0;
                const auto data = packet.sliced(std::min(PACKET_HEADER + skipped, PACKET));
                held += data.size();
                if (startsPes(packet))
                {
                    // A length of 0 means that none is given, as is usual for video.
                    const auto length = data.size() < PES_START ? 0 : static_cast<qsizetype>(qFromBigEndian<quint16>(data.data() + 4));
                    if (length > 0 && held < PES_START + length)
                    {
                        return {.cut = true, .lastPictureWhole = false};
                    }
                    pesComplete = length > 0;
                    break;
                }
            }
            // The file ends inside a packet when another starts after the last whole one.
            const auto partial = view.sliced(end);
            const bool startsAnother = rest > layout.prefix && view.at(end + layout.prefix) == SYNC;
            if (!startsAnother)
            {
                return {};
            }
            // A video PES packet starts with a picture, so the last picture is whole once its PES packet is: when it
            // gave its length and all of it is here, or when the packet that the file ends in starts the next one.
            // Bytes that fill up a packet (stuffing) prove nothing, because they may come in the middle of a picture.
            const auto next = partial.sliced(layout.prefix);
            const bool nextStarts = next.size() >= 3 && packetId(next) == videoId && startsPes(next);
            return {.cut = true, .lastPictureWhole = pesComplete || nextStarts};
        }
    }
    return {};
}

ProgramStreamTail checkProgramStreamTail(QByteArrayView tail)
{
    static constexpr QByteArrayView START_CODE("\0\0\1", 3);
    constexpr unsigned END = 0xB9;
    constexpr unsigned PACK = 0xBA;
    // The length of the part at an offset, or nothing if none starts there. Where the file ends inside the fields
    // that give the length, this is the smallest length, which is more than is left of the file.
    const auto lengthAt = [tail](qsizetype at) -> std::optional<qsizetype>
    {
        const auto part = tail.sliced(at);
        if (part.size() < 4 || !part.startsWith(START_CODE) || byteAt(part, 3) < END)
        {
            return std::nullopt;
        }
        if (byteAt(part, 3) == END)
        {
            return 4;
        }
        if (byteAt(part, 3) != PACK)
        {
            return part.size() < 6 ? 6 : 6 + static_cast<qsizetype>(qFromBigEndian<quint16>(part.data() + 4));
        }
        if (part.size() < 5 || (byteAt(part, 4) & 0xF0U) == 0x20U)
        {
            return 12; // MPEG-1
        }
        if ((byteAt(part, 4) & 0xC0U) != 0x40U)
        {
            return std::nullopt;
        }
        return part.size() < 14 ? 14 : 14 + static_cast<qsizetype>(byteAt(part, 13) & 0x07U); // MPEG-2, with stuffing
    };
    // The places from which the parts led nowhere. They lead nowhere from any earlier start too, so they are not
    // followed again. The one exception is a start code that the file ends directly after, because it shows a cut
    // only when a part leads to it. It is marked here without showing one only when it was itself the start. Starts
    // are tried in order and parts only lead forward, so no later start leads back to it.
    std::vector<bool> followed(static_cast<std::size_t>(tail.size()));
    qsizetype places = 0;
    for (auto start = tail.indexOf(START_CODE); start >= 0; start = tail.indexOf(START_CODE, start + 1))
    {
        for (auto at = start; !followed.at(static_cast<std::size_t>(at));)
        {
            followed.at(static_cast<std::size_t>(at)) = true;
            ++places;
            const auto length = lengthAt(at);
            const auto left = tail.size() - at;
            if (!length)
            {
                if (at > start && tail.sliced(at) == START_CODE)
                {
                    // The file ends after a start code, before the byte that says what it starts.
                    return {.cut = true, .places = places};
                }
                break;
            }
            if (*length >= left)
            {
                return {.cut = *length > left, .places = places};
            }
            at += *length;
        }
    }
    return {.cut = false, .places = places};
}

std::optional<RgbaLayout> paddedRgbaLayout(int width, int height)
{
    constexpr std::int64_t RGBA_BYTES = 4;
    constexpr std::int64_t ALIGNMENT = 64;
    if (width <= 0 || height <= 0)
    {
        return std::nullopt;
    }
    const auto stride = (width * RGBA_BYTES + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
    if (stride > std::numeric_limits<int>::max())
    {
        return std::nullopt;
    }
    return RgbaLayout{.stride = static_cast<int>(stride), .bytes = static_cast<std::size_t>(stride * height + ALIGNMENT)};
}

void RgbaFrameConverter::FreeScale::operator()(SwsContext* context) const
{
    sws_freeContext(context);
}

void RgbaFrameConverter::convertInto(const AVFrame& frame, std::span<std::uint8_t> destination)
{
    const auto layout = paddedRgbaLayout(frame.width, frame.height);
    if (!layout)
    {
        throw VideoError("The video frame dimensions are unsupported.");
    }
    if (destination.size() < layout->bytes)
    {
        throw VideoError("The converted video frame buffer is too small.");
    }
    const auto key = swscaleKey(frame);
    if (!m_Scale || key != m_Key)
    {
        std::unique_ptr<SwsContext, FreeScale> scale(sws_alloc_context());
        if (!scale)
        {
            throw VideoError("Could not allocate the converted video frame.");
        }
        scale->src_w = key.width;
        scale->src_h = key.height;
        scale->src_format = key.sourceFormat;
        scale->src_range = static_cast<int>(key.fullRange);
        scale->dst_w = key.width;
        scale->dst_h = key.height;
        scale->dst_format = key.destinationFormat;
        scale->dst_range = 1;
        scale->flags = static_cast<unsigned>(key.flags);
        requireSuccess(sws_init_context(scale.get(), nullptr, nullptr), "Could not prepare the video frame conversion");
        // Initialisation sets swscale's default BT.601 coefficients; RGBA output is full range.
        requireSuccess(sws_setColorspaceDetails(scale.get(),
                                                sws_getCoefficients(key.matrix),
                                                static_cast<int>(key.fullRange),
                                                sws_getCoefficients(SWS_CS_DEFAULT),
                                                1,
                                                0,
                                                1 << 16,
                                                1 << 16),
                       "Could not set the video frame colour space");
        m_Scale = std::move(scale);
        m_Key = key;
        ++m_ContextsCreated;
    }
    const std::array<std::uint8_t*, 4> planes{destination.data(), nullptr, nullptr, nullptr};
    const std::array<int, 4> strides{layout->stride, 0, 0, 0};
    requireSuccess(sws_scale(m_Scale.get(), frame.data, frame.linesize, 0, frame.height, planes.data(), strides.data()),
                   "Could not convert the video frame");
}

QImage RgbaFrameConverter::convert(const AVFrame& frame)
{
    const auto layout = paddedRgbaLayout(frame.width, frame.height);
    if (!layout)
    {
        throw VideoError("The video frame dimensions are unsupported.");
    }
    std::unique_ptr<std::uint8_t, FreeBuffer> buffer(static_cast<std::uint8_t*>(av_malloc(layout->bytes)));
    if (!buffer)
    {
        throw VideoError("Could not allocate the converted video frame.");
    }
    convertInto(frame, {buffer.get(), layout->bytes});
    // Never let swscale write into a QImage allocation: Qt adds no row padding or spare bytes.
    QImage image(buffer.get(), frame.width, frame.height, layout->stride, QImage::Format_RGBA8888, freeImageBuffer, buffer.get());
    if (image.isNull())
    {
        throw VideoError("Could not allocate the converted video frame.");
    }
    std::ignore = buffer.release(); // The last copy of the image frees the buffer.
    return image;
}

} // namespace detail

int detail::readBytes(void* opaque, std::uint8_t* buffer, int size)
{
    auto& source = *static_cast<MovieSource*>(opaque);
    if (source.failed)
    {
        return AVERROR(EIO);
    }
    auto& file = *source.file;
    // Some file systems accept such a position, and refuse a read there. A size cannot decide this. The file can grow, and
    // QFile can return an old size when the system cannot give the new one.
    if (file.pos() >= POSITION_LIMIT)
    {
        return AVERROR_EOF;
    }
    const auto from = file.pos();
    const auto read = file.read(reinterpret_cast<char*>(buffer), size);
    // When a read fails after some bytes, QFile returns them, with or without the error. Without it, the next read goes on
    // at the right byte or fails, so nothing is skipped.
    if (read < 0 || hasFileError(file) || (read == 0 && file.pos() < source.size))
    {
        source.failed = true;
        return AVERROR(EIO);
    }
    // This read has reached the limit. The file has grown up to there, so the end would not be the end of the movie.
    if (file.pos() >= POSITION_LIMIT)
    {
        source.failed = true;
        return AVERROR(EIO);
    }
    if (read == 0)
    {
        // A read can also return fewer bytes before the end, so only one that returns none finds it.
        source.endFound = source.endFound < 0 ? file.pos() : (std::min)(source.endFound, file.pos());
        return AVERROR_EOF;
    }
    // The size can grow between a check and this read, so the bytes themselves show it.
    if (source.endFound >= 0 && from + read > source.endFound)
    {
        source.grewPastEnd = true;
    }
    return static_cast<int>(read);
}

std::int64_t detail::seekBytes(void* opaque, std::int64_t offset, int whence)
{
    auto& source = *static_cast<MovieSource*>(opaque);
    if (source.failed)
    {
        return AVERROR(EIO);
    }
    const auto mode = whence & ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE)
    {
        // The file can grow after it was opened. With an old size, the Matroska demuxer does not skip an element that ends
        // behind it, and can find old data inside. A smaller size may be wrong. This decides nothing about failures.
        return (std::max)(source.size, source.file->size());
    }

    // AVIO translates seeks into absolute positions. A demuxer can ask for a position before the start, from damaged
    // data for example. That is refused, but no read has failed.
    if (mode != SEEK_SET || offset < 0)
    {
        return AVERROR(EINVAL);
    }
    if (!source.file->seek(offset))
    {
        // Some file systems refuse large positions, and others accept them. One that refuses FIRST_REFUSABLE_SEEK has no
        // larger files, so there, the movie was smaller than that when it was opened. A size of 0 is not known.
        // If it is at least that large now, a failure is real. The present size can only lead to a failure, and never prevent one.
        const bool smallFile = source.size > 0 && source.size < FIRST_REFUSABLE_SEEK && source.file->size() < FIRST_REFUSABLE_SEEK;
        if (offset >= POSITION_LIMIT || (smallFile && offset >= FIRST_REFUSABLE_SEEK))
        {
            if (auto* const file = qobject_cast<QFile*>(source.file.get()))
            {
                file->unsetError(); // A read from QFile's buffer would keep it, and look like a failure.
            }
            return AVERROR(EIO);
        }
        source.failed = true;
        return AVERROR(EIO);
    }
    return offset;
}

struct VideoReader::Impl
{
    Impl(std::unique_ptr<QFile> file, VideoOrientation orientationMode) : mode(orientationMode)
    {
        if (!file || !file->open(QIODevice::ReadOnly))
        {
            throw VideoError("Could not open the video file.");
        }
        name = file->fileName();
        source.file = std::move(file);
        openMovie();
    }

    Impl(std::unique_ptr<StoredMedia> media, VideoOrientation orientationMode) : mode(orientationMode)
    {
        if (!media)
        {
            throw VideoError("Could not open the video file.");
        }
        name = media->name();
        stored = media.get();
        source.file = std::move(media);
        openMovie();
    }

    /// Opens the movie from the start of its file, with new FFmpeg state. If that fails, the reader cannot be used again.
    void openMovie()
    {
        try
        {
            openMovieState();
        }
        catch (...)
        {
            source.failed = true;
            throw;
        }
    }

    void openMovieState()
    {
        codec.reset();
        format.reset();
        io.reset();
        clock.reset();
        nextOrdinal = 0;
        positioned = false;
        // What the last opening learned about the end of the movie (#415).
        av_packet_unref(newest.get());
        hasNewest = false;
        packetsRead = 0;
        timesIncreaseAsStored = true;
        lastSentMarked = false;
        lastShown.reset();
        lastKey = -1;
        containerEnd.reset();
        checkedFrom.reset();
        afterSeek = false;
        soughtTime.reset();
        markedPackets.clear();
        ended = false;
        endFrames.clear();
        cut.reset();
        if (!source.file->seek(0))
        {
            throw VideoReadError("Could not read the video file.");
        }
        source.size = source.file->size();
        source.endFound = -1;
        source.grewPastEnd = false;
        if (source.size >= detail::POSITION_LIMIT)
        {
            throw VideoError("The video file is too large.");
        }

        auto* buffer = static_cast<std::uint8_t*>(av_malloc(IO_BUFFER_SIZE));
        if (buffer == nullptr)
        {
            throw VideoError("Could not allocate the video I/O buffer.");
        }
        io.reset(avio_alloc_context(buffer, IO_BUFFER_SIZE, 0, &source, detail::readBytes, nullptr, detail::seekBytes));
        if (!io)
        {
            av_free(buffer);
            throw VideoError("Could not allocate the video I/O context.");
        }

        format.reset(avformat_alloc_context());
        if (!format)
        {
            throw VideoError("Could not allocate the video format context.");
        }
        format->pb = io.get();
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        // Read only from the supplied device. Playlist and nested protocol opens are disallowed.
        requireSuccess(av_opt_set(format.get(), "protocol_whitelist", "none", 0), "Could not restrict movie input");
        requireSuccess(av_opt_set(format.get(), "format_whitelist", "mov,matroska,avi,asf,flv,mpeg,mpegts,ogg,rm,mxf,yuv4mpegpipe,wav", 0),
                       "Could not restrict movie formats");
        auto* input = format.release();
        const auto result = avformat_open_input(&input, name.toUtf8().constData(), nullptr, nullptr);
        format.reset(input);
        requireReadable();
        constexpr auto UNRECOGNIZED = "Could not recognize the movie format";
        if (result == AVERROR_INVALIDDATA) // Not for too little memory, for example.
            throw NoMovieError(UNRECOGNIZED + std::string(": ") + errorText(result));
        requireSuccess(result, UNRECOGNIZED);
        const auto streams = avformat_find_stream_info(format.get(), nullptr);
        requireReadable();
        requireSuccess(streams, "Could not read the movie streams");

        const AVCodec* decoder = nullptr;
        streamIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        requireSuccess(streamIndex, "The file has no supported video stream");
        const auto* stream = format->streams[streamIndex];
        timeBase = stream->time_base;
        const auto* parameters = stream->codecpar;
        orientation.reset();
        if (mode == VideoOrientation::Display)
        {
            orientation.emplace();
            if (const auto* side =
                    av_packet_side_data_get(parameters->coded_side_data, parameters->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX))
            {
                orientation = displayOrientation(side->data, side->size).value_or(QTransform{});
            }
        }
        codec.reset(avcodec_alloc_context3(decoder));
        if (!codec || !packet || !newest || !decoded)
        {
            throw VideoError("Could not allocate video decoding state.");
        }
        requireSuccess(avcodec_parameters_to_context(codec.get(), parameters), "Could not read the video codec parameters");
        codec->max_pixels = MAX_PIXELS;
        codec->flags |= AV_CODEC_FLAG_COPY_OPAQUE; // Each frame says which packet it was decoded from.
        requireSuccess(avcodec_open2(codec.get(), decoder, nullptr), "Could not open the video decoder");
        isProgramStream = std::string_view(format->iformat->name) == "mpeg";
        isTransportStream = std::string_view(format->iformat->name) == "mpegts";
    }

    /// Takes the decoder's next frame into `decoded`. False when it needs another packet or has been drained.
    bool receiveFrame()
    {
        const auto result = avcodec_receive_frame(codec.get(), decoded.get());
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF)
        {
            return false;
        }
        requireSuccess(result, "Could not decode the video frame");
        return true;
    }

    /// Whether the file has grown past an end that a read found. A demuxer that read up to there can hold a packet that the
    /// end cut short, and decode a wrong picture from it, with the right number and time (#482).
    [[nodiscard]] bool grownPastEnd() const
    {
        return source.grewPastEnd || (source.endFound >= 0 && source.file->size() > source.endFound);
    }

    /// Called before and after each packet is read. Before the first frame or seek, the movie is opened again, but only a few
    /// times for a file that keeps growing. After that, the reader cannot go on at the same place, so it is a read error, and
    /// the caller can open the movie again (#477). Returns whether the movie was opened again.
    bool requireUnchangedEnd()
    {
        if (!grownPastEnd())
        {
            return false;
        }
        if (!positioned && reopenings < MAX_REOPENINGS)
        {
            ++reopenings;
            openMovie();
            return true;
        }
        source.failed = true;
        grew = true;
        throw VideoReadError("The video file changed while it was read.", MediaFailure::Changed);
    }

    /// Throws if reading the file has ever failed. Called after each FFmpeg call that can read, before its result
    /// is used: FFmpeg can report success, or the end of the file, after a failed read.
    void requireReadable() const
    {
        const auto reason = failure();
        if (reason == MediaFailure::None)
        {
            return;
        }
        if (stored == nullptr || (reason != MediaFailure::Damaged && reason != MediaFailure::Changed))
        {
            throw VideoReadError("Could not read the video file.", reason);
        }
        throw VideoReadError(reason == MediaFailure::Changed ? "The project file changed while its video was read."
                                                             : "The video inside the project file is damaged.",
                             reason);
    }

    [[nodiscard]] MediaFailure failure() const
    {
        if (!source.failed && io && io->error >= 0)
        {
            return MediaFailure::None;
        }
        if (stored != nullptr && stored->failure() != MediaFailure::None)
        {
            return stored->failure();
        }
        return grew ? MediaFailure::Changed : MediaFailure::Unreadable;
    }

    /// Sends the decoder one video packet, except the last in the file. Until another packet is read, the newest
    /// one may be the last, which may be cut short, so it is kept in `newest` (#415). False at the end of the file.
    bool sendNextPacket()
    {
        for (;;)
        {
            requireUnchangedEnd();
            const auto result = av_read_frame(format.get(), packet.get());
            requireReadable();
            // The packet can hold bytes from before and after the growth.
            if (requireUnchangedEnd())
            {
                av_packet_unref(packet.get());
                continue;
            }
            if (result == AVERROR_EOF)
            {
                return false;
            }
            requireSuccess(result, "Could not read the next video packet");
            if (packet->stream_index != streamIndex)
            {
                av_packet_unref(packet.get());
                continue;
            }
            if ((packet->flags & AV_PKT_FLAG_KEY) != 0)
            {
                lastKey = packet->pos;
            }
            packet->opaque = std::bit_cast<void*>(static_cast<std::uintptr_t>(++packetsRead));
            timesIncreaseAsStored =
                timesIncreaseAsStored && packet->pts != AV_NOPTS_VALUE && (packetsRead == 1 || packet->pts > lastStored);
            lastStored = packet->pts;
            if (soughtTime && (packet->flags & AV_PKT_FLAG_KEY) != 0)
            {
                markedPackets.push_back(packetsRead);
            }
            std::swap(packet, newest);
            if (std::exchange(hasNewest, true))
            {
                lastSentMarked = (packet->flags & AV_PKT_FLAG_CORRUPT) != 0;
                const auto sent = avcodec_send_packet(codec.get(), packet.get());
                av_packet_unref(packet.get());
                requireSuccess(sent, "Could not submit the video packet");
                return true;
            }
        }
    }

    /// The size that the container checks read up to: where a read found the end of the file, so that they see the bytes
    /// that the demuxer read, also if the file has grown since (#482).
    [[nodiscard]] qint64 checkedSize() const
    {
        return source.endFound >= 0 ? source.endFound : source.file->size();
    }

    /// After a container check: a read of the file that failed is a failure of the reader (#477).
    void requireCheckReadable(FileBytes& bytes)
    {
        if (!bytes.restore())
        {
            source.failed = true;
        }
        requireReadable();
    }

    /// What the container shows about the end of the file. Call it once the demuxer has reached the end.
    ContainerEnd readContainerEnd()
    {
        auto* stream = format->streams[streamIndex];
        const std::string_view name = format->iformat->name;
        const auto start = name == "matroska,webm" || name == "flv" ? lastKeyPlace(stream, lastKey) : std::nullopt;
        if (!containerEnd || start != checkedFrom)
        {
            checkedFrom = start;
            FileBytes bytes(*source.file, checkedSize());
            ContainerEnd end;
            if (name == "mov,mp4,m4a,3gp,3g2,mj2")
            {
                end.cut = indexedFrameMissing(bytes, stream) || fragmentedMp4Cut(bytes);
            }
            else if (name == "matroska,webm")
            {
                end.cut = matroskaMovieCut(bytes, start);
            }
            else if (name == "avi")
            {
                end.cut = aviMovieCut(bytes);
            }
            else if (name == "asf")
            {
                end = asfMovieEnd(bytes);
            }
            else if (name == "flv")
            {
                end.cut = flashMovieCut(bytes, start);
            }
            else if (isProgramStream)
            {
                end = {.cut = programStreamCut(bytes), .lastFrameWhole = false};
            }
            else if (isTransportStream)
            {
                end = transportStreamEnd(bytes, stream->id);
            }
            requireCheckReadable(bytes);
            containerEnd = bytes.failed() ? ContainerEnd{} : end;
        }
        return *containerEnd;
    }

    /// Whether the newest packet is not from a frame of a Flash movie, although FFmpeg takes it for an incomplete one.
    /// FFmpeg does not check a tag's stream ID, so it takes other data after the movie that otherwise starts like a
    /// video tag in the movie's codec for a frame. And if the file ends inside a tag's header, it can take the last
    /// bytes of that for a frame. flashMovieCut() decides whether either shows a cut. The packet's position is where
    /// FFmpeg found the header.
    bool newestIsNoFrame()
    {
        if (!hasNewest || (newest->flags & AV_PKT_FLAG_CORRUPT) == 0 || newest->pos < 0 || std::string_view(format->iformat->name) != "flv")
        {
            return false;
        }
        FileBytes bytes(*source.file, checkedSize());
        const auto header = bytes.read(newest->pos, FLASH_TAG_HEADER);
        requireCheckReadable(bytes);
        // Without a video tag's type, the position is not that of a header, and shows nothing.
        return !header.isEmpty() && (byteAt(header, 0) & 0x1FU) == FLASH_VIDEO && flashTagType(header) == 0;
    }

    using FramePointer = std::unique_ptr<AVFrame, FreeFrame>;

    /// Collects the frames that the decoder returns for the last packets, until it needs another or is drained.
    void collectEndFrames(bool heldBack, std::deque<FramePointer>& frames, std::vector<detail::EndFrame>& described)
    {
        while (receiveFrame())
        {
            FramePointer frame(av_frame_alloc());
            if (!frame)
            {
                throw VideoError("Could not allocate video decoding state.");
            }
            av_frame_move_ref(frame.get(), decoded.get());
            described.push_back(describe(*frame, heldBack));
            frames.push_back(std::move(frame));
        }
    }

    /// Decodes the rest of the movie and puts the frames of it that are shown in `endFrames` (#415), once it is
    /// decided which those are. An incomplete last packet is not decoded at all, so that it cannot affect another
    /// frame. The decoder keeps only a few frames back, and they are in its memory already, so holding them here
    /// takes no more.
    void readEnd()
    {
        ended = true;
        const auto container = readContainerEnd();
        const bool isMpegStream = isProgramStream || isTransportStream;
        const bool isMpegVideo = codec->codec_id == AV_CODEC_ID_MPEG1VIDEO || codec->codec_id == AV_CODEC_ID_MPEG2VIDEO;
        detail::MovieEnd end{.framesHaveSizes = !isMpegStream, .fixedFrameRate = isMpegStream && isMpegVideo, .afterSeek = afterSeek};
        if (newestIsNoFrame())
        {
            av_packet_unref(newest.get());
            hasNewest = false;
        }
        // A packet is marked when some of its data is missing, as where the file ended before all of it could be
        // read. If a parser splits that data into frames, as it does for MPEG-1 in QuickTime, the mark is on the
        // frame before the last one instead. That frame may have been damaged on its own, unless the file is cut.
        const bool newestMarked = hasNewest && (newest->flags & AV_PKT_FLAG_CORRUPT) != 0;
        const bool marked = newestMarked || (lastSentMarked && container.cut);
        // An AVI file that has as many frames as its header promises misses none, even if its list of frames gives
        // a wrong size. FFmpeg numbers the frames from 0 in their decoding times.
        const auto promised = format->streams[streamIndex]->nb_frames;
        const bool allThere = std::string_view(format->iformat->name) == "avi" && promised > 0 && hasNewest && newest->dts == promised - 1;
        end.cut = marked || (container.cut && !allThere);
        const bool incomplete = hasNewest && (marked || (end.cut && !container.lastFrameWhole));

        int dropped = 0;
        std::deque<FramePointer> frames;
        std::vector<detail::EndFrame> described;
        if (incomplete)
        {
            ++dropped;
        }
        else if (hasNewest)
        {
            end.lastPacket = packetsRead;
            const auto sent = avcodec_send_packet(codec.get(), newest.get());
            if (sent == AVERROR_INVALIDDATA && !end.framesHaveSizes)
            {
                end.lastPacketRejected = true;
                ++dropped;
            }
            else
            {
                requireSuccess(sent, "Could not submit the video packet");
            }
            collectEndFrames(false, frames, described);
        }
        av_packet_unref(newest.get());
        hasNewest = false;
        requireSuccess(avcodec_send_packet(codec.get(), nullptr), "Could not drain the video decoder");
        collectEndFrames(true, frames, described);

        const auto decision = detail::decideEnd(described, lastShown, end);
        dropped += static_cast<int>(frames.size() - decision.kept);
        frames.resize(decision.kept);
        endFrames = std::move(frames);
        if (decision.reason)
        {
            cut = {.reason = *decision.reason, .framesKept = static_cast<int>(nextOrdinal + decision.kept), .framesDropped = dropped};
        }
    }

    QImage convertFrame(const AVFrame& frame)
    {
        const auto width = frame.width;
        const auto height = frame.height;
        if (width <= 0 || height <= 0 || static_cast<std::int64_t>(width) * height > MAX_PIXELS)
        {
            throw VideoError("The video frame dimensions are unsupported.");
        }
        auto image = converter.convert(frame);
        if (!orientation)
        {
            return image;
        }
        auto transform = *orientation;
        if (const auto* side = av_frame_get_side_data(&frame, AV_FRAME_DATA_DISPLAYMATRIX))
        {
            transform = displayOrientation(side->data, side->size).value_or(transform);
        }
        return transform.isIdentity() ? image : image.transformed(transform);
    }

    static detail::EndFrame describe(const AVFrame& frame, bool heldBack)
    {
        std::optional<std::int64_t> ticks;
        if (frame.best_effort_timestamp != AV_NOPTS_VALUE)
        {
            ticks = frame.best_effort_timestamp;
        }
        // AVFrame::duration is the frame's packet duration in ticks of the time base, or 0 when unknown.
        return {.ticks = ticks,
                .duration = frame.duration,
                .packet = std::bit_cast<std::uintptr_t>(frame.opaque),
                .damaged = frame.decode_error_flags != 0 || (frame.flags & AV_FRAME_FLAG_CORRUPT) != 0,
                .heldBack = heldBack,
                .repeatedFields = frame.repeat_pict};
    }

    /// Whether a frame needed no other one, so that it is right also after a seek (#455).
    [[nodiscard]] bool isKeyFrame(const AVFrame& frame) const
    {
        const auto* descriptor = avcodec_descriptor_get(codec->codec_id);
        if ((frame.flags & AV_FRAME_FLAG_KEY) != 0 || (descriptor != nullptr && (descriptor->props & AV_CODEC_PROP_INTRA_ONLY) != 0))
        {
            return true;
        }
        // Some decoders, such as those for Sorenson Video 1 and QuickTime Animation, never say it. The container's mark counts
        // unless the decoder says that the frame needed another one.
        const bool mayBe = frame.pict_type == AV_PICTURE_TYPE_NONE || frame.pict_type == AV_PICTURE_TYPE_I;
        return mayBe && std::ranges::contains(markedPackets, std::bit_cast<std::uintptr_t>(frame.opaque));
    }

    /// The next frame in the order in which they are shown, or nothing at the end. It is valid until the next call.
    const AVFrame* nextDecoded()
    {
        // Not even the frames that the decoder already holds are returned after a failed read.
        requireReadable();
        while (!ended)
        {
            if (receiveFrame())
            {
                // From here on, a file that grows is a read error: opening the movie again would start at its beginning.
                positioned = true;
                return decoded.get();
            }
            if (!sendNextPacket())
            {
                readEnd();
            }
        }
        if (endFrames.empty())
        {
            return nullptr;
        }
        decoded = std::move(endFrames.front());
        endFrames.pop_front();
        positioned = true;
        return decoded.get();
    }

    MovieFrame takeFrame(const AVFrame& frame, bool convertPixels, std::optional<std::chrono::nanoseconds> only = {})
    {
        std::optional<std::chrono::nanoseconds> time;
        const auto shown = describe(frame, false);
        const auto stamp = clock.next(shown.ticks, shown.duration);
        if (stamp.ticks)
        {
            time.emplace(av_rescale_q(*stamp.ticks, timeBase, AVRational{.num = 1, .den = 1'000'000'000}));
        }
        lastShown = shown;
        return {.ordinal = nextOrdinal++,
                .presentationTime = time,
                .presentationTicks = stamp.ticks,
                .timeDerived = stamp.derived,
                .contradictsDerived = stamp.contradictsDerived,
                .storedTicks = frame.pts != AV_NOPTS_VALUE ? std::optional(frame.pts) : std::nullopt,
                .image = convertPixels && (!only || time == only) ? convertFrame(frame) : QImage{}};
    }

    // Ordered by size, to keep the padding small.
    std::unique_ptr<AVIOContext, CloseIo> io;
    std::unique_ptr<AVFormatContext, CloseFormat> format;
    std::unique_ptr<AVCodecContext, FreeCodec> codec;
    std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
    std::unique_ptr<AVFrame, FreeFrame> decoded{av_frame_alloc()};
    std::uint64_t nextOrdinal = 0;
    /// The newest video packet, not sent to the decoder yet, when `hasNewest` says that there is one (#415).
    std::unique_ptr<AVPacket, FreePacket> newest{av_packet_alloc()};
    /// How many video packets were read since the movie was opened. A packet's number is its AVPacket::opaque.
    std::uint64_t packetsRead = 0;
    /// The numbers of the packets that the container marked as key frames since the last seek, while `soughtTime`.
    std::vector<std::uint64_t> markedPackets;
    /// The time of the last seek, until a key frame was decoded. Until then, what the decoder returns may not be in the movie
    /// (#455).
    std::optional<std::chrono::nanoseconds> soughtTime;
    /// The presentation time of the last packet read.
    std::int64_t lastStored = 0;
    /// Where the last video packet with a key frame was in the file, or -1.
    std::int64_t lastKey = -1;
    /// Where the container check started; see `containerEnd`.
    std::optional<qint64> checkedFrom;
    PresentationClock clock;
    detail::MovieSource source;
    /// The same device as in `source` if the movie is inside a project file.
    const StoredMedia* stored = nullptr;
    /// A hint for the format.
    QString name;
    /// What is left to show once the demuxer has reached the end of the file (`ended`).
    std::deque<FramePointer> endFrames;
    detail::RgbaFrameConverter converter;
    std::optional<detail::EndFrame> lastShown;
    std::optional<QTransform> orientation;
    int streamIndex = -1;
    /// How often the movie was opened again because its file grew (#482).
    int reopenings = 0;
    AVRational timeBase{};
    std::optional<MovieCut> cut;
    bool isProgramStream = false;
    bool isTransportStream = false;
    bool hasNewest = false;
    /// The packet sent last was marked as corrupt.
    bool lastSentMarked = false;
    /// The presentation time of each packet read so far is later than that of the one stored before it (#460).
    bool timesIncreaseAsStored = true;
    bool afterSeek = false;
    /// The demuxer reached the end of the file. What is left to show is in `endFrames`.
    bool ended = false;
    VideoOrientation mode;
    /// Whether a frame was returned or a seek was made since the movie was opened.
    bool positioned = false;
    /// The file grew after that, so it cannot be read any more.
    bool grew = false;
    /// What the container shows, once it was needed. Its check starts at `checkedFrom`, which changes only if the reader
    /// reached the end before without reading the last key frame, as when a seek led to no frame.
    std::optional<ContainerEnd> containerEnd;
    static constexpr int MAX_REOPENINGS = 8;
};

PresentationClock::Stamp PresentationClock::next(std::optional<std::int64_t> decoderTicks, std::int64_t durationTicks) noexcept
{
    Stamp stamp{.ticks = decoderTicks};
    bool onCadence = false;
    if (decoderTicks)
    {
        onCadence = m_PreviousEnd == decoderTicks;
        stamp.contradictsDerived = m_PreviousDerived && !onCadence;
    }
    else if (m_PreviousEnd && m_PreviousOnCadence)
    {
        stamp = {.ticks = m_PreviousEnd, .derived = true};
        onCadence = true;
    }
    m_PreviousOnCadence = onCadence;
    m_PreviousDerived = stamp.derived;
    m_PreviousEnd = endTicks(stamp.ticks, durationTicks);
    return stamp;
}

void PresentationClock::reset() noexcept
{
    m_PreviousEnd.reset();
    m_PreviousOnCadence = false;
    m_PreviousDerived = false;
}

detail::EndDecision detail::decideEnd(std::span<const EndFrame> frames, const std::optional<EndFrame>& previous, const MovieEnd& end)
{
    const auto before = [frames, &previous](std::size_t number) -> const EndFrame*
    {
        if (number > 0)
        {
            return &frames[number - 1];
        }
        return previous ? &*previous : nullptr;
    };
    const auto damaged = static_cast<std::size_t>(std::ranges::distance(
        frames.begin(),
        std::ranges::find_if(frames, [&end](const EndFrame& frame) { return frame.damaged && frame.packet == end.lastPacket; })));
    bool lastFrameDamaged = false;
    if (damaged < frames.size() && !end.framesHaveSizes)
    {
        const auto* earlier = before(damaged);
        lastFrameDamaged = earlier == nullptr || !earlier->damaged;
    }
    const bool cut = end.cut || end.lastPacketRejected || lastFrameDamaged;
    std::optional<MovieCutReason> reason;
    if (cut)
    {
        reason = end.cut ? MovieCutReason::FileEndsEarly : MovieCutReason::LastFrameDamaged;
    }
    for (std::size_t number = 0; number < frames.size(); ++number)
    {
        const auto& frame = frames[number];
        const auto* earlier = before(number);
        if (lastFrameDamaged && number == damaged)
        {
            return {.kept = number, .reason = reason};
        }
        if (!frame.heldBack)
        {
            continue;
        }
        const auto earlierEnd = earlier != nullptr ? endTicks(earlier->ticks, earlier->duration) : std::nullopt;
        if (cut)
        {
            if (!earlierEnd || frame.ticks != earlierEnd)
            {
                return {.kept = number, .reason = reason};
            }
        }
        else if (end.fixedFrameRate)
        {
            bool missing = false;
            if (earlier == nullptr)
            {
                missing = end.afterSeek && frame.packet != end.lastPacket;
            }
            else
            {
                const auto latestEnd = latestEndTicks(*earlier);
                const auto nextEnd = endTicks(latestEnd, earlier->duration);
                if (latestEnd && nextEnd && frame.ticks)
                {
                    missing = earlier->packet > frame.packet && *frame.ticks > *latestEnd && *frame.ticks >= *nextEnd - 1;
                }
            }
            if (missing)
            {
                return {.kept = number, .reason = MovieCutReason::FrameMissing};
            }
        }
    }
    return {.kept = frames.size(), .reason = reason};
}

VideoReader::VideoReader(const QString& path, VideoOrientation orientation) : VideoReader(std::make_unique<QFile>(path), orientation)
{}

VideoReader::VideoReader(std::unique_ptr<QFile> file, VideoOrientation orientation)
    : m_Impl(std::make_unique<Impl>(std::move(file), orientation))
{}

VideoReader::VideoReader(std::unique_ptr<StoredMedia> media, VideoOrientation orientation)
    : m_Impl(std::make_unique<Impl>(std::move(media), orientation))
{}

VideoReader::~VideoReader() = default;

bool VideoReader::canSeek() const noexcept
{
    // Without an index table, FFmpeg's MXF demuxer goes to an estimated place and gives the frames there the times that were
    // asked for. Nothing shows then that they are others (#564).
    return m_Impl->format == nullptr || std::string_view(m_Impl->format->iformat->name) != "mxf";
}

bool VideoReader::seekTo(std::chrono::nanoseconds time, std::chrono::nanoseconds before)
{
    m_Impl->requireReadable();
    if (!canSeek())
    {
        return false;
    }
    // A seek starts anew, so the movie can be opened again without losing a frame. Without this, the next packet would be
    // a read error.
    if (m_Impl->grownPastEnd())
    {
        m_Impl->openMovie();
    }
    // The times come from the file, so any value is possible.
    const auto from = std::max(time, std::chrono::nanoseconds::min() + before) - before;
    const auto timestamp = av_rescale_q(from.count(), AVRational{.num = 1, .den = 1'000'000'000}, m_Impl->timeBase);
    const auto result = av_seek_frame(m_Impl->format.get(), m_Impl->streamIndex, timestamp, AVSEEK_FLAG_BACKWARD);
    m_Impl->requireReadable();
    if (result < 0)
    {
        return false;
    }
    avcodec_flush_buffers(m_Impl->codec.get());
    av_packet_unref(m_Impl->newest.get());
    m_Impl->hasNewest = false;
    m_Impl->lastSentMarked = false;
    m_Impl->lastShown.reset();
    m_Impl->afterSeek = true;
    m_Impl->soughtTime = time;
    m_Impl->markedPackets.clear();
    m_Impl->ended = false;
    m_Impl->endFrames.clear();
    m_Impl->cut.reset();
    m_Impl->clock.reset();
    m_Impl->nextOrdinal = 0;
    // Opening the movie again would start at its beginning, so growth from here on is a read error.
    m_Impl->positioned = true;
    return true;
}

std::optional<MovieCut> VideoReader::cut() const noexcept
{
    return m_Impl->cut;
}

std::uint64_t VideoReader::packetsWithIncreasingTimes() const noexcept
{
    return m_Impl->timesIncreaseAsStored ? m_Impl->packetsRead : 0;
}

MediaFailure VideoReader::failure() const noexcept
{
    return m_Impl->failure();
}

FrameTimeBase VideoReader::timeBase() const noexcept
{
    const auto base = m_Impl->timeBase;
    return base.num > 0 && base.den > 0 ? FrameTimeBase{.numerator = base.num, .denominator = base.den} : FrameTimeBase{};
}

std::optional<MovieFrame> VideoReader::readNext()
{
    return readFrame(true);
}

std::optional<MovieFrame> VideoReader::readTowards(std::chrono::nanoseconds time)
{
    return readFrame(true, time);
}

std::optional<MovieFrame> VideoReader::skipNext()
{
    return readFrame(false);
}

std::optional<MovieFrame> VideoReader::readFrame(bool convertPixels, std::optional<std::chrono::nanoseconds> only)
{
    try
    {
        return decodeNext(convertPixels, only);
    }
    catch (const VideoReadError& error)
    {
        // Without a seek, the frames were counted from the start.
        if (m_Impl->afterSeek)
        {
            throw;
        }
        throw VideoReadError(error.what(), error.failure(), m_Impl->nextOrdinal);
    }
}

std::optional<MovieFrame> VideoReader::decodeNext(bool convertPixels, std::optional<std::chrono::nanoseconds> only)
{
    for (;;)
    {
        const auto* frame = m_Impl->nextDecoded();
        if (frame == nullptr)
        {
            return std::nullopt;
        }
        if (!m_Impl->soughtTime || m_Impl->isKeyFrame(*frame))
        {
            m_Impl->soughtTime.reset();
            return m_Impl->takeFrame(*frame, convertPixels, only);
        }
        // Its time still counts for the frames after it.
        const auto withheld = m_Impl->takeFrame(*frame, false);
        m_Impl->nextOrdinal = 0;
        // This was the wanted frame, or it cannot come any more. So the rest of the movie is not read for it.
        if (withheld.presentationTime >= m_Impl->soughtTime)
        {
            return std::nullopt;
        }
    }
}

std::shared_ptr<const MovieTimeline> retainMovieTimeline(const QString& path, VideoOrientation orientation, MovieIndex& index)
{
    const QFileInfo file(path);
    return std::make_shared<const MovieTimeline>(MovieTimeline{.physicalPath = file.canonicalFilePath(),
                                                               .fileSize = file.size(),
                                                               .modifiedMsecs = file.lastModified().toMSecsSinceEpoch(),
                                                               .displayOrientation = orientation == VideoOrientation::Display,
                                                               .frameCount = index.frameCount,
                                                               .presentationTimes = std::move(index.presentationTimes),
                                                               .cut = index.cut,
                                                               .storedTimes = index.storedTimes});
}

bool matchesMovieTimeline(const MovieTimeline& timeline, const QString& path, VideoOrientation orientation)
{
    const QFileInfo file(path);
    return timeline.frameCount > 0 && !timeline.physicalPath.isEmpty() && file.isFile() &&
           timeline.physicalPath == file.canonicalFilePath() && timeline.fileSize == file.size() &&
           timeline.modifiedMsecs == file.lastModified().toMSecsSinceEpoch() &&
           timeline.displayOrientation == (orientation == VideoOrientation::Display);
}

detail::MovieIndexBuilder::MovieIndexBuilder(FrameTimeBase timeBase)
    : m_TimeBase(timeBase), m_Precision({.numerator = timeBase.numerator, .denominator = timeBase.denominator})
{}

void detail::MovieIndexBuilder::endCompleteSeries()
{
    if (m_Index.untimedFrames.empty())
    {
        m_Index.knownTimes.assign(m_Index.presentationTimes.begin(), m_Index.presentationTimes.end());
        m_Index.frameTimes.clear();
        m_Index.presentationTimes.clear();
    }
}

void detail::MovieIndexBuilder::withdrawDerivedRun()
{
    if (m_DerivedRun == 0)
    {
        return;
    }
    endCompleteSeries();
    for (int number = m_Index.frameCount - m_DerivedRun; number < m_Index.frameCount; ++number)
    {
        m_Index.knownTimes.at(static_cast<std::size_t>(number)).reset();
        m_Index.untimedFrames.push_back(number);
    }
    m_Index.derivedTimes -= m_DerivedRun;
    m_Latest = m_LatestBeforeRun;
    m_DerivedRun = 0;
}

void detail::MovieIndexBuilder::clearTimes()
{
    m_DerivedRun = 0;
    m_Index.frameTimes.clear();
    m_Index.presentationTimes.clear();
    m_Index.untimedFrames.clear();
    m_Index.knownTimes.clear();
    m_Index.derivedTimes = 0;
}

bool detail::MovieIndexBuilder::reorderStoredTimes()
{
    if (!m_AllStored || m_Stored.size() < 3 || !m_TimeBase.known())
    {
        return false;
    }
    std::ranges::sort(m_Stored);
    std::int64_t shortest = std::numeric_limits<std::int64_t>::max();
    std::int64_t longest = 0;
    for (std::size_t frame = 1; frame < m_Stored.size(); ++frame)
    {
        const auto step = m_Stored[frame] - m_Stored[frame - 1];
        shortest = std::min(shortest, step);
        longest = std::max(longest, step);
    }
    // An encoder gives a frame the decoding time of one that is shown a few frames earlier or later. Only if all the steps are
    // the same does that not matter. They can differ by a tick, because times are rounded to whole ticks.
    constexpr std::int64_t FINE_STEP = 10;
    if (shortest <= 0 || longest - shortest > 1 || (longest != shortest && shortest < FINE_STEP))
    {
        return false;
    }
    const AVRational timeBase{.num = m_TimeBase.numerator, .den = m_TimeBase.denominator};
    const auto nanoseconds = [timeBase](std::int64_t ticks)
    {
        return std::chrono::nanoseconds(av_rescale_q(ticks, timeBase, AVRational{.num = 1, .den = 1'000'000'000}));
    };
    const auto start = std::chrono::duration<double>(nanoseconds(m_Stored.front())).count();
    m_Precision = science::TimestampPrecision({.numerator = m_TimeBase.numerator, .denominator = m_TimeBase.denominator});
    m_Index.frameTimes.reserve(m_Stored.size());
    for (const auto ticks : m_Stored)
    {
        m_Index.frameTimes.push_back(std::chrono::duration<double>(nanoseconds(ticks)).count() - start);
        m_Precision.add(ticks);
    }
    return true;
}

void detail::MovieIndexBuilder::add(const MovieFrame& frame)
{
    if (frame.storedTicks)
    {
        // FFmpeg can also change a time without such a pair, if another frame has none.
        const bool changed = frame.presentationTicks && frame.presentationTicks != frame.storedTicks;
        m_StoredContradict = m_StoredContradict || changed || (m_LastStored && *frame.storedTicks <= *m_LastStored);
        m_LastStored = frame.storedTicks;
    }
    if (m_AllStored && frame.storedTicks)
    {
        m_Stored.push_back(*frame.storedTicks);
    }
    else
    {
        m_AllStored = false;
        m_Stored.clear();
    }
    if (!m_Ordered)
    {
        ++m_Index.frameCount;
        return;
    }
    const bool timed = frame.presentationTime && frame.presentationTicks;
    if (!timed || frame.contradictsDerived)
    {
        // Nothing confirms the derived times directly before this frame.
        withdrawDerivedRun();
    }
    const auto ordinal = m_Index.frameCount++;
    if (!timed)
    {
        // This frame's time is unknown; the others keep theirs (#414).
        endCompleteSeries();
        m_Index.untimedFrames.push_back(ordinal);
        m_Index.knownTimes.emplace_back();
        return;
    }
    const auto seconds = std::chrono::duration<double>(*frame.presentationTime).count();
    m_Start = m_Start.value_or(seconds);
    const auto relative = seconds - *m_Start;
    if (m_Latest && !(relative > *m_Latest))
    {
        m_Ordered = false;
        clearTimes();
        return;
    }
    if (!frame.timeDerived)
    {
        m_DerivedRun = 0;
    }
    else
    {
        if (m_DerivedRun == 0)
        {
            m_LatestBeforeRun = m_Latest;
        }
        ++m_DerivedRun;
        ++m_Index.derivedTimes;
    }
    m_Latest = relative;
    if (m_Index.untimedFrames.empty())
    {
        m_Index.frameTimes.push_back(relative);
        m_Index.presentationTimes.push_back(*frame.presentationTime);
        m_Precision.add(*frame.presentationTicks);
    }
    else
    {
        m_Index.knownTimes.emplace_back(*frame.presentationTime);
    }
}

MovieIndex detail::MovieIndexBuilder::finish(std::uint64_t packetsWithIncreasingTimes)
{
    // If the stored times go back (#460) or repeat (#463), FFmpeg guesses others, also for later frames. They can increase and
    // still be wrong, so none is kept.
    if (!m_Ordered || m_StoredContradict)
    {
        clearTimes();
        // A packet whose frame is not shown, for example because of an edit list, takes its time with it. The other times can then
        // still be evenly spaced and belong to the wrong frames.
        const bool reordered = m_StoredContradict && packetsWithIncreasingTimes == m_Stored.size() && reorderStoredTimes();
        m_Index.storedTimes = reordered ? StoredTimes::Reordered : StoredTimes::Refused;
    }
    if (m_DerivedRun > MAX_UNCHECKED_DERIVED_FRAMES)
    {
        withdrawDerivedRun();
    }
    // The time base and the precision inferred from the timestamps (#335) describe the frame times, so they are
    // known exactly when the frame times are.
    if (!m_Index.frameTimes.empty() && m_TimeBase.known())
    {
        const auto inferred = m_Precision.precision();
        m_Index.timeBase = m_TimeBase;
        m_Index.timeBase.precisionNumerator = inferred.numerator;
        m_Index.timeBase.precisionDenominator = inferred.denominator;
    }
    return std::move(m_Index);
}

MovieIndex buildMovieIndex(const QString& path, VideoOrientation orientation, const std::atomic_bool& cancelled)
{
    if (cancelled)
    {
        return {};
    }
    try
    {
        VideoReader reader(path, orientation);
        return buildMovieIndex(reader, cancelled);
    }
    catch (const VideoError&)
    {
        return {};
    }
}

MovieIndex buildMovieIndex(VideoReader& reader, const std::atomic_bool& cancelled)
{
    constexpr int MAX_INDEXED_FRAMES = 2'000'000;
    try
    {
        detail::MovieIndexBuilder builder(reader.timeBase());
        while (!cancelled)
        {
            const auto frame = builder.frameCount() == 0 ? reader.readNext() : reader.skipNext();
            if (!frame)
            {
                const auto cut = reader.cut();
                auto index = builder.finish(cut ? 0 : reader.packetsWithIncreasingTimes()); // A cut movie can miss frames at its end.
                index.cut = cut;
                return index;
            }
            if (builder.frameCount() == MAX_INDEXED_FRAMES)
            {
                return {};
            }
            builder.add(*frame);
        }
    }
    catch (const VideoError&)
    {
        return {};
    }
    return {};
}

} // namespace motrack
