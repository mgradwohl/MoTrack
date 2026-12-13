// The sources of one version-8 file in a workspace session (#468): they open together, each keeps its own history, and
// nothing in the set is lost without a question.

#include "workspace_sets.hpp"

#include "envelope_fixture.hpp"
#include "filesystem_path.hpp"
#include "local_media_path.hpp"
#include "native_set_fixture.hpp"
#include "native_set_input.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "reduced_documents.hpp"
#include "session_files.hpp"
#include "workspace_session.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using namespace motrack::test;
using motrack::DestinationCheck;
using motrack::OpenedSet;
using motrack::PreparedSet;
using motrack::SessionFile;
using motrack::SourceProblem;
using motrack::WorkspaceActivation;
using motrack::WorkspaceDiscard;
using motrack::WorkspaceSession;
using motrack::detail::SourceReading;

std::string refusalOf(const std::function<void()>& work)
{
    try
    {
        work();
    }
    catch (const motrack::ProjectError& error)
    {
        return error.what();
    }
    return "no error";
}

/// A session with the file of the fixture.
struct Lesson
{
    explicit Lesson(const QByteArray& bytes = setFileBytes(), const SourceReading& reading = {})
    {
        writeAll(path, bytes);
        auto prepared = motrack::detail::prepareNativeSet(path, reading, nullptr, session.files());
        opened = session.sets().adopt(prepared);
    }

    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath();
    QString path = base + "/Lesson.motrack";
    WorkspaceSession session;
    OpenedSet opened;

    [[nodiscard]] QUuid set() const
    {
        return opened.set;
    }
    [[nodiscard]] QUuid source(int number) const
    {
        return session.sourceId(document(number));
    }
    /// Only with all sources.
    [[nodiscard]] QUuid document(int number) const
    {
        switch (number)
        {
        case FirstMember:
            return opened.sources.at(0).documents.at(0);
        case SecondMember:
            return opened.sources.at(0).documents.at(1);
        case Stored:
            return opened.sources.at(1).documents.at(0);
        case Linked:
            return opened.sources.at(2).documents.at(0);
        default:
            return opened.sources.at(3).documents.at(0);
        }
    }
    void setMass(QUuid document, double mass)
    {
        ASSERT_TRUE(session.history(document).setPointMassValue(session.project(document), 0, mass));
    }
    void hideAll()
    {
        while (!session.tabs().empty())
        {
            session.hideDocument(session.tabs().front());
        }
    }
    /// Another project with a file of its own.
    WorkspaceSession::OpenedSource openOther(WorkspaceActivation activation = WorkspaceActivation::SelectNew)
    {
        const auto file = setFixture("linked-images.trk");
        auto document = motrack::importTrackerDocument(file);
        motrack::retainWorkspaceMediaLocations(document, file);
        auto incoming = std::make_unique<motrack::DocumentSession>();
        incoming->replace(std::move(document), file, motrack::DocumentSourceKind::Project, motrack::readSourceTarget(file, file));
        return session.addDocument(incoming, file, activation);
    }
};

// ---- Opening

