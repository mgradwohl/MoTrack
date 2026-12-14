// Readers of stored media while their project is saved (#467): no frame is lost or wrong, the index is used again, and
// damage that is found later protects the file.

#include "faulty_movies.hpp"
#include "image_sequence.hpp"
#include "movie_worker.hpp"
#include "native_file_writer.hpp"
#include "native_set_fixture.hpp"
#include "native_set_input.hpp"
#include "native_set_save.hpp"
#include "protected_originals.hpp"
#include "replacement_calls.hpp"
#include "stored_media.hpp"
#include "stored_movie_index.hpp"
#include "workspace_services.hpp"
#include "workspace_session.hpp"
#include "workspace_sets.hpp"

#include <QBuffer>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using namespace motrack::test;
using motrack::DestinationCheck;
using motrack::MediaFailure;
using motrack::MovieFrame;
using motrack::MovieFrameRequest;
using motrack::NativeSaveOutcome;
using motrack::ProtectionAnswer;
using motrack::SaveOutcome;
using motrack::StoredDocumentMedia;
using motrack::StoredMediaDamage;
using motrack::StoredMediaPause;
using motrack::VideoOrientation;
using motrack::VideoReader;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;

constexpr qint64 MEDIA_BLOCK = motrack::MEDIA_BLOCK_BYTES;
using StoredPointer = std::shared_ptr<const StoredDocumentMedia>;

/// Returns when it is so. The time is only a limit for a test that fails.
bool soon(const std::function<bool()>& condition)
{
    return QTest::qWaitFor(condition, 20'000);
}

QByteArray noisePicture(int seed)
{
    QImage image(400, 300, QImage::Format_RGB32);
    auto value = static_cast<std::uint32_t>(seed) + 1;
    for (int y = 0; y < image.height(); ++y)
        for (int x = 0; x < image.width(); ++x)
        {
            value = value * 1664525U + 1013904223U;
            image.setPixel(x, y, 0xff000000U | (value >> 8U));
        }
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "bmp");
    return bytes;
}

/// The media of the test project, made once.
struct Media
{
    QByteArray movie;
    std::vector<MovieFrame> frames;
    std::vector<QByteArray> pictures;
};

const Media& media()
{
    static const auto made = []
    {
        Media result;
        const QTemporaryDir folder;
        const auto path = folder.filePath("movie.avi");
        writeMovie(path, {.name = "Avi", .muxer = "avi", .encoder = "mpeg4", .bFrames = 0});
        result.movie = readAll(path);
        VideoReader reader(path);
        result.frames = readAll(reader);
        for (int number = 0; number < 4; ++number)
            result.pictures.push_back(noisePicture(number));
        return result;
    }();
    return made;
}

enum Experiment : std::uint8_t
{
    MovieOne = 1,
    MovieTwo, ///< The same movie.
    Pictures
};

/// Writes a project with two experiments of one movie and one of four pictures.
void writeLesson(const QString& path, const QByteArray& movie = media().movie, const QByteArray& firstPicture = media().pictures.front())
{
    const QTemporaryDir folder;
    motrack::NativeSave save;
    const auto add = [&](const QString& name, const QByteArray& bytes)
    {
        writeAll(folder.filePath(name), bytes);
        save.media.emplace_back(motrack::LocalMedia{.path = folder.filePath(name)});
    };
    add("movie.avi", movie);
    const auto baseline = QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk";
    for (const int number : {MovieOne, MovieTwo})
    {
        auto document = motrack::importTrackerDocument(baseline);
        document.project = motrack::model::resolveArchiveMedia(std::move(document.project), {std::string("movie.avi")});
        save.sources.emplace_back(
            motrack::StandaloneToSave{.id = numbered(number),
                                      .document = std::move(document),
                                      .mediaProjectPath = baseline,
                                      .inside = std::vector<motrack::StoredReference>{{.media = 0, .name = "movie.avi"}}});
    }
    std::vector<motrack::StoredReference> references;
    std::vector<std::string> names;
    for (const auto& picture : media().pictures)
    {
        const auto name = QString("%1.bmp").arg(names.size());
        references.push_back({.media = static_cast<int>(save.media.size()), .name = name});
        names.push_back(name.toStdString());
        add(name, names.size() == 1 ? firstPicture : picture);
    }
    const auto linked = setFixture("linked-images.trk");
    auto document = motrack::importTrackerDocument(linked);
    document.project = motrack::model::resolveArchiveMedia(std::move(document.project), names);
    save.sources.emplace_back(motrack::StandaloneToSave{
        .id = numbered(Pictures), .document = std::move(document), .mediaProjectPath = linked, .inside = references});
    save.view = {.shown = {numbered(MovieOne), numbered(MovieTwo), numbered(Pictures)}, .selected = numbered(MovieOne)};
    save.destination = path;
    motrack::NativeWriteOptions options;
    options.checkLocal = [](int, const QString&, QFileDevice&)
    {
        return motrack::LocalMediaAnswer::Same;
    };
    QFile output(path);
    ASSERT_TRUE(output.open(QIODevice::ReadWrite | QIODevice::Truncate | QIODevice::Unbuffered));
    std::ignore = motrack::writeNativeFile(output, save, options);
}

const QByteArray& lessonBytes()
{
    static const auto bytes = []
    {
        const QTemporaryDir folder;
        writeLesson(folder.filePath("Lesson.motrack"));
        return readAll(folder.filePath("Lesson.motrack"));
    }();
    return bytes;
}

/// Changes one byte of some media, and nothing else that shows it.
void damage(const QString& path, const QByteArray& content, qint64 offset)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
    const auto time = file.fileTime(QFileDevice::FileModificationTime);
    const auto at = file.readAll().indexOf(content);
    ASSERT_GE(at, 0);
    char byte = 0;
    ASSERT_TRUE(file.seek(at + offset));
    ASSERT_TRUE(file.getChar(&byte));
    ASSERT_TRUE(file.seek(at + offset));
    ASSERT_TRUE(file.putChar(static_cast<char>(byte ^ 1)));
    ASSERT_TRUE(file.setFileTime(time, QFileDevice::FileModificationTime));
}

QUuid writtenId(const motrack::NativeSaveReport& report)
{
    return report.file ? report.file->contents().saveId : QUuid();
}

/// The project, open in a session. The test is its save worker.
struct Lesson
{
    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath();
    QString path = base + "/Lesson.motrack";
    QString elsewhere = base + "/Elsewhere.motrack";
    HookedCalls calls;
    motrack::WorkspaceSession session;
    motrack::WorkspaceSets& sets = session.sets();
    motrack::OpenedSet opened;

    Lesson()
    {
        writeAll(path, lessonBytes());
        auto prepared = motrack::prepareNativeSet(path, nullptr, session.files());
        opened = sets.adopt(prepared);
    }
    [[nodiscard]] QUuid document(int number) const
    {
        return opened.sources.at(static_cast<std::size_t>(number) - 1).documents.front();
    }
    [[nodiscard]] StoredPointer stored(int number) const
    {
        return session.storedMedia(document(number));
    }
    [[nodiscard]] motrack::SetSaveRequest begin(bool nameChosen = false)
    {
        auto request = sets.beginSave(opened.set, {.consent = {}, .nameChosen = nameChosen, .leaveOut = {}});
        if (!request)
            throw std::runtime_error("The save did not begin.");
        return *std::move(request);
    }
    motrack::NativeSaveReport write(const motrack::SetSaveRequest& request, const QString& to)
    {
        return motrack::detail::writeNativeSet(request, to, {}, calls);
    }
    motrack::NativeSaveReport save(const QString& to, NativeSaveOutcome expected = NativeSaveOutcome::Saved)
    {
        const auto request = begin(to != path);
        auto report = write(request, to);
        EXPECT_EQ(report.outcome, expected) << (report.problem ? report.problem->message : "");
        std::ignore = sets.completeSave(request, to, report);
        return report;
    }
    /// The drive does not replace the open file. `paused` runs when the readers are closed, before the next try.
    void blockReplacement(int times, std::function<void()> paused = {})
    {
        calls.answer = [this, times, paused = std::move(paused), tries = 0](const CallEvent& event) mutable -> std::optional<CallAnswer>
        {
            if (event.call != Call::Rename || event.path != path)
                return std::nullopt;
            ++tries;
            if (tries == 2 && paused)
                paused();
            return tries <= times ? std::optional(HookedCalls::failure(CallResult::Blocked)) : std::nullopt;
        };
    }
    [[nodiscard]] MovieFrameRequest request(int number, int frame, StoredPointer pointer = {}) const
    {
        return {.token = {.document = document(number),
                          .kind = motrack::WorkspaceJob::Frame,
                          .cancelled = std::make_shared<std::atomic_bool>(false)},
                .media = document(number),
                .path = {},
                .frame = frame,
                .orientation = VideoOrientation::Display,
                .timestamp = media().frames.at(static_cast<std::size_t>(frame)).presentationTime,
                .archive = {},
                .stored = pointer ? std::move(pointer) : stored(number)};
    }
    void expectFrame(motrack::MovieWorker& worker, int frame, StoredPointer pointer = {}) const
    {
        const auto result = worker.readFrame(request(MovieOne, frame, std::move(pointer)));
        EXPECT_EQ(result.failure, MediaFailure::None);
        EXPECT_FALSE(result.damage);
        EXPECT_EQ(result.image, media().frames.at(static_cast<std::size_t>(frame)).image) << "frame " << frame;
    }
    /// The movie of an experiment, and a look at where it is read from.
    struct Reader
    {
        std::unique_ptr<VideoReader> movie;
        const motrack::StoredMedia* device;
    };
    [[nodiscard]] Reader reader(int number, const QUuid& owner) const
    {
        auto result = motrack::openStoredMedia(*stored(number), owner);
        if (result.media.empty())
            throw std::runtime_error("The movie did not open.");
        const auto* const device = result.media.front().get();
        return {.movie = std::make_unique<VideoReader>(std::move(result.media.front())), .device = device};
    }
    /// Damages the movie in the second half of it. The second time repairs it. Windows does not allow it while a reader has
    /// the file open.
    qint64 damageMovie(const QString& file)
    {
        const StoredMediaPause pause(file);
        const auto offset = media().movie.size() / 2;
        damage(file, media().movie.first(offset), offset);
        return offset / MEDIA_BLOCK;
    }
    /// What a worker finds there.
    [[nodiscard]] StoredMediaDamage foundDamage(const StoredPointer& pointer = {}) const
    {
        motrack::MovieWorker worker;
        for (int frame = 0; frame < FRAMES; ++frame)
            if (const auto result = worker.readFrame(request(MovieOne, frame, pointer)); result.damage)
                return *result.damage;
        throw std::runtime_error("No damage was found.");
    }
};

