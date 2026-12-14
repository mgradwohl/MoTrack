#include "tracker_archive.hpp"

#include "archive_fixture.hpp"
#include "utf8_thread_locale.hpp"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSet>
#include <QTemporaryDir>
#include <QUuid>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <clocale>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <archive.h>
#include <archive_entry.h>

#ifdef __APPLE__
#include <xlocale.h>
#endif

namespace
{

QString fixturePath(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + '/' + name;
}

void writeArchive(const QString& path, std::initializer_list<const char*> names)
{
    const motrack::ScopedUtf8ThreadLocale utf8Names; // as the production writers do
    const std::unique_ptr<archive, decltype(&archive_write_free)> writer(archive_write_new(), &archive_write_free);
    ASSERT_NE(writer, nullptr);
    ASSERT_EQ(archive_write_set_format_zip(writer.get()), ARCHIVE_OK);
    std::array<char, 8192> buffer{};
    std::size_t used = 0;
    ASSERT_EQ(archive_write_open_memory(writer.get(), buffer.data(), buffer.size(), &used), ARCHIVE_OK);
    for (const auto* name : names)
    {
        const std::unique_ptr<archive_entry, decltype(&archive_entry_free)> entry(archive_entry_new(), &archive_entry_free);
        ASSERT_NE(entry, nullptr);
        archive_entry_set_pathname_utf8(entry.get(), name);
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), 0644);
        archive_entry_set_size(entry.get(), 1);
        ASSERT_EQ(archive_write_header(writer.get(), entry.get()), ARCHIVE_OK);
        ASSERT_EQ(archive_write_data(writer.get(), "a", 1), 1);
    }
    ASSERT_EQ(archive_write_close(writer.get()), ARCHIVE_OK);
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(buffer.data(), static_cast<qint64>(used)), static_cast<qint64>(used));
}

TEST(TrackerArchive, ResolvesMediaOnlyFromExtractedMembers)
{
    QString extracted;
    {
        const auto archive = motrack::TrackerArchive::open(fixturePath("archive.trz"));
        EXPECT_EQ(archive.projects(), QStringList{"image-sequence.trk"});
        extracted = archive.root();
        EXPECT_TRUE(QFileInfo(archive.projectPath("image-sequence.trk")).isFile());
        EXPECT_THROW(std::ignore = archive.projectPath("missing.trk"), motrack::ProjectError);
        motrack::LegacyProject project;
        project.clip.mediaReferences = {"../frames/frame00.ppm",
                                        "archive.trz!/frames/frame02.ppm",
                                        "../../frames/frame00.ppm",
                                        "/frames/frame00.ppm",
                                        "https://example.test/frame.ppm"};
        archive.resolveMedia(project, "nested/experiment.trk");
        EXPECT_EQ(project.clip.mediaReferences, (std::vector<std::string>{"frames/frame00.ppm", "frames/frame02.ppm", "", "", ""}));
    }
    EXPECT_FALSE(QFileInfo::exists(extracted));
}

TEST(TrackerArchive, DetectsReplacedAndMissingExtractedMembers)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("source.trz");
    writeArchive(path, {"experiment.trk", "media.bin"});
    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_TRUE(archive.memberMatchesSource("media.bin"));
    EXPECT_FALSE(archive.memberMatchesSource("missing.bin"));
    EXPECT_FALSE(archive.memberMatchesSource("../media.bin"));
    QFile media(archive.root() + "/media.bin");
    ASSERT_TRUE(media.open(QIODevice::WriteOnly));
    ASSERT_EQ(media.write("b"), 1); // Equal size, different contents: checking paths or sizes is insufficient.
    media.close();
    EXPECT_FALSE(archive.memberMatchesSource("media.bin"));
    ASSERT_TRUE(media.remove());
    EXPECT_FALSE(archive.memberMatchesSource("media.bin"));
    ASSERT_TRUE(media.open(QIODevice::WriteOnly));
    ASSERT_EQ(media.write("a"), 1);
    media.close();
    EXPECT_TRUE(archive.memberMatchesSource("media.bin"));
    const std::atomic_bool cancelled{true};
    EXPECT_THROW(std::ignore = archive.memberMatchesSource("media.bin", &cancelled), motrack::ProjectError);
}

#ifndef _WIN32
// QFile::link makes symbolic links here. On Windows it makes shortcuts, which are ordinary files.
TEST(TrackerArchive, AcceptsOnlyLinksThatStayInTheExtraction)
{
    // A link to the same content outside the extraction is refused, because that file can change or disappear.
    for (const QString member : {"images/frame0.png", "experiment.trk"})
    {
        SCOPED_TRACE(member.toStdString());
        const QTemporaryDir temporary;
        const auto archive = motrack::TrackerArchive::open(fixturePath("../corpus/fixtures/linked-images/archived-images.trz"));
        const auto extracted = QDir(archive.root()).filePath(member);
        const auto outside = temporary.filePath("outside");
        ASSERT_TRUE(archive.memberMatchesSource(member));
        ASSERT_TRUE(QFile::copy(extracted, outside));
        ASSERT_TRUE(QFile::remove(extracted));
        ASSERT_TRUE(QFile::link(outside, extracted));
        EXPECT_FALSE(archive.memberMatchesSource(member));
        ASSERT_TRUE(QFile::remove(extracted));
        ASSERT_TRUE(QFile::copy(outside, extracted));
        EXPECT_TRUE(archive.memberMatchesSource(member));
    }
    for (const bool inside : {false, true})
    {
        SCOPED_TRACE(inside ? "folder inside" : "folder outside");
        const QTemporaryDir temporary;
        const auto archive = motrack::TrackerArchive::open(fixturePath("../corpus/fixtures/linked-images/archived-images.trz"));
        const QDir root(archive.root());
        const auto moved = inside ? root.filePath("original-images") : temporary.filePath("original-images");
        ASSERT_TRUE(QDir().mkpath(moved));
        for (const auto& name : QDir(root.filePath("images")).entryList(QDir::Files))
        {
            ASSERT_TRUE(QFile::copy(root.filePath("images/" + name), moved + '/' + name));
        }
        ASSERT_TRUE(QDir(root.filePath("images")).removeRecursively());
        ASSERT_TRUE(QFile::link(moved, root.filePath("images")));
        EXPECT_EQ(archive.memberMatchesSource("images/frame0.png"), inside);
    }
}
#endif

TEST(TrackerArchive, RejectsDangerousAndAmbiguousNames)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("bad.trz");
    writeArchive(path, {"experiment.trk", "../outside.trk"});
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    writeArchive(path, {"experiment.trk", "Experiment.TRK"});
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    writeArchive(path, {"experiment.trk", "NUL.trk"});
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    writeArchive(path, {"notes.txt"});
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(fixturePath("point-mass.trk")), motrack::ProjectError);
}