TEST(WorkspaceSets, OpensAllSourcesInOneStep)
{
    Lesson lesson;
    auto& session = lesson.session;
    const auto& sets = session.sets();
    ASSERT_EQ(lesson.opened.sources.size(), 4U);
    EXPECT_EQ(lesson.opened.sources.front().documents.size(), 2U);
    EXPECT_EQ(sets.sets(), std::vector{lesson.set()});
    EXPECT_EQ(sets.sources(lesson.set()), session.sources());
    EXPECT_EQ(sets.setOf(lesson.source(Hidden)), lesson.set());
    // The tabs of a group need not be together in the file.
    EXPECT_EQ(session.tabs(), (std::vector{lesson.document(SecondMember), lesson.document(Stored), lesson.document(Linked)}));
    EXPECT_EQ(session.activeDocument(), lesson.document(Stored));
    EXPECT_EQ(sets.savePath(lesson.set()), lesson.path);
    EXPECT_EQ(sets.sourcePath(lesson.set()), lesson.path);
    EXPECT_FALSE(sets.saveId(lesson.set()).isNull());
    EXPECT_TRUE(sets.stopped(lesson.set()).empty());
    EXPECT_FALSE(sets.isModified(lesson.set()));
    EXPECT_FALSE(sets.changes(lesson.set()).any());
    for (const auto source : session.sources())
    {
        EXPECT_FALSE(session.isModified(source));
        EXPECT_EQ(session.nativeSavePath(source), lesson.path);
        EXPECT_TRUE(session.standardSavePath(source).isEmpty());
        EXPECT_FALSE(session.requiresPairedSave(source));
    }
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Different);
    EXPECT_EQ(session.files()->check(lesson.path), SessionFile::Original);
    // Each one has its own history.
    lesson.setMass(lesson.document(Stored), 7);
    EXPECT_TRUE(session.history(lesson.document(Stored)).canUndo());
    EXPECT_FALSE(session.history(lesson.document(Hidden)).canUndo());
}

TEST(WorkspaceSets, StoredMediaIsNeverTakenFromAFileBesideTheProject)
{
    Lesson lesson;
    writeAll(lesson.base + "/picture.png", "Another picture.");
    const auto document = lesson.document(Stored);
    const auto stored = lesson.session.storedMedia(document);
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->projectFile, lesson.path);
    EXPECT_EQ(stored->saveId, lesson.session.sets().saveId(lesson.set()));
    ASSERT_EQ(stored->references.size(), 1U);
    EXPECT_EQ(stored->references.front().media.name, "picture.png");
    EXPECT_EQ(stored->references.front().media.record, recordOf(storedPicture()));
    const auto found =
        motrack::workspaceMediaPath(lesson.session.document(document), lesson.session.mediaProjectPath(document), "picture.png");
    EXPECT_FALSE(QFileInfo::exists(found)) << found.toStdString();
    // The media can be opened with what the session has.
    const std::vector expected{stored->references.front().media};
    const auto opened = motrack::openStoredMedia(stored->projectFile, stored->saveId, expected);
    EXPECT_EQ(opened.state, motrack::StoredMediaState::SameVersion);
    EXPECT_EQ(opened.media.at(0)->readAll(), storedPicture());

    EXPECT_FALSE(lesson.session.storedMedia(lesson.document(Linked)));
    EXPECT_FALSE(lesson.session.storedMedia(lesson.document(FirstMember)));
}

TEST(WorkspaceSets, ADamagedSourceIsNamedAndTheOthersOpen)
{
    Lesson lesson(withDamagedGroup());
    const auto& sets = lesson.session.sets();
    ASSERT_EQ(sets.stopped(lesson.set()).size(), 1U);
    const auto& stopped = sets.stopped(lesson.set()).front();
    EXPECT_EQ(stopped.problem.kind, SourceProblem::Kind::Refused);
    EXPECT_EQ(stopped.names, (std::vector<QString>{"experiment.trk", "second.trk"}));
    EXPECT_EQ(lesson.opened.sources.size(), 3U);
    EXPECT_EQ(lesson.session.tabs(), (std::vector{lesson.opened.sources[0].documents[0], lesson.opened.sources[1].documents[0]}));
    EXPECT_EQ(lesson.session.activeDocument(), lesson.opened.sources[0].documents[0]);
    // Only the file still has the group.
    EXPECT_TRUE(sets.savePath(lesson.set()).isEmpty());
    EXPECT_EQ(sets.sourcePath(lesson.set()), lesson.path);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
    for (const auto source : lesson.session.sources())
    {
        EXPECT_TRUE(lesson.session.nativeSavePath(source).isEmpty());
    }
    lesson.hideAll();
    EXPECT_TRUE(lesson.session.sets().release(lesson.set()));
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Different);
}

