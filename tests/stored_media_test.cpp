// Media inside a version-8 project file (#467): the same results as from the media's own file, and never a wrong
// picture, a wrong end or a missing frame when the project file is damaged or changes.

#include "stored_media.hpp"

#include "container_fixture.hpp"
#include "envelope_fixture.hpp"
#include "faulty_movies.hpp"
#include "image_sequence.hpp"
#include "legacy_project.hpp"
#include "model/commands.hpp"
#include "movie_worker.hpp"
#include "native_envelope.hpp"
#include "native_file_writer.hpp"
#include "video_reader.hpp"
#include "video_reader_detail.hpp"

#include <QBuffer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageWriter>
#include <QTemporaryDir>
#include <QUuid>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif

namespace
{

using namespace motrack::test;
using motrack::ExpectedMedia;
using motrack::MediaFailure;
using motrack::MovieFrame;
using motrack::OpenedStoredMedia;
using motrack::StoredMedia;
using motrack::StoredMediaState;
using motrack::VideoOrientation;
using motrack::VideoReader;

constexpr qint64 MEDIA_BLOCK = motrack::MEDIA_BLOCK_BYTES;

struct NamedBytes
{
    QString name;
    QByteArray bytes;
};

/// What a test makes wrong, or different from the default.
struct Changes
{
    QUuid saveId = numbered(0);
    /// Changes the JSON, whose checksum then does not match.
    std::function<void(QByteArray&)> json;
    /// Changes the headers and contents after the positions are filled in.
    std::function<void(Zip&)> zip;
    /// This many zeros are the first media file.
    qint64 zerosBefore = 0;
    /// The last media file was left out by an earlier save. Only its record is there.
    bool leftOut = false;
};

/// A project file in a folder of its own.
struct Project
{
    std::unique_ptr<QTemporaryDir> folder = std::make_unique<QTemporaryDir>();
    QString path = folder->filePath("project.motrack");
    QUuid saveId = numbered(0);
    std::vector<ExpectedMedia> media;
    /// Where each media file starts in the project file.
    std::vector<qint64> positions;

    [[nodiscard]] OpenedStoredMedia open() const
    {
        return motrack::openStoredMedia(path, saveId, media);
    }
    /// Opens one media file.
    [[nodiscard]] std::unique_ptr<StoredMedia> open(std::size_t index) const
    {
        auto opened = motrack::openStoredMedia(path, saveId, {&media.at(index), 1});
        EXPECT_EQ(opened.state, StoredMediaState::SameVersion) << opened.refusal;
        return opened.media.empty() ? nullptr : std::move(opened.media.front());
    }
    /// Opens it through a file whose reads can fail. On every platform, this file can also be changed while it is open.
    [[nodiscard]] OpenedStoredMedia open(const std::shared_ptr<Fault>& fault) const
    {
        auto file = std::make_unique<FaultyFile>(path, fault);
        EXPECT_TRUE(file->open(QIODevice::ReadOnly));
        return motrack::detail::openStoredMedia(std::move(file), path, saveId, media);
    }
};

void setTime(const QString& path, int seconds)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    ASSERT_TRUE(file.setFileTime(QDateTime::fromSecsSinceEpoch(1'700'000'000 + seconds), QFileDevice::FileModificationTime));
}

/// Writes a project file with these media files, in this order.
void writeProject(Project& project, const std::vector<NamedBytes>& files, const Changes& changes = {})
{
    motrack::NativeEnvelope envelope;
    envelope.saveId = changes.saveId;
    Zip zip{.members = {member("save", changes.saveId.toByteArray(QUuid::WithoutBraces))}};
    if (changes.zerosBefore > 0)
    {
        motrack::MediaRecord zeros{.size = changes.zerosBefore, .digest = {}, .blocks = {}};
        const auto last = ((changes.zerosBefore - 1) % MEDIA_BLOCK) + 1;
        zeros.blocks =
            sha256(QByteArray(MEDIA_BLOCK, '\0')).repeated(motrack::mediaBlockCount(zeros.size) - 1) + sha256(QByteArray(last, '\0'));
        zeros.digest = motrack::mediaDigest(zeros.size, zeros.blocks);
        envelope.media.push_back(zeros);
        zip.members.push_back(member("media/0", "", Descriptor::LongSigned, static_cast<quint64>(zeros.size)));
    }
    project.media.clear();
    for (const auto& file : files)
    {
        const auto index = static_cast<int>(envelope.media.size());
        envelope.media.push_back(recordOf(file.bytes));
        zip.members.push_back(member("media/" + QByteArray::number(index), file.bytes, Descriptor::ShortSigned));
        project.media.push_back({.record = envelope.media.back(), .name = file.name});
    }
    if (changes.leftOut)
    {
        envelope.media.back() = motrack::mediaLeftOut(envelope.media.back());
        zip.members.pop_back();
    }
    std::vector<int> stored;
    for (int index = 0; std::cmp_less(index, envelope.media.size()); ++index)
        stored.push_back(index);
    envelope.sources = {{.groupId = {},
                         .archive = {},
                         .experiments = {{.id = numbered(1), .member = {}, .body = {{"media", QJsonObject{}}}, .stored = stored}},
                         .problem = {}}};
    auto json = motrack::writeNativeEnvelope(envelope);
    if (changes.json)
        changes.json(json);
    zip.members.push_back(member("project.json", json));
    zip = seal(std::move(zip));
    project.positions.clear();
    qint64 position = 0;
    for (const auto& item : zip.members)
    {
        const auto start = position + 30 + item.local.name.size() + item.local.extra.size();
        if (item.central.name.startsWith("media/") && item.zeros == 0)
            project.positions.push_back(start);
        position += static_cast<qint64>(localBytes(item));
    }
    if (changes.zip)
        changes.zip(zip);
    const auto device = write(zip);
    {
        QFile file(project.path);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Truncate));
        ASSERT_TRUE(file.resize(device->length));
        for (const auto& [at, bytes] : device->pieces)
        {
            ASSERT_TRUE(file.seek(at));
            ASSERT_EQ(file.write(bytes), bytes.size());
        }
    }
    setTime(project.path, 0);
}

/// Changes one byte and nothing else that shows it, not even the time.
void damage(const Project& project, qint64 position)
{
    {
        QFile file(project.path);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        char byte = 0;
        ASSERT_TRUE(file.seek(position));
        ASSERT_TRUE(file.getChar(&byte));
        ASSERT_TRUE(file.seek(position));
        ASSERT_TRUE(file.putChar(static_cast<char>(byte ^ 0x10)));
    }
    setTime(project.path, 0);
}

QByteArray bytesOf(const QString& path)
{
    QFile file(path);
    EXPECT_TRUE(file.open(QIODevice::ReadOnly)) << path.toStdString();
    return file.readAll();
}

QString fixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + '/' + name;
}

