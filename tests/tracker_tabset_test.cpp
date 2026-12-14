#include "tracker_tabset.hpp"

#include "archive_fixture.hpp"
#include "filesystem_path.hpp"
#include "legacy_project.hpp"
#include "local_media_path.hpp"
#include "osp_layout.hpp"
#include "tabset_files.hpp"
#include "tracker_archive.hpp"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <ranges>
#include <string>
#include <system_error>
#include <vector>

namespace
{

using motrack::TabsetEntry;
using motrack::TabsetItem;
using motrack::TabsetItemStatus;

constexpr auto PANEL = R"(<?xml version="1.0" encoding="UTF-8"?>
<object class="org.opensourcephysics.cabrillo.tracker.TrackerPanel">
</object>
)";

constexpr std::string_view TFRAME_OPEN = R"(<object class="org.opensourcephysics.cabrillo.tracker.TFrame">)";

void writeFile(const QString& path, std::string_view bytes)
{
    ASSERT_TRUE(QDir().mkpath(QFileInfo(path).path()));
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    ASSERT_EQ(file.write(bytes.data(), static_cast<qint64>(bytes.size())), static_cast<qint64>(bytes.size()));
}

void writeTabset(const QString& path, const std::vector<TabsetEntry>& entries)
{
    writeFile(path, motrack::test::tabsetXml(entries));
}

TabsetEntry relativeEntry(std::string relative)
{
    return {.absolute = std::nullopt, .relative = std::move(relative)};
}

QString canonical(const QString& path)
{
    return QFileInfo(path).canonicalFilePath();
}

std::vector<TabsetItemStatus> statuses(const std::vector<TabsetItem>& items)
{
    auto view = items | std::views::transform(&TabsetItem::status);
    return {view.begin(), view.end()};
}

std::vector<TabsetEntry> entriesOf(const std::string& xml)
{
    auto parsed = motrack::parseTrackerTabset(xml);
    EXPECT_TRUE(parsed.has_value()) << (parsed ? std::string{} : parsed.error()) << '\n' << xml;
    return parsed ? parsed->entries : std::vector<TabsetEntry>{};
}

/// A tabset as Tracker on Windows writes it: CRLF line breaks and no final one, here with a property Tracker ignores.
constexpr std::string_view TRACKER_WRITTEN = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n"
                                             "<object class=\"org.opensourcephysics.cabrillo.tracker.TFrame\">\r\n"
                                             "    <property name=\"note\" type=\"string\">kept as written</property>\r\n"
                                             "    <property name=\"tabs\" type=\"array\" class=\"[[Ljava.lang.String;\">\r\n"
                                             "        <property name=\"[0]\" type=\"array\" class=\"[Ljava.lang.String;\">\r\n"
                                             "            <property name=\"[0]\" type=\"string\">C:/old/a.trk</property>\r\n"
                                             "            <property name=\"[1]\" type=\"string\">a.trk</property>\r\n"
                                             "        </property>\r\n"
                                             "        <property name=\"[1]\" type=\"array\" class=\"[Ljava.lang.String;\">\r\n"
                                             "            <property name=\"[0]\" type=\"string\">C:/old/b.trz</property>\r\n"
                                             "            <property name=\"[1]\" type=\"string\">b.trz</property>\r\n"
                                             "        </property>\r\n"
                                             "    </property>\r\n"
                                             "</object>";

std::string replaced(std::string text, std::string_view from, std::string_view to)
{
    const auto position = text.find(from);
    EXPECT_NE(position, std::string::npos) << from;
    if (position != std::string::npos)
        text.replace(position, from.size(), to);
    return text;
}

