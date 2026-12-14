// What a file is for the projects of one window: SessionFiles, and the functions that tell it what was opened.
//
// These rules have no test that fails without them:
// - Redundant: the save paths of a group when it joins the session, which its SaveTargets know too.
// - Only if the session does not accept an input that was read: WorkspaceContext ends its protection at once.
// - Only possible with another thread or program at one exact moment: cancelling while a file is read for a check, and a
//   file that is removed between two questions about its name (existsAlone).
// How saves use the answers is tested in workspace_set_saving_test.cpp and save_question_test.cpp.

#include "session_files.hpp"

#include "filesystem_path.hpp"
#include "native_version5.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "tabset_files.hpp"
#include "tracker_archive.hpp"
#include "tracker_tabset.hpp"
#include "workspace_context.hpp"
#include "workspace_input.hpp"
#include "workspace_services.hpp"
#include "workspace_session.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QUuid>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using motrack::DestinationCheck;
using motrack::SaveOutcome;
using motrack::SessionFile;

QString fixture(const QString& name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + '/' + name;
}

QByteArray bytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

void put(const QString& path, const QByteArray& data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size())
        throw std::runtime_error("Could not write a test file.");
}

void move(const QString& from, const QString& to)
{
    if (!QFile::rename(from, to))
        throw std::runtime_error("Could not rename a test file.");
}

/// False if this drive or account cannot make the link.
bool hardLink(const QString& file, const QString& link)
{
    std::error_code error;
    std::filesystem::create_hard_link(motrack::toFilesystemPath(file), motrack::toFilesystemPath(link), error);
    return !error;
}

bool symbolicLink(const QString& file, const QString& link)
{
    std::error_code error;
    std::filesystem::create_symlink(motrack::toFilesystemPath(file), motrack::toFilesystemPath(link), error);
    return !error;
}

/// As std::filesystem wants it for a folder, which matters on Windows.
bool folderLink(const QString& folder, const QString& link)
{
    std::error_code error;
    std::filesystem::create_directory_symlink(motrack::toFilesystemPath(folder), motrack::toFilesystemPath(link), error);
    return !error;
}

template <typename Value> Value required(std::optional<Value> value)
{
    if (!value)
        throw std::runtime_error("Expected a value.");
    return *std::move(value);
}

/// The projects of one window.
class Window
{
  public:
    QUuid open(const QString& path)
    {
        auto input = motrack::prepareWorkspaceInput(path);
        return motrack::adoptWorkspaceInput(model, input).documents.front();
    }

    void close(QUuid document)
    {
        const auto source = model.sourceId(document);
        for (const auto member : model.sourceDocuments(source))
            model.hideDocument(member);
        if (!model.releaseSource(source, motrack::WorkspaceDiscard::Confirmed))
            throw std::runtime_error("Could not close a test project.");
    }

    void setMass(QUuid document, double mass)
    {
        if (!model.history(document).setPointMassValue(model.project(document), 0, mass))
            throw std::runtime_error("Could not edit a test project.");
    }

    SaveOutcome native(QUuid document, const QString& path)
    {
        const auto request = required(model.beginSave(document));
        return model.completeSave(request, path, motrack::writeWorkspaceNative(request, path));
    }

    motrack::WorkspaceSession model;
};

QString checkedFile;

class SessionFilesCheck : public testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Directory.isValid());
        ASSERT_TRUE(QFile::copy(fixture("native/baseline.trk"), path("lab.trk")));
        ASSERT_TRUE(QFile::copy(fixture("../corpus/fixtures/linked-images/multitab-images.trz"), path("group.trz")));
    }

    void TearDown() override
    {
        motrack::detail::setProtectionObserver(nullptr);
        motrack::detail::hideFileIdentities(false);
    }

    [[nodiscard]] QString path(const QString& name) const
    {
        return m_Directory.filePath(name);
    }

    static void expectFile(const Window& window, const QString& file, SessionFile expected)
    {
        EXPECT_EQ(window.model.files()->check(file), expected) << file.toStdString();
    }

  private:
    QTemporaryDir m_Directory;
};

TEST_F(SessionFilesCheck, TheOpenedFileOfEveryProjectIsAnOriginal)
{
    ASSERT_TRUE(QFile::copy(path("group.trz"), path("packed.zip")));
    {
        Window other;
        ASSERT_EQ(other.native(other.open(path("lab.trk")), path("own.motrack")), SaveOutcome::Saved);
    }
    Window window;
    (void)window.open(path("lab.trk"));
    (void)window.open(path("group.trz"));
    (void)window.open(path("packed.zip"));
    (void)window.open(path("own.motrack"));
    for (const QString name : {"lab.trk", "group.trz", "packed.zip", "own.motrack"})
    {
        expectFile(window, path(name), SessionFile::Original);
        if (hardLink(path(name), path("hard-" + name)))
            expectFile(window, path("hard-" + name), SessionFile::Original);
        if (symbolicLink(path(name), path("soft-" + name)))
            expectFile(window, path("soft-" + name), SessionFile::Original);
    }
    put(path("other.trk"), "other");
    if (symbolicLink(path("other.trk"), path("link.trk")))
        expectFile(window, path("link.trk"), SessionFile::None);
}