/// Other media, so that the tested one has data before and after it, and does not start at a round position.
NamedBytes other(char value)
{
    return {.name = "other.avi", .bytes = QByteArray(MEDIA_BLOCK + 12'345, value)};
}

void expectSameFrame(const MovieFrame& frame, const MovieFrame& good)
{
    EXPECT_EQ(frame.ordinal, good.ordinal);
    EXPECT_EQ(frame.presentationTime, good.presentationTime);
    EXPECT_EQ(frame.presentationTicks, good.presentationTicks);
    EXPECT_EQ(frame.timeDerived, good.timeDerived);
    EXPECT_EQ(frame.contradictsDerived, good.contradictsDerived);
    EXPECT_EQ(frame.image, good.image);
}

void expectSameCut(const std::optional<motrack::MovieCut>& cut, const std::optional<motrack::MovieCut>& good)
{
    ASSERT_EQ(cut.has_value(), good.has_value());
    if (cut && good)
    {
        EXPECT_EQ(cut->reason, good->reason);
        EXPECT_EQ(cut->framesKept, good->framesKept);
        EXPECT_EQ(cut->framesDropped, good->framesDropped);
    }
}

/// Reads both to the end.
void expectSameRest(VideoReader& stored, VideoReader& own)
{
    const auto frames = readAll(stored);
    const auto good = readAll(own);
    ASSERT_EQ(frames.size(), good.size());
    for (std::size_t number = 0; number < frames.size(); ++number)
        expectSameFrame(frames[number], good[number]);
    expectSameCut(stored.cut(), own.cut());
    EXPECT_EQ(stored.failure(), MediaFailure::None);
}

using Open = std::function<std::unique_ptr<VideoReader>()>;

std::string refusalOf(const Open& open)
{
    try
    {
        static_cast<void>(open());
    }
    catch (const motrack::VideoError& error)
    {
        return error.what();
    }
    return {};
}

void expectSameMovie(const Open& openStored, const Open& openOwn)
{
    const auto refusal = refusalOf(openOwn);
    ASSERT_EQ(refusalOf(openStored), refusal);
    if (!refusal.empty())
        return;
    auto own = openOwn();
    auto stored = openStored();
    EXPECT_EQ(stored->timeBase(), own->timeBase());
    ASSERT_NO_FATAL_FAILURE(expectSameRest(*stored, *own));

    const std::atomic_bool running{false};
    own = openOwn();
    stored = openStored();
    const auto good = motrack::buildMovieIndex(*own, running);
    const auto index = motrack::buildMovieIndex(*stored, running);
    EXPECT_EQ(index.frameCount, good.frameCount);
    EXPECT_EQ(index.frameTimes, good.frameTimes);
    EXPECT_EQ(index.presentationTimes, good.presentationTimes);
    EXPECT_EQ(index.timeBase, good.timeBase);
    EXPECT_EQ(index.derivedTimes, good.derivedTimes);
    EXPECT_EQ(index.untimedFrames, good.untimedFrames);
    EXPECT_EQ(index.knownTimes, good.knownTimes);
    expectSameCut(index.cut, good.cut);

    // Forwards and backwards.
    const auto count = good.presentationTimes.size();
    for (std::size_t step = 0; step < count; step += 1 + (count / 10))
    {
        const auto time = good.presentationTimes[(step * 7) % count];
        SCOPED_TRACE(testing::Message() << "seek to " << time.count() << " ns");
        ASSERT_EQ(stored->seekTo(time), own->seekTo(time));
        ASSERT_NO_FATAL_FAILURE(expectSameRest(*stored, *own));
    }
}

TEST(StoredMediaMovie, EveryClipGivesTheSameResultsAsItsOwnFile)
{
    QStringList paths{fixture("vfr.mp4")};
    for (const auto* folder : {"media", "read-errors"})
        for (const auto& file : QDir(fixture(folder)).entryInfoList(QDir::Files, QDir::Name))
            if (file.suffix() != "md" && file.fileName() != "SHA256SUMS")
                paths.push_back(file.filePath());
    ASSERT_GT(paths.size(), 35);
    std::vector<NamedBytes> files{other('a')};
    QTemporaryDir folder;
    std::vector<QString> own{{}};
    for (const auto& path : paths)
    {
        const auto bytes = bytesOf(path);
        // Each clip also without its end. Most formats then have a cut, and the others are refused.
        for (const auto size : {bytes.size(), bytes.size() * 3 / 4})
        {
            const auto name = QFileInfo(path).fileName();
            const auto copy = folder.filePath(QString::number(own.size()) + name);
            QFile file(copy);
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(bytes.first(size)), size);
            own.push_back(copy);
            files.push_back({.name = name, .bytes = bytes.first(size)});
        }
    }
    files.push_back(other('b'));
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, files));
    for (std::size_t index = 1; index < own.size(); ++index)
        for (const auto orientation : {VideoOrientation::Display, VideoOrientation::Encoded})
        {
            SCOPED_TRACE(testing::Message() << own[index].toStdString() << ", orientation " << static_cast<int>(orientation));
            expectSameMovie([&] { return std::make_unique<VideoReader>(project.open(index), orientation); },
                            [&] { return std::make_unique<VideoReader>(own[index], orientation); });
        }
}

/// Movies of several blocks. An AVI has its index at the end, and so has an MP4 without `fastStart`.
class StoredMediaMovies : public testing::TestWithParam<Movie>
{
  protected:
    void SetUp() override
    {
        m_Path = m_Folder.filePath("movie");
        // While it opens an MPEG stream, FFmpeg reads much of it, and always the last 250,000 bytes. Only in a longer movie
        // are some blocks first read later.
        const std::string_view muxer(GetParam().muxer);
        const int frames = muxer == "mpeg" ? 4 * FRAMES : muxer == "mpegts" ? 2 * FRAMES : FRAMES;
        ASSERT_NO_THROW(writeMovie(m_Path, GetParam(), frames));
        m_Size = QFileInfo(m_Path).size();
        m_Blocks = motrack::mediaBlockCount(m_Size);
        ASSERT_GE(m_Blocks, 3);
        VideoReader reader(m_Path);
        m_Good = readAll(reader);
        ASSERT_EQ(m_Good.size(), static_cast<std::size_t>(frames));
        ASSERT_NO_FATAL_FAILURE(writeProject(m_Project, {other('a'), {.name = "movie", .bytes = bytesOf(m_Path)}, other('b')}));
    }

    [[nodiscard]] motrack::MovieFrameRequest request(int number, QUuid document) const
    {
        return {
            .token = {.document = document, .kind = motrack::WorkspaceJob::Frame, .cancelled = std::make_shared<std::atomic_bool>(false)},
            .media = document,
            .path = m_Project.path,
            .frame = number,
            .orientation = VideoOrientation::Display,
            .timestamp = m_Good[static_cast<std::size_t>(number)].presentationTime,
            .archive = {}};
    }

    QTemporaryDir m_Folder;
    QString m_Path;
    qint64 m_Size = 0;
    qint64 m_Blocks = 0;
    std::vector<MovieFrame> m_Good;
    Project m_Project;
};

TEST_P(StoredMediaMovies, GiveTheSameResultsAsTheirOwnFile)
{
    expectSameMovie([&] { return std::make_unique<VideoReader>(m_Project.open(1)); },
                    [&] { return std::make_unique<VideoReader>(m_Path); });
}

TEST_P(StoredMediaMovies, EveryDamagedBlockGivesTheRightFramesAndThenAnError)
{
    const std::atomic_bool running{false};
    int framesBeforeDamage = 0;
    int rightFrames = 0;
    int failedFrames = 0;
    for (qint64 block = 0; block < m_Blocks; ++block)
    {
        SCOPED_TRACE(testing::Message() << "block " << block << " of " << m_Blocks);
        const auto start = block * MEDIA_BLOCK;
        const auto end = (std::min)(start + MEDIA_BLOCK, m_Size);
        const std::array places{start, (start + end) / 2, end - 1};
        const auto position = m_Project.positions[1] + places.at(static_cast<std::size_t>(block % 3));
        ASSERT_NO_FATAL_FAILURE(damage(m_Project, position));

        // In order.
        std::size_t number = 0;
        bool opened = false;
        bool failed = false;
        try
        {
            VideoReader reader(m_Project.open(1));
            opened = true;
            while (const auto frame = reader.readNext())
            {
                ASSERT_LT(number, m_Good.size());
                expectSameFrame(*frame, m_Good[number]);
                ++number;
            }
        }
        catch (const motrack::VideoReadError& error)
        {
            failed = true;
            EXPECT_EQ(error.failure(), MediaFailure::Damaged);
            EXPECT_EQ(error.frame(), opened ? std::optional<std::uint64_t>(number) : std::nullopt);
        }
        EXPECT_TRUE(failed);
        framesBeforeDamage += static_cast<int>(number);

        // The index has no part of the movie, and the reader knows why.
        if (opened)
        {
            VideoReader reader(m_Project.open(1));
            EXPECT_EQ(motrack::buildMovieIndex(reader, running).frameCount, 0);
            EXPECT_EQ(reader.failure(), MediaFailure::Damaged);
            EXPECT_THROW((void)reader.seekTo(std::chrono::nanoseconds(0)), motrack::VideoReadError);
            EXPECT_THROW((void)reader.readNext(), motrack::VideoReadError);
        }

        // With jumps. After an error, the other frames can still be shown.
        motrack::MovieWorker worker(0,
                                    [this](const QString& /*path*/, VideoOrientation orientation)
                                    { return std::make_unique<VideoReader>(m_Project.open(1), orientation); });
        const auto document = QUuid::createUuid();
        const auto last = static_cast<int>(m_Good.size()) - 1;
        for (const int frame : {0, last, last / 2, (last / 2) + 1, 5, last * 3 / 4, 0, last - 1})
        {
            const auto result = worker.readFrame(request(frame, document));
            EXPECT_EQ(result.request.frame, frame);
            if (result.image.isNull())
            {
                ++failedFrames;
                EXPECT_EQ(result.failure, MediaFailure::Damaged) << frame;
                EXPECT_EQ(worker.decoderCount(), 0U);
            }
            else
            {
                ++rightFrames;
                EXPECT_EQ(result.failure, MediaFailure::None) << frame;
                EXPECT_EQ(result.image, m_Good[static_cast<std::size_t>(frame)].image) << frame;
            }
        }
        worker.clearAll();                                    // On Windows, nobody can write to a file that a reader has open.
        ASSERT_NO_FATAL_FAILURE(damage(m_Project, position)); // Repairs it.
    }
    EXPECT_GT(framesBeforeDamage, 0);
    EXPECT_GT(rightFrames, 0);
    EXPECT_GT(failedFrames, 0);
    VideoReader repaired(m_Project.open(1));
    VideoReader own(m_Path);
    expectSameRest(repaired, own);
}

/// The picture that a reader finds with a seek and nothing else.
QImage soughtImage(const Project& project, std::chrono::nanoseconds time)
{
    try
    {
        VideoReader reader(project.open(1));
        if (reader.seekTo(time))
            while (const auto frame = reader.readNext())
                if (frame->presentationTime == time)
                    return frame->image;
    }
    catch (const motrack::VideoError&)
    {
        return {};
    }
    return {};
}

