// What the reader, the index and the movie worker do when reading a movie's file fails (#477). FFmpeg can go on after a
// failed read: it passes on a packet that the failure cut short, or continues at a later place. Each frame that is
// returned must be the one that the undamaged movie has there. Otherwise there must be an error.

#include "app_locale.hpp"
#include "faulty_movies.hpp"
#include "main_window.hpp"
#include "movie_worker.hpp"
#include "reduced_documents.hpp"
#include "track_identity.hpp"
#include "video_reader.hpp"
#include "video_reader_detail.hpp"
#include "workspace_context.hpp"
#include "workspace_document.hpp"
#include "workspace_input.hpp"
#include "workspace_services.hpp"
#include "workspace_session.hpp"

#include <QAction>
#include <QApplication>
#include <QFile>
#include <QLabel>
#include <QLocale>
#include <QSlider>
#include <QStatusBar>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <QtEndian>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace
{

using namespace std::chrono_literals;
using namespace motrack::test;
using motrack::VideoOrientation;
using motrack::VideoReader;

/// A packet of a transport stream.
constexpr qint64 TS_PACKET = 188;

/// Inserts null packets, which have no content, before the last picture of a transport stream. While it opens a transport
/// stream, FFmpeg also reads the last 250,000 bytes. Without the null packets, it would read all of a small clip then,
/// and no read could fail later. Returns where the null packets start.
qint64 writePaddedTransportStream(const QString& source, const QString& target)
{
    QFile input(source);
    require(input.open(QIODevice::ReadOnly), "The clip did not open.");
    const auto bytes = input.readAll();
    require(bytes.size() % TS_PACKET == 0, "The clip is no transport stream.");
    qint64 lastPicture = 0;
    for (qint64 packet = 0; packet < bytes.size(); packet += TS_PACKET)
    {
        constexpr int FIRST_MEDIA_PID = 0x100;
        const int flags = static_cast<std::uint8_t>(bytes[packet + 1]);
        const int pid = ((flags & 0x1F) << 8) | static_cast<std::uint8_t>(bytes[packet + 2]);
        if (pid >= FIRST_MEDIA_PID && (flags & 0x40) != 0)
            lastPicture = packet;
    }
    constexpr int NULL_PACKETS = 1700;
    const auto null = QByteArray::fromHex("471fff10") + QByteArray(TS_PACKET - 4, '\xff');
    QFile output(target);
    require(output.open(QIODevice::WriteOnly) && output.write(bytes.first(lastPicture)) == lastPicture &&
                output.write(null.repeated(NULL_PACKETS)) == null.size() * NULL_PACKETS &&
                output.write(bytes.sliced(lastPicture)) == bytes.size() - lastPicture,
            "The padded clip was not written.");
    return lastPicture;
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
        // Larger than what FFmpeg reads while it opens the movie, so that reads can also fail later.
        ASSERT_GT(m_Size, 600 * 1024);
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
        *m_Fault = Fault{};
        m_Fault->kind = kind;
        m_Fault->block = block;
        m_Fault->armed = true;
    }

    /// Places from the start to the end of the file.
    [[nodiscard]] std::vector<qint64> places(int count = 16) const
    {
        std::vector<qint64> result;
        result.reserve(static_cast<std::size_t>(count));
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

TEST_P(MovieReadErrors, AFileThatIsTooLargeIsNotRead)
{
    m_Fault->firstSize = motrack::detail::POSITION_LIMIT;
    try
    {
        const VideoReader reader(file());
        FAIL() << "The file was opened.";
    }
    catch (const motrack::VideoReadError&)
    {
        FAIL() << "No read has failed.";
    }
    catch (const motrack::VideoError& error)
    {
        EXPECT_STREQ(error.what(), "The video file is too large.");
    }
    EXPECT_EQ(m_Fault->reads, 0);
    // One byte less is read.
    m_Fault->firstSize = motrack::detail::POSITION_LIMIT - 1;
    try
    {
        const VideoReader reader(file());
    }
    catch (const motrack::VideoError& error)
    {
        // The size is wrong, so the reader can find an early end.
        EXPECT_STRNE(error.what(), "The video file is too large.");
    }
    EXPECT_GT(m_Fault->reads, 0);
}

TEST_P(MovieReadErrors, OnlyTheSizeFromTheOpeningCounts)
{
    // A size that changes while the movie is read must not move its end. Only a read shows that data is missing.
    for (const qint64 size : {m_Size / 2, qint64{1}})
    {
        *m_Fault = Fault{};
        m_Fault->laterSize = size;
        VideoReader reader(file());
        const auto frames = readAll(reader);
        ASSERT_EQ(frames.size(), m_Good.size());
        for (std::size_t number = 0; number < frames.size(); ++number)
        {
            EXPECT_EQ(frames[number].presentationTicks, m_Good[number].presentationTicks);
            EXPECT_EQ(frames[number].image, m_Good[number].image);
        }
    }
}

TEST_P(MovieReadErrors, ReadingInOrderGivesTheRightFramesAndThenAnError)
{
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Partial})
        for (const bool afterOpening : {false, true})
        {
            int failuresAfterFrames = 0;
            for (const auto place : places())
            {
                SCOPED_TRACE(testing::Message()
                             << "kind " << static_cast<int>(kind) << ", block at byte " << place << ", after opening " << afterOpening);
                std::size_t number = 0;
                bool failed = false;
                std::unique_ptr<VideoReader> reader;
                *m_Fault = Fault{};
                if (!afterOpening)
                    arm(kind, place);
                try
                {
                    reader = std::make_unique<VideoReader>(file());
                    EXPECT_EQ(m_Fault->failures, 0); // Otherwise, there is no reader.
                    if (afterOpening)
                        arm(kind, place);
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
                EXPECT_EQ(failed, m_Fault->failures > 0);
                if (!failed)
                    EXPECT_EQ(number, m_Good.size()); // The reader did not need this place any more.
                if (failed && reader)
                    expectStaysFailed(*reader);
                EXPECT_EQ(m_Fault->usesAfterFailure, 0);
                failuresAfterFrames += failed && number > 0 ? 1 : 0;
            }
            // Formats that keep their index at the end read it while they open, so there, an early end is always found then.
            if (afterOpening)
                EXPECT_GT(failuresAfterFrames, 0) << "No read failed after a frame, kind " << static_cast<int>(kind);
        }
}

TEST_P(MovieReadErrors, SeekingGivesTheRightFramesOrAnError)
{
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Seek, Fault::Kind::Partial})
        for (const bool afterSeek : {false, true})
        {
            if (kind == Fault::Kind::Seek && afterSeek)
                continue;
            int failures = 0;
            int failuresAfterFrames = 0;
            for (const auto place : places())
                for (const std::size_t target : {std::size_t{14}, std::size_t{33}})
                {
                    SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << place << ", frame "
                                                    << target << ", after the seek " << afterSeek);
                    ASSERT_TRUE(m_Good[target].presentationTime);
                    *m_Fault = Fault{};
                    VideoReader reader(file());
                    if (!afterSeek)
                        arm(kind, place);
                    bool failed = false;
                    int frames = 0;
                    try
                    {
                        const bool found = reader.seekTo(*m_Good[target].presentationTime);
                        if (afterSeek)
                            arm(kind, place);
                        while (const auto frame = found ? reader.readNext() : std::nullopt)
                        {
                            const auto good = std::ranges::find(m_Good, frame->presentationTicks, &motrack::MovieFrame::presentationTicks);
                            ASSERT_NE(good, m_Good.end());
                            ASSERT_EQ(frame->image, good->image);
                            ++frames;
                        }
                    }
                    catch (const motrack::VideoReadError&)
                    {
                        failed = true;
                    }
                    EXPECT_EQ(failed, m_Fault->failures > 0);
                    failures += failed ? 1 : 0;
                    failuresAfterFrames += failed && frames > 0 ? 1 : 0;
                    if (failed)
                        expectStaysFailed(reader);
                    EXPECT_EQ(m_Fault->usesAfterFailure, 0);
                }
            EXPECT_GT(failures, 0) << "kind " << static_cast<int>(kind) << ", after the seek " << afterSeek;
            // Some formats read the end of the file for a seek. There, an early end is already found during the seek.
            if (afterSeek)
                EXPECT_GT(failuresAfterFrames, 0) << "kind " << static_cast<int>(kind);
        }
}

TEST_P(MovieReadErrors, AnIndexAfterAFailureIsEmpty)
{
    const std::atomic_bool cancelled{false};
    const auto good = motrack::buildMovieIndex(m_Path, VideoOrientation::Display, cancelled);
    ASSERT_EQ(good.frameCount, FRAMES);
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Partial})
        for (const bool afterOpening : {false, true})
        {
            int failuresWhileIndexing = 0;
            for (const auto place : places())
            {
                SCOPED_TRACE(testing::Message()
                             << "kind " << static_cast<int>(kind) << ", block at byte " << place << ", after opening " << afterOpening);
                *m_Fault = Fault{};
                if (!afterOpening)
                    arm(kind, place);
                motrack::MovieIndex index;
                try
                {
                    VideoReader reader(file());
                    if (afterOpening)
                        arm(kind, place);
                    index = motrack::buildMovieIndex(reader, cancelled);
                    failuresWhileIndexing += m_Fault->failures > 0 ? 1 : 0;
                }
                catch (const motrack::VideoReadError&)
                {
                    EXPECT_GT(m_Fault->failures, 0); // While it was opened; the index itself throws nothing.
                }
                EXPECT_EQ(index.frameCount, m_Fault->failures > 0 ? 0 : FRAMES);
                EXPECT_EQ(index.frameTimes, m_Fault->failures > 0 ? std::vector<double>{} : good.frameTimes);
            }
            if (afterOpening)
                EXPECT_GT(failuresWhileIndexing, 0) << "kind " << static_cast<int>(kind);
        }
}

/// Only movies that can be opened without their end.
class MovieReadErrorsInNewData : public MovieReadErrors
{};

