// What MoTrack may delete in the folder of a recording, and when (#464). A finished recording is only deleted after a confirmed
// save or a confirmed Discard, also if something fails or MoTrack ends in between.

#include "capture_folder.hpp"

#include "local_media_path.hpp"
#include "replacement_calls.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <array>
#include <expected>
#include <optional>
#include <stdexcept>
#include <utility>

#ifdef Q_OS_WIN
// clang-format off
#include <qt_windows.h>
// clang-format on
#else
#include <sys/stat.h>
#endif

namespace
{

using motrack::CaptureFolder;
using motrack::LockedRecording;
using motrack::RecordingPhase;
using motrack::RecordingState;
using motrack::RemovalResult;
using motrack::StateProblem;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;
using motrack::test::Call;
using motrack::test::CallEvent;
using motrack::test::HookedCalls;

constexpr std::array ALLOWED{RecordingPhase::Saved, RecordingPhase::Discarded, RecordingPhase::Removing};

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
        throw std::runtime_error("Could not write a test file.");
}

/// What the file takes on the drive, and not its size.
qint64 spaceOnDrive(const QString& path)
{
#ifdef Q_OS_WIN
    auto* file = CreateFileW(reinterpret_cast<const wchar_t*>(QDir::toNativeSeparators(path).utf16()),
                             FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ,
                             nullptr,
                             OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL,
                             nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return -1;
    FILE_STANDARD_INFO info{};
    const bool known = GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info)) != 0;
    CloseHandle(file);
    if (!known)
        return -1;
    return info.AllocationSize.QuadPart;
#else
    struct stat status{};
    return ::stat(QFile::encodeName(path).constData(), &status) == 0 ? qint64{status.st_blocks} * 512 : -1;
#endif
}

class CaptureFolderTest : public testing::Test
{
  protected:
    /// The folder of a recording with a clip and the state "finished".
    [[nodiscard]] CaptureFolder finished()
    {
        auto locked = LockedRecording::create(root());
        if (!locked)
            throw std::runtime_error("No folder for the test.");
        m_Folder = locked->folder().path();
        CaptureFolder result(std::move(*locked), m_Calls);
        write(result.clipPath(), "a movie");
        if (!result.writeState({.phase = RecordingPhase::Finished}))
            throw std::runtime_error("No state for the test.");
        return result;
    }
    /// As the next start of MoTrack finds it.
    [[nodiscard]] CaptureFolder again()
    {
        auto locked = LockedRecording::leftover(root(), QFileInfo(m_Folder).fileName());
        if (!locked)
            throw std::runtime_error("The folder cannot be used again.");
        return {std::move(*locked), m_Calls};
    }
    [[nodiscard]] bool hasClip() const
    {
        return QFileInfo::exists(m_Folder + "/capture.mov");
    }
    void failAll(Call call)
    {
        m_Calls.answer = [call](const CallEvent& event)
        {
            return event.call == call ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 5, .cause = "made up"})
                                      : std::nullopt;
        };
    }

    HookedCalls m_Calls;
    QString m_Folder;

  private:
    [[nodiscard]] motrack::RecordingRoot root() const
    {
        auto made = motrack::ownRecordingRoot(m_Directory.path());
        if (!made)
            throw std::runtime_error("No place for the test.");
        return std::move(*made);
    }
    QTemporaryDir m_Directory;
};

TEST_F(CaptureFolderTest, ANewerMoTrackKeepsItsReserve)
{
    auto folder = finished();
    write(m_Folder + "/reserve", "space");
    write(m_Folder + "/state.json", R"({"format": 99})");
    ASSERT_EQ(folder.readState().error_or(StateProblem::Missing), StateProblem::Unknown);
    EXPECT_EQ(folder.remove({.phase = RecordingPhase::Discarded}), RemovalResult::Kept);
    EXPECT_TRUE(QFileInfo::exists(m_Folder + "/reserve"));
}

TEST_F(CaptureFolderTest, TheReserveReallyTakesSpace)
{
    auto folder = finished();
    const auto path = m_Folder + "/reserve";
    const auto made = folder.makeReserve(1 << 20);
    if (made == CaptureFolder::Reserve::NotPossible)
        GTEST_SKIP() << "This drive cannot set space aside.";
    if (made == CaptureFolder::Reserve::Full)
        GTEST_SKIP() << "This drive has less than 1 MB free.";
    ASSERT_EQ(made, CaptureFolder::Reserve::Made);
    EXPECT_GE(spaceOnDrive(path), 1 << 20);
    EXPECT_TRUE(folder.releaseReserve());
    EXPECT_FALSE(QFileInfo::exists(path));
    EXPECT_FALSE(folder.releaseReserve()); // There is nothing more to give back.
    EXPECT_TRUE(hasClip());
}