TEST_P(StoredMediaMovies, AFreshWorkerShowsEveryReadableFrame)
{
    int afterDamage = 0;
    for (qint64 block = 0; block < m_Blocks; ++block)
    {
        const auto position = m_Project.positions[1] + (block * MEDIA_BLOCK) + 9;
        ASSERT_NO_FATAL_FAILURE(damage(m_Project, position));
        bool failedBefore = false;
        for (int number = 0; std::cmp_less(number, m_Good.size()); number += number < 40 ? 1 : 9)
        {
            SCOPED_TRACE(testing::Message() << "block " << block << " of " << m_Blocks << ", frame " << number);
            int tried = 0;
            int opened = 0;
            motrack::MovieWorker worker(0,
                                        [&](const QString& /*path*/, VideoOrientation orientation)
                                        {
                                            ++tried;
                                            auto reader = std::make_unique<VideoReader>(m_Project.open(1), orientation);
                                            ++opened;
                                            return reader;
                                        });
            const auto& good = m_Good[static_cast<std::size_t>(number)];
            const auto asked = request(number, QUuid::createUuid());
            const auto result = worker.readFrame(asked);
            EXPECT_LE(tried, 2);
            EXPECT_TRUE(opened > 0 || tried == 1); // A movie that does not open is not opened again.
            const bool foundWithSeek = opened == 2;
            if (result.image.isNull())
            {
                failedBefore = true;
                EXPECT_EQ(result.failure, MediaFailure::Damaged);
                EXPECT_EQ(worker.decoderCount(), 0U);
                EXPECT_TRUE(soughtImage(m_Project, good.presentationTime.value_or(std::chrono::nanoseconds(-1))).isNull());
                continue;
            }
            EXPECT_EQ(result.failure, MediaFailure::None);
            EXPECT_EQ(result.image, good.image);
            afterDamage += failedBefore && number < 33 ? 1 : 0;
            // The next frame comes from the same reader, or it has the damage.
            if (std::cmp_less(number + 1, m_Good.size()))
            {
                const auto next = worker.readFrame(request(number + 1, asked.token.document));
                if (!next.image.isNull())
                {
                    EXPECT_EQ(next.image, m_Good[static_cast<std::size_t>(number) + 1].image);
                    if (foundWithSeek)
                        EXPECT_EQ(opened, 2);
                }
                else
                    EXPECT_EQ(next.failure, MediaFailure::Damaged);
            }
        }
        ASSERT_NO_FATAL_FAILURE(damage(m_Project, position)); // Repairs it.
    }
    // While FFmpeg opens an MPEG stream, it reads all of these frames. So it does not open if one of them is damaged.
    const bool stream = std::string_view(GetParam().muxer).starts_with("mpeg");
    EXPECT_EQ(afterDamage > 0, !stream);
}

/// Reading on from a failing drive helps nobody, and an ordinary movie file is never damaged.
TEST_P(StoredMediaMovies, AFailedReadIsNotTriedAgainWithASeek)
{
    for (const bool stored : {false, true})
        for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once})
        {
            SCOPED_TRACE(testing::Message() << "stored " << stored << ", kind " << static_cast<int>(kind));
            const auto fault = std::make_shared<Fault>();
            int opened = 0;
            motrack::MovieWorker worker(0,
                                        [&](const QString& /*path*/, VideoOrientation orientation)
                                        {
                                            ++opened;
                                            if (stored)
                                                return std::make_unique<VideoReader>(std::move(m_Project.open(fault).media.at(1)),
                                                                                     orientation);
                                            return std::make_unique<VideoReader>(std::make_unique<FaultyFile>(m_Path, fault), orientation);
                                        });
            const auto document = QUuid::createUuid();
            ASSERT_FALSE(worker.readFrame(request(0, document)).image.isNull());
            ASSERT_EQ(opened, 1);
            // The drive fails at the next read, whatever it is.
            fault->kind = kind;
            fault->size = std::numeric_limits<qint64>::max() / 2;
            fault->armed = true;
            int number = 1;
            auto result = worker.readFrame(request(number, document));
            while (!result.image.isNull() && number < 30)
                result = worker.readFrame(request(++number, document));
            EXPECT_TRUE(result.image.isNull());
            EXPECT_EQ(result.failure, MediaFailure::Unreadable);
            EXPECT_EQ(opened, 1);
        }
}

/// The reader counts from 0 again after a seek, so it does not know the frame's number in the movie.
TEST_P(StoredMediaMovies, AnErrorAfterASeekNamesNoFrame)
{
    const auto fault = std::make_shared<Fault>();
    auto opened = m_Project.open(fault);
    ASSERT_EQ(opened.media.size(), 3U);
    VideoReader reader(std::move(opened.media[1]));
    ASSERT_TRUE(reader.readNext());
    ASSERT_TRUE(reader.seekTo(m_Good[0].presentationTime.value_or(std::chrono::nanoseconds(0))));
    fault->failReadsFrom = 0;
    try
    {
        while (reader.readNext())
        {
        }
        ADD_FAILURE() << "The movie ended.";
    }
    catch (const motrack::VideoReadError& error)
    {
        EXPECT_EQ(error.failure(), MediaFailure::Unreadable);
        EXPECT_EQ(error.frame(), std::nullopt);
    }
}

TEST_P(StoredMediaMovies, AFailedReadIsNeitherDamageNorTheEnd)
{
    int failures = 0;
    for (const auto kind : {Fault::Kind::Permanent, Fault::Kind::Once, Fault::Kind::Partial})
        for (qint64 block = 0; block < m_Blocks; ++block)
        {
            SCOPED_TRACE(testing::Message() << "kind " << static_cast<int>(kind) << ", block " << block);
            const auto fault = std::make_shared<Fault>();
            auto opened = m_Project.open(fault);
            ASSERT_EQ(opened.media.size(), 3U);
            fault->kind = kind;
            fault->block = m_Project.positions[1] + (block * MEDIA_BLOCK) + 100;
            fault->armed = true;
            std::size_t number = 0;
            try
            {
                VideoReader reader(std::move(opened.media[1]));
                while (const auto frame = reader.readNext())
                {
                    ASSERT_LT(number, m_Good.size());
                    expectSameFrame(*frame, m_Good[number++]);
                }
                ADD_FAILURE() << "The movie ended.";
            }
            catch (const motrack::VideoReadError& error)
            {
                ++failures;
                EXPECT_EQ(error.failure(), MediaFailure::Unreadable);
            }
        }
    EXPECT_EQ(failures, 3 * m_Blocks);
}

INSTANTIATE_TEST_SUITE_P(Formats,
                         StoredMediaMovies,
                         testing::Values(Movie{"AviMpeg4BFrames", "avi", "mpeg4", 2},
                                         Movie{"MatroskaMpeg4", "matroska", "mpeg4", 0},
                                         Movie{"Mp4Mpeg4BFrames", "mp4", "mpeg4", 2},
                                         Movie{"MovMpeg4FastStart", "mov", "mpeg4", 0, true},
                                         Movie{"ProgramStreamMpeg2", "mpeg", "mpeg2video", 2},
                                         Movie{"TransportStreamMpeg2", "mpegts", "mpeg2video", 2}),
                         [](const auto& test) { return std::string(test.param.name); });

/// A file of zeros, so it takes little space. The table of its blocks has one value.
TEST(StoredMediaMovie, AMovieBeyondFourGibGivesTheSameResults)
{
#ifdef _WIN32
    GTEST_SKIP() << "Windows would write 4 GiB of zeros, because QFile makes no sparse files there.";
#else
    constexpr qint64 ZEROS = (qint64{1} << 32) + 5;
    Project project;
    QFile probe(project.path);
    ASSERT_TRUE(probe.open(QIODevice::WriteOnly));
    if (!probe.resize(ZEROS))
        GTEST_SKIP() << "The file system of the temporary folder refuses a file of this size: " << probe.errorString().toStdString();
    probe.close();
    struct stat used = {};
    ASSERT_EQ(::stat(QFile::encodeName(project.path).constData(), &used), 0);
    if (used.st_blocks > 2048) // Of 512 bytes.
        GTEST_SKIP() << "The file system of the temporary folder has no sparse files, so the test would need 4 GiB.";
    const auto path = fixture("media/h264-mp4-bframes.mp4");
    ASSERT_NO_FATAL_FAILURE(
        writeProject(project, {{.name = "h264-mp4-bframes.mp4", .bytes = bytesOf(path)}, other('b')}, {.zerosBefore = ZEROS}));
    ASSERT_GT(project.positions[0], ZEROS);
    expectSameMovie([&] { return std::make_unique<VideoReader>(project.open(0)); }, [&] { return std::make_unique<VideoReader>(path); });
#endif
}