TEST(TrackerTabset, ReadsOspXmlControlLayout)
{
    const std::vector<TabsetEntry> entries{
        {.absolute = "/data/run 1/ball.trk", .relative = "run 1/ball.trk"},
        {.absolute = "/data/R&D/cart's.trz", .relative = "R&D/cart's.trz"},
        relativeEntry("video.mov"),
    };
    // XMLControlElement.toString, which Tracker writes without a final line break.
    const std::string xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<object class="org.opensourcephysics.cabrillo.tracker.TFrame">
    <property name="tabs" type="array" class="[[Ljava.lang.String;">
        <property name="[0]" type="array" class="[Ljava.lang.String;">
            <property name="[0]" type="string">/data/run 1/ball.trk</property>
            <property name="[1]" type="string">run 1/ball.trk</property>
        </property>
        <property name="[1]" type="array" class="[Ljava.lang.String;">
            <property name="[0]" type="string"><![CDATA[/data/R&D/cart's.trz]]></property>
            <property name="[1]" type="string"><![CDATA[R&D/cart's.trz]]></property>
        </property>
        <property name="[2]" type="array" class="[Ljava.lang.String;">
            <property name="[1]" type="string">video.mov</property>
        </property>
    </property>
</object>)";
    EXPECT_EQ(entriesOf(xml), entries);
    EXPECT_TRUE(motrack::isTrackerTabset(xml));
    EXPECT_FALSE(motrack::isTrackerTabset(PANEL));
    EXPECT_FALSE(motrack::isTrackerTabset("<object"));
    EXPECT_EQ(motrack::test::tabsetXml(entries), xml); // The other tests read this layout too.

    // Tracker writes a frame without saveable tabs as a self-closing tabs array.
    const std::string none = R"(<?xml version="1.0" encoding="UTF-8"?>
<object class="org.opensourcephysics.cabrillo.tracker.TFrame">
    <property name="tabs" type="array" class="[[Ljava.lang.String;"/>
</object>)";
    EXPECT_TRUE(entriesOf(none).empty());
    EXPECT_EQ(motrack::test::tabsetXml({}), none);
    // An absolute path may be empty, which is not the same as a missing one.
    const std::vector<TabsetEntry> blank{{.absolute = "", .relative = "a.trk"}};
    EXPECT_EQ(entriesOf(motrack::test::tabsetXml(blank)), blank);
}

// Deliberately lenient: OSP sizes an array from its last element, so Tracker cannot load out-of-order indices,
// but MoTrack accepts any unique dense order.
TEST(TrackerTabset, ParsesIndicesInAnyOrderUnicodeAndIgnoresUnknownProperties)
{
    const auto xml = std::string(R"(<?xml version="1.0" encoding="UTF-8"?>
<object class="org.opensourcephysics.cabrillo.tracker.TFrame">
    <property name="unknown" type="string">kept by Tracker's loader as unused</property>
    <property name="tabs" type="array" class="[[Ljava.lang.String;">
        <property name="[1]" type="array" class="[Ljava.lang.String;">
            <property name="[1]" type="string">b.trk</property>
            <property name="[0]" type="string">/x/b.trk</property>
        </property>
        <property name="[0]" type="array" class="[Ljava.lang.String;">
            <property name="[0]" type="string">/x/)") +
                     "\xC3\xA9t\xC3\xA9.trk" +
                     R"(</property>
            <property name="[1]" type="string">)" +
                     "\xC3\xA9t\xC3\xA9.trk" + R"(</property>
        </property>
    </property>
    <property name="after" type="string">also unused</property>
</object>)";
    const auto parsed = motrack::parseTrackerTabset(xml);
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    ASSERT_EQ(parsed->entries.size(), 2U);
    EXPECT_EQ(parsed->entries[0].relative, "\xC3\xA9t\xC3\xA9.trk");
    EXPECT_EQ(parsed->entries[1], (TabsetEntry{.absolute = "/x/b.trk", .relative = "b.trk"}));

    const auto empty = motrack::parseTrackerTabset(std::string(TFRAME_OPEN).replace(TFRAME_OPEN.size() - 1, 1, "/>"));
    ASSERT_TRUE(empty.has_value()) << empty.error();
    EXPECT_TRUE(empty->entries.empty());
}