/// As if the file grew after it was opened, or its size was not known then. The reader also reads the data behind that
/// size, so a failure there is no end of the movie.
TEST_P(MovieReadErrorsInNewData, AFailureBehindTheSizeFromTheOpeningIsAReadError)
{
    const std::atomic_bool cancelled{false};
    const auto document = QUuid::createUuid();
    const auto media = QUuid::createUuid();
    struct Sizes
    {
        qint64 first;
        std::optional<qint64> later;
    };
    // An old size can stay when the system cannot give the new one.
    for (const auto& [firstSize, laterSize] : {Sizes{.first = m_Size / 2, .later = {}},
                                               Sizes{.first = m_Size / 2, .later = m_Size / 2},
                                               Sizes{.first = 0, .later = {}},
                                               Sizes{.first = 0, .later = 0}})
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << firstSize << ", later " << laterSize.value_or(-1));
        const auto open = [&]
        {
            *m_Fault = Fault{};
            m_Fault->firstSize = firstSize;
            m_Fault->laterSize = laterSize;
            return std::make_unique<VideoReader>(file());
        };
        const auto armPlace = [&](Fault::Kind kind, qint64 place)
        {
            arm(kind, place);
            m_Fault->laterSize = laterSize;
        };
        if (firstSize == 0 && laterSize && GetParam().fastStart)
        {
            EXPECT_THROW((void)open(), motrack::VideoError); // FFmpeg opens no MP4 or MOV movie of size 0.
            continue;
        }
        {
            const auto reader = open();
            const auto frames = readAll(*reader);
            ASSERT_EQ(frames.size(), m_Good.size());
            for (std::size_t number = 0; number < frames.size(); ++number)
                ASSERT_EQ(frames[number].image, m_Good[number].image);
            EXPECT_EQ(motrack::buildMovieIndex(*open(), cancelled).frameCount, FRAMES);
        }
        for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Partial})
        {
            int readerFailures = 0;
            int indexFailures = 0;
            int workerFailures = 0;
            for (const auto place : places())
            {
                if (place <= firstSize)
                    continue;
                SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << place);
                const auto reader = open();
                armPlace(kind, place);
                std::size_t number = 0;
                bool failed = false;
                try
                {
                    while (const auto frame = reader->readNext())
                    {
                        ASSERT_LT(number, m_Good.size());
                        ASSERT_EQ(frame->presentationTicks, m_Good[number].presentationTicks);
                        ASSERT_EQ(frame->image, m_Good[number].image);
                        ++number;
                    }
                }
                catch (const motrack::VideoReadError&)
                {
                    failed = true;
                }
                EXPECT_EQ(failed, m_Fault->failures > 0);
                EXPECT_EQ(m_Fault->usesAfterFailure, 0);
                if (!failed)
                    EXPECT_EQ(number, m_Good.size());
                readerFailures += failed ? 1 : 0;

                const auto indexed = open();
                armPlace(kind, place);
                // The index first: the order in which a compiler evaluates the arguments of EXPECT_EQ is not fixed.
                const auto indexedFrames = motrack::buildMovieIndex(*indexed, cancelled).frameCount;
                EXPECT_EQ(indexedFrames, m_Fault->failures > 0 ? 0 : FRAMES);
                indexFailures += m_Fault->failures > 0 ? 1 : 0;

                motrack::MovieWorker worker(
                    0,
                    [&](const QString& path, VideoOrientation orientation)
                    { return std::make_unique<VideoReader>(std::make_unique<FaultyFile>(path, m_Fault), orientation); });
                *m_Fault = Fault{};
                m_Fault->firstSize = firstSize;
                m_Fault->laterSize = laterSize;
                for (std::size_t frame = 0; frame < m_Good.size(); ++frame)
                {
                    const auto failures = m_Fault->failures;
                    const auto image = worker
                                           .readFrame({.token = {.document = document,
                                                                 .kind = motrack::WorkspaceJob::Frame,
                                                                 .cancelled = std::make_shared<std::atomic_bool>(false)},
                                                       .media = media,
                                                       .path = m_Path,
                                                       .frame = static_cast<int>(frame),
                                                       .orientation = VideoOrientation::Display,
                                                       .timestamp = m_Good[frame].presentationTime,
                                                       .archive = {}})
                                           .image;
                    if (frame == 0)
                    {
                        ASSERT_EQ(image, m_Good[0].image);
                        armPlace(kind, place);
                    }
                    else if (m_Fault->failures > failures)
                    {
                        EXPECT_TRUE(image.isNull()) << "frame " << frame;
                        ++workerFailures;
                        break;
                    }
                    else
                        EXPECT_EQ(image, m_Good[frame].image) << "frame " << frame;
                }
            }
            EXPECT_GT(readerFailures, 0) << "kind " << static_cast<int>(kind);
            EXPECT_GT(indexFailures, 0) << "kind " << static_cast<int>(kind);
            EXPECT_GT(workerFailures, 0) << "kind " << static_cast<int>(kind);
        }
    }
}

/// Before FFmpeg skips a Matroska element, it compares the element's length with the size of the file. If it got an old
/// size, it would look for the next element inside this one. Here, that is a copy of old frames, and no read fails.
TEST(MovieReadErrorGrowth, AnElementBehindTheOldEndIsSkipped)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.mkv");
    ASSERT_NO_THROW(writeMovie(path, Movie{.name = "live", .muxer = "matroska", .encoder = "mpeg4", .bFrames = 0, .live = true}));
    std::vector<motrack::MovieFrame> good;
    {
        VideoReader reader(path);
        good = readAll(reader);
    }
    ASSERT_EQ(good.size(), static_cast<std::size_t>(FRAMES));
    QFile input(path);
    ASSERT_TRUE(input.open(QIODevice::ReadOnly));
    const auto bytes = input.readAll();
    input.close();
    // Each cluster starts with its ID and its length. The first bit that is set in the length shows how many bytes it has.
    const auto id = QByteArray::fromHex("1f43b675");
    const auto first = bytes.indexOf(id);
    ASSERT_GT(first, 0);
    const auto lengthAt = first + id.size();
    const int lengthBytes = std::countl_zero(static_cast<std::uint8_t>(bytes[lengthAt])) + 1;
    ASSERT_LE(lengthBytes, 8);
    qsizetype length = static_cast<std::uint8_t>(bytes[lengthAt]) & (0xFF >> lengthBytes);
    for (int byte = 1; byte < lengthBytes; ++byte)
        length = (length << 8) | static_cast<std::uint8_t>(bytes[lengthAt + byte]);
    const auto second = lengthAt + lengthBytes + length;
    ASSERT_LT(second, bytes.size() - id.size());
    ASSERT_EQ(bytes.sliced(second, id.size()), id);
    // A Void element with a copy of the first cluster, and zeros.
    const auto copy = bytes.sliced(first, second - first);
    const qsizetype size = copy.size() + (qsizetype{400} * 1024);
    QByteArray header(9, '\0');
    header[0] = '\xec';
    qToBigEndian((quint64{1} << 56) | static_cast<quint64>(size), header.data() + 1);
    const auto movie = bytes.first(second) + header + copy + QByteArray(size - copy.size(), '\0') + bytes.sliced(second);
    const auto check = [&](VideoReader& reader)
    {
        std::size_t number = 0;
        while (const auto frame = reader.readNext())
        {
            ASSERT_LT(number, good.size());
            ASSERT_EQ(frame->ordinal, number);
            ASSERT_EQ(frame->presentationTicks, good[number].presentationTicks);
            ASSERT_EQ(frame->image, good[number].image);
            ++number;
        }
        EXPECT_EQ(number, good.size());
    };
    const std::atomic_bool cancelled{false};
    const auto expected = motrack::buildMovieIndex(path, VideoOrientation::Display, cancelled);
    ASSERT_EQ(expected.frameCount, FRAMES);
    const auto begin = second + header.size();
    for (const auto opened : {movie.size(), begin + copy.size() + 1024, begin + size - 1024})
        for (const bool index : {false, true})
        {
            SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.size() << ", index " << index);
            QFile output(path);
            ASSERT_TRUE(output.open(QIODevice::WriteOnly));
            ASSERT_EQ(output.write(movie.first(opened)), opened);
            ASSERT_TRUE(output.flush());
            VideoReader reader(path);
            ASSERT_EQ(output.write(movie.sliced(opened)), movie.size() - opened);
            output.close();
            if (!index)
            {
                check(reader);
                continue;
            }
            const auto built = motrack::buildMovieIndex(reader, cancelled);
            EXPECT_EQ(built.frameCount, FRAMES);
            EXPECT_EQ(built.frameTimes, expected.frameTimes);
        }
}

/// An ASF movie of noise with key frames 10 frames apart, and its whole content.
struct GrowingAsf
{
    static constexpr int FRAME_COUNT = 75;
    QTemporaryDir directory;
    QString path = directory.filePath("movie.wmv");
    QByteArray bytes;
    std::vector<motrack::MovieFrame> good;

    GrowingAsf()
    {
        writeMovie(path, Movie{.name = "asf", .muxer = "asf", .encoder = "wmv2", .bFrames = 0}, FRAME_COUNT);
        {
            VideoReader reader(path);
            good = readAll(reader);
        }
        QFile input(path);
        if (!input.open(QIODevice::ReadOnly))
        {
            throw std::runtime_error("Could not read the ASF movie");
        }
        bytes = input.readAll();
    }

    /// Sizes of the first part of the movie, which opening reads up to its end. Below about 1 MB, FFmpeg reads that far to find
    /// the streams. From `from` on: 8192 bytes do not hold the whole first frame, and its picture is wrong already then (#415).
    [[nodiscard]] static std::vector<qsizetype> openingSizes(qsizetype size, qsizetype from = 8192)
    {
        std::vector<qsizetype> sizes;
        for (qsizetype opened = from; opened < size / 2; opened += size / 29)
        {
            sizes.push_back(opened);
        }
        return sizes;
    }

    void writeFirst(QFile& output, qsizetype size) const
    {
        if (!output.open(QIODevice::WriteOnly) || output.write(bytes.first(size)) != size || !output.flush())
        {
            throw std::runtime_error("Could not write the first part");
        }
    }

    void writeRest(QFile& output, qsizetype from) const
    {
        if (output.write(bytes.sliced(from)) != bytes.size() - from)
        {
            throw std::runtime_error("Could not write the rest");
        }
        output.close();
    }
};

/// Reads on from frame `number` and checks every picture. Returns whether a read error ended it.
bool readsTheRightPicturesOrAnError(VideoReader& reader, const GrowingAsf& movie, std::size_t number)
{
    try
    {
        while (const auto frame = reader.readNext())
        {
            EXPECT_LT(number, movie.good.size());
            if (number >= movie.good.size())
            {
                return false;
            }
            EXPECT_EQ(frame->ordinal, number);
            EXPECT_EQ(frame->presentationTicks, movie.good[number].presentationTicks);
            EXPECT_EQ(frame->image, movie.good[number].image) << "frame " << number;
            if (frame->image != movie.good[number].image)
            {
                return false;
            }
            ++number;
        }
    }
    catch (const motrack::VideoReadError&)
    {
        EXPECT_THROW(std::ignore = reader.readNext(), motrack::VideoReadError);
        return true;
    }
    EXPECT_EQ(number, movie.good.size());
    return false;
}

/// A file that grows inside its size check, so after the reader has checked the size and before FFmpeg reads. Each armed
/// check appends the next part.
class GrowingInsideACheck : public QFile
{
  public:
    GrowingInsideACheck(const QString& path, QFile& output, const QByteArray& bytes, std::vector<qsizetype> ends)
        : QFile(path), m_Output(output), m_Bytes(bytes), m_Ends(std::move(ends))
    {}

    bool armed = false;

    [[nodiscard]] qint64 size() const override
    {
        const auto result = QFile::size();
        if (armed && m_Next < m_Ends.size())
        {
            const auto from = m_Output.size();
            const auto to = m_Ends[m_Next++];
            if (m_Output.write(m_Bytes.sliced(from, to - from)) != to - from || !m_Output.flush())
            {
                throw std::runtime_error("Could not grow the file");
            }
        }
        return result;
    }

  private:
    QFile& m_Output;
    const QByteArray& m_Bytes;
    std::vector<qsizetype> m_Ends;
    mutable std::size_t m_Next = 0;
};

/// #482: FFmpeg's ASF demuxer keeps a packet that the end of the file cut short while the movie was opened, and decodes a
/// wrong picture from it once the file has grown, with the right number and time. The reader opens the movie again.
TEST(MovieReadErrorGrowth, AnAsfMovieThatGrowsBeforeTheFirstFrameGivesTheRightPictures)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    const auto sizes = GrowingAsf::openingSizes(movie.bytes.size());
    ASSERT_GE(sizes.size(), 10U);
    for (const auto opened : sizes)
        for (const bool index : {false, true})
        {
            SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size() << ", index " << index);
            QFile output(movie.path);
            ASSERT_NO_THROW(movie.writeFirst(output, opened));
            VideoReader reader(movie.path);
            ASSERT_NO_THROW(movie.writeRest(output, opened));
            if (index)
            {
                const std::atomic_bool cancelled{false};
                EXPECT_EQ(motrack::buildMovieIndex(reader, cancelled).frameCount, GrowingAsf::FRAME_COUNT);
                continue;
            }
            std::size_t number = 0;
            while (const auto frame = reader.readNext())
            {
                ASSERT_LT(number, movie.good.size());
                ASSERT_EQ(frame->ordinal, number);
                ASSERT_EQ(frame->presentationTicks, movie.good[number].presentationTicks);
                ASSERT_EQ(frame->image, movie.good[number].image) << "frame " << number;
                ++number;
            }
            EXPECT_EQ(number, movie.good.size());
        }
}

/// After a frame was returned, the reader cannot go on at the same place in a movie opened again. It gives the right pictures,
/// and then a read error. A seek opens the movie again and gives the right pictures.
TEST(MovieReadErrorGrowth, AnAsfMovieThatGrowsWhileItIsReadGivesTheRightPicturesOrAnError)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    int errors = 0;
    for (const auto opened : GrowingAsf::openingSizes(movie.bytes.size(), movie.bytes.size() / 29))
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size());
        QFile output(movie.path);
        ASSERT_NO_THROW(movie.writeFirst(output, opened));
        VideoReader reader(movie.path);
        const auto first = reader.readNext();
        ASSERT_TRUE(first);
        ASSERT_EQ(first->image, movie.good[0].image);
        ASSERT_NO_THROW(movie.writeRest(output, opened));
        std::size_t number = 1;
        try
        {
            while (const auto frame = reader.readNext())
            {
                ASSERT_LT(number, movie.good.size());
                ASSERT_EQ(frame->ordinal, number);
                ASSERT_EQ(frame->presentationTicks, movie.good[number].presentationTicks);
                ASSERT_EQ(frame->image, movie.good[number].image) << "frame " << number;
                ++number;
            }
            EXPECT_EQ(number, movie.good.size());
        }
        catch (const motrack::VideoReadError&)
        {
            ++errors;
            EXPECT_THROW(std::ignore = reader.readNext(), motrack::VideoReadError);
        }
        // A new reader reads the whole movie.
        VideoReader again(movie.path);
        EXPECT_EQ(readAll(again).size(), movie.good.size());
    }
    EXPECT_GT(errors, 0);
}