TEST_F(SessionFilesCheck, TheOpenedFileIsFoundThroughAFolderLinkAndAnotherSpelling)
{
    const auto composed = path(QStringLiteral("Müller.trk"));
    const auto decomposed = path(QStringLiteral("Müller.trk"));
    move(path("lab.trk"), composed);
    ASSERT_TRUE(QDir().mkdir(path("elsewhere")));
    const bool links = folderLink(path("."), path("elsewhere/folder"));
    Window window;
    (void)window.open(links ? path("elsewhere/folder/Müller.trk") : composed);
    expectFile(window, composed, SessionFile::Original);
    if (links)
        expectFile(window, path("elsewhere/folder/Müller.trk"), SessionFile::Original);
    for (const auto& spelling : {decomposed, path(QStringLiteral("MÜLLER.TRK"))})
    {
        // Only the drive knows whether this is the same file.
        if (QFileInfo::exists(spelling))
            expectFile(window, spelling, SessionFile::Original);
    }
    // Once the file is gone, nobody can ask the drive, so its place stays free for it.
    move(composed, path("away.trk"));
    for (const auto& spelling : {composed, decomposed, path(QStringLiteral("MÜLLER.TRK"))})
        expectFile(window, spelling, SessionFile::Original);
}

TEST_F(SessionFilesCheck, TheOpenedFileIsFoundAfterItWasMovedAndTheProjectSavedElsewhere)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    window.setMass(document, 42);
    ASSERT_EQ(window.native(document, path("elsewhere.motrack")), SaveOutcome::Saved);
    move(path("lab.trk"), path("renamed.trk"));
    expectFile(
        window, path("renamed.trk"), motrack::localFileStamp(path("renamed.trk")) ? SessionFile::Original : SessionFile::PossiblyOriginal);
    expectFile(window, path("lab.trk"), SessionFile::Original);
    // Another file in its place does not make the place free.
    put(path("lab.trk"), "another file");
    expectFile(window, path("lab.trk"), SessionFile::Original);
    ASSERT_TRUE(QFile::remove(path("lab.trk")));
    // It was also changed, so only its identity is left, which could belong to a new file too.
    QFile changed(path("renamed.trk"));
    ASSERT_TRUE(changed.open(QIODevice::Append) && changed.write("\n") == 1);
    changed.close();
    if (motrack::localFileStamp(path("renamed.trk")))
        expectFile(window, path("renamed.trk"), SessionFile::PossiblyOriginal);
    move(path("renamed.trk"), path("lab.trk"));
    expectFile(window, path("lab.trk"), SessionFile::Original);
    if (hardLink(path("lab.trk"), path("hard.trk")))
        expectFile(window, path("hard.trk"), SessionFile::Original);
}

TEST_F(SessionFilesCheck, ACopyOfTheOpenedFileOnlyCountsWhenItCouldBeTheLastOne)
{
    if (!motrack::localFileStamp(path("lab.trk")))
        GTEST_SKIP() << "This drive gives no complete stamp.";
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("copy.trk")));
    Window window;
    (void)window.open(path("lab.trk"));
    expectFile(window, path("copy.trk"), SessionFile::None);
    put(path("lab.trk"), "Another program wrote here.");
    expectFile(window, path("copy.trk"), SessionFile::PossiblyOriginal);
    ASSERT_TRUE(QFile::remove(path("lab.trk")));
    expectFile(window, path("copy.trk"), SessionFile::PossiblyOriginal);
}

TEST_F(SessionFilesCheck, WithoutKnownContentsEveryOtherFileCouldBeTheOriginal)
{
    Window window;
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(motrack::importTrackerDocument(path("lab.trk")), path("lab.trk"));
    (void)window.model.addDocument(session, path("lab.trk"));
    expectFile(window, path("lab.trk"), SessionFile::Original);
    move(path("lab.trk"), path("renamed.trk"));
    expectFile(window, path("renamed.trk"), SessionFile::PossiblyOriginal);
    expectFile(window, path("new.trk"), SessionFile::None);
}

TEST_F(SessionFilesCheck, AnArchiveThatAnOldNativeFileNamesIsAnOriginalToo)
{
    auto document = motrack::importTrackerDocument(fixture("image-sequence.trk"));
    ASSERT_TRUE(QFile::copy(fixture("archive.trz"), path("archive.trz")));
    document.archiveReference = "archive.trz";
    motrack::test::writeVersion5Document(path("old.motrack"), document);
    auto old = QJsonDocument::fromJson(bytes(path("old.motrack"))).object();
    old.insert("version", 4);
    old.remove("embeddedArchive");
    old.remove("archiveMember");
    put(path("old.motrack"), QJsonDocument(old).toJson());
    Window window;
    {
        const auto input = motrack::prepareWorkspaceInput(path("old.motrack"), nullptr, window.model.files());
        EXPECT_EQ(input.opening.size(), 2U);
        // Without file stamps, the bytes that were read show it.
        motrack::detail::hideFileIdentities(true);
        move(path("archive.trz"), path("renamed.trz"));
        EXPECT_EQ(window.model.files()->check(path("renamed.trz")), SessionFile::PossiblyOriginal);
        move(path("renamed.trz"), path("archive.trz"));
        motrack::detail::hideFileIdentities(false);
    }
    (void)window.open(path("old.motrack"));
    expectFile(window, path("old.motrack"), SessionFile::Original);
    expectFile(window, path("archive.trz"), SessionFile::Original);
}