QStringList extractedFiles(const QString& root)
{
    QStringList files;
    QDirIterator iterator(root, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (iterator.hasNext())
        files.push_back(QDir(root).relativeFilePath(iterator.next()));
    files.sort();
    return files;
}

/// Stored ZIP records written byte by byte, for layouts that the other writers do not produce (#378).
struct ZipRecords
{
    QByteArray body;      ///< Local records and their data.
    QByteArray directory; ///< Central records.
    quint64 count = 0;
    quint64 base = 0; ///< Added to every offset in the central records.

    static void put(QByteArray& out, quint64 value, int bytes)
    {
        for (int i = 0; i < bytes; ++i)
            out.append(static_cast<char>((value >> (8 * i)) & 0xffU));
    }
    static quint32 crc32(const QByteArray& bytes)
    {
        quint32 crc = 0xffffffffU;
        for (const auto byte : bytes)
        {
            crc ^= static_cast<unsigned char>(byte);
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc >> 1U) ^ ((crc & 1U) != 0 ? 0xedb88320U : 0U);
        }
        return crc ^ 0xffffffffU;
    }
    /// @p system is the high byte of "version made by" (0 MS-DOS, 3 Unix), and @p attributes the external ones. @p extra
    /// goes into the local record only.
    void add(const QByteArray& name, const QByteArray& data, quint8 system = 0, quint32 attributes = 0, const QByteArray& extra = {})
    {
        const auto offset = static_cast<quint64>(body.size()) + base;
        QByteArray common;
        for (const auto [value, bytes] : std::initializer_list<std::pair<quint64, int>>{
                 {20, 2}, {0x800, 2}, {0, 2}, {0, 2}, {0x2821, 2}, {crc32(data), 4}, {data.size(), 4}, {data.size(), 4}, {name.size(), 2}})
            put(common, value, bytes);
        put(body, 0x04034b50U, 4);
        body += common;
        put(body, extra.size(), 2);
        body += name + extra + data;
        put(directory, 0x02014b50U, 4);
        put(directory, 20U | (quint64{system} << 8U), 2);
        directory += common;
        put(directory, 0, 8); // extra and comment lengths, disk number and internal attributes
        put(directory, attributes, 4);
        put(directory, offset, 4);
        directory += name;
        ++count;
    }
    /// An Info-ZIP Unicode Path field naming @p name, valid for the stored name @p stored.
    static QByteArray unicodePath(const QByteArray& name, const QByteArray& stored)
    {
        QByteArray field;
        put(field, 0x7075, 2);
        put(field, 5 + name.size(), 2);
        put(field, 1, 1);
        put(field, crc32(stored), 4);
        return field + name;
    }
    /// The classic end record, with @p recordedCount members.
    [[nodiscard]] QByteArray end(quint64 recordedCount, quint64 size, quint64 offset) const
    {
        QByteArray record;
        put(record, 0x06054b50U, 4);
        put(record, 0, 4);
        put(record, recordedCount, 2);
        put(record, recordedCount, 2);
        put(record, size, 4);
        put(record, offset, 4);
        put(record, 0, 2);
        return record;
    }
    [[nodiscard]] QByteArray zip() const
    {
        return body + directory + end(count, directory.size(), body.size());
    }
    /// The ZIP64 end record at @p at, with @p extensible more bytes, its locator, and a classic end record that defers
    /// to them.
    [[nodiscard]] static QByteArray zip64Records(quint64 at,
                                                 quint64 count,
                                                 quint64 size,
                                                 quint64 offset,
                                                 int extensible = 0,
                                                 std::optional<quint64> recordSize = std::nullopt,
                                                 quint32 disks = 1)
    {
        QByteArray record;
        put(record, 0x06064b50U, 4);
        put(record, recordSize.value_or(44 + extensible), 8);
        put(record, 45, 2);
        put(record, 45, 2);
        put(record, 0, 8);
        put(record, count, 8);
        put(record, count, 8);
        put(record, size, 8);
        put(record, offset, 8);
        record.append(QByteArray(extensible, '\0'));
        put(record, 0x07064b50U, 4);
        put(record, 0, 4);
        put(record, at, 8);
        put(record, disks, 4);
        return record;
    }
    [[nodiscard]] static QByteArray zip64End(quint64 at, quint64 count, quint64 size, quint64 offset, int extensible = 0)
    {
        QByteArray record = zip64Records(at, count, size, offset, extensible);
        put(record, 0x06054b50U, 4);
        put(record, 0, 4);
        put(record, 0xffff, 2);
        put(record, 0xffff, 2);
        put(record, 0xffffffffU, 4);
        put(record, 0xffffffffU, 4);
        put(record, 0, 2);
        return record;
    }
};

bool writeBytes(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

TEST(TrackerArchive, SkipsUnsafeNonProjectMembersWithoutWritingOutsideTheExtraction)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    // A real absolute path in this test's directory: drive-letter on Windows, rooted elsewhere.
    const auto outside = QDir(temporary.path()).filePath("outside");
    const auto absolute = (outside + "/absolute.mp4").toUtf8();
    const auto traversal = QString("../%1.mp4").arg(token).toUtf8();
    const auto nestedTraversal = QString("videos/../../%1-nested.mp4").arg(token).toUtf8();
    std::vector<motrack::test::ArchiveEntry> members{{.name = "experiment.trk", .bytes = "<object/>"},
                                                     {.name = "videos/a.mp4", .bytes = motrack::test::duplicateMovieBytes()},
                                                     {.name = "support|notes.txt", .bytes = "backslash-only names use '/'"}};
    for (auto& unsafe : motrack::test::unsafeTrackerExportMembers())
        members.push_back(std::move(unsafe));
    // The same file name with different bytes is not a redundant copy, so saving keeps it.
    // "//server" and "/server" stay distinct names on every platform.
    for (const auto* name : {"D:/horHarmonic/videos/a.mp4",
                             "C:|Users|x|b.mp4",
                             "//server/share/a.mp4",
                             "/server/share/a.mp4",
                             "||server|share|b.mp4",
                             "/rooted/a.mp4",
                             "videos/mixed|c.mp4",
                             absolute.constData(),
                             traversal.constData(),
                             nestedTraversal.constData(),
                             "videos/tab\t.mp4",
                             "aux.mp4"})
        members.push_back({.name = name, .bytes = "unsafe"});
    const auto path = temporary.filePath("unsafe.trz");
    ASSERT_TRUE(motrack::test::writeArchiveWithBackslashes(path, members));
    QStringList expectedSkipped;
    for (std::size_t i = 3; i < members.size(); ++i)
        expectedSkipped.push_back(QString::fromUtf8(members[i].name));
    // libarchive reads a name that has only '\' separators with '/' separators; mixed names keep '\'.
    expectedSkipped.replace(expectedSkipped.indexOf("C:|Users|x|b.mp4"), "C:/Users/x/b.mp4");
    expectedSkipped.replace(expectedSkipped.indexOf("||server|share|b.mp4"), "//server/share/b.mp4");
    expectedSkipped.replace(expectedSkipped.indexOf("videos/mixed|c.mp4"), "videos/mixed\\c.mp4");

    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
    EXPECT_EQ(archive.skippedMembers(), expectedSkipped);
    EXPECT_EQ(archive.omittedOnSave(), motrack::test::omittedTrackerExportMembers());
    EXPECT_EQ(extractedFiles(archive.root()), (QStringList{"experiment.trk", "support/notes.txt", "videos/a.mp4"}));
    EXPECT_EQ(archive.memberDigests().size(), 3);
    EXPECT_TRUE(archive.memberMatchesSource("videos/a.mp4"));
    EXPECT_FALSE(archive.memberMatchesSource("C:/Users/x/videos/a.mp4"));
    EXPECT_THROW(std::ignore = archive.projectPath("C:/Users/x/videos/a.mp4"), motrack::ProjectError);
    // Nothing escapes the private extraction directory.
    EXPECT_FALSE(QFileInfo::exists(outside));
    EXPECT_FALSE(QFileInfo::exists(QDir(archive.root()).filePath(QString::fromUtf8(traversal))));
    EXPECT_FALSE(QFileInfo::exists(QDir(archive.root()).filePath(QString("../%1-nested.mp4").arg(token))));
    EXPECT_EQ(QDir(temporary.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden), QStringList{"unsafe.trz"});
}