TEST(StoredMedia, ReadsExactlyItsOwnBytes)
{
    const std::vector<qint64> sizes{1, 2, MEDIA_BLOCK - 1, MEDIA_BLOCK, MEDIA_BLOCK + 1, (2 * MEDIA_BLOCK) + 7};
    std::vector<NamedBytes> files;
    files.reserve(sizes.size());
    for (const auto size : sizes)
        files.push_back({.name = "media", .bytes = mediaBytes(size)});
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, files));
    auto opened = project.open();
    ASSERT_EQ(opened.state, StoredMediaState::SameVersion);
    EXPECT_EQ(opened.saveId, project.saveId);
    ASSERT_EQ(opened.media.size(), sizes.size());
    for (std::size_t index = 0; index < sizes.size(); ++index)
    {
        auto& media = *opened.media[index];
        const auto size = sizes[index];
        const auto& bytes = files[index].bytes;
        EXPECT_EQ(media.size(), size);
        EXPECT_EQ(media.name(), "media");
        for (const qint64 start :
             {qint64{0}, MEDIA_BLOCK - 2, MEDIA_BLOCK, (2 * MEDIA_BLOCK) - 1, size - 1, size, size + 5, size + MEDIA_BLOCK})
            for (const qint64 count : {qint64{1}, qint64{3}, MEDIA_BLOCK, 4 * MEDIA_BLOCK})
            {
                SCOPED_TRACE(testing::Message() << "size " << size << ", " << count << " bytes from " << start);
                ASSERT_TRUE(media.seek(start));
                EXPECT_EQ(media.read(count),
                          bytes.sliced((std::min)(start, size)).first((std::min)(count, (std::max)(size - start, qint64{0}))));
            }
        EXPECT_EQ(media.failure(), MediaFailure::None);
        EXPECT_FALSE(media.isSequential());
        EXPECT_FALSE(media.isWritable());
    }
}

/// FFmpeg asks for the size and for positions behind the end.
TEST(StoredMedia, GivesFFmpegItsOwnSizeAndEnd)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {other('a'), {.name = "bytes", .bytes = "0123456789"}, other('b')}));
    motrack::detail::MovieSource source{.file = project.open(1), .size = 10};
    std::array<std::uint8_t, 8> buffer{};
    const auto read = [&]
    {
        return motrack::detail::readBytes(&source, buffer.data(), static_cast<int>(buffer.size()));
    };
    EXPECT_EQ(motrack::detail::seekBytes(&source, 0, AVSEEK_SIZE), 10);
    EXPECT_EQ(read(), 8);
    EXPECT_EQ(read(), 2);
    EXPECT_EQ(buffer[1], '9');
    EXPECT_EQ(read(), AVERROR_EOF);
    EXPECT_EQ(source.endFound, 10);
    EXPECT_EQ(motrack::detail::seekBytes(&source, 1000, SEEK_SET), 1000);
    EXPECT_EQ(read(), AVERROR_EOF);
    EXPECT_EQ(motrack::detail::seekBytes(&source, -1, SEEK_SET), AVERROR(EINVAL));
    EXPECT_EQ(motrack::detail::seekBytes(&source, 8, SEEK_SET), 8);
    EXPECT_EQ(read(), 2);
    EXPECT_FALSE(source.failed);
    EXPECT_FALSE(source.grewPastEnd);
}

TEST(StoredMedia, KeepsAFewBlocksForAllMediaOfOneFile)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(
        project,
        {{.name = "first", .bytes = mediaBytes(3 * MEDIA_BLOCK)}, {.name = "second", .bytes = mediaBytes((2 * MEDIA_BLOCK) + 1)}}));
    const auto fault = std::make_shared<Fault>();
    const auto opened = project.open(fault);
    ASSERT_EQ(opened.media.size(), 2U);
    const auto readsFor = [&](std::size_t media, qint64 block)
    {
        const auto before = fault->reads;
        EXPECT_TRUE(opened.media[media]->seek((block * MEDIA_BLOCK) + 1));
        EXPECT_EQ(opened.media[media]->read(10).size(), 10);
        return fault->reads - before;
    };
    static_assert(motrack::MAX_KEPT_MEDIA_BLOCKS == 4);
    // Four blocks of both media files fit.
    for (const bool kept : {false, true})
    {
        EXPECT_EQ(readsFor(0, 0) == 0, kept);
        EXPECT_EQ(readsFor(0, 1) == 0, kept);
        EXPECT_EQ(readsFor(1, 0) == 0, kept);
        EXPECT_EQ(readsFor(1, 1) == 0, kept);
    }
    // A fifth one replaces the one that was used longest ago, which is not the one that was read first.
    EXPECT_EQ(readsFor(0, 0), 0);
    EXPECT_GT(readsFor(0, 2), 0);
    EXPECT_EQ(readsFor(0, 0), 0);
    EXPECT_GT(readsFor(0, 1), 0);
}

TEST(StoredMedia, TheFirstFailureIsFinalForItsMediaOnly)
{
    Project project;
    const auto bytes = mediaBytes((2 * MEDIA_BLOCK) + 5);
    const auto second = mediaBytes(1000);
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "first", .bytes = bytes}, {.name = "second", .bytes = second}}));
    for (const auto kind : {Fault::Kind::Once, Fault::Kind::Seek, Fault::Kind::Partial})
    {
        SCOPED_TRACE(static_cast<int>(kind));
        const auto fault = std::make_shared<Fault>();
        const auto opened = project.open(fault);
        ASSERT_EQ(opened.media.size(), 2U);
        auto& media = *opened.media[0];
        EXPECT_EQ(media.read(10), bytes.first(10));
        fault->kind = kind;
        fault->block = project.positions[0] + MEDIA_BLOCK;
        fault->armed = true;
        // The read starts in a good block.
        ASSERT_TRUE(media.seek(MEDIA_BLOCK - 5));
        std::array<char, 20> buffer{};
        EXPECT_EQ(media.read(buffer.data(), 20), -1);
        EXPECT_EQ(fault->hits, 1);
        EXPECT_EQ(media.failure(), MediaFailure::Unreadable);
        // The drive works again, but this media stays failed, also for the block that was kept.
        fault->armed = false;
        for (const qint64 start : {qint64{0}, MEDIA_BLOCK, bytes.size()})
        {
            ASSERT_TRUE(media.seek(start));
            EXPECT_EQ(media.read(buffer.data(), 1), -1) << start;
        }
        EXPECT_EQ(opened.media[1]->readAll(), second);
        EXPECT_EQ(opened.media[1]->failure(), MediaFailure::None);
        EXPECT_EQ(project.open(0)->readAll(), bytes);
    }
}

TEST(StoredMedia, DamagedRecordsAndEntriesDamageOnlyTheirMedia)
{
    const auto first = mediaBytes(MEDIA_BLOCK + 5);
    const auto movie = bytesOf(fixture("media/mpeg4-avi.avi"));
    const auto digit = [](QByteArray& json, qsizetype at)
    {
        json[at] = json.at(at) == '0' ? '1' : '0';
    };
    const std::vector<std::pair<const char*, Changes>> cases{
        {"digest", {.json = [&](QByteArray& json) { digit(json, json.indexOf(recordOf(movie).digest.toHex())); }}},
        {"table", {.json = [&](QByteArray& json) { digit(json, json.indexOf(recordOf(movie).blocks.toHex())); }}},
        {"no table", {.json = [&](QByteArray& json) { json.replace(recordOf(movie).blocks.toHex(), "0"); }}},
        {"local header", {.zip = [](Zip& zip) { zip.members[2].local.signature ^= 1U; }}},
        {"descriptor", {.zip = [](Zip& zip) { zip.members[2].descriptor[4] = static_cast<char>(zip.members[2].descriptor[4] ^ 1); }}}};
    for (const auto& [name, changes] : cases)
    {
        SCOPED_TRACE(name);
        Project project;
        ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "first", .bytes = first}, {.name = "movie.avi", .bytes = movie}}, changes));
        auto opened = project.open();
        EXPECT_EQ(opened.state, StoredMediaState::Damaged);
        EXPECT_EQ(opened.saveId, project.saveId);
        EXPECT_EQ(opened.refusal, "");
        ASSERT_EQ(opened.media.size(), 2U);
        EXPECT_EQ(opened.media[0]->readAll(), first);
        EXPECT_EQ(opened.media[0]->failure(), MediaFailure::None);
        EXPECT_EQ(opened.media[1]->failure(), MediaFailure::Damaged);
        EXPECT_EQ(opened.media[1]->size(), movie.size());
        EXPECT_EQ(opened.media[1]->name(), "movie.avi");
        try
        {
            const VideoReader reader(std::move(opened.media[1]));
            ADD_FAILURE() << "The movie opened.";
        }
        catch (const motrack::VideoReadError& error)
        {
            EXPECT_EQ(error.failure(), MediaFailure::Damaged);
            EXPECT_EQ(error.frame(), std::nullopt);
        }
        // Without the damaged media, there is nothing to report.
        EXPECT_EQ(motrack::openStoredMedia(project.path, project.saveId, {project.media.data(), 1}).state, StoredMediaState::SameVersion);
        // In another version, nobody can say that the damaged record is for the same media. An entry is another case.
        const auto newVersion = motrack::openStoredMedia(project.path, numbered(9), project.media);
        const bool damagedEntry = changes.zip != nullptr;
        EXPECT_EQ(newVersion.state, damagedEntry ? StoredMediaState::Damaged : StoredMediaState::Changed);
        EXPECT_EQ(newVersion.media.size(), damagedEntry ? 2U : 0U);
        EXPECT_EQ(newVersion.saveId, project.saveId);
    }
}

