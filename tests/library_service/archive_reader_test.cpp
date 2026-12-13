#include "library_service/archive_reader.hpp"

#include "archive_fixture.hpp"
#include "library/limits.hpp"
#include "tracker_archive.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

namespace motrack::library_service
{

// Found by argument-dependent lookup, so a failed comparison prints the problem's name.
// NOLINTNEXTLINE(readability-identifier-naming) - GoogleTest looks for this name.
static void PrintTo(ArchiveProblem problem, std::ostream* stream)
{
    *stream << archiveProblemName(problem);
}

namespace
{

using test::ArchiveEntry;

constexpr std::uint64_t PAGE_BYTES = library::limits::MAX_HTML_BYTES;

class LibraryArchiveReaderTest : public ::testing::Test
{
  protected:
    [[nodiscard]] QString path() const
    {
        return m_Folder.filePath(QStringLiteral("download.trz"));
    }
    void writeBytes(const QByteArray& bytes) const
    {
        QFile file(path());
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(file.write(bytes), bytes.size());
    }
    void write(const std::vector<ArchiveEntry>& members, bool utf8Flag = true) const
    {
        writeBytes(test::storedArchiveBytes(members, utf8Flag));
    }
    [[nodiscard]] LibraryArchiveReader reader() const
    {
        return LibraryArchiveReader(path());
    }
    /// Why the download is refused, or none. Requires the same verdict and the same experiments from the workspace.
    [[nodiscard]] std::optional<ArchiveProblem> verdict() const
    {
        const auto verified = reader().verify();
        std::optional<std::vector<QString>> workspace;
        try
        {
            const auto projects = TrackerArchive::open(path()).projects();
            workspace.emplace(projects.cbegin(), projects.cend());
        }
        catch (const ProjectError& error)
        {
            EXPECT_FALSE(verified.has_value()) << "Only the workspace refuses: " << error.what();
        }
        if (verified)
        {
            if (workspace)
            {
                EXPECT_EQ(*verified, *workspace);
            }
            return std::nullopt;
        }
        EXPECT_FALSE(workspace.has_value()) << "Only the browser refuses: " << archiveProblemName(verified.error());
        return verified.error();
    }