TEST(WorkspaceSets, ASourceThatCouldNotBeReadDoesNotProtectTheFile)
{
    SourceReading reading;
    reading.freeSpace = []
    {
        return std::optional<qint64>(0);
    };
    const Lesson lesson(setFileBytes(), reading);
    const auto& sets = lesson.session.sets();
    ASSERT_EQ(sets.stopped(lesson.set()).size(), 1U);
    EXPECT_EQ(sets.stopped(lesson.set()).front().problem.kind, SourceProblem::Kind::Unreadable);
    EXPECT_EQ(sets.savePath(lesson.set()), lesson.path);
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Different);
}

/// Version 7 could name a Tracker archive instead of holding it, and version 8 takes such an experiment as it is.
TEST(WorkspaceSets, ATrackerFileThatAnExperimentNamesIsOpenedToo)
{
    const QTemporaryDir folder;
    const auto base = QFileInfo(folder.path()).canonicalFilePath();
    const auto path = base + "/Named.motrack";
    const auto archive = base + "/other.trz";
    motrack::NativeSave save;
    save.destination = path;
    auto document = motrack::importTrackerDocument(setFixture("linked-images.trk"));
    document.archiveReference = "other.trz";
    save.sources.emplace_back(
        motrack::StandaloneToSave{.id = numbered(1), .document = std::move(document), .mediaProjectPath = path, .inside = {}});
    save.sources.emplace_back(motrack::StandaloneToSave{.id = numbered(2),
                                                        .document = motrack::importTrackerDocument(setFixture("linked-images.trk")),
                                                        .mediaProjectPath = path,
                                                        .inside = {}});
    const auto written = motrack::saveNativeFile(std::move(save));
    ASSERT_EQ(written.outcome, motrack::NativeSaveOutcome::Saved) << (written.problem ? written.problem->message : "");
    {
        WorkspaceSession session;
        auto prepared = motrack::prepareNativeSet(path, nullptr, session.files());
        const auto opened = session.sets().adopt(prepared);
        EXPECT_EQ(opened.sources.size(), 1U);
        ASSERT_EQ(session.sets().stopped(opened.set).size(), 1U);
        EXPECT_EQ(session.sets().stopped(opened.set).front().problem.kind, SourceProblem::Kind::Unreadable);
        EXPECT_EQ(session.sets().blockingSave(opened.set).size(), 1U);
        EXPECT_EQ(motrack::checkDestination(path), DestinationCheck::Different);
    }
    {
        // It is there, but damaged. It can still be the only file with this experiment.
        writeAll(archive, "No archive.");
        WorkspaceSession session;
        auto prepared = motrack::prepareNativeSet(path, nullptr, session.files());
        EXPECT_EQ(session.files()->check(archive), SessionFile::Original);
        const auto opened = session.sets().adopt(prepared);
        EXPECT_EQ(session.sets().stopped(opened.set).size(), 1U);
        EXPECT_EQ(session.files()->check(archive), SessionFile::Original);
        ASSERT_TRUE(QFile::remove(archive));
    }
    ASSERT_TRUE(QFile::copy(setFixture("multitab-images.trz"), archive));
    WorkspaceSession session;
    auto prepared = motrack::prepareNativeSet(path, nullptr, session.files());
    EXPECT_TRUE(prepared.stopped.empty());
    EXPECT_EQ(session.files()->check(archive), SessionFile::Original); // While it is being opened.
    const auto opened = session.sets().adopt(prepared);
    ASSERT_EQ(opened.sources.size(), 2U);
    EXPECT_EQ(session.files()->check(archive), SessionFile::Original); // And then as a file of the set.
    EXPECT_TRUE(session.document(opened.sources[0].documents[0]).archivePayload);
    EXPECT_FALSE(session.sets().isModified(opened.set));
}

