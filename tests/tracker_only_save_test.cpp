// Writing only the Tracker file of a project (#469): writeWorkspaceTracker and SessionFiles.
//
// Each rule was turned off once to see that a test fails. These were not noticed:
// - Redundant: the three ways in which SaveTargets::forget finds a file (each test file matches in all of them), and the
//   save paths of a group when it joins the session, which its SaveTargets know too.
// - Only if the session does not accept an input that was read: WorkspaceContext ends its protection at once.
// - Only about time: syncLocalFile before the last comparison, and the comparison before the replacement permit.
// - Only possible with another thread or program at one exact moment: cancelling while a file is read for a check, a file
//   that is removed between two questions about its name (existsAlone), and a
//   file that another program puts in place between the replacement and its stamp.
// - The same for releasing SessionFiles::replacing between StandardSaved and the record of the write.
// - Only on drives that ignore case: what the session wrote, under another spelling of its name.

#include "filesystem_path.hpp"
#include "native_version5.hpp"
#include "protected_originals.hpp"
#include "session_files.hpp"
#include "tabset_files.hpp"
#include "tracker_archive.hpp"
#include "tracker_tabset.hpp"
#include "workspace_context.hpp"
#include "workspace_input.hpp"
#include "workspace_services.hpp"
#include "workspace_session.hpp"

#include <QDateTime>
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
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef Q_OS_WIN
#include <csignal>

#include <sys/resource.h>
#endif

namespace motrack
{
// For GoogleTest's messages.
static std::ostream& operator<<(std::ostream& out, TrackerSaveStatus status)
{
    return out << "TrackerSaveStatus(" << static_cast<int>(status) << ')';
}
} // namespace motrack

namespace
{

using motrack::DestinationCheck;
using motrack::PairedSaveProgress;
using motrack::PairedSaveStatus;
using motrack::SaveOutcome;
using motrack::TargetChange;
using motrack::TrackerSaveOptions;
using motrack::TrackerSaveResult;
using Status = motrack::TrackerSaveStatus;

const TrackerSaveOptions CHOSEN{.consent = {}, .nameChosen = true};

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

/// The projects of one window. Every write goes through the functions that the window uses.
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

    [[nodiscard]] motrack::WorkspaceTrackerRequest begin(QUuid document, TrackerSaveOptions options = {})
    {
        return required(model.beginTrackerSave(document, std::move(options)));
    }

    TrackerSaveResult
    write(QUuid document, const QString& path, TrackerSaveOptions options = {}, const motrack::PairedSaveObserver& observer = {})
    {
        const auto request = begin(document, std::move(options));
        auto result = motrack::writeWorkspaceTracker(request, path, observer);
        if (!model.completeTrackerSave(request))
            throw std::runtime_error("Expected a pending write.");
        return result;
    }

    SaveOutcome pair(QUuid document, const QString& path, const motrack::PairedSaveObserver& observer = {})
    {
        const auto request = required(model.beginSave(document));
        return model.completePairedSave(request, motrack::writeWorkspacePair(request, path, observer));
    }

    SaveOutcome native(QUuid document, const QString& path)
    {
        const auto request = required(model.beginSave(document));
        return model.completeSave(request, path, motrack::writeWorkspaceNative(request, path));
    }

    motrack::WorkspaceSession model;
};

/// Everything that a write must leave alone.
struct SessionState
{
    bool modified;
    bool paired;
    bool canRevert;
    bool canUndo;
    QString native;
    QString standard;
    QString recovery;

    static SessionState of(const motrack::WorkspaceSession& model, QUuid document)
    {
        const auto source = model.sourceId(document);
        return {.modified = model.isModified(source),
                .paired = model.requiresPairedSave(source),
                .canRevert = model.canRestoreSavedDocument(document),
                .canUndo = const_cast<motrack::WorkspaceSession&>(model).history(document).canUndo(),
                .native = model.nativeSavePath(source),
                .standard = model.standardSavePath(source),
                .recovery = model.recoveryPath(source)};
    }
    bool operator==(const SessionState&) const = default;
};

std::function<void()> atCheck;
QString checkedFile;

class TrackerOnlySave : public testing::Test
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
        atCheck = nullptr;
        // A failed test could leave it read-only.
        QFile::setPermissions(m_Directory.path(), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    }

    [[nodiscard]] QString path(const QString& name) const
    {
        return m_Directory.filePath(name);
    }

    [[nodiscard]] QStringList files() const
    {
        return QDir(m_Directory.path()).entryList(QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
    }

    /// Runs `change` once, at a check of `target` for protected originals. The first one is before any work, the second
    /// one with the destination locked, and the third one, the default, the last step before the replacement.
    static void at(const QString& target, std::function<void()> change, int check = 3)
    {
        checkedFile = QFileInfo(target).fileName();
        atCheck = [check, change = std::move(change), count = 0]() mutable
        {
            if (++count == check)
                change();
        };
        motrack::detail::setProtectionObserver(
            [](motrack::detail::ProtectionStep step, const QString& file)
            {
                if (step == motrack::detail::ProtectionStep::Checking && QFileInfo(file).fileName() == checkedFile)
                    atCheck();
            });
    }

    /// Refuses, says why, and leaves every file as it is.
    void expectRefused(Window& window, QUuid document, const QString& target, Status status, const TrackerSaveOptions& options = CHOSEN)
    {
        const auto before = files();
        const auto content = bytes(target);
        const auto state = SessionState::of(window.model, document);
        const auto result = window.write(document, target, options);
        EXPECT_EQ(result.status, status) << target.toStdString() << ": " << result.diagnostic.toStdString();
        EXPECT_FALSE(result.diagnostic.isEmpty());
        EXPECT_TRUE(result.nativeBeside.isEmpty());
        EXPECT_EQ(files(), before);
        EXPECT_EQ(bytes(target), content);
        EXPECT_TRUE(SessionState::of(window.model, document) == state);
    }

  private:
    QTemporaryDir m_Directory;
};

void expectConflict(const TrackerSaveResult& result, TargetChange change)
{
    EXPECT_EQ(result.status, Status::Conflict) << result.diagnostic.toStdString();
    ASSERT_EQ(result.conflicts.size(), 1U);
    EXPECT_EQ(result.conflicts.front().change, change);
    EXPECT_EQ(result.conflicts.front().target, motrack::model::SaveTarget::Tracker);
    EXPECT_EQ(result.conflicts.front().path, result.path);
}

TEST_F(TrackerOnlySave, WritesTheBytesOfThePairAndNoOtherFile)
{
    ASSERT_TRUE(QDir(path(".")).mkdir("images"));
    const auto linked = fixture("../corpus/fixtures/linked-images/");
    for (const auto& name : QDir(linked + "images").entryList(QDir::Files))
        ASSERT_TRUE(QFile::copy(linked + "images/" + name, path("images/" + name)));
    ASSERT_TRUE(QFile::copy(linked + "linked-images.trk", path("linked.trk")));
    for (const QString source : {"linked.trk", "group.trz"})
    {
        SCOPED_TRACE(source.toStdString());
        const auto suffix = QFileInfo(source).suffix();
        Window window;
        const auto document = window.open(path(source));
        window.setMass(document, 42);
        const auto state = SessionState::of(window.model, document);
        const auto before = files();
        std::vector<PairedSaveProgress> progress;
        const auto target = path("only." + suffix);
        const auto result = window.write(document, target, {}, [&](auto step) { progress.push_back(step); });
        ASSERT_EQ(result.status, Status::Saved) << result.diagnostic.toStdString();
        EXPECT_EQ(QFileInfo(result.path), QFileInfo(target));
        EXPECT_TRUE(result.diagnostic.isEmpty());
        EXPECT_TRUE(result.nativeBeside.isEmpty());
        EXPECT_EQ(progress, (std::vector{PairedSaveProgress::StandardPrepared, PairedSaveProgress::StandardSaved}));
        auto expected = before;
        expected.append("only." + suffix);
        expected.sort();
        EXPECT_EQ(files(), expected);
        EXPECT_TRUE(SessionState::of(window.model, document) == state);
        ASSERT_EQ(window.pair(document, path("pair." + suffix)), SaveOutcome::Saved);
        EXPECT_FALSE(bytes(target).isEmpty());
        EXPECT_EQ(bytes(target), bytes(path("pair." + suffix)));
        EXPECT_NE(bytes(target), bytes(path(source)));
        ASSERT_TRUE(QFile::remove(target));
    }
}