TEST(TrackerTabset, ReadsTabsetsAsTrackersLineReaderDoes)
{
    const auto entry = [](std::string_view relative)
    {
        return std::format("        <property name=\"[0]\" type=\"array\" class=\"[Ljava.lang.String;\">\n"
                           "            <property name=\"[1]\" type=\"string\">{}</property>\n"
                           "        </property>\n",
                           relative);
    };
    const auto document = [](std::string_view before, std::string_view tabs)
    {
        return std::format("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n{}\n{}"
                           "    <property name=\"tabs\" type=\"array\" class=\"[[Ljava.lang.String;\">\n{}    </property>\n</object>",
                           TFRAME_OPEN,
                           before,
                           tabs);
    };
    // OSP decodes no entities and reads element-like text literally; Tracker would look for exactly these files.
    EXPECT_EQ(entriesOf(document("", entry("R&amp;D/a<b/>.trk"))), std::vector{relativeEntry("R&amp;D/a<b/>.trk")});
    // A document type is inert text, so this is an empty TFrame, as in Tracker.
    EXPECT_TRUE(entriesOf(std::format("<!DOCTYPE x>{}", std::string(TFRAME_OPEN).replace(TFRAME_OPEN.size() - 1, 1, "/>"))).empty());
    // A blank line ends an array (#196): Tracker reads only the first tab, and the second becomes an unused property.
    auto second = entry("second.trk");
    second.replace(second.find("[0]"), 3, "[1]");
    EXPECT_EQ(entriesOf(document("", entry("first.trk") + "\n" + second)), std::vector{relativeEntry("first.trk")});
    // A saved basepath string replaces the tabset's folder as the base, as XMLControlElement.getString returns it.
    const auto based =
        motrack::parseTrackerTabset(document("    <property name=\"basepath\" type=\"string\">/elsewhere</property>\n", entry("a.trk")));
    ASSERT_TRUE(based.has_value()) << based.error();
    EXPECT_EQ(based->basepath, "/elsewhere");
    EXPECT_EQ(motrack::tabsetBase(*based, "/set/tabs.trk"), "/elsewhere");
    const auto unbased =
        motrack::parseTrackerTabset(document("    <property name=\"basepath\" type=\"int\">3</property>\n", entry("a.trk")));
    ASSERT_TRUE(unbased.has_value()) << unbased.error();
    EXPECT_FALSE(unbased->basepath);
    // CRLF, as Tracker writes on Windows.
    EXPECT_EQ(
        entriesOf(std::string(TRACKER_WRITTEN)),
        (std::vector<TabsetEntry>{{.absolute = "C:/old/a.trk", .relative = "a.trk"}, {.absolute = "C:/old/b.trz", .relative = "b.trz"}}));

    // Unreadable XML is reported as Tracker import reports it.
    const auto windows1252 = motrack::parseTrackerTabset(document("", entry("caf\xE9.trk")));
    ASSERT_FALSE(windows1252.has_value());
    EXPECT_TRUE(windows1252.error().starts_with("Invalid Tracker XML at line")) << windows1252.error();
    EXPECT_TRUE(windows1252.error().contains("Windows-1252")) << windows1252.error();
    const auto truncated = motrack::parseTrackerTabset(document("", entry("a.trk")).substr(0, 200));
    ASSERT_FALSE(truncated.has_value());
    EXPECT_TRUE(truncated.error().starts_with("Invalid Tracker XML")) << truncated.error();
}