/// The local header of some media, from the start of its content.
qint64 localHeader(const QByteArray& content)
{
    const auto at = lessonBytes().indexOf(content);
    return lessonBytes().lastIndexOf("PK\x03\x04", at) - at;
}

/// A file of which one byte cannot be read for a while.
class UnreadableFile final : public QFile
{
  public:
    UnreadableFile(const QString& path, qint64 position, std::shared_ptr<std::atomic_bool> armed)
        : QFile(path), m_Position(position), m_Armed(std::move(armed))
    {}

  protected:
    qint64 readData(char* data, qint64 size) override
    {
        if (*m_Armed && pos() <= m_Position && pos() + size > m_Position)
        {
            setErrorString("The drive does not answer.");
            return -1;
        }
        return QFile::readData(data, size);
    }

  private:
    qint64 m_Position;
    std::shared_ptr<std::atomic_bool> m_Armed;
};

/// Stops whoever comes to it first, until the test lets it go on.
class Gate
{
  public:
    void arm()
    {
        m_Armed = true;
    }
    void pass()
    {
        if (m_Armed.exchange(false))
        {
            m_Reached = true;
            while (!m_Open)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    [[nodiscard]] bool isReached() const
    {
        return m_Reached;
    }
    void open()
    {
        m_Open = true;
    }

  private:
    std::atomic_bool m_Armed;
    std::atomic_bool m_Reached;
    std::atomic_bool m_Open;
};

/// Stored media of a document that opens its file through `open`.
motrack::OpenedStoredMedia openWith(const StoredDocumentMedia& stored, const QUuid& document, const motrack::detail::OpenProjectFile& open)
{
    std::vector<motrack::ExpectedMedia> expected;
    expected.reserve(stored.references.size());
    for (const auto& reference : stored.references)
        expected.push_back(reference.media);
    return motrack::detail::openStoredMedia(
        open(stored.projectFile).value(), stored.projectFile, stored.saveId, expected, nullptr, document, open);
}

/// Reads all of it from the start. A reader that nobody wakes up any more gives the failure `Paused` at the end.
QByteArray readOrGiveUp(motrack::StoredMedia& device)
{
    std::atomic_bool cancelled{false};
    device.setCancelled(&cancelled);
    device.retry();
    device.seek(0);
    auto bytes = std::async(std::launch::async, [&device] { return device.readAll(); });
    cancelled = bytes.wait_for(std::chrono::seconds(10)) != std::future_status::ready;
    auto result = bytes.get();
    device.setCancelled(nullptr);
    return result;
}

void expectFrame(const std::optional<MovieFrame>& frame, int number)
{
    ASSERT_TRUE(frame) << "The movie ended before frame " << number;
    const auto& good = media().frames.at(static_cast<std::size_t>(number));
    EXPECT_EQ(frame->ordinal, good.ordinal);
    EXPECT_EQ(frame->presentationTime, good.presentationTime);
    EXPECT_EQ(frame->image, good.image);
}

// ---- A save while a movie is open

TEST(MediaSwitch, AMovieGoesOnInEachNewFile)
{
    ASSERT_GT(media().movie.size(), 3 * MEDIA_BLOCK);
    for (const bool blocked : {false, true})
    {
        SCOPED_TRACE(blocked);
        Lesson lesson;
        const auto reader = lesson.reader(MovieOne, lesson.document(MovieOne));
        auto last = lesson.sets.saveId(lesson.opened.set);
        for (int frame = 0; frame < FRAMES; ++frame)
        {
            if (frame % 8 == 5)
            {
                lesson.calls.answer = {};
                if (blocked)
                    lesson.blockReplacement(1, [&] { EXPECT_FALSE(reader.device->isIn(lesson.path, last)); });
                lesson.save(lesson.path);
                EXPECT_NE(lesson.sets.saveId(lesson.opened.set), last);
                last = lesson.sets.saveId(lesson.opened.set);
                EXPECT_TRUE(reader.device->isIn(lesson.path, last));
            }
            expectFrame(reader.movie->readNext(), frame);
        }
        EXPECT_FALSE(reader.movie->readNext());
        EXPECT_EQ(reader.movie->failure(), MediaFailure::None);
    }
}

TEST(MediaSwitch, RequestsFromBeforeAndAfterASaveGetTheirFrames)
{
    Lesson lesson;
    motrack::MovieWorker worker;
    const auto before = lesson.stored(MovieOne);
    lesson.expectFrame(worker, 3);
    lesson.save(lesson.path);
    ASSERT_NE(lesson.stored(MovieOne), before);
    lesson.expectFrame(worker, 4, before);
    lesson.expectFrame(worker, 5);
    // A request that was waiting, with a decoder that is not open yet.
    motrack::MovieWorker fresh;
    lesson.expectFrame(fresh, 20, before);
    lesson.expectFrame(fresh, 21);
}

TEST(MediaSwitch, CachedFramesStayAfterASave)
{
    Lesson lesson;
    motrack::MovieWorker worker;
    lesson.expectFrame(worker, 2);
    lesson.expectFrame(worker, 3);
    const auto bytes = worker.cacheBytes();
    ASSERT_GT(bytes, 0);
    lesson.save(lesson.path);
    lesson.expectFrame(worker, 3);
    EXPECT_EQ(worker.cacheBytes(), bytes);
    // But not for a movie with other bytes.
    auto other = *lesson.stored(MovieOne);
    other.references.front().media.record.digest[0] = static_cast<char>(other.references.front().media.record.digest[0] ^ 1);
    const auto result = worker.readFrame(lesson.request(MovieOne, 3, std::make_shared<const StoredDocumentMedia>(other)));
    EXPECT_TRUE(result.image.isNull());
    EXPECT_EQ(result.failure, MediaFailure::Changed);
    EXPECT_EQ(worker.cacheBytes(), 0);
}

TEST(MediaSwitch, FramesAreRightWhileTheProjectIsSavedAgainAndAgain)
{
    Lesson lesson;
    std::atomic_bool stop{false};
    std::atomic_int read{0};
    std::atomic_int wrong{0};
    // The requests of a window that has not heard of the saves yet.
    const auto pointer = lesson.stored(MovieOne);
    std::vector<MovieFrameRequest> requests;
    requests.reserve(FRAMES);
    for (int frame = 0; frame < FRAMES; ++frame)
        requests.push_back(lesson.request(MovieOne, (frame * 7) % FRAMES, pointer));
    {
        // std::thread and a guard, as Apple's libc++ has no std::jthread. Also if a save throws, the thread must end.
        std::thread frames(
            [&]
            {
                motrack::MovieWorker worker(0); // Without a cache.
                while (!stop)
                    for (const auto& request : requests)
                    {
                        const auto& good = media().frames.at(static_cast<std::size_t>(request.frame)).image;
                        wrong += worker.readFrame(request).image == good ? 0 : 1;
                        ++read;
                    }
            });
        const QScopeGuard end(
            [&]
            {
                stop = true;
                frames.join();
            });
        for (int save = 0; save < 6; ++save)
        {
            const int already = read;
            EXPECT_TRUE(soon([&] { return read > already + 10; }));
            lesson.blockReplacement(save % 2);
            lesson.save(lesson.path);
        }
    }
    EXPECT_EQ(wrong, 0);
}

TEST(MediaSwitch, TwoSavesQuicklyAfterEachOther)
{
    Lesson lesson;
    motrack::MovieWorker worker;
    const auto reader = lesson.reader(MovieTwo, lesson.document(MovieTwo));
    lesson.expectFrame(worker, 0);
    const auto first = lesson.begin();
    const auto second = lesson.begin();
    const auto firstReport = lesson.write(first, lesson.path);
    const auto secondReport = lesson.write(second, lesson.path);
    ASSERT_TRUE(firstReport.replaced() && secondReport.replaced());
    EXPECT_TRUE(reader.device->isIn(lesson.path, writtenId(secondReport)));
    lesson.expectFrame(worker, 1);
    std::ignore = lesson.sets.completeSave(first, lesson.path, firstReport);
    lesson.expectFrame(worker, 2);
    std::ignore = lesson.sets.completeSave(second, lesson.path, secondReport);
    lesson.expectFrame(worker, 3);
    expectFrame(reader.movie->readNext(), 0);
}

/// The documents belong to the new file then. Other readers of the old file have nothing to do with it.
TEST(MediaSwitch, SaveAsMovesOnlyTheReadersOfItsDocuments)
{
    Lesson lesson;
    const auto own = lesson.reader(MovieOne, lesson.document(MovieOne));
    const auto foreign = lesson.reader(MovieOne, QUuid::createUuid());
    const auto old = lesson.sets.saveId(lesson.opened.set);
    expectFrame(own.movie->readNext(), 0);
    // A copy moves nobody.
    const auto copy = lesson.sets.beginCopy({.consent = {}, .nameChosen = true, .leaveOut = {}});
    ASSERT_TRUE(copy);
    const auto copied = motrack::detail::writeNativeSetCopy(*copy, lesson.base + "/Copy.motrack", {}, lesson.calls);
    EXPECT_TRUE(lesson.sets.completeCopy(*copy));
    EXPECT_EQ(copied.outcome, NativeSaveOutcome::Saved);
    EXPECT_TRUE(own.device->isIn(lesson.path, old));

    const auto report = lesson.save(lesson.elsewhere);
    ASSERT_TRUE(report.replaced());
    EXPECT_TRUE(own.device->isIn(lesson.elsewhere, writtenId(report)));
    EXPECT_TRUE(foreign.device->isIn(lesson.path, old));
    expectFrame(own.movie->readNext(), 1);
    expectFrame(foreign.movie->readNext(), 0);
}

/// Without the switch, the next request does it.
TEST(MediaSwitch, AReaderThatWasNotMovedIsOpenedAgainInTheNewFile)
{
    Lesson lesson;
    motrack::MovieWorker worker;
    lesson.expectFrame(worker, 0);
    QFile::copy(lesson.path, lesson.elsewhere);
    auto moved = *lesson.stored(MovieOne);
    moved.projectFile = lesson.elsewhere;
    lesson.expectFrame(worker, 1, std::make_shared<const StoredDocumentMedia>(moved));
    // Now nobody reads from the old file. So a pause does not concern the reader.
    const StoredMediaPause pause(lesson.path);
    lesson.expectFrame(worker, 2, std::make_shared<const StoredDocumentMedia>(moved));
}

TEST(MediaSwitch, AnotherFileInThePlaceIsNeverRead)
{
    Lesson lesson;
    ASSERT_TRUE(QFile::remove(lesson.path));
    auto other = media().movie;
    other[other.size() / 2] = static_cast<char>(other[other.size() / 2] ^ 1);
    ASSERT_NO_FATAL_FAILURE(writeLesson(lesson.path, other)); // Of the same size.
    motrack::MovieWorker worker;
    const auto result = worker.readFrame(lesson.request(MovieOne, 0));
    EXPECT_TRUE(result.image.isNull());
    EXPECT_EQ(result.failure, MediaFailure::Changed);
    EXPECT_FALSE(result.damage);
    // A reader that is open stays where it is if a save could not bring its media along.
    Lesson second;
    const auto reader = second.reader(MovieOne, second.document(MovieOne));
    expectFrame(reader.movie->readNext(), 0);
    const std::vector documents{second.document(MovieOne)};
    motrack::switchStoredMedia(lesson.path, QUuid::createUuid(), documents);
    EXPECT_TRUE(reader.device->isIn(second.path, second.sets.saveId(second.opened.set)));
    expectFrame(reader.movie->readNext(), 1);
}

// ---- A drive that does not replace an open file

TEST(MediaSwitch, ARequestWaitsForTheEndOfTheReplacement)
{
    for (const bool fails : {false, true})
    {
        SCOPED_TRACE(fails);
        Lesson lesson;
        motrack::MovieWorker worker(0);
        lesson.expectFrame(worker, 0);
        const auto old = lesson.stored(MovieOne);
        const auto before = readAll(lesson.path);
        std::future<motrack::MovieFrameResult> open;
        std::future<motrack::MovieFrameResult> fresh;
        lesson.blockReplacement(fails ? 2 : 1,
                                [&]
                                {
                                    // One decoder is open, and one opens now.
                                    open =
                                        std::async(std::launch::async,
                                                   [&worker, request = lesson.request(MovieOne, 39)] { return worker.readFrame(request); });
                                    fresh = std::async(std::launch::async,
                                                       [request = lesson.request(MovieTwo, 20)]
                                                       {
                                                           motrack::MovieWorker other;
                                                           return other.readFrame(request);
                                                       });
                                    EXPECT_TRUE(soon([] { return motrack::detail::waitingForStoredMedia() == 2; }));
                                });
        const auto report = lesson.save(lesson.path, fails ? NativeSaveOutcome::Failed : NativeSaveOutcome::Saved);
        ASSERT_TRUE(open.valid() && fresh.valid());
        EXPECT_EQ(open.get().image, media().frames.at(39).image);
        EXPECT_EQ(fresh.get().image, media().frames.at(20).image);
        EXPECT_EQ(report.replaced(), !fails);
        if (fails)
        {
            EXPECT_EQ(readAll(lesson.path), before);
            EXPECT_EQ(lesson.stored(MovieOne), old);
        }
        lesson.expectFrame(worker, 5);
    }
}

TEST(MediaSwitch, AWaitingRequestCanBeCancelled)
{
    Lesson lesson;
    motrack::MovieWorker worker(0);
    lesson.expectFrame(worker, 0);
    {
        const StoredMediaPause pause(lesson.path);
        for (const bool open : {true, false})
        {
            SCOPED_TRACE(open);
            motrack::MovieWorker other;
            const auto request = lesson.request(open ? MovieOne : MovieTwo, 30);
            auto result = std::async(std::launch::async, [&] { return (open ? worker : other).readFrame(request); });
            ASSERT_TRUE(soon([] { return motrack::detail::waitingForStoredMedia() == 1; }));
            request.token.cancelled->store(true);
            EXPECT_TRUE(result.get().image.isNull());
        }
        const std::atomic_bool cancelled{true};
        EXPECT_THROW(std::ignore = motrack::openStoredMedia(*lesson.stored(MovieOne), {}, &cancelled), motrack::ProjectError);
    }
    lesson.expectFrame(worker, 31);
}

TEST(MediaSwitch, AFileThatIsGoneAfterThePauseIsAnErrorUntilItIsBack)
{
    Lesson lesson;
    motrack::MovieWorker worker(0);
    lesson.expectFrame(worker, 0);
    {
        const StoredMediaPause pause(lesson.path);
        ASSERT_TRUE(QFile::rename(lesson.path, lesson.elsewhere));
    }
    const auto result = worker.readFrame(lesson.request(MovieOne, 39));
    EXPECT_TRUE(result.image.isNull());
    EXPECT_EQ(result.failure, MediaFailure::Unreadable);
    EXPECT_FALSE(result.damage);
    ASSERT_TRUE(QFile::rename(lesson.elsewhere, lesson.path));
    lesson.expectFrame(worker, 39);
}

TEST(MediaSwitch, TheLastPauseOpensTheFile)
{
    Lesson lesson;
    const auto reader = lesson.reader(MovieOne, {});
    const auto saveId = lesson.sets.saveId(lesson.opened.set);
    std::optional<StoredMediaPause> first(std::in_place, lesson.path);
    std::optional<StoredMediaPause> second(std::in_place, lesson.path);
    first.reset();
    EXPECT_FALSE(reader.device->isIn(lesson.path, saveId));
    second.reset();
    EXPECT_TRUE(reader.device->isIn(lesson.path, saveId));
    expectFrame(reader.movie->readNext(), 0);
}

// ---- Pictures

TEST(MediaSwitch, PicturesGoOnAndNeverWait)
{
    Lesson lesson;
    const auto opened = motrack::openStoredPictures(*lesson.stored(Pictures), lesson.document(Pictures));
    ASSERT_EQ(opened.pictures.size(), 4U);
    const auto clip = [&]
    {
        return motrack::model::clipTimeline(lesson.session.project(lesson.document(Pictures)));
    };
    const auto all = clip();
    const auto expectStep = [](const std::optional<motrack::ImageSequence>& sequence, int step, int number)
    {
        ASSERT_TRUE(sequence);
        const auto frame = sequence->readStep(step);
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame->number, number);
        EXPECT_EQ(frame->failure, MediaFailure::None);
        EXPECT_EQ(frame->image, QImage::fromData(media().pictures.at(static_cast<std::size_t>(number))));
    };
    auto sequence = motrack::ImageSequence::open(all, opened.pictures);
    expectStep(sequence, 0, all.firstFrame);
    lesson.blockReplacement(1,
                            [&]
                            {
                                const auto frame = sequence->readStep(1);
                                ASSERT_TRUE(frame);
                                EXPECT_TRUE(frame->image.isNull());
                                EXPECT_EQ(frame->failure, MediaFailure::Paused);
                            });
    const auto report = lesson.save(lesson.path);
    ASSERT_TRUE(report.replaced());
    EXPECT_TRUE(opened.pictures.front()->isIn(lesson.path, writtenId(report)));
    expectStep(sequence, 1, all.firstFrame + all.stepSize);

    // Another clip and its undo use the same open pictures, also after a save.
    auto& history = lesson.session.history(lesson.document(Pictures));
    auto& project = lesson.session.project(lesson.document(Pictures));
    ASSERT_TRUE(history.setClipRange(project, 2, 3, 1));
    sequence = motrack::ImageSequence::open(clip(), opened.pictures);
    expectStep(sequence, 0, 2);
    lesson.calls.answer = {};
    lesson.save(lesson.path);
    ASSERT_TRUE(history.undo(project));
    EXPECT_EQ(clip(), all);
    expectStep(motrack::ImageSequence::open(clip(), opened.pictures), 0, all.firstFrame);
}

/// For example, a virus scanner can keep the new file for a moment.
TEST(MediaSwitch, PicturesAreReadAgainAfterTheFileWasGone)
{
    for (const bool saveAgain : {false, true})
    {
        SCOPED_TRACE(saveAgain);
        Lesson lesson;
        ASSERT_NO_FATAL_FAILURE(damage(lesson.path, media().pictures[3], MEDIA_BLOCK / 2));
        const auto opened = motrack::openStoredPictures(*lesson.stored(Pictures), lesson.document(Pictures));
        const auto sequence = motrack::ImageSequence::open({}, opened.pictures);
        ASSERT_TRUE(sequence);
        const auto failure = [&](int step)
        {
            return sequence->readStep(step).value_or(motrack::ImageFrame{}).failure;
        };
        EXPECT_EQ(failure(3), MediaFailure::Damaged);
        {
            const StoredMediaPause pause(lesson.path);
            ASSERT_TRUE(QFile::rename(lesson.path, lesson.elsewhere));
        }
        EXPECT_EQ(failure(0), MediaFailure::Unreadable);
        EXPECT_EQ(failure(0), MediaFailure::Unreadable);
        ASSERT_TRUE(QFile::rename(lesson.elsewhere, lesson.path));
        {
            const StoredMediaPause pause(lesson.path);
            EXPECT_EQ(failure(1), MediaFailure::Paused); // It never waits, also not to open the file.
            ASSERT_TRUE(QFile::rename(lesson.path, lesson.elsewhere));
        }
        ASSERT_TRUE(QFile::rename(lesson.elsewhere, lesson.path));
        if (saveAgain)
        {
            std::optional<StoredMediaPause> pause(std::in_place, lesson.path);
            ASSERT_NO_FATAL_FAILURE(damage(lesson.path, media().pictures[3].first(MEDIA_BLOCK / 2), MEDIA_BLOCK / 2)); // Repairs it.
            pause.reset();
            ASSERT_TRUE(lesson.save(lesson.path).replaced());
        }
        for (const int step : {0, 1, 2})
        {
            const auto frame = sequence->readStep(step);
            ASSERT_TRUE(frame);
            EXPECT_EQ(frame->failure, MediaFailure::None);
            EXPECT_EQ(frame->image, QImage::fromData(media().pictures.at(static_cast<std::size_t>(step))));
        }
        EXPECT_EQ(failure(3), MediaFailure::Damaged);
        EXPECT_TRUE(opened.pictures.front()->isIn(lesson.path, lesson.sets.saveId(lesson.opened.set)));
    }
}

/// The pause ends while the other project is there, for example because the student swaps two files.
TEST(MediaSwitch, PicturesComeBackWithTheirProject)
{
    Lesson lesson;
    const auto& original = media().pictures;
    const auto opened = motrack::openStoredPictures(*lesson.stored(Pictures), lesson.document(Pictures));
    const auto sequence = motrack::ImageSequence::open({}, opened.pictures);
    ASSERT_TRUE(sequence);
    const auto expectStep = [&](int step, MediaFailure failure)
    {
        SCOPED_TRACE(step);
        const auto frame = sequence->readStep(step);
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame->failure, failure);
        EXPECT_EQ(frame->image, failure == MediaFailure::None ? QImage::fromData(original.at(static_cast<std::size_t>(step))) : QImage());
        EXPECT_FALSE(frame->damage);
    };
    {
        const StoredMediaPause pause(lesson.path);
        ASSERT_TRUE(QFile::rename(lesson.path, lesson.elsewhere));
        // Another picture in place of the first one, with the same size. The others are in both projects.
        ASSERT_NO_FATAL_FAILURE(writeLesson(lesson.path, media().movie, noisePicture(99)));
    }
    expectStep(0, MediaFailure::Changed);
    expectStep(0, MediaFailure::Changed);
    expectStep(1, MediaFailure::None);
    {
        const StoredMediaPause pause(lesson.path); // Windows does not let anybody write to it otherwise.
        ASSERT_TRUE(QFile::remove(lesson.path));
        ASSERT_NO_FATAL_FAILURE(writeLesson(lesson.path, media().movie, noisePicture(98)));
    }
    expectStep(0, MediaFailure::Changed);
    expectStep(2, MediaFailure::None);
    // Without a pause, so that only the next read can notice it.
    ASSERT_TRUE(QFile::remove(lesson.path));
    ASSERT_TRUE(QFile::rename(lesson.elsewhere, lesson.path));
    for (const int step : {0, 1, 2, 3})
        expectStep(step, MediaFailure::None);
    EXPECT_TRUE(opened.pictures.front()->isIn(lesson.path, lesson.sets.saveId(lesson.opened.set)));
}

