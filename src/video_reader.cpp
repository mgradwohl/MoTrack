#include "video_reader.hpp"

#include "science/motion/timestamp_precision.hpp"
#include "video_reader_detail.hpp"
#include "workspace_document.hpp"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QTransform>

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

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

constexpr int IO_BUFFER_SIZE = 32 * 1024;
constexpr std::int64_t MAX_PIXELS = std::int64_t{32} * 1024 * 1024;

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

void requireSuccess(int result, std::string_view operation)
{
    if (result < 0)
    {
        std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
        av_strerror(result, message.data(), message.size());
        throw VideoError(std::string(operation) + ": " + message.data());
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

} // namespace

namespace detail
{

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
    if (read < 0 || file.error() != QFileDevice::NoError || (read == 0 && file.pos() < source.size))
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
            source.file->unsetError(); // A read from QFile's buffer would keep it, and look like a failure.
            return AVERROR(EIO);
        }
        source.failed = true;
        return AVERROR(EIO);
    }
    return offset;
}

struct VideoReader::Impl
{
    Impl(std::unique_ptr<QFile> file, VideoOrientation orientationMode) : source{.file = std::move(file)}, mode(orientationMode)
    {
        if (!source.file || !source.file->open(QIODevice::ReadOnly))
        {
            throw VideoError("Could not open the video file.");
        }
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
        draining = false;
        positioned = false;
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
        // Read only from the supplied QFile. Playlist and nested protocol opens are disallowed.
        requireSuccess(av_opt_set(format.get(), "protocol_whitelist", "none", 0), "Could not restrict movie input");
        requireSuccess(av_opt_set(format.get(), "format_whitelist", "mov,matroska,avi,asf,flv,mpeg,mpegts,ogg,rm,mxf,yuv4mpegpipe,wav", 0),
                       "Could not restrict movie formats");
        auto* input = format.release();
        const auto name = source.file->fileName().toUtf8();
        const auto result = avformat_open_input(&input, name.constData(), nullptr, nullptr);
        format.reset(input);
        requireReadable();
        requireSuccess(result, "Could not recognize the movie format");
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
        if (!codec || !packet || !decoded)
        {
            throw VideoError("Could not allocate video decoding state.");
        }
        requireSuccess(avcodec_parameters_to_context(codec.get(), parameters), "Could not read the video codec parameters");
        codec->max_pixels = MAX_PIXELS;
        requireSuccess(avcodec_open2(codec.get(), decoder, nullptr), "Could not open the video decoder");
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
        throw VideoReadError("The video file changed while it was read.");
    }

    /// Throws if reading the file has ever failed. Called after each FFmpeg call that can read, before its result
    /// is used: FFmpeg can report success, or the end of the file, after a failed read.
    void requireReadable() const
    {
        if (source.failed || !io || io->error < 0)
        {
            throw VideoReadError("Could not read the video file.");
        }
    }