TEST(TrackerArchive, ExtractsOnlyNamesThatStayTheSameWhenTheyAreReadBack)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const QString mark(QChar::ByteOrderMark);
    const auto bytes = [](const QString& name)
    {
        return name.toUtf8();
    };
    // Reading a name leaves out one mark at its start.
    const std::vector<std::pair<QByteArray, QString>> changed{
        {bytes(mark + mark + "a.mp4"), mark + "a.mp4"},
        {bytes(mark + mark + "/folder/a.mp4"), mark + "/folder/a.mp4"},
        {bytes("videos/" + mark + "a.mp4"), "videos/" + mark + "a.mp4"},
        {bytes(mark + mark + "folder/b.mp4"), mark + "folder/b.mp4"},
    };
    const auto inside = QString("videos/a%1b.mp4").arg(mark);
    const auto insideBytes = bytes(inside);
    const auto atStart = bytes(mark + "videos/c.mp4");
    std::vector<motrack::test::ArchiveEntry> members{{.name = "experiment.trk", .bytes = "<object/>"},
                                                     {.name = insideBytes.constData(), .bytes = "inside"},
                                                     {.name = atStart.constData(), .bytes = "start"}};
    QStringList skipped;
    for (const auto& [stored, name] : changed)
    {
        members.push_back({.name = stored.constData(), .bytes = "changed"});
        skipped.push_back(name);
    }
    const auto path = temporary.filePath("marks.trz");
    ASSERT_TRUE(motrack::test::writeArchive(path, members));
    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_EQ(archive.skippedMembers(), skipped);
    auto extracted = QStringList{"experiment.trk", inside, "videos/c.mp4"};
    extracted.sort();
    EXPECT_EQ(extractedFiles(archive.root()), extracted);
    for (const auto& name : archive.memberDigests().keys())
        EXPECT_EQ(QString::fromStdString(name.toStdString()), name);

    motrack::LegacyProject project;
    project.clip.mediaReferences = {insideBytes.toStdString(), atStart.toStdString()};
    archive.resolveMedia(project, "experiment.trk");
    EXPECT_EQ(project.clip.mediaReferences, (std::vector<std::string>{inside.toStdString(), "videos/c.mp4"}));
    for (const auto& [stored, name] : changed)
    {
        SCOPED_TRACE(stored.toHex().toStdString());
        project.clip.mediaReferences = {stored.toStdString()};
        EXPECT_THROW(archive.resolveMedia(project, "experiment.trk"), motrack::ProjectError);
        // Nor can it be a project.
        const auto experiment = stored.chopped(3) + "trk";
        ASSERT_TRUE(motrack::test::writeArchive(
            path, {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = experiment.constData(), .bytes = "<object/>"}}));
        EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    }
}

TEST(TrackerArchive, RefusesUnsafeProjectNamesAndUnsafeSpellingsOfExtractedMembers)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("refused.trz");
    for (const auto* project :
         {"D:/a/b.trk", "C:/Users/x/Experiment.TRK", "//server/share/c.trk", "nested/mixed|d.trk", "..|e.trk", "html/Icon\r.trk"})
    {
        SCOPED_TRACE(project);
        ASSERT_TRUE(motrack::test::writeArchiveWithBackslashes(
            path, {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = project, .bytes = "<object/>"}}));
        EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    }
    ASSERT_TRUE(motrack::test::writeArchiveWithBackslashes(path, {{.name = "nested|d.trk", .bytes = "<object/>"}}));
    EXPECT_EQ(motrack::TrackerArchive::open(path).projects(), QStringList{"nested/d.trk"});
    // Another spelling of an extracted member's name, skipped or not, leaves the archive ambiguous.
    for (const auto* alias : {"videos|a.mp4", "./videos/a.mp4", "videos/x/../A.MP4"})
    {
        SCOPED_TRACE(alias);
        ASSERT_TRUE(motrack::test::writeArchiveWithBackslashes(
            path,
            {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = "videos/a.mp4", .bytes = "a"}, {.name = alias, .bytes = "b"}}));
        EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    }
    // Entry type checks still apply before any name is skipped.
    ASSERT_TRUE(motrack::test::writeArchive(
        path, {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = "C:/Users/x/link", .bytes = {}, .symlink = true}}));
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
    ASSERT_TRUE(motrack::test::writeArchive(path, motrack::test::unsafeTrackerExportMembers()));
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
}

TEST(TrackerArchive, RefusesMediaReferencesToSkippedMembersAndNeverResolvesLocalFiles)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    // This member's name is also a real file on disk; neither may satisfy a project's reference.
    const auto local = QDir(temporary.path()).filePath("local.mp4");
    QFile file(local);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly) && file.write("local") == 5);
    file.close();
    const auto localName = local.toUtf8();
    std::vector<motrack::test::ArchiveEntry> members{{.name = "experiment.trk", .bytes = "<object/>"},
                                                     {.name = "nested/inner.trk", .bytes = "<object/>"},
                                                     {.name = "videos/a.mp4", .bytes = "movie"},
                                                     {.name = "../escape.mp4", .bytes = "unsafe"},
                                                     {.name = localName.constData(), .bytes = "copy"}};
    for (auto& unsafe : motrack::test::unsafeTrackerExportMembers())
        members.push_back(std::move(unsafe));
    const auto path = temporary.filePath("references.trz");
    ASSERT_TRUE(motrack::test::writeArchive(path, members));
    const auto archive = motrack::TrackerArchive::open(path);

    motrack::LegacyProject project;
    project.clip.mediaReferences = {"videos/a.mp4", "./videos/a.mp4", "E:/elsewhere/a.mp4", "videos/missing.mp4"};
    archive.resolveMedia(project, "experiment.trk");
    EXPECT_EQ(project.clip.mediaReferences, (std::vector<std::string>{"videos/a.mp4", "videos/a.mp4", "", ""}));
    const auto otherLocal = QDir(temporary.path()).filePath("references.trz").toStdString();
    project.clip.mediaReferences = {otherLocal};
    archive.resolveMedia(project, "experiment.trk");
    EXPECT_EQ(project.clip.mediaReferences, std::vector<std::string>{""});

    for (const auto& [reference, member] :
         std::initializer_list<std::pair<std::string, const char*>>{{"C:/Users/x/videos/a.mp4", "experiment.trk"},
                                                                    {R"(C:\Users\x\videos\a.mp4)", "experiment.trk"},
                                                                    {"archive.trz!/C:/Users/x/videos/a.mp4", "experiment.trk"},
                                                                    {local.toStdString(), "experiment.trk"},
                                                                    {"html/Icon\r", "experiment.trk"},
                                                                    {"videos\\..\\html\\Icon\r", "experiment.trk"},
                                                                    {"../html/Icon\r", "nested/inner.trk"},
                                                                    {"../escape.mp4", "experiment.trk"},
                                                                    {"videos/./../../escape.mp4", "experiment.trk"}})
    {
        SCOPED_TRACE(reference);
        project.clip.mediaReferences = {"videos/a.mp4", reference};
        EXPECT_THROW(archive.resolveMedia(project, member), motrack::ProjectError);
    }
}

