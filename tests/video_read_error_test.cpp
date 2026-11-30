// What the reader, the index and the movie worker do when reading a movie's file fails (#477). FFmpeg can go on after a
// failed read: it passes on a packet that the failure cut short, or continues at a later place. Each frame that is
// returned must be the one that the undamaged movie has there. Otherwise there must be an error.

#include "movie_worker.hpp"
#include "video_reader.hpp"

#include <QFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace
{

using namespace std::chrono_literals;
using motrack::VideoOrientation;
using motrack::VideoReader;

constexpr qint64 BLOCK = 4096;

/// How reading fails. Shared by all the files that a test opens, so that a failure that happens once is over for them all.
struct Fault
{
    enum class Kind : std::uint8_t
    {
        Permanent, ///< Every read that includes the block fails.
        Once,      ///< The first one fails. After that, the block can be read.
        Shorter,   ///< The file ends at the block, although it was longer when it was opened.
        Seek,      ///< The first seek to the block or behind it fails.
    };

    Kind kind = Kind::Permanent;
    qint64 block = 0;
    bool armed = false;
    int hits = 0;
};

class FaultyFile : public QFile
{
  public:
    FaultyFile(const QString& path, std::shared_ptr<Fault> fault) : QFile(path), m_Fault(std::move(fault))
    {}

    /// Without QIODevice's buffer, each read of the reader arrives in readData() at its own position.
    bool open(OpenMode mode) override
    {
        return QFile::open(mode | Unbuffered);
    }

    bool seek(qint64 position) override
    {
        if (m_Fault->armed && m_Fault->kind == Fault::Kind::Seek && position >= m_Fault->block)
        {
            ++m_Fault->hits;
            m_Fault->armed = false;
            return false;
        }
        return QFile::seek(position);
    }

  protected:
    qint64 readData(char* data, qint64 size) override
    {
        const auto position = pos();
        if (m_Fault->armed && m_Fault->kind != Fault::Kind::Seek && position + size > m_Fault->block)
        {
            if (m_Fault->kind == Fault::Kind::Shorter)
            {
                ++m_Fault->hits;
                return position >= m_Fault->block ? 0 : QFile::readData(data, m_Fault->block - position);
            }
            if (position < m_Fault->block + BLOCK)
            {
                ++m_Fault->hits;
                m_Fault->armed = m_Fault->kind == Fault::Kind::Permanent;
                return -1;
            }
        }
        return QFile::readData(data, size);
    }

  private:
    std::shared_ptr<Fault> m_Fault;
};

struct Movie
{
    const char* name;
    const char* muxer;
    const char* encoder;
    int bFrames;
};

void PrintTo(const Movie& movie, std::ostream* stream)
{
    *stream << movie.name;
}

constexpr int FRAMES = 40;
constexpr int RATE = 25;

void require(bool valid, const char* what)
{
    if (!valid)
        throw std::runtime_error(what);
}

/// Writes a movie of noise, which needs so much space that the reader does not read it all while it opens it.
void writeMovie(const QString& path, const Movie& movie)
{
    AVFormatContext* raw = nullptr;
    require(avformat_alloc_output_context2(&raw, nullptr, movie.muxer, nullptr) >= 0, "No muxer.");
    const std::unique_ptr<AVFormatContext, decltype([](AVFormatContext* context) { avformat_free_context(context); })> format(raw);
    const auto* encoder = avcodec_find_encoder_by_name(movie.encoder);
    require(encoder != nullptr, "No encoder.");
    const std::unique_ptr<AVCodecContext, decltype([](AVCodecContext* context) { avcodec_free_context(&context); })> codec(
        avcodec_alloc_context3(encoder));
    codec->width = 320;
    codec->height = 192;
    codec->pix_fmt = AV_PIX_FMT_YUV420P;
    codec->time_base = {.num = 1, .den = RATE};
    codec->framerate = {.num = RATE, .den = 1};
    codec->gop_size = 10;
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
    require(avformat_write_header(format.get(), nullptr) >= 0, "No header.");
    const std::unique_ptr<AVPacket, decltype([](AVPacket* packet) { av_packet_free(&packet); })> packet(av_packet_alloc());
    const std::unique_ptr<AVFrame, decltype([](AVFrame* frame) { av_frame_free(&frame); })> frame(av_frame_alloc());
    frame->format = codec->pix_fmt;
    frame->width = codec->width;
    frame->height = codec->height;
    require(av_frame_get_buffer(frame.get(), 0) >= 0, "No frame buffer.");
    const auto drain = [&]
    {
        while (avcodec_receive_packet(codec.get(), packet.get()) >= 0)
        {
            av_packet_rescale_ts(packet.get(), codec->time_base, stream->time_base);
            packet->stream_index = stream->index;
            require(av_interleaved_write_frame(format.get(), packet.get()) >= 0, "A packet was not written.");
        }
    };
    std::uint32_t noise = 1;
    for (int number = 0; number < FRAMES; ++number)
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

std::vector<motrack::MovieFrame> readAll(VideoReader& reader)
{
    std::vector<motrack::MovieFrame> frames;
    while (auto frame = reader.readNext())
        frames.push_back(std::move(*frame));
    return frames;
}

/// Every call fails, also a seek, although a failure that happened once is over.
void expectStaysFailed(VideoReader& reader)
{
    EXPECT_THROW((void)reader.readNext(), motrack::VideoReadError);
    EXPECT_THROW((void)reader.skipNext(), motrack::VideoReadError);
    EXPECT_THROW((void)reader.seekTo(0ns), motrack::VideoReadError);
    EXPECT_THROW((void)reader.readNext(), motrack::VideoReadError);
}

class MovieReadErrors : public testing::TestWithParam<Movie>
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Directory.isValid());
        m_Path = m_Directory.filePath("movie");
        ASSERT_NO_THROW(writeMovie(m_Path, GetParam()));
        m_Size = QFile(m_Path).size();
        ASSERT_GT(m_Size, 1024 * 1024);
        VideoReader reader(m_Path);
        m_Good = readAll(reader);
        ASSERT_EQ(m_Good.size(), static_cast<std::size_t>(FRAMES));
    }

    [[nodiscard]] std::unique_ptr<QFile> file() const
    {
        return std::make_unique<FaultyFile>(m_Path, m_Fault);
    }

    void arm(Fault::Kind kind, qint64 block) const
    {
        *m_Fault = {.kind = kind, .block = block, .armed = true, .hits = 0};
    }

    /// Places from the start to the end of the file.
    [[nodiscard]] std::vector<qint64> places(int count = 16) const
    {
        std::vector<qint64> result;
        for (int place = 0; place < count; ++place)
            result.push_back((m_Size - 1) * place / (count - 1) / BLOCK * BLOCK);
        return result;
    }

    QTemporaryDir m_Directory;
    QString m_Path;
    qint64 m_Size = 0;
    std::vector<motrack::MovieFrame> m_Good;
    std::shared_ptr<Fault> m_Fault = std::make_shared<Fault>();
};

