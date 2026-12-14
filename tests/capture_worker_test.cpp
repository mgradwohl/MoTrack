// The worker that writes a recording also writes down what happened to it (#466): it finishes the movie if its window is
// destroyed, and only a confirmed Discard deletes it.

#include "capture_folder.hpp"
#include "capture_pipeline.hpp"
#include "recording_leftovers.hpp"
#include "replacement_calls.hpp"
#include "video_reader.hpp"

#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QVideoFrame>
#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace
{

using motrack::CaptureFolder;
using motrack::CapturePipeline;
using motrack::LockedRecording;
using motrack::RecordingPhase;
using motrack::StateProblem;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;
using motrack::test::Call;
using motrack::test::CallEvent;

class CaptureWorker : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Pipeline = std::make_unique<CapturePipeline>();
        m_Folder = std::make_shared<CaptureFolder>(lock(), m_Calls);
        m_Clip = m_Folder->clipPath();
        m_Path = m_Folder->recording().folder().path();
    }
    void record(int frames)
    {
        ASSERT_TRUE(m_Pipeline->startRecording(m_Folder));
        const auto sink = m_Pipeline->frameSink();
        for (int frame = 0; frame < frames; ++frame)
        {
            QImage image(64, 48, QImage::Format_RGB32);
            image.fill(QColor::fromHsv(frame * 40, 200, 200));
            QVideoFrame next(image);
            next.setStartTime(5'000'000 + frame * 33'000);
            sink(next);
        }
    }
    [[nodiscard]] std::optional<RecordingPhase> phase() const
    {
        const auto state = m_Folder->readState();
        return state ? std::optional(state->phase) : std::nullopt;
    }
    void failStates(int from, int count)
    {
        m_Calls.answer = [from, count, seen = 0](const CallEvent& event) mutable
        {
            const bool isState = event.call == Call::Rename && event.path.endsWith("state.json");
            const int number = isState ? ++seen : 0;
            return number >= from && number < from + count
                       ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 5, .cause = "made up"})
                       : std::nullopt;
        };
    }

    motrack::test::HookedCalls m_Calls;
    std::unique_ptr<CapturePipeline> m_Pipeline;
    std::shared_ptr<CaptureFolder> m_Folder;
    QString m_Clip;
    QString m_Path;
    QTemporaryDir m_Directory;

  private:
    LockedRecording lock()
    {
        const auto root = motrack::ownRecordingRoot(m_Directory.path());
        if (!root)
            throw std::runtime_error("No place for the test.");
        auto locked = LockedRecording::create(*root);
        if (!locked)
            throw std::runtime_error("No folder for the test.");
        return std::move(*locked);
    }
};

TEST_F(CaptureWorker, AStoppedRecordingIsFinishedAndDescribed)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    record(5);
    m_Pipeline->stopRecording();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    const auto state = m_Folder->readState();
    ASSERT_TRUE(state);
    EXPECT_EQ(state->phase, RecordingPhase::Finished);
    EXPECT_EQ(state->frames, 5);
    EXPECT_EQ(state->durationUs, 4 * 33'000);
    EXPECT_EQ(state->width, 64);
    EXPECT_EQ(state->height, 48);
    EXPECT_EQ(state->size, QFileInfo(m_Clip).size());
    EXPECT_TRUE(state->ended);
}

TEST_F(CaptureWorker, ADestroyedWindowLosesNoFrameThatWaits)
{
    record(5); // Most of them still wait in the queue.
    m_Pipeline.reset();
    EXPECT_EQ(phase(), RecordingPhase::Finished);
    EXPECT_EQ(m_Folder->readState()->frames, 5);
    const std::atomic_bool cancelled{false};
    EXPECT_EQ(motrack::buildMovieIndex(m_Clip, motrack::VideoOrientation::Display, cancelled).frameTimes.size(), 5U);
}

TEST_F(CaptureWorker, ADiscardIsCompletedAlsoIfTheWindowIsDestroyed)
{
    record(5);
    m_Pipeline->cancelRecording();
    m_Pipeline.reset();
    EXPECT_FALSE(QFileInfo::exists(m_Path));
}