TEST_F(TrackerOnlySave, LeavesThePairOfTheProjectAndItsUnsavedChangesAlone)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto mass = window.model.legacyView(document)->pointMasses.front().mass;
    ASSERT_NE(mass, 42);
    ASSERT_EQ(window.pair(document, path("pair.trk")), SaveOutcome::Saved);
    EXPECT_FALSE(window.model.isModified(window.model.sourceId(document)));
    window.setMass(document, 42);
    const auto state = SessionState::of(window.model, document);
    EXPECT_TRUE(state.modified);
    EXPECT_TRUE(state.paired);
    EXPECT_TRUE(state.canRevert);
    ASSERT_EQ(window.write(document, path("copy.trk")).status, Status::Saved);
    EXPECT_TRUE(SessionState::of(window.model, document) == state);
    // Revert gives back the pair, and not the copy.
    window.model.hideDocument(document);
    ASSERT_TRUE(window.model.restoreSavedDocument(document));
    EXPECT_DOUBLE_EQ(window.model.legacyView(document)->pointMasses.front().mass, mass);
}

TEST_F(TrackerOnlySave, RefusesTheOpenedFileOfEveryProject)
{
    ASSERT_TRUE(QFile::copy(path("group.trz"), path("packed.zip")));
    {
        Window other;
        ASSERT_EQ(other.native(other.open(path("lab.trk")), path("own.motrack")), SaveOutcome::Saved);
    }
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto group = window.open(path("group.trz"));
    (void)window.open(path("packed.zip"));
    (void)window.open(path("own.motrack"));
    for (const QString name : {"lab.trk", "group.trz", "packed.zip", "own.motrack"})
    {
        expectRefused(window, document, path(name), Status::Original);
        expectRefused(window, group, path(name), Status::Original, {});
        for (const QString suffix : {".trk", ".trz"})
        {
            if (hardLink(path(name), path("hard-" + name + suffix)))
                expectRefused(window, suffix == ".trk" ? document : group, path("hard-" + name + suffix), Status::Original);
            if (symbolicLink(path(name), path("soft-" + name + suffix)))
                expectRefused(window, suffix == ".trk" ? document : group, path("soft-" + name + suffix), Status::Original);
        }
    }
    // A link to another file is still no target, as for a pair.
    put(path("other.trk"), "other");
    if (symbolicLink(path("other.trk"), path("link.trk")))
        expectRefused(window, document, path("link.trk"), Status::Failed);
}

TEST_F(TrackerOnlySave, RefusesTheOpenedFileThroughAFolderLinkAndAnotherSpelling)
{
    const auto composed = path(QStringLiteral("Müller.trk"));
    const auto decomposed = path(QStringLiteral("Müller.trk"));
    move(path("lab.trk"), composed);
    ASSERT_TRUE(QDir().mkdir(path("elsewhere")));
    const bool links = folderLink(path("."), path("elsewhere/folder"));
    Window window;
    const auto document = window.open(links ? path("elsewhere/folder/Müller.trk") : composed);
    expectRefused(window, document, composed, Status::Original);
    if (links)
        expectRefused(window, document, path("elsewhere/folder/Müller.trk"), Status::Original);
    for (const auto& spelling : {decomposed, path(QStringLiteral("MÜLLER.TRK"))})
    {
        // Only the drive knows whether this is the same file.
        if (QFileInfo::exists(spelling))
            expectRefused(window, document, spelling, Status::Original);
    }
    // Once the file is gone, nobody can ask the drive, so its place stays free for it.
    move(composed, path("away.trk"));
    for (const auto& spelling : {composed, decomposed, path(QStringLiteral("MÜLLER.TRK"))})
        expectRefused(window, document, spelling, Status::Original);
}

TEST_F(TrackerOnlySave, RefusesTheOpenedFileAfterItWasMovedAndTheProjectSavedElsewhere)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    window.setMass(document, 42);
    ASSERT_EQ(window.native(document, path("elsewhere.motrack")), SaveOutcome::Saved);
    move(path("lab.trk"), path("renamed.trk"));
    expectRefused(
        window, document, path("renamed.trk"), motrack::localFileStamp(path("renamed.trk")) ? Status::Original : Status::PossiblyOriginal);
    expectRefused(window, document, path("lab.trk"), Status::Original);
    // Another file in its place does not make the place free.
    put(path("lab.trk"), "another file");
    expectRefused(window, document, path("lab.trk"), Status::Original);
    ASSERT_TRUE(QFile::remove(path("lab.trk")));
    // It was also changed, so only its identity is left, which could belong to a new file too.
    QFile changed(path("renamed.trk"));
    ASSERT_TRUE(changed.open(QIODevice::Append) && changed.write("\n") == 1);
    changed.close();
    if (motrack::localFileStamp(path("renamed.trk")))
        expectRefused(window, document, path("renamed.trk"), Status::PossiblyOriginal);
    move(path("renamed.trk"), path("lab.trk"));
    expectRefused(window, document, path("lab.trk"), Status::Original);
    if (hardLink(path("lab.trk"), path("hard.trk")))
        expectRefused(window, document, path("hard.trk"), Status::Original);
}

TEST_F(TrackerOnlySave, ACopyOfTheOpenedFileIsOnlyRefusedWhenItCouldBeTheLastOne)
{
    if (!motrack::localFileStamp(path("lab.trk")))
        GTEST_SKIP() << "This drive gives no complete stamp.";
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("copy.trk")));
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    const auto document = window.open(path("lab.trk"));
    EXPECT_EQ(window.write(document, path("copy.trk"), CHOSEN).status, Status::Saved);
    put(path("lab.trk"), "Another program wrote here.");
    expectRefused(window, document, path("second.trk"), Status::PossiblyOriginal);
    ASSERT_TRUE(QFile::remove(path("lab.trk")));
    expectRefused(window, document, path("second.trk"), Status::PossiblyOriginal);
}

TEST_F(TrackerOnlySave, WithoutKnownContentsEveryOtherFileCouldBeTheOriginal)
{
    Window window;
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(motrack::importTrackerDocument(path("lab.trk")), path("lab.trk"));
    const auto document = window.model.addDocument(session, path("lab.trk")).documents.front();
    expectRefused(window, document, path("lab.trk"), Status::Original);
    move(path("lab.trk"), path("renamed.trk"));
    expectRefused(window, document, path("renamed.trk"), Status::PossiblyOriginal);
    EXPECT_EQ(window.write(document, path("new.trk")).status, Status::Saved);
}