/// Only a changed or damaged file has such a reference (#535).
TEST(WorkspaceSets, AGroupNeverOpensMediaOutsideItsArchive)
{
    const QTemporaryDir folder;
    const auto base = QFileInfo(folder.path()).canonicalFilePath();
    const auto path = base + "/Group.motrack";
    const auto outside = base + "/private.png";
    writeAll(outside, "A private picture.");
    auto group = twoMembers(numbered(0), numbered(1), numbered(2));
    const auto kept = group.members.at(1).document.project.media().references;
    auto& project = group.members.at(0).document.project;
    project = motrack::model::resolveArchiveMedia(std::move(project), {outside.toStdString()});
    motrack::NativeSave save;
    save.destination = path;
    save.sources.emplace_back(motrack::GroupToSave{.group = std::move(group), .inside = {}});
    const auto written = motrack::saveNativeFile(std::move(save));
    ASSERT_EQ(written.outcome, motrack::NativeSaveOutcome::Saved) << (written.problem ? written.problem->message : "");
    WorkspaceSession session;
    auto prepared = motrack::prepareNativeSet(path);
    const auto opened = session.sets().adopt(prepared);
    const auto& documents = opened.sources.at(0).documents;
    EXPECT_EQ(session.project(documents.at(0)).media().references, std::vector<std::string>{""});
    EXPECT_EQ(session.project(documents.at(1)).media().references, kept);
}

TEST(WorkspaceSets, AProjectWithoutAnySourceThatOpensIsRefused)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("group.motrack");
    motrack::NativeSave save;
    save.destination = path;
    save.sources.emplace_back(motrack::GroupToSave{.group = twoMembers(numbered(0), numbered(1), numbered(2)), .inside = {}});
    {
        QFile output(path);
        ASSERT_TRUE(output.open(QIODevice::ReadWrite | QIODevice::Unbuffered));
        std::ignore = motrack::writeNativeFile(output, save);
    }
    // No experiment has a tab, so the first one gets one.
    {
        WorkspaceSession session;
        auto prepared = motrack::prepareNativeSet(path);
        const auto opened = session.sets().adopt(prepared);
        EXPECT_EQ(session.tabs(), std::vector{opened.sources.at(0).documents.at(0)});
    }
    SourceReading reading;
    reading.freeSpace = []
    {
        return std::optional<qint64>(0);
    };
    const auto refusal = refusalOf([&] { std::ignore = motrack::detail::prepareNativeSet(path, reading); });
    EXPECT_TRUE(refusal.starts_with("No experiment in this project could be opened.")) << refusal;
    EXPECT_NE(refusal.find("free space"), std::string::npos) << refusal;
    // Other kinds of files.
    EXPECT_NE(refusalOf([] { std::ignore = motrack::prepareNativeSet(setFixture("linked-images.trk")); }), "no error");
    EXPECT_NE(refusalOf([&] { std::ignore = motrack::prepareNativeSet(folder.filePath("missing.motrack")); }), "no error");
}

TEST(WorkspaceSets, TheFileIsProtectedWhileItIsReadAndAfterACancelNoMore)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("Lesson.motrack");
    writeAll(path, setFileBytes());
    const auto files = std::make_shared<motrack::SessionFiles>();
    std::atomic_bool cancelled{false};
    auto during = SessionFile::None;
    SourceReading reading;
    reading.copied = [&](const motrack::TrackerArchiveCopy&)
    {
        during = files->check(path);
        cancelled = true;
    };
    EXPECT_EQ(refusalOf([&] { std::ignore = motrack::detail::prepareNativeSet(path, reading, &cancelled, files); }),
              "Opening the project was canceled.");
    EXPECT_EQ(during, SessionFile::Original);
    EXPECT_EQ(files->check(path), SessionFile::None);
    {
        auto prepared = motrack::prepareNativeSet(path, nullptr, files);
        EXPECT_EQ(files->check(path), SessionFile::Original); // Until it is adopted or dropped.
    }
    EXPECT_EQ(files->check(path), SessionFile::None);
}