TEST_F(CaptureWorker, ARecordingThatFailsIsOfferedAtOnce)
{
    QSignalSpy failed(m_Pipeline.get(), &CapturePipeline::recordingFailed);
    m_Pipeline->setBeforeFrame(
        [](qint64 frames)
        {
            if (frames == 3)
                throw std::runtime_error("the drive is full");
        });
    record(5);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !failed.isEmpty(); }));
    EXPECT_EQ(phase(), RecordingPhase::Finished);
    EXPECT_GT(QFileInfo(m_Clip).size(), 0);
    m_Folder.reset(); // Its lock file goes, as in the window.
    std::vector<motrack::RecordingRoot> roots;
    roots.push_back(std::move(*motrack::ownRecordingRoot(m_Directory.path())));
    const std::atomic_bool cancelled{false};
    EXPECT_EQ(motrack::findRecordingLeftovers(roots, cancelled).size(), 1U);
}

TEST_F(CaptureWorker, ARecordingThatFillsTheDriveIsOfferedWithoutAState)
{
    QSignalSpy failed(m_Pipeline.get(), &CapturePipeline::recordingFailed);
    m_Pipeline->setBeforeFrame(
        [](qint64 frames)
        {
            if (frames == 3)
                throw std::runtime_error("the drive is full");
        });
    failStates(2, 100); // Only "recording" was written.
    record(5);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !failed.isEmpty(); }));
    ASSERT_EQ(phase(), RecordingPhase::Recording);
    std::vector<motrack::RecordingRoot> roots;
    roots.push_back(std::move(*motrack::ownRecordingRoot(m_Directory.path())));
    const std::atomic_bool cancelled{false};
    EXPECT_TRUE(motrack::examineFailedRecording(m_Folder, motrack::RecordingPlace::Own, roots, cancelled));
    EXPECT_GT(QFileInfo(m_Clip).size(), 0);
}

TEST_F(CaptureWorker, TheReserveIsThereDuringARecordingAndGoneAfterwards)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    std::atomic<qint64> reserved{0};
    m_Pipeline->setBeforeFrame([&, path = m_Path + "/reserve"](qint64) { reserved = QFileInfo(path).size(); });
    record(2);
    m_Pipeline->stopRecording();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    EXPECT_EQ(reserved, motrack::RECORDING_RESERVE);
    EXPECT_FALSE(QFileInfo::exists(m_Path + "/reserve"));
    EXPECT_FALSE(finished.front().front().value<motrack::CaptureResult>().driveFull);
}

