// The places of waiting recordings and their locks (#464). Two programs must never work on the same recording, and nothing may
// lead MoTrack into a folder that somebody else controls.

#include "recording_folder.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSysInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <expected>
#include <stdexcept>
#include <string>
#include <utility>

#ifndef Q_OS_WIN
#include <sys/stat.h>
#endif

namespace
{

using motrack::FolderProblem;
using motrack::LockedRecording;
using motrack::ownRecordingRoot;
using motrack::RecordingPlace;
using motrack::RecordingRoot;
using motrack::temporaryRecordingRoot;

template <typename T> T valueOf(std::expected<T, FolderProblem> result)
{
    if (!result)
        throw std::runtime_error("Problem " + std::to_string(static_cast<int>(result.error())));
    return std::move(*result);
}

template <typename T> FolderProblem problemOf(const std::expected<T, FolderProblem>& result)
{
    if (result)
        throw std::runtime_error("This must fail.");
    return result.error();
}

void write(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
        throw std::runtime_error("Could not write a test file.");
}

class RecordingFolder : public testing::Test
{
  protected:
    [[nodiscard]] QString path(const QString& name) const
    {
        return QDir(m_Directory.path()).filePath(name);
    }
    [[nodiscard]] RecordingRoot root() const
    {
        return valueOf(ownRecordingRoot(m_Directory.path()));
    }
    /// The name of a folder that nobody holds any more. It has no lock file.
    [[nodiscard]] static QString leftBehind(const RecordingRoot& root)
    {
        return QFileInfo(valueOf(LockedRecording::create(root)).folder().path()).fileName();
    }