TEST(TrackerTabset, RejectsMalformedOrUnsupportedStructure)
{
    const auto frame = [](std::string_view tabs)
    {
        return motrack::test::ospLayout(std::format(R"(<object class="org.opensourcephysics.cabrillo.tracker.TFrame">{}</object>)", tabs));
    };
    const auto tabs = [](std::string_view children)
    {
        return std::format(R"(<property name="tabs" type="array" class="[[Ljava.lang.String;">{}</property>)", children);
    };
    const auto matrix = [&](std::string_view children)
    {
        return frame(tabs(children));
    };
    const auto entry = [](std::string_view index, std::string_view children)
    {
        return std::format(R"(<property name="[{}]" type="array" class="[Ljava.lang.String;">{}</property>)", index, children);
    };
    const auto relative = R"(<property name="[1]" type="string">a.trk</property>)";
    const std::vector<std::string> invalid{
        "<object",
        PANEL,
        frame(R"(<property name="tabs" type="string">a.trk</property>)"),
        frame(R"(<property name="tabs" type="array" class="[Ljava.lang.String;"/>)"),
        matrix(std::format("{}{}", entry("0", relative), entry("0", relative))),
        matrix(entry("1", relative)),
        matrix(entry("01", relative)),
        matrix(entry("-1", relative)),
        matrix(entry("array", relative)),
        matrix(R"(<property name="[0]" type="array" class="[Ljava.lang.Object;"/>)"),
        matrix(R"(<property name="[0]" type="string">a.trk</property>)"),
        matrix(entry("0", R"(<property name="[0]" type="string">/a.trk</property>)")),
        matrix(entry("0", R"(<property name="[1]" type="string"></property>)")),
        matrix(entry("0", R"(<property name="[1]" type="int">1</property>)")),
        matrix(entry("0", R"(<property name="[2]" type="string">x</property>)")),
        matrix(entry("0", std::format("{}{}", relative, relative))),
        frame(tabs("") + tabs("")),
    };
    for (const auto& xml : invalid)
        EXPECT_FALSE(motrack::parseTrackerTabset(xml).has_value()) << xml;

    std::string many;
    for (std::size_t index = 0; index <= motrack::MAX_TABSET_ENTRIES; ++index)
        many += entry(std::to_string(index), relative);
    EXPECT_FALSE(motrack::parseTrackerTabset(matrix(many)).has_value());
    EXPECT_FALSE(motrack::parseTrackerTabset(std::string(motrack::MAX_TRACKER_XML_BYTES + 1, ' ')).has_value());
}

TEST(TrackerTabset, ResolvesInTrackerOrder)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto tabsetDirectory = directory.filePath("set");
    const auto working = directory.filePath("working");
    writeFile(tabsetDirectory + "/a.trk", PANEL);
    writeFile(working + "/a.trk", PANEL);
    writeFile(working + "/b.trk", PANEL);
    writeFile(directory.filePath("absolute/c.trk"), PANEL);
    const auto absolute = canonical(directory.filePath("absolute/c.trk")).toStdString();

    EXPECT_EQ(motrack::resolveTabsetEntry(TabsetEntry{.absolute = absolute, .relative = "a.trk"}, tabsetDirectory, working),
              canonical(tabsetDirectory + "/a.trk"));
    EXPECT_EQ(motrack::resolveTabsetEntry(TabsetEntry{.absolute = absolute, .relative = "b.trk"}, tabsetDirectory, working),
              canonical(working + "/b.trk"));
    EXPECT_EQ(motrack::resolveTabsetEntry(TabsetEntry{.absolute = absolute, .relative = "missing.trk"}, tabsetDirectory, working),
              QString::fromStdString(absolute));
    EXPECT_EQ(motrack::resolveTabsetEntry(TabsetEntry{.absolute = absolute, .relative = "../absolute/c.trk"}, tabsetDirectory, {}),
              QString::fromStdString(absolute));
    EXPECT_EQ(motrack::resolveTabsetEntry(relativeEntry("missing.trk"), tabsetDirectory, working), std::nullopt);
    // An absolute relative slot is joined to its parent by java.io.File, so only the absolute slot applies.
    EXPECT_EQ(motrack::resolveTabsetEntry(relativeEntry(absolute), tabsetDirectory, working), std::nullopt);
    EXPECT_EQ(motrack::resolveTabsetEntry(TabsetEntry{.absolute = absolute, .relative = absolute}, tabsetDirectory, working),
              QString::fromStdString(absolute));
    // Directories are not files.
    EXPECT_EQ(motrack::resolveTabsetEntry(relativeEntry("."), tabsetDirectory, working), std::nullopt);
}

TEST(TrackerTabset, ExpandsNestedTabsetsInOpenOrder)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = directory.path();
    writeFile(base + "/a.trk", PANEL);
    writeFile(base + "/b.trz", "not inspected");
    writeFile(base + "/nested/c.trk", PANEL);
    writeFile(base + "/video \xC3\xA9.mov", "not inspected");
    writeFile(
        base + "/broken.trk",
        motrack::test::ospLayout(R"(<object class="org.opensourcephysics.cabrillo.tracker.TFrame"><property name="tabs"/></object>)"));
    writeTabset(base + "/nested/inner.trk",
                {
                    relativeEntry("c.trk"),
                    relativeEntry("../a.trk"),
                    relativeEntry("../top.trk"),
                    relativeEntry("inner.trk"),
                });
    writeTabset(base + "/top.trk",
                {
                    relativeEntry("a.trk"),
                    relativeEntry("nested/inner.trk"),
                    TabsetEntry{.absolute = canonical(base + "/b.trz").toStdString(), .relative = "moved/b.trz"},
                    relativeEntry("missing.trk"),
                    relativeEntry("broken.trk"),
                    relativeEntry("video \xC3\xA9.mov"),
                    relativeEntry("nested/../a.trk"),
                });
    const auto items = motrack::expandTrackerTabset(base + "/top.trk", {});
    EXPECT_EQ(statuses(items),
              (std::vector{TabsetItemStatus::Resolved,
                           TabsetItemStatus::Resolved,
                           TabsetItemStatus::Duplicate,
                           TabsetItemStatus::Cycle,
                           TabsetItemStatus::Cycle,
                           TabsetItemStatus::Resolved,
                           TabsetItemStatus::Missing,
                           TabsetItemStatus::Unreadable,
                           TabsetItemStatus::Resolved,
                           TabsetItemStatus::Duplicate}));
    ASSERT_EQ(items.size(), 10U);
    EXPECT_EQ(items[0].file, canonical(base + "/a.trk"));
    EXPECT_EQ(items[1].file, canonical(base + "/nested/c.trk"));
    EXPECT_EQ(items[1].tabset, canonical(base + "/nested/inner.trk"));
    EXPECT_EQ(items[5].file, canonical(base + "/b.trz"));
    EXPECT_EQ(items[6].entry.relative, "missing.trk");
    EXPECT_TRUE(items[6].file.isEmpty());
    EXPECT_EQ(items[7].file, canonical(base + "/broken.trk"));
    EXPECT_EQ(items[7].diagnostic, "The tabset's tabs property must be a string matrix.");
    EXPECT_EQ(items[8].file, canonical(base + "/video \xC3\xA9.mov"));
}

TEST(TrackerTabset, ResolvesAgainstASavedBasepathFirst)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = directory.path();
    writeFile(base + "/set/a.trk", PANEL);
    writeFile(base + "/elsewhere/a.trk", PANEL);
    writeFile(base + "/set/b.trk", PANEL);
    const auto withBase = replaced(motrack::test::tabsetXml({relativeEntry("a.trk"), relativeEntry("b.trk")}),
                                   "    <property name=\"tabs\"",
                                   std::format("    <property name=\"basepath\" type=\"string\">{}</property>\n    <property name=\"tabs\"",
                                               QDir(base).filePath("elsewhere").toStdString()));
    writeFile(base + "/set/tabs.trk", withBase);
    const auto items = motrack::expandTrackerTabset(base + "/set/tabs.trk", {});
    ASSERT_EQ(items.size(), 2U);
    // Tracker looks in the basepath, then the working directory, then the absolute path; never the tabset's folder.
    EXPECT_EQ(items[0].file, canonical(base + "/elsewhere/a.trk"));
    EXPECT_EQ(items[1].status, TabsetItemStatus::Missing);
}

TEST(TrackerTabset, BoundsDepthAndTotalEntries)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = directory.path();
    for (int level = 0; level < motrack::MAX_TABSET_DEPTH + 1; ++level)
        writeTabset(base + std::format("/level{}.trk", level).c_str(), {relativeEntry(std::format("level{}.trk", level + 1))});
    writeFile(base + std::format("/level{}.trk", motrack::MAX_TABSET_DEPTH + 1).c_str(), PANEL);
    const auto deep = motrack::expandTrackerTabset(base + "/level0.trk", {});
    ASSERT_EQ(deep.size(), 1U);
    EXPECT_EQ(deep.front().status, TabsetItemStatus::TooDeep);
    EXPECT_EQ(deep.front().file, canonical(base + std::format("/level{}.trk", motrack::MAX_TABSET_DEPTH).c_str()));

    // Two nested tabsets of 200 entries exceed the total bound once, without a report per nesting level.
    for (const auto* name : {"left", "right"})
    {
        std::vector<TabsetEntry> entries;
        for (int index = 0; index < 200; ++index)
        {
            const auto file = std::format("{}-{}.trk", name, index);
            writeFile(base + "/" + file.c_str(), PANEL);
            entries.push_back(relativeEntry(file));
        }
        writeTabset(base + "/" + name + ".trk", entries);
    }
    writeTabset(base + "/many.trk", {relativeEntry("left.trk"), relativeEntry("right.trk")});
    const auto many = motrack::expandTrackerTabset(base + "/many.trk", {});
    ASSERT_EQ(many.size(), motrack::MAX_TABSET_ENTRIES + 1);
    EXPECT_EQ(std::ranges::count(many, TabsetItemStatus::TooMany, &TabsetItem::status), 1);
    EXPECT_EQ(many.back().status, TabsetItemStatus::TooMany);
}

TEST(TrackerTabset, ExpansionFailuresThrowOnlyForTheRequestedTabset)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = directory.path();
    EXPECT_THROW((void)motrack::expandTrackerTabset(base + "/missing.trk", {}), motrack::ProjectError);
    writeFile(base + "/panel.trk", PANEL);
    EXPECT_THROW((void)motrack::expandTrackerTabset(base + "/panel.trk", {}), motrack::ProjectError);
    writeTabset(base + "/set.trk", {relativeEntry("panel.trk")});
    const std::atomic_bool cancelled{true};
    EXPECT_THROW((void)motrack::expandTrackerTabset(base + "/set.trk", {}, &cancelled), motrack::ProjectError);
    const std::atomic_bool running{false};
    EXPECT_EQ(motrack::expandTrackerTabset(base + "/set.trk", {}, &running).size(), 1U);
    EXPECT_FALSE(motrack::readTrackerTabset(base + "/missing.trk").has_value());
    EXPECT_FALSE(motrack::isTrackerTabsetFile(base + "/missing.trk"));
}

