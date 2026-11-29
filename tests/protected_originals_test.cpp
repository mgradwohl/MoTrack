#include "protected_originals.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"

#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <numeric>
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
    // Its identity finds it in its new place, and its contents where there is none.
    EXPECT_GE(checkDestination(path("moved.motrack")), DestinationCheck::SameContents);
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Different);
    EXPECT_EQ(checkDestination(path("new.motrack")), DestinationCheck::Different);

    // A new file in the old place does not end the protection of the moved one.
    write("lab.motrack", "new");
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_GE(checkDestination(path("moved.motrack")), DestinationCheck::SameContents);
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

TEST(ProtectedOriginalsDecision, ReplacesAFileOnlyWithProofThatItIsNotTheOriginal)
{
    // Every combination of answers, also those of file systems that this machine does not have.
    const std::array answers{std::optional<bool>(), std::optional(false), std::optional(true)};
    std::array<int, 4> counts{};
    for (unsigned bits = 0; bits < 32; ++bits)
    {
        for (const auto inPlace : answers)
        {
            for (const auto contents : answers)
            {
                motrack::detail::DestinationFacts facts{.samePlace = (bits & 1U) != 0,
                                                        .exists = (bits & 2U) != 0,
                                                        .originalInPlace = (bits & 4U) != 0,
                                                        .couldBeSamePlace = (bits & 8U) != 0,
                                                        .sameIdentity = (bits & 16U) != 0,
                                                        .sameAsInPlace = inPlace,
                                                        .sameContents = contents};
                SCOPED_TRACE(testing::Message() << bits << ' ' << (inPlace ? static_cast<int>(*inPlace) : -1) << ' '
                                                << (contents ? static_cast<int>(*contents) : -1));
                const auto check = motrack::detail::checkDestination(facts);
                ++counts.at(static_cast<std::size_t>(check));

                if (!facts.exists)
                {
                    // Nothing is replaced. Only the original's place is refused.
                    const bool itsPlace = facts.samePlace || (!facts.originalInPlace && facts.couldBeSamePlace);
                    EXPECT_EQ(check, itsPlace ? DestinationCheck::Protected : DestinationCheck::Different);
                    continue;
                }
                const bool known = facts.samePlace || facts.sameIdentity || inPlace == std::optional(true);
                EXPECT_EQ(check == DestinationCheck::Protected, known);
                EXPECT_EQ(check == DestinationCheck::SameContents, !known && contents == std::optional(true));
                // Only other contents are proof, and the file in the original's place needs proof of its own.
                const bool proven =
                    !known && contents == std::optional(false) && (!facts.originalInPlace || inPlace == std::optional(false));
                EXPECT_EQ(check == DestinationCheck::Different, proven);

                // An identity that does not match, or that there is none, never allows anything.
                facts.sameIdentity = true;
                EXPECT_EQ(motrack::detail::checkDestination(facts), DestinationCheck::Protected);
            }
        }
    }
    // Each answer is reached, so none of the checks above can pass because it never applies.
    for (const auto count : counts)
    {
        EXPECT_GT(count, 0);
    }
    EXPECT_EQ(std::accumulate(counts.begin(), counts.end(), 0), 288);
}

TEST(ProtectedOriginalsDecision, FindsAMovedOriginalByItsContents)
{
    const auto check = [](const motrack::detail::DestinationFacts& facts)
    {
        return motrack::detail::checkDestination(facts);
    };
    // Its identity changed when it was renamed, as on FAT, or the drive has none: with nothing in its place, and with
    // another file there.
    EXPECT_EQ(check({.exists = true, .sameContents = true}), DestinationCheck::SameContents);
    EXPECT_EQ(check({.exists = true, .originalInPlace = true, .sameAsInPlace = false, .sameContents = true}),
              DestinationCheck::SameContents);
    // Other contents allow the project's own new file to be saved again on such a drive.
    EXPECT_EQ(check({.exists = true, .sameContents = false}), DestinationCheck::Different);
    EXPECT_EQ(check({.exists = true, .originalInPlace = true, .sameAsInPlace = false, .sameContents = false}), DestinationCheck::Different);
    // It cannot be read, or it could be the file that is in the original's place now.
    EXPECT_EQ(check({.exists = true}), DestinationCheck::Unknown);
    EXPECT_EQ(check({.exists = true, .originalInPlace = true, .sameAsInPlace = false}), DestinationCheck::Unknown);
    EXPECT_EQ(check({.exists = true, .originalInPlace = true, .sameContents = false}), DestinationCheck::Unknown);
}