TEST_P(MovieReadErrors, NoFailureChangesNothing)
{
    VideoReader reader(file());
    const auto frames = readAll(reader);
    ASSERT_EQ(frames.size(), m_Good.size());
    for (std::size_t number = 0; number < frames.size(); ++number)
    {
        EXPECT_EQ(frames[number].ordinal, m_Good[number].ordinal);
        EXPECT_EQ(frames[number].presentationTicks, m_Good[number].presentationTicks);
        EXPECT_EQ(frames[number].image, m_Good[number].image);
    }
}

TEST_P(MovieReadErrors, ReadingInOrderGivesTheRightFramesAndThenAnError)
{
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter})
        for (const auto place : places())
        {
            SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << place);
            arm(kind, place);
            std::size_t number = 0;
            bool failed = false;
            std::unique_ptr<VideoReader> reader;
            try
            {
                reader = std::make_unique<VideoReader>(file());
                while (const auto frame = reader->readNext())
                {
                    ASSERT_LT(number, m_Good.size());
                    ASSERT_EQ(frame->ordinal, number);
                    ASSERT_EQ(frame->presentationTicks, m_Good[number].presentationTicks);
                    ASSERT_EQ(frame->image, m_Good[number].image);
                    ++number;
                }
            }
            catch (const motrack::VideoReadError&)
            {
                failed = true;
            }
            if (m_Fault->hits == 0)
                EXPECT_EQ(number, m_Good.size()); // The reader never needs this place, so nothing failed.
            else
                EXPECT_TRUE(failed);
            if (failed && reader)
                expectStaysFailed(*reader);
        }
}