TEST_F(SessionFilesCheck, AMemberThatJoinsAGroupBringsItsFile)
{
    ASSERT_TRUE(QFile::copy(path("group.trz"), path("twin.trz")));
    const auto archive = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(path("group.trz")));
    const auto member = [&](const QString& name, const QString& file)
    {
        auto document = motrack::importTrackerDocument(archive->projectPath(name));
        archive->resolveMedia(document.project, name);
        document.archivePayload = archive;
        document.archiveMember = name.toStdString();
        auto session = std::make_unique<motrack::DocumentSession>();
        session->replace(
            std::move(document), file, motrack::DocumentSourceKind::Project, motrack::sourceTarget(file, file, archive->sourceContents()));
        return session;
    };
    auto first = member("experiment.trk", path("group.trz"));
    auto group = std::make_unique<motrack::ArchiveGroupSession>();
    (void)group->promote(first);
    Window window;
    const auto opened = window.model.addGroup(group);
    expectFile(window, path("group.trz"), SessionFile::Original);
    expectFile(window, path("twin.trz"), SessionFile::None); // Not opened yet.
    auto second = member("second.trk", path("twin.trz"));
    (void)window.model.appendMember(opened.source, second);
    expectFile(window, path("twin.trz"), SessionFile::Original);
    expectFile(window, path("group.trz"), SessionFile::Original);
}

TEST_F(SessionFilesCheck, AnOpenedTabsetIsAnOriginalUntilTheSessionEnds)
{
    const auto list = [&](const QString& tabset, const QString& file)
    {
        const std::vector entries{
            motrack::test::tabsetEntry(QFileInfo(file).canonicalFilePath(), QFileInfo(path(".")).canonicalFilePath())};
        return motrack::test::writeTabsetFile(path(tabset), entries);
    };
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    ASSERT_TRUE(list("inner.trk", path("lab.trk")));
    ASSERT_TRUE(list("outer.trk", path("inner.trk")));
    motrack::WorkspaceContext context;
    QSignalSpy tabsets(&context, &motrack::WorkspaceContext::tabsetOpened);
    QSignalSpy projects(&context, &motrack::WorkspaceContext::inputOpened);
    for (int i = 1; i <= 2; ++i) // Opening it again changes nothing.
    {
        ASSERT_TRUE(context.openProject(path("outer.trk")));
        ASSERT_TRUE(tabsets.count() == i || tabsets.wait());
    }
    ASSERT_TRUE(context.openProject(path("second.trk")));
    ASSERT_TRUE(projects.count() == 1 || projects.wait());
    // No project of the tabset is open, as after closing them.
    auto& session = context.session();
    ASSERT_EQ(session.sources().size(), 1U);
    const auto check = [&](const QString& name)
    {
        return session.files()->check(path(name));
    };
    EXPECT_EQ(check("outer.trk"), SessionFile::Original);
    EXPECT_EQ(check("inner.trk"), SessionFile::Original);
    move(path("outer.trk"), path("renamed.trk"));
    EXPECT_EQ(check("renamed.trk"), motrack::localFileStamp(path("renamed.trk")) ? SessionFile::Original : SessionFile::PossiblyOriginal);
    EXPECT_EQ(check("outer.trk"), SessionFile::Original);

    auto input = motrack::prepareWorkspaceInput(path("inner.trk"), nullptr, session.files());
    EXPECT_FALSE(input.opening.empty());
    EXPECT_EQ(motrack::adoptWorkspaceTabset(session, input).size(), 1U);
    EXPECT_TRUE(input.opening.empty());
    motrack::PreparedWorkspaceInput none;
    EXPECT_THROW((void)motrack::adoptWorkspaceTabset(session, none), motrack::ProjectError);
}

TEST_F(SessionFilesCheck, EveryFileOfATabsetIsAnOriginalAtEachLevel)
{
    const auto list = [&](const QString& tabset, const QStringList& listed)
    {
        std::vector<motrack::TabsetEntry> entries;
        for (const auto& file : listed)
            entries.push_back(motrack::test::tabsetEntry(path(file), path(".")));
        return motrack::test::writeTabsetFile(path(tabset), entries);
    };
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    put(path("broken.trk"), "<?xml version=\"1.0\"?>\n<object class=\"org.opensourcephysics.cabrillo.tracker.TFrame\">\n<property");
    const std::vector archived{motrack::test::tabsetMemberEntry(
        path("group.trz"), required(motrack::trackerArchiveProjectNames(path("group.trz"))).values().front(), path("."))};
    // outer > middle > inner > deep, which are one entry each, and beside them every other kind of tabset.
    ASSERT_TRUE(list("empty.trk", {}));
    ASSERT_TRUE(motrack::test::writeTabsetFile(path("member.trk"), archived));
    ASSERT_TRUE(list("deep.trk", {"lab.trk", "outer.trk", "empty.trk", "empty.trk", "broken.trk", "member.trk"}));
    ASSERT_TRUE(list("inner.trk", {"deep.trk"}));
    ASSERT_TRUE(list("middle.trk", {"inner.trk"}));
    ASSERT_TRUE(list("outer.trk", {"middle.trk"}));
    const QStringList tabsets{"outer.trk", "middle.trk", "inner.trk", "deep.trk", "empty.trk", "broken.trk", "member.trk"};

    Window window;
    (void)window.open(path("second.trk"));
    auto input = motrack::prepareWorkspaceInput(path("outer.trk"), nullptr, window.model.files());
    EXPECT_EQ(input.tabsetFiles.size(), static_cast<std::size_t>(tabsets.size()));
    EXPECT_EQ(input.tabsetListed.size(), 2); // lab.trk and group.trz
    const auto expectOriginals = [&]
    {
        for (const auto& name : tabsets + QStringList{"lab.trk"})
            expectFile(window, path(name), SessionFile::Original);
        EXPECT_EQ(window.model.files()->check(path("group.trz")), SessionFile::Original);
    };
    expectOriginals(); // While it is opened,
    (void)motrack::adoptWorkspaceTabset(window.model, input);
    expectOriginals(); // and then, before any of its projects opens.
    move(path("middle.trk"), path("renamed.trk"));
    expectFile(
        window, path("renamed.trk"), motrack::localFileStamp(path("renamed.trk")) ? SessionFile::Original : SessionFile::PossiblyOriginal);
}