/// A seek after the file has grown gives the right pictures. FFmpeg's ASF demuxer drops its packets at a seek, so this also
/// passed before #482's fix. Without the reader opening the movie again there, the next packet would be a read error.
TEST(MovieReadErrorGrowth, ASeekInAnAsfMovieThatHasGrownGivesTheRightPictures)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    ASSERT_TRUE(movie.good[0].presentationTime);
    for (const auto opened : GrowingAsf::openingSizes(movie.bytes.size(), movie.bytes.size() / 29))
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size());
        QFile output(movie.path);
        ASSERT_NO_THROW(movie.writeFirst(output, opened));
        VideoReader reader(movie.path);
        const auto first = reader.readNext();
        ASSERT_TRUE(first);
        ASSERT_EQ(first->image, movie.good[0].image);
        ASSERT_NO_THROW(movie.writeRest(output, opened));
        // The seek reaches a key frame at or before frame 40. Its time shows which one.
        ASSERT_TRUE(reader.seekTo(movie.good[40].presentationTime.value_or(0ns)));
        auto frame = reader.readNext();
        ASSERT_TRUE(frame);
        const auto start = std::ranges::find(movie.good, frame->presentationTicks, &motrack::MovieFrame::presentationTicks);
        ASSERT_NE(start, movie.good.end());
        auto number = static_cast<std::size_t>(start - movie.good.begin());
        ASSERT_LE(number, 40U);
        ASSERT_GT(number, 0U);
        for (; frame; frame = reader.readNext())
        {
            ASSERT_LT(number, movie.good.size());
            ASSERT_EQ(frame->presentationTicks, movie.good[number].presentationTicks);
            ASSERT_EQ(frame->image, movie.good[number].image) << "frame " << number;
            ++number;
        }
        EXPECT_EQ(number, movie.good.size());
    }
}

/// After a seek in a transport stream, the MPEG-4 decoder made pictures from a grey one and reported nothing (#455).
TEST(MovieWorkerSeek, SteppingBackThroughATransportStreamShowsItsOwnPictures)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.ts");
    for (const int bFrames : {0, 2})
    {
        SCOPED_TRACE(bFrames);
        ASSERT_NO_THROW(writeMovie(path, {"TransportMpeg4", "mpegts", "mpeg4", bFrames}));
        VideoReader reader(path);
        const auto whole = readAll(reader);
        ASSERT_EQ(whole.size(), static_cast<std::size_t>(FRAMES));
        motrack::MovieWorker worker(0);
        motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                     .kind = motrack::WorkspaceJob::Frame,
                                                     .cancelled = std::make_shared<std::atomic_bool>(false)},
                                           .media = QUuid::createUuid(),
                                           .path = path,
                                           .orientation = VideoOrientation::Display,
                                           .archive = {}};
        for (int frame = FRAMES - 1; frame >= 0; --frame)
        {
            const auto& expected = whole[static_cast<std::size_t>(frame)];
            request.frame = frame;
            request.timestamp = expected.presentationTime;
            EXPECT_EQ(worker.readFrame(request).image, expected.image) << frame;
        }
    }
}

/// Some programs store the times of decoding as those of presentation. With B-frames, they go back (#460).
TEST(MovieFrameTimes, AMovieThatOnlyHasTimesOfDecodingGetsRightOnes)
{
    const QTemporaryDir directory;
    for (const auto& [muxer, name] : {std::pair{"mp4", "movie.mp4"}, std::pair{"mov", "movie.mov"}, std::pair{"matroska", "movie.mkv"}})
        for (const int bFrames : {0, 1, 2})
        {
            SCOPED_TRACE(testing::Message() << name << " with " << bFrames << " B-frames");
            const auto path = directory.filePath(name);
            Movie movie{.name = "OnlyDecodingTimes", .muxer = muxer, .encoder = "mpeg4", .bFrames = bFrames};
            ASSERT_NO_THROW(writeMovie(path, movie));
            VideoReader right(path);
            const auto whole = readAll(right);
            ASSERT_EQ(whole.size(), static_cast<std::size_t>(FRAMES));
            const std::atomic_bool cancelled{false};
            const auto expected = motrack::buildMovieIndex(path, VideoOrientation::Display, cancelled);
            EXPECT_EQ(expected.storedTimes, motrack::StoredTimes::Used);
            ASSERT_EQ(expected.frameTimes.size(), whole.size());

            movie.onlyDecodingTimes = true;
            ASSERT_NO_THROW(writeMovie(path, movie));
            const auto index = motrack::buildMovieIndex(path, VideoOrientation::Display, cancelled);
            EXPECT_EQ(index.frameCount, FRAMES);
            EXPECT_EQ(index.storedTimes, bFrames == 0 ? motrack::StoredTimes::Used : motrack::StoredTimes::Reordered);
            ASSERT_EQ(index.frameTimes.size(), whole.size());
            for (std::size_t number = 0; number < whole.size(); ++number)
                EXPECT_NEAR(index.frameTimes[number], expected.frameTimes[number], 0.0011) << number; // Matroska rounds to 1 ms.

            // As the window does it: without a time, the worker counts from the start.
            motrack::MovieWorker worker(0);
            motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                         .kind = motrack::WorkspaceJob::Frame,
                                                         .cancelled = std::make_shared<std::atomic_bool>(false)},
                                               .media = QUuid::createUuid(),
                                               .path = path,
                                               .orientation = VideoOrientation::Display,
                                               .archive = {}};
            for (const int frame : {0, 1, 2, 17, 3, FRAMES - 1, 30, 29})
            {
                const auto number = static_cast<std::size_t>(frame);
                request.frame = frame;
                request.timestamp = number < index.presentationTimes.size() ? std::optional(index.presentationTimes[number]) : std::nullopt;
                EXPECT_EQ(worker.readFrame(request).image, whole[number].image) << frame;
            }
        }
}

/// The file cannot say when the two frames are shown, and FFmpeg can then change the times of others (#463).
TEST(MovieFrameTimes, ATimeThatRepeatsLeavesNoTimes)
{
    const QTemporaryDir directory;
    const std::atomic_bool cancelled{false};
    int written = 0;
    for (const int bFrames : {0, 1, 2})
        for (const int repeated : {1, 2, 3, 4, 5, 6, 20, FRAMES - 1})
        {
            SCOPED_TRACE(testing::Message() << bFrames << " B-frames, frame " << repeated);
            const auto path = directory.filePath(QStringLiteral("%1-%2.mp4").arg(bFrames).arg(repeated));
            Movie movie{.name = "RepeatedTime", .muxer = "mp4", .encoder = "mpeg4", .bFrames = bFrames};
            movie.repeatedTime = repeated;
            try
            {
                writeMovie(path, movie);
            }
            catch (const std::runtime_error&)
            {
                continue; // The file cannot show this frame before it is decoded.
            }
            ++written;
            const auto index = motrack::buildMovieIndex(path, VideoOrientation::Display, cancelled);
            EXPECT_EQ(index.frameCount, FRAMES);
            EXPECT_EQ(index.storedTimes, motrack::StoredTimes::Refused);
            EXPECT_TRUE(index.frameTimes.empty());
        }
    EXPECT_GE(written, 5);
}

TEST(MovieFrameTimes, AHiddenFrameLeavesNoTimes)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.mp4");
    Movie movie{.name = "OnlyDecodingTimes", .muxer = "mp4", .encoder = "mpeg4", .bFrames = 2};
    movie.onlyDecodingTimes = true;
    movie.decodingStartsBeforeZero = true;
    ASSERT_NO_THROW(writeMovie(path, movie));
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(path, VideoOrientation::Display, cancelled);
    EXPECT_GT(index.frameCount, 0);
    EXPECT_LT(index.frameCount, FRAMES); // The edit list hides the start.
    EXPECT_EQ(index.storedTimes, motrack::StoredTimes::Refused);
    EXPECT_TRUE(index.frameTimes.empty());

    motrack::MainWindow window;
    auto* notice = window.findChild<QLabel*>("movieCutNotice");
    ASSERT_TRUE(notice);
    window.openMovie(path);
    ASSERT_TRUE(QTest::qWaitFor([&] { return notice->isVisibleTo(&window); }));
    EXPECT_EQ(notice->text(), "MoTrack cannot use the frame times of this video.");
    EXPECT_TRUE(notice->toolTip().contains("cannot show velocity"));
}

TEST(MovieReadErrorWindow, SaysThatItCorrectedTheFrameTimes)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.mp4");
    Movie movie{.name = "OnlyDecodingTimes", .muxer = "mp4", .encoder = "mpeg4", .bFrames = 2};
    movie.onlyDecodingTimes = true;
    ASSERT_NO_THROW(writeMovie(path, movie));
    motrack::MainWindow window;
    auto* notice = window.findChild<QLabel*>("movieCutNotice");
    ASSERT_TRUE(notice);
    window.openMovie(path);
    ASSERT_TRUE(QTest::qWaitFor([&] { return notice->isVisibleTo(&window); }));
    EXPECT_EQ(notice->text(), "MoTrack corrected the frame times of this video.");
    EXPECT_TRUE(notice->toolTip().contains("evenly spaced"));

    // A view that takes over the index of its workspace says it too.
    auto workspace = std::make_shared<motrack::WorkspaceContext>(std::make_shared<motrack::WorkspaceServices>());
    auto input = motrack::prepareWorkspaceMovie(path);
    const auto document = motrack::adoptWorkspaceInput(workspace->session(), input).documents.front();
    for (int view = 0; view < 2; ++view)
    {
        motrack::MainWindow bound(workspace, document);
        auto* note = bound.findChild<QLabel*>("movieCutNotice");
        ASSERT_TRUE(note);
        ASSERT_TRUE(QTest::qWaitFor([&] { return note->isVisibleTo(&bound); }));
        EXPECT_EQ(note->text(), notice->text());
    }
}

/// A seek often leads behind the key frame that the wanted frame needs. Then the worker seeks further back. Only opening the movie
/// again and reading it from its start would take longer the further the frame is from there (#434).
TEST(MovieWorkerSeek, NoStepBackReadsALongMovieFromItsStart)
{
    const QTemporaryDir directory;
    constexpr int COUNT = 160;
    for (const auto& [muxer, encoder, name] : {std::tuple{"mp4", "mpeg4", "movie.mp4"},
                                               std::tuple{"matroska", "mpeg4", "movie.mkv"},
                                               std::tuple{"mpegts", "mpeg4", "movie.ts"},
                                               std::tuple{"mpegts", "mpeg2video", "movie2.ts"},
                                               std::tuple{"vob", "mpeg2video", "movie.mpg"}})
        for (const int bFrames : {0, 2})
        {
            SCOPED_TRACE(testing::Message() << name << " with " << bFrames << " B-frames");
            const auto path = directory.filePath(name);
            Movie movie{.name = "Long", .muxer = muxer, .encoder = encoder, .bFrames = bFrames};
            movie.keyInterval = 15;
            ASSERT_NO_THROW(writeMovie(path, movie, COUNT));
            VideoReader reader(path);
            const auto whole = readAll(reader);
            ASSERT_EQ(whole.size(), static_cast<std::size_t>(COUNT));
            int opened = 0;
            motrack::MovieWorker worker(0,
                                        [&opened](const QString& file, VideoOrientation orientation)
                                        {
                                            ++opened;
                                            return std::make_unique<VideoReader>(file, orientation);
                                        });
            motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                         .kind = motrack::WorkspaceJob::Frame,
                                                         .cancelled = std::make_shared<std::atomic_bool>(false)},
                                               .media = QUuid::createUuid(),
                                               .path = path,
                                               .orientation = VideoOrientation::Display,
                                               .archive = {}};
            // Not the first seconds, where the worker may read from the start.
            for (int frame = COUNT - 1; frame >= 60; --frame)
            {
                const auto& expected = whole[static_cast<std::size_t>(frame)];
                request.frame = frame;
                request.timestamp = expected.presentationTime;
                ASSERT_EQ(worker.readFrame(request).image, expected.image) << frame;
            }
            EXPECT_EQ(opened, 1);
        }
}

