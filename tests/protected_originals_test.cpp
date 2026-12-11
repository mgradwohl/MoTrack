#include "protected_originals.hpp"

#include "filesystem_path.hpp"
#include "local_media_path.hpp"

#include <QDir>
#include <QFile>
#include <QSaveFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#ifdef Q_OS_WIN
#include <QProcess>

#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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

TEST_F(ProtectedOriginals, AHardLinkToAReplacedOriginalStaysProtected)
{
    // Once another program has replaced the original, the link can be the last copy of the damaged file. Its identity
    // and its contents both find it, whether it was made before or after the file was protected.
    for (const bool linkedFirst : {true, false})
    {
        SCOPED_TRACE(linkedFirst ? "linked, then protected" : "protected, then linked");
        write("lab.motrack", "damaged");
        std::error_code error;
        const auto link = [&]
        {
            std::filesystem::create_hard_link(
                motrack::toFilesystemPath(path("lab.motrack")), motrack::toFilesystemPath(path("hard.motrack")), error);
        };
        if (linkedFirst)
        {
            link();
        }
        const auto original = protectOriginal(path("lab.motrack"));
        if (!linkedFirst)
        {
            link();
        }
        if (error)
        {
            GTEST_SKIP() << "This file system has no hard links: " << error.message();
        }
        EXPECT_EQ(checkDestination(path("hard.motrack")), DestinationCheck::Protected);

        QSaveFile replacement(path("lab.motrack"));
        ASSERT_TRUE(replacement.open(QIODevice::WriteOnly));
        ASSERT_EQ(replacement.write("synced"), 6);
        ASSERT_TRUE(replacement.commit());
        ASSERT_EQ(read("lab.motrack"), "synced");
        ASSERT_EQ(read("hard.motrack"), "damaged");
        EXPECT_GE(checkDestination(path("hard.motrack")), DestinationCheck::SameContents);
        EXPECT_THROW(const motrack::ReplacementPermit permit(path("hard.motrack")), motrack::ProtectedDestinationError);
        EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);

        // Also once nothing is left in the original's place.
        ASSERT_TRUE(QFile::remove(path("lab.motrack")));
        EXPECT_GE(checkDestination(path("hard.motrack")), DestinationCheck::SameContents);
        EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
        EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Different);
        ASSERT_TRUE(QFile::remove(path("hard.motrack")));
    }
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

TEST_F(ProtectedOriginals, APlaceIsWrittenTheSameWayWithAndWithoutItsFile)
{
    const auto existing = motrack::detail::filePlace(path("lab.motrack"));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    EXPECT_EQ(motrack::detail::filePlace(path("lab.motrack")), existing);
    EXPECT_EQ(motrack::detail::filePlace(QDir::toNativeSeparators(path("lab.motrack"))), existing);
    EXPECT_EQ(motrack::detail::filePlace(path("sub/../lab.motrack")), existing);
    EXPECT_FALSE(existing.isEmpty());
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
    std::array<int, 5> counts{};
    for (unsigned bits = 0; bits < 64; ++bits)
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
                                                        .reading = (bits & 32U) != 0,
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

                // Reading is only for a destination that the contents alone could still rule out.
                const bool onlyContents = !known && !contents && (!facts.originalInPlace || inPlace == std::optional(false));
                EXPECT_EQ(check == DestinationCheck::Reading, facts.reading && onlyContents);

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
    EXPECT_EQ(std::accumulate(counts.begin(), counts.end(), 0), 576);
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
    ASSERT_TRUE(original->contents);
    EXPECT_EQ(original->contents->size, 7);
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
    EXPECT_LT(DestinationCheck::Different, DestinationCheck::Reading);
    EXPECT_LT(DestinationCheck::Reading, DestinationCheck::Unknown);
    EXPECT_LT(DestinationCheck::Unknown, DestinationCheck::SameContents);
    EXPECT_LT(DestinationCheck::SameContents, DestinationCheck::Protected);
}