/// A tabset can be listed first as an archive, through a link. It must not take the place of the file that was listed last.
TEST_F(SessionFilesCheck, ATabsetThatWasListedBeforeHidesNoOtherFile)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    ASSERT_TRUE(motrack::test::writeTabsetFile(path("inner.trk"), std::vector{motrack::test::tabsetEntry(path("lab.trk"), path("."))}));
    if (!symbolicLink(path("inner.trk"), path("z.trz")))
        GTEST_SKIP() << "No links can be made here.";
    const std::vector entries{motrack::test::tabsetMemberEntry(path("z.trz"), "x.trk", path(".")),
                              motrack::test::tabsetEntry(path("second.trk"), path(".")),
                              motrack::test::tabsetEntry(path("inner.trk"), path("."))};
    ASSERT_TRUE(motrack::test::writeTabsetFile(path("outer.trk"), entries));
    Window window;
    auto input = motrack::prepareWorkspaceInput(path("outer.trk"), nullptr, window.model.files());
    EXPECT_EQ(input.tabsetFiles.size(), 2); // outer.trk and inner.trk
    (void)motrack::adoptWorkspaceTabset(window.model, input);
    input = {};
    for (const auto* name : {"outer.trk", "inner.trk", "second.trk", "lab.trk"})
        EXPECT_EQ(window.model.files()->check(path(name)), SessionFile::Original) << name;
}

TEST_F(SessionFilesCheck, ATabsetThatIsNestedTooDeepIsAnOriginalToo)
{
    const auto name = [&](int level)
    {
        return path(QString("level%1.trk").arg(level));
    };
    put(name(motrack::MAX_TABSET_DEPTH + 1), "not read");
    for (int level = motrack::MAX_TABSET_DEPTH; level >= 0; --level)
        ASSERT_TRUE(motrack::test::writeTabsetFile(name(level), std::vector{motrack::test::tabsetEntry(name(level + 1), path("."))}));
    Window window;
    auto input = motrack::prepareWorkspaceInput(name(0), nullptr, window.model.files());
    EXPECT_EQ(input.tabsetFiles.size(), static_cast<std::size_t>(motrack::MAX_TABSET_DEPTH) + 1);
    (void)motrack::adoptWorkspaceTabset(window.model, input);
    for (int level = 0; level <= motrack::MAX_TABSET_DEPTH; ++level)
        EXPECT_EQ(window.model.files()->check(name(level)), SessionFile::Original) << level;
    EXPECT_EQ(window.model.files()->check(name(motrack::MAX_TABSET_DEPTH + 1)), SessionFile::None);
}

TEST_F(SessionFilesCheck, ATabsetReportsEachFileBeforeItReadsIt)
{
    const auto list = [&](const QString& tabset, const QString& file)
    {
        EXPECT_TRUE(motrack::test::writeTabsetFile(path(tabset), std::vector{motrack::test::tabsetEntry(path(file), path("."))}));
    };
    list("inner.trk", "lab.trk");
    list("outer.trk", "inner.trk");
    // What is in the file when it is reported is what is read.
    const auto expand = [&](const motrack::TabsetFiles& files)
    {
        return motrack::expandTrackerTabset(path("outer.trk"), {}, nullptr, files);
    };
    const auto plain = bytes(path("lab.trk"));
    const auto tabset = bytes(path("inner.trk"));
    const auto isInner = [](const QString& file)
    {
        return QFileInfo(file).fileName() == "inner.trk";
    };
    const auto probed = expand({.reading = [&](const QString& file)
                                {
                                    if (isInner(file))
                                        put(file, plain);
                                }});
    ASSERT_EQ(probed.size(), 1U);
    EXPECT_TRUE(isInner(probed.front().file)); // A project now.
    put(path("inner.trk"), tabset);
    const auto parsed = expand({.tabset = [&](const QString&) { list("inner.trk", "missing.trk"); }});
    ASSERT_EQ(parsed.size(), 1U);
    EXPECT_EQ(parsed.front().status, motrack::TabsetItemStatus::Missing);
    // An archive is read to find the member.
    const auto member = required(motrack::trackerArchiveProjectNames(path("group.trz"))).values().front();
    ASSERT_TRUE(motrack::test::writeTabsetFile(path("outer.trk"),
                                               std::vector{motrack::test::tabsetMemberEntry(path("group.trz"), member, path("."))}));
    EXPECT_EQ(expand({}).front().status, motrack::TabsetItemStatus::Resolved);
    EXPECT_EQ(expand({.reading = [&](const QString& file) { put(file, "no archive"); }}).front().status,
              motrack::TabsetItemStatus::Missing);
}