TEST_F(CaptureWorker, AFailedWriteUsesTheReserveAndEndsTheRecording)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    // The drive is full after 2000 bytes, until the reserve is gone.
    m_Pipeline->setWrite([path = m_Path + "/reserve"](QFile& file, const char* bytes, std::int64_t size) -> std::int64_t
                         { return file.pos() + size > 2'000 && QFileInfo::exists(path) ? -1 : file.write(bytes, size); });
    ASSERT_TRUE(m_Pipeline->startRecording(m_Folder));
    const auto sink = m_Pipeline->frameSink();
    for (int frame = 0; frame < 400 && finished.isEmpty(); ++frame)
    {
        QImage image(640, 480, QImage::Format_RGB32);
        image.fill(QColor::fromHsv(frame % 36 * 10, 200, 200));
        QVideoFrame next(image);
        next.setStartTime(5'000'000 + frame * 33'000);
        sink(next);
        QTest::qWait(1);
    }
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    const auto result = finished.front().front().value<motrack::CaptureResult>();
    EXPECT_TRUE(result.driveFull);
    EXPECT_GT(result.frames, 0);
    EXPECT_EQ(phase(), RecordingPhase::Finished);
    const std::atomic_bool cancelled{false};
    EXPECT_EQ(motrack::buildMovieIndex(m_Clip, motrack::VideoOrientation::Display, cancelled).frameTimes.size(),
              static_cast<std::size_t>(result.frames));
}

TEST_F(CaptureWorker, AStoppedRecordingThatNeedsTheReserveDidNotEndByItself)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    std::atomic<int> refused{0};
    m_Pipeline->setWrite(
        [&refused, path = m_Path + "/reserve"](QFile& file, const char* bytes, std::int64_t size) -> std::int64_t
        {
            if (file.pos() == 0 || !QFileInfo::exists(path))
                return file.write(bytes, size);
            ++refused;
            return -1;
        });
    record(2); // After the header, FFmpeg keeps such small frames in its buffer until the end.
    m_Pipeline->stopRecording();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    const auto result = finished.front().front().value<motrack::CaptureResult>();
    EXPECT_EQ(refused, 1);
    EXPECT_EQ(result.frames, 2);
    EXPECT_FALSE(result.driveFull);
    EXPECT_FALSE(QFileInfo::exists(m_Path + "/reserve"));
}

TEST_F(CaptureWorker, AFullDriveIsNoticedBeforeTheFirstFrame)
{
    QSignalSpy failed(m_Pipeline.get(), &CapturePipeline::recordingFailed);
#ifdef Q_OS_WIN
    constexpr int FULL = 112;
#else
    constexpr int FULL = ENOSPC;
#endif
    m_Calls.answer = [](const CallEvent& event)
    {
        return event.call == Call::Allocate ? std::optional(CallAnswer{.result = CallResult::Failed, .error = FULL, .cause = "full"})
                                            : std::nullopt;
    };
    record(1);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !failed.isEmpty(); }));
    EXPECT_TRUE(failed.front().front().toString().contains("full"));
    EXPECT_FALSE(QFileInfo::exists(m_Path));
}

TEST_F(CaptureWorker, ADriveThatCannotSetSpaceAsideStillRecords)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    m_Calls.answer = [](const CallEvent& event)
    {
        return event.call == Call::Allocate ? std::optional(CallAnswer{.result = CallResult::NotSupported, .error = 1, .cause = {}})
                                            : std::nullopt;
    };
    record(3);
    m_Pipeline->stopRecording();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    EXPECT_EQ(phase(), RecordingPhase::Finished);
}

TEST_F(CaptureWorker, TheReserveCountsAsFreeSpace)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    std::atomic_int asked = 0;
    m_Pipeline->setFreeSpace(
        [&asked](const QString&)
        {
            ++asked;
            return motrack::LEAST_FREE_SPACE - motrack::RECORDING_RESERVE;
        });
    m_Pipeline->setBeforeFrame(
        [](qint64 frames)
        {
            if (frames == 2)
                QThread::msleep(1'100); // It asks once a second.
        });
    record(5);
    m_Pipeline->stopRecording();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    const auto result = finished.front().front().value<motrack::CaptureResult>();
    EXPECT_GT(asked, 0);
    EXPECT_FALSE(result.driveFull);
    EXPECT_EQ(result.frames, 5);
}

TEST_F(CaptureWorker, WithoutAReserveARecordingEndsEarlier)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    m_Calls.answer = [](const CallEvent& event)
    {
        return event.call == Call::Allocate ? std::optional(CallAnswer{.result = CallResult::NotSupported, .error = 1, .cause = {}})
                                            : std::nullopt;
    };
    m_Pipeline->setFreeSpace([](const QString&) { return motrack::LEAST_FREE_SPACE - 1; });
    m_Pipeline->setBeforeFrame(
        [](qint64 frames)
        {
            if (frames == 2)
                QThread::msleep(1'100); // It asks once a second.
        });
    record(30); // More than can wait.
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    const auto result = finished.front().front().value<motrack::CaptureResult>();
    EXPECT_TRUE(result.driveFull);
    EXPECT_EQ(result.frames, 3);
    EXPECT_EQ(result.dropped, 0); // All dropped ones came after the end of the clip.
}