TEST_F(ProtectedOriginals, CannotCompareWhatItCannotRead)
{
    auto original = protectOriginal(path("lab.motrack"));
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

TEST(LocalFileEquivalence, TakesOnlyCertainAnswers)
{
    const std::optional<QString> one = "file:1:1";
    const std::optional<QString> two = "file:1:2";
    const std::optional<bool> none;
    const std::optional<bool> same = true;
    const std::optional<bool> different = false;
    using motrack::equivalentFiles;
    // Identities that match, whatever the file system says.
    EXPECT_EQ(equivalentFiles(one, one, none), same);
    EXPECT_EQ(equivalentFiles(one, one, same), same);
    EXPECT_EQ(equivalentFiles(one, one, different), same);
    // Identities that differ are no proof: each was read with only its own file open.
    EXPECT_EQ(equivalentFiles(one, two, none), none);
    EXPECT_EQ(equivalentFiles(one, two, same), same);
    EXPECT_EQ(equivalentFiles(one, two, different), different);
    // Where every file has id 0, the file system can call any two of them the same.
    for (const auto& [first, second] : {std::pair(std::optional<QString>(), std::optional<QString>()), {one, {}}, {{}, two}})
    {
        EXPECT_EQ(equivalentFiles(first, second, none), none);
        EXPECT_EQ(equivalentFiles(first, second, same), none);
        EXPECT_EQ(equivalentFiles(first, second, different), different);
    }
}

/// What the observer should do, since it is a plain function. It runs on the test's thread.
std::function<void(motrack::detail::ProtectionStep, const QString&)> onStep;

class ProtectionSteps : public ProtectedOriginals
{
  protected:
    void SetUp() override
    {
        ProtectedOriginals::SetUp();
        motrack::detail::setProtectionObserver([](motrack::detail::ProtectionStep step, const QString& file) { onStep(step, file); });
    }

    void TearDown() override
    {
        motrack::detail::setProtectionObserver(nullptr);
        onStep = nullptr;
    }
};

TEST_F(ProtectionSteps, AFileIsProtectedBeforeItIsRead)
{
    int listed = 0;
    onStep = [&](motrack::detail::ProtectionStep step, const QString&)
    {
        if (step != motrack::detail::ProtectionStep::Listed)
            return;
        ++listed;
        EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
        // Nothing is known about its contents yet, so every other file could be it under another name. A new file could not.
        EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Reading);
        EXPECT_EQ(checkDestination(path("new.motrack")), DestinationCheck::Different);
    };
    auto original = protectOriginal(path("lab.motrack"));
    EXPECT_EQ(listed, 1);
    ASSERT_TRUE(original->contents);
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
    EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Different); // The first entry has ended.
    original.reset();
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Different);
}

TEST_F(ProtectionSteps, AnotherReasonCountsMoreThanReading)
{
    // A folder cannot be read, so it is Unknown for a file whose contents are known, and Reading for one that is read.
    ASSERT_TRUE(QDir(path(".")).mkdir("folder.motrack"));
    int listed = 0;
    for (const bool knownFirst : {true, false})
    {
        SCOPED_TRACE(knownFirst);
        std::shared_ptr<const motrack::ProtectedOriginal> known;
        onStep = [](motrack::detail::ProtectionStep, const QString&) {};
        if (knownFirst)
            known = protectOriginal(path("other.motrack"));
        onStep = [&](motrack::detail::ProtectionStep step, const QString&)
        {
            if (step != motrack::detail::ProtectionStep::Listed || listed != 0)
                return;
            ++listed;
            if (!known)
            {
                EXPECT_EQ(checkDestination(path("folder.motrack")), DestinationCheck::Reading);
                known = protectOriginal(path("other.motrack")); // Listed after the one that is still read.
            }
            EXPECT_EQ(checkDestination(path("folder.motrack")), DestinationCheck::Unknown);
            // The place of either one counts more than both.
            EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Protected);
            EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
        };
        const auto read = protectOriginal(path("lab.motrack"));
        EXPECT_EQ(listed, 1);
        listed = 0;
        onStep = [](motrack::detail::ProtectionStep, const QString&) {};
    }
}

