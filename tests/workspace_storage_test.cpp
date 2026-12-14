#include "workspace_storage.hpp"

#include "archive_fixture.hpp"
#include "archive_group.hpp"
#include "reduced_documents.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTemporaryDir>
#include <QThread>
#include <gtest/gtest.h>

#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace
{

/// Runs `work` on a thread that asks for a 512 KB stack, macOS's default for a worker and the smallest on a supported
/// platform. Windows ignores the request and gives the program's 1 MB (measured), so only macOS and Linux test 512 KB.
void onSmallStack(const std::function<void()>& work)
{
    std::exception_ptr failure;
    const std::unique_ptr<QThread> thread(QThread::create(
        [&]
        {
            try
            {
                work();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }));
    thread->setStackSize(512U * 1024U);
    thread->start();
    thread->wait();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

void put(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(bytes), bytes.size());
}

/// The message `work` is refused with on a small stack; empty when it is not refused.
std::string refusal(const std::function<void()>& work)
{
    std::string message;
    onSmallStack(
        [&]
        {
            try
            {
                work();
            }
            catch (const motrack::ProjectError& error)
            {
                message = error.what();
            }
        });
    return message;
}

TEST(WorkspaceStorage, OpensTheDeepestJsonOnASmallStackAndRefusesDeeper)
{
    // Qt parses nested JSON recursively, which can overflow a worker's stack before Qt's own limit (#441).
    QTemporaryDir temporary;
    const auto path = temporary.filePath("deep.motrack");
    // An earlier version, whose reader ignores unknown keys. Version 7 refuses them; NativeDocument's test covers it.
    QFile file(QString::fromUtf8(MOTRACK_FIXTURES) + "/native/v5-plain.motrack");
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto saved = file.readAll();
    file.close();
    ASSERT_TRUE(saved.startsWith('{'));
    // A real project with a key that the reader ignores; the project itself is the outermost level.
    const auto withLevels = [&saved](int levels)
    {
        return "{\"ignored\":" + QByteArray(levels - 1, '[') + QByteArray(levels - 1, ']') + "," + saved.mid(1);
    };
    put(path, withLevels(motrack::MAX_WORKSPACE_JSON_DEPTH));
    EXPECT_EQ(refusal([&] { (void)motrack::readWorkspaceDocument(path); }), "");
    // Other checks would refuse some of these too, so the message shows that the depth check did, before Qt parsed.
    for (const int levels : {motrack::MAX_WORKSPACE_JSON_DEPTH + 1, 1'000, 1'000'000})
    {
        SCOPED_TRACE(levels);
        for (const auto& text : {withLevels(levels), QByteArray(levels, '['), QByteArray(levels, '[') + QByteArray(levels, ']')})
        {
            put(path, text);
            EXPECT_NE(refusal([&] { (void)motrack::readWorkspaceDocument(path); }).find("nested too deeply"), std::string::npos);
            EXPECT_NE(refusal([&] { (void)motrack::readArchiveGroup(path); }).find("nested too deeply"), std::string::npos);
        }
    }
}

TEST(WorkspaceStorage, CountsJsonDepthOutsideStrings)
{
    const QByteArray brackets(1'000, '[');
    // Brackets in strings and keys, after an escaped quote or an escaped backslash, are text.
    const auto text = motrack::parseWorkspaceJson(R"({"a":"\")" + brackets + R"(",")" + brackets + R"(":"\\","b":[1]})");
    EXPECT_EQ(text.value("a").toString(), "\"" + QString::fromLatin1(brackets));
    EXPECT_EQ(text.value(QString::fromLatin1(brackets)).toString(), "\\");
    EXPECT_EQ(text.value("b").toArray().size(), 1);
    // After a string that ends in an escaped backslash, they count again.
    EXPECT_THROW((void)motrack::parseWorkspaceJson(R"({"a":"\\","b":)" + brackets), motrack::ProjectError);
    // Siblings do not add depth, and text that is not an object gives nothing.
    QByteArray siblings = R"({"a":[)";
    for (int index = 0; index < 1'000; ++index)
    {
        siblings += "[],";
    }
    EXPECT_EQ(motrack::parseWorkspaceJson(siblings + "[]]}").value("a").toArray().size(), 1'001);
    EXPECT_TRUE(motrack::parseWorkspaceJson("[1]").isEmpty());
    EXPECT_TRUE(motrack::parseWorkspaceJson(R"({"a":)").isEmpty());
}

/// Text for a project.json that only says what it is.
QByteArray claim(const QByteArray& version, const QByteArray& more = {})
{
    return R"({"format":"MoTrack","version":)" + version + more + "}";
}

constexpr auto NEWER = "This project was saved by a newer MoTrack (format version 8). Open it with that version.";
constexpr auto INVALID = "Invalid or unavailable MoTrack project storage.";

/// How a ZIP of exactly these bytes is refused. The file must not change.
std::string bundleRefusal(const QByteArray& bytes)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("project.motrack");
    put(path, bytes);
    const auto document = refusal([&] { static_cast<void>(motrack::readWorkspaceDocument(path)); });
    EXPECT_EQ(refusal([&] { static_cast<void>(motrack::readArchiveGroup(path)); }), document);
    QFile after(path);
    EXPECT_TRUE(after.open(QIODevice::ReadOnly) && after.readAll() == bytes);
    EXPECT_EQ(QDir(directory.path()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot).size(), 1);
    return document;
}

std::string bundleRefusal(const std::vector<motrack::test::ArchiveEntry>& entries)
{
    return bundleRefusal(motrack::test::storedArchiveBytes(entries));
}

TEST(WorkspaceStorage, NamesANewerMoTrackForABundleWithUnknownEntries)
{
    const auto newer = claim("8");
    EXPECT_EQ(bundleRefusal({{"project.json", newer}, {"media/0", "video"}}), NEWER);
    EXPECT_EQ(bundleRefusal({{"save", "id"}, {"media/0", "video"}, {"project.json", newer}}), NEWER);
    EXPECT_EQ(bundleRefusal({{"project.json", newer}, {"tracker/source.trz", "archive"}, {"media/0", "video"}}), NEWER);
    EXPECT_EQ(bundleRefusal({{"project.json", newer}}), NEWER);
    EXPECT_EQ(bundleRefusal({{"media/0", "video"}, {"project.json", claim("8", R"(,"kind":"archive-group")")}}), NEWER);
    // A test has the "C" locale, as a program without MoTrack's locale setup. The names of the other entries are no reason to stop.
    EXPECT_EQ(bundleRefusal({{"支持/é 😀.png", "picture"}, {"project.json", newer}}), NEWER);
    // An archive that this version cannot open does not hide the version either.
    EXPECT_EQ(bundleRefusal({{"project.json", newer}, {"tracker/source.trz", "not an archive"}}), NEWER);
    EXPECT_EQ(bundleRefusal({{"project.json", claim("7", R"(,"requires":["later"])")}, {"media/0", "video"}}),
              "This project needs a newer MoTrack: it requires the feature \"later\". Open it with that version.");
}

TEST(WorkspaceStorage, KeepsTheErrorOfABundleThatIsNotNewer)
{
    const auto newer = claim("8");
    const auto with = [](const QByteArray& json)
    {
        return bundleRefusal({{.name = "project.json", .bytes = json}, {.name = "media/0", .bytes = "video"}});
    };
    for (const auto* version : {"7", "1", "0", "-8", "7.5", "\"8\"", "null", "99999999999"})
    {
        EXPECT_EQ(with(claim(version)), INVALID) << version;
    }
    EXPECT_EQ(with(claim("7", R"(,"requires":[])")), INVALID);
    EXPECT_EQ(with(claim("7", R"(,"requires":[1])")), INVALID);
    EXPECT_EQ(with(claim("6", R"(,"requires":["later"])")), INVALID); // Only version 7 has features.
    EXPECT_EQ(with("text"), INVALID);
    EXPECT_EQ(with({}), INVALID);
    EXPECT_EQ(with(newer.chopped(1)), INVALID);
    EXPECT_EQ(with(R"({"format":"Other","version":8})"), INVALID);
    EXPECT_EQ(with(claim("8", R"(,"deep":)" + QByteArray(200, '[') + QByteArray(200, ']'))), INVALID);
    EXPECT_EQ(bundleRefusal({{"media/0", "video"}}), INVALID);
    EXPECT_EQ(bundleRefusal({{"folder/project.json", newer}, {"media/0", "video"}}), INVALID);
    EXPECT_EQ(bundleRefusal({{"project.json", newer}, {"media/0", "video"}, {"project.json", newer}}), INVALID);
    EXPECT_EQ(bundleRefusal("PK"), INVALID);

    // Changes to the only entry: cut short, with other content than its CRC-32, and encrypted.
    const auto valid = motrack::test::storedArchiveBytes({{.name = "project.json", .bytes = newer}});
    EXPECT_EQ(bundleRefusal(valid), NEWER);
    EXPECT_EQ(bundleRefusal(valid.chopped(30)), INVALID);
    auto changed = valid;
    changed.replace("\"version\":8", "\"version\":9");
    EXPECT_EQ(bundleRefusal(changed), INVALID);
    const auto central = valid.lastIndexOf(QByteArray("PK\x01\x02", 4));
    ASSERT_GT(central, 0);
    for (const int flag : {0x01, 0x40}) // Ordinary and strong encryption. With only the second, libarchive returns the data.
    {
        auto encrypted = valid;
        encrypted[6] = static_cast<char>(encrypted[6] | flag);
        encrypted[central + 8] = static_cast<char>(encrypted[central + 8] | flag);
        EXPECT_EQ(bundleRefusal(encrypted), INVALID) << flag;
    }

    const QTemporaryDir directory;
    const auto link = directory.filePath("link.motrack");
    ASSERT_TRUE(motrack::test::writeArchive(link, {{"project.json", {}, true}, {"media/0", "video"}}));
    EXPECT_EQ(refusal([&] { static_cast<void>(motrack::readWorkspaceDocument(link)); }), INVALID);
}

TEST(WorkspaceStorage, BoundsTheSearchForANewerVersion)
{
    // The number of entries. project.json is the last one.
    std::vector<motrack::test::ArchiveEntry> entries(65535, {.name = "media/0", .bytes = {}});
    entries.push_back({.name = "project.json", .bytes = claim("8")});
    EXPECT_EQ(bundleRefusal(entries), NEWER);
    entries.insert(entries.begin(), {.name = "media/0", .bytes = {}});
    EXPECT_EQ(bundleRefusal(entries), INVALID);

    // The size of the directory: entries with an unknown extra field of 60,000 bytes, below and above 16 MiB in all.
    const QByteArray field = QByteArray::fromHex("999960ea") + QByteArray(60000, 'x');
    const auto wide = [&](std::size_t count)
    {
        std::vector<motrack::test::ArchiveEntry> result(count, {.name = "media/0", .bytes = {}, .extra = field});
        result.push_back({.name = "project.json", .bytes = claim("8")});
        return bundleRefusal(result);
    };
    EXPECT_EQ(wide(270), NEWER);
    EXPECT_EQ(wide(290), INVALID);
}

TEST(WorkspaceStorage, NamesANewerMoTrackForABundleLargerThanThisVersionReads)
{
    const QTemporaryDir directory;
    const auto path = directory.filePath("large.motrack");
    const auto write = [&](const QByteArray& json, const char* other)
    {
        // A hole before the ZIP. Readers of ZIP files accept bytes before the first entry.
        QFile file(path);
        // The file keeps its size from the write before, because NTFS writes the whole hole each time.
        constexpr qint64 HOLE = qint64{700} * 1024 * 1024;
        ASSERT_TRUE(file.open(QIODevice::ReadWrite) && file.write("PK") == 2 && file.resize(HOLE) && file.seek(HOLE));
        const auto zip = motrack::test::storedArchiveBytes({{.name = "project.json", .bytes = json}, {.name = other, .bytes = "data"}});
        ASSERT_EQ(file.write(zip), zip.size());
    };
    const auto read = [&]
    {
        return refusal([&] { static_cast<void>(motrack::readWorkspaceDocument(path)); });
    };
    write(claim("8"), "media/0");
    EXPECT_EQ(read(), NEWER);
    write(claim("7"), "media/0");
    EXPECT_EQ(read(), INVALID);
    // With the entries that this version knows, only the size refuses it.
    write(claim("7"), "tracker/source.trz");
    EXPECT_EQ(read(), INVALID);
}

TEST(WorkspaceStorage, DoesNotReadAProjectJsonThatIsTooLargeForItsVersion)
{
    // Spaces after the object, deflated so that the file stays small. The limit applies to the JSON itself.
    const QTemporaryDir directory;
    const auto path = directory.filePath("project.motrack");
    const auto read = [&](qint64 size)
    {
        const auto json = claim("8").leftJustified(static_cast<qsizetype>(size), ' ');
        EXPECT_TRUE(motrack::test::writeArchive(
            path, {{.name = "project.json", .bytes = json}, {.name = "media/0", .bytes = "video"}}, "zip:compression=deflate"));
        return refusal([&] { static_cast<void>(motrack::readWorkspaceDocument(path)); });
    };
    EXPECT_EQ(read(motrack::MAX_WORKSPACE_JSON_BYTES), NEWER);
    EXPECT_EQ(read(motrack::MAX_WORKSPACE_JSON_BYTES + 1), INVALID);
}

TEST(WorkspaceStorage, BoundsTheCompressedInputOfAProjectJson)
{
    // Deflate data can have any number of empty blocks. They give no output, so the limit of the content does not help.
    const auto json = claim("8");
    const auto stored = motrack::test::storedArchiveBytes({{.name = "project.json", .bytes = json}});
    const auto content = stored.indexOf(json);
    const auto little = [](quint32 value, int bytes)
    {
        QByteArray result;
        for (int index = 0; index < bytes; ++index)
        {
            result.append(static_cast<char>((value >> (8 * index)) & 0xffU));
        }
        return result;
    };
    const auto with = [&](qsizetype emptyBytes)
    {
        const auto size = static_cast<quint32>(json.size());
        const auto data = QByteArray::fromHex("000000ffff").repeated(emptyBytes / 5) + QByteArray(1, '\x01') + little(size, 2) +
                          little(size ^ 0xffffU, 2) + json;
        auto zip = stored;
        zip.replace(content, json.size(), data);
        const auto compressed = little(static_cast<quint32>(data.size()), 4);
        const auto central = content + data.size();
        zip.replace(8, 2, little(8, 2)).replace(18, 4, compressed);
        zip.replace(central + 10, 2, little(8, 2)).replace(central + 20, 4, compressed);
        zip.replace(zip.size() - 6, 4, little(static_cast<quint32>(central), 4));
        return bundleRefusal(zip);
    };
    constexpr qsizetype MEBIBYTE = qsizetype{1024} * 1024;
    EXPECT_EQ(with(0), NEWER);
    EXPECT_EQ(with(140 * MEBIBYTE), NEWER);
    EXPECT_EQ(with(150 * MEBIBYTE), INVALID);
}
} // namespace
