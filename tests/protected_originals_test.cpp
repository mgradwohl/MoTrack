#include "protected_originals.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"

#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <system_error>

namespace
{

using motrack::checkDestination;
using motrack::DestinationCheck;
using motrack::protectOriginal;

class ProtectedOriginals : public testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Directory.isValid());
        write("lab.motrack", "damaged");
        write("other.motrack", "healthy");
    }

    [[nodiscard]] QString path(const QString& name) const
    {
        return m_Directory.filePath(name);
    }

    void write(const QString& name, const QByteArray& bytes) const
    {
        QFile file(path(name));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }

    [[nodiscard]] QByteArray read(const QString& name) const
    {
        QFile file(path(name));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

  private:
    QTemporaryDir m_Directory;
};

TEST_F(ProtectedOriginals, ProtectsNothingByDefault)
{
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Different);
    EXPECT_EQ(checkDestination(path("missing.motrack")), DestinationCheck::Different);
    EXPECT_EQ(checkDestination(path("no/such/folder/lab.motrack")), DestinationCheck::Different);
    EXPECT_NO_THROW(motrack::requireUnprotectedDestination(path("lab.motrack")));
}

TEST_F(ProtectedOriginals, ProtectsTheFileUntilTheLastCopyIsGone)
{
    auto first = protectOriginal(path("lab.motrack"));
    // A second project from the same file, and a copy as a snapshot for a worker holds it.
    auto second = protectOriginal(path("./lab.motrack"));
    auto snapshot = second;
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("sub/../lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Different);
    EXPECT_EQ(checkDestination(path("new.motrack")), DestinationCheck::Different);

    first.reset();
    second.reset();
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    snapshot.reset();
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Different);
}

TEST_F(ProtectedOriginals, SaysWhyItRefuses)
{
    const auto original = protectOriginal(path("lab.motrack"));
    EXPECT_NO_THROW(motrack::requireUnprotectedDestination(path("other.motrack")));
    try
    {
        motrack::requireUnprotectedDestination(path("lab.motrack"));
        FAIL() << "The original was not refused.";
    }
    catch (const motrack::ProtectedDestinationError& error)
    {
        EXPECT_EQ(error.reason(), DestinationCheck::Protected);
        // The message can be shown and logged, so it must not hold the path.
        EXPECT_FALSE(QString::fromUtf8(error.what()).contains("lab.motrack"));
    }
    EXPECT_THROW(static_cast<void>(protectOriginal(path("missing.motrack"))), motrack::ProjectError);
    EXPECT_THROW(static_cast<void>(protectOriginal(path("."))), motrack::ProjectError);
}