TEST_F(ProtectedOriginals, AProtectedPlaceCountsMoreThanAnUnknownFile)
{
    for (const bool placeFirst : {true, false})
    {
        SCOPED_TRACE(placeFirst);
        auto first = protectOriginal(path(placeFirst ? "lab.motrack" : "other.motrack"));
        auto second = protectOriginal(path(placeFirst ? "other.motrack" : "lab.motrack"));
        // Another program puts a folder in one original's place. The other one cannot be ruled out without reading it.
        ASSERT_TRUE(QFile::rename(path("lab.motrack"), path("moved.motrack")));
        ASSERT_TRUE(QDir(path(".")).mkdir("lab.motrack"));
        EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Protected);
        ASSERT_TRUE(QDir(path(".")).rmdir("lab.motrack"));
        ASSERT_TRUE(QFile::rename(path("moved.motrack"), path("lab.motrack")));
    }
}

TEST_F(ProtectionSteps, AFailedOrCancelledReadProtectsNothing)
{
    std::atomic_bool cancelled = false;
    onStep = [&](motrack::detail::ProtectionStep, const QString&)
    {
        cancelled = true;
    };
    EXPECT_THROW(static_cast<void>(protectOriginal(path("lab.motrack"), &cancelled)), motrack::DestinationCheckCancelled);
    EXPECT_EQ(checkDestination(path("lab.motrack")), DestinationCheck::Different);

    // Another program replaces it just before it is read, or deletes it.
    onStep = [&](motrack::detail::ProtectionStep step, const QString&)
    {
        if (step != motrack::detail::ProtectionStep::Listed)
            return;
        // The old file is kept, so that the new one cannot get its identity.
        ASSERT_TRUE(QFile::rename(path("lab.motrack"), path("old.motrack")));
        write("lab.motrack", "another");
    };
    EXPECT_THROW(static_cast<void>(protectOriginal(path("lab.motrack"))), motrack::ProjectError);
    onStep = [&](motrack::detail::ProtectionStep step, const QString&)
    {
        if (step == motrack::detail::ProtectionStep::Listed)
            ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    };
    EXPECT_THROW(static_cast<void>(protectOriginal(path("lab.motrack"))), motrack::ProjectError);
    EXPECT_EQ(checkDestination(path("old.motrack")), DestinationCheck::Different);
    EXPECT_EQ(checkDestination(path("other.motrack")), DestinationCheck::Different);
}