/// The pause opens a file in which the place of one picture is damaged. That is damage like any other.
TEST(MediaSwitch, APauseFindsADamagedEntry)
{
    Lesson lesson;
    const auto& pictures = media().pictures;
    const auto opened = motrack::openStoredMedia(*lesson.stored(Pictures), lesson.document(Pictures));
    ASSERT_EQ(opened.media.size(), 4U);
    {
        const StoredMediaPause pause(lesson.path);
        ASSERT_NO_FATAL_FAILURE(damage(lesson.path, pictures[1], localHeader(pictures[1])));
    }
    auto& damaged = *opened.media[1];
    for (int tries = 0; tries < 2; ++tries)
    {
        EXPECT_TRUE(readOrGiveUp(damaged).isEmpty());
        EXPECT_EQ(damaged.failure(), MediaFailure::Damaged);
    }
    for (const std::size_t other : {0U, 2U, 3U})
        EXPECT_EQ(readOrGiveUp(*opened.media[other]), pictures[other]);
    const auto found = *damaged.damage();
    ASSERT_TRUE(found);
    EXPECT_EQ(found->projectFile, lesson.path);
    EXPECT_EQ(found->saveId, lesson.sets.saveId(lesson.opened.set));
    EXPECT_EQ(found->name, "1.bmp");
    EXPECT_TRUE(found->media);
    EXPECT_FALSE(found->block);
    const auto request = lesson.sets.mediaDamaged(*found);
    ASSERT_TRUE(request);
    EXPECT_TRUE(lesson.sets.savePath(lesson.opened.set).isEmpty());
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Protected);
}