TEST_F(TrackerOnlySave, AnArchiveThatAnOldNativeFileNamesIsAnOriginalToo)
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
        EXPECT_EQ(window.model.files()->check(path("renamed.trz")), motrack::SessionFile::PossiblyOriginal);
        move(path("renamed.trz"), path("archive.trz"));
        motrack::detail::hideFileIdentities(false);
    }
    const auto opened = window.open(path("old.motrack"));
    expectRefused(window, opened, path("old.motrack"), Status::Original);
    expectRefused(window, opened, path("archive.trz"), Status::Original);
}

TEST_F(TrackerOnlySave, AMemberThatJoinsAGroupBringsItsFile)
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
    const auto document = opened.documents.front();
    expectRefused(window, document, path("group.trz"), Status::Original);
    expectRefused(window, document, path("twin.trz"), Status::Conflict, {}); // Not opened yet, but nobody was asked.
    auto second = member("second.trk", path("twin.trz"));
    (void)window.model.appendMember(opened.source, second);
    expectRefused(window, document, path("twin.trz"), Status::Original);
    expectRefused(window, document, path("group.trz"), Status::Original);
}

TEST_F(TrackerOnlySave, RemembersWhatItWroteForAllProjectsOfTheSession)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto other = window.open(path("second.trk"));
    const auto target = path("export.trk");
    window.setMass(document, 1);
    ASSERT_EQ(window.write(document, target).status, Status::Saved);
    window.setMass(other, 2);
    window.close(document);
    ASSERT_EQ(window.write(other, target).status, Status::Saved); // Without a question.
    const auto saved = bytes(target);

    // Another program or window changed it: the question of #255, also if the file dialog was used.
    put(target, saved + '\n');
    window.setMass(other, 3);
    expectRefused(window, other, target, Status::Conflict);
    const auto refused = window.write(other, target);
    expectConflict(refused, TargetChange::Changed);
    EXPECT_EQ(refused.conflicts.front().found, motrack::readTargetState(target));
    put(target, saved + "\n\n");
    expectRefused(window, other, target, Status::Conflict, {.consent = refused.conflicts}); // Not what the user agreed to.
    put(target, saved + '\n');
    EXPECT_EQ(window.write(other, target, {.consent = refused.conflicts}).status, Status::Saved);
    EXPECT_EQ(window.write(other, target).status, Status::Saved);

    ASSERT_TRUE(QFile::remove(target));
    const auto deleted = window.write(other, target);
    expectConflict(deleted, TargetChange::Deleted);
    EXPECT_FALSE(QFileInfo::exists(target));
    EXPECT_EQ(window.write(other, target, CHOSEN).status, Status::Saved); // Nothing can be lost.

    // The memory ends with the session.
    Window next;
    expectRefused(next, next.open(path("lab.trk")), target, Status::Conflict, {});
}

TEST_F(TrackerOnlySave, AFileThatNobodyAskedAboutIsAConflict)
{
    const auto target = path("theirs.trk");
    put(target, "Somebody's work.");
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto refused = window.write(document, target);
    expectConflict(refused, TargetChange::Changed);
    EXPECT_EQ(bytes(target), "Somebody's work.");
    EXPECT_EQ(window.write(document, target, {.consent = refused.conflicts}).status, Status::Saved);

    put(path("chosen.trk"), "Somebody's work.");
    EXPECT_EQ(window.write(document, path("chosen.trk"), CHOSEN).status, Status::Saved);
    // Nobody can say anything about what cannot be read.
    ASSERT_TRUE(QDir().mkdir(path("folder.trk")));
    expectRefused(window, document, path("folder.trk"), Status::PossiblyOriginal);
}

TEST_F(TrackerOnlySave, AnArchiveWithoutEditsCanBeWrittenAgain)
{
    const auto target = path("export.trz");
    {
        // An archive that MoTrack wrote, so that the next copies have the same bytes.
        Window earlier;
        ASSERT_EQ(earlier.write(earlier.open(path("group.trz")), target).status, Status::Saved);
        ASSERT_TRUE(QFile::remove(path("group.trz")));
        move(target, path("group.trz"));
    }
    Window window;
    const auto group = window.open(path("group.trz"));
    ASSERT_EQ(window.write(group, target).status, Status::Saved);
    EXPECT_EQ(bytes(target), bytes(path("group.trz")));
    if (!motrack::localFileStamp(target))
        GTEST_SKIP() << "This drive gives no complete stamp.";
    EXPECT_EQ(window.write(group, target).status, Status::Saved);
    move(path("group.trz"), path("away.trz"));
    EXPECT_EQ(window.write(group, target).status, Status::Saved);
    // The opened file in its place is not the file that was written there.
    ASSERT_TRUE(QFile::remove(target));
    move(path("away.trz"), target);
    expectRefused(window, group, target, Status::Original);
}

TEST_F(TrackerOnlySave, AWrittenFileThatIsOpenedIsAnOriginalFromThenOn)
{
    const auto target = path("export.trk");
    Window window;
    const auto document = window.open(path("lab.trk"));
    ASSERT_EQ(window.write(document, target).status, Status::Saved);
    ASSERT_EQ(window.write(document, target).status, Status::Saved);
    const auto opened = window.open(target);
    expectRefused(window, document, target, Status::Original);
    expectRefused(window, opened, target, Status::Original);
    window.close(opened);
    expectRefused(window, document, target, Status::Original); // Also after it was closed.

    // Opened through a second name, which is gone again. That the session wrote it does not count any more.
    const auto other = path("other.trk");
    ASSERT_EQ(window.write(document, other).status, Status::Saved);
    if (!motrack::localFileStamp(other) || !hardLink(other, path("hard.trk")))
        GTEST_SKIP() << "This drive has no hard links or gives no complete stamp.";
    window.close(window.open(path("hard.trk")));
    ASSERT_TRUE(QFile::remove(path("hard.trk")));
    expectRefused(window, document, other, Status::Original);
}

TEST_F(TrackerOnlySave, AProjectThatIsOpenedDuringTheWriteIsNotReplaced)
{
    for (const bool last : {false, true})
    {
        SCOPED_TRACE(last);
        const auto target = path(last ? "last.trk" : "first.trk");
        ASSERT_TRUE(QFile::copy(path("lab.trk"), target));
        const auto content = bytes(target);
        const auto before = files();
        Window window;
        const auto document = window.open(path("lab.trk"));
        window.setMass(document, 42);
        if (last)
            at(target, [&] { (void)window.open(target); });
        const auto result = window.write(document,
                                         target,
                                         CHOSEN,
                                         [&](auto)
                                         {
                                             if (!last)
                                                 (void)window.open(target);
                                         });
        motrack::detail::setProtectionObserver(nullptr);
        EXPECT_EQ(result.status, Status::Original);
        EXPECT_EQ(window.model.sources().size(), 2U);
        EXPECT_EQ(bytes(target), content);
        EXPECT_EQ(files(), before);
    }
}

TEST_F(TrackerOnlySave, AnOpenedTabsetIsAnOriginalUntilTheSessionEnds)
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
    const auto refuses = [&](const QString& name)
    {
        const auto content = bytes(path(name));
        const auto request = required(session.beginTrackerSave(session.tabs().front(), CHOSEN));
        const auto result = motrack::writeWorkspaceTracker(request, path(name));
        EXPECT_TRUE(session.completeTrackerSave(request));
        EXPECT_EQ(bytes(path(name)), content);
        return result.status;
    };
    EXPECT_EQ(refuses("outer.trk"), Status::Original);
    EXPECT_EQ(refuses("inner.trk"), Status::Original);
    move(path("outer.trk"), path("renamed.trk"));
    EXPECT_EQ(refuses("renamed.trk"), motrack::localFileStamp(path("renamed.trk")) ? Status::Original : Status::PossiblyOriginal);
    EXPECT_EQ(refuses("outer.trk"), Status::Original);

    auto input = motrack::prepareWorkspaceInput(path("inner.trk"), nullptr, session.files());
    EXPECT_FALSE(input.opening.empty());
    EXPECT_EQ(motrack::adoptWorkspaceTabset(session, input).size(), 1U);
    EXPECT_TRUE(input.opening.empty());
    motrack::PreparedWorkspaceInput none;
    EXPECT_THROW((void)motrack::adoptWorkspaceTabset(session, none), motrack::ProjectError);
}