/// Without an index table, FFmpeg gives wrong frames the right times after a seek in an MXF file (#564).
TEST(MovieWorkerSeek, AnInterruptedMxfMovieShowsItsOwnPictures)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.mxf");
    constexpr int COUNT = 100;
    for (const int keyInterval : {1, 10})
        for (const bool interrupted : {false, true})
        {
            SCOPED_TRACE(testing::Message() << "key interval " << keyInterval << " interrupted " << interrupted);
            Movie movie{.name = "Mxf", .muxer = "mxf", .encoder = "mpeg2video", .bFrames = 0};
            movie.keyInterval = keyInterval;
            ASSERT_NO_THROW(writeMovie(path, movie, COUNT));
            if (interrupted) // The index table is at the end.
            {
                QFile file(path);
                ASSERT_TRUE(file.resize(file.size() * 7 / 10));
            }
            VideoReader reader(path);
            const auto whole = readAll(reader);
            ASSERT_GE(whole.size(), static_cast<std::size_t>(interrupted ? COUNT / 2 : COUNT));
            int opened = 0;
            motrack::MovieWorker worker(0,
                                        [&opened](const QString& file, VideoOrientation orientation)
                                        {
                                            ++opened;
                                            return std::make_unique<VideoReader>(file, orientation);
                                        });
            motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                         .kind = motrack::WorkspaceJob::Frame,
                                                         .cancelled = std::make_shared<std::atomic_bool>(false)},
                                               .media = QUuid::createUuid(),
                                               .path = path,
                                               .orientation = VideoOrientation::Display,
                                               .archive = {}};
            // Forward, the same reader reads on.
            for (const int frame : {0, 45})
            {
                const auto& expected = whole[static_cast<std::size_t>(frame)];
                request.frame = frame;
                request.timestamp = expected.presentationTime;
                EXPECT_EQ(worker.readFrame(request).image, expected.image) << frame;
                EXPECT_EQ(opened, 1);
            }
            for (int frame = static_cast<int>(whole.size()) - 1; frame >= 0; frame -= 7)
            {
                const auto& expected = whole[static_cast<std::size_t>(frame)];
                request.frame = frame;
                request.timestamp = expected.presentationTime;
                EXPECT_EQ(worker.readFrame(request).image, expected.image) << frame;
            }
        }
}

/// The clock of a transport stream starts again after 2^33 ticks of 1/90000 second, about 26.5 hours. FFmpeg counts the time before
/// that as negative.
TEST(MovieWorkerSeek, StepsBackAreFastBeforeTimeZeroToo)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.ts");
    constexpr int COUNT = 250;
    Movie movie{.name = "Long", .muxer = "mpegts", .encoder = "mpeg2video", .bFrames = 2};
    movie.keyInterval = 15;
    movie.firstTime = ((std::int64_t{1} << 33) / (90000 / RATE)) - 200;
    ASSERT_NO_THROW(writeMovie(path, movie, COUNT));
    VideoReader reader(path);
    const auto whole = readAll(reader);
    ASSERT_EQ(whole.size(), static_cast<std::size_t>(COUNT));
    ASSERT_LT(whole.front().presentationTime, -5s);
    ASSERT_GT(whole.back().presentationTime, 1s);
    int opened = 0;
    motrack::MovieWorker worker(0,
                                [&opened](const QString& file, VideoOrientation orientation)
                                {
                                    ++opened;
                                    return std::make_unique<VideoReader>(file, orientation);
                                });
    motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                 .kind = motrack::WorkspaceJob::Frame,
                                                 .cancelled = std::make_shared<std::atomic_bool>(false)},
                                       .media = QUuid::createUuid(),
                                       .path = path,
                                       .orientation = VideoOrientation::Display,
                                       .archive = {}};
    for (int frame = COUNT - 1; frame >= 60; --frame)
    {
        const auto& expected = whole[static_cast<std::size_t>(frame)];
        request.frame = frame;
        request.timestamp = expected.presentationTime;
        ASSERT_EQ(worker.readFrame(request).image, expected.image) << frame;
    }
    EXPECT_EQ(opened, 1);
}

/// The key frames of many phones and programs are up to 10 seconds apart.
TEST(MovieWorkerSeek, KeyFramesThatAreFarApartAreFoundToo)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.ts");
    constexpr int COUNT = 900;
    Movie movie{.name = "Long", .muxer = "mpegts", .encoder = "mpeg2video", .bFrames = 2};
    movie.keyInterval = 250;
    ASSERT_NO_THROW(writeMovie(path, movie, COUNT));
    VideoReader reader(path);
    const auto whole = readAll(reader);
    ASSERT_EQ(whole.size(), static_cast<std::size_t>(COUNT));
    int opened = 0;
    motrack::MovieWorker worker(0,
                                [&opened](const QString& file, VideoOrientation orientation)
                                {
                                    ++opened;
                                    return std::make_unique<VideoReader>(file, orientation);
                                });
    motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                 .kind = motrack::WorkspaceJob::Frame,
                                                 .cancelled = std::make_shared<std::atomic_bool>(false)},
                                       .media = QUuid::createUuid(),
                                       .path = path,
                                       .orientation = VideoOrientation::Display,
                                       .archive = {}};
    for (int frame = COUNT - 1; frame >= 450; frame -= 37)
    {
        const auto& expected = whole[static_cast<std::size_t>(frame)];
        request.frame = frame;
        request.timestamp = expected.presentationTime;
        EXPECT_EQ(worker.readFrame(request).image, expected.image) << frame;
    }
    EXPECT_EQ(opened, 1);
    // No frame has this time. There is no picture, and the next request works.
    request.frame = 600;
    request.timestamp = whole[600].presentationTime.value_or(0ns) + 1ns;
    EXPECT_TRUE(worker.readFrame(request).image.isNull());
    request.timestamp = whole[600].presentationTime;
    EXPECT_EQ(worker.readFrame(request).image, whole[600].image);
}

/// Without another key frame, the reader would otherwise read a long movie to its end in one call, and Cancel would wait.
TEST(MovieWorkerSeek, ASeekThatMissesItsKeyFrameDoesNotReadTheRestOfTheMovie)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.ts");
    constexpr int COUNT = 120;
    Movie movie{.name = "TransportMpeg4", .muxer = "mpegts", .encoder = "mpeg4", .bFrames = 0};
    movie.keyInterval = COUNT;
    ASSERT_NO_THROW(writeMovie(path, movie, COUNT));
    VideoReader whole(path);
    std::vector<std::chrono::nanoseconds> times;
    while (const auto frame = whole.skipNext())
        times.push_back(frame->presentationTime.value_or(-1ns));
    ASSERT_EQ(times.size(), static_cast<std::size_t>(COUNT));

    auto file = std::make_unique<QFile>(path);
    const auto* position = file.get();
    VideoReader reader(std::move(file));
    ASSERT_TRUE(reader.seekTo(times[30]));
    EXPECT_FALSE(reader.readNext().has_value());
    EXPECT_FALSE(reader.cut().has_value());
    EXPECT_LT(position->pos(), position->size() / 2);
}

/// The window's worker keeps its reader. It shows the right picture or none, and the right one again after that.
TEST(MovieReadErrorGrowth, TheWorkerShowsTheRightPictureOrNoneInAnAsfMovieThatGrows)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    int missing = 0;
    for (const auto opened : GrowingAsf::openingSizes(movie.bytes.size(), movie.bytes.size() / 29))
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size());
        QFile output(movie.path);
        ASSERT_NO_THROW(movie.writeFirst(output, opened));
        motrack::MovieWorker worker(0);
        motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                     .kind = motrack::WorkspaceJob::Frame,
                                                     .cancelled = std::make_shared<std::atomic_bool>(false)},
                                           .media = QUuid::createUuid(),
                                           .path = movie.path,
                                           .frame = 0,
                                           .orientation = VideoOrientation::Display,
                                           .timestamp = movie.good[0].presentationTime,
                                           .archive = {}};
        ASSERT_EQ(worker.readFrame(request).image, movie.good[0].image);
        ASSERT_NO_THROW(movie.writeRest(output, opened));
        for (int frame = 1; frame < GrowingAsf::FRAME_COUNT; ++frame)
        {
            request.frame = frame;
            request.timestamp = movie.good[static_cast<std::size_t>(frame)].presentationTime;
            const auto image = worker.readFrame(request).image;
            if (image.isNull())
            {
                ++missing;
                // The next request opens the movie again.
                EXPECT_EQ(worker.readFrame(request).image, movie.good[static_cast<std::size_t>(frame)].image) << "frame " << frame;
                continue;
            }
            EXPECT_EQ(image, movie.good[static_cast<std::size_t>(frame)].image) << "frame " << frame;
        }
    }
    RecordProperty("missing", missing);
}

/// The file grows after the reader has checked its size, while FFmpeg reads. The reader finds that from the bytes, and not
/// only from the size. Before the first frame, it opens the movie again.
TEST(MovieReadErrorGrowth, AnAsfMovieThatGrowsDuringAReadBeforeTheFirstFrameGivesTheRightPictures)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    int errors = 0;
    for (const auto opened : GrowingAsf::openingSizes(movie.bytes.size()))
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size());
        QFile output(movie.path);
        ASSERT_NO_THROW(movie.writeFirst(output, opened));
        auto file = std::make_unique<GrowingInsideACheck>(movie.path, output, movie.bytes, std::vector{movie.bytes.size()});
        auto* growing = file.get();
        VideoReader reader(std::move(file));
        growing->armed = true;
        errors += readsTheRightPicturesOrAnError(reader, movie, 0) ? 1 : 0;
    }
    EXPECT_EQ(errors, 0);
}

/// The same after the first frame: the right pictures, and then a read error.
TEST(MovieReadErrorGrowth, AnAsfMovieThatGrowsDuringAReadAfterTheFirstFrameGivesTheRightPicturesOrAnError)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    int errors = 0;
    for (const auto opened : GrowingAsf::openingSizes(movie.bytes.size(), movie.bytes.size() / 29))
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size());
        QFile output(movie.path);
        ASSERT_NO_THROW(movie.writeFirst(output, opened));
        auto file = std::make_unique<GrowingInsideACheck>(movie.path, output, movie.bytes, std::vector{movie.bytes.size()});
        auto* growing = file.get();
        VideoReader reader(std::move(file));
        const auto first = reader.readNext();
        ASSERT_TRUE(first);
        ASSERT_EQ(first->image, movie.good[0].image);
        growing->armed = true;
        errors += readsTheRightPicturesOrAnError(reader, movie, 1) ? 1 : 0;
    }
    EXPECT_GT(errors, 0);
}

/// A file whose size stays the one from the opening, as on a file system that reports an old size.
class WithTheOpeningSize : public QFile
{
  public:
    using QFile::QFile;
    qint64 openingSize = -1;

    [[nodiscard]] qint64 size() const override
    {
        const auto size = QFile::size();
        return openingSize < 0 ? size : (std::min)(size, openingSize);
    }
};

/// If the size stays old, only the bytes show the growth. The picture at the old end can still be wrong, because FFmpeg read
/// its packet before any read went past that end. Then the reader gives a read error, and does not go on to the end.
TEST(MovieReadErrorGrowth, AGrowthThatTheSizeDoesNotShowEndsInAReadError)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    for (const auto opened : GrowingAsf::openingSizes(movie.bytes.size(), movie.bytes.size() / 29))
    {
        SCOPED_TRACE(testing::Message() << "size when opened " << opened << " of " << movie.bytes.size());
        QFile output(movie.path);
        ASSERT_NO_THROW(movie.writeFirst(output, opened));
        auto file = std::make_unique<WithTheOpeningSize>(movie.path);
        auto* old = file.get();
        old->openingSize = opened;
        VideoReader reader(std::move(file));
        ASSERT_NO_THROW(movie.writeRest(output, opened));
        std::size_t number = 0;
        EXPECT_THROW(
            {
                while (reader.readNext())
                {
                    ++number;
                }
            },
            motrack::VideoReadError);
        EXPECT_LT(number, movie.good.size());
        EXPECT_EQ(reader.failure(), motrack::MediaFailure::Changed);
    }
}