TEST(TrackerTabset, NamesAFileByItsIdentityAndAMissingFileByItsName)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = canonical(directory.path());
    const auto missing = base + "/Missing.trk";
#ifdef Q_OS_WIN
    EXPECT_EQ(motrack::tabsetIdentityKey(missing), missing.toCaseFolded());
#else
    EXPECT_EQ(motrack::tabsetIdentityKey(missing), missing);
#endif
    writeFile(base + "/a.trk", PANEL);
    writeFile(base + "/b.trk", PANEL);
    const auto a = motrack::tabsetIdentityKey(base + "/a.trk");
    EXPECT_EQ(motrack::tabsetIdentityKey(base + "/a.trk"), a);
    EXPECT_NE(motrack::tabsetIdentityKey(base + "/b.trk"), a);
    if (!motrack::localFileIdentity(base + "/a.trk"))
        GTEST_SKIP() << "This file system answers no file ids.";
    // Another file that was renamed into its place, as atomic saves do, is another file.
    std::error_code error;
    std::filesystem::rename(motrack::toFilesystemPath(base + "/b.trk"), motrack::toFilesystemPath(base + "/a.trk"), error);
    ASSERT_FALSE(error) << error.message();
    EXPECT_NE(motrack::tabsetIdentityKey(base + "/a.trk"), a);
}