TEST_F(TrackerOnlySave, EveryFileOfATabsetIsAnOriginalAtEachLevel)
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
    const auto document = window.open(path("second.trk"));
    auto input = motrack::prepareWorkspaceInput(path("outer.trk"), nullptr, window.model.files());
    EXPECT_EQ(input.tabsetFiles.size(), static_cast<std::size_t>(tabsets.size()));
    EXPECT_EQ(input.tabsetListed.size(), 2); // lab.trk and group.trz
    const auto expectOriginals = [&]
    {
        for (const auto& name : tabsets + QStringList{"lab.trk"})
            expectRefused(window, document, path(name), Status::Original);
        EXPECT_EQ(window.model.files()->check(path("group.trz")), motrack::SessionFile::Original);
    };
    expectOriginals(); // While it is opened,
    (void)motrack::adoptWorkspaceTabset(window.model, input);
    expectOriginals(); // and then, before any of its projects opens.
    move(path("middle.trk"), path("renamed.trk"));
    expectRefused(
        window, document, path("renamed.trk"), motrack::localFileStamp(path("renamed.trk")) ? Status::Original : Status::PossiblyOriginal);
}

/// A tabset can be listed first as an archive, through a link. It must not take the place of the file that was listed last.
TEST_F(TrackerOnlySave, ATabsetThatWasListedBeforeHidesNoOtherFile)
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
        EXPECT_EQ(window.model.files()->check(path(name)), motrack::SessionFile::Original) << name;
}

TEST_F(TrackerOnlySave, ATabsetThatIsNestedTooDeepIsAnOriginalToo)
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
        EXPECT_EQ(window.model.files()->check(name(level)), motrack::SessionFile::Original) << level;
    EXPECT_EQ(window.model.files()->check(name(motrack::MAX_TABSET_DEPTH + 1)), motrack::SessionFile::None);
}

TEST_F(TrackerOnlySave, ATabsetReportsEachFileBeforeItReadsIt)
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

TEST_F(TrackerOnlySave, NamesThatDifferInCaseAreOtherFilesWhereTheDriveSaysSo)
{
    if (QFile::exists(path("LAB.trk")))
        GTEST_SKIP() << "This drive ignores case.";
    Window window;
    const auto document = window.open(path("lab.trk"));
    window.setMass(document, 42);
    EXPECT_EQ(window.write(document, path("Lab.trk"), {}).status, Status::Saved);
    EXPECT_EQ(window.write(document, path("b.trk"), {}).status, Status::Saved);
    EXPECT_EQ(window.write(document, path("B.trk"), {}).status, Status::Saved);
    ASSERT_EQ(window.pair(document, path("pair.trk")), SaveOutcome::Saved);
    EXPECT_EQ(window.write(document, path("Pair.trk"), {}).status, Status::Saved);
    ASSERT_TRUE(QFile::remove(path("pair.trk")));
    EXPECT_EQ(window.write(document, path("Pair.trk"), {}).status, Status::Saved);
    // If both are missing, nothing shows it.
    ASSERT_TRUE(QFile::remove(path("Pair.trk")));
    expectRefused(window, document, path("PAIR.trk"), Status::SessionFile);
}

// The writer rereads a large target as its last step, because its time changes at the last check. A file that is opened
// meanwhile must wait. Without SessionFiles::replacing, the open sees the old bytes and they are gone afterwards.
TEST_F(TrackerOnlySave, AFileThatIsOpenedDuringTheReplacementIsNotReplacedAfterwards)
{
    constexpr qsizetype LARGE = qsizetype{24} << 20;
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto head = [](const QString& target)
    {
        QFile file(target);
        return file.open(QIODevice::ReadOnly) ? file.read(8) : QByteArray{};
    };
    for (const int delay : {1, 3, 6})
    {
        const auto target = path(QString("export%1.trk").arg(delay));
        put(target, QByteArray(LARGE, 'x'));
        std::promise<void> written;
        std::future<bool> kept;
        at(target,
           [&]
           {
               {
                   QFile file(target);
                   ASSERT_TRUE(file.open(QIODevice::ReadWrite));
                   ASSERT_TRUE(file.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-60), QFileDevice::FileModificationTime));
               }
               kept = std::async(std::launch::async,
                                 [&, delay, done = written.get_future()]() mutable
                                 {
                                     std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                                     const motrack::OpeningFile opening(window.model.files(), target);
                                     const auto before = head(target);
                                     done.wait();
                                     return !before.isEmpty() && before == head(target);
                                 });
           });
        const auto result = window.write(document, target, CHOSEN);
        written.set_value();
        ASSERT_TRUE(kept.valid());
        EXPECT_TRUE(kept.get()) << delay;
        EXPECT_TRUE(result.status == Status::Saved || result.status == Status::Original) << result.diagnostic.toStdString();
    }
}

TEST_F(TrackerOnlySave, AFileStaysAnOriginalAfterItWasClosedUntilTheSessionEnds)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    const auto document = window.open(path("group.trz"));
    for (int i = 0; i < 3; ++i)
    {
        window.close(window.open(path("second.trk")));
        EXPECT_EQ(window.model.files()->check(path("second.trk")), motrack::SessionFile::Original);
    }
    const auto open = window.open(path("second.trk"));
    expectRefused(window, open, path("second.trk"), Status::Original);
    const auto other = window.open(path("lab.trk"));
    window.setMass(other, 42);
    ASSERT_EQ(window.pair(other, path("pair.trk")), SaveOutcome::Saved);
    window.close(other);
    expectRefused(window, open, path("lab.trk"), Status::Original);
    // The same window with every project closed, and then one that has no file here.
    window.close(open);
    window.close(document);
    const auto next = window.open(path("group.trz"));
    EXPECT_EQ(window.model.files()->check(path("lab.trk")), motrack::SessionFile::Original);
    EXPECT_EQ(window.model.files()->check(path("second.trk")), motrack::SessionFile::Original);
    window.close(next);
    // A closed project saves to nothing.
    EXPECT_EQ(window.model.files()->check(path("pair.trk")), motrack::SessionFile::None);
    move(path("lab.trk"), path("renamed.trk"));
    EXPECT_EQ(window.model.files()->check(path("renamed.trk")),
              motrack::localFileStamp(path("renamed.trk")) ? motrack::SessionFile::Original : motrack::SessionFile::PossiblyOriginal);

    // Another session knows nothing of it.
    Window fresh;
    const auto copy = fresh.open(path("second.trk"));
    fresh.setMass(copy, 2);
    EXPECT_EQ(fresh.write(copy, path("renamed.trk"), CHOSEN).status, Status::Saved);
}

TEST_F(TrackerOnlySave, OpeningAClosedFileAgainKeepsOneEntry)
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
}

