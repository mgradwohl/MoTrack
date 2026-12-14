#pragma once

#include "video_reader.hpp"

#include <QFile>
#include <QString>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace motrack::test
{

// Synthetic movies, and files whose reads fail.

inline constexpr qint64 BLOCK = 4096;

/// How reading fails. Shared by all the files that a test opens, so that a failure that happens once is over for them all.
struct Fault
{
    enum class Kind : std::uint8_t
    {
        Permanent, ///< Every read that includes the block fails.
        Once,      ///< The first one fails. After that, the block can be read.
        Shorter,   ///< The file ends at the block, although it was longer when it was opened.
        Seek,      ///< The first seek to the block or behind it fails.
        Partial,   ///< The first read gets only the bytes before the block's end, and the file reports an error.
    };

    Kind kind = Kind::Permanent;
    qint64 block = 0;
    bool armed = false;
    /// How often the fault took effect, also as a read that only got the bytes before it.
    int hits = 0;
    /// Failed calls, and later reads and seeks of the same file.
    int failures = 0;
    int usesAfterFailure = 0;
    /// The size that the file reports until it has been read, or nothing for its real size.
    std::optional<qint64> firstSize;
    /// The size that the file reports once it has been read, or nothing for its real size.
    std::optional<qint64> laterSize;
    /// Refuse seeks behind the end and report a file error, as some file systems do for very large positions.
    bool refusePastEnd = false;
    int refusedPastEnd = 0;
    /// Seeks to here or later are refused with a file error.
    std::optional<qint64> refuseSeeksFrom;
    int refusedSeeks = 0;
    /// Reads that start here or later fail: with -1, or with this many bytes (0 or more) and a file error.
    std::optional<qint64> failReadsFrom;
    std::optional<qint64> failedReadResult;
    int failedReads = 0;
    /// Added to the position that the file reports, for positions that a file system can refuse.
    qint64 positionOffset = 0;
    int reads = 0;
    /// Called before each read.
    std::function<void()> onRead;
    /// The size of the block, and the most bytes that one read returns.
    qint64 size = BLOCK;
    qint64 mostRead = std::numeric_limits<qint64>::max();
};

class FaultyFile : public QFile
{
  public:
    FaultyFile(const QString& path, std::shared_ptr<Fault> fault, OpenMode extra = Unbuffered)
        : QFile(path), m_Fault(std::move(fault)), m_Extra(extra)
    {}

    /// Without QIODevice's buffer, each read of the reader arrives in readData() at its own position.
    bool open(OpenMode mode) override
    {
        m_Failed = false;
        return QFile::open(mode | m_Extra);
    }

    [[nodiscard]] qint64 size() const override
    {
        const auto& reported = m_Read ? m_Fault->laterSize : m_Fault->firstSize;
        return reported ? *reported : QFile::size();
    }

    [[nodiscard]] qint64 pos() const override
    {
        return QFile::pos() + m_Fault->positionOffset;
    }

    bool seek(qint64 position) override
    {
        noteUse();
        if (m_Fault->refuseSeeksFrom && position >= *m_Fault->refuseSeeksFrom)
        {
            ++m_Fault->refusedSeeks;
            setFileError();
            return false;
        }
        const bool pastEnd = position > QFile::size();
        if (pastEnd && m_Fault->refusePastEnd)
        {
            ++m_Fault->refusedPastEnd;
            setFileError();
            return false;
        }
        if (!pastEnd && m_Fault->armed && m_Fault->kind == Fault::Kind::Seek && position >= m_Fault->block)
        {
            ++m_Fault->hits;
            m_Fault->armed = false;
            fail();
            return false;
        }
        return QFile::seek(position);
    }

  protected:
    qint64 readData(char* data, qint64 size) override
    {
        noteUse();
        m_Read = true;
        ++m_Fault->reads;
        if (m_Fault->onRead)
            m_Fault->onRead();
        size = std::min(size, m_Fault->mostRead);
        const auto position = pos();
        if (m_Fault->failReadsFrom && position >= *m_Fault->failReadsFrom)
        {
            ++m_Fault->failedReads;
            if (!m_Fault->failedReadResult)
                return -1;
            std::fill_n(data, *m_Fault->failedReadResult, 'x');
            setFileError();
            return *m_Fault->failedReadResult;
        }
        const auto end = m_Fault->block + m_Fault->size;
        if (!m_Fault->armed || m_Fault->kind == Fault::Kind::Seek || position + size <= m_Fault->block)
            return QFile::readData(data, size);
        if (m_Fault->kind == Fault::Kind::Shorter)
        {
            ++m_Fault->hits;
            if (position < m_Fault->block)
                return QFile::readData(data, m_Fault->block - position);
            fail();
            return 0;
        }
        if (position >= end)
            return QFile::readData(data, size);
        ++m_Fault->hits;
        m_Fault->armed = m_Fault->kind == Fault::Kind::Permanent;
        fail();
        if (m_Fault->kind != Fault::Kind::Partial)
            return -1;
        const auto read = QFile::readData(data, std::min(size, end - position));
        setFileError();
        return read;
    }

  private:
    void noteUse()
    {
        m_Fault->usesAfterFailure += m_Failed ? 1 : 0;
    }

    /// Makes QFile report an error. Mapping nothing fails everywhere and does not move the position. A failed resize()
    /// also reports an error, but can move it.
    void setFileError()
    {
        const auto position = pos();
        EXPECT_EQ(map(0, 0), nullptr);
        EXPECT_NE(error(), QFileDevice::NoError);
        EXPECT_EQ(pos(), position);
    }

    void fail()
    {
        m_Failed = true;
        ++m_Fault->failures;
    }

    std::shared_ptr<Fault> m_Fault;
    OpenMode m_Extra;
    bool m_Failed = false;
    bool m_Read = false;
};

struct Movie
{
    const char* name;
    const char* muxer;
    const char* encoder;
    int bFrames;
    /// Moves the index of an MP4 or MOV movie from its end to its start.
    bool fastStart = false;
    /// Writes a Matroska movie without an index.
    bool live = false;
    int keyInterval = 10;
    /// Writes the decoding times as presentation times, as some programs do (#460).
    bool onlyDecodingTimes = false;
    /// Gives this frame the presentation time of the one shown before it (#463). 0 changes nothing.
    int repeatedTime = 0;
    /// With onlyDecodingTimes: decoding starts before 0, and the edit list of an MP4 file hides the frames before that.
    bool decodingStartsBeforeZero = false;
    /// Added to all times, in frames.
    std::int64_t firstTime = 0;
};

inline std::ostream& operator<<(std::ostream& stream, const Movie& movie)
{
    return stream << movie.name;
}

/// The key frames are 10 frames apart, unless the movie says something else.
inline constexpr int FRAMES = 40;
inline constexpr int RATE = 25;

inline void require(bool valid, const char* what)
{
    if (!valid)
        throw std::runtime_error(what);
}

/// Writes a movie of noise, which needs so much space that the reader does not read it all while it opens it.
inline void writeMovie(const QString& path, const Movie& movie, int frames = FRAMES, int rate = RATE)
{
    AVFormatContext* raw = nullptr;
    require(avformat_alloc_output_context2(&raw, nullptr, movie.muxer, path.toUtf8().constData()) >= 0, "No muxer.");
    const std::unique_ptr<AVFormatContext, decltype([](AVFormatContext* context) { avformat_free_context(context); })> format(raw);
    const auto* encoder = avcodec_find_encoder_by_name(movie.encoder);
    require(encoder != nullptr, "No encoder.");
    const std::unique_ptr<AVCodecContext, decltype([](AVCodecContext* context) { avcodec_free_context(&context); })> codec(
        avcodec_alloc_context3(encoder));
    codec->width = 160;
    codec->height = 96;
    codec->pix_fmt = AV_PIX_FMT_YUV420P;
    codec->time_base = {.num = 1, .den = rate};
    codec->framerate = {.num = rate, .den = 1};
    codec->gop_size = movie.keyInterval;
    codec->max_b_frames = movie.bFrames;
    codec->flags |= AV_CODEC_FLAG_QSCALE | AV_CODEC_FLAG_BITEXACT;
    codec->global_quality = 2 * FF_QP2LAMBDA;
    if ((format->oformat->flags & AVFMT_GLOBALHEADER) != 0)
        codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    require(avcodec_open2(codec.get(), encoder, nullptr) >= 0, "The encoder did not open.");
    auto* stream = avformat_new_stream(format.get(), nullptr);
    stream->time_base = codec->time_base;
    stream->avg_frame_rate = codec->framerate;
    require(avcodec_parameters_from_context(stream->codecpar, codec.get()) >= 0, "No stream parameters.");
    require(avio_open(&format->pb, path.toUtf8().constData(), AVIO_FLAG_WRITE) >= 0, "The movie file did not open.");
    const std::unique_ptr<AVIOContext, decltype([](AVIOContext* context) { avio_close(context); })> output(format->pb);
    AVDictionary* options = nullptr;
    if (movie.fastStart)
        av_dict_set(&options, "movflags", "+faststart", 0);
    if (movie.live)
        av_dict_set(&options, "live", "1", 0);
    const auto header = avformat_write_header(format.get(), &options);
    const auto unused = av_dict_count(options);
    av_dict_free(&options);
    require(header >= 0 && unused == 0, "No header.");
    const std::unique_ptr<AVPacket, decltype([](AVPacket* packet) { av_packet_free(&packet); })> packet(av_packet_alloc());
    const std::unique_ptr<AVFrame, decltype([](AVFrame* frame) { av_frame_free(&frame); })> frame(av_frame_alloc());
    frame->format = codec->pix_fmt;
    frame->width = codec->width;
    frame->height = codec->height;
    require(av_frame_get_buffer(frame.get(), 0) >= 0, "No frame buffer.");
    std::optional<std::int64_t> firstDecoding;
    const auto drain = [&]
    {
        while (avcodec_receive_packet(codec.get(), packet.get()) >= 0)
        {
            if (movie.repeatedTime > 0 && packet->pts == movie.repeatedTime)
                --packet->pts;
            if (movie.onlyDecodingTimes)
            {
                // With B-frames, decoding starts before 0. An MP4 file would leave out what is shown before 0.
                firstDecoding = firstDecoding.value_or(packet->dts);
                if (!movie.decodingStartsBeforeZero)
                    packet->dts -= *firstDecoding;
                packet->pts = packet->dts;
            }
            packet->pts += movie.firstTime;
            packet->dts += movie.firstTime;
            av_packet_rescale_ts(packet.get(), codec->time_base, stream->time_base);
            packet->stream_index = stream->index;
            require(av_interleaved_write_frame(format.get(), packet.get()) >= 0, "A packet was not written.");
        }
    };
    std::uint32_t noise = 1;
    for (int number = 0; number < frames; ++number)
    {
        require(av_frame_make_writable(frame.get()) >= 0, "The frame is not writable.");
        for (int plane = 0; plane < 3; ++plane)
            for (int row = 0; row < (plane == 0 ? frame->height : frame->height / 2); ++row)
                for (int column = 0; column < (plane == 0 ? frame->width : frame->width / 2); ++column)
                {
                    noise = noise * 1664525U + 1013904223U;
                    frame->data[plane][row * frame->linesize[plane] + column] = static_cast<std::uint8_t>(64 + (noise >> 25));
                }
        frame->pts = number;
        require(avcodec_send_frame(codec.get(), frame.get()) >= 0, "A frame was not encoded.");
        drain();
    }
    require(avcodec_send_frame(codec.get(), nullptr) >= 0, "The encoder was not drained.");
    drain();
    require(av_write_trailer(format.get()) >= 0, "No trailer.");
}

inline std::vector<MovieFrame> readAll(VideoReader& reader)
{
    std::vector<MovieFrame> frames;
    while (auto frame = reader.readNext())
        frames.push_back(std::move(*frame));
    return frames;
}

} // namespace motrack::test