TEST(TrackerArchive, KeepsMacMetadataAsMembersButNeverAsProjects)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("finder.trz");
    const auto appleDouble = motrack::test::appleDoubleBytes();
    // Every platform reads these entries; macOS libarchive would otherwise hide "__MACOSX/" members.
    ASSERT_TRUE(motrack::test::writeArchive(path,
                                            {{.name = "Experiment/experiment.trk", .bytes = "<object/>"},
                                             {.name = "__MACOSX/Experiment/._experiment.trk", .bytes = appleDouble},
                                             {.name = "__MACOSX/Experiment/._empty.trk", .bytes = {}},
                                             {.name = "__MACOSX/Experiment/kept.trk", .bytes = "<object/>"},
                                             {.name = "Experiment/._copied.trk", .bytes = appleDouble},
                                             {.name = "__MACOSX/Experiment/html/._Icon\r", .bytes = appleDouble}}));
    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_EQ(archive.projects(), (QStringList{"Experiment/experiment.trk", "__MACOSX/Experiment/kept.trk"}));
    EXPECT_EQ(archive.skippedMembers(), QStringList{"__MACOSX/Experiment/html/._Icon\r"});
    EXPECT_TRUE(archive.omittedOnSave().isEmpty()); // The folder-icon resource fork is real metadata.
    for (const auto* member : {"__MACOSX/Experiment/._experiment.trk", "__MACOSX/Experiment/._empty.trk", "Experiment/._copied.trk"})
    {
        EXPECT_TRUE(archive.memberDigests().contains(member)) << member;
        EXPECT_TRUE(archive.memberMatchesSource(member)) << member;
    }
    ASSERT_TRUE(motrack::test::writeArchive(path, {{.name = "__MACOSX/._experiment.trk", .bytes = appleDouble}}));
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(path), motrack::ProjectError);
}

TEST(TrackerArchive, OpensAnArchiveWithAUnicodeFilename)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath(QString::fromUtf8("élève.trz"));
    ASSERT_TRUE(QFile::copy(fixturePath("archive.trz"), path));
    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_EQ(archive.projects(), QStringList{"image-sequence.trk"});
}

/// An archive holding experiment.trk and a member named by the raw bytes @p name with the ZIP UTF-8 flag (bit 11)
/// clear, as Info-ZIP and older archivers write UTF-8 or code-page names. libarchive writes an ASCII placeholder of
/// the same length, which is then replaced in the local and central headers; ZIP checksums do not cover names.
void writeUnflaggedArchive(const QString& path, const QByteArray& name)
{
    auto placeholder = name;
    std::ranges::replace_if(placeholder, [](char byte) { return static_cast<unsigned char>(byte) >= 0x80; }, '#');
    const auto ascii = placeholder.toStdString();
    const QTemporaryDir staging;
    ASSERT_TRUE(staging.isValid());
    const auto staged = staging.filePath("staged.trz");
    writeArchive(staged, {"experiment.trk", ascii.c_str()});
    QFile input(staged);
    ASSERT_TRUE(input.open(QIODevice::ReadOnly));
    auto bytes = input.readAll();
    ASSERT_EQ(bytes.count(placeholder), 2);
    bytes.replace(placeholder, name);
    QFile output(path);
    ASSERT_TRUE(output.open(QIODevice::WriteOnly));
    ASSERT_EQ(output.write(bytes), bytes.size());
}

TEST(TrackerArchive, ReadsUnflaggedUtf8MemberNamesAsUtf8LikeTracker)
{
    // Java's ZipInputStream and ZipFile, which Tracker reads archives with, decode every name as UTF-8 whatever
    // the flag says. MoTrack must not decode it through the process's C locale or code page instead (#275).
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("legacy.trz");
    ASSERT_NO_FATAL_FAILURE(writeUnflaggedArchive(path, "vid\xC3\xA9o/\xE5\xB8\xA7 \xF0\x9F\x98\x80.png"));
    const auto archive = motrack::TrackerArchive::open(path);
    const auto member = QString::fromUtf8("vidéo/帧 😀.png");
    EXPECT_TRUE(QFileInfo(archive.root() + '/' + member).isFile());
    EXPECT_TRUE(archive.memberMatchesSource(member));
}

TEST(TrackerArchive, RefusesUnflaggedMemberNamesThatAreNotUtf8LikeTracker)
{
    // 0x82 is "é" in IBM code page 437. Java refuses the whole archive ("invalid CEN header (bad entry name)");
    // so does MoTrack, rather than guessing a legacy code page.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("cp437.trz");
    ASSERT_NO_FATAL_FAILURE(writeUnflaggedArchive(path, "vid\x82o.png"));
    try
    {
        std::ignore = motrack::TrackerArchive::open(path);
        ADD_FAILURE() << "A CP437 member name was accepted.";
    }
    catch (const motrack::ProjectError& error)
    {
        // The user learns why, not libarchive's "cannot be converted ... to current locale".
        EXPECT_NE(std::string(error.what()).find("not valid UTF-8"), std::string::npos) << error.what();
    }
}

TEST(TrackerArchive, RefusesNamesJavaCannotDecodeWhateverTheFlagSays)
{
    // java.util.zip decodes every name with a strict UTF-8 decoder, flagged (general-purpose bit 11) or not, and
    // throws on the first malformed sequence, so Tracker opens none of these archives (#275). The records are written
    // directly: libarchive's writers cannot store such names.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("malformed.trz");
    struct Case
    {
        const char* what;
        QByteArray name;
    };
    for (const auto& malformed : {Case{.what = "IBM 437 e-acute", .name = "vid\x82o.png"},
                                  Case{.what = "Windows-1252 e-acute", .name = "vid\xE9o.png"},
                                  Case{.what = "truncated sequence", .name = "video\xC3"},
                                  Case{.what = "stray continuation byte", .name = "vid\xA9o.png"},
                                  Case{.what = "overlong slash",
                                       .name = "videos\xC0\xAF"
                                               "a.png"},
                                  Case{.what = "lone surrogate", .name = "vid\xED\xA0\x80o.png"},
                                  Case{.what = "beyond U+10FFFF", .name = "vid\xF4\x90\x80\x80o.png"}})
    {
        for (const bool flagged : {false, true})
        {
            SCOPED_TRACE(std::string(malformed.what) + (flagged ? ", flagged" : ", unflagged"));
            ASSERT_TRUE(motrack::test::writeStoredArchive(
                path, {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = malformed.name.constData(), .bytes = "a"}}, flagged));
            try
            {
                std::ignore = motrack::TrackerArchive::open(path);
                ADD_FAILURE() << "The archive opened.";
            }
            catch (const motrack::ProjectError& error)
            {
                EXPECT_NE(std::string(error.what()).find("not valid UTF-8"), std::string::npos) << error.what();
            }
            EXPECT_EQ(motrack::trackerArchiveProjectNames(path), std::nullopt);
        }
    }
}