TEST_F(TrackerOnlySave, AnOriginalCanBeAddedByItsNameOrItsState)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    for (const QString name : {"named.trk", "known.trk", "free.trk"})
        put(path(name), name.toUtf8());
    const auto& files = window.model.files();
    window.model.addOriginal(path("named.trk"));
    const auto generation = files->generation();
    window.model.addOriginal(path("named.trk"));
    EXPECT_EQ(files->generation(), generation);
    const auto physical = QFileInfo(path("known.trk")).canonicalFilePath();
    window.model.addOriginal(motrack::readSourceTarget(physical, physical));
    const auto known = files->generation();
    EXPECT_NE(known, generation);       // A writer looks again.
    window.model.addOriginal(physical); // More is known already.
    EXPECT_EQ(files->generation(), known);
    expectRefused(window, document, path("named.trk"), Status::Original);
    expectRefused(window, document, path("known.trk"), Status::Original);
    EXPECT_EQ(window.write(document, path("free.trk"), CHOSEN).status, Status::Saved);
    move(path("known.trk"), path("moved.trk"));
    EXPECT_NE(files->check(path("moved.trk")), motrack::SessionFile::None);
    // That the session wrote a file does not count after it was opened, here under a name that is gone again.
    if (motrack::localFileStamp(path("free.trk")) && hardLink(path("free.trk"), path("hard.trk")))
    {
        window.model.addOriginal(motrack::readSourceTarget(path("hard.trk"), path("hard.trk")));
        ASSERT_TRUE(QFile::remove(path("hard.trk")));
        EXPECT_EQ(files->check(path("free.trk")), motrack::SessionFile::Original);
    }
    move(path("named.trk"), path("away.trk"));
    expectRefused(window, document, path("named.trk"), Status::Original); // Its place still counts.
    // Added during the write.
    const auto content = bytes(path("free.trk"));
    at(path("free.trk"), [&] { window.model.addOriginal(path("free.trk")); });
    window.setMass(document, 42);
    EXPECT_EQ(window.write(document, path("free.trk")).status, Status::Original);
    EXPECT_EQ(bytes(path("free.trk")), content);
}

TEST_F(TrackerOnlySave, AFileIsAnOriginalWhileItIsOpened)
{
    const auto target = path("export.trk");
    Window window;
    const auto document = window.open(path("lab.trk"));
    ASSERT_EQ(window.write(document, target).status, Status::Saved);
    const auto& files = window.model.files();
    {
        auto input = motrack::prepareWorkspaceInput(target, nullptr, files);
        expectRefused(window, document, target, Status::Original);
        if (hardLink(target, path("hard.trk")))
            expectRefused(window, document, path("hard.trk"), Status::Original);
        // Other files stay free.
        EXPECT_EQ(window.write(document, path("other.trk")).status, Status::Saved);
        EXPECT_EQ(window.write(document, path("other.trk")).status, Status::Saved);
        auto second = motrack::prepareWorkspaceInput(path("other.trk"), nullptr, files);
        (void)motrack::adoptWorkspaceInput(window.model, second);
        EXPECT_TRUE(second.opening.empty());
        expectRefused(window, document, path("other.trk"), Status::Original);
    }
    EXPECT_EQ(window.write(document, target, CHOSEN).status, Status::Saved);
    {
        const auto dropped = motrack::prepareWorkspaceInput(target, nullptr, files);
        EXPECT_EQ(files->check(target), motrack::SessionFile::Original);
    }
    EXPECT_EQ(files->check(target), motrack::SessionFile::None); // It was cancelled, for example.
    put(path("broken.trk"), "broken");
    EXPECT_THROW((void)motrack::prepareWorkspaceInput(path("broken.trk"), nullptr, files), std::exception);
    EXPECT_EQ(window.write(document, path("broken.trk"), CHOSEN).status, Status::Saved);

    // It begins during the write.
    const auto content = bytes(target);
    std::unique_ptr<const motrack::OpeningFile> opening;
    at(target, [&] { opening = std::make_unique<const motrack::OpeningFile>(files, target); });
    window.setMass(document, 42);
    EXPECT_EQ(window.write(document, target, CHOSEN).status, Status::Original);
    EXPECT_EQ(bytes(target), content);
}

TEST_F(TrackerOnlySave, AFileThatIsBeingOpenedIsFoundAfterItWasRenamed)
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
        EXPECT_EQ(files->check(path("unrelated.trk")), motrack::SessionFile::None);
        return result;
    };
    const auto expected = stamps ? motrack::SessionFile::Original : motrack::SessionFile::PossiblyOriginal;
    for (const QString name : {"lab.trk", "group.trz", "outer.trk"})
    {
        auto input = motrack::prepareWorkspaceInput(path(name), nullptr, files);
        EXPECT_EQ(moved(name), expected) << name.toStdString();
        // Without file stamps, the bytes that were read still show it.
        motrack::detail::hideFileIdentities(true);
        EXPECT_EQ(moved(name), motrack::SessionFile::PossiblyOriginal) << name.toStdString();
        if (input.tabset)
            EXPECT_EQ(moved("inner.trk"), motrack::SessionFile::PossiblyOriginal);
        motrack::detail::hideFileIdentities(false);
        if (!input.tabset || !stamps)
            continue;
        for (const QString listed : {"inner.trk", "second.trk", "listed.trz"})
            EXPECT_EQ(moved(listed), expected) << listed.toStdString();
        (void)motrack::adoptWorkspaceTabset(session, input);
        for (const QString listed : {"outer.trk", "inner.trk", "second.trk", "listed.trz"}) // They have not opened yet.
            EXPECT_EQ(moved(listed), expected) << listed.toStdString();
    }
    EXPECT_EQ(moved("lab.trk"), motrack::SessionFile::None); // It was dropped.

    if (!stamps)
        GTEST_SKIP() << "This drive gives no complete stamp.";
    // Before anything was read, and after another program changed it.
    motrack::OpeningFile opening(files, path("lab.trk"));
    EXPECT_EQ(moved("lab.trk"), motrack::SessionFile::Original);
    // Reading it failed, which says nothing about other files. Otherwise a writer has to look again.
    const auto generation = files->generation();
    opening.read({.path = path("lab.trk"), .place = path("lab.trk"), .state = {.kind = motrack::TargetState::Kind::Unchecked}});
    EXPECT_EQ(moved("lab.trk"), motrack::SessionFile::Original);
    EXPECT_EQ(files->generation(), generation);
    opening.read(motrack::readSourceTarget(path("lab.trk"), path("lab.trk")));
    EXPECT_NE(files->generation(), generation);
    move(path("lab.trk"), path("renamed.trk"));
    {
        QFile file(path("renamed.trk"));
        ASSERT_TRUE(file.open(QIODevice::Append));
        file.write("\n");
    }
    EXPECT_EQ(files->check(path("renamed.trk")), motrack::SessionFile::PossiblyOriginal);
}

TEST_F(TrackerOnlySave, AListedFileThatTheSessionWroteIsAnOriginalUnderItsOtherName)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto target = path("export.trk");
    ASSERT_EQ(window.write(document, target).status, Status::Saved);
    if (!motrack::localFileStamp(target) || !hardLink(target, path("hard.trk")))
        GTEST_SKIP() << "This drive has no hard links or gives no complete stamp.";
    const auto& files = window.model.files();
    const auto listed = motrack::unreadFile(path("hard.trk"));
    {
        const motrack::OpeningFile opening(files, path("hard.trk"));
        ASSERT_TRUE(QFile::remove(path("hard.trk")));
        // With the stamp that it has now, as on a drive where removing a link does not change it.
        files->saved(motrack::readSourceTarget(target, target));
        EXPECT_EQ(files->check(target), motrack::SessionFile::Original);
    }
    EXPECT_EQ(files->check(target), motrack::SessionFile::None);
    files->openedForSession(listed);
    EXPECT_EQ(files->check(target), motrack::SessionFile::Original);
    const auto generation = files->generation();
    files->openedForSession(listed);
    EXPECT_EQ(files->generation(), generation);
}

