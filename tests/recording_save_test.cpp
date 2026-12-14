// Saving a recording (#478). MoTrack's copy is only deleted if the file at the target is certainly the recording.

#include "recording_save.hpp"

#include "capture_folder.hpp"
#include "filesystem_path.hpp"
#include "replacement_calls.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace
{

using motrack::CaptureFolder;
using motrack::LockedRecording;
using motrack::RecordingPhase;
using motrack::RecordingSave;
using motrack::RecordingSaveResult;
using motrack::RecordingState;
using motrack::RemovalResult;
using motrack::detail::CallAnswer;
using motrack::detail::CallResult;
using motrack::test::Call;
using motrack::test::CallEvent;
using motrack::test::HookedCalls;
using Way = motrack::RecordingSave::Way;

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
        throw std::runtime_error("Could not write a test file.");
}

QByteArray contentOf(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(missing)");
}

class RecordingSaveTest : public testing::Test
{
  protected:
    RecordingSaveTest() : m_Folder(make()), m_Save(m_Folder, {.phase = RecordingPhase::Finished}, {m_Root}, m_Calls)
    {
        write(m_Folder.clipPath(), "a movie");
        if (!m_Folder.writeState({.phase = RecordingPhase::Finished}) || !QDir(m_Directory.path()).mkdir("videos"))
            throw std::runtime_error("Could not prepare the test.");
    }
    [[nodiscard]] QString target(const QString& name = "one.mov") const
    {
        return m_Directory.path() + "/videos/" + name;
    }
    [[nodiscard]] QStringList videos() const
    {
        return QDir(m_Directory.path() + "/videos").entryList(QDir::Files | QDir::Hidden, QDir::Name);
    }
    /// The recording is still there and can be saved again.
    void expectKept(RecordingPhase phase = RecordingPhase::Finished)
    {
        EXPECT_EQ(contentOf(m_Folder.clipPath()), "a movie");
        const auto state = m_Folder.readState();
        ASSERT_TRUE(state);
        EXPECT_EQ(state->phase, phase);
    }
    void expectFolderGone()
    {
        EXPECT_FALSE(QFileInfo::exists(m_Folder.recording().folder().path()));
    }

    QTemporaryDir m_Directory;
    HookedCalls m_Calls;
    QString m_Root;
    CaptureFolder m_Folder;
    RecordingSave m_Save;

  private:
    CaptureFolder make()
    {
        auto root = motrack::ownRecordingRoot(m_Directory.path());
        if (!root)
            throw std::runtime_error("No place for the test.");
        m_Root = root->folder.path();
        auto locked = LockedRecording::create(*root);
        if (!locked)
            throw std::runtime_error("No folder for the test.");
        return {std::move(*locked), m_Calls};
    }
};

class EachWay : public RecordingSaveTest, public testing::WithParamInterface<std::pair<Way, bool>>
{};

TEST_P(EachWay, TheFileIsSavedAndTheFolderRemoved)
{
    const auto [way, replace] = GetParam();
    if (replace)
        write(target(), "an older file");
    const auto report = m_Save.saveAs(target(), replace, way);
    EXPECT_EQ(report.result, RecordingSaveResult::Saved) << report.cause.toStdString();
    EXPECT_FALSE(report.hasClip);
    EXPECT_EQ(contentOf(target()), "a movie");
    EXPECT_EQ(videos(), QStringList{"one.mov"});
    expectFolderGone();
}

INSTANTIATE_TEST_SUITE_P(
    Ways,
    EachWay,
    testing::Values(std::pair{Way::Any, false}, std::pair{Way::Any, true}, std::pair{Way::Copy, false}, std::pair{Way::Copy, true}));

TEST_F(RecordingSaveTest, AnExistingFileIsNotTouchedWithoutTheStudentsConsent)
{
    write(target(), "an older file");
    for (const auto way : {Way::Any, Way::Copy})
    {
        const auto report = m_Save.saveAs(target(), false, way);
        EXPECT_EQ(report.result, RecordingSaveResult::TargetExists);
        EXPECT_TRUE(report.hasClip);
        EXPECT_EQ(contentOf(target()), "an older file");
        expectKept();
    }
    // One that appears at the last moment.
    m_Calls.before = [this](const CallEvent& event)
    {
        if (event.call == Call::Rename && event.path.endsWith("late.mov"))
            write(target("late.mov"), "from another program");
    };
    EXPECT_EQ(m_Save.saveAs(target("late.mov"), false, Way::Copy).result, RecordingSaveResult::TargetExists);
    EXPECT_EQ(contentOf(target("late.mov")), "from another program");
    EXPECT_EQ(videos(), (QStringList{"late.mov", "one.mov"}));
    expectKept();
}