TEST_F(CaptureFolderTest, OnlyThreeStatesLetARecordingBeDeleted)
{
    for (const auto phase :
         {RecordingPhase::Recording, RecordingPhase::Finishing, RecordingPhase::Finished, RecordingPhase::Saving, RecordingPhase::Kept})
    {
        auto recording = finished();
        EXPECT_EQ(recording.remove({.phase = phase}), RemovalResult::Kept);
        EXPECT_TRUE(hasClip());
        EXPECT_EQ(recording.readState(), RecordingState{.phase = RecordingPhase::Finished});
    }
    for (const auto phase : ALLOWED)
    {
        {
            auto recording = finished();
            EXPECT_EQ(recording.remove({.phase = phase}), RemovalResult::Removed);
        }
        EXPECT_FALSE(QFileInfo::exists(m_Folder));
        EXPECT_FALSE(QFileInfo::exists(m_Folder + ".lock"));
    }
}

TEST_F(CaptureFolderTest, LettingGoOfARecordingKeepsIt)
{
    static_cast<void>(finished());
    EXPECT_TRUE(hasClip());
    EXPECT_EQ(again().readState(), RecordingState{.phase = RecordingPhase::Finished});
}

TEST_F(CaptureFolderTest, ARemovalThatWasInterruptedGoesOnAtTheNextStart)
{
    for (const auto phase : ALLOWED)
    {
        // Stop after each deletion: none, the clip, the state.
        for (int deletions = 0; deletions < 2; ++deletions)
        {
            {
                auto recording = finished();
                int done = 0;
                m_Calls.answer = [&done, deletions](const CallEvent& event)
                {
                    const bool stopped = event.call == Call::Remove && done++ >= deletions;
                    return stopped ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 5, .cause = "made up"}) : std::nullopt;
                };
                EXPECT_EQ(recording.remove({.phase = phase}), deletions == 0 ? RemovalResult::Kept : RemovalResult::FilesLeft);
                m_Calls.answer = {};
            }
            auto next = again();
            const auto state = next.readState();
            ASSERT_TRUE(state) << deletions;
            EXPECT_EQ(state->phase, phase);
            EXPECT_EQ(next.remove(*state), RemovalResult::Removed);
        }
    }
}

TEST_F(CaptureFolderTest, WithoutAWrittenStateOnlyAConfirmedRemovalGoesOn)
{
    for (const auto call : {Call::Create, Call::Sync, Call::Rename})
    {
        for (const auto phase : ALLOWED)
        {
            auto recording = finished();
            failAll(call);
            const bool automatic = phase == RecordingPhase::Removing;
            EXPECT_EQ(recording.remove({.phase = phase}), automatic ? RemovalResult::Kept : RemovalResult::Removed);
            EXPECT_EQ(hasClip(), automatic);
            m_Calls.answer = {};
        }
    }
}

TEST_F(CaptureFolderTest, AStateThatCouldNotBeWrittenLeavesTheOldOne)
{
    auto recording = finished();
    for (const auto call : {Call::Create, Call::Sync, Call::Rename})
    {
        failAll(call);
        EXPECT_FALSE(recording.writeState({.phase = RecordingPhase::Saving, .target = "C:/videos/one.mov"}));
        m_Calls.answer = {};
        EXPECT_EQ(recording.readState(), RecordingState{.phase = RecordingPhase::Finished});
    }
    EXPECT_TRUE(recording.writeState({.phase = RecordingPhase::Kept}));
    EXPECT_TRUE(recording.forgetState());
    EXPECT_EQ(recording.readState(), std::unexpected(StateProblem::Missing));
    EXPECT_TRUE(hasClip());
}

TEST_F(CaptureFolderTest, AFolderFromANewerVersionIsNeverRemoved)
{
    auto recording = finished();
    write(m_Folder + "/state.json", "{\"format\":2,\"state\":\"finished\"}\n");
    EXPECT_EQ(recording.readState(), std::unexpected(StateProblem::Unknown));
    for (const auto phase : ALLOWED)
        EXPECT_EQ(recording.remove({.phase = phase}), RemovalResult::Kept);
    EXPECT_TRUE(hasClip());
    write(m_Folder + "/state.json", "{");
    EXPECT_EQ(recording.readState(), std::unexpected(StateProblem::Damaged));
}