/// Gives a wrong byte without any error, as often as `times` says.
class WrongFile final : public QFile
{
  public:
    WrongFile(const QString& path, qint64 position, std::shared_ptr<int> times)
        : QFile(path), m_Position(position), m_Times(std::move(times))
    {}

  protected:
    qint64 readData(char* data, qint64 size) override
    {
        const auto from = pos();
        const auto count = QFile::readData(data, size);
        if (*m_Times > 0 && from <= m_Position && from + count > m_Position)
        {
            --*m_Times;
            data[m_Position - from] = static_cast<char>(data[m_Position - from] ^ 1);
        }
        return count;
    }

  private:
    qint64 m_Position;
    std::shared_ptr<int> m_Times;
};

/// Bad memory or a bad cable is no damage of the file.
TEST(MediaSwitch, ABlockIsOnlyDamagedIfItIsWrongTwice)
{
    Lesson lesson;
    const auto& picture = media().pictures[1];
    const auto wrong = std::make_shared<int>(0);
    const auto open = [&](const QString& path) -> std::expected<std::unique_ptr<QFile>, motrack::StoredMediaState>
    {
        auto file = std::make_unique<WrongFile>(path, lessonBytes().indexOf(picture) + 5, wrong);
        if (!file->open(QIODevice::ReadOnly | QIODevice::Unbuffered))
            return std::unexpected(motrack::StoredMediaState::Unreadable);
        return file;
    };
    const auto opened = openWith(*lesson.stored(Pictures), lesson.document(Pictures), open);
    ASSERT_EQ(opened.media.size(), 4U);
    auto& device = *opened.media[1];
    *wrong = 2;
    EXPECT_TRUE(device.readAll().isEmpty());
    EXPECT_EQ(device.failure(), MediaFailure::Damaged);
    const auto& found = *device.damage();
    ASSERT_TRUE(found);
    EXPECT_EQ(found->block, 0);

    const auto again = openWith(*lesson.stored(Pictures), lesson.document(Pictures), open);
    ASSERT_EQ(again.media.size(), 4U);
    *wrong = 1;
    EXPECT_EQ(again.media[1]->readAll(), picture);
    EXPECT_EQ(*wrong, 0);
    EXPECT_EQ(again.media[1]->failure(), MediaFailure::None);
    EXPECT_FALSE(*again.media[1]->damage());
}