/// A small Tracker archive: two experiments, a member in a folder, one named in NFD, Finder metadata and a note.
void writeLabArchive(const QString& path)
{
    ASSERT_TRUE(QDir().mkpath(QFileInfo(path).path()));
    ASSERT_TRUE(motrack::test::writeArchive(path,
                                            {{.name = "run.trk", .bytes = PANEL},
                                             {.name = "second.trk", .bytes = PANEL},
                                             {.name = "sub/inner.trk", .bytes = PANEL},
                                             {.name = "Cafe\xCC\x81.trk", .bytes = PANEL},
                                             {.name = "__MACOSX/._run.trk", .bytes = QByteArray::fromHex("00051607")},
                                             {.name = "notes.txt", .bytes = "not a project"}}));
}

TEST(TrackerTabset, ReadsArchiveMemberPathsAsOspsResourceLoaderDoes)
{
    using Member = motrack::TabsetArchiveMember;
    EXPECT_EQ(motrack::tabsetArchiveMember("lab.trz!/run.trk"), (Member{.archive = "lab.trz", .member = "run.trk"}));
    EXPECT_EQ(motrack::tabsetArchiveMember("C:/x/Lab.TRZ!/sub/run.trk"), (Member{.archive = "C:/x/Lab.TRZ", .member = "sub/run.trk"}));
    // The first marker decides, and it must follow an archive name.
    EXPECT_EQ(motrack::tabsetArchiveMember("lab.trz!/a.trz!/run.trk"), (Member{.archive = "lab.trz", .member = "a.trz!/run.trk"}));
    for (const auto* path : {"lab.trk", "lab.zip!/run.trk", "lab!/x.trz!/run.trk", "lab.trz!/", "trz!/run.trk", "lab.trz!\\run.trk"})
        EXPECT_EQ(motrack::tabsetArchiveMember(path), std::nullopt) << path;
}