TEST_F(CaptureFolderTest, AForeignFileStaysAndStopsAnAutomaticRemoval)
{
    auto recording = finished();
    write(m_Folder + "/notes.txt", "from the student");
    EXPECT_EQ(recording.remove({.phase = RecordingPhase::Removing}), RemovalResult::Kept);
    EXPECT_TRUE(hasClip());
    EXPECT_EQ(recording.remove({.phase = RecordingPhase::Discarded}), RemovalResult::FilesLeft);
    EXPECT_FALSE(hasClip());
    EXPECT_TRUE(QFileInfo::exists(m_Folder + "/notes.txt"));
}

TEST_F(CaptureFolderTest, OnlyTheCheckedClipIsDeleted)
{
    auto recording = finished();
    const auto checked = motrack::localFileIdentity(recording.clipPath());
    ASSERT_TRUE(checked);
    ASSERT_TRUE(QFile::rename(recording.clipPath(), m_Folder + "/../elsewhere.mov"));
    write(recording.clipPath(), "another movie");
    EXPECT_EQ(recording.remove({.phase = RecordingPhase::Saved}, checked), RemovalResult::Kept);
    EXPECT_TRUE(hasClip());
    EXPECT_TRUE(QFileInfo::exists(m_Folder + "/../elsewhere.mov"));
    // The next start would believe a state that allows the removal.
    EXPECT_EQ(recording.readState(), RecordingState{.phase = RecordingPhase::Finished});
}

TEST_F(CaptureFolderTest, TheStateSaysWhichClipMayBeDeleted)
{
    for (const auto phase : ALLOWED)
    {
        auto recording = finished();
        const auto mark = recording.clipMark();
        ASSERT_FALSE(mark.isEmpty());
        failAll(Call::Remove); // As if MoTrack ended here.
        EXPECT_EQ(recording.remove({.phase = phase}), RemovalResult::Kept);
        m_Calls.answer = {};
        const auto state = recording.readState();
        ASSERT_TRUE(state);
        EXPECT_EQ(state->phase, phase);
        EXPECT_EQ(state->clip, mark);
        write(recording.clipPath(), "the same file with another movie");
        EXPECT_NE(recording.clipMark(), mark);
        EXPECT_EQ(recording.remove(*state), RemovalResult::Kept);
        EXPECT_TRUE(hasClip());
    }
}

TEST_F(CaptureFolderTest, AClipThatIsALinkIsNotDeletedAndNotFollowed)
{
#ifdef Q_OS_WIN
    GTEST_SKIP() << "Links to files need special rights on Windows.";
#else
    auto recording = finished();
    const auto target = m_Folder + "/../elsewhere.mov";
    ASSERT_TRUE(QFile::rename(recording.clipPath(), target));
    ASSERT_TRUE(QFile::link(target, recording.clipPath()));
    EXPECT_EQ(recording.remove({.phase = RecordingPhase::Discarded}), RemovalResult::Kept);
    EXPECT_TRUE(QFileInfo::exists(target));
#endif
}

#ifdef Q_OS_WIN
TEST_F(CaptureFolderTest, AClipThatAnotherProgramHasOpenIsDeletedTheNextTime)
{
    auto recording = finished();
    QFile reader(recording.clipPath());
    ASSERT_TRUE(reader.open(QIODevice::ReadOnly));
    EXPECT_EQ(recording.remove({.phase = RecordingPhase::Discarded}), RemovalResult::Kept);
    reader.close();
    const auto state = recording.readState();
    ASSERT_TRUE(state);
    EXPECT_EQ(recording.remove(*state), RemovalResult::Removed);
}
#else
TEST_F(CaptureFolderTest, NothingIsDeletedWithoutTheLocks)
{
    auto recording = finished();
    ASSERT_TRUE(QFile::remove(m_Folder + ".lock"));
    for (const auto phase : ALLOWED)
        EXPECT_EQ(recording.remove({.phase = phase}), RemovalResult::Kept);
    EXPECT_FALSE(recording.writeState({.phase = RecordingPhase::Saved}));
    EXPECT_FALSE(recording.forgetState());
    EXPECT_TRUE(hasClip());
    EXPECT_EQ(recording.readState(), RecordingState{.phase = RecordingPhase::Finished});
}
#endif

} // namespace