    void sendNextPacket()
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
                requireSuccess(avcodec_send_packet(codec.get(), nullptr), "Could not drain the video decoder");
                draining = true;
                return;
            }
            requireSuccess(result, "Could not read the next video packet");
            const bool video = packet->stream_index == streamIndex;
            const auto sent = video ? avcodec_send_packet(codec.get(), packet.get()) : 0;
            av_packet_unref(packet.get());
            if (video)
            {
                requireSuccess(sent, "Could not submit the video packet");
                return;
            }
        }
    }

    QImage convertFrame()
    {
        const auto width = decoded->width;
        const auto height = decoded->height;
        if (width <= 0 || height <= 0 || static_cast<std::int64_t>(width) * height > MAX_PIXELS)
        {
            throw VideoError("The video frame dimensions are unsupported.");
        }
        auto image = converter.convert(*decoded);
        if (!orientation)
        {
            return image;
        }
        auto transform = *orientation;
        if (const auto* side = av_frame_get_side_data(decoded.get(), AV_FRAME_DATA_DISPLAYMATRIX))
        {
            transform = displayOrientation(side->data, side->size).value_or(transform);
        }
        return transform.isIdentity() ? image : image.transformed(transform);
    }

    MovieFrame takeFrame(bool convertPixels)
    {
        std::optional<std::chrono::nanoseconds> time;
        std::optional<std::int64_t> decoderTicks;
        if (decoded->best_effort_timestamp != AV_NOPTS_VALUE)
        {
            decoderTicks = decoded->best_effort_timestamp;
        }
        // AVFrame::duration is the frame's packet duration in ticks of the time base, or 0 when unknown.
        const auto stamp = clock.next(decoderTicks, decoded->duration);
        if (stamp.ticks)
        {
            time.emplace(av_rescale_q(*stamp.ticks, timeBase, AVRational{.num = 1, .den = 1'000'000'000}));
        }
        return {.ordinal = nextOrdinal++,
                .presentationTime = time,
                .presentationTicks = stamp.ticks,
                .timeDerived = stamp.derived,
                .contradictsDerived = stamp.contradictsDerived,
                .image = convertPixels ? convertFrame() : QImage{}};
    }

    detail::MovieSource source;
    std::unique_ptr<AVIOContext, CloseIo> io;
    std::unique_ptr<AVFormatContext, CloseFormat> format;
    std::unique_ptr<AVCodecContext, FreeCodec> codec;
    std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
    std::unique_ptr<AVFrame, FreeFrame> decoded{av_frame_alloc()};
    detail::RgbaFrameConverter converter;
    AVRational timeBase{};
    std::optional<QTransform> orientation;
    PresentationClock clock;
    int streamIndex = -1;
    std::uint64_t nextOrdinal = 0;
    bool draining = false;
    VideoOrientation mode;
    /// Whether a frame was returned or a seek was made since the movie was opened.
    bool positioned = false;
    /// How often the movie was opened again because its file grew (#482).
    int reopenings = 0;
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
    m_PreviousEnd.reset();
    if (stamp.ticks && durationTicks > 0 && *stamp.ticks <= std::numeric_limits<std::int64_t>::max() - durationTicks)
    {
        m_PreviousEnd = *stamp.ticks + durationTicks;
    }
    return stamp;
}

void PresentationClock::reset() noexcept
{
    m_PreviousEnd.reset();
    m_PreviousOnCadence = false;
    m_PreviousDerived = false;
}

VideoReader::VideoReader(const QString& path, VideoOrientation orientation) : VideoReader(std::make_unique<QFile>(path), orientation)
{}

VideoReader::VideoReader(std::unique_ptr<QFile> file, VideoOrientation orientation)
    : m_Impl(std::make_unique<Impl>(std::move(file), orientation))
{}

VideoReader::~VideoReader() = default;

bool VideoReader::seekTo(std::chrono::nanoseconds time)
{
    m_Impl->requireReadable();
    // A seek starts anew, so the movie can be opened again without losing a frame. Without this, the next packet would be
    // a read error.
    if (m_Impl->grownPastEnd())
    {
        m_Impl->openMovie();
    }
    const auto timestamp = av_rescale_q(time.count(), AVRational{.num = 1, .den = 1'000'000'000}, m_Impl->timeBase);
    const auto result = av_seek_frame(m_Impl->format.get(), m_Impl->streamIndex, timestamp, AVSEEK_FLAG_BACKWARD);
    m_Impl->requireReadable();
    if (result < 0)
    {
        return false;
    }
    avcodec_flush_buffers(m_Impl->codec.get());
    m_Impl->clock.reset();
    m_Impl->draining = false;
    m_Impl->nextOrdinal = 0;
    // Opening the movie again would start at its beginning, so growth from here on is a read error.
    m_Impl->positioned = true;
    return true;
}

FrameTimeBase VideoReader::timeBase() const noexcept
{
    const auto base = m_Impl->timeBase;
    return base.num > 0 && base.den > 0 ? FrameTimeBase{.numerator = base.num, .denominator = base.den} : FrameTimeBase{};
}

std::optional<MovieFrame> VideoReader::readNext()
{
    return decodeNext(true);
}

std::optional<MovieFrame> VideoReader::skipNext()
{
    return decodeNext(false);
}

std::optional<MovieFrame> VideoReader::decodeNext(bool convertPixels)
{
    // Not even the frames that the decoder already holds are returned after a failed read.
    m_Impl->requireReadable();
    for (;;)
    {
        const auto result = avcodec_receive_frame(m_Impl->codec.get(), m_Impl->decoded.get());
        if (result == AVERROR_EOF)
        {
            return std::nullopt;
        }
        if (result != AVERROR(EAGAIN) || m_Impl->draining)
        {
            requireSuccess(result, "Could not decode the video frame");
            m_Impl->positioned = true;
            return m_Impl->takeFrame(convertPixels);
        }
        m_Impl->sendNextPacket();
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
                                                               .presentationTimes = std::move(index.presentationTimes)});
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

void detail::MovieIndexBuilder::add(const MovieFrame& frame)
{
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
        m_DerivedRun = 0;
        m_Index.frameTimes.clear();
        m_Index.presentationTimes.clear();
        m_Index.untimedFrames.clear();
        m_Index.knownTimes.clear();
        m_Index.derivedTimes = 0;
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

MovieIndex detail::MovieIndexBuilder::finish()
{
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
                return builder.finish();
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