TEST(TrackerArchive, ReadsTheStoredNamesThatTrackerReads)
{
    // Tracker reads every name from the local record with java.util.zip's strict UTF-8 decoder. libarchive combined a
    // CESU-8 surrogate pair, cut a name at a NUL, and took a name from an Info-ZIP Unicode Path field (0x7075) whose
    // CRC-32 matched the stored name. MoTrack lists the members that Tracker lists, or refuses the archive (#378).
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("names.trz");
    const auto crc32 = [](const QByteArray& bytes)
    {
        quint32 crc = 0xffffffffU;
        for (const auto byte : bytes)
        {
            crc ^= static_cast<unsigned char>(byte);
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc >> 1U) ^ ((crc & 1U) != 0 ? 0xedb88320U : 0U);
        }
        return crc ^ 0xffffffffU;
    };
    for (const bool flagged : {false, true})
    {
        SCOPED_TRACE(flagged ? "flagged" : "unflagged");
        // U+1F600 as a CESU-8 surrogate pair: Java's decoder throws, so Tracker opens nothing.
        ASSERT_TRUE(
            motrack::test::writeStoredArchive(path,
                                              {{.name = "experiment.trk", .bytes = "<object/>"},
                                               {.name = "", .bytes = "a", .storedName = QByteArray("vid\xED\xA0\xBD\xED\xB8\x80.png")}},
                                              flagged));
        try
        {
            std::ignore = motrack::TrackerArchive::open(path);
            ADD_FAILURE() << "The archive opened.";
        }
        catch (const motrack::ProjectError& error)
        {
            EXPECT_NE(std::string(error.what()).find("not valid UTF-8"), std::string::npos) << error.what();
        }
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), std::nullopt);

        // A NUL stays in the name, so it is not a project, and it is unsafe, so it is skipped.
        const QByteArray withNul("evil.trk\0.png", 13);
        ASSERT_TRUE(motrack::test::writeStoredArchive(
            path, {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = "", .bytes = "a", .storedName = withNul}}, flagged));
        {
            const auto archive = motrack::TrackerArchive::open(path);
            EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
            EXPECT_EQ(archive.skippedMembers(), QStringList{QString::fromUtf8(withNul)});
            EXPECT_EQ(extractedFiles(archive.root()), QStringList{"experiment.trk"});
        }
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});

        // The Unicode Path field is ignored, with a matching CRC-32 and without one, also where it names a project.
        for (const bool matching : {true, false})
        {
            for (const QByteArray& other : {QByteArray("other name.png"), QByteArray("other.trk")})
            {
                SCOPED_TRACE(other.toStdString() + (matching ? ", matching CRC" : ", other CRC"));
                const auto crc = crc32(matching ? QByteArray("video.png") : QByteArray("x"));
                QByteArray field("up"); // 0x7075, little-endian
                const auto size = 5 + other.size();
                field.append(static_cast<char>(size & 0xff)).append(static_cast<char>(size >> 8)).append('\x01');
                for (int shift = 0; shift < 32; shift += 8)
                    field.append(static_cast<char>((crc >> shift) & 0xffU));
                field += other;
                ASSERT_TRUE(motrack::test::writeStoredArchive(
                    path,
                    {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = "video.png", .bytes = "picture", .extra = field}},
                    flagged));
                const auto archive = motrack::TrackerArchive::open(path);
                EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
                EXPECT_TRUE(archive.skippedMembers().isEmpty());
                EXPECT_EQ(extractedFiles(archive.root()), (QStringList{"experiment.trk", "video.png"}));
                EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
            }
        }
    }
}

TEST(TrackerArchive, ReadsStoredNamesInEveryLayoutThatLibarchiveOpens)
{
    // Archives that libarchive opens, and so MoTrack before #378: bytes after the end record or before the archive, a
    // wrong count in the end record, and ZIP64 end records, also with an extensible data sector. A member with a NUL in
    // its name shows that the stored names are read in each of them. Members are found as libarchive finds them.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("layout.trz");
    const QByteArray withNul("evil.trk\0.png", 13);
    ZipRecords records;
    records.add("experiment.trk", "<object/>");
    records.add("video.png", "picture");
    records.add(withNul, "a");
    const auto end = records.body.size() + records.directory.size();
    auto wrongCount = records.zip();
    wrongCount[wrongCount.size() - 12] = 1;
    wrongCount[wrongCount.size() - 14] = 1;
    const std::vector<std::pair<const char*, QByteArray>> layouts = {
        {"plain", records.zip()},
        {"trailing bytes", records.zip() + QByteArray(16, '\0')},
        {"leading bytes", "MZ" + QByteArray(100, 'x') + records.zip()},
        {"wrong count", wrongCount},
        {"ZIP64", records.body + records.directory + ZipRecords::zip64End(end, 3, records.directory.size(), records.body.size())},
        {"ZIP64 with more data",
         records.body + records.directory + ZipRecords::zip64End(end, 3, records.directory.size(), records.body.size(), 8)},
    };
    for (const auto& [layout, bytes] : layouts)
    {
        SCOPED_TRACE(layout);
        ASSERT_TRUE(writeBytes(path, bytes));
        const auto archive = motrack::TrackerArchive::open(path);
        EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
        EXPECT_EQ(archive.skippedMembers(), QStringList{QString::fromUtf8(withNul)});
        EXPECT_EQ(extractedFiles(archive.root()), (QStringList{"experiment.trk", "video.png"}));
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
    }

    // Folders without a final '/', marked by MS-DOS or Unix attributes, and an MS-DOS name with only '\': libarchive's
    // names are kept.
    for (const bool unix : {false, true})
    {
        SCOPED_TRACE(unix ? "Unix folder" : "MS-DOS folder");
        ZipRecords folders;
        folders.add("videos", {}, unix ? 3 : 0, unix ? (0040755U << 16U) : 0x10U);
        folders.add("experiment.trk", "<object/>");
        ASSERT_TRUE(writeBytes(path, folders.zip()));
        const auto archive = motrack::TrackerArchive::open(path);
        EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
        EXPECT_TRUE(QFileInfo(QDir(archive.root()).filePath("videos")).isDir());
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
    }
    ZipRecords backslash;
    backslash.add("experiment.trk", "<object/>");
    backslash.add("videos\\a.png", "picture");
    ASSERT_TRUE(writeBytes(path, backslash.zip()));
    EXPECT_EQ(extractedFiles(motrack::TrackerArchive::open(path).root()), (QStringList{"experiment.trk", "videos/a.png"}));
}