/// The drive does not give that place when the pause ends, and gives it later.
TEST(MediaSwitch, AnEntryThatCannotBeReadForAWhileComesBack)
{
    Lesson lesson;
    const auto& pictures = media().pictures;
    const auto armed = std::make_shared<std::atomic_bool>(false);
    const auto position = lessonBytes().indexOf(pictures[1]) + localHeader(pictures[1]);
    const auto open = [&](const QString& path) -> std::expected<std::unique_ptr<QFile>, motrack::StoredMediaState>
    {
        auto file = std::make_unique<UnreadableFile>(path, position, armed);
        if (!file->open(QIODevice::ReadOnly | QIODevice::Unbuffered))
            return std::unexpected(motrack::StoredMediaState::Unreadable);
        return file;
    };
    const auto opened = openWith(*lesson.stored(Pictures), lesson.document(Pictures), open);
    ASSERT_EQ(opened.media.size(), 4U);
    *armed = true;
    {
        const StoredMediaPause pause(lesson.path);
    }
    for (int tries = 0; tries < 2; ++tries)
    {
        EXPECT_TRUE(readOrGiveUp(*opened.media[1]).isEmpty());
        EXPECT_EQ(opened.media[1]->failure(), MediaFailure::Unreadable);
        EXPECT_FALSE(*opened.media[1]->damage());
    }
    for (const std::size_t other : {0U, 2U, 3U})
        EXPECT_EQ(readOrGiveUp(*opened.media[other]), pictures[other]);
    *armed = false;
    EXPECT_EQ(readOrGiveUp(*opened.media[1]), pictures[1]);
    EXPECT_EQ(opened.media[1]->failure(), MediaFailure::None);
}

// ---- Two saves at the same time