/// The wrong digest is the one of other media, which is fine.
TEST(StoredMedia, ADamagedRecordNeverGivesOtherMedia)
{
    const QByteArray first(1000, 'a');
    const QByteArray second(1000, 'b');
    for (const bool wrongTable : {false, true})
    {
        SCOPED_TRACE(wrongTable);
        const auto change = [&](QByteArray& json)
        {
            if (wrongTable)
                json.replace(recordOf(second).blocks.toHex(), QByteArray(64, '0'));
            json.replace(recordOf(second).digest.toHex(), recordOf(first).digest.toHex());
        };
        Project project;
        ASSERT_NO_FATAL_FAILURE(
            writeProject(project, {{.name = "first", .bytes = first}, {.name = "second", .bytes = second}}, {.json = change}));
        QFile file(project.path);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        const auto directory = motrack::readContainerDirectory(file);
        const auto envelope = motrack::readNativeEnvelope(motrack::readContainerProject(file, directory), directory).envelope;
        file.close();
        ASSERT_EQ(envelope.media[1].digest, envelope.media[0].digest);
        ASSERT_EQ(envelope.media[1].damage, motrack::MediaDamage::Record);
        const std::array expected{ExpectedMedia{.record = envelope.media[0], .name = "first"},
                                  ExpectedMedia{.record = envelope.media[1], .name = "second"}};
        // Also if the file has another version.
        for (const auto& saveId : {project.saveId, numbered(9)})
        {
            const auto opened = motrack::openStoredMedia(project.path, saveId, expected);
            EXPECT_EQ(opened.state, StoredMediaState::Damaged);
            ASSERT_EQ(opened.media.size(), 2U);
            EXPECT_EQ(opened.media[0]->readAll(), first);
            EXPECT_EQ(opened.media[1]->failure(), MediaFailure::Damaged);
            EXPECT_EQ(opened.media[1]->readAll(), QByteArray());
        }
    }
}

/// The record of media that could not be read when the project opened is right, so another try finds the media.
TEST(StoredMedia, MediaThatCouldNotBeReadIsLookedUpAgain)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = "bytes"}}));
    project.media[0].record.damage = motrack::MediaDamage::Unreadable;
    EXPECT_EQ(project.open(0)->readAll(), "bytes");
}

TEST(StoredMedia, OneFailedReadWhileOpeningIsNeverDamage)
{
    Project project;
    const std::vector<NamedBytes> files{{.name = "first", .bytes = mediaBytes(MEDIA_BLOCK + 5)}, {.name = "second", .bytes = "bytes"}};
    ASSERT_NO_FATAL_FAILURE(writeProject(project, files));
    const auto clean = std::make_shared<Fault>();
    ASSERT_EQ(project.open(clean).state, StoredMediaState::SameVersion);
    enum class Way : std::uint8_t
    {
        NoResult,
        NothingAndError,
        WrongByteAndError,
        EarlyEnd,
        Seek
    };
    for (const auto way : {Way::NoResult, Way::NothingAndError, Way::WrongByteAndError, Way::EarlyEnd, Way::Seek})
    {
        int withOthers = 0;
        const int first = way == Way::Seek ? 0 : 1;
        const int last = way == Way::Seek ? clean->reads - 1 : clean->reads;
        for (int failing = first; failing <= last; ++failing)
        {
            SCOPED_TRACE(testing::Message() << "way " << static_cast<int>(way) << ", read " << failing << " of " << clean->reads);
            const auto fault = std::make_shared<Fault>();
            fault->kind = way == Way::Seek ? Fault::Kind::Seek : Fault::Kind::Shorter;
            fault->armed = way == Way::Seek && failing == 0;
            fault->onRead = [way, failing, fault = fault.get()]
            {
                const bool now = fault->reads == failing;
                if (way == Way::EarlyEnd || way == Way::Seek)
                {
                    fault->armed = now;
                    return;
                }
                fault->failReadsFrom = now ? std::optional<qint64>(0) : std::nullopt;
                if (way != Way::NoResult)
                    fault->failedReadResult = way == Way::WrongByteAndError ? 1 : 0;
            };
            const auto opened = project.open(fault);
            EXPECT_EQ(fault->hits + fault->failedReads, 1);
            EXPECT_EQ(opened.state, StoredMediaState::Unreadable);
            if (opened.media.empty())
            {
                EXPECT_NE(opened.refusal, "");
                continue;
            }
            // Only the header or descriptor of one media file.
            ++withOthers;
            ASSERT_EQ(opened.media.size(), 2U);
            EXPECT_EQ(opened.saveId, project.saveId);
            const std::size_t bad = opened.media[0]->failure() == MediaFailure::None ? 1 : 0;
            EXPECT_EQ(opened.media[bad]->failure(), MediaFailure::Unreadable);
            EXPECT_EQ(opened.media[bad]->size(), files[bad].bytes.size());
            EXPECT_EQ(opened.media[1 - bad]->readAll(), files[1 - bad].bytes);
            EXPECT_EQ(project.open().state, StoredMediaState::SameVersion);
        }
        // A header and a descriptor for each. The seek to the first descriptor is not tested, because the one to the empty
        // extra fields comes first.
        EXPECT_EQ(withOthers, way == Way::Seek ? 3 : 4);
    }
}

/// The damage that was found is certain, and protects the file.
TEST(StoredMedia, DamageComesBeforeAFailedRead)
{
    Project project;
    const auto wrongHeader = [](Zip& zip)
    {
        zip.members[2].local.signature ^= 1U;
    };
    ASSERT_NO_FATAL_FAILURE(
        writeProject(project, {{.name = "a", .bytes = "first"}, {.name = "b", .bytes = "second"}}, {.zip = wrongHeader}));
    const auto fault = std::make_shared<Fault>();
    fault->kind = Fault::Kind::Once;
    fault->block = project.positions[0] - 10;
    fault->size = 1;
    fault->armed = true;
    const auto opened = project.open(fault);
    EXPECT_EQ(fault->hits, 1);
    EXPECT_EQ(opened.state, StoredMediaState::Damaged);
    ASSERT_EQ(opened.media.size(), 2U);
    EXPECT_EQ(opened.media[0]->failure(), MediaFailure::Unreadable);
    EXPECT_EQ(opened.media[1]->failure(), MediaFailure::Damaged);
    // The failed read is no matter for other media.
    fault->armed = true;
    auto file = std::make_unique<FaultyFile>(project.path, fault);
    ASSERT_TRUE(file->open(QIODevice::ReadOnly));
    const auto other = motrack::detail::openStoredMedia(std::move(file), project.path, project.saveId, {&project.media[1], 1});
    EXPECT_EQ(fault->hits, 2);
    EXPECT_EQ(other.state, StoredMediaState::Damaged);
}

TEST(StoredMedia, AnEarlyEndIsAFailedRead)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = mediaBytes(MEDIA_BLOCK + 5)}}));
    const auto fault = std::make_shared<Fault>();
    const auto opened = project.open(fault);
    ASSERT_EQ(opened.media.size(), 1U);
    fault->kind = Fault::Kind::Shorter;
    fault->block = project.positions[0] + 100;
    fault->armed = true;
    char byte = 0;
    EXPECT_EQ(opened.media[0]->read(&byte, 1), -1);
    EXPECT_EQ(fault->hits, 2); // The bytes before the end, and then nothing.
    EXPECT_EQ(opened.media[0]->failure(), MediaFailure::Unreadable);
}

TEST(StoredMedia, AnotherKindOfFileIsNotADamagedProject)
{
    const auto overwrite = [](const Project& project, const QByteArray& bytes)
    {
        QFile file(project.path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(file.write(bytes), bytes.size());
    };
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = QByteArray(1000, 'a')}}));
    const auto whole = bytesOf(project.path);
    auto wrongStart = whole;
    wrongStart.replace(0, 60, QByteArray(60, 'x'));
    for (const auto& [bytes, state] : {std::pair(QByteArray(R"({"format":"MoTrack","version":7})"), StoredMediaState::Changed),
                                       std::pair(bytesOf(fixture("movie.trk")), StoredMediaState::Changed),
                                       std::pair(QByteArray(), StoredMediaState::Changed),
                                       std::pair(whole.chopped(5), StoredMediaState::Damaged),
                                       std::pair(wrongStart, StoredMediaState::Damaged)})
    {
        SCOPED_TRACE(bytes.first((std::min)(bytes.size(), qsizetype{40})).toStdString());
        ASSERT_NO_FATAL_FAILURE(overwrite(project, bytes));
        const auto opened = project.open();
        EXPECT_EQ(opened.state, state);
        EXPECT_TRUE(opened.saveId.isNull());
        EXPECT_NE(opened.refusal, "");
        EXPECT_TRUE(opened.media.empty());
    }
}