TEST_F(SessionFilesCheck, NamesThatDifferInCaseAreOtherFilesWhereTheDriveSaysSo)
{
    if (QFile::exists(path("LAB.trk")))
        GTEST_SKIP() << "This drive ignores case.";
    Window window;
    const auto document = window.open(path("lab.trk"));
    window.setMass(document, 42);
    expectFile(window, path("Lab.trk"), SessionFile::None);
    ASSERT_EQ(window.native(document, path("own.motrack")), SaveOutcome::Saved);
    put(path("Own.motrack"), "another file");
    expectFile(window, path("Own.motrack"), SessionFile::None);
    ASSERT_TRUE(QFile::remove(path("own.motrack")));
    expectFile(window, path("Own.motrack"), SessionFile::None);
    // If both are missing, nothing shows it.
    ASSERT_TRUE(QFile::remove(path("Own.motrack")));
    expectFile(window, path("OWN.motrack"), SessionFile::SaveTarget);
}

TEST_F(SessionFilesCheck, AFileStaysAnOriginalAfterItWasClosedUntilTheSessionEnds)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    const auto document = window.open(path("group.trz"));
    for (int i = 0; i < 3; ++i)
    {
        window.close(window.open(path("second.trk")));
        EXPECT_EQ(window.model.files()->check(path("second.trk")), SessionFile::Original);
    }
    const auto open = window.open(path("second.trk"));
    expectFile(window, path("second.trk"), SessionFile::Original);
    const auto other = window.open(path("lab.trk"));
    window.setMass(other, 42);
    ASSERT_EQ(window.native(other, path("own.motrack")), SaveOutcome::Saved);
    expectFile(window, path("own.motrack"), SessionFile::SaveTarget);
    window.close(other);
    expectFile(window, path("lab.trk"), SessionFile::Original);
    // The same window with every project closed, and then one that has no file here.
    window.close(open);
    window.close(document);
    const auto next = window.open(path("group.trz"));
    EXPECT_EQ(window.model.files()->check(path("lab.trk")), SessionFile::Original);
    EXPECT_EQ(window.model.files()->check(path("second.trk")), SessionFile::Original);
    window.close(next);
    // A closed project saves to nothing.
    EXPECT_EQ(window.model.files()->check(path("own.motrack")), SessionFile::None);
    move(path("lab.trk"), path("renamed.trk"));
    EXPECT_EQ(window.model.files()->check(path("renamed.trk")),
              motrack::localFileStamp(path("renamed.trk")) ? SessionFile::Original : SessionFile::PossiblyOriginal);

    // Another session knows nothing of it.
    Window fresh;
    (void)fresh.open(path("group.trz"));
    expectFile(fresh, path("renamed.trk"), SessionFile::None);
    expectFile(fresh, path("second.trk"), SessionFile::None);
}

TEST_F(SessionFilesCheck, OpeningAClosedFileAgainKeepsOneEntry)
{
    motrack::SessionFiles files;
    const auto file = motrack::readSourceTarget(path("lab.trk"), path("lab.trk"));
    for (int i = 0; i < 3; ++i)
    {
        const auto source = QUuid::createUuid();
        files.opened(source, {file}, std::make_shared<motrack::SaveTargets>());
        files.closed(source);
        EXPECT_EQ(files.closedOriginals(), 1U);
    }
    // Other bytes in its place are another original, and both count.
    put(path("lab.trk"), "changed");
    files.openedForSession({motrack::readSourceTarget(path("lab.trk"), path("lab.trk"))});
    EXPECT_EQ(files.closedOriginals(), 2U);
    // The same for a file that is only known by name: here more is known already, so its name says nothing new.
    files.openedForSession(motrack::UnreadFile{.place = path("lab.trk")});
    EXPECT_EQ(files.closedOriginals(), 2U);
    files.openedForSession(motrack::unreadFile(path("group.trz")));
    files.openedForSession(motrack::unreadFile(path("group.trz")));
    files.openedForSession(motrack::UnreadFile{.place = path("group.trz")});
    EXPECT_EQ(files.closedOriginals(), 3U);
}

TEST_F(SessionFilesCheck, AnOriginalCanBeAddedByItsNameOrItsState)
{
    Window window;
    (void)window.open(path("lab.trk"));
    for (const QString name : {"named.trk", "known.trk", "free.trk"})
        put(path(name), name.toUtf8());
    expectFile(window, path("named.trk"), SessionFile::None);
    expectFile(window, path("known.trk"), SessionFile::None);
    window.model.addOriginal(path("named.trk"));
    const auto physical = QFileInfo(path("known.trk")).canonicalFilePath();
    window.model.addOriginal(motrack::readSourceTarget(physical, physical));
    window.model.addOriginal(physical); // More is known already.
    expectFile(window, path("named.trk"), SessionFile::Original);
    expectFile(window, path("known.trk"), SessionFile::Original);
    expectFile(window, path("free.trk"), SessionFile::None);
    move(path("known.trk"), path("moved.trk"));
    EXPECT_NE(window.model.files()->check(path("moved.trk")), SessionFile::None);
    move(path("named.trk"), path("away.trk"));
    expectFile(window, path("named.trk"), SessionFile::Original); // Its place still counts.
    expectFile(window, path("away.trk"), SessionFile::None);      // Nobody knows more than its name.
}