/// A small growth that FFmpeg reads up to its new end in one call, so that a read finds a later end. The first end counts.
/// The file then keeps that size, and a new reader of it gives the expected pictures.
TEST(MovieReadErrorGrowth, ASmallGrowthDuringAReadIsNotForgotten)
{
    const GrowingAsf movie;
    ASSERT_EQ(movie.good.size(), static_cast<std::size_t>(GrowingAsf::FRAME_COUNT));
    int compared = 0;
    for (const qsizetype step : {qsizetype{4096}, qsizetype{16384}, qsizetype{65536}})
        for (const qsizetype opened : {qsizetype{4096}, qsizetype{6000}, qsizetype{8192}, qsizetype{10000}, qsizetype{12000}})
        {
            SCOPED_TRACE(testing::Message() << "size when opened " << opened << ", growth " << step);
            QFile output(movie.path);
            ASSERT_NO_THROW(movie.writeFirst(output, opened));
            auto file = std::make_unique<GrowingInsideACheck>(movie.path, output, movie.bytes, std::vector{opened + step});
            auto* growing = file.get();
            std::vector<motrack::MovieFrame> frames;
            try
            {
                VideoReader reader(std::move(file));
                growing->armed = true;
                while (auto frame = reader.readNext())
                {
                    frames.push_back(std::move(*frame));
                }
            }
            catch (const motrack::VideoError& error)
            {
                // Opening can fail with so few bytes, and a read error ends the frames.
                RecordProperty("ended", error.what());
            }
            output.close();
            if (frames.empty())
            {
                continue;
            }
            std::vector<motrack::MovieFrame> expected;
            {
                VideoReader fresh(movie.path);
                expected = readAll(fresh);
            }
            ASSERT_LE(frames.size(), expected.size());
            for (std::size_t number = 0; number < frames.size(); ++number)
            {
                EXPECT_EQ(frames[number].presentationTicks, expected[number].presentationTicks) << "frame " << number;
                EXPECT_EQ(frames[number].image, expected[number].image) << "frame " << number;
            }
            ++compared;
        }
    EXPECT_GT(compared, 0);
}

TEST_P(MovieReadErrors, AFailureWhileFindingTheStreamsIsAReadError)
{
    // FFmpeg reads more or less of a movie while it opens it and finds its streams. Any failure there ends the opening.
    int failures = 0;
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Partial})
        for (qint64 block = 0; block < qint64{512} * 1024; block += qint64{16} * 1024)
        {
            SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << block);
            arm(kind, block);
            bool opened = false;
            try
            {
                const VideoReader reader(file());
                opened = true;
            }
            catch (const motrack::VideoReadError&)
            {
                ++failures;
            }
            EXPECT_EQ(opened, m_Fault->failures == 0);
        }
    EXPECT_GT(failures, 0);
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
    for (const bool timed : {true, false})
        for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Seek})
        {
            int failedRequests = 0;
            int shownRequests = 0;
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
                    (image.isNull() ? failedRequests : shownRequests) += 1;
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
                m_Fault->armed = false;
                hitsBefore = m_Fault->hits;
                for (const std::size_t number : {std::size_t{12}, std::size_t{39}, std::size_t{3}})
                    EXPECT_EQ(worker.readFrame(request(number, timed)).image, m_Good[number].image) << "frame " << number;
            }
            // Without times, the worker only counts from the start. Matroska then needs no seek in the file.
            if (timed || kind != Fault::Kind::Seek)
                EXPECT_GT(failedRequests, 0) << "kind " << static_cast<int>(kind) << ", timed " << timed;
            EXPECT_GT(shownRequests, 0) << "kind " << static_cast<int>(kind) << ", timed " << timed;
        }
}

TEST_P(MovieReadErrors, TheWorkerCountsFramesWithoutATimeOnlyFromTheStart)
{
    int opened = 0;
    motrack::MovieWorker worker(0,
                                [&](const QString& path, VideoOrientation orientation)
                                {
                                    ++opened;
                                    return std::make_unique<VideoReader>(path, orientation);
                                });
    motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                 .kind = motrack::WorkspaceJob::Frame,
                                                 .cancelled = std::make_shared<std::atomic_bool>(false)},
                                       .media = QUuid::createUuid(),
                                       .path = m_Path,
                                       .frame = 35,
                                       .orientation = VideoOrientation::Display,
                                       .timestamp = m_Good[35].presentationTime,
                                       .archive = {}};
    ASSERT_EQ(worker.readFrame(request).image, m_Good[35].image); // Found with a seek, or else from the start.
    request.frame = 36;
    request.timestamp.reset();
    const auto before = opened;
    EXPECT_EQ(worker.readFrame(request).image, m_Good[36].image);
    if (before != 1)
        GTEST_SKIP() << "The seek does not find its frame in this format, so the reader already counts from the start.";
    EXPECT_EQ(opened, 2);
    request.frame = 37;
    EXPECT_EQ(worker.readFrame(request).image, m_Good[37].image);
    EXPECT_EQ(opened, 2); // This reader has counted from the start, and reads on.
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
    ASSERT_TRUE(m_Good[1].presentationTime);
    request.timestamp = m_Good[1].presentationTime.transform([](auto time) { return time + 1ms; });
    EXPECT_TRUE(worker.readFrame(request).image.isNull());
    EXPECT_EQ(worker.decoderCount(), 0U);
    request.timestamp = m_Good[1].presentationTime;
    EXPECT_EQ(worker.readFrame(request).image, m_Good[1].image);
    // Read in order after a seek.
    request.frame = 38;
    request.timestamp = m_Good[38].presentationTime;
    ASSERT_EQ(worker.readFrame(request).image, m_Good[38].image);
    request.frame = 39;
    ASSERT_TRUE(m_Good[39].presentationTime);
    request.timestamp = m_Good[39].presentationTime.transform([](auto time) { return time + 1ms; });
    EXPECT_TRUE(worker.readFrame(request).image.isNull());
    request.timestamp = m_Good[39].presentationTime;
    EXPECT_EQ(worker.readFrame(request).image, m_Good[39].image);
}

/// The last frame of these movies has no time of its own (#414). It only has one behind frames with a steady rate. A
/// reader that sought a key frame shortly before it does not know that rate, and gives it no time or another one. The
/// length decides where the last key frame is, so the test looks for a movie where this happens.
TEST(MovieReadErrorWorker, ReadsFromTheStartIfAFrameHasNoTimeAfterASeek)
{
    const QTemporaryDir directory;
    const std::atomic_bool running{false};
    bool found = false;
    for (int count = 20; count <= 40 && !found; ++count)
    {
        SCOPED_TRACE(testing::Message() << count << " frames");
        const auto path = directory.filePath(QString::number(count));
        ASSERT_NO_THROW(writeMovie(path, {"AviMpeg4BFrames", "avi", "mpeg4", 2}, count));
        const auto index = motrack::buildMovieIndex(path, VideoOrientation::Display, running);
        ASSERT_EQ(index.presentationTimes.size(), static_cast<std::size_t>(count));
        const auto last = static_cast<std::size_t>(count) - 1;
        VideoReader sought(path);
        ASSERT_TRUE(sought.seekTo(index.presentationTimes[last - 1]));
        auto before = sought.readNext();
        while (before && before->presentationTime != index.presentationTimes[last - 1])
            before = sought.readNext();
        if (!before)
            continue; // Here, not even the frame before the last one is found behind a seek.
        const auto lastFrame = sought.readNext();
        found = !lastFrame || lastFrame->presentationTime != index.presentationTimes[last];
        if (!found)
            continue;
        VideoReader reader(path);
        const auto good = readAll(reader);
        motrack::MovieWorker worker(0);
        motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                     .kind = motrack::WorkspaceJob::Frame,
                                                     .cancelled = std::make_shared<std::atomic_bool>(false)},
                                           .media = QUuid::createUuid(),
                                           .path = path,
                                           .frame = count - 1,
                                           .orientation = VideoOrientation::Display,
                                           .timestamp = index.presentationTimes[last],
                                           .archive = {}};
        ASSERT_EQ(worker.readFrame(request).image, good[last].image);
        // The reader is behind the last frame now, so this one is found with a seek.
        request.frame = count - 2;
        request.timestamp = index.presentationTimes[last - 1];
        ASSERT_EQ(worker.readFrame(request).image, good[last - 1].image);
        request.frame = count - 1;
        request.timestamp = index.presentationTimes[last];
        EXPECT_EQ(worker.readFrame(request).image, good[last].image);
    }
    EXPECT_TRUE(found);
}

/// What a demuxer can ask for in a damaged movie. None of the media fixtures leads to such a seek, whole or cut short.
TEST(MovieSource, SeeksThatCannotBeMadeAreNoReadFailures)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("bytes");
    QFile written(path);
    ASSERT_TRUE(written.open(QIODevice::WriteOnly));
    ASSERT_EQ(written.write("0123456789"), 10);
    written.close();
    const auto fault = std::make_shared<Fault>();
    motrack::detail::MovieSource source{.file = std::make_unique<FaultyFile>(path, fault), .size = 10};
    ASSERT_TRUE(source.file->open(QIODevice::ReadOnly));
    std::array<std::uint8_t, 4> buffer{};
    const auto read = [&]
    {
        return motrack::detail::readBytes(&source, buffer.data(), static_cast<int>(buffer.size()));
    };
    const auto seek = [&](std::int64_t offset, int whence)
    {
        return motrack::detail::seekBytes(&source, offset, whence);
    };
    EXPECT_EQ(seek(-1, SEEK_SET), AVERROR(EINVAL));
    EXPECT_EQ(seek(std::numeric_limits<std::int64_t>::min(), SEEK_SET), AVERROR(EINVAL));
    EXPECT_EQ(seek(0, SEEK_CUR), AVERROR(EINVAL));
    EXPECT_EQ(seek(0, SEEK_END), AVERROR(EINVAL));
    EXPECT_EQ(seek(0, AVSEEK_SIZE), 10);
    EXPECT_FALSE(source.failed);
    // The position is still the same, and the data can be read.
    ASSERT_EQ(read(), 4);
    EXPECT_EQ(buffer[0], '0');
    // Behind the end, there is only the end.
    EXPECT_EQ(seek(1000, SEEK_SET | AVSEEK_FORCE), 1000);
    EXPECT_EQ(read(), AVERROR_EOF);
    EXPECT_FALSE(source.failed);
    EXPECT_EQ(seek(8, SEEK_SET), 8);
    EXPECT_EQ(read(), 2);
    EXPECT_EQ(buffer[1], '9');
    EXPECT_EQ(read(), AVERROR_EOF);
    EXPECT_FALSE(source.failed);
    // A seek that the file refuses is a failure, and so is everything after it.
    fault->kind = Fault::Kind::Seek;
    fault->armed = true;
    EXPECT_EQ(seek(0, SEEK_SET), AVERROR(EIO));
    EXPECT_TRUE(source.failed);
    EXPECT_EQ(seek(0, SEEK_SET), AVERROR(EIO));
    EXPECT_EQ(seek(0, AVSEEK_SIZE), AVERROR(EIO));
    EXPECT_EQ(seek(-1, SEEK_SET), AVERROR(EIO));
    EXPECT_EQ(read(), AVERROR(EIO));
    EXPECT_EQ(fault->usesAfterFailure, 0);
}