TEST(TrackerArchive, OpensRecordsThatOtherZipToolsWrite)
{
    // Allowed by the ZIP specification (APPNOTE 4.4.3, 4.4.12, 4.5 and 4.3.12): a higher version number, an extra field
    // that nobody knows in either record, a directory in another order than the files, and an archive comment. As above,
    // the member with a NUL in its name shows that the stored names are read, and for the right members.
    const QTemporaryDir temporary;
    const auto path = temporary.filePath("other.trz");
    const QByteArray experiment("<object/>");
    const QByteArray withNul("evil.trk\0.png", 13);
    const auto unknownField = QByteArray::fromHex("34120000");
    ZipRecords plain;
    plain.add("experiment.trk", experiment);
    const auto first = plain.directory.size();
    plain.add(withNul, "<rogue/>a"); // As long as the experiment, so that its size does not tell them apart.
    auto version = plain;
    version.body[4] = 45;
    version.directory[6] = 45;
    auto central = plain;
    central.directory[30] = static_cast<char>(unknownField.size());
    central.directory.insert(first, unknownField);
    ZipRecords local;
    local.add("experiment.trk", experiment, 0, 0, unknownField);
    local.add(withNul, "<rogue/>a");
    auto turned = plain;
    turned.directory = plain.directory.mid(first) + plain.directory.left(first);
    const auto comment = QByteArray::fromHex("4f706171756520636f6d6d656e7400ff");
    auto commented = plain.zip();
    commented[commented.size() - 2] = static_cast<char>(comment.size());
    commented += comment;
    const std::vector<std::pair<const char*, QByteArray>> archives = {
        {"version 45", version.zip()},
        {"unknown field in the directory", central.zip()},
        {"unknown field at the file", local.zip()},
        {"directory in another order", turned.zip()},
        {"comment", commented},
    };
    for (const auto& [name, bytes] : archives)
    {
        SCOPED_TRACE(name);
        ASSERT_TRUE(writeBytes(path, bytes));
        const auto archive = motrack::TrackerArchive::open(path);
        EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
        EXPECT_EQ(archive.skippedMembers(), QStringList{QString::fromUtf8(withNul)});
        EXPECT_EQ(extractedFiles(archive.root()), QStringList{"experiment.trk"});
        QFile extracted(archive.projectPath("experiment.trk"));
        ASSERT_TRUE(extracted.open(QIODevice::ReadOnly));
        EXPECT_EQ(extracted.readAll(), experiment);
        QFile retained(archive.sourcePath());
        ASSERT_TRUE(retained.open(QIODevice::ReadOnly));
        EXPECT_EQ(retained.readAll(), bytes);
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
    }
}

TEST(TrackerArchive, NeverNamesAMemberAfterAnotherRecord)
{
    // A ZIP64 end record that gives the size of a second directory after the end of the first one (found by the
    // review of #378). libarchive reads the first directory, at the recorded offset: experiment.trk and video.png. A
    // reader that took the directory before the end record would pair video.png's data with "other.trk". Its data
    // must keep its own name, and other.trk must not become a project.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("two-directories.trz");
    ZipRecords first;
    first.add("experiment.trk", "<object/>");
    first.add("video.png", "<rogue/>");
    QByteArray bytes = first.body + first.directory + "PK\x06\x06" + QByteArray(8, '\0');
    ZipRecords decoy;
    decoy.add("experiment.trk", "<object/>");
    decoy.add("other.trk", "<rogue/>");
    bytes += decoy.body + decoy.directory;
    bytes += ZipRecords::zip64End(bytes.size(), 2, decoy.directory.size(), first.body.size());
    ASSERT_TRUE(writeBytes(path, bytes));
    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
    EXPECT_EQ(extractedFiles(archive.root()), (QStringList{"experiment.trk", "video.png"}));
    QFile video(QDir(archive.root()).filePath("video.png"));
    ASSERT_TRUE(video.open(QIODevice::ReadOnly));
    EXPECT_EQ(video.readAll(), QByteArray("<rogue/>"));
    EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
}

TEST(TrackerArchive, NeverNamesAMemberAfterARecordThatLibarchiveRefuses)
{
    // ZIP64 records that libarchive does not accept: the locator counts no disks, or the end record gives no size. It
    // reads the classic directory instead, before them: experiment.trk and video.png. The ZIP64 one names a decoy,
    // other.trk, whose Unicode Path field names video.png. Found by the second review of #378. And the reverse: libarchive
    // does not check the ZIP64 end record's signature, so without it, it reads the ZIP64 directory (third review).
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("refused-zip64.trz");
    struct Layout
    {
        quint32 disks;
        std::optional<quint64> recordSize;
        bool signature;
    };
    for (const auto& [disks, recordSize, signature] : {Layout{.disks = 0, .recordSize = 44, .signature = true},
                                                       Layout{.disks = 1, .recordSize = 0, .signature = true},
                                                       Layout{.disks = 1, .recordSize = std::nullopt, .signature = false}})
    {
        SCOPED_TRACE(testing::Message() << disks << " disks, record size " << recordSize.value_or(44) << ", signature " << signature);
        ZipRecords decoy;
        decoy.add("experiment.trk", "<object/>");
        decoy.add("video.png", "<rogue/>");
        decoy.add("other.trk", "<rogue/>", 0, 0, ZipRecords::unicodePath("video.png", "other.trk"));
        ZipRecords zip64; // experiment.trk and the decoy
        zip64.add("experiment.trk", "<object/>");
        zip64.add("other.trk", "<rogue/>");
        ZipRecords classic;
        classic.add("experiment.trk", "<object/>");
        classic.add("video.png", "<rogue/>");
        // The ZIP64 directory: experiment.trk at 0, other.trk at the decoy's offset.
        QByteArray zip64Directory = zip64.directory;
        const auto otherRecord = zip64Directory.indexOf("PK\x01\x02", 1);
        ASSERT_GT(otherRecord, 0);
        quint32 decoyAt = 0;
        for (qsizetype at = 0; (at = decoy.body.indexOf("PK\x03\x04", at)) >= 0; ++at)
            decoyAt = static_cast<quint32>(at); // the last local record is the decoy
        for (int i = 0; i < 4; ++i)
            zip64Directory[otherRecord + 42 + i] = static_cast<char>((decoyAt >> (8 * i)) & 0xffU);
        // libarchive reads the real directory: through the classic end record where it refuses the ZIP64 one, else
        // through the ZIP64 one. The other end record gives the decoy.
        const QByteArray& zip64Read = signature ? zip64Directory : classic.directory;
        const QByteArray& classicRead = signature ? classic.directory : zip64Directory;
        QByteArray bytes = decoy.body;
        const auto zip64At = bytes.size();
        bytes += zip64Read + "PK\x06\x06";
        const auto classicAt = bytes.size();
        bytes += classicRead + "PK\x06\x06";
        const auto recordsAt = bytes.size();
        auto records = ZipRecords::zip64Records(recordsAt, 2, zip64Read.size(), zip64At, 0, recordSize, disks);
        if (!signature)
            records.replace(0, 4, "XXXX");
        bytes += records;
        bytes += classic.end(2, bytes.size() - classicAt, classicAt);
        ASSERT_TRUE(writeBytes(path, bytes));
        const auto archive = motrack::TrackerArchive::open(path);
        EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
        EXPECT_EQ(extractedFiles(archive.root()), (QStringList{"experiment.trk", "video.png"}));
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
    }
}