TEST_F(SessionFilesCheck, AFileIsAnOriginalWhileItIsOpened)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    put(path("other.trk"), "another file");
    Window window;
    const auto& files = window.model.files();
    {
        auto input = motrack::prepareWorkspaceInput(path("second.trk"), nullptr, files);
        expectFile(window, path("second.trk"), SessionFile::Original);
        if (hardLink(path("second.trk"), path("hard.trk")))
        {
            expectFile(window, path("hard.trk"), SessionFile::Original);
            ASSERT_TRUE(QFile::remove(path("hard.trk")));
        }
        expectFile(window, path("other.trk"), SessionFile::None); // Other files stay free.
    }
    expectFile(window, path("second.trk"), SessionFile::None); // It was cancelled, for example.
    put(path("broken.trk"), "broken");
    EXPECT_THROW((void)motrack::prepareWorkspaceInput(path("broken.trk"), nullptr, files), std::exception);
    expectFile(window, path("broken.trk"), SessionFile::None);

    // The project takes over when it joins the session.
    auto input = motrack::prepareWorkspaceInput(path("second.trk"), nullptr, files);
    (void)motrack::adoptWorkspaceInput(window.model, input);
    EXPECT_TRUE(input.opening.empty());
    expectFile(window, path("second.trk"), SessionFile::Original);
}

TEST_F(SessionFilesCheck, AFileThatIsBeingOpenedIsFoundAfterItWasRenamed)
{
    const auto list = [&](const QString& tabset, const std::vector<motrack::TabsetEntry>& entries)
    {
        ASSERT_TRUE(motrack::test::writeTabsetFile(path(tabset), entries));
    };
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    ASSERT_TRUE(QFile::copy(path("group.trz"), path("listed.trz")));
    list("inner.trk",
         {motrack::test::tabsetEntry(path("second.trk"), path(".")), motrack::test::tabsetEntry(path("listed.trz"), path("."))});
    list("outer.trk", {motrack::test::tabsetEntry(path("inner.trk"), path("."))});
    put(path("unrelated.trk"), "unrelated");
    const bool stamps = motrack::localFileStamp(path("lab.trk")).has_value();
    motrack::WorkspaceSession session;
    const auto& files = session.files();
    const auto moved = [&](const QString& name)
    {
        move(path(name), path("renamed"));
        const auto result = files->check(path("renamed"));
        move(path("renamed"), path(name));
        EXPECT_EQ(files->check(path("unrelated.trk")), SessionFile::None);
        return result;
    };
    const auto expected = stamps ? SessionFile::Original : SessionFile::PossiblyOriginal;
    for (const QString name : {"lab.trk", "group.trz", "outer.trk"})
    {
        auto input = motrack::prepareWorkspaceInput(path(name), nullptr, files);
        EXPECT_EQ(moved(name), expected) << name.toStdString();
        // Without file stamps, the bytes that were read still show it.
        motrack::detail::hideFileIdentities(true);
        EXPECT_EQ(moved(name), SessionFile::PossiblyOriginal) << name.toStdString();
        if (input.tabset)
            EXPECT_EQ(moved("inner.trk"), SessionFile::PossiblyOriginal);
        motrack::detail::hideFileIdentities(false);
        if (!input.tabset || !stamps)
            continue;
        for (const QString listed : {"inner.trk", "second.trk", "listed.trz"})
            EXPECT_EQ(moved(listed), expected) << listed.toStdString();
        (void)motrack::adoptWorkspaceTabset(session, input);
        for (const QString listed : {"outer.trk", "inner.trk", "second.trk", "listed.trz"}) // They have not opened yet.
            EXPECT_EQ(moved(listed), expected) << listed.toStdString();
    }
    EXPECT_EQ(moved("lab.trk"), SessionFile::None); // It was dropped.

    if (!stamps)
        GTEST_SKIP() << "This drive gives no complete stamp.";
    // Before anything was read, and after another program changed it.
    motrack::OpeningFile opening(files, path("lab.trk"));
    EXPECT_EQ(moved("lab.trk"), SessionFile::Original);
    // Reading it failed, which says nothing about other files.
    opening.read({.path = path("lab.trk"), .place = path("lab.trk"), .state = {.kind = motrack::TargetState::Kind::Unchecked}});
    EXPECT_EQ(moved("lab.trk"), SessionFile::Original);
    opening.read(motrack::readSourceTarget(path("lab.trk"), path("lab.trk")));
    move(path("lab.trk"), path("renamed.trk"));
    {
        QFile file(path("renamed.trk"));
        ASSERT_TRUE(file.open(QIODevice::Append));
        file.write("\n");
    }
    EXPECT_EQ(files->check(path("renamed.trk")), SessionFile::PossiblyOriginal);
}

TEST_F(SessionFilesCheck, AListedFileIsAnOriginalUnderItsOtherName)
{
    const auto target = path("listed.trk");
    ASSERT_TRUE(QFile::copy(path("lab.trk"), target));
    if (!motrack::localFileStamp(target) || !hardLink(target, path("hard.trk")))
        GTEST_SKIP() << "This drive has no hard links or gives no complete stamp.";
    const auto files = std::make_shared<motrack::SessionFiles>();
    const auto listed = motrack::unreadFile(path("hard.trk"));
    {
        const motrack::OpeningFile opening(files, path("hard.trk"));
        ASSERT_TRUE(QFile::remove(path("hard.trk")));
        EXPECT_EQ(files->check(target), SessionFile::Original);
    }
    EXPECT_EQ(files->check(target), SessionFile::None);
    files->openedForSession(listed);
    EXPECT_EQ(files->check(target), SessionFile::Original);
}