TEST_F(RecordingSaveTest, ATargetThatAlreadyIsTheRecordingSurvives)
{
    // A rename between two names of one file reports success on Linux and macOS, and moves nothing.
    std::filesystem::create_hard_link(motrack::toFilesystemPath(m_Folder.clipPath()), motrack::toFilesystemPath(target()));
    EXPECT_EQ(m_Save.saveAs(target(), true).result, RecordingSaveResult::Saved);
    EXPECT_EQ(contentOf(target()), "a movie");
    expectFolderGone();
}

TEST_F(RecordingSaveTest, AFolderThatMoTrackCleansUpIsRefused)
{
    const auto parent = m_Directory.path();
    ASSERT_TRUE(QDir(parent).mkpath("motrack-capture-AbCdEf/sub"));
    for (const auto& path : {m_Folder.clipPath(),
                             m_Folder.recording().folder().path() + "/other.mov",
                             m_Root + "/other.mov",
                             m_Root + "/../recordings/other.mov",
                             parent + "/motrack-capture-AbCdEf/sub/other.mov"})
    {
        EXPECT_EQ(m_Save.saveAs(path, true).result, RecordingSaveResult::InCaptureFolder) << path.toStdString();
        expectKept();
    }
    EXPECT_EQ(m_Save.saveAs(parent + "/missing/one.mov", true).result, RecordingSaveResult::CannotCheck);
    expectKept();
}

TEST_F(RecordingSaveTest, AFileThatReplacedTheSavedOneDoesNotCount)
{
    m_Calls.after = [this](const CallEvent& event)
    {
        if (event.call != Call::SyncFolder || !event.path.endsWith("videos"))
            return;
        ASSERT_TRUE(QFile::remove(target()));
        write(target(), "a lie!!"); // As long as the recording.
    };
    for (const auto way : {Way::Any, Way::Copy})
    {
        const auto report = m_Save.saveAs(target(), false, way);
        EXPECT_EQ(report.result, RecordingSaveResult::NotConfirmed);
        EXPECT_TRUE(report.hasClip);
        EXPECT_EQ(contentOf(target()), "a lie!!"); // MoTrack deletes nothing there.
        expectKept();
        ASSERT_TRUE(QFile::remove(target()));
    }
}

TEST_F(RecordingSaveTest, AMovedFileThatIsGoneIsNotCalledSaved)
{
    m_Calls.after = [this](const CallEvent& event)
    {
        if (event.call == Call::SyncFolder && event.path.endsWith("videos"))
            QFile::remove(target());
    };
    const auto report = m_Save.saveAs(target(), true);
    EXPECT_EQ(report.result, RecordingSaveResult::NotConfirmed);
    EXPECT_FALSE(report.hasClip);
    const auto state = m_Folder.readState(); // The next start can still say where it was.
    ASSERT_TRUE(state);
    EXPECT_EQ(state->phase, RecordingPhase::Saving);
    EXPECT_EQ(state->target, target());
}

TEST_F(RecordingSaveTest, ACopyThatCannotBeWrittenLeavesNothingBehind)
{
    for (const auto call : {Call::Create, Call::Sync, Call::Rename})
    {
        m_Calls.answer = [call](const CallEvent& event)
        {
            const bool isPart = event.path.contains("videos");
            return event.call == call && isPart ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 28, .cause = "no space"})
                                                : std::nullopt;
        };
        const auto report = m_Save.saveAs(target(), false, Way::Copy);
        EXPECT_EQ(report.result, RecordingSaveResult::Failed);
        EXPECT_EQ(report.cause, "no space");
        EXPECT_TRUE(videos().isEmpty());
        expectKept();
    }
}

TEST_F(RecordingSaveTest, TheOriginalOfADamagedProjectThatIsOpenIsNeverReplaced)
{
    write(target("damaged.motrack"), "kept");
    {
        const auto protection = motrack::protectOriginal(target("damaged.motrack"));
        for (const auto way : {Way::Any, Way::Copy})
        {
            const auto report = m_Save.saveAs(target("damaged.motrack"), true, way);
            EXPECT_EQ(report.result, RecordingSaveResult::Protected);
            EXPECT_EQ(report.check, motrack::DestinationCheck::Protected);
            EXPECT_EQ(contentOf(target("damaged.motrack")), "kept");
            EXPECT_EQ(videos(), QStringList{"damaged.motrack"});
            expectKept();
        }
    }
    // Closing the project ends the protection.
    EXPECT_EQ(m_Save.saveAs(target("damaged.motrack"), true).result, RecordingSaveResult::Saved);
}