TEST(WorkspaceSets, AnOpenedFileIsRecognisedUnderAnotherName)
{
    // Also on a drive where only the contents can tell it.
    for (const bool hidden : {false, true})
    {
        SCOPED_TRACE(hidden);
        const Lesson lesson;
        motrack::detail::hideFileIdentities(hidden);
        const auto restore = qScopeGuard([] { motrack::detail::hideFileIdentities(false); });
        const auto copy = lesson.base + "/copy.trz";
        ASSERT_TRUE(QFile::copy(lesson.path, copy));
        const auto other = lesson.base + "/other.trz";
        writeAll(other, "Another file.");
        if (!hidden)
        {
            EXPECT_EQ(lesson.session.files()->check(copy), SessionFile::None); // The original is in its place.
        }
        EXPECT_EQ(lesson.session.files()->check(other), SessionFile::None);
        QFile::remove(copy);
        ASSERT_TRUE(QFile::rename(lesson.path, copy));
        EXPECT_NE(lesson.session.files()->check(copy), SessionFile::None);
        EXPECT_EQ(lesson.session.files()->check(other), SessionFile::None);
    }
}

TEST(WorkspaceSets, AdoptingTakesAllSourcesOrNone)
{
    Lesson lesson;
    const auto tabs = lesson.session.tabs();
    const auto sources = lesson.session.sources();
    auto prepared = motrack::prepareNativeSet(lesson.path);
    auto last = std::move(prepared.sources.back().document);
    EXPECT_THROW(std::ignore = lesson.session.sets().adopt(prepared), motrack::ProjectError);
    EXPECT_EQ(lesson.session.tabs(), tabs);
    EXPECT_EQ(lesson.session.sources(), sources);
    EXPECT_EQ(lesson.session.sets().sets().size(), 1U);
    ASSERT_TRUE(prepared.sources.front().group); // Everything still belongs to the caller.
    prepared.sources.back().document = std::move(last);
    const auto active = lesson.session.activeDocument();
    const auto second = lesson.session.sets().adopt(prepared, WorkspaceActivation::KeepCurrent);
    EXPECT_EQ(lesson.session.activeDocument(), active);
    EXPECT_EQ(lesson.session.sets().sets(), (std::vector{lesson.set(), second.set}));
    EXPECT_EQ(lesson.session.sources().size(), 8U);
    EXPECT_EQ(lesson.session.sets().sources(second.set).size(), 4U);
}

TEST(WorkspaceSets, TheSavePathCountsAlsoIfItLeadsToAnotherFileNow)
{
    const QTemporaryDir folder;
    const auto base = QFileInfo(folder.path()).canonicalFilePath();
    const auto link = base + "/link.motrack";
    const auto other = base + "/other.motrack";
    writeAll(base + "/first.motrack", setFileBytes());
    writeAll(other, "Another file.");
    std::error_code error;
    const auto leadTo = [&](const QString& file)
    {
        std::filesystem::remove(motrack::toFilesystemPath(link), error);
        std::filesystem::create_symlink(motrack::toFilesystemPath(file), motrack::toFilesystemPath(link), error);
        return !error;
    };
    if (!leadTo(base + "/first.motrack"))
    {
        GTEST_SKIP() << "This user cannot make links here.";
    }
    WorkspaceSession session;
    auto prepared = motrack::prepareNativeSet(link, nullptr, session.files());
    const auto opened = session.sets().adopt(prepared);
    EXPECT_EQ(session.sets().savePath(opened.set), link);
    EXPECT_EQ(session.files()->check(other), SessionFile::None);
    ASSERT_TRUE(leadTo(other));
    EXPECT_EQ(session.files()->check(other), SessionFile::SaveTarget);
}

// ---- A source of a set is only saved and closed with it