  private:
    QTemporaryDir m_Directory;
};

TEST(FreeSpace, IsUnknownIfTheDriveDoesNotKnowIt)
{
    const QTemporaryDir directory;
    EXPECT_GT(motrack::freeSpaceOf(directory.path()), 0);
#ifdef Q_OS_LINUX
    EXPECT_EQ(motrack::freeSpaceOf("/proc"), -1); // It says 0 for everything.
#endif
    EXPECT_EQ(motrack::freeSpaceOf(directory.filePath("missing")), -1);
}

TEST_F(RecordingFolder, ThePlacesAreMadeOnceAndUsedAgain)
{
    const auto first = root().folder.path();
    EXPECT_TRUE(first.endsWith("/MoTrack/recordings"));
    EXPECT_EQ(root().folder.path(), first);

    const auto fallback = valueOf(temporaryRecordingRoot(path({})));
    EXPECT_EQ(fallback.place, RecordingPlace::Temporary);
    EXPECT_EQ(valueOf(temporaryRecordingRoot(path({}))).folder.path(), fallback.folder.path());

    EXPECT_EQ(problemOf(ownRecordingRoot("relative")), FolderProblem::Failed);
    EXPECT_EQ(problemOf(ownRecordingRoot(path("missing"))), FolderProblem::Failed);
    EXPECT_FALSE(QFileInfo::exists(path("missing")));
}

TEST_F(RecordingFolder, AFileInThePlaceOfAFolderIsNotUsed)
{
    write(path("MoTrack"), "a file");
    EXPECT_FALSE(ownRecordingRoot(path({})));
    EXPECT_EQ(QFileInfo(path("MoTrack")).size(), 6);
}

TEST_F(RecordingFolder, ALinkInThePlaceOfAFolderIsNotFollowed)
{
    ASSERT_TRUE(QDir().mkpath(path("elsewhere")));
#ifdef Q_OS_WIN
    // A junction needs no special rights, unlike a symbolic link.
    ASSERT_EQ(
        QProcess::execute("cmd.exe",
                          {"/c", "mklink", "/J", QDir::toNativeSeparators(path("MoTrack")), QDir::toNativeSeparators(path("elsewhere"))}),
        0);
#else
    ASSERT_TRUE(QFile::link(path("elsewhere"), path("MoTrack")));
#endif
    EXPECT_EQ(problemOf(ownRecordingRoot(path({}))), FolderProblem::Unsafe);
    EXPECT_TRUE(QDir(path("elsewhere")).isEmpty());
}

#ifndef Q_OS_WIN
TEST_F(RecordingFolder, AFolderThatOthersCanWriteToIsNotUsedOrChanged)
{
    const auto folder = root().folder.path();
    const auto owner = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner;
    const auto others = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup | QFileDevice::ReadOther |
                        QFileDevice::WriteOther | QFileDevice::ExeOther;
    EXPECT_EQ(QFileInfo(folder).permissions() & others, QFileDevice::Permissions{});
    for (const auto more : {QFileDevice::WriteGroup, QFileDevice::WriteOther})
    {
        ASSERT_TRUE(QFile::setPermissions(folder, owner | more));
        EXPECT_EQ(problemOf(ownRecordingRoot(path({}))), FolderProblem::Unsafe);
        EXPECT_TRUE(QFileInfo(folder).permissions().testFlag(more));
    }
}

TEST_F(RecordingFolder, TheFoldersAreMadePrivateWhateverTheUserChoseForNewOnes)
{
    for (const mode_t mask : {0002, 0022, 0000})
    {
        const auto data = path(QString::number(mask));
        ASSERT_TRUE(QDir().mkdir(data));
        const auto before = ::umask(mask);
        const auto made = ownRecordingRoot(data);
        ::umask(before);
        ASSERT_TRUE(made);
        for (const auto& folder : {data + "/MoTrack", data + "/MoTrack/recordings"})
        {
            struct stat status{};
            ASSERT_EQ(::stat(QFile::encodeName(folder).constData(), &status), 0);
            EXPECT_EQ(status.st_mode & 0777, 0700U) << mask;
        }
    }
}
#endif

TEST_F(RecordingFolder, OnlyOneCanHaveARecording)
{
    const auto places = root();
    QString name;
    {
        const auto owner = valueOf(LockedRecording::create(places));
        name = QFileInfo(owner.folder().path()).fileName();
        EXPECT_TRUE(motrack::isRecordingFolderName(name));
        EXPECT_TRUE(owner.stillOurs());
        EXPECT_EQ(problemOf(LockedRecording::leftover(places, name)), FolderProblem::Busy);
        EXPECT_TRUE(owner.stillOurs()); // The attempt changed nothing.
    }
    EXPECT_FALSE(QFileInfo::exists(places.folder.path() + '/' + name + ".lock"));
    const auto next = valueOf(LockedRecording::leftover(places, name));
    EXPECT_TRUE(next.stillOurs());
    EXPECT_TRUE(next.isFolderLocked());
    EXPECT_FALSE(next.hadLockFile());
}

TEST_F(RecordingFolder, TheLockOfAnEndedProgramIsTakenOver)
{
    const auto places = root();
    const auto name = leftBehind(places);
    // No process has this number, on any system.
    write(places.folder.path() + '/' + name + ".lock",
          "2147483646\nMoTrack\n" + QSysInfo::machineHostName().toUtf8() + "\n" + QSysInfo::machineUniqueId() + "\n\n");
    const auto next = valueOf(LockedRecording::leftover(places, name));
    EXPECT_TRUE(next.hadLockFile());
    EXPECT_TRUE(next.stillOurs());
}

TEST_F(RecordingFolder, ALockThatIsDamagedOrFromAnotherComputerIsLeftAlone)
{
    const auto places = root();
    const auto name = leftBehind(places);
    const auto lock = places.folder.path() + '/' + name + ".lock";
    const auto host = QSysInfo::machineHostName().toUtf8();
    for (const auto& text : {QByteArray(),
                             QByteArray("2147483646\n"),
                             QByteArray("2147483646\nMoTrack\n"),
                             QByteArray("no number\nMoTrack\n" + host + "\n"),
                             QByteArray("2147483646\n\n" + host + "\n"),
                             QByteArray(64, '\0')})
    {
        write(lock, text);
        EXPECT_EQ(problemOf(LockedRecording::leftover(places, name)), FolderProblem::Damaged) << text.toStdString();
        EXPECT_EQ(QFileInfo(lock).size(), text.size());
    }
    write(lock, "2147483646\nMoTrack\nanother-computer\nanother-id\nanother-boot\n");
    EXPECT_EQ(problemOf(LockedRecording::leftover(places, name)), FolderProblem::Busy);
}

TEST_F(RecordingFolder, TheOwnerNoticesWhenItsFolderOrLockFileIsReplaced)
{
    const auto places = root();
    const auto owner = valueOf(LockedRecording::create(places));
    const auto folder = owner.folder().path();
#ifdef Q_OS_WIN
    // Windows refuses both.
    EXPECT_FALSE(QDir().rename(folder, folder + "-moved"));
    EXPECT_FALSE(QFile::remove(folder + ".lock"));
    EXPECT_TRUE(owner.stillOurs());
#else
    ASSERT_TRUE(QFile::remove(folder + ".lock"));
    EXPECT_FALSE(owner.stillOurs());
    // The folder's own lock still holds.
    EXPECT_EQ(problemOf(LockedRecording::leftover(places, QFileInfo(folder).fileName())), FolderProblem::Busy);
    ASSERT_TRUE(QDir().rename(folder, folder + "-moved"));
    ASSERT_TRUE(QDir().mkdir(folder));
    EXPECT_FALSE(owner.folder().stillNamed());
#endif
}

TEST_F(RecordingFolder, FoldersWithOtherNamesAreNotTouched)
{
    const auto places = root();
    for (const QString name :
         {"motrack-capture-AbCdEf", "motrack-recording-", "motrack-recording-0123456789AB", "motrack-recording-0123456789ab.old", ".."})
    {
        EXPECT_FALSE(motrack::isRecordingFolderName(name));
        EXPECT_EQ(problemOf(LockedRecording::leftover(places, name)), FolderProblem::Unsafe);
    }
    EXPECT_EQ(problemOf(LockedRecording::leftover(places, "motrack-recording-0123456789ab")), FolderProblem::Missing);
}

} // namespace