TEST_F(SessionFilesCheck, ACheckReadsTheDestinationOnce)
{
    motrack::SessionFiles files;
    for (int i = 0; i < 4; ++i)
    {
        const auto file = path(QString("original%1.trk").arg(i));
        put(file, QByteArray(100, static_cast<char>('a' + i)));
        files.openedForSession(std::vector{motrack::readSourceTarget(file, QFileInfo(file).canonicalFilePath())});
    }
    files.opened(
        QUuid::createUuid(), {motrack::readSourceTarget(path("lab.trk"), path("lab.trk"))}, std::make_shared<motrack::SaveTargets>());
    put(path("target.trk"), QByteArray(100, 'z'));
    put(path("copy.trk"), bytes(path("lab.trk")));
    static int reads = 0;
    const auto count = [&](const QString& name)
    {
        reads = 0;
        checkedFile = name;
        motrack::detail::setProtectionObserver(
            [](motrack::detail::ProtectionStep step, const QString& file)
            { reads += step == motrack::detail::ProtectionStep::Reading && QFileInfo(file).fileName() == checkedFile ? 1 : 0; });
        const auto result = files.check(path(name));
        motrack::detail::setProtectionObserver(nullptr);
        return std::pair(result, reads);
    };
    EXPECT_EQ(count("target.trk"), std::pair(SessionFile::None, 1));
    EXPECT_EQ(count("copy.trk"), std::pair(SessionFile::None, 1));
    // The first one settles it, so the others are not compared.
    EXPECT_EQ(count("original0.trk"), std::pair(SessionFile::Original, 0));
}

TEST_F(SessionFilesCheck, OpeningAFileWaitsForItsReplacement)
{
    const auto files = std::make_shared<motrack::SessionFiles>();
    auto replacing = files->replacing();
    std::atomic_bool begun{false};
    auto opening = std::async(std::launch::async,
                              [&]
                              {
                                  begun = true;
                                  return std::make_unique<const motrack::OpeningFile>(files, path("lab.trk"));
                              });
    while (!begun)
        std::this_thread::yield();
    EXPECT_EQ(opening.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    EXPECT_EQ(files->check(path("lab.trk")), SessionFile::None);
    replacing.unlock();
    const auto opened = opening.get();
    EXPECT_EQ(files->check(path("lab.trk")), SessionFile::Original);
}

TEST_F(SessionFilesCheck, TheContextProtectsAFileOnlyWhileItOpensIt)
{
    motrack::WorkspaceContext context;
    const auto& files = context.session().files();
    put(path("broken.trk"), "broken");
    // It has ended already when the window hears of it.
    std::vector<motrack::SessionFile> heard;
    QObject::connect(
        &context, &motrack::WorkspaceContext::inputFailed, &context, [&] { heard.push_back(files->check(path("broken.trk"))); });
    QObject::connect(
        &context, &motrack::WorkspaceContext::inputCancelled, &context, [&] { heard.push_back(files->check(path("lab.trk"))); });
    QSignalSpy failed(&context, &motrack::WorkspaceContext::inputFailed);
    ASSERT_TRUE(context.openProject(path("broken.trk")));
    ASSERT_TRUE(failed.count() == 1 || failed.wait());
    QSignalSpy cancelled(&context, &motrack::WorkspaceContext::inputCancelled);
    const auto request = required(context.openProject(path("lab.trk")));
    while (files->check(path("lab.trk")) != SessionFile::Original)
        std::this_thread::yield();
    context.services()->analysisPool().waitForDone(); // So cancelling comes after it was read completely.
    ASSERT_TRUE(context.cancelOpen(request));
    ASSERT_TRUE(cancelled.count() == 1 || cancelled.wait());
    EXPECT_EQ(heard, (std::vector{SessionFile::None, SessionFile::None}));
}

TEST_F(SessionFilesCheck, WithoutFileIdentitiesACopyCouldBeTheOriginal)
{
    Window window;
    (void)window.open(path("lab.trk"));
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("copy.trk")));
    put(path("another.trk"), "another file");
    motrack::detail::hideFileIdentities(true);
    expectFile(window, path("lab.trk"), SessionFile::Original);
    expectFile(window, path("copy.trk"), SessionFile::PossiblyOriginal);
    expectFile(window, path("another.trk"), SessionFile::None);
}

TEST_F(SessionFilesCheck, TheFilesThatProjectsSaveToAreKnown)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    (void)window.open(path("lab.trk"));
    const auto other = window.open(path("second.trk"));
    window.setMass(other, 1);
    ASSERT_EQ(window.native(other, path("first.motrack")), SaveOutcome::Saved);
    ASSERT_EQ(window.native(other, path("own.motrack")), SaveOutcome::Saved);
    expectFile(window, path("first.motrack"), SessionFile::SaveTarget); // Also the one before.
    expectFile(window, path("own.motrack"), SessionFile::SaveTarget);
    if (hardLink(path("own.motrack"), path("hard.motrack")))
        expectFile(window, path("hard.motrack"), SessionFile::SaveTarget);

    // A save that has written its file, but has not been completed.
    window.setMass(other, 2);
    const auto request = required(window.model.beginSave(other));
    const auto result = motrack::writeWorkspaceNative(request, path("late.motrack"));
    ASSERT_TRUE(result.saved);
    expectFile(window, path("late.motrack"), SessionFile::SaveTarget);
    EXPECT_EQ(window.model.completeSave(request, path("late.motrack"), result), SaveOutcome::Saved);
    // And one whose file is gone, under another spelling of its name.
    ASSERT_TRUE(QFile::remove(path("late.motrack")));
    expectFile(window, path("LATE.motrack"), SessionFile::SaveTarget);
    window.close(other); // A closed project saves to nothing.
    for (const QString name : {"first.motrack", "own.motrack", "late.motrack"})
        expectFile(window, path(name), SessionFile::None);
}