/// A demuxer can ask for a very large position, from damaged data for example, and some file systems refuse the seek. That
/// is no failure from 2^44 on, where no supported movie has data. From 2^32 - 1 on, it is none if the size from the opening
/// is known and smaller than that. The present size can only show that it is one.
TEST(MovieSource, OnlyARefusedSeekWhereNoDataCanBeIsNoReadFailure)
{
    struct Case
    {
        qint64 size;
        std::int64_t position;
        bool refusable;
    };
    constexpr auto LARGE = motrack::detail::FIRST_REFUSABLE_SEEK;
    constexpr auto LIMIT = motrack::detail::POSITION_LIMIT;
    constexpr auto MOST = std::numeric_limits<std::int64_t>::max();
    const std::array cases{Case{.size = 10, .position = 5, .refusable = false},
                           Case{.size = 10, .position = 10, .refusable = false},
                           Case{.size = 10, .position = 11, .refusable = false},
                           Case{.size = 10, .position = LARGE - 1, .refusable = false},
                           Case{.size = 10, .position = LARGE, .refusable = true},
                           Case{.size = 10, .position = LIMIT - 1, .refusable = true},
                           Case{.size = 10, .position = LIMIT, .refusable = true},
                           Case{.size = 10, .position = std::int64_t{1} << 50, .refusable = true},
                           Case{.size = 10, .position = MOST, .refusable = true},
                           Case{.size = LARGE - 1, .position = LARGE - 1, .refusable = false},
                           Case{.size = LARGE - 1, .position = LARGE, .refusable = true},
                           Case{.size = LARGE, .position = LARGE + 1, .refusable = false},
                           Case{.size = LARGE, .position = LIMIT - 1, .refusable = false},
                           Case{.size = LARGE, .position = LIMIT, .refusable = true},
                           Case{.size = 2 * LARGE, .position = LARGE, .refusable = false},
                           Case{.size = 2 * LARGE, .position = (2 * LARGE) + 1, .refusable = false},
                           Case{.size = 2 * LARGE, .position = LIMIT, .refusable = true},
                           Case{.size = LIMIT - 1, .position = LIMIT - 1, .refusable = false},
                           Case{.size = LIMIT - 1, .position = LIMIT, .refusable = true},
                           Case{.size = 0, .position = LARGE, .refusable = false},
                           Case{.size = 0, .position = LIMIT - 1, .refusable = false},
                           Case{.size = 0, .position = LIMIT, .refusable = true},
                           Case{.size = 0, .position = MOST, .refusable = true}};
    const QTemporaryDir directory;
    const auto path = directory.filePath("bytes");
    QFile written(path);
    ASSERT_TRUE(written.open(QIODevice::WriteOnly));
    ASSERT_EQ(written.write("0123456789"), 10);
    written.close();
    for (const auto mode : {QIODevice::OpenMode(QIODevice::Unbuffered), QIODevice::OpenMode(QIODevice::NotOpen)})
        for (const auto& test : cases)
            for (const auto present : {std::optional<qint64>{},
                                       std::optional<qint64>{0},
                                       std::optional<qint64>{1},
                                       std::optional<qint64>{LARGE - 1},
                                       std::optional<qint64>{LARGE},
                                       std::optional<qint64>{LIMIT}})
            {
                SCOPED_TRACE(testing::Message() << "mode " << mode.toInt() << ", size " << test.size << ", position " << test.position
                                                << ", present size " << present.value_or(-1));
                const auto fault = std::make_shared<Fault>();
                fault->firstSize = present;
                fault->laterSize = present;
                motrack::detail::MovieSource source{.file = std::make_unique<FaultyFile>(path, fault, mode), .size = test.size};
                ASSERT_TRUE(source.file->open(QIODevice::ReadOnly));
                std::array<std::uint8_t, 4> buffer{};
                ASSERT_EQ(motrack::detail::readBytes(&source, buffer.data(), 4), 4);
                fault->refuseSeeksFrom = test.position;
                // A file that has grown to a larger size shows that its file system does not refuse the position.
                const bool refusable = test.refusable && (test.position >= LIMIT || present.value_or(10) < LARGE);
                EXPECT_EQ(motrack::detail::seekBytes(&source, test.position, SEEK_SET), AVERROR(EIO));
                EXPECT_EQ(fault->refusedSeeks, 1);
                EXPECT_EQ(source.failed, !refusable);
                if (refusable)
                {
                    // The position is still the same, and the data can be read.
                    EXPECT_EQ(qobject_cast<QFile*>(source.file.get())->error(), QFileDevice::NoError);
                    ASSERT_EQ(motrack::detail::readBytes(&source, buffer.data(), 4), 4);
                    EXPECT_EQ(buffer[0], '4');
                    EXPECT_FALSE(source.failed);
                }
            }
}

/// FFmpeg uses the size to check if it can skip data. The file can grow after it was opened, so it gets the present size,
/// but never less than at the opening, also if the size is not known any more.
TEST(MovieSource, TheSizeForFFmpegGrowsWithTheFileAndNeverShrinks)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("bytes");
    QFile written(path);
    ASSERT_TRUE(written.open(QIODevice::WriteOnly));
    ASSERT_EQ(written.write("0123456789"), 10);
    ASSERT_TRUE(written.flush());
    const auto fault = std::make_shared<Fault>();
    motrack::detail::MovieSource source{.file = std::make_unique<FaultyFile>(path, fault), .size = 10};
    ASSERT_TRUE(source.file->open(QIODevice::ReadOnly));
    const auto size = [&]
    {
        return motrack::detail::seekBytes(&source, 0, AVSEEK_SIZE);
    };
    EXPECT_EQ(size(), 10);
    ASSERT_EQ(written.write("abcde"), 5);
    ASSERT_TRUE(written.flush());
    EXPECT_EQ(size(), 15);
    for (const qint64 wrong : {10, 5, 0})
    {
        fault->firstSize = wrong;
        EXPECT_EQ(size(), 10);
    }
    EXPECT_FALSE(source.failed);
}

/// Every failed read below 2^44 is a failure, also behind the end, whatever size the file reports.
TEST(MovieSource, EveryFailedReadBelowTheLimitIsAFailure)
{
    constexpr auto LIMIT = motrack::detail::POSITION_LIMIT;
    const QTemporaryDir directory;
    const auto path = directory.filePath("bytes");
    QFile written(path);
    ASSERT_TRUE(written.open(QIODevice::WriteOnly));
    ASSERT_EQ(written.write("0123456789"), 10);
    written.close();
    for (const auto mode : {QIODevice::OpenMode(QIODevice::Unbuffered), QIODevice::OpenMode(QIODevice::NotOpen)})
        for (const auto result : {std::optional<qint64>{}, std::optional<qint64>{0}, std::optional<qint64>{2}})
            for (const qint64 size : {10, 0, 5})
                for (const qint64 position : {qint64{5}, qint64{10}, qint64{11}, qint64{1} << 40, LIMIT - 1})
                {
                    SCOPED_TRACE(testing::Message() << "mode " << mode.toInt() << ", result " << result.value_or(-1) << ", size " << size
                                                    << ", position " << position);
                    const auto fault = std::make_shared<Fault>();
                    motrack::detail::MovieSource source{.file = std::make_unique<FaultyFile>(path, fault, mode), .size = size};
                    ASSERT_TRUE(source.file->open(QIODevice::ReadOnly));
                    fault->positionOffset = position;
                    fault->failReadsFrom = position;
                    fault->failedReadResult = result;
                    std::array<std::uint8_t, 4> buffer{};
                    EXPECT_EQ(motrack::detail::readBytes(&source, buffer.data(), 4), AVERROR(EIO));
                    EXPECT_GT(fault->failedReads, 0);
                    EXPECT_TRUE(source.failed);
                }
}

/// No supported movie has data from 2^44 on, and some file systems refuse reads there. After a seek to there, the end is
/// returned without a read. If the data before it goes on up to there, the file is too large, and that is a failure.
TEST(MovieSource, TheLimitIsTheEndWithoutAReadButNoMovieReachesIt)
{
    constexpr auto LIMIT = motrack::detail::POSITION_LIMIT;
    const QTemporaryDir directory;
    const auto path = directory.filePath("bytes");
    QFile written(path);
    ASSERT_TRUE(written.open(QIODevice::WriteOnly));
    ASSERT_EQ(written.write("0123456789"), 10);
    written.close();
    for (const auto mode : {QIODevice::OpenMode(QIODevice::Unbuffered), QIODevice::OpenMode(QIODevice::NotOpen)})
    {
        SCOPED_TRACE(mode.toInt());
        const auto fault = std::make_shared<Fault>();
        motrack::detail::MovieSource source{.file = std::make_unique<FaultyFile>(path, fault, mode), .size = 10};
        ASSERT_TRUE(source.file->open(QIODevice::ReadOnly));
        std::array<std::uint8_t, 4> buffer{};
        const auto read = [&]
        {
            return motrack::detail::readBytes(&source, buffer.data(), static_cast<int>(buffer.size()));
        };
        fault->failReadsFrom = 0;
        for (const auto position : {LIMIT, LIMIT + 1, std::numeric_limits<qint64>::max()})
        {
            fault->positionOffset = position;
            EXPECT_EQ(read(), AVERROR_EOF);
            EXPECT_EQ(fault->reads, 0);
            EXPECT_FALSE(source.failed);
        }
        fault->failReadsFrom.reset();
        fault->positionOffset = 0;
        ASSERT_EQ(motrack::detail::seekBytes(&source, 4, SEEK_SET), 4);
        ASSERT_EQ(read(), 4);
        EXPECT_EQ(buffer[0], '4');

        // The data ends one byte before the limit, and then at it.
        ASSERT_EQ(motrack::detail::seekBytes(&source, 0, SEEK_SET), 0);
        fault->positionOffset = LIMIT - 5;
        EXPECT_EQ(read(), 4);
        EXPECT_FALSE(source.failed);
        fault->positionOffset = LIMIT - 8;
        EXPECT_EQ(read(), AVERROR(EIO));
        EXPECT_TRUE(source.failed);
    }
}

/// After a short read without an error, the next read goes on at the right byte, or fails. Neither one skips data. Here,
/// the first read is only limited. It does not show that Qt can hide the error of a read that fails after some bytes.
TEST(MovieSource, AShortReadWithoutAnErrorSkipsNothing)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("bytes");
    QFile written(path);
    ASSERT_TRUE(written.open(QIODevice::WriteOnly));
    ASSERT_EQ(written.write("0123456789"), 10);
    written.close();
    for (const bool fails : {false, true})
    {
        const auto fault = std::make_shared<Fault>();
        fault->mostRead = 3;
        motrack::detail::MovieSource source{.file = std::make_unique<FaultyFile>(path, fault), .size = 10};
        ASSERT_TRUE(source.file->open(QIODevice::ReadOnly));
        std::array<std::uint8_t, 10> buffer{};
        ASSERT_EQ(motrack::detail::readBytes(&source, buffer.data(), 10), 3);
        EXPECT_FALSE(source.failed);
        fault->block = 3;
        fault->armed = fails;
        EXPECT_EQ(motrack::detail::readBytes(&source, buffer.data(), 10), fails ? AVERROR(EIO) : 3);
        EXPECT_EQ(source.failed, fails);
        if (!fails)
            EXPECT_EQ(buffer[0], '3');
    }
}

/// At the end of this clip with B-frames, its decoder holds the last frame, which needs nothing more from the file. A seek
/// that fails does not clear the decoder. The null packets make the clip larger than FFmpeg's buffer, so that the seek
/// needs the file.
TEST(MovieReadErrorClip, AFrameThatTheDecoderHoldsIsNotReturnedAfterAFailure)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("padded.ts");
    ASSERT_NO_THROW((void)writePaddedTransportStream(QString::fromUtf8(MOTRACK_FIXTURES) + "/read-errors/h264-bframes.ts", path));
    const auto fault = std::make_shared<Fault>();
    VideoReader reader(std::make_unique<FaultyFile>(path, fault));
    constexpr int COUNT = 16;
    for (int number = 0; number < COUNT - 1; ++number)
        ASSERT_TRUE(reader.readNext());
    fault->kind = Fault::Kind::Seek;
    fault->armed = true;
    EXPECT_THROW((void)reader.seekTo(0ns), motrack::VideoReadError);
    ASSERT_EQ(fault->failures, 1);
    EXPECT_THROW((void)reader.readNext(), motrack::VideoReadError);
}

/// Small clips whose last packet before a failure can be decoded although it is cut short, and then is a wrong picture.
/// The pinned FFmpeg cannot encode them (tests/fixtures/read-errors/README.md). Each read returns one packet of the stream, so
/// that the failures can be in the middle of a picture.
class MovieReadErrorClips : public testing::TestWithParam<const char*>
{};