TEST(WorkspaceSets, NoOrdinaryFunctionSavesOrClosesOneSourceAlone)
{
    Lesson lesson;
    auto& session = lesson.session;
    const auto document = lesson.document(Linked);
    EXPECT_THROW(std::ignore = session.beginSave(document), motrack::ProjectError);
    EXPECT_THROW(std::ignore = session.beginSave(lesson.document(FirstMember)), motrack::ProjectError);
    EXPECT_THROW(std::ignore = session.beginTrackerSave(lesson.document(Stored)), motrack::ProjectError);
    EXPECT_FALSE(session.beginRecovery(document));
    lesson.hideAll();
    EXPECT_FALSE(session.releaseSource(lesson.source(Linked)));
    EXPECT_FALSE(session.releaseSource(lesson.source(Linked), WorkspaceDiscard::Confirmed));
    EXPECT_EQ(session.sources().size(), 4U);
    // A Tracker file is a copy, so it is possible where the media allows it.
    const auto tracker = session.beginTrackerSave(document);
    ASSERT_TRUE(tracker);
    EXPECT_FALSE(session.sets().release(lesson.set()));
    EXPECT_FALSE(session.sets().remove(lesson.source(Linked)));
    EXPECT_TRUE(session.completeTrackerSave(*tracker));
    EXPECT_TRUE(session.sets().remove(lesson.source(Linked)));
}

TEST(WorkspaceSets, AnotherSourceIsAsBefore)
{
    Lesson lesson;
    auto& session = lesson.session;
    const auto other = lesson.openOther();
    EXPECT_FALSE(session.sets().setOf(other.source));
    lesson.setMass(lesson.document(Stored), 5);
    EXPECT_FALSE(session.isModified(other.source));
    EXPECT_TRUE(session.nativeSavePath(other.source).isEmpty());
    EXPECT_FALSE(session.standardSavePath(other.source).isEmpty());
    lesson.setMass(other.documents.front(), 6);
    EXPECT_TRUE(session.isModified(other.source));
    EXPECT_EQ(session.sets().changes(lesson.set()).documents, std::vector{lesson.document(Stored)});
    const auto save = session.beginSave(other.documents.front());
    ASSERT_TRUE(save);
    EXPECT_FALSE(session.hasPendingOperations(lesson.source(Stored)));
    EXPECT_EQ(session.completeSave(*save, "x.motrack", {}), motrack::SaveOutcome::Failed);
    session.hideDocument(other.documents.front());
    EXPECT_FALSE(session.releaseSource(other.source));
    EXPECT_TRUE(session.releaseSource(other.source, WorkspaceDiscard::Confirmed));
    EXPECT_THROW(std::ignore = session.sets().changes(other.source), motrack::ProjectError);
}

// ---- Membership

TEST(WorkspaceSets, HidingIsNoRemoval)
{
    Lesson lesson;
    auto& session = lesson.session;
    lesson.setMass(lesson.document(Linked), 9);
    EXPECT_FALSE(session.sets().isLastView(lesson.document(Linked)));
    session.hideDocument(lesson.document(Linked));
    EXPECT_EQ(session.sets().sources(lesson.set()).size(), 4U);
    const auto changes = session.sets().changes(lesson.set());
    EXPECT_EQ(changes.documents, std::vector{lesson.document(Linked)});
    EXPECT_FALSE(changes.membership);
    // The marks are the ones of the whole file.
    EXPECT_TRUE(session.isModified(lesson.source(Hidden)));
    ASSERT_TRUE(session.history(lesson.document(Linked)).undo(session.project(lesson.document(Linked))));
    EXPECT_FALSE(session.sets().isModified(lesson.set()));
}