TEST(TrackerArchive, ReadsANulAfterAnMsDosBackslashAsTrackerDoes)
{
    // libarchive cuts the name at the NUL and then reads '\\' as '/': sub/evil.trk. Tracker reads
    // "sub\evil.trk<NUL>.png", no project. Found by the second review of #378.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("backslash-nul.trz");
    ZipRecords records;
    records.add("experiment.trk", "<object/>");
    records.add(QByteArray("sub\\evil.trk\0.png", 17), "<object/>");
    ASSERT_TRUE(writeBytes(path, records.zip()));
    const auto archive = motrack::TrackerArchive::open(path);
    EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
    ASSERT_EQ(archive.skippedMembers().size(), 1);
    EXPECT_TRUE(archive.skippedMembers().front().contains(QChar(0)));
    EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});
}

TEST(TrackerArchive, TreatsAReplacementCharacterInAValidNameAsUnsafeNotAsMalformed)
{
    // U+FFFD encoded as EF BF BD is valid UTF-8: java.util.zip reads the name and Tracker opens the archive. Such
    // names come from tools that already replaced bytes they could not decode. MoTrack must not report the archive
    // as "not valid UTF-8"; the name is unsafe instead (it can hide what it stood for), so the member is skipped and
    // the rest of the archive opens, and a project with such a name refuses the archive as other unsafe ones do.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("replaced.trz");
    const QByteArray replaced("notes \xEF\xBF\xBD.txt");
    for (const bool flagged : {false, true})
    {
        SCOPED_TRACE(flagged ? "flagged" : "unflagged");
        ASSERT_TRUE(motrack::test::writeStoredArchive(
            path, {{.name = "experiment.trk", .bytes = "<object/>"}, {.name = replaced.constData(), .bytes = "kept"}}, flagged));
        const auto archive = motrack::TrackerArchive::open(path);
        EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
        EXPECT_EQ(archive.skippedMembers(), QStringList{QString::fromUtf8(replaced)});
        EXPECT_TRUE(archive.omittedOnSave().isEmpty());
        EXPECT_EQ(extractedFiles(archive.root()), QStringList{"experiment.trk"});
        EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{"experiment.trk"});

        ASSERT_TRUE(motrack::test::writeStoredArchive(path, {{.name = "exp\xEF\xBF\xBD.trk", .bytes = "<object/>"}}, flagged));
        try
        {
            std::ignore = motrack::TrackerArchive::open(path);
            ADD_FAILURE() << "A project with a replacement character in its name was extracted.";
        }
        catch (const motrack::ProjectError& error)
        {
            EXPECT_NE(std::string(error.what()).find("unsafe member name"), std::string::npos) << error.what();
        }
    }
}

TEST(TrackerArchive, NamesOnlyNameConversionWarningsAsNonUtf8Names)
{
    // libarchive's ZIP reader texts for a name hdrcharset=UTF-8 cannot convert; anything else keeps the generic message.
    EXPECT_TRUE(motrack::detail::isNameConversionWarning("Pathname cannot be converted from UTF-8 to current locale."));
    EXPECT_TRUE(motrack::detail::isNameConversionWarning("Symlink cannot be converted from UTF-8 to current locale."));
    EXPECT_FALSE(motrack::detail::isNameConversionWarning("ZIP bad CRC: 0x1234 should be 0x5678"));
    EXPECT_FALSE(motrack::detail::isNameConversionWarning("Truncated ZIP file header"));
    EXPECT_FALSE(motrack::detail::isNameConversionWarning("Inconsistent uncompressed size: 4 in central directory, 5 in local header"));
    EXPECT_FALSE(motrack::detail::isNameConversionWarning(""));
}

TEST(TrackerArchive, ZipAndTrzFilesAreTrackerArchivesAndOnlyZipsAreNeverSaveTargets)
{
    // Tracker's ResourceLoader.isJarZipTrz: a .zip experiment opens exactly as a .trz (#224).
    for (const auto* path : {"a.trz", "A.TRZ", "Lab 3.zip", "C:/library/Ball Toss.ZIP", "nested.trk/x.Zip"})
        EXPECT_TRUE(motrack::isTrackerArchivePath(path)) << path;
    // Tracker reads .jar the same way, for EJS models; no library experiment is one and MoTrack does not open them.
    for (const auto* path : {"a.trk", "a.motrack", "a.jar", "a.zip.trk", "a.trz.bak", "zip", "trz"})
        EXPECT_FALSE(motrack::isTrackerArchivePath(path)) << path;
    EXPECT_TRUE(motrack::isTrackerZipPath("Ball Toss.ZIP"));
    EXPECT_FALSE(motrack::isTrackerZipPath("Ball Toss.trz"));
    EXPECT_FALSE(motrack::isTrackerZipPath("Ball Toss.zip.trz"));
}

TEST(TrackerArchive, RefusesAnArchiveWithoutAProjectAsNotATrackerExperiment)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    // Tracker warns "Not a Tracker file" for a ZIP or TRZ without a .trk member; Finder metadata is not a project.
    for (const auto* name : {"images.zip", "images.trz"})
    {
        SCOPED_TRACE(name);
        const auto path = temporary.filePath(name);
        ASSERT_TRUE(motrack::test::writeArchive(path,
                                                {{.name = "frame0.png", .bytes = "png"},
                                                 {.name = "frame1.png", .bytes = "png"},
                                                 {.name = "notes/read me.txt", .bytes = "text"},
                                                 {.name = "__MACOSX/._lab.trk", .bytes = motrack::test::appleDoubleBytes()}}));
        try
        {
            std::ignore = motrack::TrackerArchive::open(path);
            ADD_FAILURE() << "An archive without a Tracker project must not open.";
        }
        catch (const motrack::ProjectError& error)
        {
            EXPECT_TRUE(QString::fromUtf8(error.what()).contains("no Tracker project")) << error.what();
        }
    }
}

TEST(TrackerArchive, MemberKeysAreNfc)
{
    const auto nfc = QString::fromUtf8("expérience/帧.trk").toStdString();
    const auto nfd = QString::fromStdString(nfc).normalized(QString::NormalizationForm_D).toStdString();
    ASSERT_NE(nfc, nfd);
    EXPECT_EQ(motrack::archiveMemberKey(nfd), nfc);
    EXPECT_EQ(motrack::archiveMemberKey(nfc), nfc);
    EXPECT_EQ(motrack::archiveMemberKey("experiment.trk"), "experiment.trk");
    EXPECT_EQ(motrack::archiveMemberKey(QString::fromStdString(nfd)), QString::fromStdString(nfc));
}