TEST_F(ProtectedOriginals, FollowsLinks)
{
    const auto original = protectOriginal(path("lab.motrack"));
    std::error_code error;
    std::filesystem::create_hard_link(
        motrack::toFilesystemPath(path("lab.motrack")), motrack::toFilesystemPath(path("hard.motrack")), error);
    if (!error)
    {
        EXPECT_EQ(checkDestination(path("hard.motrack")), DestinationCheck::Protected);
    }
#ifndef Q_OS_WIN
    ASSERT_TRUE(QFile::link(path("lab.motrack"), path("link.motrack")));
    ASSERT_TRUE(QFile::link(path("link.motrack"), path("second.motrack")));
    ASSERT_TRUE(QFile::link(path("."), path("folder")));
    ASSERT_TRUE(QFile::link(path("other.motrack"), path("other-link.motrack")));
    ASSERT_TRUE(QFile::link(path("loop"), path("loop")));
    EXPECT_EQ(checkDestination(path("link.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("second.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("folder/lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("other-link.motrack")), DestinationCheck::Different);
    // Nothing can be said about a link that leads nowhere.
    EXPECT_EQ(checkDestination(path("loop")), DestinationCheck::Unknown);

    // A file that was opened through a link is protected itself, and the link still leads to it.
    const auto throughLink = protectOriginal(path("other-link.motrack"));
    EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Protected);

    // A link to the original's place, after the original was deleted.
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_EQ(checkDestination(path("link.motrack")), DestinationCheck::Protected);
#endif
}

TEST_F(ProtectedOriginals, FindsAnotherSpellingOfTheName)
{
    const auto original = protectOriginal(path("lab.motrack"));
    const auto spelled = path("LAB.motrack");
    // Where case does not matter this is the original, and elsewhere a file that does not exist.
    EXPECT_EQ(checkDestination(spelled), QFile::exists(spelled) ? DestinationCheck::Protected : DestinationCheck::Different);
    // Once the original is gone, the file system cannot be asked any more.
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_EQ(checkDestination(spelled), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("labs.motrack")), DestinationCheck::Different);
}

TEST_F(ProtectedOriginals, ProtectsThePlaceWhenAnotherProgramReplacesTheFile)
{
    const auto original = protectOriginal(path("lab.motrack"));
    // As a sync program or an editor does it, which gives the path a new file.
    QSaveFile replacement(path("lab.motrack"));
    ASSERT_TRUE(replacement.open(QIODevice::WriteOnly));
    ASSERT_EQ(replacement.write("synced"), 6);
    ASSERT_TRUE(replacement.commit());
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Different);
    std::error_code error;
    std::filesystem::create_hard_link(
        motrack::toFilesystemPath(path("lab.motrack")), motrack::toFilesystemPath(path("hard.motrack")), error);
    if (!error)
    {
        EXPECT_EQ(checkDestination(path("hard.motrack")), DestinationCheck::Protected);
    }
    EXPECT_EQ(read("lab.motrack"), "synced");
}

TEST_F(ProtectedOriginals, ProtectsBothPlacesWhenTheFileIsRenamed)
{
    const auto original = protectOriginal(path("lab.motrack"));
    ASSERT_TRUE(QFile::rename(path("lab.motrack"), path("moved.motrack")));
    // Only the identity can find it in its new place.
    EXPECT_EQ(checkDestination(path("moved.motrack")), original->identity ? DestinationCheck::Protected : DestinationCheck::Unknown);
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("other.motrack")), original->identity ? DestinationCheck::Different : DestinationCheck::Unknown);
    EXPECT_EQ(checkDestination(path("new.motrack")), DestinationCheck::Different);

    // A new file in the old place does not end the protection of the moved one.
    write("lab.motrack", "new");
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    if (original->identity)
    {
        EXPECT_EQ(checkDestination(path("moved.motrack")), DestinationCheck::Protected);
    }
}

TEST_F(ProtectedOriginals, KeepsThePlaceWhenTheFileIsDeleted)
{
    const auto original = protectOriginal(path("lab.motrack"));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("new.motrack")), DestinationCheck::Different);
}

TEST_F(ProtectedOriginals, OneUnknownAnswerIsEnoughToRefuse)
{
#ifndef Q_OS_WIN
    const auto original = protectOriginal(path("lab.motrack"));
    ASSERT_TRUE(QFile::link(path("loop"), path("loop")));
    try
    {
        motrack::requireUnprotectedDestination(path("loop"));
        FAIL() << "An unknown destination was not refused.";
    }
    catch (const motrack::ProtectedDestinationError& error)
    {
        EXPECT_EQ(error.reason(), DestinationCheck::Unknown);
    }
#else
    GTEST_SKIP() << "Links need a privilege on Windows.";
#endif
}

TEST_F(ProtectedOriginals, ComparesFilesOnlyThroughTheFileSystem)
{
    EXPECT_EQ(motrack::equivalentLocalFiles(path("lab.motrack"), path("./lab.motrack")), std::optional(true));
    EXPECT_EQ(motrack::equivalentLocalFiles(path("lab.motrack"), path("other.motrack")), std::optional(false));
    // Two files that do not exist have no identity, whatever they are called.
    EXPECT_EQ(motrack::equivalentLocalFiles(path("missing"), path("missing")), std::nullopt);
    EXPECT_TRUE(motrack::sameLocalFile(path("missing"), path("missing")));
    EXPECT_FALSE(motrack::sameLocalFile(path("missing"), path("absent")));
}

} // namespace