TEST_F(RecordingSaveTest, AnotherDriveGetsACheckedCopyAndNothingIsDeletedBefore)
{
    // What the system says if the target is on another drive: it cannot move the file, and must not copy it by itself.
    int refusals = 0;
    m_Calls.answer = [&, clip = m_Folder.clipPath()](const CallEvent& event) -> std::optional<CallAnswer>
    {
        const bool moves = (event.call == Call::ByName || event.call == Call::Rename) && event.path == target();
        if (!moves || refusals++ > 0)
            return std::nullopt;
        return CallAnswer{.result = CallResult::Failed, .error = 17, .cause = "another drive"};
    };
    m_Calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Create && event.path.endsWith(".part"))
            EXPECT_EQ(contentOf(m_Folder.clipPath()), "a movie");
    };
    EXPECT_EQ(m_Save.saveAs(target(), true).result, RecordingSaveResult::Saved);
    EXPECT_GE(refusals, 1); // Also says that the move went through these calls.
    EXPECT_EQ(contentOf(target()), "a movie");
    EXPECT_EQ(videos(), QStringList{"one.mov"});
    expectFolderGone();
}

TEST_F(RecordingSaveTest, ARealOtherDriveWorksToo)
{
    // The build folder on Windows CI, and the memory drive on Linux.
    const QStorageInfo own(m_Directory.path());
    for (const auto& place : {QDir::currentPath(), QString("/dev/shm")})
    {
        const QStorageInfo other(place);
        if (!QFileInfo(place).isWritable() || !other.isValid() || other.rootPath() == own.rootPath())
            continue;
        QTemporaryDir folder(place + "/motrack-test-XXXXXX");
        ASSERT_TRUE(folder.isValid());
        const auto path = folder.filePath("one.mov");
        write(path, "old");
        const auto report = m_Save.saveAs(path, true);
        EXPECT_TRUE(report.result == RecordingSaveResult::Saved || report.result == RecordingSaveResult::SavedAndKept);
        EXPECT_EQ(contentOf(path), "a movie");
        return;
    }
    GTEST_SKIP() << "This computer has no other drive that the tests may use.";
}

TEST_F(RecordingSaveTest, ATargetThatAnotherProgramHasOpenForAMomentIsWaitedFor)
{
    int blocked = 0;
    m_Calls.answer = [&](const CallEvent& event)
    {
        return event.call == Call::OpenOwn && event.path == target() && ++blocked <= 3
                   ? std::optional(CallAnswer{.result = CallResult::Blocked, .error = 32, .cause = "in use"})
                   : std::nullopt;
    };
    m_Calls.paused = [] {};
    EXPECT_EQ(m_Save.saveAs(target(), false, Way::Copy).result, RecordingSaveResult::Saved);
    EXPECT_EQ(m_Calls.pauses, 3);
    expectFolderGone();
}

TEST_F(RecordingSaveTest, ACopyCannotChangeBetweenTheCheckAndTheDeletion)
{
    int tries = 0;
    m_Calls.before = [&](const CallEvent& event)
    {
        if (event.call != Call::Remove || event.path != m_Folder.clipPath())
            return;
        ++tries;
        QFile other(target());
#ifdef Q_OS_WIN
        EXPECT_FALSE(other.open(QIODevice::ReadWrite));
        EXPECT_FALSE(QFile::remove(target()));
#endif
    };
    EXPECT_EQ(m_Save.saveAs(target(), false, Way::Copy).result, RecordingSaveResult::Saved);
    EXPECT_EQ(tries, 1);
    EXPECT_EQ(contentOf(target()), "a movie");
    expectFolderGone();
}

TEST_F(RecordingSaveTest, ACopyThatWasChangedInPlaceRightAfterItWasWrittenDoesNotCount)
{
    bool changed = false;
    m_Calls.before = [&](const CallEvent& event)
    {
        if (event.call != Call::OpenOwn || event.path != target() || std::exchange(changed, true))
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // Some systems count time in steps.
        QFile other(target());
        ASSERT_TRUE(other.open(QIODevice::ReadWrite));
        ASSERT_EQ(other.write("X"), 1);
    };
    EXPECT_EQ(m_Save.saveAs(target(), false, Way::Copy).result, RecordingSaveResult::NotConfirmed);
    EXPECT_TRUE(changed);
    expectKept();
}

class UnconfirmedSave : public RecordingSaveTest
{
  protected:
    void SetUp() override
    {
        m_Calls.answer = [](const CallEvent& event)
        {
            const bool asked = event.call == Call::Sync && event.path.contains("videos");
            return asked ? std::optional(CallAnswer{.result = CallResult::NotSupported, .error = 1, .cause = {}}) : std::nullopt;
        };
        const auto report = m_Save.saveAs(target(), false, Way::Copy);
        ASSERT_EQ(report.result, RecordingSaveResult::SavedAndKept);
        EXPECT_TRUE(report.hasClip);
        EXPECT_EQ(contentOf(target()), "a movie");
        expectKept(RecordingPhase::Kept);
    }
};

