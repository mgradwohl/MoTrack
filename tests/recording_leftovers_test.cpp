// What happens to the recordings that an earlier run of MoTrack left behind (#464). Only what is certainly worthless or saved goes
// without a question.

#include "recording_leftovers.hpp"

#include "capture_encoder.hpp"
#include "capture_folder.hpp"
#include "filesystem_path.hpp"
#include "native_replacement_calls.hpp"
#include "replacement_calls.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QSysInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

using motrack::CaptureFolder;
using motrack::ClipContent;
using motrack::LeftoverKind;
using motrack::LeftoverSearch;
using motrack::LockedRecording;
using motrack::RecordingPhase;
using motrack::RecordingState;

constexpr auto CLIP = "a recording with some bytes";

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

class RecordingLeftovers : public testing::Test
{
  protected:
    RecordingLeftovers()
    {
        auto root = motrack::ownRecordingRoot(m_Directory.path());
        if (!root || !QDir(m_Directory.path()).mkdir("videos"))
            throw std::runtime_error("No place for the test.");
        m_Roots.push_back(std::move(*root));
        m_Search.content = [this](const QString&, const std::atomic_bool&)
        {
            return m_Content;
        };
    }
    /// A folder that a program left behind. `clip` is missing if it is null.
    void leave(std::optional<RecordingState> state, const QByteArray& clip, bool crashed = true)
    {
        auto locked = LockedRecording::create(m_Roots.front());
        if (!locked)
            throw std::runtime_error("No folder for the test.");
        m_Path = locked->folder().path();
        {
            CaptureFolder folder(std::move(*locked));
            if (!clip.isNull())
                write(folder.clipPath(), clip);
            if (state && (state->phase == RecordingPhase::Removing || state->phase == RecordingPhase::Discarded ||
                          state->phase == RecordingPhase::Saved))
                state->clip = folder.clipMark();
            if (state && !folder.writeState(*state))
                throw std::runtime_error("No state for the test.");
        }
        if (crashed) // Its lock file is still there. No process has this number, on any system.
            write(m_Path + ".lock",
                  "2147483646\nMoTrack\n" + QSysInfo::machineHostName().toUtf8() + "\n" + QSysInfo::machineUniqueId() + "\n\n");
    }
    [[nodiscard]] std::vector<motrack::RecordingLeftover> find()
    {
        return motrack::findRecordingLeftovers(m_Roots, m_Cancelled, m_Search);
    }
    void expectRemoved()
    {
        EXPECT_TRUE(find().empty());
        EXPECT_FALSE(QFileInfo::exists(m_Path));
        EXPECT_FALSE(QFileInfo::exists(m_Path + ".lock"));
    }
    void expectLeftAlone()
    {
        EXPECT_TRUE(find().empty());
        EXPECT_TRUE(QFileInfo::exists(m_Path));
    }
    void expectOffered(LeftoverKind kind)
    {
        const auto found = find();
        ASSERT_EQ(found.size(), 1U);
        EXPECT_EQ(found.front().kind, kind);
        EXPECT_TRUE(QFileInfo::exists(m_Path));
        EXPECT_TRUE(find().empty()); // Another window does not get it meanwhile.
        m_OfferedPhase = found.front().state.phase;
    }
    [[nodiscard]] QString target() const
    {
        return m_Directory.path() + "/videos/one.mov";
    }
    [[nodiscard]] RecordingState saving() const
    {
        return {.phase = RecordingPhase::Saving, .target = target(), .part = ".one.mov.part"};
    }

    QTemporaryDir m_Directory;
    std::vector<motrack::RecordingRoot> m_Roots;
    LeftoverSearch m_Search;
    ClipContent m_Content = ClipContent::Movie;
    std::atomic_bool m_Cancelled{false};
    QString m_Path;
    RecordingPhase m_OfferedPhase = RecordingPhase::Recording;
};