TEST(WorkspaceSets, AddingAnOpenProjectChangesOnlyTheSet)
{
    Lesson lesson;
    auto& session = lesson.session;
    auto& sets = session.sets();
    const auto other = lesson.openOther();
    EXPECT_FALSE(sets.isModified(lesson.set())); // It does not join by itself.
    lesson.setMass(other.documents.front(), 6);
    const auto before = readAll(setFixture("linked-images.trk"));
    const auto tabs = session.tabs();

    const auto pending = session.beginTrackerSave(other.documents.front());
    ASSERT_TRUE(pending);
    EXPECT_FALSE(sets.add(lesson.set(), other.source)); // Not while something uses it.
    EXPECT_TRUE(session.completeTrackerSave(*pending));
    ASSERT_TRUE(sets.add(lesson.set(), other.source));
    EXPECT_FALSE(sets.add(lesson.set(), other.source));

    EXPECT_EQ(sets.setOf(other.source), lesson.set());
    EXPECT_EQ(sets.sources(lesson.set()).back(), other.source);
    EXPECT_EQ(session.tabs(), tabs);
    EXPECT_EQ(session.nativeSavePath(other.source), lesson.path);
    EXPECT_TRUE(session.standardSavePath(other.source).isEmpty()); // It does not save there any more.
    EXPECT_TRUE(session.history(other.documents.front()).canUndo());
    EXPECT_FALSE(session.canRestoreSavedDocument(other.documents.front()));
    ASSERT_TRUE(session.history(other.documents.front()).undo(session.project(other.documents.front())));
    const auto changes = sets.changes(lesson.set());
    EXPECT_TRUE(changes.membership);
    EXPECT_EQ(changes.documents, other.documents); // Also without an edit, because the file does not have it.
    EXPECT_EQ(readAll(setFixture("linked-images.trk")), before);
    // Its file stays one that was opened.
    EXPECT_EQ(session.files()->check(setFixture("linked-images.trk")), SessionFile::Original);
}

TEST(WorkspaceSets, AProjectWithAnUnfinishedSaveDoesNotJoin)
{
    Lesson lesson;
    auto& session = lesson.session;
    const auto other = lesson.openOther();
    const auto save = session.beginSave(other.documents.front());
    ASSERT_TRUE(save);
    const auto record = lesson.base + "/.saved.motrack-save.json";
    const motrack::PairedSaveResult interrupted{.status = motrack::PairedSaveStatus::RecoveryRequired,
                                                .standardPath = lesson.base + "/saved.trk",
                                                .nativePath = lesson.base + "/saved.motrack",
                                                .recoveryPath = record,
                                                .observedRecoveryPath = record,
                                                .standardCurrent = true,
                                                .nativeCurrent = false};
    EXPECT_EQ(session.completePairedSave(*save, interrupted), motrack::SaveOutcome::Partial);
    EXPECT_FALSE(session.hasPendingOperations(other.source));
    EXPECT_FALSE(session.sets().add(lesson.set(), other.source));
    EXPECT_FALSE(session.sets().setOf(other.source));
    EXPECT_EQ(session.recoveryPath(other.source), record); // It can still be finished.
    EXPECT_FALSE(session.sets().isModified(lesson.set()));
}

TEST(WorkspaceSets, RemovingIsASeparateStepThatTheFileDoesNotHaveYet)
{
    Lesson lesson;
    auto& session = lesson.session;
    auto& sets = session.sets();
    const auto linked = lesson.source(Linked);
    EXPECT_FALSE(sets.remove(linked)); // It has a view.
    lesson.setMass(lesson.document(Linked), 3);
    session.hideDocument(lesson.document(Linked));
    EXPECT_FALSE(sets.remove(linked)); // It has changes.
    ASSERT_TRUE(sets.remove(linked, WorkspaceDiscard::Confirmed));
    EXPECT_THROW(std::ignore = session.document(lesson.document(Linked)), motrack::ProjectError);
    const auto changes = sets.changes(lesson.set());
    EXPECT_TRUE(changes.membership);
    EXPECT_TRUE(changes.documents.empty());
    EXPECT_TRUE(sets.isModified(lesson.set()));
    EXPECT_EQ(readAll(lesson.path), setFileBytes());
    // All members of a group go together.
    const auto group = lesson.source(FirstMember);
    session.hideDocument(lesson.document(SecondMember));
    ASSERT_TRUE(sets.remove(group));
    ASSERT_TRUE(sets.remove(lesson.source(Hidden)));
    session.hideDocument(lesson.document(Stored));
    EXPECT_FALSE(sets.remove(lesson.source(Stored), WorkspaceDiscard::Confirmed)); // A file needs at least one.
    const auto other = lesson.openOther();
    EXPECT_THROW(std::ignore = sets.remove(other.source), motrack::ProjectError);
}