TEST(TrackerTabset, ResolvesArchiveMembersOnlyWhereTheArchiveListsThem)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = canonical(directory.path());
    writeLabArchive(base + "/set/lab.trz");
    writeLabArchive(base + "/elsewhere/lab.trz");
    writeFile(base + "/set/broken.trz", "not an archive");
    const auto archive = canonical(base + "/set/lab.trz");
    const auto other = canonical(base + "/elsewhere/lab.trz");
    using Target = motrack::TabsetTarget;
    const auto resolve = [&](const TabsetEntry& entry)
    {
        return motrack::resolveTabsetTarget(entry, base + "/set", {});
    };

    EXPECT_EQ(resolve(relativeEntry("lab.trz!/run.trk")), (Target{.file = archive, .member = "run.trk"}));
    EXPECT_EQ(resolve(relativeEntry("lab.trz!/sub/inner.trk")), (Target{.file = archive, .member = "sub/inner.trk"}));
    // Names compare in NFC, as archive members do (#308), and keep the entry's spelling.
    EXPECT_EQ(resolve(relativeEntry("lab.trz!/Caf\xC3\xA9.trk")), (Target{.file = archive, .member = "Caf\xC3\xA9.trk"}));
    EXPECT_EQ(resolve(relativeEntry("lab.trz")), (Target{.file = archive}));
    // Exact names only, and only experiments; Finder metadata is not one.
    for (const auto* missing : {"lab.trz!/RUN.trk",
                                "lab.trz!/notes.txt",
                                "lab.trz!/__MACOSX/._run.trk",
                                "lab.trz!/gone.trk",
                                "gone.trz!/run.trk",
                                "broken.trz!/run.trk"})
        EXPECT_EQ(resolve(relativeEntry(missing)), std::nullopt) << missing;
    // As ResourceLoader returns no resource for a missing zip entry, Tracker's search moves on to the absolute path.
    const auto elsewhere = TabsetEntry{.absolute = other.toStdString() + "!/second.trk", .relative = "lab.trz!/gone.trk"};
    EXPECT_EQ(resolve(elsewhere), (Target{.file = other, .member = "second.trk"}));
    EXPECT_EQ(motrack::resolveTabsetEntry(elsewhere, base + "/set", {}), other);
    // The member key adds the NFC member to the archive's identity.
    EXPECT_EQ(motrack::tabsetTargetKey(archive, "Cafe\xCC\x81.trk"), motrack::tabsetTargetKey(archive, "Caf\xC3\xA9.trk"));
    EXPECT_NE(motrack::tabsetTargetKey(archive, "run.trk"), motrack::tabsetTargetKey(archive, {}));
    EXPECT_EQ(motrack::tabsetTargetKey(archive, {}), motrack::tabsetIdentityKey(archive));
    EXPECT_EQ(motrack::trackerArchiveProjectNames(archive),
              (QSet<QString>{"run.trk", "second.trk", "sub/inner.trk", QString::fromUtf8("Caf\xC3\xA9.trk")}));
    EXPECT_EQ(motrack::trackerArchiveProjectNames(base + "/set/broken.trz"), std::nullopt);
}