TEST_F(ProtectedOriginals, WaitsForAWriterThatMayAlreadyReplaceTheFile)
{
    std::atomic_bool protectedNow = false;
    std::shared_ptr<const motrack::ProtectedOriginal> original;
    auto permit = std::make_optional<motrack::ReplacementPermit>(path("lab.motrack"));
    // std::thread and a guard, not std::jthread: Apple's libc++ in Xcode 16 still marks jthread experimental. If an
    // assertion leaves early, the guard frees the file first, so the thread can finish and be joined.
    std::thread opener(
        [&]
        {
            original = protectOriginal(path("lab.motrack"));
            protectedNow = true;
        });
    const QScopeGuard joinOpener(
        [&]
        {
            permit.reset();
            if (opener.joinable())
                opener.join();
        });
    // It cannot be listed while the writer may replace it. The wait only gives a wrong order time to show.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(protectedNow);
    write("lab.motrack", "replaced by the writer");
    permit.reset();
    opener.join();
    // So it is the writer's file that was read and is protected, and not one that has gone.
    ASSERT_NE(original, nullptr);
    EXPECT_EQ(original->contents.value_or(motrack::FileContents{}).size, 22);
    EXPECT_THROW(static_cast<void>(motrack::ReplacementPermit(path("lab.motrack"))), motrack::ProtectedDestinationError);
    // A refused permit holds nothing, or this would wait for ever.
    EXPECT_TRUE(protectOriginal(path("other.motrack")));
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

#ifdef Q_OS_WIN

class ProtectedOriginalsWindows : public ProtectedOriginals
{
  protected:
    void SetUp() override
    {
        ProtectedOriginals::SetUp();
        write("a long name of a lab.motrack", "damaged");
    }

    /// Another way to write the path of the original. It must be refused while the original exists, and after another
    /// program replaced it. Once it is gone there is nothing to replace, and only a path that still resolves to the same
    /// place is recognized.
    void refuses(const char* what, const QString& alias, bool resolvesWithoutTheFile)
    {
        SCOPED_TRACE(what);
        const auto original = protectOriginal(path("a long name of a lab.motrack"));
        EXPECT_GE(checkDestination(alias), DestinationCheck::Unknown);
        QSaveFile replacement(path("a long name of a lab.motrack"));
        ASSERT_TRUE(replacement.open(QIODevice::WriteOnly));
        ASSERT_EQ(replacement.write("synced"), 6);
        ASSERT_TRUE(replacement.commit());
        EXPECT_GE(checkDestination(alias), DestinationCheck::Unknown);
        ASSERT_TRUE(QFile::remove(path("a long name of a lab.motrack")));
        if (resolvesWithoutTheFile)
        {
            EXPECT_EQ(checkDestination(alias), DestinationCheck::Protected);
        }
        write("a long name of a lab.motrack", "damaged");
    }
};

TEST_F(ProtectedOriginalsWindows, ShortName)
{
    const auto native = QDir::toNativeSeparators(QDir(path(".")).canonicalPath() + "/a long name of a lab.motrack").toStdWString();
    std::wstring shortName(1024, L'\0');
    const auto length = GetShortPathNameW(native.c_str(), shortName.data(), static_cast<DWORD>(shortName.size()));
    ASSERT_GT(length, 0U);
    shortName.resize(length);
    if (shortName.find(L'~') == std::wstring::npos)
    {
        GTEST_SKIP() << "This volume creates no short names.";
    }
    refuses("short name", QString::fromStdWString(shortName), false);
}

TEST_F(ProtectedOriginalsWindows, Junction)
{
    const auto folder = QDir::toNativeSeparators(QDir(path(".")).canonicalPath());
    const auto link = QDir::toNativeSeparators(path("junction"));
    ASSERT_EQ(QProcess::execute("cmd", {"/c", "mklink", "/J", link, folder}), 0);
    refuses("junction to the folder", path("junction") + "/a long name of a lab.motrack", true);
    refuses("junction twice", path("junction") + "/junction/a long name of a lab.motrack", true);
    // Removes the junction itself and not what it points to, so that the folder can be removed.
    EXPECT_TRUE(RemoveDirectoryW(link.toStdWString().c_str()));
    EXPECT_TRUE(QFile::exists(path("a long name of a lab.motrack")));
}

TEST_F(ProtectedOriginalsWindows, OtherSpellings)
{
    const auto file = QDir(path(".")).canonicalPath() + "/a long name of a lab.motrack";
    refuses("extended prefix", R"(\\?\)" + QDir::toNativeSeparators(file), true);
    refuses("backslashes", QDir::toNativeSeparators(file), true);
    refuses("upper case", file.toUpper(), true);
    refuses("dot at the end", file + ".", false);
    refuses("space at the end", file + " ", false);
    refuses("main data stream", file + "::$DATA", false);
}

TEST_F(ProtectedOriginalsWindows, HardLinkAndRename)
{
    const auto original = protectOriginal(path("a long name of a lab.motrack"));
    ASSERT_NE(
        CreateHardLinkW(path("hard.motrack").toStdWString().c_str(), path("a long name of a lab.motrack").toStdWString().c_str(), nullptr),
        0);
    EXPECT_EQ(checkDestination(path("hard.motrack")), DestinationCheck::Protected);
    ASSERT_TRUE(QFile::remove(path("hard.motrack")));
    ASSERT_TRUE(QFile::rename(path("a long name of a lab.motrack"), path("a much longer name than it had before.motrack")));
    EXPECT_GE(checkDestination(path("a much longer name than it had before.motrack")), DestinationCheck::SameContents);
}

TEST_F(ProtectedOriginalsWindows, AFileThatCannotBeRead)
{
    const auto original = protectOriginal(path("a long name of a lab.motrack"));
    write("locked.motrack", "DAMAGED"); // The same size, so its contents have to be read.
    const auto handle = CreateFileW(path("locked.motrack").toStdWString().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    EXPECT_EQ(checkDestination(path("locked.motrack")), DestinationCheck::Unknown);
    CloseHandle(handle);
    EXPECT_EQ(checkDestination(path("locked.motrack")), DestinationCheck::Different);
}

#endif

} // namespace