TEST(WorkspaceSets, TheDamagedFileStaysProtectedWithoutItsSources)
{
    Lesson lesson(withDamagedGroup());
    auto& sets = lesson.session.sets();
    const auto other = lesson.openOther();
    ASSERT_TRUE(sets.add(lesson.set(), other.source));
    lesson.hideAll();
    for (const auto& source : lesson.opened.sources)
    {
        EXPECT_TRUE(sets.remove(source.source));
    }
    EXPECT_EQ(motrack::checkDestination(lesson.path), DestinationCheck::Protected);
    EXPECT_EQ(sets.stopped(lesson.set()).size(), 1U);
}

TEST(WorkspaceSets, ASetHasNoMoreSourcesThanAFile)
{
    Lesson lesson;
    auto& sets = lesson.session.sets();
    const auto file = setFixture("linked-images.trk");
    const auto document = motrack::importTrackerDocument(file);
    const auto open = [&]
    {
        auto incoming = std::make_unique<motrack::DocumentSession>();
        incoming->replace(motrack::WorkspaceDocument(document), file);
        return lesson.session.addDocument(incoming, file, WorkspaceActivation::KeepCurrent).source;
    };
    while (sets.sources(lesson.set()).size() < static_cast<std::size_t>(motrack::MAX_ENVELOPE_SOURCES))
    {
        ASSERT_TRUE(sets.add(lesson.set(), open()));
    }
    const auto last = open();
    EXPECT_FALSE(sets.add(lesson.set(), last));
    EXPECT_FALSE(sets.setOf(last));
}

TEST(WorkspaceSets, CancellingASourceCancelsTheSaveOfItsSet)
{
    Lesson lesson;
    const auto request = lesson.session.sets().beginSave(lesson.set());
    ASSERT_TRUE(request);
    lesson.session.cancelSourceWork(lesson.source(Linked));
    EXPECT_TRUE(request->operation.cancelled->load());
}

// ---- Closing

TEST(WorkspaceSets, ClosingAsksOnceAndLosesNothingElse)
{
    Lesson lesson;
    auto& session = lesson.session;
    auto& sets = session.sets();
    std::ignore = lesson.openOther(WorkspaceActivation::KeepCurrent);
    lesson.setMass(lesson.document(Hidden), 4); // Without a view.
    lesson.setMass(lesson.document(Linked), 4);
    session.hideDocument(lesson.document(SecondMember));
    session.hideDocument(lesson.document(Stored));
    EXPECT_TRUE(sets.isLastView(lesson.document(Linked)));
    EXPECT_FALSE(sets.isLastView(lesson.document(Stored)));
    const auto asked = sets.changes(lesson.set());
    EXPECT_EQ(asked.documents, (std::vector{lesson.document(Linked), lesson.document(Hidden)}));
    EXPECT_FALSE(sets.release(lesson.set(), asked)); // It still has a view.
    session.hideDocument(lesson.document(Linked));
    EXPECT_FALSE(sets.release(lesson.set()));

    // An edit after the question, also one to an experiment that had changes before.
    lesson.setMass(lesson.document(Hidden), 5);
    EXPECT_FALSE(sets.release(lesson.set(), asked));
    ASSERT_TRUE(sets.release(lesson.set(), sets.changes(lesson.set())));
    EXPECT_TRUE(sets.sets().empty());
    EXPECT_EQ(session.sources().size(), 1U);
    EXPECT_EQ(session.files()->check(lesson.path), SessionFile::Original); // Until the session ends.
    EXPECT_EQ(readAll(lesson.path), setFileBytes());
}

TEST(WorkspaceSets, ClosingASetWithoutChangesNeedsNoAnswer)
{
    Lesson lesson;
    lesson.hideAll();
    const auto job = lesson.session.beginJob(lesson.document(Hidden), motrack::WorkspaceJob::AutoTrack);
    EXPECT_TRUE(lesson.session.sets().release(lesson.set()));
    EXPECT_TRUE(job.cancelled->load());
    EXPECT_TRUE(lesson.session.sources().empty());
}

} // namespace