/// One save replaces the old file, while another one takes a reader from there to its new file.
TEST(MediaSwitch, AReaderThatMovesAwayIsNotPausedThere)
{
    Lesson lesson;
    ASSERT_TRUE(QFile::copy(lesson.path, lesson.elsewhere));
    const auto& pictures = media().pictures;
    Gate gate;
    // Another reader holds up the pause, because it is in the middle of a block.
    const auto fault = std::make_shared<Fault>();
    fault->onRead = [&gate]
    {
        gate.pass();
    };
    const auto open = [&](const QString& path) -> std::expected<std::unique_ptr<QFile>, motrack::StoredMediaState>
    {
        auto file = std::make_unique<FaultyFile>(path, fault);
        if (!file->open(QIODevice::ReadOnly))
            return std::unexpected(motrack::StoredMediaState::Unreadable);
        return file;
    };
    const auto slow = openWith(*lesson.stored(Pictures), QUuid::createUuid(), open);
    const auto moving = motrack::openStoredMedia(*lesson.stored(Pictures), lesson.document(Pictures));
    ASSERT_FALSE(slow.media.empty() || moving.media.empty());

    gate.arm();
    auto reading = std::async(std::launch::async, [&] { return slow.media[0]->readAll(); });
    EXPECT_TRUE(soon([&] { return gate.isReached(); }));
    std::atomic_bool done{false};
    auto replacing = std::async(std::launch::async,
                                [&]
                                {
                                    const StoredMediaPause pause(lesson.path);
                                    while (!done)
                                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                });
    const QScopeGuard end( // The futures wait for their threads, also if this test ends early.
        [&]
        {
            gate.open();
            done = true;
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // Now it waits for the block.
    const std::vector documents{lesson.document(Pictures)};
    const auto saveId = lesson.stored(Pictures)->saveId;
    motrack::switchStoredMedia(lesson.elsewhere, saveId, documents);
    EXPECT_TRUE(moving.media[0]->isIn(lesson.elsewhere, saveId));
    gate.open();
    EXPECT_EQ(readOrGiveUp(*moving.media[0]), pictures[0]); // That pause does not concern it.
    done = true;
    replacing.get();
    EXPECT_EQ(reading.get(), pictures[0]);
    EXPECT_EQ(readOrGiveUp(*moving.media[1]), pictures[1]);
    EXPECT_TRUE(moving.media[0]->isIn(lesson.elsewhere, saveId));
}

/// The same at the end of the replacement, which opens the old place again.
TEST(MediaSwitch, AReaderThatMovedAwayIsNotTakenBack)
{
    Lesson lesson;
    ASSERT_TRUE(QFile::copy(lesson.path, lesson.elsewhere));
    const auto& pictures = media().pictures;
    Gate oldPlace;
    Gate newPlace;
    const auto open = [&](const QString& path)
    {
        auto file = motrack::detail::openProjectFile(path);
        (path == lesson.path ? oldPlace : newPlace).pass();
        return file;
    };
    const auto opened = openWith(*lesson.stored(Pictures), lesson.document(Pictures), open);
    ASSERT_FALSE(opened.media.empty());
    auto& picture = *opened.media[0];
    const std::vector documents{lesson.document(Pictures)};
    const auto saveId = lesson.stored(Pictures)->saveId;
    std::optional<StoredMediaPause> pause(std::in_place, lesson.path);
    oldPlace.arm();
    newPlace.arm();
    auto moving = std::async(std::launch::async, [&] { motrack::switchStoredMedia(lesson.elsewhere, saveId, documents); });
    EXPECT_TRUE(soon([&] { return newPlace.isReached(); }));
    auto ending = std::async(std::launch::async, [&] { pause.reset(); });
    const QScopeGuard end( // The futures wait for their threads, also if this test ends early.
        [&]
        {
            newPlace.open();
            oldPlace.open();
        });
    EXPECT_TRUE(soon([&] { return oldPlace.isReached(); }));
    newPlace.open();
    moving.get();
    EXPECT_TRUE(picture.isIn(lesson.elsewhere, saveId));
    {
        const StoredMediaPause next(lesson.elsewhere); // Also if it is paused again, because that is another pause.
        oldPlace.open();
        ending.get();
        EXPECT_FALSE(picture.isIn(lesson.path, saveId));
    }
    EXPECT_TRUE(picture.isIn(lesson.elsewhere, saveId));
    EXPECT_EQ(readOrGiveUp(picture), pictures[0]);
    {
        const StoredMediaPause there(lesson.elsewhere);
        EXPECT_FALSE(picture.isIn(lesson.elsewhere, saveId)); // The list knows where it is now.
    }
    EXPECT_EQ(readOrGiveUp(*opened.media[1]), pictures[1]);
}

TEST(MediaSwitch, ReadersGoOnWhileTwoFilesAreReplaced)
{
    Lesson lesson;
    ASSERT_TRUE(QFile::copy(lesson.path, lesson.elsewhere));
    const auto opened = motrack::openStoredMedia(*lesson.stored(Pictures), lesson.document(Pictures));
    ASSERT_EQ(opened.media.size(), 4U);
    const auto saveId = lesson.stored(Pictures)->saveId;
    const std::vector documents{lesson.document(Pictures)};
    std::atomic_bool done{false};
    const auto replace = [&](const QString& path)
    {
        while (!done)
        {
            const StoredMediaPause pause(path);
        }
    };
    auto first = std::async(std::launch::async, replace, lesson.path);
    auto second = std::async(std::launch::async, replace, lesson.elsewhere);
    auto moving = std::async(std::launch::async,
                             [&]
                             {
                                 for (int round = 0; round < 50; ++round)
                                     motrack::switchStoredMedia(round % 2 == 0 ? lesson.elsewhere : lesson.path, saveId, documents);
                             });
    const QScopeGuard end([&] { done = true; });
    int wrong = 0;
    for (std::size_t round = 0; round < 60; ++round)
        wrong += readOrGiveUp(*opened.media[round % 4]) == media().pictures[round % 4] ? 0 : 1;
    moving.get();
    done = true;
    first.get();
    second.get();
    EXPECT_EQ(wrong, 0);
    for (std::size_t number = 0; number < 4; ++number)
        EXPECT_EQ(readOrGiveUp(*opened.media[number]), media().pictures[number]);
}

/// Every picture has the same size. So in our project, the damaged record could be the one of any missing picture.
TEST(MediaSwitch, DamageOfAnotherProjectIsNotOurs)
{
    Lesson lesson;
    const auto stored = lesson.stored(Pictures);
    const auto opened = motrack::openStoredMedia(*stored, lesson.document(Pictures));
    ASSERT_EQ(opened.media.size(), 4U);
    {
        const StoredMediaPause pause(lesson.path);
        ASSERT_TRUE(QFile::rename(lesson.path, lesson.elsewhere));
        ASSERT_NO_FATAL_FAILURE(writeLesson(lesson.path, media().movie, noisePicture(99)));
        const auto digest = stored->references.at(1).media.record.digest.toHex();
        const auto digit = std::ranges::find_if(digest, [](char one) { return one >= '0' && one <= '9'; });
        ASSERT_NE(digit, digest.end());
        ASSERT_NO_FATAL_FAILURE(damage(lesson.path, digest, digit - digest.begin()));
    }
    for (int tries = 0; tries < 3; ++tries)
        for (const std::size_t number : {0U, 1U})
        {
            EXPECT_TRUE(readOrGiveUp(*opened.media[number]).isEmpty());
            EXPECT_EQ(opened.media[number]->failure(), MediaFailure::Changed);
            EXPECT_FALSE(*opened.media[number]->damage());
        }
    ASSERT_TRUE(QFile::remove(lesson.path) && QFile::rename(lesson.elsewhere, lesson.path));
    for (std::size_t number = 0; number < 4; ++number)
        EXPECT_EQ(readOrGiveUp(*opened.media[number]), media().pictures[number]);
}

/// The content is written before the pause, and the media is read back after it. Both take long for a large file.
TEST(MediaSwitch, ThePauseCoversOnlyTheReplacement)
{
    for (const auto way : {Call::Rename, Call::ByName})
    {
        SCOPED_TRACE(static_cast<int>(way));
        Lesson lesson;
        const auto opened = motrack::openStoredPictures(*lesson.stored(Pictures), lesson.document(Pictures));
        const auto sequence = motrack::ImageSequence::open({}, opened.pictures);
        ASSERT_TRUE(sequence);
        int tries = 0;
        std::vector<MediaFailure> before; // While the new file is written to the drive.
        std::vector<MediaFailure> during;
        std::vector<MediaFailure> after;
        const auto look = [&](std::vector<MediaFailure>& found)
        {
            found.push_back(sequence->readStep(static_cast<int>(found.size()) % 4).value_or(motrack::ImageFrame{}).failure);
        };
        lesson.calls.likeWindows = way == Call::ByName;
        lesson.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
        {
            if (event.call == Call::Sync)
                look(before);
            if (event.call == Call::SyncFolder)
                look(after);
            if (way == Call::ByName && (event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::Keep))
                return HookedCalls::failure(CallResult::NotSupported);
            if (event.call != way || event.path != lesson.path)
                return std::nullopt;
            if (way == Call::Rename && ++tries == 1)
                return HookedCalls::failure(CallResult::Blocked);
            look(during);
            return std::nullopt;
        };
        lesson.save(lesson.path);
        ASSERT_FALSE(before.empty() || during.empty() || after.empty());
        EXPECT_TRUE(std::ranges::all_of(before, [](auto failure) { return failure == MediaFailure::None; }));
        EXPECT_EQ(during.front(), MediaFailure::Paused);
        EXPECT_EQ(after.back(), MediaFailure::None);
    }
}

TEST(MediaSwitch, ADamagedPictureSaysWhichOneItIs)
{
    Lesson lesson;
    ASSERT_NO_FATAL_FAILURE(damage(lesson.path, media().pictures[2], MEDIA_BLOCK + 10));
    const auto opened = motrack::openStoredPictures(*lesson.stored(Pictures), lesson.document(Pictures));
    EXPECT_FALSE(opened.damage); // Nothing was read.
    const auto sequence = motrack::ImageSequence::open({}, opened.pictures);
    ASSERT_TRUE(sequence);
    EXPECT_FALSE(sequence->readStep(1).value_or(motrack::ImageFrame{}).damage);
    const auto frame = sequence->readStep(2);
    ASSERT_TRUE(frame && frame->damage);
    EXPECT_TRUE(frame->image.isNull());
    EXPECT_EQ(frame->damage->name, "2.bmp");
    EXPECT_EQ(frame->damage->block, 1);
    EXPECT_EQ(frame->damage->projectFile, lesson.path);
    EXPECT_TRUE(lesson.sets.mediaDamaged(*frame->damage));
}

TEST(MediaSwitch, MediaThatWasLeftOutIsMissing)
{
    Lesson lesson;
    auto stored = *lesson.stored(Pictures);
    stored.references[1].media.record = motrack::mediaLeftOut(stored.references[1].media.record);
    const auto opened = motrack::openStoredPictures(stored, {});
    ASSERT_EQ(opened.pictures.size(), 4U);
    EXPECT_EQ(opened.pictures[0]->failure(), MediaFailure::None);
    EXPECT_EQ(opened.pictures[1]->failure(), MediaFailure::Missing);
    EXPECT_EQ(opened.pictures[2]->failure(), MediaFailure::None);
    EXPECT_EQ(opened.pictures[2]->name(), "2.bmp");
    EXPECT_FALSE(opened.damage);

    auto movie = *lesson.stored(MovieOne);
    movie.references[0].media.record = motrack::mediaLeftOut(movie.references[0].media.record);
    motrack::MovieWorker worker;
    const auto result = worker.readFrame(lesson.request(MovieOne, 0, std::make_shared<const StoredDocumentMedia>(movie)));
    EXPECT_TRUE(result.image.isNull());
    EXPECT_EQ(result.failure, MediaFailure::Missing);
    EXPECT_FALSE(result.damage);

    // Also if the worker still has the picture from the time when the movie was there, and the other way round.
    motrack::MovieWorker other;
    lesson.expectFrame(other, 0);
    const auto left = other.readFrame(lesson.request(MovieOne, 0, std::make_shared<const StoredDocumentMedia>(movie)));
    EXPECT_TRUE(left.image.isNull());
    EXPECT_EQ(left.failure, MediaFailure::Missing);
    lesson.expectFrame(other, 0);
}

/// Two windows write to the same two files in turn. Each of them knows only its own saves.
TEST(MediaSwitch, ASaveThatFailsSaysWhy)
{
    for (const bool likeWindows : {false, true})
    {
        SCOPED_TRACE(likeWindows);
        Lesson first;
        Lesson second;
        std::atomic_int silent{0};
        std::atomic_int conflicts{0};
        std::atomic_int saved{0};
        const auto work = [&](Lesson& lesson, int start)
        {
            lesson.calls.likeWindows = likeWindows;
            for (int round = 0; round < 12; ++round)
            {
                const auto to = (round + start) % 2 == 0 ? first.path : second.path;
                const auto request = lesson.begin(true);
                const auto report = lesson.write(request, to);
                std::ignore = lesson.sets.completeSave(request, to, report);
                const bool isConflict = report.outcome == NativeSaveOutcome::Conflict;
                const bool isExplained = isConflict ? report.conflict && report.conflict->path == to : report.problem.has_value();
                silent += report.outcome == NativeSaveOutcome::Saved || isExplained ? 0 : 1;
                conflicts += isConflict ? 1 : 0;
                saved += report.replaced() ? 1 : 0;
            }
        };
        auto other = std::async(std::launch::async, [&] { work(second, 1); });
        work(first, 0);
        other.get();
        EXPECT_EQ(silent, 0);
        EXPECT_GT(conflicts, 0); // The other window has replaced the file that this one saved.
        EXPECT_GT(saved, 0);
    }
}

// ---- The index

TEST(MediaSwitch, TheSameMovieIsIndexedOnce)
{
    motrack::detail::clearStoredMovieIndexes();
    const std::atomic_bool running{false};
    const auto indexOf = [&running](const Lesson& lesson, const StoredDocumentMedia& stored, VideoOrientation orientation)
    {
        return motrack::storedMovieIndex(stored, lesson.document(MovieOne), orientation, running);
    };
    Lesson lesson;
    auto first = indexOf(lesson, *lesson.stored(MovieOne), VideoOrientation::Display);
    EXPECT_FALSE(first.reused);
    EXPECT_EQ(first.failure, MediaFailure::None);
    ASSERT_EQ(first.index.frameCount, FRAMES);
    const auto expectReused = [&](const motrack::StoredMovieIndex& found)
    {
        EXPECT_TRUE(found.reused);
        EXPECT_EQ(found.index.frameCount, FRAMES);
        EXPECT_EQ(found.index.frameTimes, first.index.frameTimes);
        EXPECT_EQ(found.index.presentationTimes, first.index.presentationTimes);
        EXPECT_EQ(found.index.timeBase, first.index.timeBase);
    };
    expectReused(indexOf(lesson, *lesson.stored(MovieTwo), VideoOrientation::Display));
    lesson.save(lesson.path);
    expectReused(indexOf(lesson, *lesson.stored(MovieOne), VideoOrientation::Display));
    Lesson other;
    expectReused(indexOf(other, *other.stored(MovieOne), VideoOrientation::Display));

    // Everything else that can change the result is another index.
    EXPECT_FALSE(indexOf(lesson, *lesson.stored(MovieOne), VideoOrientation::Encoded).reused);
    auto renamed = *lesson.stored(MovieOne);
    renamed.references[0].media.name = "movie.mpg";
    EXPECT_FALSE(indexOf(lesson, renamed, VideoOrientation::Display).reused);
    auto bytes = media().movie;
    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 1);
    const auto path = lesson.base + "/Other.motrack";
    ASSERT_NO_FATAL_FAILURE(writeLesson(path, bytes));
    auto prepared = motrack::prepareNativeSet(path);
    const auto otherBytes = indexOf(lesson, *prepared.sources.front().experiments.front().stored, VideoOrientation::Display);
    EXPECT_FALSE(otherBytes.reused);
    EXPECT_EQ(otherBytes.failure, MediaFailure::None);
    // A damaged record proves nothing about the bytes.
    auto unsure = *lesson.stored(MovieOne);
    unsure.references[0].media.record.damage = motrack::MediaDamage::Record;
    const auto damaged = indexOf(lesson, unsure, VideoOrientation::Display);
    EXPECT_FALSE(damaged.reused);
    EXPECT_EQ(damaged.failure, MediaFailure::Damaged);
    EXPECT_EQ(damaged.index.frameCount, 0);
}

TEST(MediaSwitch, OnlyACompleteIndexIsKept)
{
    motrack::detail::clearStoredMovieIndexes();
    Lesson lesson;
    const auto index = [&](const std::atomic_bool& cancelled)
    {
        return motrack::storedMovieIndex(*lesson.stored(MovieOne), lesson.document(MovieOne), VideoOrientation::Display, cancelled);
    };
    const std::atomic_bool running{false};
    EXPECT_EQ(index(std::atomic_bool{true}).index.frameCount, 0);
    const auto intact = readAll(lesson.path);
    const auto block = lesson.damageMovie(lesson.path);
    for (int again = 0; again < 2; ++again)
    {
        const auto damaged = index(running);
        EXPECT_FALSE(damaged.reused);
        EXPECT_EQ(damaged.index.frameCount, 0);
        EXPECT_EQ(damaged.failure, MediaFailure::Damaged);
        ASSERT_TRUE(damaged.damage);
        EXPECT_EQ(damaged.damage->block, block);
    }
    writeAll(lesson.path, intact);
    EXPECT_EQ(index(running).index.frameCount, FRAMES);
    EXPECT_TRUE(index(running).reused);
    // The memory has a limit.
    motrack::detail::clearStoredMovieIndexes(10);
    EXPECT_FALSE(index(running).reused);
    EXPECT_FALSE(index(running).reused);
    motrack::detail::clearStoredMovieIndexes();
}

TEST(MediaSwitch, ATimelineStaysRightAfterASave)
{
    Lesson lesson;
    const std::atomic_bool running{false};
    auto found = motrack::storedMovieIndex(*lesson.stored(MovieOne), {}, VideoOrientation::Display, running);
    const auto timeline = motrack::retainMovieTimeline(*lesson.stored(MovieOne), VideoOrientation::Display, found.index);
    EXPECT_EQ(timeline->frameCount, FRAMES);
    EXPECT_EQ(timeline->presentationTimes.size(), static_cast<std::size_t>(FRAMES));
    lesson.save(lesson.path);
    EXPECT_TRUE(motrack::matchesMovieTimeline(*timeline, *lesson.stored(MovieOne), VideoOrientation::Display));
    EXPECT_FALSE(motrack::matchesMovieTimeline(*timeline, *lesson.stored(MovieOne), VideoOrientation::Encoded));
    EXPECT_FALSE(motrack::matchesMovieTimeline(*timeline, *lesson.stored(Pictures), VideoOrientation::Display));
    EXPECT_FALSE(motrack::matchesMovieTimeline(*timeline, lesson.path, VideoOrientation::Display));
    auto other = *lesson.stored(MovieOne);
    other.references[0].media.record.digest[0] = static_cast<char>(other.references[0].media.record.digest[0] ^ 1);
    EXPECT_FALSE(motrack::matchesMovieTimeline(*timeline, other, VideoOrientation::Display));
}

// ---- Damage that is found later

TEST(MediaSwitch, DamageInAFrameProtectsTheFileUntilTheProjectIsClosed)
{
    Lesson lesson;
    const auto block = lesson.damageMovie(lesson.path);
    motrack::MovieWorker worker;
    std::optional<StoredMediaDamage> found;
    bool behind = false;
    for (int frame = 0; frame < FRAMES; ++frame)
    {
        const auto result = worker.readFrame(lesson.request(MovieOne, frame));
        if (result.image.isNull())
        {
            EXPECT_EQ(result.failure, MediaFailure::Damaged);
            EXPECT_TRUE(result.damage);
        }
        else
        {
            EXPECT_EQ(result.image, media().frames.at(static_cast<std::size_t>(frame)).image);
            behind = behind || found;
        }
        found = found ? found : result.damage;
    }
    EXPECT_TRUE(behind); // Frames behind the damage are found with a seek.
    ASSERT_TRUE(found);
    EXPECT_EQ(found->projectFile, lesson.path);
    EXPECT_EQ(found->saveId, lesson.sets.saveId(lesson.opened.set));
    EXPECT_EQ(found->name, "movie.avi");
    EXPECT_EQ(found->block, block);
    ASSERT_TRUE(found->media);
    EXPECT_EQ(found->media->size, media().movie.size());

    ASSERT_EQ(lesson.sets.savePath(lesson.opened.set), lesson.path);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Different);
    const auto request = lesson.sets.mediaDamaged(*found);
    ASSERT_TRUE(request);
    EXPECT_TRUE(lesson.sets.savePath(lesson.opened.set).isEmpty());
    EXPECT_FALSE(lesson.sets.mediaDamaged(*found)); // Once is enough.
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Protected);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
    ASSERT_TRUE(QFile::rename(lesson.path, lesson.elsewhere) || QFile::copy(lesson.path, lesson.elsewhere));
    EXPECT_NE(motrack::checkDestination(lesson.elsewhere), DestinationCheck::Different);

    for (const auto tab : std::vector(lesson.session.tabs()))
        lesson.session.hideDocument(tab);
    ASSERT_TRUE(lesson.sets.release(lesson.opened.set));
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Different);
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Closed);
}