TEST_F(RecordingLeftovers, ARecordingThatCanBeOpenedIsOfferedInEveryState)
{
    for (const auto phase :
         {RecordingPhase::Recording, RecordingPhase::Finishing, RecordingPhase::Finished, RecordingPhase::Saving, RecordingPhase::Kept})
    {
        leave(RecordingState{.phase = phase}, CLIP);
        expectOffered(LeftoverKind::Movie);
        EXPECT_EQ(contentOf(m_Path + "/capture.mov"), CLIP);
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
    leave(std::nullopt, CLIP);
    expectOffered(LeftoverKind::Movie);
}

TEST_F(RecordingLeftovers, AfterLaterItIsOfferedAgainAtOnce)
{
    m_Content = ClipContent::Uncertain;
    for (const auto& state : {std::optional<RecordingState>{},
                              std::optional(RecordingState{.phase = RecordingPhase::Recording}),
                              std::optional(RecordingState{.phase = RecordingPhase::Finishing}),
                              std::optional(saving()),
                              std::optional(RecordingState{.phase = RecordingPhase::Kept, .target = target()})})
    {
        leave(state, CLIP);
        expectOffered(LeftoverKind::OnlyData);
        const auto first = m_OfferedPhase;
        expectOffered(LeftoverKind::OnlyData);
        EXPECT_EQ(m_OfferedPhase, first);
        m_Content = ClipContent::NoMovie; // Also then it is not removed any more.
        expectOffered(LeftoverKind::OnlyData);
        m_Content = ClipContent::Uncertain;
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
}

TEST_F(RecordingLeftovers, OnlyOneThatWasNeverFinishedAndIsNoMovieGoesWithoutAQuestion)
{
    m_Content = ClipContent::NoMovie;
    leave(RecordingState{.phase = RecordingPhase::Recording}, CLIP);
    expectRemoved();

    for (const auto phase : {RecordingPhase::Finishing, RecordingPhase::Finished, RecordingPhase::Kept})
    {
        leave(RecordingState{.phase = phase}, CLIP);
        expectOffered(LeftoverKind::OnlyData);
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
    leave(std::nullopt, CLIP);
    expectOffered(LeftoverKind::OnlyData);
    ASSERT_TRUE(QDir(m_Path).removeRecursively());

    m_Content = ClipContent::Uncertain;
    leave(RecordingState{.phase = RecordingPhase::Recording}, CLIP);
    expectOffered(LeftoverKind::OnlyData);
    ASSERT_TRUE(QDir(m_Path).removeRecursively());

    m_Content = ClipContent::Unreadable;
    leave(RecordingState{.phase = RecordingPhase::Recording}, CLIP);
    expectLeftAlone();
}

TEST_F(RecordingLeftovers, AnUnknownFileKeepsAnUnfinishedRecording)
{
    m_Content = ClipContent::NoMovie;
    leave(RecordingState{.phase = RecordingPhase::Recording}, CLIP);
    write(m_Path + "/notes.txt", "from the student");
    expectOffered(LeftoverKind::OnlyData);
}

TEST_F(RecordingLeftovers, ADecidedRemovalGoesOn)
{
    for (const auto phase : {RecordingPhase::Removing, RecordingPhase::Discarded, RecordingPhase::Saved})
    {
        leave(RecordingState{.phase = phase}, CLIP);
        expectRemoved();
        leave(RecordingState{.phase = phase}, {}, false);
        expectRemoved();
    }
}

TEST_F(RecordingLeftovers, ADecisionAboutAnotherFileDeletesNothing)
{
    for (const auto phase : {RecordingPhase::Removing, RecordingPhase::Discarded, RecordingPhase::Saved})
    {
        leave(RecordingState{.phase = phase}, CLIP);
        ASSERT_TRUE(QFile::rename(m_Path + "/capture.mov", m_Path + ".mov"));
        write(m_Path + "/capture.mov", "another movie, which was never saved");
        expectOffered(LeftoverKind::Movie);
        EXPECT_EQ(m_OfferedPhase, RecordingPhase::Finished);
        expectOffered(LeftoverKind::Movie); // It stays so.
        EXPECT_EQ(contentOf(m_Path + "/capture.mov"), "another movie, which was never saved");
        ASSERT_TRUE(QDir(m_Path).removeRecursively());

        leave(RecordingState{.phase = phase}, CLIP);
        write(m_Path + "/capture.mov", "");
        expectRemoved(); // There is nothing to lose.
    }
}

TEST_F(RecordingLeftovers, AFolderWithoutARecordingGoesUnlessSomethingIsUncertain)
{
    for (const auto& clip : {QByteArray(), QByteArray("")})
    {
        for (const auto phase : {RecordingPhase::Recording, RecordingPhase::Finishing, RecordingPhase::Finished})
        {
            leave(RecordingState{.phase = phase}, clip);
            expectRemoved();
        }
        for (const auto phase : {RecordingPhase::Saving, RecordingPhase::Kept})
        {
            leave(RecordingState{.phase = phase, .target = target()}, clip);
            expectOffered(LeftoverKind::NotConfirmed);
            ASSERT_TRUE(QDir(m_Path).removeRecursively());
        }
        leave(std::nullopt, clip);
        write(m_Path + "/state.json", "{");
        expectOffered(LeftoverKind::NotConfirmed);
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
}

TEST_F(RecordingLeftovers, WithoutALockFileAnOwnerGetsADay)
{
    m_Content = ClipContent::NoMovie;
    const auto now = m_Search.now;
    for (const auto& state : {std::optional<RecordingState>{},
                              std::optional(RecordingState{.phase = RecordingPhase::Recording}),
                              std::optional(RecordingState{.phase = RecordingPhase::Finishing})})
    {
        m_Search.now = now;
        leave(state, CLIP, false);
        expectLeftAlone();
        m_Search.now = now.addDays(2);
        expectOffered(LeftoverKind::OnlyData); // Never removed: no lock shows that its owner has ended.
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
    m_Search.now = now;
    leave(RecordingState{.phase = RecordingPhase::Finished}, CLIP, false); // As after "Later".
    expectOffered(LeftoverKind::OnlyData);
}

TEST_F(RecordingLeftovers, SaysWhichRecordingsItCouldNotCheck)
{
    const auto unchecked = [this]
    {
        motrack::UncheckedRecordings result;
        EXPECT_TRUE(motrack::findRecordingLeftovers(m_Roots, m_Cancelled, m_Search, &result).empty());
        EXPECT_FALSE(result.driveFull);
        return result.folders;
    };
    // A folder has the name of the lock file, so it can neither be read nor written. A full drive also refuses a lock file.
    leave(RecordingState{.phase = RecordingPhase::Finished}, CLIP, false);
    ASSERT_TRUE(QDir().mkdir(m_Path + ".lock"));
    EXPECT_EQ(unchecked(), QStringList{m_Path});
    EXPECT_EQ(contentOf(m_Path + "/capture.mov"), CLIP);
    ASSERT_TRUE(QDir().rmdir(m_Path + ".lock"));

    // Damaged: nobody can say who has it.
    write(m_Path + ".lock", "2147483646\nMoTrack\n");
    EXPECT_EQ(unchecked(), QStringList{m_Path});
    ASSERT_TRUE(QFile::remove(m_Path + ".lock"));

    {
        const auto offered = find(); // Another MoTrack window has it. Then, there is nothing to say.
        ASSERT_EQ(offered.size(), 1U);
        EXPECT_TRUE(unchecked().isEmpty());
    }
    ASSERT_TRUE(QDir(m_Path).removeRecursively());

    leave(RecordingState{.phase = RecordingPhase::Recording}, {}, false); // Without a movie, there is nothing to miss.
    ASSERT_TRUE(QDir().mkdir(m_Path + ".lock"));
    EXPECT_TRUE(unchecked().isEmpty());
}

TEST_F(RecordingLeftovers, OnAFullDriveItWritesNothingAndSaysWhatItFound)
{
    leave(RecordingState{.phase = RecordingPhase::Finished}, CLIP); // After a crash: its lock file is still there.
    const auto lock = contentOf(m_Path + ".lock");
    qint64 free = motrack::SPACE_FOR_LOCKS - 1;
    m_Search.freeSpace = [&free](const QString&)
    {
        return free;
    };
    motrack::UncheckedRecordings unchecked;
    EXPECT_TRUE(motrack::findRecordingLeftovers(m_Roots, m_Cancelled, m_Search, &unchecked).empty());
    EXPECT_TRUE(unchecked.driveFull);
    EXPECT_EQ(unchecked.folders, QStringList{m_Path});
    EXPECT_EQ(contentOf(m_Path + ".lock"), lock);

    free = motrack::SPACE_FOR_LOCKS;
    const auto offered = find();
    ASSERT_EQ(offered.size(), 1U);
    free = 0; // A window that has it is no reason for a note.
    unchecked = {};
    EXPECT_TRUE(motrack::findRecordingLeftovers(m_Roots, m_Cancelled, m_Search, &unchecked).empty());
    EXPECT_TRUE(unchecked.folders.isEmpty());
    EXPECT_FALSE(unchecked.driveFull);
}

TEST_F(RecordingLeftovers, ADamagedLockFileHidesARecordingOnlyForADay)
{
    const auto now = m_Search.now;
    m_Content = ClipContent::NoMovie;
    for (const auto& text : {QByteArray(""), QByteArray("2147483646\nMoTrack\n"), QByteArray(64, '\0')})
    {
        m_Search.now = now;
        leave(RecordingState{.phase = RecordingPhase::Recording}, CLIP, false);
        write(m_Path + ".lock", text);
        expectLeftAlone();
        EXPECT_EQ(contentOf(m_Path + ".lock"), text);

        m_Search.now = now.addDays(2);
        {
            // Its owner is still writing it, or another program holds it.
            auto user = motrack::detail::systemReplacementCalls().openOwn(m_Path + ".lock", motrack::detail::OwnAccess::Alone);
            ASSERT_TRUE(user);
            expectLeftAlone();
        }
        expectOffered(LeftoverKind::OnlyData); // Never removed: nobody can say who had it.
        EXPECT_FALSE(QFileInfo::exists(m_Path + ".lock"));
        EXPECT_FALSE(QFileInfo::exists(m_Path + ".repair.lock"));
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
    leave(RecordingState{.phase = RecordingPhase::Finished}, {}, false);
    write(m_Path + ".lock", "");
    expectLeftAlone(); // Also without a recording.
    leave(RecordingState{.phase = RecordingPhase::Discarded}, CLIP, false);
    write(m_Path + ".lock", "");
    expectRemoved(); // That was decided before.
}

TEST_F(RecordingLeftovers, ALockFileOfAnotherComputerIsNeverRepaired)
{
    leave(RecordingState{.phase = RecordingPhase::Finished}, CLIP, false);
    const QByteArray text = "2147483646\nMoTrack\nanother-computer\nanother-id\nanother-boot\n";
    write(m_Path + ".lock", text);
    m_Search.now = m_Search.now.addYears(1);
    expectLeftAlone();
    EXPECT_EQ(contentOf(m_Path + ".lock"), text);
}

TEST_F(RecordingLeftovers, AFolderFromANewerVersionIsLeftAlone)
{
    leave(std::nullopt, CLIP);
    write(m_Path + "/state.json", "{\"format\":2,\"state\":\"saved\"}\n");
    expectLeftAlone();
    EXPECT_EQ(contentOf(m_Path + "/capture.mov"), CLIP);
}

TEST_F(RecordingLeftovers, AnInterruptedSaveIsConfirmedByTheContentOnly)
{
    leave(saving(), CLIP);
    write(target(), CLIP);
    expectRemoved();
    EXPECT_EQ(contentOf(target()), CLIP);

    leave(saving(), CLIP);
    write(target(), QByteArray(CLIP).replace("some", "more")); // As long as the recording.
    expectOffered(LeftoverKind::Movie);
    EXPECT_EQ(contentOf(m_Path + "/capture.mov"), CLIP);
    ASSERT_TRUE(QDir(m_Path).removeRecursively());

    // A hard link that the save made. Deleting one of its names does not delete the recording.
    leave(saving(), CLIP);
    ASSERT_TRUE(QFile::remove(target()));
    {
        std::error_code error;
        std::filesystem::create_hard_link(motrack::toFilesystemPath(m_Path + "/capture.mov"), motrack::toFilesystemPath(target()), error);
        ASSERT_FALSE(error);
    }
    expectRemoved();
    EXPECT_EQ(contentOf(target()), CLIP);
}

TEST_F(RecordingLeftovers, ASavedCopyCannotChangeUntilTheRecordingIsGone)
{
    motrack::test::HookedCalls calls;
    m_Search.calls = &calls;
    int removals = 0;
    calls.before = [&](const motrack::test::CallEvent& event)
    {
        if (event.call != motrack::test::Call::Remove || !event.path.endsWith("capture.mov"))
            return;
        ++removals;
#ifdef Q_OS_WIN
        EXPECT_FALSE(QFile(target()).open(QIODevice::ReadWrite));
        EXPECT_FALSE(QFile::remove(target()));
#endif
    };
    write(target(), CLIP);
    leave(saving(), CLIP);
    expectRemoved();
    EXPECT_EQ(removals, 1);
    EXPECT_EQ(contentOf(target()), CLIP);
}

TEST_F(RecordingLeftovers, ADamagedStateWithoutARecordingIsShownAgainAfterLater)
{
    leave(std::nullopt, {});
    write(m_Path + "/state.json", "damaged");
    expectOffered(LeftoverKind::NotConfirmed);
    expectOffered(LeftoverKind::NotConfirmed); // Now without a lock file.
}

TEST_F(RecordingLeftovers, AMovedRecordingCannotBeConfirmed)
{
    write(target(), CLIP);
    leave(saving(), {});
    expectOffered(LeftoverKind::NotConfirmed);
    EXPECT_EQ(contentOf(target()), CLIP);
}

TEST_F(RecordingLeftovers, AnInterruptedCopyIsOnlyDeletedIfTheRecordingContainsIt)
{
    const auto part = m_Directory.path() + "/videos/.one.mov.part";
    for (const auto& bytes : {QByteArray(""), QByteArray(CLIP).first(5), QByteArray(CLIP)})
    {
        leave(saving(), CLIP);
        write(part, bytes);
        expectOffered(LeftoverKind::Movie);
        EXPECT_FALSE(QFileInfo::exists(part));
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
    for (const auto& bytes : {QByteArray("something else"), QByteArray(CLIP) + "!"})
    {
        leave(saving(), CLIP);
        write(part, bytes);
        expectOffered(LeftoverKind::Movie);
        EXPECT_EQ(contentOf(part), bytes);
        ASSERT_TRUE(QDir(m_Path).removeRecursively());
    }
    leave(saving(), {});
    write(part, CLIP);
    expectOffered(LeftoverKind::NotConfirmed);
    EXPECT_EQ(contentOf(part), CLIP); // The only copy.
}

TEST_F(RecordingLeftovers, ACancelledSearchOffersAndDeletesNothing)
{
    const auto cancel = [this](const QString&, const std::atomic_bool&)
    {
        m_Cancelled = true;
        return ClipContent::NoMovie;
    };
    for (const auto phase : {RecordingPhase::Recording, RecordingPhase::Finishing})
    {
        m_Cancelled = false;
        m_Search.content = cancel;
        leave(RecordingState{.phase = phase}, CLIP);
        expectLeftAlone();
        EXPECT_EQ(contentOf(m_Path + "/capture.mov"), CLIP);
    }
    // The second one can be a whole movie, so it does not wait for a day.
    m_Cancelled = false;
    m_Search.content = [](const QString&, const std::atomic_bool&)
    {
        return ClipContent::Movie;
    };
    expectOffered(LeftoverKind::Movie);
}

TEST_F(RecordingLeftovers, OldAndForeignFoldersAreNotTouched)
{
    const auto root = m_Roots.front().folder.path();
    for (const auto* name : {"motrack-capture-AbCdEf", "videos"})
    {
        ASSERT_TRUE(QDir(root).mkdir(name));
        write(root + "/" + name + "/capture.mov", CLIP);
    }
    EXPECT_TRUE(find().empty());
    EXPECT_EQ(contentOf(root + "/motrack-capture-AbCdEf/capture.mov"), CLIP);
    EXPECT_EQ(contentOf(root + "/videos/capture.mov"), CLIP);
}

TEST_F(RecordingLeftovers, RealMoviesAreRecognized)
{
    const auto path = m_Directory.path() + "/real.mov";
    const auto record = [&path](bool finished)
    {
        motrack::CaptureEncoder encoder(path);
        QImage image(64, 48, QImage::Format_RGB32);
        image.fill(Qt::red);
        for (int frame = 0; frame < 5; ++frame)
            encoder.write(motrack::captureImageFromQImage(image), std::chrono::milliseconds(frame * 33));
        if (finished)
            static_cast<void>(encoder.finish());
    };
    record(true);
    EXPECT_EQ(motrack::clipContent(path, m_Cancelled), ClipContent::Movie);
    record(false); // As after a crash.
    EXPECT_EQ(motrack::clipContent(path, m_Cancelled), ClipContent::NoMovie);
    EXPECT_EQ(motrack::clipContent(m_Directory.path() + "/missing.mov", m_Cancelled), ClipContent::Unreadable);
    m_Cancelled = true;
    EXPECT_EQ(motrack::clipContent(path, m_Cancelled), ClipContent::Unreadable);
}

} // namespace