// The new file is opened through a second name as soon as it is there. That must wait until the session has recorded the
// write, because opening it ends the record.
TEST_F(TrackerOnlySave, AFileThatIsOpenedDirectlyAfterTheReplacementIsAnOriginal)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto target = path("export.trk");
    const auto link = path("hard.trk");
    const auto& files = window.model.files();
    std::future<motrack::PreparedWorkspaceInput> opening;
    const auto adopt = [&]
    {
        auto input = opening.get();
        (void)motrack::adoptWorkspaceInput(window.model, input);
        EXPECT_TRUE(QFile::remove(link));
    };
    const auto request = required(window.model.beginTrackerSave(document, CHOSEN));
    const auto result = motrack::writeWorkspaceTracker(
        request,
        target,
        [&](motrack::PairedSaveProgress progress)
        {
            if (progress != motrack::PairedSaveProgress::StandardSaved || !motrack::localFileStamp(target) || !hardLink(target, link))
                return;
            opening = std::async(std::launch::async, [&] { return motrack::prepareWorkspaceInput(link, nullptr, files); });
            if (opening.wait_for(std::chrono::milliseconds(150)) == std::future_status::ready)
                adopt(); // Only without the rule.
        });
    EXPECT_TRUE(window.model.completeTrackerSave(request));
    ASSERT_EQ(result.status, Status::Saved);
    if (opening.valid())
        adopt();
    else if (!motrack::localFileStamp(target) || window.model.sources().size() == 1)
        GTEST_SKIP() << "This drive has no hard links or gives no complete stamp.";
    window.setMass(document, 42);
    expectRefused(window, document, target, Status::Original);
}

TEST_F(TrackerOnlySave, ACheckReadsTheDestinationOnce)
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
    EXPECT_EQ(count("target.trk"), std::pair(motrack::SessionFile::None, 1));
    EXPECT_EQ(count("copy.trk"), std::pair(motrack::SessionFile::None, 1));
    // The first one settles it, so the others are not compared.
    EXPECT_EQ(count("original0.trk"), std::pair(motrack::SessionFile::Original, 0));
}

TEST_F(TrackerOnlySave, OpeningAFileWaitsForItsReplacement)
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
    EXPECT_EQ(files->check(path("lab.trk")), motrack::SessionFile::None);
    replacing.unlock();
    const auto opened = opening.get();
    EXPECT_EQ(files->check(path("lab.trk")), motrack::SessionFile::Original);
}

TEST_F(TrackerOnlySave, TheContextProtectsAFileOnlyWhileItOpensIt)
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
    while (files->check(path("lab.trk")) != motrack::SessionFile::Original)
        std::this_thread::yield();
    context.services()->analysisPool().waitForDone(); // So cancelling comes after it was read completely.
    ASSERT_TRUE(context.cancelOpen(request));
    ASSERT_TRUE(cancelled.count() == 1 || cancelled.wait());
    EXPECT_EQ(heard, (std::vector{motrack::SessionFile::None, motrack::SessionFile::None}));
}

TEST_F(TrackerOnlySave, RemembersWhatItWroteByNameAndByPlace)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    window.setMass(document, 42);
    ASSERT_TRUE(QDir(path(".")).mkdir("one") && QDir(path(".")).mkdir("two"));
    if (!folderLink(path("one"), path("link")))
        GTEST_SKIP() << "This system allows no links.";
    ASSERT_EQ(window.write(document, path("link/lab.trk")).status, Status::Saved);
    EXPECT_EQ(window.write(document, path("one/lab.trk"), {}).status, Status::Saved); // The same place.
    ASSERT_EQ(window.write(document, path("link/lab.trk")).status, Status::Saved);
    // The link leads to a copy now: still the session's own name, with the bytes that it left there.
    ASSERT_TRUE(QFile::copy(path("one/lab.trk"), path("two/lab.trk")));
    std::filesystem::remove(motrack::toFilesystemPath(path("link")));
    ASSERT_TRUE(folderLink(path("two"), path("link")));
    EXPECT_EQ(window.write(document, path("link/lab.trk"), {}).status, Status::Saved);
}

TEST_F(TrackerOnlySave, ADriveWithoutFileIdentitiesRefusesWhatItCannotTellApart)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("copy.trk")));
    put(path("another.trk"), "another file");
    motrack::detail::hideFileIdentities(true);
    expectRefused(window, document, path("lab.trk"), Status::Original);
    expectRefused(window, document, path("copy.trk"), Status::PossiblyOriginal);
    window.setMass(document, 42); // Without stamps, the same bytes as the original would be refused.
    EXPECT_EQ(window.write(document, path("another.trk"), CHOSEN).status, Status::Saved);
    EXPECT_EQ(window.write(document, path("another.trk")).status, Status::Saved);
    put(path("third.trk"), "a third file");
    EXPECT_EQ(window.write(document, path("third.trk"), CHOSEN).status, Status::Saved);
}

TEST_F(TrackerOnlySave, RefusesTheFilesThatProjectsSaveTo)
{
    ASSERT_TRUE(QFile::copy(path("lab.trk"), path("second.trk")));
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto other = window.open(path("second.trk"));
    window.setMass(other, 1);
    ASSERT_EQ(window.write(other, path("copy.trk")).status, Status::Saved);
    ASSERT_EQ(window.pair(other, path("pair.trk")), SaveOutcome::Saved);
    ASSERT_EQ(window.native(other, path("own.motrack")), SaveOutcome::Saved);
    for (const auto saver : {document, other})
        for (const QString name : {"pair.trk", "pair.motrack", "own.motrack"})
            expectRefused(window, saver, path(name), Status::SessionFile);
    if (hardLink(path("own.motrack"), path("hard.trk")))
        expectRefused(window, other, path("hard.trk"), Status::SessionFile);

    // A save that has written its files, but has not been completed.
    window.setMass(other, 2);
    const auto request = required(window.model.beginSave(other));
    const auto pair = motrack::writeWorkspacePair(request, path("late.trk"));
    ASSERT_EQ(pair.status, PairedSaveStatus::Saved);
    expectRefused(window, document, path("late.trk"), Status::SessionFile);
    EXPECT_EQ(window.model.completePairedSave(request, pair), SaveOutcome::Saved);
    // And one whose file is gone, under another spelling of its name.
    ASSERT_TRUE(QFile::remove(path("late.trk")));
    expectRefused(window, document, path("LATE.trk"), Status::SessionFile);
    // The copy still belongs to nobody, and a closed project saves to nothing.
    EXPECT_EQ(window.write(document, path("copy.trk")).status, Status::Saved);
    window.close(other);
    EXPECT_EQ(window.write(document, path("pair.trk"), CHOSEN).status, Status::Saved);
}