TEST(MediaSwitch, AFileThatSomebodyReplacedIsNotProtected)
{
    Lesson lesson;
    lesson.damageMovie(lesson.path);
    const auto request = lesson.sets.mediaDamaged(lesson.foundDamage());
    ASSERT_TRUE(request);
    ASSERT_NO_FATAL_FAILURE(writeLesson(lesson.path));
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Changed);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Different);
    // If it cannot be read, nobody knows that. Then its place is protected.
    ASSERT_TRUE(QFile::remove(lesson.path));
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Protected);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
    const std::atomic_bool cancelled{true};
    ASSERT_NO_FATAL_FAILURE(writeLesson(lesson.path));
    EXPECT_EQ(motrack::protectDamagedFile(*request, &cancelled), ProtectionAnswer::Closed);
}

TEST(MediaSwitch, DamageOfAnOldVersionDoesNotStopTheNewOne)
{
    Lesson lesson;
    const auto old = lesson.stored(MovieOne);
    StoredMediaDamage late{.projectFile = lesson.path, .saveId = old->saveId, .media = old->references[0].media.record};
    lesson.save(lesson.path);
    EXPECT_FALSE(lesson.sets.mediaDamaged(late));
    EXPECT_EQ(lesson.sets.savePath(lesson.opened.set), lesson.path);
    late.projectFile = lesson.elsewhere; // No project has to do with that file.
    EXPECT_FALSE(lesson.sets.mediaDamaged(late));

    // After a save to another file, the damaged old one is protected, and the project is saved to the new one.
    const auto before = lesson.stored(MovieOne);
    lesson.save(lesson.elsewhere);
    lesson.damageMovie(lesson.path);
    const auto request = lesson.sets.mediaDamaged(lesson.foundDamage(before));
    ASSERT_TRUE(request);
    EXPECT_EQ(lesson.sets.savePath(lesson.opened.set), lesson.elsewhere);
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Protected);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
    lesson.save(lesson.elsewhere);
}

/// The session knows this version after its save. So if it hears of the damage only after the next save, that does not count.
TEST(MediaSwitch, DamageAfterASaveNamesTheNewVersion)
{
    for (const int blocked : {0, 1})
    {
        SCOPED_TRACE(blocked);
        Lesson lesson;
        motrack::MovieWorker worker(0);
        lesson.expectFrame(worker, 0);
        lesson.blockReplacement(blocked);
        const auto report = lesson.save(lesson.path);
        ASSERT_TRUE(report.replaced());
        lesson.damageMovie(lesson.path);
        std::optional<StoredMediaDamage> found;
        for (int frame = 1; frame < FRAMES && !found; ++frame)
            found = worker.readFrame(lesson.request(MovieOne, frame)).damage;
        ASSERT_TRUE(found);
        EXPECT_EQ(found->saveId, writtenId(report));
        lesson.calls.answer = {};
        const auto request = lesson.begin();
        lesson.damageMovie(lesson.path); // Repairs it.
        const auto next = lesson.write(request, lesson.path);
        ASSERT_TRUE(next.replaced());
        std::ignore = lesson.sets.completeSave(request, lesson.path, next);
        EXPECT_FALSE(lesson.sets.mediaDamaged(*found));
        EXPECT_EQ(lesson.sets.savePath(lesson.opened.set), lesson.path);
    }
}