TEST_P(MovieReadErrorClips, GiveTheRightFramesAndThenAnError)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("padded.ts");
    qint64 size = 0;
    ASSERT_NO_THROW(size = writePaddedTransportStream(QString::fromUtf8(MOTRACK_FIXTURES) + "/read-errors/" + GetParam(), path));
    VideoReader undamaged(path);
    const auto good = readAll(undamaged);
    ASSERT_EQ(good.size(), 50U);
    const std::atomic_bool running{false};
    const auto fault = std::make_shared<Fault>();
    int framesBeforeFailures = 0;
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Shorter, Fault::Kind::Partial})
        for (qint64 place = 0; place < 40; ++place)
        {
            const auto arm = [&]
            {
                *fault = Fault{};
                fault->kind = kind;
                fault->block = (size - 1) * place / 39 / TS_PACKET * TS_PACKET;
                fault->armed = true;
                fault->size = fault->mostRead = TS_PACKET;
            };
            arm();
            SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block at byte " << fault->block);
            std::size_t number = 0;
            bool failed = false;
            try
            {
                VideoReader reader(std::make_unique<FaultyFile>(path, fault));
                while (const auto frame = reader.readNext())
                {
                    ASSERT_LT(number, good.size());
                    ASSERT_EQ(frame->presentationTicks, good[number].presentationTicks);
                    ASSERT_EQ(frame->image, good[number].image);
                    ++number;
                }
            }
            catch (const motrack::VideoReadError&)
            {
                failed = true;
            }
            EXPECT_TRUE(failed);
            EXPECT_GT(fault->failures, 0);
            EXPECT_EQ(fault->usesAfterFailure, 0);
            framesBeforeFailures += static_cast<int>(number);
            arm();
            try
            {
                VideoReader reader(std::make_unique<FaultyFile>(path, fault));
                EXPECT_EQ(motrack::buildMovieIndex(reader, running).frameCount, 0);
            }
            catch (const motrack::VideoReadError&)
            {
                EXPECT_GT(fault->failures, 0);
            }
        }
    EXPECT_GT(framesBeforeFailures, 0); // Some failures came after the opening.
}

INSTANTIATE_TEST_SUITE_P(Codecs, MovieReadErrorClips, testing::Values("h264.ts", "hevc.ts"));

/// The window reads each picture through its worker. The movie was indexed before its file can no longer be read.
TEST(MovieReadErrorWindow, ShowsNoOldOrWrongPictureAndMarksNothingUntilTheMovieCanBeReadAgain)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.avi");
    ASSERT_NO_THROW(writeMovie(path, {"AviMpeg4", "avi", "mpeg4", 0}));
    const auto fault = std::make_shared<Fault>();
    std::atomic_int opened = 0;
    // Without a cache, each picture comes from the file.
    auto worker = std::make_shared<motrack::MovieWorker>(0,
                                                         [&](const QString& name, VideoOrientation orientation)
                                                         {
                                                             ++opened;
                                                             return std::make_unique<VideoReader>(std::make_unique<FaultyFile>(name, fault),
                                                                                                  orientation);
                                                         });
    auto services = std::make_shared<motrack::WorkspaceServices>(std::move(worker));
    auto workspace = std::make_shared<motrack::WorkspaceContext>(services);
    auto movie = motrack::prepareWorkspaceMovie(path);
    auto project = movie.document->document;
    motrack::test::changeProject(project,
                                 [](motrack::LegacyProject& changed)
                                 {
                                     // Each step needs data that FFmpeg has not buffered for the one before it.
                                     changed.clip.stepSize = 4;
                                     changed.clip.stepCount = FRAMES / 4;
                                     changed.pointMasses.push_back({.name = "Ball",
                                                                    .marks = {{.frame = 0, .x = 40, .y = 40}},
                                                                    .id = motrack::allocateTrackId(changed)});
                                 });
    const auto saved = directory.filePath("movie.motrack");
    motrack::rebaseWorkspaceMedia(project, movie.mediaProjectPath, saved);
    motrack::writeWorkspaceDocument(saved, project);
    auto input = motrack::prepareWorkspaceInput(saved);
    const auto document = motrack::adoptWorkspaceInput(workspace->session(), input).documents.front();
    motrack::MainWindow window(workspace, document);
    window.show();
    auto* canvas = window.findChild<QWidget*>("videoCanvas");
    auto* slider = window.findChild<QSlider*>("stepSlider");
    auto* marks = window.findChild<QTableWidget*>("marksTable");
    auto* play = window.findChild<QToolButton*>("playClip");
    auto* autoTracker = window.findChild<QAction*>("autoTracker");
    auto* repeat = window.findChild<QAction*>("repeatMark");
    auto* calibrate = window.findChild<QAction*>("calibrationStick");
    ASSERT_TRUE(canvas && slider && marks && play && autoTracker && repeat && calibrate);
    const QString failed = "This video frame could not be decoded.";
    const auto shows = [&](const QString& text)
    {
        return QTest::qWaitFor([&] { return canvas->accessibleName() == text; });
    };
    const auto shiftClick = [&]
    {
        QTest::mouseClick(canvas, Qt::LeftButton, Qt::ShiftModifier, canvas->rect().center());
    };
    ASSERT_TRUE(QTest::qWaitFor([&] { return static_cast<bool>(workspace->session().document(document).movieTimeline); }));
    ASSERT_TRUE(shows("Frame 0"));
    ASSERT_EQ(marks->rowCount(), 1);
    const auto firstPicture = canvas->grab().toImage();

    const auto fail = [&]
    {
        *fault = Fault{};
        fault->kind = Fault::Kind::Permanent;
        fault->size = QFile(path).size(); // The whole file.
        fault->armed = true;
    };
    const auto expectNoMoreRequests = [&]
    {
        const auto count = opened.load();
        const auto hits = fault->hits;
        QTest::qWait(300);
        EXPECT_EQ(opened.load(), count);
        EXPECT_EQ(fault->hits, hits);
    };

    // A failure in the middle of a picture's data: the window shows that picture as it is in the undamaged movie, or the
    // error. Without the rules of #477, FFmpeg's damaged picture has the requested time and is shown.
    slider->setValue(6);
    ASSERT_TRUE(shows("Frame 24"));
    const auto undamaged = canvas->grab().toImage();
    const auto size = QFile(path).size();
    int failures = 0;
    for (qint64 block = size / 2 / BLOCK * BLOCK; block < size * 7 / 10; block += BLOCK)
    {
        SCOPED_TRACE(testing::Message() << "block at byte " << block);
        fault->armed = false;
        slider->setValue(0);
        ASSERT_TRUE(shows("Frame 0"));
        *fault = Fault{};
        fault->block = block;
        fault->armed = true;
        slider->setValue(6);
        ASSERT_TRUE(QTest::qWaitFor([&] { return canvas->accessibleName() == "Frame 24" || canvas->accessibleName() == failed; }));
        EXPECT_EQ(canvas->accessibleName() == failed, fault->failures > 0);
        if (canvas->accessibleName() != failed)
            EXPECT_EQ(canvas->grab().toImage(), undamaged);
        failures += fault->failures > 0 ? 1 : 0;
    }
    EXPECT_GT(failures, 0);
    fault->armed = false;

    // The same actions mark pictures that can be read. They move on to the next step.
    slider->setValue(1);
    ASSERT_TRUE(shows("Frame 4"));
    shiftClick();
    EXPECT_EQ(marks->rowCount(), 2);
    ASSERT_TRUE(shows("Frame 8"));
    repeat->trigger();
    EXPECT_EQ(marks->rowCount(), 3);
    ASSERT_TRUE(shows("Frame 12"));
    EXPECT_TRUE(calibrate->isEnabled());
    const auto lastPicture = canvas->grab().toImage();

    // Nothing of an earlier picture is left, nothing can be marked, and the frame is only requested once.
    fail();
    slider->setValue(6);
    ASSERT_TRUE(shows(failed));
    EXPECT_GT(fault->failures, 0);
    expectNoMoreRequests();
    EXPECT_NE(canvas->grab().toImage(), firstPicture);
    EXPECT_NE(canvas->grab().toImage(), lastPicture);
    EXPECT_FALSE(calibrate->isEnabled());
    EXPECT_FALSE(autoTracker->isEnabled());
    shiftClick();
    repeat->trigger();
    EXPECT_EQ(marks->rowCount(), 3);
    EXPECT_EQ(slider->value(), 6);

    // Once the file can be read again, the next request shows the right picture.
    fault->armed = false;
    slider->setValue(2);
    ASSERT_TRUE(shows("Frame 8"));

    // AutoTracker stops at a frame that cannot be read, and the marks stay as they were.
    ASSERT_TRUE(autoTracker->isEnabled());
    fail();
    autoTracker->trigger();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !autoTracker->isChecked() && canvas->accessibleName() == failed; }));
    EXPECT_EQ(window.statusBar()->currentMessage(), "AutoTracker stopped because the next clip frame was unavailable.");
    EXPECT_GT(fault->failures, 0);
    expectNoMoreRequests();
    EXPECT_EQ(marks->rowCount(), 3);
    EXPECT_EQ(slider->value(), 3);

    // So does playback.
    fault->armed = false;
    slider->setValue(4);
    ASSERT_TRUE(shows("Frame 16"));
    fail();
    play->click();
    ASSERT_EQ(play->accessibleName(), "Pause");
    ASSERT_TRUE(QTest::qWaitFor([&] { return play->accessibleName() == "Play" && canvas->accessibleName() == failed; }));
    EXPECT_GT(fault->failures, 0);
    expectNoMoreRequests();
    EXPECT_EQ(slider->value(), 5);

    // After that, pictures can be marked again.
    fault->armed = false;
    slider->setValue(7);
    ASSERT_TRUE(shows("Frame 28"));
    shiftClick();
    EXPECT_EQ(marks->rowCount(), 4);
}

/// The worker reads a movie with other times than the index has. No frame of it is shown for a time that it does not have.
TEST(MovieReadErrorWindow, ShowsNoFrameForATimeThatNeverMatchesAndRequestsItOnlyOnce)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("movie.avi");
    const auto other = directory.filePath("other.avi");
    ASSERT_NO_THROW(writeMovie(path, {"AviMpeg4", "avi", "mpeg4", 0}));
    // At 30 frames per second, no frame has the time of frame 4, 8 or 12 at 25 frames per second.
    ASSERT_NO_THROW(writeMovie(other, {"AviMpeg4", "avi", "mpeg4", 0}, FRAMES, 30));
    std::atomic_bool useOther = false;
    std::atomic_int opened = 0;
    auto worker = std::make_shared<motrack::MovieWorker>(0,
                                                         [&](const QString& name, VideoOrientation orientation)
                                                         {
                                                             ++opened;
                                                             return std::make_unique<VideoReader>(useOther ? other : name, orientation);
                                                         });
    auto workspace = std::make_shared<motrack::WorkspaceContext>(std::make_shared<motrack::WorkspaceServices>(std::move(worker)));
    auto movie = motrack::prepareWorkspaceMovie(path);
    auto project = movie.document->document;
    motrack::test::changeProject(project,
                                 [](motrack::LegacyProject& changed)
                                 {
                                     changed.clip.stepSize = 4;
                                     changed.clip.stepCount = FRAMES / 4;
                                     changed.pointMasses.push_back({.name = "Ball",
                                                                    .marks = {{.frame = 0, .x = 40, .y = 40}},
                                                                    .id = motrack::allocateTrackId(changed)});
                                 });
    const auto saved = directory.filePath("movie.motrack");
    motrack::rebaseWorkspaceMedia(project, movie.mediaProjectPath, saved);
    motrack::writeWorkspaceDocument(saved, project);
    auto input = motrack::prepareWorkspaceInput(saved);
    const auto document = motrack::adoptWorkspaceInput(workspace->session(), input).documents.front();
    motrack::MainWindow window(workspace, document);
    window.show();
    auto* canvas = window.findChild<QWidget*>("videoCanvas");
    auto* slider = window.findChild<QSlider*>("stepSlider");
    auto* marks = window.findChild<QTableWidget*>("marksTable");
    auto* play = window.findChild<QToolButton*>("playClip");
    auto* autoTracker = window.findChild<QAction*>("autoTracker");
    ASSERT_TRUE(canvas && slider && marks && play && autoTracker);
    const QString failed = "This video frame could not be decoded.";
    const auto shows = [&](const QString& text)
    {
        return QTest::qWaitFor([&] { return canvas->accessibleName() == text; });
    };
    // The window has the times of the first movie.
    ASSERT_TRUE(QTest::qWaitFor([&] { return static_cast<bool>(workspace->session().document(document).movieTimeline); }));
    slider->setValue(9);
    ASSERT_TRUE(shows("Frame 36"));
    slider->setValue(0);
    ASSERT_TRUE(shows("Frame 0"));
    EXPECT_EQ(marks->rowCount(), 1);

    // A new reader opens the other movie: one for the seek, and one that reads from the start.
    const auto useMovie = [&](bool next)
    {
        useOther = next;
        workspace->services()->clearFrames(document);
    };
    const auto expectOneRequest = [&](int before)
    {
        EXPECT_GT(opened.load(), before);
        const auto after = opened.load();
        EXPECT_LE(after - before, 2);
        QTest::qWait(300);
        EXPECT_EQ(opened.load(), after);
    };
    useMovie(true);
    auto before = opened.load();
    slider->setValue(2);
    ASSERT_TRUE(shows(failed));
    expectOneRequest(before);
    QTest::mouseClick(canvas, Qt::LeftButton, Qt::ShiftModifier, canvas->rect().center());
    EXPECT_EQ(marks->rowCount(), 1);

    // AutoTracker and playback stop at the next frame and do not request it again.
    for (const bool tracking : {true, false})
    {
        SCOPED_TRACE(tracking);
        useMovie(false);
        slider->setValue(0);
        ASSERT_TRUE(shows("Frame 0"));
        useMovie(true);
        before = opened.load();
        if (tracking)
        {
            ASSERT_TRUE(autoTracker->isEnabled());
            autoTracker->trigger();
        }
        else
            play->click();
        ASSERT_TRUE(QTest::qWaitFor(
            [&] { return canvas->accessibleName() == failed && !autoTracker->isChecked() && play->accessibleName() == "Play"; }));
        EXPECT_EQ(slider->value(), 1);
        expectOneRequest(before);
        EXPECT_EQ(marks->rowCount(), 1);
    }

    // Play at a frame without a picture asks for it once more, and does not pretend to play (#479).
    for (int click = 0; click < 2; ++click)
    {
        before = opened.load();
        play->click();
        ASSERT_TRUE(QTest::qWaitFor([&] { return play->accessibleName() == "Play"; }));
        EXPECT_EQ(canvas->accessibleName(), failed);
        EXPECT_EQ(slider->value(), 1);
        expectOneRequest(before);
        EXPECT_EQ(play->accessibleName(), "Play");
    }
    // If the frame can be read by then, playback goes on from there.
    useMovie(false);
    play->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return slider->value() >= 2; }));
    if (play->accessibleName() == "Pause") // It may have reached the end on a slow computer.
        play->click();
    EXPECT_EQ(play->accessibleName(), "Play");

    // With the right movie, the frame is shown again.
    slider->setValue(3);
    ASSERT_TRUE(shows("Frame 12"));
}