TEST_F(TrackerOnlySave, AProjectThatWasSavedBeforeItJoinedTheSessionKeepsItsFiles)
{
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(motrack::importTrackerDocument(path("lab.trk")), path("lab.trk"));
    const auto checkpoint = session->saveCheckpoint();
    const auto pair = motrack::writePairedDocuments(path("pair.trk"), session->document, path("lab.trk")); // Without SaveTargets.
    ASSERT_EQ(session->completePairedSave(checkpoint, pair), SaveOutcome::Saved);
    Window window;
    const auto document = window.model.addDocument(session, path("lab.trk")).documents.front();
    expectRefused(window, document, path("pair.trk"), Status::SessionFile);

    // Each of these can change an answer.
    motrack::SessionFiles files;
    const auto source = QUuid::createUuid();
    const auto targets = std::make_shared<motrack::SaveTargets>();
    const auto start = files.generation();
    files.opened(source, {}, targets);
    const auto opened = files.generation();
    EXPECT_NE(opened, start);
    files.savesTo(source, {path("new.trk")});
    EXPECT_NE(files.generation(), opened);
    EXPECT_EQ(files.check(path("new.trk")), motrack::SessionFile::SaveTarget);
    files.closed(source);
    EXPECT_EQ(files.check(path("new.trk")), motrack::SessionFile::None);
}

TEST_F(TrackerOnlySave, AChangeDirectlyBeforeTheReplacementIsAConflict)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto known = path("known.trk");
    ASSERT_EQ(window.write(document, known).status, Status::Saved);
    const auto chosen = path("chosen.trk");
    put(chosen, "old");
    const auto missing = path("missing.trk");
    for (const auto& target : {known, chosen, missing})
    {
        SCOPED_TRACE(target.toStdString());
        at(target, [&] { put(target, "Another program was faster."); });
        const auto result = window.write(document, target, CHOSEN);
        expectConflict(result, TargetChange::Changed);
        EXPECT_EQ(bytes(target), "Another program was faster.");
        at(target, [&] { put(target, "And again."); });
        expectConflict(window.write(document, target, {.consent = result.conflicts}), TargetChange::Changed);
        EXPECT_EQ(bytes(target), "And again.");
    }
    EXPECT_EQ(files(), (QStringList{"chosen.trk", "group.trz", "known.trk", "lab.trk", "missing.trk"}));
}

TEST_F(TrackerOnlySave, TheOpenedFileMovedToTheTargetDuringTheWriteIsNotReplaced)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto content = bytes(path("lab.trk"));
    const auto result = window.write(document, path("new.trk"), CHOSEN, [&](auto) { move(path("lab.trk"), path("new.trk")); });
    EXPECT_TRUE(result.status == Status::Original || result.status == Status::PossiblyOriginal) << result.diagnostic.toStdString();
    EXPECT_EQ(bytes(path("new.trk")), content);
    EXPECT_EQ(files(), (QStringList{"group.trz", "new.trk"}));
}

TEST_F(TrackerOnlySave, WaitsForAnInterruptedPairAndForOtherSaves)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto other = window.open(path("group.trz"));
    {
        const auto request = required(window.model.beginSave(document));
        const auto interrupted = motrack::writeWorkspacePair(request,
                                                             path("pair.trk"),
                                                             [&](auto step)
                                                             {
                                                                 if (step == PairedSaveProgress::StandardSaved)
                                                                     request.operation.cancelled->store(true);
                                                             });
        ASSERT_EQ(interrupted.status, PairedSaveStatus::RecoveryRequired);
        // Not completed yet. The other file with this name is none that a project saves to.
        expectRefused(window, other, path("pair.trz"), Status::PendingRecovery);
        EXPECT_EQ(window.model.completePairedSave(request, interrupted), SaveOutcome::Partial);
    }
    expectRefused(window, document, path("pair.trk"), Status::SessionFile);
    const auto recovery = required(window.model.beginRecovery(document));
    EXPECT_EQ(window.model.completeRecovery(recovery, motrack::recoverWorkspacePair(recovery)), SaveOutcome::Recovered);

    std::optional<TrackerSaveResult> second;
    motrack::withSaveDestinationLock(
        path("busy.trk"), nullptr, [&](const QString&) { second = window.write(document, path("busy.trk"), CHOSEN); });
    ASSERT_TRUE(second);
    EXPECT_EQ(second->status, Status::Busy);
    EXPECT_FALSE(QFileInfo::exists(path("busy.trk")));
    EXPECT_EQ(window.write(document, path("busy.trk")).status, Status::Saved);
}

TEST_F(TrackerOnlySave, RefusesADamagedProjectAndAProtectedOriginal)
{
    Window window;
    auto session = std::make_unique<motrack::DocumentSession>();
    session->replace(motrack::importTrackerDocument(path("lab.trk")), path("lab.trk"));
    session->document.missingData.push_back(
        {.object = motrack::model::ObjectId{1}, .className = "a class", .name = {}, .withheld = false, .fields = {}, .kept = {}});
    const auto damaged = window.model.addDocument(session, path("lab.trk")).documents.front();
    expectRefused(window, damaged, path("new.trk"), Status::Damaged);

    Window healthy;
    const auto document = healthy.open(path("group.trz"));
    put(path("damaged.trz"), "damaged");
    const auto original = motrack::protectOriginal(path("damaged.trz"));
    const auto refused = healthy.write(document, path("damaged.trz"), CHOSEN);
    EXPECT_EQ(refused.status, Status::Protected);
    EXPECT_EQ(refused.refusal, std::optional(DestinationCheck::Protected));
    EXPECT_EQ(bytes(path("damaged.trz")), "damaged");
    // It became protected during the write.
    put(path("late.trz"), "late");
    std::shared_ptr<const motrack::ProtectedOriginal> late;
    at(path("late.trz"), [&] { late = motrack::protectOriginal(path("late.trz")); });
    EXPECT_EQ(healthy.write(document, path("late.trz"), CHOSEN).status, Status::Protected);
    EXPECT_EQ(bytes(path("late.trz")), "late");
}

TEST_F(TrackerOnlySave, CanBeCancelledUntilTheReplacement)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto target = path("new.trk");
    const auto before = files();
    const auto run = [&](const std::function<void(const motrack::WorkspaceTrackerRequest&)>& start, PairedSaveProgress cancelAt)
    {
        const auto request = window.begin(document);
        start(request);
        const auto result = motrack::writeWorkspaceTracker(request,
                                                           target,
                                                           [&](auto step)
                                                           {
                                                               if (step == cancelAt)
                                                                   request.operation.cancelled->store(true);
                                                           });
        EXPECT_TRUE(window.model.completeTrackerSave(request));
        motrack::detail::setProtectionObserver(nullptr);
        return result.status;
    };
    const auto nothing = [](const auto&) {};
    {
        // A part of the writer that has its own error for this.
        const auto request = window.begin(document);
        const auto result = motrack::writeWorkspaceTracker(request,
                                                           target,
                                                           [&](auto)
                                                           {
                                                               request.operation.cancelled->store(true);
                                                               throw std::runtime_error("Stopped.");
                                                           });
        EXPECT_EQ(result.status, Status::Cancelled);
        EXPECT_TRUE(window.model.completeTrackerSave(request));
    }
    EXPECT_EQ(run([](const auto& request) { request.operation.cancelled->store(true); }, PairedSaveProgress::NativeSaved),
              Status::Cancelled);
    EXPECT_EQ(run(nothing, PairedSaveProgress::StandardPrepared), Status::Cancelled);
    EXPECT_EQ(run([&](const auto& request) { at(target, [flag = request.operation.cancelled] { flag->store(true); }); },
                  PairedSaveProgress::NativeSaved),
              Status::Cancelled);
    EXPECT_EQ(files(), before);
    EXPECT_EQ(run(nothing, PairedSaveProgress::StandardSaved), Status::Saved);
    EXPECT_TRUE(QFileInfo::exists(target));
}