TEST_F(UnconfirmedSave, TheCopyIsDeletedWhenTheStudentConfirmsIt)
{
    EXPECT_EQ(m_Save.deleteCopy(), RemovalResult::Removed);
    EXPECT_EQ(contentOf(target()), "a movie");
    expectFolderGone();
}

TEST_F(UnconfirmedSave, TheSavedFileCanBeUsedWhileTheQuestionIsOpen)
{
    {
        QFile other(target());
        EXPECT_TRUE(other.open(QIODevice::ReadWrite)); // Windows would refuse this if MoTrack still had it open.
    }
    ASSERT_TRUE(QFile::rename(target(), target("moved.mov"))); // Or the drive is gone.
    EXPECT_EQ(m_Save.deleteCopy(), RemovalResult::Kept);
    expectKept(RecordingPhase::Kept);
    ASSERT_TRUE(QFile::rename(target("moved.mov"), target()));
    EXPECT_EQ(m_Save.deleteCopy(), RemovalResult::Removed);
}

TEST_F(UnconfirmedSave, TheCopyStaysIfTheSavedFileWasChangedInPlace)
{
    const auto time = QFileInfo(target()).lastModified();
    {
        QFile other(target());
        ASSERT_TRUE(other.open(QIODevice::ReadWrite));
        ASSERT_EQ(other.write("X"), 1);
        ASSERT_TRUE(other.flush());
        ASSERT_TRUE(other.setFileTime(time, QFileDevice::FileModificationTime)); // The same size and time as before.
    }
    EXPECT_EQ(m_Save.deleteCopy(), RemovalResult::Kept);
    expectKept(RecordingPhase::Kept);
}

TEST_F(UnconfirmedSave, TheCopyStaysIfTheComparisonIsCancelled)
{
    EXPECT_EQ(m_Save.deleteCopy([](qint64) { return false; }), RemovalResult::Kept);
    expectKept(RecordingPhase::Kept);
}

TEST_F(UnconfirmedSave, AChangeDuringTheComparisonIsNoticedOrImpossible)
{
    const auto change = [this](qint64)
    {
        QFile other(target());
        const bool changed = other.open(QIODevice::Append) && other.write("X") == 1;
#ifdef Q_OS_WIN
        EXPECT_FALSE(changed);
        EXPECT_FALSE(QFile::remove(target()));
#else
        EXPECT_TRUE(changed);
#endif
        return true;
    };
#ifdef Q_OS_WIN
    EXPECT_EQ(m_Save.deleteCopy(change), RemovalResult::Removed);
    EXPECT_EQ(contentOf(target()), "a movie");
#else
    EXPECT_EQ(m_Save.deleteCopy(change), RemovalResult::Kept);
    expectKept(RecordingPhase::Kept);
#endif
}

TEST_F(RecordingSaveTest, AHardLinkThatTheDriveDidNotConfirmCanAlsoLoseItsCopy)
{
    m_Calls.answer = [](const CallEvent& event)
    {
        const bool isClip = event.call == Call::Sync && event.path.isEmpty(); // Only the state was made through these calls.
        return isClip ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 5, .cause = {}}) : std::nullopt;
    };
    const auto report = m_Save.saveAs(target(), false);
    m_Calls.answer = {};
    ASSERT_EQ(report.result, RecordingSaveResult::SavedAndKept);
    EXPECT_EQ(m_Save.deleteCopy(), RemovalResult::Removed);
    EXPECT_EQ(contentOf(target()), "a movie");
    expectFolderGone();
}

TEST_F(UnconfirmedSave, AFailedSaveAfterwardsKeepsTheQuestionOpen)
{
    EXPECT_EQ(m_Save.saveAs(target(), false).result, RecordingSaveResult::TargetExists);
    expectKept(RecordingPhase::Kept);
}

TEST_F(RecordingSaveTest, AMovedFileThatCannotBeConfirmedLeavesNoCopy)
{
    m_Calls.answer = [](const CallEvent& event)
    {
        return event.call == Call::SyncFolder && event.path.endsWith("videos")
                   ? std::optional(CallAnswer{.result = CallResult::Failed, .error = 5, .cause = "made up"})
                   : std::nullopt;
    };
    const auto report = m_Save.saveAs(target(), true);
    EXPECT_EQ(report.result, RecordingSaveResult::SavedNoCopy);
    EXPECT_FALSE(report.hasClip);
    EXPECT_EQ(contentOf(target()), "a movie");
    EXPECT_TRUE(QFileInfo::exists(m_Folder.recording().folder().path())); // Until the window has shown it.
}

} // namespace