    QTemporaryDir m_Folder;
};

ArchiveEntry named(const QByteArray& name, const QByteArray& bytes = "x")
{
    return {.name = "", .bytes = bytes, .storedName = name};
}

/// Writes a size into the record field at `at`.
void declare(QByteArray& bytes, qsizetype at, std::uint64_t size)
{
    for (qsizetype i = 0; i < 4; ++i)
        bytes[at + i] = static_cast<char>((size >> (8 * i)) & 0xffU);
}

/// A ZIP of `members` whose last one declares `size` bytes and keeps the data it has.
QByteArray declaring(const std::vector<ArchiveEntry>& members, std::uint64_t size)
{
    auto bytes = test::storedArchiveBytes(members);
    declare(bytes, bytes.lastIndexOf(QByteArray("PK\x03\x04", 4)) + 22, size);
    declare(bytes, bytes.lastIndexOf(QByteArray("PK\x01\x02", 4)) + 24, size);
    return bytes;
}

ArchiveEntry experiment()
{
    return named("experiment.trk", "<object/>");
}

TEST_F(LibraryArchiveReaderTest, ListsMembersWithoutReadingThem)
{
    auto bytes = test::storedArchiveBytes({experiment(),
                                           named("html/experiment_info.html", "<html/>"),
                                           named("C:/Users/x/a.mp4", "movie"),
                                           named("__MACOSX/._experiment.trk", test::appleDoubleBytes())});
    // Damaged data is found by reading it only.
    bytes.replace("<object/>", "<OBJECT/>");
    writeBytes(bytes);
    const auto members = reader().list();
    ASSERT_TRUE(members.has_value()) << archiveProblemName(members.error());
    EXPECT_EQ(*members,
              (std::vector<ArchiveMember>{
                  {.name = "experiment.trk", .size = 9, .safe = true, .project = true},
                  {.name = "html/experiment_info.html", .size = 7, .safe = true, .project = false},
                  {.name = "C:/Users/x/a.mp4", .size = 5, .safe = false, .project = false},
                  {.name = "__MACOSX/._experiment.trk", .size = 20, .safe = true, .project = false},
              }));
    EXPECT_EQ(verdict(), ArchiveProblem::Damaged);
    EXPECT_EQ(reader().read("experiment.trk", PAGE_BYTES).error(), ArchiveProblem::Damaged);
    EXPECT_EQ(reader().read("html/experiment_info.html", PAGE_BYTES), QByteArray("<html/>"));
}

TEST_F(LibraryArchiveReaderTest, AgreesWithTheWorkspaceOnEachKindOfName)
{
    // The name, and whether it is safe.
    const std::vector<std::pair<QByteArray, bool>> cases{
        {"videos/a.mp4", true},
        {QByteArray("m\xc3\xa9") + ".mp4", true},
        {QByteArray("me\xcc\x81") + ".mp4", true},
        {".hidden", true},
        {QByteArray(512, 'a'), true},
        {QByteArray(513, 'a'), false},
        {"a\x01.mp4", false},
        {"Icon\r", false},
        {"a\xef\xbf\xbd.mp4", false},
        {"a/b\\c.mp4", false},
        {"a:b.mp4", false},
        {"a*.mp4", false},
        {"a?.mp4", false},
        {"a\".mp4", false},
        {"a<.mp4", false},
        {"a>.mp4", false},
        {"a|.mp4", false},
        {"/a.mp4", false},
        {"//host/a.mp4", false},
        {"a//b.mp4", false},
        {"./a.mp4", false},
        {"../a.mp4", false},
        {"a/../b.mp4", false},
        {"a./b.mp4", false},
        {"a.mp4.", false},
        {"a /b.mp4", false},
        {"a.mp4 ", false},
        {"NUL", false},
        {"nul.mp4", false},
        {"CONIN$", false},
        {"COM1.mp4", false},
        {"lpt\xc2\xb9.mp4", false},
        {" aux .mp4", false},
    };
    for (const auto& [name, safe] : cases)
    {
        SCOPED_TRACE(name.left(40).toStdString());
        write({experiment(), named(name)});
        const auto members = reader().list();
        ASSERT_TRUE(members.has_value()) << archiveProblemName(members.error());
        ASSERT_EQ(members->size(), 2U);
        EXPECT_EQ(members->at(1).safe, safe);
        // No drive holds a name of 512 characters, so the workspace cannot extract that one.
        if (!safe || name.size() < 200)
        {
            EXPECT_EQ(verdict(), std::nullopt);
        }
        EXPECT_EQ(reader().read(members->at(1).name, PAGE_BYTES).has_value(), safe);
        // An experiment of that kind of name refuses the archive.
        if (!safe && !name.endsWith(' ') && !name.endsWith('.'))
        {
            write({experiment(), named(name + ".trk")});
            EXPECT_EQ(verdict(), ArchiveProblem::UnsafeProject);
            EXPECT_EQ(reader().list().error(), ArchiveProblem::UnsafeProject);
        }
    }
}

TEST_F(LibraryArchiveReaderTest, AgreesWithTheWorkspaceOnArchivesThatAreRefused)
{
    const auto refused = [this](ArchiveProblem problem, const std::vector<ArchiveEntry>& members)
    {
        write(members);
        EXPECT_EQ(verdict(), problem);
    };
    {
        SCOPED_TRACE("no experiment");
        refused(ArchiveProblem::NoProject, {named("notes.txt")});
        refused(ArchiveProblem::NoProject, {named("__MACOSX/._a.trk", test::appleDoubleBytes())});
        refused(ArchiveProblem::NoProject, {named("a.trk", test::appleDoubleBytes())});
        refused(ArchiveProblem::NoProject, {named("a.trk/", "")});
    }
    {
        SCOPED_TRACE("names that count as the same");
        refused(ArchiveProblem::Unsupported, {experiment(), named("Experiment.TRK")});
        refused(ArchiveProblem::Unsupported, {experiment(), named("videos/a.mp4"), named("./videos/a.mp4")});
        refused(ArchiveProblem::Unsupported, {experiment(), named("m\xc3\xa9"), named("me\xcc\x81")});
    }
    {
        SCOPED_TRACE("a file and a folder");
        refused(ArchiveProblem::Unsupported, {experiment(), named("a"), named("a/b.mp4")});
        refused(ArchiveProblem::Unsupported, {experiment(), named("a/b.mp4"), named("a")});
        refused(ArchiveProblem::Unsupported, {experiment(), named("a/b/c.mp4"), named("a/b")});
        // '-' sorts before '/', so "a-c" is between "a" and "a/b" when the names are sorted as they are.
        refused(ArchiveProblem::Unsupported, {experiment(), named("a"), named("a-c"), named("a/b.mp4")});
        // Folders, and names that only begin like a file's.
        write({experiment(), named("a/", ""), named("a/b.mp4"), named("a/b.mp4-c/d.mp4"), named("experiment.trk-a/b.mp4")});
        EXPECT_EQ(verdict(), std::nullopt);
    }
    {
        SCOPED_TRACE("names that are not UTF-8");
        refused(ArchiveProblem::NonUtf8Name, {experiment(), named("m\xe9.mp4")});
        write({experiment(), named("m\xe9.mp4")}, false);
        EXPECT_EQ(verdict(), ArchiveProblem::NonUtf8Name);
        refused(ArchiveProblem::NonUtf8Name, {experiment(), named("\xed\xa0\xbd\xed\xb8\x80.mp4")});
    }
    {
        SCOPED_TRACE("a link");
        ASSERT_TRUE(test::writeArchive(path(), {{.name = "a.trk", .bytes = "x"}, {.name = "link", .bytes = {}, .symlink = true}}));
        EXPECT_EQ(verdict(), ArchiveProblem::Unsupported);
    }
    {
        SCOPED_TRACE("an encrypted member");
        auto bytes = test::storedArchiveBytes({experiment()});
        // Bit 0 of the flags, in the local record and in the directory.
        bytes[6] = static_cast<char>(bytes[6] | 1);
        const auto central = bytes.indexOf(QByteArray("PK\x01\x02", 4));
        ASSERT_GT(central, 0);
        bytes[central + 8] = static_cast<char>(bytes[central + 8] | 1);
        writeBytes(bytes);
        EXPECT_EQ(verdict(), ArchiveProblem::Unsupported);
    }
}

TEST_F(LibraryArchiveReaderTest, AgreesWithTheWorkspaceOnFilesThatAreNoArchives)
{
    EXPECT_EQ(verdict(), ArchiveProblem::NotAnArchive) << "missing";
    writeBytes({});
    EXPECT_EQ(verdict(), ArchiveProblem::NotAnArchive) << "empty";
    writeBytes("<?xml version=\"1.0\"?><object/>");
    EXPECT_EQ(verdict(), ArchiveProblem::NotAnArchive) << "XML";
    const auto whole = test::storedArchiveBytes({experiment(), named("a.mp4")});
    writeBytes(whole.left(whole.size() / 2));
    EXPECT_TRUE(verdict().has_value()) << "cut short";
    EXPECT_EQ(LibraryArchiveReader(m_Folder.path()).list().error(), ArchiveProblem::NotAnArchive) << "a folder";
}

TEST_F(LibraryArchiveReaderTest, AgreesWithTheWorkspaceOnStoredNamesThatLibarchiveChanges)
{
    // Tracker reads the name of the local record (#378), so both readers do.
    write({named(QByteArray("a.trk\0.txt", 10), "<object/>"), experiment()});
    EXPECT_EQ(verdict(), std::nullopt);
    write({named(QByteArray("notes\0.trk", 10), "<object/>"), experiment()});
    EXPECT_EQ(verdict(), ArchiveProblem::UnsafeProject);
}

TEST_F(LibraryArchiveReaderTest, AgreesWithTheWorkspaceOnEachBound)
{
    // The added names are unsafe, so that the workspace does not write thousands of files before it refuses.
    const auto members = [](std::size_t count)
    {
        std::vector<ArchiveEntry> entries{experiment()};
        while (entries.size() < count)
            entries.push_back(named("/m" + QByteArray::number(static_cast<qulonglong>(entries.size())), ""));
        return entries;
    };
    write(members(library::limits::MAX_ARCHIVE_MEMBERS + 1));
    EXPECT_EQ(verdict(), ArchiveProblem::TooLarge);
    EXPECT_EQ(reader().list().error(), ArchiveProblem::TooLarge);
    write(members(library::limits::MAX_ARCHIVE_MEMBERS));
    EXPECT_EQ(reader().list()->size(), library::limits::MAX_ARCHIVE_MEMBERS);
    EXPECT_EQ(verdict(), std::nullopt);

    // Declared, but not there: the bound is checked before the data.
    constexpr auto EXPANDED = library::limits::MAX_ARCHIVE_EXPANDED_BYTES;
    writeBytes(declaring({experiment(), named("a.mp4")}, EXPANDED));
    EXPECT_EQ(reader().list().error(), ArchiveProblem::TooLarge) << "the experiment's 9 bytes count too";
    EXPECT_EQ(verdict(), ArchiveProblem::TooLarge);
    writeBytes(declaring({experiment(), named("a.mp4")}, EXPANDED - 9));
    EXPECT_EQ(reader().list()->size(), 2U);
    EXPECT_EQ(verdict(), ArchiveProblem::Damaged);
    // The workspace counts what it extracts, so a member without data takes nothing, whatever it declares.
    writeBytes(declaring({experiment(), named("a.mp4", "")}, EXPANDED - 9));
    EXPECT_EQ(verdict(), std::nullopt);
    EXPECT_EQ(reader().read("a.mp4", EXPANDED).error(), ArchiveProblem::Damaged) << "it does not have the size it declares";
    writeBytes(declaring({experiment(), named("a.mp4", "")}, EXPANDED - 8));
    EXPECT_EQ(verdict(), ArchiveProblem::TooLarge);
    auto twice = declaring({named("a.mp4", ""), named("b.mp4", "")}, EXPANDED);
    const auto firstLocal = twice.indexOf(QByteArray("PK\x03\x04", 4));
    const auto firstCentral = twice.indexOf(QByteArray("PK\x01\x02", 4));
    declare(twice, firstLocal + 22, EXPANDED);
    declare(twice, firstCentral + 24, EXPANDED);
    writeBytes(twice);
    EXPECT_EQ(reader().list().error(), ArchiveProblem::TooLarge) << "a listing has only what is declared";
    EXPECT_EQ(verdict(), ArchiveProblem::NoProject);

    // Files of the largest size of an archive, and beyond it. Neither is an archive.
    QFile file(path());
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    if (!file.resize(static_cast<qint64>(library::limits::MAX_ARCHIVE_BYTES) + 1))
        GTEST_SKIP() << "The drive has no room for the file";
    ASSERT_TRUE(file.resize(static_cast<qint64>(library::limits::MAX_ARCHIVE_BYTES)));
    EXPECT_EQ(reader().list().error(), ArchiveProblem::NotAnArchive);
    ASSERT_TRUE(file.resize(static_cast<qint64>(library::limits::MAX_ARCHIVE_BYTES) + 1));
    file.close();
    EXPECT_EQ(verdict(), ArchiveProblem::TooLarge);
}

TEST_F(LibraryArchiveReaderTest, ReadsOneMemberWithinItsBound)
{
    const QByteArray page(5000, 'p');
    write({experiment(), named("html/m\xc3\xa9_info.html", page)});
    EXPECT_EQ(reader().read(QString::fromUtf8("html/m\xc3\xa9_info.html"), 5000), page);
    EXPECT_EQ(reader().read(QString::fromUtf8("html/me\xcc\x81_info.html"), 5000), page) << "another form of the same name";
    EXPECT_EQ(reader().read(QString::fromUtf8("html/m\xc3\xa9_info.html"), 4999).error(), ArchiveProblem::MemberTooLarge);
    EXPECT_EQ(reader().read("html/other.html", 5000).error(), ArchiveProblem::NoSuchMember);
    EXPECT_EQ(reader().read("", 5000).error(), ArchiveProblem::NoSuchMember);
    // A compressed member: its expanded size counts.
    ASSERT_TRUE(test::writeArchive(path(), {{.name = "a_info.html", .bytes = QByteArray(100'000, 'p')}}, "zip:compression=deflate"));
    EXPECT_EQ(reader().read("a_info.html", 99'999).error(), ArchiveProblem::MemberTooLarge);
    EXPECT_EQ(reader().read("a_info.html", 100'000)->size(), 100'000);
}

TEST_F(LibraryArchiveReaderTest, OnlyDescriptionFilesAreFoundByTheirFileName)
{
    write({experiment(),
           named("C:/Users/x/html/experiment_info.html", "first"),
           named("D:/y/experiment_info.html", "second"),
           named("C:/Users/x/a.mp4", "movie"),
           named("C:/Users/x/picture.png", "picture"),
           named("pages/other_info.html", "safe elsewhere")});
    EXPECT_EQ(reader().readDescriptionFile("html/experiment_info.html", PAGE_BYTES), QByteArray("first"));
    EXPECT_EQ(reader().readDescriptionFile("picture.png", PAGE_BYTES), QByteArray("picture"));
    EXPECT_EQ(reader().readDescriptionFile("html/experiment_info.html", 4).error(), ArchiveProblem::MemberTooLarge);
    EXPECT_EQ(reader().readDescriptionFile("a.mp4", PAGE_BYTES).error(), ArchiveProblem::NoSuchMember) << "not a description file";
    EXPECT_EQ(reader().readDescriptionFile("other_info.html", PAGE_BYTES).error(), ArchiveProblem::NoSuchMember)
        << "a safe member is found by its whole name only";
    // Nothing else reads an unsafe member, whatever it is asked for.
    for (const auto* name : {"html/experiment_info.html", "C:/Users/x/html/experiment_info.html", "experiment_info.html"})
        EXPECT_EQ(reader().read(name, PAGE_BYTES).error(), ArchiveProblem::NoSuchMember) << name;

    write({named("C:/x/experiment_info.html", "unsafe"), named("html/experiment_info.html", "safe"), experiment()});
    EXPECT_EQ(reader().readDescriptionFile("html/experiment_info.html", PAGE_BYTES), QByteArray("safe")) << "a safe member goes first";
}

TEST_F(LibraryArchiveReaderTest, StopsWhenCancelledAndWritesNothing)
{
    write({experiment(), named("a_info.html", "<html/>")});
    const auto files = [this]
    {
        QStringList names;
        for (const auto& folder : {m_Folder.path(), QDir::currentPath()})
            names += QDir(folder).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
        return names;
    };
    const auto before = files();
    const std::atomic_bool cancelled{true};
    EXPECT_EQ(reader().list(&cancelled).error(), ArchiveProblem::Cancelled);
    EXPECT_EQ(reader().read("a_info.html", PAGE_BYTES, &cancelled).error(), ArchiveProblem::Cancelled);
    EXPECT_EQ(reader().readDescriptionFile("a_info.html", PAGE_BYTES, &cancelled).error(), ArchiveProblem::Cancelled);
    EXPECT_EQ(reader().verify(&cancelled).error(), ArchiveProblem::Cancelled);
    EXPECT_EQ(LibraryArchiveReader(m_Folder.filePath("missing.trz")).list(&cancelled).error(), ArchiveProblem::Cancelled)
        << "the file is not even looked for";
    const std::atomic_bool running{false};
    EXPECT_TRUE(reader().verify(&running).has_value());
    EXPECT_TRUE(reader().readDescriptionFile("a_info.html", PAGE_BYTES, &running).has_value());
    EXPECT_EQ(files(), before);
}

TEST(LibraryArchiveProblem, EachHasItsOwnName)
{
    EXPECT_EQ(archiveProblemName(ArchiveProblem::Cancelled), "Cancelled");
    EXPECT_EQ(archiveProblemName(ArchiveProblem::NoProject), "NoProject");
}

} // namespace
} // namespace motrack::library_service