TEST_F(TrackerOnlySave, KeepsTheFirstErrorAndLeavesNoTemporaryFile)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto group = window.open(path("group.trz"));
    for (const QString name : {"new.zip", "new.motrack", "new.trz", "new", ".trk", "missing/new.trk"})
        expectRefused(window, document, path(name), Status::Failed);
    for (const QString name : {"new.zip", "new.trk"})
        expectRefused(window, group, path(name), Status::Failed);

    // The reason names the suffix that the project needs.
    EXPECT_TRUE(window.write(document, path("new.trz")).diagnostic.contains(".trk"));
    EXPECT_TRUE(window.write(group, path("new.trk")).diagnostic.contains(".trz"));
    if (symbolicLink(path("loop.trk"), path("loop.trk")))
    {
        expectRefused(window, document, path("loop.trk"), Status::Failed);
        EXPECT_EQ(motrack::SessionFiles{}.check(path("loop.trk")), motrack::SessionFile::PossiblyOriginal);
    }

    const auto before = files();
    const auto failed = window.write(document, path("new.trk"), {}, [](auto) { throw std::runtime_error("The first error."); });
    EXPECT_EQ(failed.status, Status::Failed);
    EXPECT_EQ(failed.diagnostic, "The first error.");
    EXPECT_EQ(files(), before);
    // After the replacement, an observer changes nothing.
    EXPECT_EQ(window
                  .write(document,
                         path("new.trk"),
                         {},
                         [](auto step)
                         {
                             if (step == PairedSaveProgress::StandardSaved)
                                 throw std::runtime_error("Too late.");
                         })
                  .status,
              Status::Saved);
    // Somebody changed the prepared file.
    const auto changed = window.write(document,
                                      path("new.trk"),
                                      {},
                                      [&](auto)
                                      {
                                          for (const auto& name : files())
                                              if (name.startsWith(".motrack-stage-"))
                                                  put(path(name), "changed");
                                      });
    EXPECT_EQ(changed.status, Status::Failed);
    EXPECT_TRUE(bytes(path("new.trk")).startsWith("<"));
    EXPECT_EQ(files().size(), before.size() + 1);
}

#ifndef Q_OS_WIN
TEST_F(TrackerOnlySave, AFullDriveOrAReadOnlyFolderChangesNothing)
{
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto before = files();
    {
        // No file can have more than 1000 bytes now, as on a drive without room.
        rlimit limit{};
        ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &limit), 0);
        auto full = limit;
        full.rlim_cur = 1000;
        const auto handler = std::signal(SIGXFSZ, SIG_IGN);
        ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &full), 0);
        const auto result = window.write(document, path("new.trk"));
        ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &limit), 0);
        std::signal(SIGXFSZ, handler);
        EXPECT_EQ(result.status, Status::Failed);
        EXPECT_FALSE(result.diagnostic.isEmpty());
        EXPECT_EQ(files(), before);
    }
    ASSERT_TRUE(QFile::setPermissions(path("."), QFile::ReadOwner | QFile::ExeOwner));
    if (QFile probe(path("probe")); probe.open(QIODevice::WriteOnly))
        GTEST_SKIP() << "This account can write everywhere.";
    expectRefused(window, document, path("new.trk"), Status::Failed);
}
#endif

TEST_F(TrackerOnlySave, DoesNotReplaceMediaOfTheProject)
{
    ASSERT_TRUE(QDir(path(".")).mkdir("images"));
    const auto linked = fixture("../corpus/fixtures/linked-images/");
    for (const auto& name : QDir(linked + "images").entryList(QDir::Files))
        ASSERT_TRUE(QFile::copy(linked + "images/" + name, path("images/" + name)));
    ASSERT_TRUE(QFile::copy(linked + "linked-images.trk", path("linked.trk")));
    const auto image = path("images/" + QDir(path("images")).entryList(QDir::Files).front());
    if (!hardLink(image, path("image.trk")))
        GTEST_SKIP() << "This drive has no hard links.";
    Window window;
    expectRefused(window, window.open(path("linked.trk")), path("image.trk"), Status::Failed);
}

TEST_F(TrackerOnlySave, TellsOfANativeFileBesideItAndDoesNotTouchIt)
{
    put(path("new.motrack"), "Perhaps newer work.");
    Window window;
    const auto document = window.open(path("lab.trk"));
    const auto result = window.write(document, path("new.trk"));
    EXPECT_EQ(result.status, Status::Saved);
    EXPECT_EQ(QFileInfo(result.nativeBeside), QFileInfo(path("new.motrack")));
    EXPECT_EQ(bytes(path("new.motrack")), "Perhaps newer work.");
}

TEST_F(TrackerOnlySave, CountsAsAPendingOperationAndALateResultBelongsToNoOtherProject)
{
    auto window = std::make_unique<Window>();
    const auto document = window->open(path("lab.trk"));
    const auto source = window->model.sourceId(document);
    window->setMass(document, 1);
    const auto request = window->begin(document);
    window->setMass(document, 2); // The request keeps what it captured.
    EXPECT_TRUE(window->model.hasPendingOperations(source));
    const auto save = required(window->model.beginSave(document));
    EXPECT_FALSE(window->model.beginTrackerSave(document));
    EXPECT_FALSE(window->model.releaseSource(source, motrack::WorkspaceDiscard::Confirmed));
    EXPECT_EQ(window->model.completeSave(save, {}, {}), SaveOutcome::Failed);
    // Neither kind of operation can end the other one.
    const auto again = required(window->model.beginSave(document));
    EXPECT_FALSE(window->model.completeTrackerSave({.operation = again.operation, .snapshot = again.snapshot, .files = request.files}));
    EXPECT_EQ(window->model.completeSave({.operation = request.operation, .snapshot = request.snapshot}, {}, {}), SaveOutcome::Replaced);
    EXPECT_EQ(window->model.completeSave(again, {}, {}), SaveOutcome::Failed);
    ASSERT_EQ(motrack::writeWorkspaceTracker(request, path("one.trk")).status, Status::Saved);
    EXPECT_DOUBLE_EQ(motrack::legacyProject(motrack::importTrackerDocument(path("one.trk")).project).pointMasses.front().mass, 1);
    EXPECT_TRUE(window->model.completeTrackerSave(request));
    EXPECT_FALSE(window->model.completeTrackerSave(request));
    EXPECT_FALSE(window->model.hasPendingOperations(source));

    const auto late = window->begin(document);
    window = std::make_unique<Window>(); // This cancels it.
    EXPECT_EQ(motrack::writeWorkspaceTracker(late, path("two.trk")).status, Status::Cancelled);
    const auto next = window->open(path("lab.trk"));
    const auto state = SessionState::of(window->model, next);
    EXPECT_FALSE(window->model.completeTrackerSave(late));
    EXPECT_TRUE(SessionState::of(window->model, next) == state);
    // What the old session wrote is nothing that the new one knows.
    expectRefused(*window, next, path("one.trk"), Status::Conflict, {});
}

TEST_F(TrackerOnlySave, TheIdentityOfADeletedFileCanBelongToANewOne)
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
    // The session wrote this file itself.
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&other, 1}, stamp), DestinationCheck::Different);
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&same, 1}, stamp), DestinationCheck::Different);
    // Somebody changed it after that. It is still no original, unless it now holds the same bytes.
    auto earlier = *stamp;
    earlier.changed.front() -= 1;
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&other, 1}, earlier), DestinationCheck::Different);
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&same, 1}, earlier), DestinationCheck::SameContents);
    const std::atomic_bool cancelled{true};
    EXPECT_EQ(motrack::checkOpenedFiles(file, {&other, 1}, stamp, &cancelled), DestinationCheck::Unknown);
}

} // namespace