TEST(MediaSwitch, DamageThatASaveFindsProtectsTheFileToo)
{
    Lesson lesson;
    const auto block = lesson.damageMovie(lesson.path);
    const auto report = lesson.save(lesson.path, NativeSaveOutcome::Failed);
    ASSERT_TRUE(report.damage);
    EXPECT_EQ(report.damage->name, "movie.avi");
    EXPECT_EQ(report.damage->block, block);
    ASSERT_TRUE(lesson.sets.mediaDamaged(*report.damage));
    EXPECT_TRUE(lesson.sets.savePath(lesson.opened.set).isEmpty());
}

/// The frame was read from the new file before the window heard that the save is complete.
TEST(MediaSwitch, DamageOfTheNewFileBeforeItsSaveIsCompleteCounts)
{
    Lesson lesson;
    const auto old = lesson.stored(MovieOne);
    const auto request = lesson.begin();
    const auto report = lesson.write(request, lesson.path);
    ASSERT_TRUE(report.replaced());
    lesson.damageMovie(lesson.path);
    const auto found = lesson.foundDamage(old);
    EXPECT_EQ(found.saveId, writtenId(report));
    const auto protection = lesson.sets.mediaDamaged(found);
    ASSERT_TRUE(protection);
    std::ignore = lesson.sets.completeSave(request, lesson.path, report);
    EXPECT_TRUE(lesson.sets.savePath(lesson.opened.set).isEmpty());
    EXPECT_EQ(motrack::protectDamagedFile(*protection), ProtectionAnswer::Protected);
}

/// The same with a reader that was open during the save. It was moved to the new file, which the session does not know yet.
TEST(MediaSwitch, AMovedReaderReportsDamageBeforeItsSaveIsComplete)
{
    for (const bool saveAs : {false, true})
        for (const int blocked : {0, 1})
        {
            if (saveAs && blocked != 0)
                continue;
            SCOPED_TRACE(testing::Message() << saveAs << blocked);
            Lesson lesson;
            const auto to = saveAs ? lesson.elsewhere : lesson.path;
            const auto old = lesson.stored(MovieOne);
            motrack::MovieWorker worker(0);
            lesson.expectFrame(worker, 0);
            lesson.blockReplacement(blocked);
            const auto request = lesson.begin(saveAs);
            const auto report = lesson.write(request, to);
            ASSERT_TRUE(report.replaced());
            lesson.damageMovie(to);
            std::optional<StoredMediaDamage> found;
            for (int frame = 1; frame < FRAMES && !found; ++frame)
                found = worker.readFrame(lesson.request(MovieOne, frame, old)).damage;
            ASSERT_TRUE(found);
            EXPECT_EQ(found->projectFile, to);
            EXPECT_EQ(found->saveId, writtenId(report));
            const auto protection = lesson.sets.mediaDamaged(*found);
            ASSERT_TRUE(protection);
            // The old file of a Save As is not damaged.
            EXPECT_EQ(lesson.sets.savePath(lesson.opened.set), saveAs ? lesson.path : QString());
            EXPECT_FALSE(lesson.sets.mediaDamaged(*found));
            EXPECT_EQ(motrack::protectDamagedFile(*protection), ProtectionAnswer::Protected);
            std::ignore = lesson.sets.completeSave(request, to, report);
            EXPECT_TRUE(lesson.sets.savePath(lesson.opened.set).isEmpty());
            EXPECT_EQ(motrack::checkDestination(to), DestinationCheck::Protected);
        }
}

/// The frame was requested before the first save, read after it, and reported after the second one.
TEST(MediaSwitch, DamageOfAVersionBetweenTwoSavesDoesNotStopTheNewOne)
{
    Lesson lesson;
    const auto old = lesson.stored(MovieOne);
    const auto first = lesson.save(lesson.path);
    lesson.damageMovie(lesson.path);
    const auto found = lesson.foundDamage(old);
    EXPECT_EQ(found.saveId, writtenId(first));
    EXPECT_TRUE(found.newContents);
    lesson.damageMovie(lesson.path); // Repairs it.
    ASSERT_TRUE(lesson.save(lesson.path).replaced());
    EXPECT_FALSE(lesson.sets.mediaDamaged(found));
    EXPECT_EQ(lesson.sets.savePath(lesson.opened.set), lesson.path);
}

/// No source reads from the damaged file any more, but the next save would replace it.
TEST(MediaSwitch, DamageOfTheSaveTargetCountsWithoutItsSources)
{
    for (const bool saveAs : {false, true})
    {
        SCOPED_TRACE(saveAs);
        Lesson lesson;
        const auto linked = setFixture("linked-images.trk");
        auto incoming = std::make_unique<motrack::DocumentSession>();
        incoming->replace(motrack::importTrackerDocument(linked),
                          linked,
                          motrack::DocumentSourceKind::Project,
                          motrack::readSourceTarget(linked, linked));
        const auto other = lesson.session.addDocument(incoming, linked);
        ASSERT_TRUE(lesson.sets.add(lesson.opened.set, other.source));
        const auto old = lesson.stored(MovieOne);
        lesson.damageMovie(lesson.path);
        const auto found = lesson.foundDamage(old);
        std::vector<QUuid> sources;
        sources.reserve(lesson.opened.sources.size());
        for (const auto& source : lesson.opened.sources)
            sources.push_back(source.source);
        for (const int number : {MovieOne, MovieTwo, Pictures})
            lesson.session.hideDocument(lesson.document(number));
        for (const auto& source : sources)
            ASSERT_TRUE(lesson.sets.remove(source, motrack::WorkspaceDiscard::Confirmed));
        if (saveAs)
            lesson.save(lesson.elsewhere);
        ASSERT_EQ(lesson.sets.savePath(lesson.opened.set), saveAs ? lesson.elsewhere : lesson.path);
        const auto request = lesson.sets.mediaDamaged(found);
        ASSERT_TRUE(request);
        EXPECT_EQ(lesson.sets.savePath(lesson.opened.set), saveAs ? lesson.elsewhere : QString());
        EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Protected);
    }
}

TEST(MediaSwitch, ADamagedProjectFileIsProtectedToo)
{
    Lesson lesson;
    const auto bytes = readAll(lesson.path);
    const auto json = bytes.lastIndexOf("{\"checksum\"");
    ASSERT_GT(json, 0);
    ASSERT_NO_FATAL_FAILURE(damage(lesson.path, bytes.sliced(json, 5), 0));
    motrack::MovieWorker worker;
    const auto result = worker.readFrame(lesson.request(MovieOne, 0));
    EXPECT_EQ(result.failure, MediaFailure::Damaged);
    ASSERT_TRUE(result.damage);
    EXPECT_FALSE(result.damage->media);
    const auto request = lesson.sets.mediaDamaged(*result.damage);
    ASSERT_TRUE(request);
    EXPECT_EQ(motrack::protectDamagedFile(*request), ProtectionAnswer::Protected);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
}

/// Nobody wants to see that frame any more, but the file is damaged.
TEST(MediaSwitch, TheServicesReportTheDamageOfACancelledFrame)
{
    Lesson lesson;
    lesson.damageMovie(lesson.path);
    motrack::WorkspaceServices services;
    std::vector<StoredMediaDamage> found;
    std::vector<int> shown;
    QObject::connect(
        &services, &motrack::WorkspaceServices::damageFound, &services, [&](const StoredMediaDamage& one) { found.push_back(one); });
    QObject::connect(&services,
                     &motrack::WorkspaceServices::frameDecoded,
                     &services,
                     [&](const motrack::MovieFrameResult& result) { shown.push_back(result.request.frame); });
    // No result arrives before this thread handles events. So if the worker had enough time, it has read the damage when the
    // next request cancels the first one.
    std::size_t tries = 0;
    for (auto time = std::chrono::milliseconds(50); found.empty() && time < std::chrono::seconds(20); time *= 2)
    {
        services.requestFrame(lesson.request(MovieOne, 30)); // Near enough that the worker reads on to it, through the damage.
        std::this_thread::sleep_for(time);
        services.requestFrame(lesson.request(MovieOne, 0));
        ++tries;
        ASSERT_TRUE(soon([&] { return shown.size() == tries; }));
    }
    EXPECT_EQ(std::ranges::count(shown, 0), std::ssize(shown));
    ASSERT_FALSE(found.empty());
    EXPECT_EQ(found.front().projectFile, lesson.path);
    EXPECT_TRUE(lesson.sets.mediaDamaged(found.front()));
}

TEST(MediaSwitch, TheServicesProtectTheFileOnTheSaveWorker)
{
    Lesson lesson;
    lesson.damageMovie(lesson.path);
    motrack::WorkspaceServices services;
    std::vector<ProtectionAnswer> answers;
    QObject::connect(&services,
                     &motrack::WorkspaceServices::damagedFileProtected,
                     &services,
                     [&](const StoredMediaDamage& damage, ProtectionAnswer answer)
                     {
                         EXPECT_EQ(damage.projectFile, lesson.path);
                         answers.push_back(answer);
                     });
    const auto found = lesson.foundDamage();
    services.protect(lesson.sets.mediaDamaged(found));
    services.protect(lesson.sets.mediaDamaged(found)); // Nothing to do.
    ASSERT_TRUE(soon([&] { return !answers.empty(); }));
    EXPECT_EQ(answers, std::vector{ProtectionAnswer::Protected});
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
}

} // namespace