TEST_P(MovieReadErrors, SeekingGivesTheRightFramesOrAnError)
{
    int hits = 0;
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Seek})
        for (const auto place : places())
            for (const std::size_t target : {std::size_t{14}, std::size_t{33}})
            {
                SCOPED_TRACE(testing::Message()
                             << "kind " << static_cast<int>(kind) << ", block at byte " << place << ", frame " << target);
                ASSERT_TRUE(m_Good[target].presentationTime);
                *m_Fault = {};
                VideoReader reader(file());
                arm(kind, place);
                bool failed = false;
                try
                {
                    if (reader.seekTo(*m_Good[target].presentationTime))
                        while (const auto frame = reader.readNext())
                        {
                            const auto good = std::ranges::find(m_Good, frame->presentationTicks, &motrack::MovieFrame::presentationTicks);
                            ASSERT_NE(good, m_Good.end());
                            ASSERT_EQ(frame->image, good->image);
                        }
                }
                catch (const motrack::VideoReadError&)
                {
                    failed = true;
                }
                EXPECT_EQ(failed, m_Fault->hits > 0);
                hits += m_Fault->hits;
                if (failed)
                    expectStaysFailed(reader);
            }
    EXPECT_GT(hits, 0);
}

TEST_P(MovieReadErrors, AnIndexAfterAFailureIsEmpty)
{
    const std::atomic_bool cancelled{false};
    const auto good = motrack::buildMovieIndex(m_Path, VideoOrientation::Display, cancelled);
    ASSERT_EQ(good.frameCount, FRAMES);
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter})
        for (const auto place : places())
        {
            SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << place);
            arm(kind, place);
            motrack::MovieIndex index;
            try
            {
                VideoReader reader(file());
                index = motrack::buildMovieIndex(reader, cancelled);
            }
            catch (const motrack::VideoReadError&)
            {
                EXPECT_GT(m_Fault->hits, 0);
            }
            EXPECT_EQ(index.frameCount, m_Fault->hits > 0 ? 0 : FRAMES);
            EXPECT_EQ(index.frameTimes, m_Fault->hits > 0 ? std::vector<double>{} : good.frameTimes);
        }
}

TEST_P(MovieReadErrors, AFailureAtTheStartIsAReadError)
{
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter})
    {
        arm(kind, 0);
        EXPECT_THROW(VideoReader{file()}, motrack::VideoReadError);
    }
}