TEST(TrackerTabset, FindsAMemberStoredDecomposedUnderEitherSpelling)
{
    // An archive made on macOS stores "Café.trk" decomposed. libarchive returns that name composed on Windows and
    // Linux and decomposed on macOS, so the lookup compares member identities (#308). The archive is written record
    // by record, because libarchive's writers would store the composed name here.
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = canonical(directory.path());
    ASSERT_TRUE(QDir().mkpath(base + "/set"));
    const QByteArray decomposed("Cafe\xCC\x81.trk");
    const QByteArray composed("Caf\xC3\xA9.trk");
    ASSERT_TRUE(motrack::test::writeStoredArchive(
        base + "/set/mac.trz", {{.name = decomposed.constData(), .bytes = "<object/>"}, {.name = "run.trk", .bytes = "<object/>"}}));
    const auto archive = canonical(base + "/set/mac.trz");
    EXPECT_EQ(motrack::trackerArchiveProjectNames(archive), (QSet<QString>{"run.trk", QString::fromUtf8(composed)}));
    for (const auto& spelling : {decomposed, composed})
    {
        // The entry keeps its own spelling.
        const auto target = motrack::resolveTabsetTarget(relativeEntry(("mac.trz!/" + spelling).toStdString()), base + "/set", {});
        EXPECT_EQ(target, (motrack::TabsetTarget{.file = archive, .member = QString::fromUtf8(spelling)})) << spelling.toStdString();
    }
}

TEST(TrackerTabset, ExpandsArchiveMembersOnceAndNotAfterTheirWholeArchive)
{
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    const auto base = canonical(directory.path());
    writeLabArchive(base + "/lab.trz");
    writeLabArchive(base + "/other.trz");
    writeTabset(base + "/set.trk",
                {relativeEntry("lab.trz!/second.trk"),
                 relativeEntry("lab.trz!/second.trk"),
                 relativeEntry("lab.trz!/Cafe\xCC\x81.trk"),
                 relativeEntry("lab.trz!/Caf\xC3\xA9.trk"),
                 relativeEntry("lab.trz"),
                 relativeEntry("lab.trz!/run.trk"),
                 relativeEntry("other.trz"),
                 relativeEntry("other.trz!/run.trk"),
                 relativeEntry("lab.trz!/gone.trk")});
    const auto items = motrack::expandTrackerTabset(base + "/set.trk", {});
    using enum TabsetItemStatus;
    EXPECT_EQ(statuses(items), (std::vector{Resolved, Duplicate, Resolved, Duplicate, Resolved, Duplicate, Resolved, Duplicate, Missing}));
    ASSERT_EQ(items.size(), 9U);
    EXPECT_EQ(items[0].file, canonical(base + "/lab.trz"));
    EXPECT_EQ(items[0].member, "second.trk");
    EXPECT_EQ(items[2].member, "Cafe\xCC\x81.trk");
    // The whole archive after some of its members opens the rest of them.
    EXPECT_EQ(items[4].file, canonical(base + "/lab.trz"));
    EXPECT_TRUE(items[4].member.isEmpty());
    EXPECT_TRUE(items[5].file.isEmpty());
}

} // namespace