/// Another program writes while the file is opened.
TEST(StoredMedia, AChangeWhileOpeningIsNotDamage)
{
    const auto write = [](const Project& project, qint64 position, const QByteArray& content, int seconds)
    {
        {
            QFile file(project.path);
            ASSERT_TRUE(file.open(QIODevice::ReadWrite));
            ASSERT_TRUE(file.seek(position < 0 ? file.size() + position : position));
            ASSERT_EQ(file.write(content), content.size());
        }
        setTime(project.path, seconds);
    };
    constexpr qint64 SAVE_POSITION = 34; // Behind the first local header, whose name is "save".
    const auto clean = std::make_shared<Fault>();
    Project first;
    ASSERT_NO_FATAL_FAILURE(writeProject(first, {{.name = "media", .bytes = "bytes"}}));
    ASSERT_EQ(first.open(clean).state, StoredMediaState::SameVersion);
    const auto changeAtRead = [&](int number, const Changes& changes, const std::function<void(const Project&)>& change)
    {
        Project project;
        EXPECT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = "bytes"}}, changes));
        const auto fault = std::make_shared<Fault>();
        fault->onRead = [&, fault = fault.get()]
        {
            if (fault->reads == number)
                change(project);
        };
        auto opened = project.open(fault);
        EXPECT_GE(fault->reads, number);
        return opened;
    };
    // The end of the file, and with it the directory. Only the first read shows that.
    auto opened = changeAtRead(1, {}, [&](const Project& project) { write(project, -5, "xxxxx", 5); });
    EXPECT_EQ(opened.state, StoredMediaState::Changed);
    EXPECT_NE(opened.refusal, "");
    EXPECT_TRUE(opened.saveId.isNull());
    opened = changeAtRead(1, {}, [&](const Project& project) { write(project, -5, "xxxxx", 0); });
    EXPECT_EQ(opened.state, StoredMediaState::Damaged); // Nothing else shows it.

    // The last read is the one of `project.json`.
    const auto last = clean->reads;
    const auto breakJson = [&](const Project& project)
    {
        write(project, bytesOf(project.path).indexOf(R"({"checksum)"), "xxxxx", 0);
    };
    opened = changeAtRead(last, {}, breakJson);
    EXPECT_EQ(opened.state, StoredMediaState::Damaged);
    EXPECT_EQ(opened.saveId, numbered(0));
    opened = changeAtRead(last,
                          {},
                          [&](const Project& project)
                          {
                              breakJson(project);
                              write(project, SAVE_POSITION, numbered(5).toByteArray(QUuid::WithoutBraces), 0);
                          });
    EXPECT_EQ(opened.state, StoredMediaState::Changed);
    EXPECT_NE(opened.refusal, "");

    // Only the media seems to be damaged. Its descriptor is not read then, so there is one read less.
    const Changes wrongHeader{.zip = [](Zip& zip) { zip.members[1].local.signature ^= 1U; }};
    opened = changeAtRead(last - 1, wrongHeader, [](const Project&) {});
    EXPECT_EQ(opened.state, StoredMediaState::Damaged);
    EXPECT_EQ(opened.media.size(), 1U);
    opened = changeAtRead(last - 1, wrongHeader, [](const Project& project) { setTime(project.path, 5); });
    EXPECT_EQ(opened.state, StoredMediaState::Changed);
    EXPECT_TRUE(opened.media.empty());
}

TEST(StoredMedia, TheMediaOfAnUnverifiedProjectIsRead)
{
    Project project;
    const auto change = [](QByteArray& json)
    {
        const auto at = json.indexOf(R"("checksum":")") + 12;
        json[at] = json.at(at) == '0' ? '1' : '0';
    };
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = "bytes"}}, {.json = change}));
    EXPECT_EQ(project.open(0)->readAll(), "bytes");
}

TEST(StoredMedia, SaysIfTheFileHasAnotherVersion)
{
    const auto bytes = mediaBytes(MEDIA_BLOCK + 5);
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = bytes}}));
    const auto expected = project.media;
    const auto open = [&]
    {
        return motrack::openStoredMedia(project.path, project.saveId, expected);
    };
    // The same media at another place. The position comes from the new version.
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {other('a'), {.name = "new name", .bytes = bytes}}, {.saveId = numbered(5)}));
    auto opened = open();
    EXPECT_EQ(opened.state, StoredMediaState::NewVersion);
    EXPECT_EQ(opened.saveId, numbered(5));
    ASSERT_EQ(opened.media.size(), 1U);
    EXPECT_EQ(opened.media[0]->readAll(), bytes);
    EXPECT_EQ(opened.media[0]->name(), "media");
    // With this, the new version can be protected if its media is damaged.
    const auto now = motrack::readNativeContents(project.path);
    ASSERT_TRUE(now && opened.newContents);
    EXPECT_EQ(opened.newContents, *now);
    EXPECT_EQ(now->saveId, numbered(5));
    opened.media.clear(); // On Windows, nobody can write to the open file.

    // Other media, with another and with the same save ID. The second file has media of the same size.
    for (const auto& [content, saveId] : {std::pair(QByteArray("other"), numbered(5)),
                                          std::pair(QByteArray(bytes.size(), 'x'), numbered(5)),
                                          std::pair(QByteArray(bytes.size(), 'x'), numbered(0))})
    {
        ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = content}}, {.saveId = saveId}));
        opened = open();
        EXPECT_EQ(opened.state, StoredMediaState::Changed);
        EXPECT_EQ(opened.saveId, saveId);
        EXPECT_TRUE(opened.media.empty());
        EXPECT_FALSE(opened.newContents);
    }

    // The media was left out, but its record is still there.
    for (const auto& saveId : {numbered(5), numbered(0)})
    {
        ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = bytes}}, {.saveId = saveId, .leftOut = true}));
        opened = open();
        EXPECT_EQ(opened.refusal, "");
        EXPECT_EQ(opened.state, StoredMediaState::Changed);
        EXPECT_TRUE(opened.media.empty());
    }

    // Other media has a damaged record in the same version, but its size shows that it is not the expected media.
    const auto wrongDigest = [](QByteArray& json)
    {
        json.replace(recordOf("other").digest.toHex(), QByteArray(64, '0'));
    };
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = "other"}}, {.json = wrongDigest}));
    opened = open();
    EXPECT_EQ(opened.state, StoredMediaState::Changed);
    EXPECT_TRUE(opened.media.empty());

    // Only a part of the expected media.
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = bytes}}, {.saveId = numbered(5)}));
    const std::array two{expected[0], ExpectedMedia{.record = recordOf("other"), .name = "other"}};
    opened = motrack::openStoredMedia(project.path, project.saveId, two);
    EXPECT_EQ(opened.state, StoredMediaState::Changed);
    EXPECT_TRUE(opened.media.empty());

    // A version that this build refuses.
    const auto newer = [](QByteArray& json)
    {
        json.replace(R"("version":8)", R"("version":9)");
    };
    for (const auto& [saveId, state] :
         {std::pair(numbered(5), StoredMediaState::Changed), std::pair(numbered(0), StoredMediaState::Damaged)})
    {
        ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = bytes}}, {.saveId = saveId, .json = newer}));
        opened = open();
        EXPECT_EQ(opened.state, state);
        EXPECT_EQ(opened.saveId, saveId);
        EXPECT_NE(opened.refusal, "");
    }
}

TEST(StoredMedia, SaysWhyAFileCannotBeUsed)
{
    const QTemporaryDir folder;
    const std::array expected{ExpectedMedia{.record = recordOf("bytes"), .name = "media"}};
    const auto open = [&](const QString& path)
    {
        return motrack::openStoredMedia(path, numbered(0), expected);
    };
    EXPECT_EQ(open(folder.filePath("missing")).state, StoredMediaState::Unreadable);
    EXPECT_EQ(open(folder.path()).state, StoredMediaState::Unreadable);
#ifndef Q_OS_WIN
    // Opening a pipe would wait for ever.
    const auto pipe = folder.filePath("pipe");
    ASSERT_EQ(::mkfifo(QFile::encodeName(pipe).constData(), 0600), 0);
    EXPECT_EQ(open(pipe).state, StoredMediaState::Unreadable);
#endif

    // A size that contradicts the directory, and an empty entry, which no record can have.
    Project project;
    const auto size = [](QByteArray& json)
    {
        json.replace(R"("size":"5")", R"("size":"6")");
    };
    const std::vector<NamedBytes> files{{.name = "media", .bytes = "bytes"}};
    ASSERT_NO_FATAL_FAILURE(writeProject(project, files, {.json = size}));
    EXPECT_EQ(project.open().state, StoredMediaState::Damaged);
    ASSERT_NO_FATAL_FAILURE(writeProject(project,
                                         files,
                                         {.zip = [](Zip& zip)
                                          {
                                              zip.members[1] = member("media/0", "");
                                              zip = seal(std::move(zip));
                                          }}));
    EXPECT_EQ(project.open().state, StoredMediaState::Damaged);

    // The drive fails at the directory.
    ASSERT_NO_FATAL_FAILURE(writeProject(project, files));
    const auto fault = std::make_shared<Fault>();
    fault->failReadsFrom = 0;
    fault->failedReadResult = 0;
    const auto failed = project.open(fault);
    EXPECT_EQ(failed.state, StoredMediaState::Unreadable);
    EXPECT_TRUE(failed.media.empty());
}