TEST_F(CaptureWorker, ARecordingEndsWhileThereIsStillSpace)
{
    QSignalSpy finished(m_Pipeline.get(), &CapturePipeline::recordingFinished);
    QString asked;
    m_Pipeline->setFreeSpace(
        [&asked](const QString& folder)
        {
            asked = folder;
            return motrack::LEAST_FREE_SPACE - motrack::RECORDING_RESERVE - 1;
        });
    m_Pipeline->setBeforeFrame(
        [](qint64 frames)
        {
            if (frames == 2)
                QThread::msleep(1'100); // It asks once a second.
        });
    record(5);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !finished.isEmpty(); }));
    const auto result = finished.front().front().value<motrack::CaptureResult>();
    EXPECT_TRUE(result.driveFull);
    EXPECT_EQ(result.frames, 3);
    EXPECT_EQ(asked, m_Path);
    EXPECT_EQ(phase(), RecordingPhase::Finished);
    const std::atomic_bool cancelled{false};
    EXPECT_EQ(motrack::buildMovieIndex(m_Clip, motrack::VideoOrientation::Display, cancelled).frameTimes.size(), 3U);
}

TEST_F(CaptureWorker, AnOldReserveNeitherHidesNorKeepsARecording)
{
    m_Pipeline.reset();
    ASSERT_TRUE(m_Folder->writeState({.phase = RecordingPhase::Finished}));
    ASSERT_EQ(m_Folder->makeReserve(1'000), CaptureFolder::Reserve::Made);
    {
        QFile clip(m_Clip);
        ASSERT_TRUE(clip.open(QIODevice::WriteOnly));
        ASSERT_GT(clip.write("something"), 0);
    }
    m_Folder.reset(); // As after a crash.
    std::vector<motrack::RecordingRoot> roots;
    roots.push_back(std::move(*motrack::ownRecordingRoot(m_Directory.path())));
    const std::atomic_bool cancelled{false};
    const auto found = motrack::findRecordingLeftovers(roots, cancelled);
    ASSERT_EQ(found.size(), 1U);
    EXPECT_FALSE(QFileInfo::exists(m_Path + "/reserve"));
    ASSERT_EQ(found.front().folder->makeReserve(1'000), CaptureFolder::Reserve::Made);
    EXPECT_EQ(found.front().folder->remove({.phase = RecordingPhase::Discarded}), motrack::RemovalResult::Removed);
    EXPECT_FALSE(QFileInfo::exists(m_Path));
}

TEST_F(CaptureWorker, ARecordingWithoutAFrameLeavesNothingBehind)
{
    QSignalSpy failed(m_Pipeline.get(), &CapturePipeline::recordingFailed);
    record(0);
    m_Pipeline->stopRecording();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !failed.isEmpty(); }));
    EXPECT_FALSE(QFileInfo::exists(m_Path));
}

TEST_F(CaptureWorker, AFinishedMovieIsNeverLeftWithTheStateRecording)
{
    failStates(2, 1); // "Finishing" cannot be written, and "finished" can.
    record(3);
    m_Pipeline.reset();
    EXPECT_EQ(phase(), RecordingPhase::Finished);
}

TEST_F(CaptureWorker, IfNoStateCanBeWrittenTheOldOneIsRemoved)
{
    failStates(2, 2);
    record(3);
    m_Pipeline.reset();
    EXPECT_EQ(m_Folder->readState(), std::unexpected(StateProblem::Missing));
    EXPECT_TRUE(QFileInfo::exists(m_Clip));
}

TEST_F(CaptureWorker, AMovieThatTheDriveDidNotConfirmIsNotCalledFinished)
{
    m_Calls.answer = [](const CallEvent& event)
    {
        // The state has a name, and the movie was not made through these calls.
        return event.call == Call::Sync && event.path.isEmpty()
                   ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 5, .cause = "made up"})
                   : std::nullopt;
    };
    record(3);
    m_Pipeline.reset();
    EXPECT_EQ(phase(), RecordingPhase::Finishing);
    EXPECT_TRUE(QFileInfo::exists(m_Clip));
}

} // namespace