TEST_P(MovieReadErrors, TheWorkerOpensTheMovieNoMoreOftenThanItNeeds)
{
    int opened = 0;
    motrack::MovieWorker worker(0,
                                [&](const QString& path, VideoOrientation orientation)
                                {
                                    ++opened;
                                    return std::make_unique<VideoReader>(std::make_unique<FaultyFile>(path, m_Fault), orientation);
                                });
    motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                 .kind = motrack::WorkspaceJob::Frame,
                                                 .cancelled = std::make_shared<std::atomic_bool>(false)},
                                       .media = QUuid::createUuid(),
                                       .path = m_Path,
                                       .frame = FRAMES + 5,
                                       .orientation = VideoOrientation::Display,
                                       .timestamp = {},
                                       .archive = {}};
    // A frame behind the end: a reader that counted from the start is not replaced.
    for (int repeat = 0; repeat < 2; ++repeat)
    {
        EXPECT_TRUE(worker.readFrame(request).image.isNull());
        EXPECT_EQ(opened, 1);
    }

    // A request that is cancelled while it reads on behind a seek does not read from the start.
    request.token.document = QUuid::createUuid();
    request.frame = 5;
    request.timestamp = m_Good[5].presentationTime;
    ASSERT_EQ(worker.readFrame(request).image, m_Good[5].image); // Read in order.
    opened = 0;
    request.frame = 2;
    request.timestamp = m_Good[2].presentationTime;
    ASSERT_EQ(worker.readFrame(request).image, m_Good[2].image); // Behind the reader, so with a seek.
    if (opened != 0)
        GTEST_SKIP() << "The seek does not find its frame in this format, so the reader counts from the start.";
    request.frame = 30;
    request.timestamp = m_Good[30].presentationTime;
    int reads = 0;
    m_Fault->onRead = [&]
    {
        ++reads;
        request.token.cancelled->store(true);
    };
    EXPECT_TRUE(worker.readFrame(request).image.isNull());
    EXPECT_GT(reads, 0);
    EXPECT_EQ(opened, 0);
    m_Fault->onRead = {};
    request.token.cancelled = std::make_shared<std::atomic_bool>(false);
    EXPECT_EQ(worker.readFrame(request).image, m_Good[30].image);
    EXPECT_EQ(opened, 0); // The cancelled request left the reader usable.
}

TEST_P(MovieReadErrors, ASeekShowsNoFrameWithANearbyTime)
{
    for (const auto difference : {std::chrono::nanoseconds(-500us), std::chrono::nanoseconds(500us)})
    {
        SCOPED_TRACE(difference.count());
        // A new worker seeks, because the frame is far from the start.
        motrack::MovieWorker worker(0);
        ASSERT_TRUE(m_Good[38].presentationTime);
        motrack::MovieFrameRequest request{.token = {.document = QUuid::createUuid(),
                                                     .kind = motrack::WorkspaceJob::Frame,
                                                     .cancelled = std::make_shared<std::atomic_bool>(false)},
                                           .media = QUuid::createUuid(),
                                           .path = m_Path,
                                           .frame = 38,
                                           .orientation = VideoOrientation::Display,
                                           .timestamp = m_Good[38].presentationTime.transform([&](auto time) { return time + difference; }),
                                           .archive = {}};
        EXPECT_TRUE(worker.readFrame(request).image.isNull());
        request.timestamp = m_Good[38].presentationTime;
        EXPECT_EQ(worker.readFrame(request).image, m_Good[38].image);
    }
}

INSTANTIATE_TEST_SUITE_P(Formats,
                         MovieReadErrorsInNewData,
                         testing::Values(Movie{"AviMpeg4", "avi", "mpeg4", 0},
                                         Movie{"AviMpeg4BFrames", "avi", "mpeg4", 2},
                                         Movie{"MatroskaMpeg4", "matroska", "mpeg4", 0},
                                         Movie{"MovMpeg4FastStart", "mov", "mpeg4", 0, true},
                                         Movie{"Mp4Mpeg4BFramesFastStart", "mp4", "mpeg4", 2, true},
                                         Movie{"TransportStreamMpeg2", "mpegts", "mpeg2video", 2}),
                         [](const auto& test) { return std::string(test.param.name); });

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

// The checks of a movie's end (#415) read bytes that the demuxer has read before, so the faults above rarely reach
// them: these tests fail the checks' own reads.
TEST(MovieEndCheck, FileBytesSaysWhenAReadOrTheMoveBackFails)
{
    QTemporaryDir folder;
    ASSERT_TRUE(folder.isValid());
    const auto path = folder.filePath("bytes.bin");
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(QByteArray(1000, 'a')), 1000);
    }
    auto fault = std::make_shared<Fault>();
    FaultyFile file(path, fault);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));

    // A read stops where the check says the file ends, and the file goes back to where the reader left it.
    ASSERT_TRUE(file.seek(100));
    {
        motrack::detail::FileBytes bytes(file, 500);
        EXPECT_EQ(bytes.read(480, 50).size(), 20);
        EXPECT_TRUE(bytes.read(500, 10).isEmpty());
        EXPECT_FALSE(bytes.failed());
        EXPECT_TRUE(bytes.restore());
    }
    EXPECT_EQ(file.pos(), 100);

    // A read that fails, or that returns bytes with a file error, is a failed read; the file is not moved back.
    for (const std::optional<qint64> result : {std::optional<qint64>{}, std::optional<qint64>{5}})
    {
        fault->failReadsFrom = 600;
        fault->failedReadResult = result;
        motrack::detail::FileBytes bytes(file);
        EXPECT_TRUE(bytes.read(700, 10).isEmpty());
        EXPECT_TRUE(bytes.failed());
        EXPECT_TRUE(bytes.readFailed());
        EXPECT_TRUE(bytes.read(0, 10).isEmpty()) << "Nothing is read once a read failed.";
        EXPECT_FALSE(bytes.restore());
        fault->failReadsFrom.reset();
        file.unsetError();
    }

    // A move back that fails makes the file unreadable too.
    ASSERT_TRUE(file.seek(900));
    fault->refuseSeeksFrom = 800;
    motrack::detail::FileBytes bytes(file);
    EXPECT_EQ(bytes.read(10, 5).size(), 5);
    EXPECT_FALSE(bytes.readFailed());
    EXPECT_FALSE(bytes.restore());
}

TEST(MovieEndCheck, AFailedReadOfTheEndCheckIsAReadErrorAndNeverAnotherEnd)
{
    struct CutClip
    {
        const char* file;
        qint64 bytes;
    };
    // Cut clips of #415 whose checks read the container: AVI, ASF, MP4 and a transport stream.
    for (const auto clip : {CutClip{.file = "h264-avi.avi", .bytes = 7013},
                            CutClip{.file = "wmv2-asf.wmv", .bytes = 1000},
                            CutClip{.file = "h264-mp4-fragmented.mp4", .bytes = 1821},
                            CutClip{.file = "h264-ts.ts", .bytes = 2707}})
    {
        SCOPED_TRACE(clip.file);
        QTemporaryDir folder;
        ASSERT_TRUE(folder.isValid());
        QFile whole(QString::fromUtf8(MOTRACK_FIXTURES) + "/media/" + clip.file);
        ASSERT_TRUE(whole.open(QIODevice::ReadOnly));
        const auto path = folder.filePath(QString::fromUtf8(clip.file));
        {
            QFile cut(path);
            ASSERT_TRUE(cut.open(QIODevice::WriteOnly));
            ASSERT_EQ(cut.write(whole.read(clip.bytes)), clip.bytes);
        }

        auto clean = std::make_shared<Fault>();
        std::vector<motrack::MovieFrame> good;
        std::optional<motrack::MovieCut> goodCut;
        {
            VideoReader reader(std::make_unique<FaultyFile>(path, clean));
            good = readAll(reader);
            goodCut = reader.cut();
        }
        ASSERT_TRUE(goodCut);
        ASSERT_FALSE(good.empty());

        // Fail every read from one of the last ones on, which include the checks' reads after the demuxer's last.
        int errors = 0;
        for (const std::optional<qint64> result : {std::optional<qint64>{}, std::optional<qint64>{0}})
            for (int failing = std::max(1, clean->reads - 16); failing <= clean->reads; ++failing)
            {
                SCOPED_TRACE(failing);
                auto fault = std::make_shared<Fault>();
                fault->failedReadResult = result;
                fault->onRead = [fault = fault.get(), failing]
                {
                    if (fault->reads == failing)
                        fault->failReadsFrom = 0;
                };
                std::vector<motrack::MovieFrame> frames;
                std::optional<motrack::MovieCut> cut;
                bool failed = false;
                try
                {
                    VideoReader reader(std::make_unique<FaultyFile>(path, fault));
                    while (auto frame = reader.readNext())
                        frames.push_back(std::move(*frame));
                    cut = reader.cut();
                }
                catch (const motrack::VideoReadError&)
                {
                    failed = true;
                }
                // The frames that it gave are right, and it ends as the whole read ends or with an error.
                ASSERT_LE(frames.size(), good.size());
                for (std::size_t number = 0; number < frames.size(); ++number)
                {
                    EXPECT_EQ(frames[number].ordinal, good[number].ordinal);
                    EXPECT_EQ(frames[number].presentationTicks, good[number].presentationTicks);
                }
                if (failed)
                {
                    ++errors;
                    continue;
                }
                EXPECT_EQ(frames.size(), good.size());
                ASSERT_TRUE(cut);
                EXPECT_EQ(cut->reason, goodCut->reason);
                EXPECT_EQ(cut->framesKept, goodCut->framesKept);
                EXPECT_EQ(cut->framesDropped, goodCut->framesDropped);
            }
        EXPECT_GT(errors, 0);
    }
}

int main(int argc, char** argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const QApplication app(argc, argv);
    motrack::configureProcessLocale();
    // The displayed frame numbers follow QLocale.
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