/// What changes while the file is open. It is opened with QFile here, so that other programs can write on Windows too.
TEST(StoredMedia, SaysIfTheFileChangedWhileItWasRead)
{
    const auto bytes = mediaBytes((2 * MEDIA_BLOCK) + 5);
    const auto overwrite = [](const Project& project, qint64 position, const QByteArray& content)
    {
        QFile file(project.path);
        ASSERT_TRUE(file.open(QIODevice::ReadWrite));
        ASSERT_TRUE(file.seek(position));
        ASSERT_EQ(file.write(content), content.size());
    };
    constexpr qint64 SAVE_POSITION = 34; // Behind the first local header, whose name is "save".
    struct Case
    {
        const char* name;
        std::function<void(const Project&)> change; ///< Besides a damaged byte.
        MediaFailure failure;
    };
    const std::vector<Case> cases{
        {.name = "nothing else", .change = [](const Project&) {}, .failure = MediaFailure::Damaged},
        {.name = "time", .change = [](const Project& project) { setTime(project.path, 5); }, .failure = MediaFailure::Changed},
        {.name = "size",
         .change =
             [&](const Project& project)
         {
             overwrite(project, QFileInfo(project.path).size(), "x");
             setTime(project.path, 0);
         },
         .failure = MediaFailure::Changed},
        {.name = "save ID",
         .change =
             [&](const Project& project)
         {
             overwrite(project, SAVE_POSITION, numbered(5).toByteArray(QUuid::WithoutBraces));
             setTime(project.path, 0);
         },
         .failure = MediaFailure::Changed},
#ifndef Q_OS_WIN // There, a file that QFile has open cannot be renamed.
        {.name = "another file",
         .change =
             [](const Project& project)
         {
             ASSERT_TRUE(QFile::rename(project.path, project.path + ".old"));
             ASSERT_TRUE(QFile::copy(project.path + ".old", project.path));
             setTime(project.path, 0);
         },
         .failure = MediaFailure::Changed},
        {.name = "no file",
         .change = [](const Project& project) { ASSERT_TRUE(QFile::rename(project.path, project.path + ".old")); },
         .failure = MediaFailure::Changed}
#endif
    };
    for (const auto& item : cases)
    {
        SCOPED_TRACE(item.name);
        Project project;
        ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = bytes}}));
        const auto opened = project.open(std::make_shared<Fault>());
        ASSERT_EQ(opened.media.size(), 1U);
        auto& media = *opened.media[0];
        EXPECT_EQ(media.read(10), bytes.first(10));
        ASSERT_NO_FATAL_FAILURE(damage(project, project.positions[0] + MEDIA_BLOCK));
        ASSERT_NO_FATAL_FAILURE(item.change(project));
        // The block that was already checked is still right.
        EXPECT_EQ(media.read(10), bytes.sliced(10, 10));
        EXPECT_EQ(media.failure(), MediaFailure::None);
        ASSERT_TRUE(media.seek(MEDIA_BLOCK));
        char byte = 0;
        EXPECT_EQ(media.read(&byte, 1), -1);
        EXPECT_EQ(media.failure(), item.failure);
    }
}

TEST(StoredMedia, AFileThatGetsShorterHasChanged)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = mediaBytes(3 * MEDIA_BLOCK)}}));
    const auto opened = project.open(std::make_shared<Fault>());
    ASSERT_EQ(opened.media.size(), 1U);
    ASSERT_TRUE(QFile::resize(project.path, project.positions[0] + MEDIA_BLOCK + 10));
    EXPECT_EQ(opened.media[0]->read(MEDIA_BLOCK).size(), MEDIA_BLOCK);
    char byte = 0;
    EXPECT_EQ(opened.media[0]->read(&byte, 1), -1);
    EXPECT_EQ(opened.media[0]->failure(), MediaFailure::Changed);
}

/// The block was wrong twice, so the message must not depend on a later error. But if it cannot be read the second time, nobody
/// knows whether it is damaged.
TEST(StoredMedia, ASaveIdThatCannotBeReadAgainShowsNoChange)
{
    for (const int goodReads : {1, 2})
    {
        SCOPED_TRACE(goodReads);
        Project project;
        ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = mediaBytes(MEDIA_BLOCK)}}));
        const auto fault = std::make_shared<Fault>();
        const auto opened = project.open(fault);
        ASSERT_EQ(opened.media.size(), 1U);
        ASSERT_NO_FATAL_FAILURE(damage(project, project.positions[0]));
        fault->onRead = [fault = fault.get(), last = fault->reads + goodReads]
        {
            if (fault->reads > last)
            {
                fault->failReadsFrom = 0;
                fault->failedReadResult = 0;
            }
        };
        char byte = 0;
        EXPECT_EQ(opened.media[0]->read(&byte, 1), -1);
        EXPECT_EQ(fault->failedReads, 1);
        EXPECT_EQ(opened.media[0]->failure(), goodReads == 1 ? MediaFailure::Unreadable : MediaFailure::Damaged);
        EXPECT_EQ(opened.media[0]->damage()->has_value(), goodReads == 2);
    }
}

TEST(StoredMedia, AReaderKeepsTheOldFileWhenItIsReplaced)
{
    const auto path = fixture("media/mpeg4-avi.avi");
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "movie.avi", .bytes = bytesOf(path)}}));
    auto media = project.open(0);
    ASSERT_TRUE(QFile::rename(project.path, project.path + ".old"));
    Project next;
    ASSERT_NO_FATAL_FAILURE(writeProject(next, {{.name = "movie.avi", .bytes = "another movie"}}, {.saveId = numbered(5)}));
    ASSERT_TRUE(QFile::copy(next.path, project.path));
    VideoReader reader(std::move(media));
    VideoReader own(path);
    expectSameRest(reader, own);
    EXPECT_EQ(project.open().state, StoredMediaState::Changed);
}

#ifdef Q_OS_WIN
TEST(StoredMedia, OnWindowsNobodyCanWriteToTheOpenFile)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = "bytes"}}));
    {
        const auto media = project.open(0);
        QFile writer(project.path);
        EXPECT_FALSE(writer.open(QIODevice::ReadWrite));
        QFile reader(project.path);
        EXPECT_TRUE(reader.open(QIODevice::ReadOnly));
        EXPECT_EQ(media->readAll(), "bytes");
    }
    QFile writer(project.path);
    ASSERT_TRUE(writer.open(QIODevice::ReadWrite));
    EXPECT_EQ(project.open().state, StoredMediaState::InUse);
}
#endif

TEST(StoredMedia, OpeningStopsWhenItIsCancelled)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "media", .bytes = "bytes"}}));
    const auto clean = std::make_shared<Fault>();
    ASSERT_EQ(project.open(clean).state, StoredMediaState::SameVersion);
    ASSERT_GT(clean->reads, 3);
    for (int last = 0; last <= clean->reads; ++last)
    {
        SCOPED_TRACE(last);
        std::atomic_bool cancelled{last == 0};
        const auto fault = std::make_shared<Fault>();
        fault->onRead = [&]
        {
            cancelled = fault->reads == last;
        };
        auto file = std::make_unique<FaultyFile>(project.path, fault);
        ASSERT_TRUE(file->open(QIODevice::ReadOnly));
        EXPECT_THROW((void)motrack::detail::openStoredMedia(std::move(file), project.path, project.saveId, project.media, &cancelled),
                     motrack::ProjectError);
        EXPECT_EQ(fault->reads, last);
    }
}

TEST(StoredMedia, ACancelledIndexIsNoFailure)
{
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, {{.name = "movie.avi", .bytes = bytesOf(fixture("media/mpeg4-avi.avi"))}}));
    VideoReader reader(project.open(0));
    EXPECT_EQ(motrack::buildMovieIndex(reader, true).frameCount, 0);
    EXPECT_EQ(reader.failure(), MediaFailure::None);
    EXPECT_TRUE(reader.readNext());
}

/// A picture with a different value in each row and column.
QImage picture(int width, int height, int seed)
{
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            image.setPixel(x, y, qRgb((x * 7 + seed) & 255, (y * 5) & 255, ((x * y) + (seed * 31)) & 255));
    return image;
}

QByteArray encoded(const QImage& image, const char* format)
{
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    QImageWriter writer(&buffer, format);
    EXPECT_TRUE(writer.write(image)) << format;
    return bytes;
}

std::vector<std::shared_ptr<StoredMedia>> shared(std::vector<std::unique_ptr<StoredMedia>> media)
{
    return {std::make_move_iterator(media.begin()), std::make_move_iterator(media.end())};
}