TEST(TrackerArchive, IdentifiesMembersByNfcWhicheverFormIsStored)
{
    // libarchive returns the names it reads in NFD on macOS and in NFC elsewhere, whatever the archive stores, so
    // an archive made on macOS (decomposed names) and its Windows twin must list, extract and resolve alike on
    // every platform (#308). The records are written directly: libarchive's writers normalize names too.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto project = QString::fromUtf8("expérience/élève.trk");
    const auto image = QString::fromUtf8("expérience/vidéos/îmage ç.png");
    const auto reference = QString::fromUtf8("vidéos/îmage ç.png");
    ASSERT_NE(project, project.normalized(QString::NormalizationForm_D));
    for (const auto form : {QString::NormalizationForm_C, QString::NormalizationForm_D})
    {
        SCOPED_TRACE(form == QString::NormalizationForm_C ? "stored NFC" : "stored NFD");
        const auto storedProject = project.normalized(form).toUtf8();
        const auto storedImage = image.normalized(form).toUtf8();
        const auto path = temporary.filePath(QStringLiteral("stored-%1.trz").arg(static_cast<int>(form)));
        ASSERT_TRUE(motrack::test::writeStoredArchive(
            path, {{.name = storedProject.constData(), .bytes = "<object/>"}, {.name = storedImage.constData(), .bytes = "pixels"}}));
        const auto archive = motrack::TrackerArchive::open(path);
        EXPECT_EQ(archive.projects(), QStringList{project});
        EXPECT_EQ(archive.memberDigests().size(), 2);
        EXPECT_TRUE(archive.memberDigests().contains(project));
        EXPECT_TRUE(archive.memberDigests().contains(image));
        EXPECT_TRUE(archive.skippedMembers().isEmpty());
        auto extracted = extractedFiles(archive.root());
        for (auto& file : extracted)
            file = file.normalized(QString::NormalizationForm_C); // a directory listing has the file system's form
        extracted.sort();
        EXPECT_EQ(extracted, (QStringList{image, project}));
        for (const auto lookup : {QString::NormalizationForm_C, QString::NormalizationForm_D})
        {
            SCOPED_TRACE(lookup == QString::NormalizationForm_C ? "lookup NFC" : "lookup NFD");
            EXPECT_EQ(archive.projectPath(project.normalized(lookup)), QDir(archive.root()).filePath(project));
            EXPECT_TRUE(QFileInfo(archive.projectPath(project.normalized(lookup))).isFile());
            EXPECT_TRUE(archive.memberMatchesSource(image.normalized(lookup)));
            motrack::LegacyProject experiment;
            experiment.clip.mediaReferences = {reference.normalized(lookup).toStdString(),
                                               ("./" + reference.normalized(lookup)).toStdString(),
                                               ("archive.trz!/" + image.normalized(lookup)).toStdString(),
                                               QString::fromUtf8("vidéos/image c.png").toStdString()};
            archive.resolveMedia(experiment, project.normalized(lookup));
            EXPECT_EQ(experiment.clip.mediaReferences,
                      (std::vector<std::string>{image.toStdString(), image.toStdString(), image.toStdString(), ""}));
        }
    }
    // Tracker reads the two spellings as two members. MoTrack cannot tell them apart by identity, nor could a
    // normalization-insensitive file system hold both, so the archive is refused as ambiguous.
    const auto composed = QString::fromUtf8("vidéo.png").toUtf8();
    const auto decomposed = QString::fromUtf8("vidéo.png").normalized(QString::NormalizationForm_D).toUtf8();
    const auto ambiguous = temporary.filePath("ambiguous.trz");
    ASSERT_TRUE(motrack::test::writeStoredArchive(ambiguous,
                                                  {{.name = "experiment.trk", .bytes = "<object/>"},
                                                   {.name = composed.constData(), .bytes = "a"},
                                                   {.name = decomposed.constData(), .bytes = "b"}}));
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(ambiguous), motrack::ProjectError);
}

TEST(TrackerArchive, CancelsExtraction)
{
    const std::atomic_bool cancelled{true};
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(fixturePath("archive.trz"), &cancelled), motrack::ProjectError);
}

#ifndef _WIN32
TEST(TrackerArchive, ReadsUnicodeMembersInTheCLocaleAndRestoresCallerState)
{
    const auto callerLocale = newlocale(LC_ALL_MASK, "C", nullptr);
    ASSERT_NE(callerLocale, nullptr);
    const auto freeCallerLocale = qScopeGuard([callerLocale] { freelocale(callerLocale); });
    const auto previousLocale = uselocale(callerLocale);
    ASSERT_NE(previousLocale, nullptr);
    const auto restoreCallerLocale = qScopeGuard([previousLocale] { uselocale(previousLocale); });
    const std::string globalLocale = std::setlocale(LC_CTYPE, nullptr);
    const auto archive = motrack::TrackerArchive::open(fixturePath("../corpus/fixtures/linked-images/archived-images.trz"));
    EXPECT_EQ(archive.projects(), QStringList{"experiment.trk"});
    QFile notes(archive.root() + QString::fromUtf8("/support/notes é.txt"));
    ASSERT_TRUE(notes.open(QIODevice::ReadOnly));
    EXPECT_FALSE(notes.readAll().isEmpty());
    EXPECT_EQ(uselocale(nullptr), callerLocale);
    // The same where only the names of the projects are read, also for a project with such a name.
    const QTemporaryDir temporary;
    const auto path = temporary.filePath(QString::fromUtf8("paquete é 😀.trz"));
    ASSERT_TRUE(motrack::test::writeStoredArchive(
        path, {{.name = "支持/é.trk", .bytes = "<object/>"}, {.name = "vidéos/ñ.png", .bytes = "a"}}, true));
    EXPECT_EQ(motrack::trackerArchiveProjectNames(path), QSet<QString>{QString::fromUtf8("支持/é.trk")});
    EXPECT_EQ(uselocale(nullptr), callerLocale);
    EXPECT_EQ(globalLocale, std::setlocale(LC_CTYPE, nullptr));
    EXPECT_THROW(std::ignore = motrack::TrackerArchive::open(fixturePath("point-mass.trk")), motrack::ProjectError);
    EXPECT_EQ(uselocale(nullptr), callerLocale);
    EXPECT_EQ(globalLocale, std::setlocale(LC_CTYPE, nullptr));
}
#endif

TEST(TrackerArchive, OwnsTheOriginalSnapshotUntilTheLastOwnerIsDestroyed)
{
    QTemporaryDir temporary;
    const auto original = temporary.filePath("original.trz");
    ASSERT_TRUE(QFile::copy(fixturePath("archive.trz"), original));
    QFile input(original);
    ASSERT_TRUE(input.open(QIODevice::ReadOnly));
    const auto bytes = input.readAll();
    input.close();
    QString source;
    QString extracted;
    {
        auto archive = motrack::TrackerArchive::open(original);
        source = archive.sourcePath();
        extracted = archive.root();
        ASSERT_TRUE(QFile::remove(original));
        const auto moved = std::move(archive);
        EXPECT_EQ(moved.sourcePath(), source);
        EXPECT_EQ(moved.root(), extracted);
        QFile snapshot(source);
        ASSERT_TRUE(snapshot.open(QIODevice::ReadOnly));
        EXPECT_EQ(snapshot.readAll(), bytes);
        EXPECT_TRUE(QFileInfo(moved.projectPath("image-sequence.trk")).isFile());
    }
    EXPECT_FALSE(QFileInfo::exists(source));
    EXPECT_FALSE(QFileInfo::exists(extracted));
}

} // namespace