TEST_F(ProtectedOriginals, FindsTheOriginalByItsContentsWhateverItsIdentity)
{
    const auto original = protectOriginal(path("lab.motrack"));
    EXPECT_EQ(original->contents.size, 7);
    // A copy has another identity and the same bytes, as a renamed original can have on FAT. It is refused while the
    // original is in its place, while another file is there, and while nothing is.
    ASSERT_TRUE(QFile::copy(path("lab.motrack"), path("copy.motrack")));
    EXPECT_EQ(checkDestination(path("copy.motrack")), DestinationCheck::SameContents);
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_EQ(checkDestination(path("copy.motrack")), DestinationCheck::SameContents);
    write("lab.motrack", "another file");
    EXPECT_EQ(checkDestination(path("copy.motrack")), DestinationCheck::SameContents);
    try
    {
        motrack::requireUnprotectedDestination(path("copy.motrack"));
        FAIL() << "A file with the original's contents was not refused.";
    }
    catch (const motrack::ProtectedDestinationError& error)
    {
        EXPECT_EQ(error.reason(), DestinationCheck::SameContents);
    }

    // The same size is not enough, and neither is the same beginning.
    write("same-size.motrack", "DAMAGED");
    write("longer.motrack", "damaged!");
    EXPECT_EQ(checkDestination(path("same-size.motrack")), DestinationCheck::Different);
    EXPECT_EQ(checkDestination(path("longer.motrack")), DestinationCheck::Different);
    // The project's own new file can be saved again and again.
    write("new.motrack", "recovered");
    EXPECT_EQ(checkDestination(path("new.motrack")), DestinationCheck::Different);
}

TEST_F(ProtectedOriginals, TheMostImportantAnswerCountsInAnyOrder)
{
    ASSERT_TRUE(QFile::copy(path("lab.motrack"), path("copy.motrack")));
    for (const bool copyFirst : {false, true})
    {
        auto first = protectOriginal(path(copyFirst ? "copy.motrack" : "lab.motrack"));
        auto second = protectOriginal(path(copyFirst ? "lab.motrack" : "copy.motrack"));
        // Each file is one original itself, and has the contents of the other.
        EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
        EXPECT_EQ(checkDestination(path("copy.motrack")), DestinationCheck::Protected);
    }
    EXPECT_LT(DestinationCheck::Different, DestinationCheck::Unknown);
    EXPECT_LT(DestinationCheck::Unknown, DestinationCheck::SameContents);
    EXPECT_LT(DestinationCheck::SameContents, DestinationCheck::Protected);
}

TEST_F(ProtectedOriginals, CannotCompareWhatItCannotRead)
{
    const auto original = protectOriginal(path("lab.motrack"));
    ASSERT_TRUE(QDir(path(".")).mkdir("folder.motrack"));
    EXPECT_EQ(checkDestination(path("folder.motrack")), DestinationCheck::Unknown);
}

TEST_F(ProtectedOriginals, CancellingSaysNothingAboutTheFile)
{
    std::atomic_bool cancelled = true;
    EXPECT_THROW(static_cast<void>(protectOriginal(path("lab.motrack"), &cancelled)), motrack::DestinationCheckCancelled);
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Different); // It was not protected.

    const auto original = protectOriginal(path("lab.motrack"));
    EXPECT_EQ(checkDestination(path("other.motrack"), &cancelled), DestinationCheck::Unknown);
    EXPECT_THROW(motrack::requireUnprotectedDestination(path("other.motrack"), &cancelled), motrack::DestinationCheckCancelled);
    cancelled = false;
    EXPECT_NO_THROW(motrack::requireUnprotectedDestination(path("other.motrack"), &cancelled));
}

TEST(LocalFileEquivalence, DoesNotTrustASameAnswerWithoutBothIdentities)
{
    const std::optional<QString> one = "file:1:1";
    const std::optional<QString> two = "file:1:2";
    for (const auto fileSystem : {std::optional<bool>(), std::optional(false), std::optional(true)})
    {
        EXPECT_EQ(motrack::equivalentFiles(one, one, fileSystem), std::optional(true));
        EXPECT_EQ(motrack::equivalentFiles(one, two, fileSystem), std::optional(false));
        // Where every file has id 0, the file system can call any two of them the same.
        const auto expected = fileSystem == std::optional(false) ? std::optional(false) : std::nullopt;
        EXPECT_EQ(motrack::equivalentFiles(std::nullopt, std::nullopt, fileSystem), expected);
        EXPECT_EQ(motrack::equivalentFiles(one, std::nullopt, fileSystem), expected);
        EXPECT_EQ(motrack::equivalentFiles(std::nullopt, two, fileSystem), expected);
    }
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