/// As for a set: the window of the first project does not know its new file yet.
TEST_F(SessionFilesCheck, TheFileOfAnUnfinishedSaveIsNotReplacedByAnotherProject)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    const auto one = window.open(path("lab.trk"));
    const auto other = window.open(path("second.trk"));
    window.setMass(one, 41);
    window.setMass(other, 42);
    ASSERT_TRUE(window.model.isModified(window.model.sourceId(other)));
    const auto chosen = path("new.motrack");
    const auto first = required(window.model.beginSave(one));
    auto second = required(window.model.beginSave(other));
    second.nameChosen = true;
    const auto written = motrack::writeWorkspaceNative(first, chosen);
    ASSERT_TRUE(written.saved);
    const auto user = window.model.files()->otherUser(chosen, window.model.sourceId(other));
    ASSERT_TRUE(user);
    EXPECT_EQ(user->source, window.model.sourceId(one));
    const auto content = bytes(chosen);
    EXPECT_THROW(std::ignore = motrack::writeWorkspaceNative(second, chosen), motrack::SaveDestinationError);
    EXPECT_EQ(bytes(chosen), content);
    EXPECT_EQ(window.model.completeSave(second, chosen, {}), SaveOutcome::Failed);
    EXPECT_EQ(window.model.completeSave(first, chosen, written), SaveOutcome::Saved);
    EXPECT_TRUE(window.model.isModified(window.model.sourceId(other)));
    EXPECT_EQ(window.native(one, chosen), SaveOutcome::Saved); // Its own file.
}

// This goes with the paired saves (#470).
TEST_F(SessionFilesCheck, BothFilesOfAPairAreKnown)
{
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(motrack::importTrackerDocument(path("lab.trk")), path("lab.trk"));
    const auto checkpoint = session->saveCheckpoint();
    const auto pair = motrack::writePairedDocuments(path("pair.trk"), session->document, path("lab.trk")); // Without SaveTargets.
    ASSERT_EQ(session->completePairedSave(checkpoint, pair), SaveOutcome::Saved);
    Window window;
    const auto document = window.model.addDocument(session, path("lab.trk")).documents.front();
    expectFile(window, path("pair.trk"), SessionFile::SaveTarget);
    expectFile(window, path("pair.motrack"), SessionFile::SaveTarget);
    window.setMass(document, 1);
    const auto request = required(window.model.beginSave(document));
    const auto late = motrack::writeWorkspacePair(request, path("late.trk"));
    ASSERT_EQ(late.status, motrack::PairedSaveStatus::Saved);
    expectFile(window, path("late.trk"), SessionFile::SaveTarget); // Not completed yet.
    EXPECT_EQ(window.model.completePairedSave(request, late), SaveOutcome::Saved);
}

TEST_F(SessionFilesCheck, AProjectThatWasSavedBeforeItJoinedTheSessionKeepsItsFile)
{
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(motrack::importTrackerDocument(path("lab.trk")), path("lab.trk"));
    const auto checkpoint = session->saveCheckpoint();
    const auto saved = motrack::writeNativeDocument(path("own.motrack"), session->document); // Without SaveTargets.
    ASSERT_EQ(session->completeSave(checkpoint, path("own.motrack"), saved), SaveOutcome::Saved);
    Window window;
    (void)window.model.addDocument(session, path("lab.trk"));
    expectFile(window, path("own.motrack"), SessionFile::SaveTarget);

    motrack::SessionFiles files;
    const auto source = QUuid::createUuid();
    files.opened(source, {}, std::make_shared<motrack::SaveTargets>());
    EXPECT_EQ(files.check(path("new.motrack")), SessionFile::None);
    files.savesTo(source, {path("new.motrack")});
    EXPECT_EQ(files.check(path("new.motrack")), SessionFile::SaveTarget);
    files.closed(source);
    EXPECT_EQ(files.check(path("new.motrack")), SessionFile::None);
}

TEST_F(SessionFilesCheck, WhatCannotBeReadOrResolvedCouldBeAnOriginal)
{
    Window window;
    (void)window.open(path("lab.trk"));
    ASSERT_TRUE(QDir().mkdir(path("folder.trk")));
    expectFile(window, path("folder.trk"), SessionFile::PossiblyOriginal);
    if (symbolicLink(path("loop.trk"), path("loop.trk")))
        EXPECT_EQ(motrack::SessionFiles{}.check(path("loop.trk")), SessionFile::PossiblyOriginal);
}

TEST_F(SessionFilesCheck, TheIdentityOfADeletedFileCanBelongToANewOne)
{
    const auto file = path("lab.trk");
    const auto stamp = motrack::localFileStamp(file);
    if (!stamp)
        GTEST_SKIP() << "This drive gives no complete stamp.";
    const auto contents = motrack::readFileContents(file);
    const motrack::ProtectedOriginal other{
        .physicalPath = path("gone.trk"), .contents = motrack::FileContents{.size = 1, .sha256 = "x"}, .identity = stamp->identity};
    const motrack::ProtectedOriginal same{.physicalPath = path("gone.trk"), .contents = contents, .identity = stamp->identity};
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&other, 1}), DestinationCheck::Unknown);
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&same, 1}), DestinationCheck::Protected);
    const std::atomic_bool cancelled{true};
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&other, 1}, &cancelled), DestinationCheck::Unknown);
}

} // namespace