TEST(StoredMediaImages, EveryFormatAndNameGivesTheSamePictureAsItsOwnFile)
{
    std::vector<NamedBytes> files;
    int shown = 0;
    for (const auto& format : QImageWriter::supportedImageFormats())
        for (const auto& suffix : {QString::fromLatin1(format), QString("png"), QString("jpg"), QString("pdf"), QString()})
            files.push_back({.name = QString::number(files.size()) + (suffix.isEmpty() ? QString() : '.' + suffix),
                             .bytes = encoded(picture(40, 30, static_cast<int>(files.size())), format.constData())});
    files.push_back({.name = "text.png", .bytes = "This is no picture."});
    files.push_back({.name = "drawing.svg", .bytes = R"(<svg xmlns="http://www.w3.org/2000/svg" width="9" height="7"/>)"});
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project, files));
    std::vector<std::string> references;
    for (const auto& item : files)
    {
        references.push_back(item.name.toStdString());
        QFile file(project.folder->filePath(item.name));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(item.bytes), item.bytes.size());
    }
    const motrack::model::ClipTimeline clip{.firstFrame = 1, .stepSize = 2};
    const auto own = motrack::ImageSequence::open(project.path, clip, references);
    auto opened = project.open();
    const auto stored = motrack::ImageSequence::open(clip, shared(std::move(opened.media)));
    const motrack::model::ClipTimeline all;
    const auto ownAll = motrack::ImageSequence::open(project.path, all, references);
    const auto storedAll = motrack::ImageSequence::open(all, shared(project.open().media));
    if (!own || !stored || !ownAll || !storedAll)
        FAIL() << "A sequence did not open.";
    EXPECT_EQ(stored->stepCount(), own->stepCount());
    EXPECT_EQ(storedAll->stepCount(), ownAll->stepCount());
    for (const auto& [left, right] : {std::pair(*stored, *own), std::pair(*storedAll, *ownAll)})
        for (int step = -1; step <= left.stepCount(); ++step)
        {
            static_cast<void>(left.readStep(step)); // The second time, it is read from its start again.
            const auto frame = left.readStep(step);
            const auto good = right.readStep(step);
            ASSERT_EQ(frame.has_value(), good.has_value());
            if (!frame || !good)
                continue;
            SCOPED_TRACE(references[static_cast<std::size_t>(good->number)]);
            EXPECT_EQ(frame->number, good->number);
            EXPECT_EQ(frame->image, good->image);
            EXPECT_EQ(frame->failure, MediaFailure::None);
            shown += good->image.isNull() ? 0 : 1;
        }
    EXPECT_GT(shown, 20);
}

TEST(StoredMediaImages, ADamagedPictureIsAnErrorForItsFrameOnly)
{
    // Large pictures, so that Qt gets a good part of each one before the damage.
    for (const auto* format : {"bmp", "jpg", "png", "ppm"})
    {
        SCOPED_TRACE(format);
        std::vector<NamedBytes> files;
        std::vector<QImage> good;
        for (int number = 0; number < 3; ++number)
        {
            QImage noise(900, 700, QImage::Format_RGB32);
            std::uint32_t value = static_cast<std::uint32_t>(number) + 1;
            for (int y = 0; y < noise.height(); ++y)
                for (int x = 0; x < noise.width(); ++x)
                {
                    value = value * 1664525U + 1013904223U;
                    noise.setPixel(x, y, 0xff000000U | (value >> 8U));
                }
            const auto bytes = encoded(noise, format);
            ASSERT_GT(bytes.size(), MEDIA_BLOCK + 1000);
            good.push_back(QImage::fromData(bytes));
            files.push_back({.name = QString("picture%1.%2").arg(number).arg(format), .bytes = bytes});
        }
        Project project;
        ASSERT_NO_FATAL_FAILURE(writeProject(project, files));
        ASSERT_NO_FATAL_FAILURE(damage(project, project.positions[1] + MEDIA_BLOCK + 500));
        auto opened = project.open();
        EXPECT_EQ(opened.state, StoredMediaState::SameVersion); // The media is not read when it is opened.
        const auto sequence = motrack::ImageSequence::open({}, shared(std::move(opened.media)));
        ASSERT_TRUE(sequence);
        for (const int step : {0, 1, 2, 1, 0, 1})
        {
            const auto frame = sequence->readStep(step);
            if (!frame)
                FAIL() << "There is no step " << step;
            EXPECT_EQ(frame->number, step);
            EXPECT_EQ(frame->failure, step == 1 ? MediaFailure::Damaged : MediaFailure::None);
            EXPECT_EQ(frame->image, step == 1 ? QImage() : good[static_cast<std::size_t>(step)]);
        }
    }
}

TEST(StoredMediaImages, OneFileIsAMovieOrAPicture)
{
    const auto png = encoded(picture(8, 6, 1), "png");
    Project project;
    ASSERT_NO_FATAL_FAILURE(writeProject(project,
                                         {{.name = "movie.avi", .bytes = bytesOf(fixture("media/mpeg4-avi.avi"))},
                                          {.name = "picture", .bytes = png},
                                          {.name = "text.png", .bytes = "text"}}));
    const auto sequence = [&](std::size_t index)
    {
        return motrack::ImageSequence::open({}, std::vector<std::shared_ptr<StoredMedia>>{project.open(index)});
    };
    EXPECT_FALSE(sequence(0));
    const auto found = sequence(1);
    ASSERT_TRUE(found);
    EXPECT_EQ(found->readStep(0).value_or(motrack::ImageFrame{}).image, QImage::fromData(png));
    EXPECT_TRUE(sequence(2));
    EXPECT_FALSE(motrack::ImageSequence::open({}, std::vector<std::shared_ptr<StoredMedia>>()));
}

/// Saves local files in a new project, and then everything again from that project. Returns the second one.
void saveTwice(Project& project, const std::vector<QString>& paths)
{
    std::vector<motrack::StoredReference> references;
    motrack::NativeSave save;
    for (const auto& path : paths)
    {
        references.push_back({.media = static_cast<int>(references.size()), .name = path});
        save.media.emplace_back(motrack::LocalMedia{.path = path});
    }
    motrack::WorkspaceDocument document;
    document.project = motrack::model::resolveArchiveMedia({}, std::vector<std::string>(paths.size(), "old"));
    save.destination = project.path;
    save.sources.emplace_back(
        motrack::StandaloneToSave{.id = numbered(1), .document = document, .mediaProjectPath = {}, .inside = references});
    save.view.shown = {numbered(1)};
    const motrack::NativeWriteOptions options{.checkLocal = [](int, const QString&, QFileDevice&)
                                              { return motrack::LocalMediaAnswer::Same; },
                                              .readMediaBack = true,
                                              .progress = {}};
    for (const auto* name : {"first", "second"})
    {
        project.path = project.folder->filePath(name);
        QFile output(project.path);
        ASSERT_TRUE(output.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        const auto written = motrack::writeNativeFile(output, save, options);
        output.close(); // On Windows, no project opens while somebody can write to it.
        project.saveId = written.contents().saveId;
        project.media.clear();
        for (const auto& reference : written.experiments().at(0).stored.value_or(references))
        {
            project.media.push_back({.record = written.media().at(static_cast<std::size_t>(reference.media)), .name = reference.name});
        }
        auto opened = project.open();
        ASSERT_EQ(opened.state, StoredMediaState::SameVersion);
        save.media.clear();
        for (auto& media : opened.media)
        {
            save.media.emplace_back(motrack::MediaInProject{.media = std::move(media)});
        }
    }
}

TEST(StoredMediaWriter, SavedMoviesGiveTheSameResultsAsTheirOwnFiles)
{
    QTemporaryDir folder;
    const auto large = folder.filePath("large.mp4");
    ASSERT_NO_THROW(writeMovie(large, {.name = "", .muxer = "mp4", .encoder = "mpeg4", .bFrames = 2}));
    std::vector<QString> paths{large, fixture("vfr.mp4"), large};
    for (const auto& file : QDir(fixture("media")).entryInfoList(QDir::Files, QDir::Name))
        if (file.suffix() != "md" && file.fileName() != "SHA256SUMS")
            paths.push_back(file.filePath());
    Project project;
    ASSERT_NO_FATAL_FAILURE(saveTwice(project, paths));
    for (std::size_t index = 0; index < paths.size(); ++index)
    {
        SCOPED_TRACE(paths[index].toStdString());
        EXPECT_EQ(project.media[index].name, index == 2 ? "large (2).mp4" : QFileInfo(paths[index]).fileName());
        expectSameMovie([&] { return std::make_unique<VideoReader>(project.open(index)); },
                        [&] { return std::make_unique<VideoReader>(paths[index]); });
    }
}

TEST(StoredMediaWriter, SavedPicturesAreTheSame)
{
    QTemporaryDir folder;
    std::vector<QString> paths;
    for (int number = 0; number < 12; ++number)
    {
        // Two folders with the same names.
        ASSERT_TRUE(QDir(folder.path()).mkpath(number < 6 ? "one" : "two"));
        paths.push_back(folder.filePath(QString(number < 6 ? "one/%1.png" : "two/%1.png").arg(number % 6)));
        QFile file(paths.back());
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_GT(file.write(encoded(picture(40, 30, number), "png")), 0);
    }
    Project project;
    ASSERT_NO_FATAL_FAILURE(saveTwice(project, paths));
    EXPECT_EQ(project.media.at(6).name, "0 (2).png");
    const auto stored = motrack::ImageSequence::open({}, shared(project.open().media));
    ASSERT_TRUE(stored);
    ASSERT_EQ(stored->stepCount(), 12);
    for (int step = 0; step < 12; ++step)
        EXPECT_EQ(stored->readStep(step).value_or(motrack::ImageFrame{}).image, QImage(paths[static_cast<std::size_t>(step)]));
}

} // namespace