TEST_P(MovieReadErrors, TheWorkerShowsTheRightFrameOrNoneAndRecovers)
{
    const auto document = QUuid::createUuid();
    const auto media = QUuid::createUuid();
    const auto request = [&](std::size_t number, bool timed)
    {
        return motrack::MovieFrameRequest{
            .token = {.document = document, .kind = motrack::WorkspaceJob::Frame, .cancelled = std::make_shared<std::atomic_bool>(false)},
            .media = media,
            .path = m_Path,
            .frame = static_cast<int>(number),
            .orientation = VideoOrientation::Display,
            .timestamp = timed ? m_Good[number].presentationTime : std::nullopt,
            .archive = {}};
    };
    int hits = 0;
    for (const bool timed : {true, false})
        for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Seek})
            for (const auto place : places(6))
            {
                SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << place << ", timed " << timed);
                int hitsBefore = 0;
                int openedAfterFailure = 0;
                // Without a cache, each frame comes from the file.
                motrack::MovieWorker worker(0,
                                            [&](const QString& path, VideoOrientation orientation)
                                            {
                                                openedAfterFailure += m_Fault->hits > hitsBefore ? 1 : 0;
                                                return std::make_unique<VideoReader>(std::make_unique<FaultyFile>(path, m_Fault),
                                                                                     orientation);
                                            });
                *m_Fault = {};
                ASSERT_EQ(worker.readFrame(request(0, timed)).image, m_Good[0].image);
                arm(kind, place);
                for (const std::size_t number : {std::size_t{1}, std::size_t{2}, std::size_t{38}, std::size_t{39}, std::size_t{12}})
                {
                    hitsBefore = m_Fault->hits;
                    const auto image = worker.readFrame(request(number, timed)).image;
                    if (m_Fault->hits == hitsBefore)
                        EXPECT_EQ(image, m_Good[number].image) << "frame " << number;
                    else
                    {
                        // No second try: it would only read on from a failing drive.
                        EXPECT_TRUE(image.isNull()) << "frame " << number;
                        EXPECT_EQ(openedAfterFailure, 0) << "frame " << number;
                        EXPECT_EQ(worker.decoderCount(), 0U);
                    }
                }
                hits += m_Fault->hits;
                m_Fault->armed = false;
                hitsBefore = m_Fault->hits;
                for (const std::size_t number : {std::size_t{12}, std::size_t{39}, std::size_t{3}})
                    EXPECT_EQ(worker.readFrame(request(number, timed)).image, m_Good[number].image) << "frame " << number;
            }
    EXPECT_GT(hits, 0);
}

TEST_P(MovieReadErrors, TheWorkerShowsNoFrameWithAnotherTime)
{
    motrack::MovieWorker worker(0);
    motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                 .kind = motrack::WorkspaceJob::Frame,
                                                 .cancelled = std::make_shared<std::atomic_bool>(false)},
                                       .media = QUuid::createUuid(),
                                       .path = m_Path,
                                       .frame = 0,
                                       .orientation = VideoOrientation::Display,
                                       .timestamp = m_Good[0].presentationTime,
                                       .archive = {}};
    ASSERT_EQ(worker.readFrame(request).image, m_Good[0].image);
    // Read in order from frame 0: frame 1 is reached, but it has another time than the requested one.
    request.frame = 1;
    request.timestamp = *m_Good[1].presentationTime + 1ms;
    EXPECT_TRUE(worker.readFrame(request).image.isNull());
    EXPECT_EQ(worker.decoderCount(), 0U);
    request.timestamp = m_Good[1].presentationTime;
    EXPECT_EQ(worker.readFrame(request).image, m_Good[1].image);
    // Read in order after a seek.
    request.frame = 38;
    request.timestamp = m_Good[38].presentationTime;
    ASSERT_EQ(worker.readFrame(request).image, m_Good[38].image);
    request.frame = 39;
    request.timestamp = *m_Good[39].presentationTime + 1ms;
    EXPECT_TRUE(worker.readFrame(request).image.isNull());
    request.timestamp = m_Good[39].presentationTime;
    EXPECT_EQ(worker.readFrame(request).image, m_Good[39].image);
}

INSTANTIATE_TEST_SUITE_P(Formats,
                         MovieReadErrors,
                         testing::Values(Movie{"AviMpeg4", "avi", "mpeg4", 0},
                                         Movie{"AviMpeg4BFrames", "avi", "mpeg4", 2},
                                         Movie{"MatroskaMpeg4", "matroska", "mpeg4", 0},
                                         Movie{"MovMpeg4", "mov", "mpeg4", 0},
                                         Movie{"Mp4Mpeg4BFrames", "mp4", "mpeg4", 2},
                                         Movie{"TransportStreamMpeg2", "mpegts", "mpeg2video", 2}),
                         [](const auto& test) { return std::string(test.param.name); });

} // namespace
