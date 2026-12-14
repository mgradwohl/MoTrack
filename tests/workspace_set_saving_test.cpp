// Saving the set of sources of one version-8 file (#468): only what the file surely has is marked as saved, no source is
// lost, and a copy changes nothing in the session.

#include "filesystem_path.hpp"
#include "native_set_fixture.hpp"
#include "native_set_input.hpp"
#include "native_set_save.hpp"
#include "paired_save.hpp"
#include "protected_originals.hpp"
#include "reduced_documents.hpp"
#include "replacement_calls.hpp"
#include "save_observation.hpp"
#include "session_files.hpp"
#include "stored_media.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"
#include "workspace_session.hpp"
#include "workspace_sets.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

using namespace motrack::test;
using motrack::NativeSaveOutcome;
using motrack::NativeSaveRefusal;
using motrack::NativeSaveReport;
using motrack::NativeWriteFailure;
using motrack::OpenedSet;
using motrack::SaveOutcome;
using motrack::SessionFile;
using motrack::SetSaveOptions;
using motrack::SetSaveRequest;
using motrack::WorkspaceActivation;
using motrack::WorkspaceDiscard;
using motrack::WorkspaceSession;
using motrack::detail::CallAnswer;

/// A session with one project, whose saves use the calls of the test.
struct Saving
{
    explicit Saving(const QByteArray& bytes = setFileBytes(), const motrack::detail::SourceReading& reading = {})
    {
        writeAll(path, bytes);
        opened = open(path, reading);
    }

    QTemporaryDir folder;
    QString base = QFileInfo(folder.path()).canonicalFilePath();
    QString path = base + "/Lesson.motrack";
    QString elsewhere = base + "/Elsewhere.motrack";
    HookedCalls calls;
    std::unique_ptr<WorkspaceSession> owner = std::make_unique<WorkspaceSession>();
    WorkspaceSession& session = *owner;
    motrack::WorkspaceSets& sets = session.sets();
    OpenedSet opened;

    OpenedSet open(const QString& file, const motrack::detail::SourceReading& reading = {})
    {
        auto prepared = motrack::detail::prepareNativeSet(file, reading, nullptr, session.files());
        return sets.adopt(prepared);
    }
    /// Another project with a file of its own.
    WorkspaceSession::OpenedSource openOther()
    {
        const auto file = setFixture("linked-images.trk");
        auto document = motrack::importTrackerDocument(file);
        motrack::retainWorkspaceMediaLocations(document, file);
        auto incoming = std::make_unique<motrack::DocumentSession>();
        incoming->replace(std::move(document), file, motrack::DocumentSourceKind::Project, motrack::readSourceTarget(file, file));
        return session.addDocument(incoming, file, WorkspaceActivation::KeepCurrent);
    }

    /// Only with all sources.
    [[nodiscard]] QUuid document(int number) const
    {
        static const std::vector<std::pair<std::size_t, std::size_t>> places{{0, 0}, {0, 0}, {0, 1}, {2, 0}, {1, 0}, {3, 0}};
        const auto& [source, member] = places.at(static_cast<std::size_t>(number));
        return opened.sources.at(source).documents.at(member);
    }
    void setMass(QUuid document, double mass)
    {
        ASSERT_TRUE(session.history(document).setPointMassValue(session.project(document), 0, mass));
    }

    SetSaveRequest begin(SetSaveOptions options = {})
    {
        auto request = sets.beginSave(opened.set, std::move(options));
        if (!request)
        {
            throw std::runtime_error("The save did not begin.");
        }
        return *std::move(request);
    }
    NativeSaveReport write(const SetSaveRequest& request, const QString& to)
    {
        return motrack::detail::writeNativeSet(request, to, {}, calls);
    }
    SaveOutcome save(NativeSaveOutcome expected, SetSaveOptions options = {})
    {
        const auto request = begin(std::move(options));
        const auto report = write(request, path);
        EXPECT_EQ(report.outcome, expected) << (report.problem ? report.problem->message : "");
        return sets.completeSave(request, path, report);
    }
    void failConfirmation()
    {
        calls.answer = [](const CallEvent& event) -> std::optional<CallAnswer>
        {
            return event.call == Call::SyncFolder ? std::optional(HookedCalls::failure()) : std::nullopt;
        };
    }
    /// Only the replacement itself, and not the tries with small files before it.
    void failReplacement()
    {
        calls.answer = [this](const CallEvent& event) -> std::optional<CallAnswer>
        {
            const bool renames = event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName;
            return renames && event.path == path ? std::optional(HookedCalls::failure()) : std::nullopt;
        };
    }
    [[nodiscard]] bool unconfirmed() const
    {
        return sets.changes(opened.set).unconfirmed;
    }
    [[nodiscard]] std::size_t fileCount() const
    {
        return static_cast<std::size_t>(QDir(base).entryList(QDir::Files).size());
    }
};

double massIn(const WorkspaceSession& session, QUuid document)
{
    return reduced(session.document(document).project).pointMasses.front().mass;
}

/// The bytes of the only stored media of an experiment, from the file that the session names.
QByteArray storedBytes(const WorkspaceSession& session, QUuid document)
{
    const auto stored = session.storedMedia(document);
    if (!stored)
    {
        return "(none)";
    }
    const std::vector expected{stored->references.at(0).media};
    const auto opened = motrack::openStoredMedia(stored->projectFile, stored->saveId, expected);
    return opened.state == motrack::StoredMediaState::SameVersion ? opened.media.at(0)->readAll() : "(not the same version)";
}

// ---- A good save

TEST(WorkspaceSetSaving, SavesAllSourcesAlsoHiddenOnes)
{
    Saving saving;
    auto& session = saving.session;
    saving.setMass(saving.document(Hidden), 11);
    saving.setMass(saving.document(FirstMember), 12);
    saving.setMass(saving.document(Stored), 13);
    session.hideDocument(saving.document(Linked));
    session.showDocument(saving.document(SecondMember));
    const auto before = session.storedMedia(saving.document(Stored));
    const auto saveId = saving.sets.saveId(saving.opened.set);

    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    EXPECT_FALSE(saving.sets.isModified(saving.opened.set));
    EXPECT_FALSE(saving.sets.changes(saving.opened.set).any());
    EXPECT_NE(saving.sets.saveId(saving.opened.set), saveId);
    // The readers must open the media again, in the new file.
    EXPECT_NE(session.storedMedia(saving.document(Stored)), before);
    EXPECT_EQ(storedBytes(session, saving.document(Stored)), storedPicture());
    EXPECT_EQ(storedBytes(session, saving.document(Hidden)), storedPicture());
    EXPECT_EQ(session.storedMedia(saving.document(Stored))->references.front().index,
              session.storedMedia(saving.document(Hidden))->references.front().index); // It is stored once.

    WorkspaceSession again;
    auto prepared = motrack::prepareNativeSet(saving.path);
    EXPECT_EQ(prepared.saveId, saving.sets.saveId(saving.opened.set));
    EXPECT_TRUE(prepared.stopped.empty());
    const auto opened = again.sets().adopt(prepared);
    ASSERT_EQ(opened.sources.size(), 4U);
    EXPECT_EQ(again.tabs(), (std::vector{opened.sources[0].documents[1], opened.sources[1].documents[0]}));
    EXPECT_EQ(again.activeDocument(), opened.sources[0].documents[1]);
    EXPECT_EQ(massIn(again, opened.sources[0].documents[0]), 12);
    EXPECT_EQ(massIn(again, opened.sources[1].documents[0]), 13);
    EXPECT_EQ(massIn(again, opened.sources[3].documents[0]), 11);

    // Undo goes on, and a second save in the same session is no conflict.
    ASSERT_TRUE(session.history(saving.document(Hidden)).undo(session.project(saving.document(Hidden))));
    EXPECT_TRUE(saving.sets.isModified(saving.opened.set));
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    EXPECT_EQ(saving.fileCount(), 1U);
}

TEST(WorkspaceSetSaving, TheExperimentsKeepTheirIds)
{
    Saving saving;
    const auto first = saving.begin();
    std::vector<QUuid> ids;
    for (const auto& source : first.content.sources)
    {
        std::ranges::transform(source.experiments, std::back_inserter(ids), &motrack::SetExperiment::id);
    }
    EXPECT_EQ(ids, (std::vector{numbered(FirstMember), numbered(SecondMember), numbered(Stored), numbered(Linked), numbered(Hidden)}));
    EXPECT_EQ(first.content.sources.front().groupId, numbered(0));
    EXPECT_EQ(first.content.view.shown, (std::vector{numbered(SecondMember), numbered(Stored), numbered(Linked)}));
    EXPECT_EQ(first.content.view.selected, numbered(Stored));
    EXPECT_EQ(saving.sets.completeSave(first, saving.path, {}), SaveOutcome::Failed);

    // An added one gets an ID, and keeps it also if the save fails.
    const auto other = saving.openOther();
    ASSERT_TRUE(saving.sets.add(saving.opened.set, other.source));
    const auto idOf = [&](const SetSaveRequest& request)
    {
        return request.content.sources.at(3).experiments.front().id;
    };
    const auto second = saving.begin();
    EXPECT_EQ(second.content.sources.at(3).source, other.source); // After the sources with a tab, before the hidden one.
    EXPECT_FALSE(idOf(second).isNull());
    EXPECT_EQ(saving.sets.completeSave(second, saving.path, {}), SaveOutcome::Failed);
    const auto third = saving.begin();
    EXPECT_EQ(idOf(third), idOf(second));
    const auto report = saving.write(third, saving.path);
    EXPECT_EQ(saving.sets.completeSave(third, saving.path, report), SaveOutcome::Saved);
    EXPECT_FALSE(saving.sets.isModified(saving.opened.set));
    EXPECT_EQ(motrack::prepareNativeSet(saving.path).sources.size(), 5U);
}

/// It has everything of that experiment, so it can take the place of its file. Another project still cannot.
TEST(WorkspaceSetSaving, TheSetCanBeSavedToTheFormerFileOfItsMember)
{
    Saving saving;
    const auto other = saving.openOther();
    const auto own = other.documents.front();
    const auto file = saving.base + "/Own.motrack";
    const auto first = saving.session.beginSave(own);
    ASSERT_TRUE(first);
    ASSERT_EQ(saving.session.completeSave(*first, file, motrack::writeWorkspaceNative(*first, file)), SaveOutcome::Saved);
    const auto early = saving.begin();
    EXPECT_EQ(saving.write(early, file).refusal, NativeSaveRefusal::SessionFile);
    EXPECT_EQ(saving.sets.completeSave(early, file, {}), SaveOutcome::Failed);

    ASSERT_TRUE(saving.sets.add(saving.opened.set, other.source));
    EXPECT_EQ(saving.session.files()->check(file), SessionFile::SaveTarget); // A copy of media still stays away from it.
    const auto request = saving.begin({.consent = {}, .nameChosen = true});
    const auto report = saving.write(request, file);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_EQ(saving.sets.completeSave(request, file, report), SaveOutcome::Saved);
    EXPECT_EQ(motrack::prepareNativeSet(file).sources.size(), 5U);
}

TEST(WorkspaceSetSaving, AGroupThatWasOpenBeforeTakesNoIdFromTheSet)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("Lesson.motrack");
    writeAll(path, setFileBytes());
    WorkspaceSession session;
    auto same = std::make_unique<motrack::ArchiveGroupSession>();
    same->replace(twoMembers(numbered(0), numbered(FirstMember), numbered(SecondMember)),
                  setFixture("multitab-images.trz"),
                  motrack::ArchiveGroupSource::Tracker);
    const auto before = session.addGroup(same);
    auto prepared = motrack::prepareNativeSet(path, nullptr, session.files());
    const auto opened = session.sets().adopt(prepared);
    ASSERT_TRUE(session.sets().add(opened.set, before.source));
    const auto request = session.sets().beginSave(opened.set);
    ASSERT_TRUE(request);
    int found = 0;
    for (const auto& source : request->content.sources)
    {
        if (source.source == opened.sources.at(0).source)
        {
            ++found;
            EXPECT_EQ(source.groupId, numbered(0));
            EXPECT_EQ(source.experiments.at(0).id, numbered(FirstMember));
        }
        else if (source.source == before.source)
        {
            ++found;
            EXPECT_NE(source.groupId, numbered(0));
            EXPECT_FALSE(source.groupId.isNull());
            EXPECT_NE(source.experiments.at(0).id, numbered(FirstMember));
        }
    }
    EXPECT_EQ(found, 2);
}

// ---- What happens during a save

TEST(WorkspaceSetSaving, AnEditDuringTheSaveStaysUnsaved)
{
    for (const int number : {FirstMember, Stored, Hidden})
    {
        SCOPED_TRACE(number);
        Saving saving;
        saving.setMass(saving.document(Linked), 4);
        const auto request = saving.begin();
        const auto report = saving.write(request, saving.path);
        saving.setMass(saving.document(number), 21);
        EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Stale);
        const auto changes = saving.sets.changes(saving.opened.set);
        EXPECT_EQ(changes.documents, std::vector{saving.document(number)}); // The others are saved.
        EXPECT_FALSE(changes.membership);
        EXPECT_FALSE(changes.unconfirmed);
        EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    }
}

TEST(WorkspaceSetSaving, AnAddedOrRemovedSourceDuringTheSaveStaysUnsaved)
{
    Saving saving;
    const auto other = saving.openOther();
    auto request = saving.begin();
    ASSERT_TRUE(saving.sets.add(saving.opened.set, other.source));
    auto report = saving.write(request, saving.path);
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Stale);
    auto changes = saving.sets.changes(saving.opened.set);
    EXPECT_TRUE(changes.membership);
    EXPECT_EQ(changes.documents, other.documents);
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);

    request = saving.begin();
    ASSERT_TRUE(saving.sets.remove(saving.opened.sources[3].source));
    report = saving.write(request, saving.path);
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Stale);
    changes = saving.sets.changes(saving.opened.set);
    EXPECT_TRUE(changes.membership);
    EXPECT_TRUE(changes.documents.empty());
    EXPECT_EQ(motrack::prepareNativeSet(saving.path).sources.size(), 5U);
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    EXPECT_EQ(motrack::prepareNativeSet(saving.path).sources.size(), 4U);
}

TEST(WorkspaceSetSaving, ASetWithAPendingSaveIsNotClosed)
{
    Saving saving;
    const auto first = saving.begin();
    const auto second = saving.begin();
    EXPECT_FALSE(saving.sets.beginSave(saving.opened.set)); // Not more than two.
    EXPECT_FALSE(saving.sets.beginCopy());
    while (!saving.session.tabs().empty())
    {
        saving.session.hideDocument(saving.session.tabs().front());
    }
    EXPECT_FALSE(saving.sets.release(saving.opened.set));
    EXPECT_TRUE(saving.session.hasPendingOperations(saving.opened.sources[1].source));
    EXPECT_EQ(saving.sets.completeSave(first, saving.path, {}), SaveOutcome::Failed);
    EXPECT_EQ(saving.sets.completeSave(first, saving.path, {}), SaveOutcome::Replaced); // Only once.
    EXPECT_EQ(saving.sets.completeSave(second, saving.path, {}), SaveOutcome::Failed);
    EXPECT_TRUE(saving.sets.release(saving.opened.set));
}

TEST(WorkspaceSetSaving, AnOlderSaveThatEndsLaterChangesNothing)
{
    Saving saving;
    const auto older = saving.begin();
    const auto oldReport = saving.write(older, saving.path);
    ASSERT_EQ(oldReport.outcome, NativeSaveOutcome::Saved);
    saving.setMass(saving.document(Stored), 31);
    const auto newer = saving.begin();
    const auto newReport = saving.write(newer, saving.path);
    ASSERT_EQ(newReport.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(saving.sets.completeSave(newer, saving.path, newReport), SaveOutcome::Saved);
    const auto saveId = saving.sets.saveId(saving.opened.set);
    EXPECT_EQ(saving.sets.completeSave(older, saving.path, oldReport), SaveOutcome::Superseded);
    EXPECT_FALSE(saving.sets.isModified(saving.opened.set));
    EXPECT_EQ(saving.sets.saveId(saving.opened.set), saveId);
    EXPECT_EQ(storedBytes(saving.session, saving.document(Stored)), storedPicture());
}

TEST(WorkspaceSetSaving, TheMediaIsReadFromTheNewestOfTwoSaves)
{
    Saving saving;
    const auto first = saving.begin();
    const auto second = saving.begin();
    const auto firstReport = saving.write(first, saving.path);
    const auto secondReport = saving.write(second, saving.path);
    EXPECT_EQ(saving.sets.completeSave(first, saving.path, firstReport), SaveOutcome::Saved);
    EXPECT_EQ(saving.sets.completeSave(second, saving.path, secondReport), SaveOutcome::Saved);
    EXPECT_EQ(storedBytes(saving.session, saving.document(Stored)), storedPicture());
    EXPECT_EQ(saving.session.storedMedia(saving.document(Stored))->saveId, saving.sets.saveId(saving.opened.set));
}

TEST(WorkspaceSetSaving, AMemberThatJoinsItsGroupIsSavedWithTheSet)
{
    Saving saving;
    const auto group = saving.opened.sources[0].source;
    // The fixture has both members, so this group begins with one of them.
    motrack::NativeSave save;
    save.destination = saving.elsewhere;
    auto one = twoMembers(numbered(10), numbered(11), numbered(12));
    one.members.pop_back();
    save.sources.emplace_back(motrack::GroupToSave{.group = std::move(one), .inside = {}});
    std::ignore = motrack::saveNativeFile(std::move(save));
    const auto opened = saving.open(saving.elsewhere);
    const auto archive = saving.session.document(opened.sources.at(0).documents.at(0)).archivePayload;
    auto document = motrack::importTrackerDocument(archive->projectPath("second.trk"));
    archive->resolveMedia(document.project, "second.trk");
    document.archivePayload = archive;
    document.archiveMember = "second.trk";
    auto incoming = std::make_unique<motrack::DocumentSession>();
    const auto file = setFixture("multitab-images.trz");
    incoming->replace(std::move(document), file, motrack::DocumentSourceKind::Project, motrack::readSourceTarget(file, file));
    // It was saved as a pair before, which a set never does.
    EXPECT_EQ(incoming->completePairedSave(incoming->saveCheckpoint(),
                                           {.status = motrack::PairedSaveStatus::Saved,
                                            .standardPath = saving.base + "/pair.trz",
                                            .nativePath = saving.base + "/pair.motrack",
                                            .standardCurrent = true,
                                            .nativeCurrent = true,
                                            .observation = motrack::nextSaveObservation()}),
              SaveOutcome::Saved);
    ASSERT_TRUE(incoming->requiresPairedSave());
    const auto added = saving.session.appendMember(opened.sources.at(0).source, incoming);
    EXPECT_TRUE(saving.sets.changes(opened.set).membership);
    EXPECT_FALSE(saving.session.requiresPairedSave(opened.sources.at(0).source));
    EXPECT_TRUE(saving.session.standardSavePath(opened.sources.at(0).source).isEmpty());
    EXPECT_FALSE(saving.session.isModified(group));
    // The session still knows which files it has opened, so it does not take any other file for one of them.
    const auto unused = saving.base + "/Unused.motrack";
    writeAll(unused, "Another file.");
    EXPECT_EQ(saving.session.files()->check(unused), SessionFile::None);
    EXPECT_EQ(saving.session.files()->check(saving.elsewhere), SessionFile::Original);
    const auto request = saving.sets.beginSave(opened.set);
    ASSERT_TRUE(request);
    const auto report = saving.write(*request, saving.elsewhere);
    EXPECT_EQ(saving.sets.completeSave(*request, saving.elsewhere, report), SaveOutcome::Saved);
    EXPECT_EQ(motrack::prepareNativeSet(saving.elsewhere).sources.at(0).experiments.size(), 2U);
    EXPECT_EQ(saving.session.activeDocument(), added);
    // It also stays the selected tab of its set while another project is active.
    saving.session.showDocument(saving.document(Stored));
    const auto again = saving.sets.beginSave(opened.set);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->content.view.selected, again->content.sources.at(0).experiments.at(1).id);
}

TEST(WorkspaceSetSaving, TheSelectedTabIsRememberedWhileAnotherProjectIsActive)
{
    Saving saving;
    const auto other = saving.openOther();
    saving.session.showDocument(saving.document(SecondMember));
    saving.session.showDocument(other.documents.front());
    const auto request = saving.begin();
    EXPECT_EQ(request.content.view.selected, numbered(SecondMember));
}

TEST(WorkspaceSetSaving, TheTabThatReplacesAHiddenOneIsRememberedToo)
{
    Saving saving;
    const auto other = saving.openOther();
    saving.session.showDocument(saving.document(Stored));
    saving.session.hideDocument(saving.document(Stored));
    ASSERT_EQ(saving.session.activeDocument(), saving.document(Linked)); // The next tab, and not the first one of the set.
    saving.session.showDocument(other.documents.front());
    const auto request = saving.begin();
    ASSERT_EQ(request.content.view.shown.size(), 2U);
    ASSERT_NE(request.content.view.shown.front(), numbered(Linked));
    EXPECT_EQ(request.content.view.selected, numbered(Linked));
}

// ---- Media

TEST(WorkspaceSetSaving, MediaThatWasLeftOutStaysNamed)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("left.motrack");
    motrack::NativeSave save;
    save.destination = path;
    const auto record = motrack::mediaLeftOut(recordOf(storedPicture()));
    save.media.emplace_back(motrack::MediaLeftOut{.record = record});
    save.sources.emplace_back(withStoredPicture(Stored));
    ASSERT_EQ(motrack::saveNativeFile(std::move(save)).outcome, NativeSaveOutcome::Saved);
    Saving saving(readAll(path));
    const auto document = saving.opened.sources.at(0).documents.at(0);
    for (int i = 0; i < 2; ++i)
    {
        EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
        const auto& media = saving.session.storedMedia(document)->references.at(0).media;
        EXPECT_TRUE(media.record.missing);
        EXPECT_EQ(media.record.digest, record.digest);
        EXPECT_EQ(media.name, "picture.png");
    }
}

TEST(WorkspaceSetSaving, AGroupCanHaveStoredMedia)
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("group.motrack");
    writeAll(folder.filePath("picture.png"), storedPicture());
    auto group = twoMembers(numbered(0), numbered(1), numbered(2));
    motrack::GroupToSave source{.group = {}, .inside = {}};
    for (auto& member : group.members)
    {
        const auto count = member.document.project.media().references.size();
        ASSERT_GT(count, 0U);
        member.document.project =
            motrack::model::resolveArchiveMedia(std::move(member.document.project), std::vector<std::string>(count, "picture.png"));
        source.inside.emplace_back(std::vector<motrack::StoredReference>(count, {.media = 0, .name = "picture.png"}));
    }
    source.group = std::move(group);
    motrack::NativeSave save;
    save.destination = path;
    save.media.emplace_back(motrack::LocalMedia{.path = folder.filePath("picture.png")});
    save.sources.emplace_back(std::move(source));
    motrack::NativeSaveOptions options;
    options.writing.checkLocal = [](int, const QString&, QFileDevice&)
    {
        return motrack::LocalMediaAnswer::Same;
    };
    const auto written = motrack::saveNativeFile(std::move(save), options);
    ASSERT_EQ(written.outcome, NativeSaveOutcome::Saved) << (written.problem ? written.problem->message : "");

    Saving saving(readAll(path));
    writeAll(saving.base + "/picture.png", "Another picture.");
    for (const auto member : saving.opened.sources.at(0).documents)
    {
        EXPECT_EQ(storedBytes(saving.session, member), storedPicture());
        const auto found =
            motrack::workspaceMediaPath(saving.session.document(member), saving.session.mediaProjectPath(member), "picture.png");
        EXPECT_FALSE(QFileInfo::exists(found)) << found.toStdString();
        EXPECT_TRUE(saving.session.document(member).mediaLocations.value("picture.png").startsWith(saving.path + "/media/"));
    }
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    EXPECT_EQ(storedBytes(saving.session, saving.opened.sources.at(0).documents.at(1)), storedPicture());
}

TEST(WorkspaceSetSaving, AfterSaveAsToAnotherFolderTheMediaIsStillFound)
{
    Saving saving;
    const auto pathOf = [&](int number, const std::string& reference)
    {
        const auto document = saving.document(number);
        return motrack::workspaceMediaPath(saving.session.document(document), saving.session.mediaProjectPath(document), reference);
    };
    const auto reference = saving.session.project(saving.document(Linked)).media().references.at(0);
    const auto linked = pathOf(Linked, reference);
    EXPECT_TRUE(QFileInfo::exists(linked)) << linked.toStdString();
    ASSERT_TRUE(QDir(saving.base).mkdir("other"));
    const auto target = saving.base + "/other/Lesson.motrack";
    writeAll(saving.base + "/other/picture.png", "Another picture.");
    const auto request = saving.begin({.nameChosen = true});
    const auto report = saving.write(request, target);
    EXPECT_EQ(saving.sets.completeSave(request, target, report), SaveOutcome::Saved);
    EXPECT_EQ(pathOf(Linked, reference), linked);
    EXPECT_FALSE(QFileInfo::exists(pathOf(Stored, "picture.png"))) << pathOf(Stored, "picture.png").toStdString();
    EXPECT_TRUE(saving.session.document(saving.document(Stored)).mediaLocations.value("picture.png").startsWith(target + "/media/"));
    auto prepared = motrack::prepareNativeSet(target);
    WorkspaceSession again;
    const auto opened = again.sets().adopt(prepared);
    const auto document = opened.sources.at(2).documents.at(0);
    const auto after = again.project(document).media().references.at(0);
    EXPECT_EQ(motrack::workspaceMediaPath(again.document(document), again.mediaProjectPath(document), after), linked);
}

/// The folder was found when the project was opened. After a save, this must not depend on the name again.
TEST(WorkspaceSetSaving, LinkedMediaIsFoundWithoutTheNameThatTheProjectWasOpenedBy)
{
    Saving saving;
    const auto folder = saving.base + "/videos";
    const auto link = saving.base + "/link";
    ASSERT_TRUE(QDir(saving.base).mkpath("videos/images"));
    ASSERT_TRUE(QFile::copy(setFixture("linked-images.trk"), folder + "/project.trk"));
    const QDir images(setFixture("images"));
    for (const auto& name : images.entryList(QDir::Files))
    {
        ASSERT_TRUE(QFile::copy(images.filePath(name), folder + "/images/" + name));
    }
    std::error_code error;
    std::filesystem::create_directory_symlink(motrack::toFilesystemPath(folder), motrack::toFilesystemPath(link), error);
    if (error)
    {
        GTEST_SKIP() << "This user cannot make links here.";
    }
    const auto file = link + "/project.trk";
    auto project = motrack::importTrackerDocument(file);
    motrack::retainWorkspaceMediaLocations(project, file);
    auto incoming = std::make_unique<motrack::DocumentSession>();
    incoming->replace(std::move(project), file);
    const auto other = saving.session.addDocument(incoming, file);
    ASSERT_TRUE(saving.sets.add(saving.opened.set, other.source));
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    ASSERT_TRUE(std::filesystem::remove(motrack::toFilesystemPath(link)));
    const auto document = other.documents.front();
    const auto reference = saving.session.project(document).media().references.at(0);
    const auto found = motrack::workspaceMediaPath(saving.session.document(document), saving.session.mediaProjectPath(document), reference);
    EXPECT_TRUE(QFileInfo::exists(found)) << found.toStdString();
}

// ---- Saves that did not work, or that nobody can be sure of

TEST(WorkspaceSetSaving, AFailedOrCancelledSaveMarksNothing)
{
    Saving saving;
    saving.setMass(saving.document(Hidden), 5);
    const auto before = saving.sets.changes(saving.opened.set);
    const auto stored = saving.session.storedMedia(saving.document(Stored));
    saving.failReplacement();
    EXPECT_EQ(saving.save(NativeSaveOutcome::Failed), SaveOutcome::Failed);
    saving.calls.answer = {};
    auto request = saving.begin();
    request.operation.cancelled->store(true);
    auto report = saving.write(request, saving.path);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Cancelled);
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Failed);
    // Also while the stored media is opened. What is wrong with that file does not matter any more.
    writeAll(saving.path, "Somebody else's file.");
    request = saving.begin();
    request.operation.cancelled->store(true);
    report = saving.write(request, saving.path);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Cancelled) << (report.problem ? report.problem->message : "");
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Failed);
    writeAll(saving.path, setFileBytes());
    EXPECT_EQ(saving.sets.changes(saving.opened.set), before);
    EXPECT_EQ(saving.session.storedMedia(saving.document(Stored)), stored);
    EXPECT_EQ(readAll(saving.path), setFileBytes());
    EXPECT_EQ(saving.fileCount(), 1U);
}

TEST(WorkspaceSetSaving, AChangedFileNeedsConsent)
{
    Saving saving;
    saving.setMass(saving.document(Hidden), 5);
    writeAll(saving.path, "Somebody else's file.");
    auto request = saving.begin();
    auto report = saving.write(request, saving.path);
    // The stored media was in this file only.
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
    EXPECT_FALSE(report.replaced());
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Failed);
    EXPECT_EQ(readAll(saving.path), "Somebody else's file.");

    // Another version that still has the media.
    writeAll(saving.path, setFileBytes());
    {
        Saving other;
        other.setMass(other.document(Linked), 77);
        ASSERT_EQ(other.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
        writeAll(saving.path, readAll(other.path));
    }
    const auto foreign = readAll(saving.path);
    request = saving.begin();
    report = saving.write(request, saving.path);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Conflict);
    ASSERT_TRUE(report.conflict);
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Failed);
    EXPECT_TRUE(saving.sets.isModified(saving.opened.set));
    EXPECT_EQ(readAll(saving.path), foreign);
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved, {.consent = {*report.conflict}}), SaveOutcome::Saved);
}

TEST(WorkspaceSetSaving, ADriveThatCannotConfirmKeepsTheFileAndTheMark)
{
    Saving saving;
    saving.failConfirmation();
    EXPECT_EQ(saving.save(NativeSaveOutcome::SavedNotConfirmed), SaveOutcome::Stale);
    EXPECT_NE(readAll(saving.path), setFileBytes());
    const auto changes = saving.sets.changes(saving.opened.set);
    EXPECT_TRUE(changes.unconfirmed);
    EXPECT_TRUE(changes.any());
    EXPECT_TRUE(changes.documents.empty());
    EXPECT_FALSE(changes.membership);
    EXPECT_TRUE(saving.session.isModified(saving.opened.sources[2].source));
    EXPECT_EQ(storedBytes(saving.session, saving.document(Stored)), storedPicture()); // From the new file.
    // A save that fails says nothing about it, and the next confirmed one ends it.
    saving.failReplacement();
    EXPECT_EQ(saving.save(NativeSaveOutcome::Failed), SaveOutcome::Failed);
    EXPECT_TRUE(saving.unconfirmed());
    saving.calls.answer = {};
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    EXPECT_FALSE(saving.unconfirmed());
}

TEST(WorkspaceSetSaving, AnUnclearSaveStaysUnsavedUntilALaterOne)
{
    Saving saving;
    const auto older = saving.begin();
    const auto oldReport = saving.write(older, saving.path);
    ASSERT_EQ(oldReport.outcome, NativeSaveOutcome::Saved);
    const auto written = readAll(saving.path);

    const auto request = saving.begin();
    saving.calls.loseAnswerFor = saving.path;
    saving.calls.after = [&](const CallEvent& event)
    {
        if (event.call == Call::Rename && event.path == saving.path)
        {
            QFile::remove(saving.path);
            // Not writeAll: on Windows the save still has the file open, so this can fail.
            QFile other(saving.path);
            std::ignore = other.open(QIODevice::WriteOnly) && other.write("Something else.") > 0;
        }
    };
    const auto report = saving.write(request, saving.path);
    saving.calls.after = {};
#ifdef Q_OS_WIN
    if (report.outcome != NativeSaveOutcome::Unclear)
    {
        GTEST_SKIP() << "Nobody else can replace the open file there.";
    }
#endif
    ASSERT_EQ(report.outcome, NativeSaveOutcome::Unclear);
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Failed);
    EXPECT_TRUE(saving.unconfirmed());
    // This one was written before, so it does not say what is there now.
    EXPECT_EQ(saving.sets.completeSave(older, saving.path, oldReport), SaveOutcome::Stale);
    EXPECT_TRUE(saving.unconfirmed());
    writeAll(saving.path, written);
    EXPECT_EQ(saving.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
    EXPECT_FALSE(saving.unconfirmed());
}

TEST(WorkspaceSetSaving, AFileThatIsNotAsExpectedIsNotSaved)
{
    Saving saving;
    saving.setMass(saving.document(Hidden), 5);
    const auto request = saving.begin({.nameChosen = true});
    auto report = saving.write(request, saving.elsewhere);
    ASSERT_TRUE(report.replaced());
    report.outcome = NativeSaveOutcome::SavedNotAsExpected; // How it happens is tested with the replacement.
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Failed);
    EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.path);
    const auto changes = saving.sets.changes(saving.opened.set);
    EXPECT_TRUE(changes.unconfirmed);
    EXPECT_EQ(changes.documents, std::vector{saving.document(Hidden)});
    // The media is still read from the old file, which is there.
    EXPECT_EQ(saving.session.storedMedia(saving.document(Stored))->projectFile, saving.path);

    // But not if that file itself was replaced.
    const auto second = saving.begin();
    report = saving.write(second, saving.path);
    ASSERT_TRUE(report.replaced());
    report.outcome = NativeSaveOutcome::SavedNotAsExpected;
    EXPECT_EQ(saving.sets.completeSave(second, saving.path, report), SaveOutcome::Failed);
    EXPECT_EQ(storedBytes(saving.session, saving.document(Stored)), storedPicture());

    // A replacement without an observation is as uncertain.
    const auto third = saving.begin();
    report = saving.write(third, saving.path);
    ASSERT_TRUE(report.replaced());
    report.observation = 0;
    EXPECT_EQ(saving.sets.completeSave(third, saving.path, report), SaveOutcome::Failed);
    EXPECT_TRUE(saving.unconfirmed());
    EXPECT_EQ(saving.sets.changes(saving.opened.set).documents, std::vector{saving.document(Hidden)});
}

TEST(WorkspaceSetSaving, AfterTheSessionACompleteFileIsKept)
{
    Saving saving;
    saving.setMass(saving.document(Hidden), 5);
    const auto request = saving.begin();
    saving.failReplacement();
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Rename && event.path == saving.path)
        {
            saving.owner.reset(); // Now it is too late to cancel.
        }
    };
    const auto report = saving.write(request, saving.path);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
    EXPECT_TRUE(report.temporaryComplete);
    ASSERT_FALSE(report.temporaryFile.isEmpty());
    EXPECT_EQ(motrack::readNativeSources(report.temporaryFile).sources.size(), 4U);
}

// ---- Save As, and damaged files

TEST(WorkspaceSetSaving, SaveAsMovesTheWholeSet)
{
    Saving saving;
    saving.setMass(saving.document(Hidden), 5);
    const auto request = saving.begin({.nameChosen = true});
    const auto report = saving.write(request, saving.elsewhere);
    ASSERT_EQ(report.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
    EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.elsewhere);
    EXPECT_EQ(saving.sets.sourcePath(saving.opened.set), saving.path);
    for (const auto& source : saving.opened.sources)
    {
        EXPECT_EQ(saving.session.nativeSavePath(source.source), saving.elsewhere);
    }
    EXPECT_EQ(readAll(saving.path), setFileBytes());
    EXPECT_NE(saving.session.files()->check(saving.elsewhere), SessionFile::None);
    EXPECT_NE(saving.session.files()->check(saving.path), SessionFile::None);
    // Everything is in the new file, so the old one is not needed.
    ASSERT_TRUE(QFile::remove(saving.path));
    EXPECT_EQ(storedBytes(saving.session, saving.document(Stored)), storedPicture());
    const auto again = saving.begin();
    const auto second = saving.write(again, saving.elsewhere);
    EXPECT_EQ(second.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(saving.sets.completeSave(again, saving.elsewhere, second), SaveOutcome::Saved);
}

TEST(WorkspaceSetSaving, ADamagedFileIsNeverReplacedButTheOthersCanBeSavedElsewhere)
{
    const auto damaged = withDamagedGroup();
    Saving saving(damaged);
    ASSERT_EQ(saving.sets.stopped(saving.opened.set).size(), 1U);
    ASSERT_TRUE(saving.sets.blockingSave(saving.opened.set).empty());
    const auto refused = saving.begin({.nameChosen = true});
    auto report = saving.write(refused, saving.path);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
    EXPECT_EQ(report.refusal, NativeSaveRefusal::Protected);
    EXPECT_EQ(saving.sets.completeSave(refused, saving.path, report), SaveOutcome::Failed);
    EXPECT_EQ(readAll(saving.path), damaged);

    const auto request = saving.begin({.nameChosen = true});
    report = saving.write(request, saving.elsewhere);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
    EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.elsewhere);
    EXPECT_EQ(saving.sets.stopped(saving.opened.set).size(), 1U); // It is still only in the old file.
    EXPECT_EQ(readAll(saving.path), damaged);
    EXPECT_EQ(motrack::checkDestination(saving.path), motrack::DestinationCheck::Protected);
}

motrack::detail::SourceReading withoutSpace()
{
    motrack::detail::SourceReading reading;
    reading.freeSpace = []
    {
        return std::optional<qint64>(0);
    };
    return reading;
}

/// The group of this project could not be read, because the drive was full.
struct Incomplete : Saving
{
    Incomplete() : Saving(setFileBytes(), withoutSpace())
    {
        setMass(edited(), 5);
    }
    [[nodiscard]] QUuid edited() const
    {
        return opened.sources.at(2).documents.at(0);
    }
    /// What the user agrees to.
    [[nodiscard]] SetSaveOptions leaveOut() const
    {
        SetSaveOptions options{.nameChosen = true};
        std::ranges::transform(sets.blockingSave(opened.set), std::back_inserter(options.leaveOut), &motrack::StoppedSource::id);
        return options;
    }
    void expectUnchanged(const motrack::SetChanges& before)
    {
        EXPECT_EQ(sets.changes(opened.set), before);
        EXPECT_EQ(sets.savePath(opened.set), path);
        EXPECT_EQ(sets.stopped(opened.set).size(), 1U);
        EXPECT_THROW(std::ignore = sets.beginSave(opened.set), motrack::UnreadableSourcesError);
        EXPECT_EQ(readAll(path), setFileBytes());
        EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Different); // So it can be opened and saved again.
    }
};

TEST(WorkspaceSetSaving, ASourceThatCouldOnlyNotBeReadStopsTheSave)
{
    Incomplete saving;
    const auto blocking = saving.sets.blockingSave(saving.opened.set);
    ASSERT_EQ(blocking.size(), 1U);
    const auto refuses = [&](std::vector<QUuid> leaveOut)
    {
        try
        {
            std::ignore = saving.sets.beginSave(saving.opened.set, {.nameChosen = true, .leaveOut = std::move(leaveOut)});
        }
        catch (const motrack::UnreadableSourcesError& error)
        {
            EXPECT_EQ(error.sources().size(), 1U);
            return std::string(error.what()).contains("experiment.trk, second.trk");
        }
        return false;
    };
    EXPECT_TRUE(refuses({}));
    // Only for exactly what the user saw, also after the project was opened again.
    EXPECT_TRUE(refuses({QUuid::createUuid()}));
    EXPECT_TRUE(refuses({blocking.front().id, QUuid::createUuid()}));
    const auto again = saving.open(saving.path, withoutSpace());
    EXPECT_TRUE(refuses({saving.sets.blockingSave(again.set).at(0).id}));

    // A copy of everything would miss it too. A copy of one experiment does not.
    EXPECT_EQ(saving.sets.missingForCopy().size(), 2U);
    try
    {
        std::ignore = saving.sets.beginCopy();
        ADD_FAILURE() << "This copy is not complete.";
    }
    catch (const motrack::ProjectError& error)
    {
        EXPECT_TRUE(std::string(error.what()).contains("experiment.trk, second.trk")) << error.what();
    }
    const auto copy = saving.sets.beginCopy(saving.edited());
    ASSERT_TRUE(copy);
    EXPECT_TRUE(saving.sets.completeCopy(*copy));
}

TEST(WorkspaceSetSaving, WithConsentTheOthersAreSavedUnderANewName)
{
    Incomplete saving;
    const auto request = saving.begin(saving.leaveOut());
    auto report = saving.write(request, saving.elsewhere);
    ASSERT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
    report = {}; // Only the session protects the old file now.
    EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.elsewhere);
    EXPECT_TRUE(saving.sets.stopped(saving.opened.set).empty());
    EXPECT_FALSE(saving.sets.isModified(saving.opened.set));
    EXPECT_EQ(motrack::prepareNativeSet(saving.elsewhere).sources.size(), 3U);
    EXPECT_EQ(storedBytes(saving.session, saving.edited()), storedPicture());

    // From now on, the set is complete, and saves to its new file without a question.
    saving.setMass(saving.edited(), 6);
    const auto next = saving.begin();
    const auto nextReport = saving.write(next, saving.elsewhere);
    EXPECT_EQ(saving.sets.completeSave(next, saving.elsewhere, nextReport), SaveOutcome::Saved);
    const auto copy = saving.sets.beginCopy();
    ASSERT_TRUE(copy);
    EXPECT_TRUE(saving.sets.completeCopy(*copy));

    // The old file has the only copy of the group now. Nothing replaces it until the session ends.
    const auto back = saving.begin({.nameChosen = true});
    const auto refused = saving.write(back, saving.path);
    EXPECT_EQ(refused.outcome, NativeSaveOutcome::Refused);
    EXPECT_EQ(refused.refusal, NativeSaveRefusal::Protected);
    EXPECT_EQ(saving.sets.completeSave(back, saving.path, refused), SaveOutcome::Failed);
    while (!saving.session.tabs().empty())
    {
        saving.session.hideDocument(saving.session.tabs().front());
    }
    ASSERT_TRUE(saving.sets.release(saving.opened.set));
    EXPECT_EQ(motrack::checkDestination(saving.path), motrack::DestinationCheck::Protected);
    EXPECT_EQ(saving.session.files()->check(saving.path), SessionFile::Original);
    EXPECT_EQ(readAll(saving.path), setFileBytes());
    saving.owner.reset();
    EXPECT_EQ(motrack::checkDestination(saving.path), motrack::DestinationCheck::Different);
}

TEST(WorkspaceSetSaving, TheConsentIsNeverForTheSameFile)
{
    Incomplete saving;
    const auto before = saving.sets.changes(saving.opened.set);
    const auto expectRefused = [&](const QString& path)
    {
        const auto request = saving.begin(saving.leaveOut());
        const auto report = saving.write(request, path);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
        EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
        ASSERT_TRUE(report.problem);
        EXPECT_TRUE(report.problem->message.contains("experiment.trk, second.trk")) << report.problem->message;
        EXPECT_EQ(saving.sets.completeSave(request, path, report), SaveOutcome::Failed);
    };
    expectRefused(saving.path);
    std::error_code error;
    std::filesystem::create_symlink(motrack::toFilesystemPath(saving.path), motrack::toFilesystemPath(saving.elsewhere), error);
    if (!error)
    {
        expectRefused(saving.elsewhere);
        EXPECT_TRUE(QFile::remove(saving.elsewhere));
    }
    saving.expectUnchanged(before);

    // Also if somebody begins to open the chosen file during the save.
    writeAll(saving.elsewhere, "Another file.");
    std::unique_ptr<motrack::OpeningFile> opening;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Sync && !opening)
        {
            opening = std::make_unique<motrack::OpeningFile>(saving.session.files(), saving.elsewhere);
        }
    };
    const auto request = saving.begin(saving.leaveOut());
    const auto report = saving.write(request, saving.elsewhere);
    EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Failed);
    EXPECT_EQ(readAll(saving.elsewhere), "Another file.");
}

/// #545: a file dialog has asked, but it does not know that another tab uses the file.
TEST(WorkspaceSetSaving, SaveAsNeverReplacesTheFileOfAnotherOpenProject)
{
    Saving saving;
    const auto theirs = saving.base + "/Theirs.motrack";
    writeAll(theirs, setFileBytes());
    const auto other = saving.open(theirs);
    const auto content = readAll(theirs);
    const auto expectRefused = [&](const QString& to, std::optional<QUuid> user)
    {
        SCOPED_TRACE(to.toStdString());
        const auto request = saving.begin({.consent = {}, .nameChosen = true, .leaveOut = {}});
        const auto report = saving.write(request, to);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
        EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
        EXPECT_FALSE(report.replaced());
        ASSERT_TRUE(report.user && report.problem);
        EXPECT_EQ(report.user->source, user);
        EXPECT_EQ(saving.sets.completeSave(request, to, report), SaveOutcome::Failed);
        EXPECT_EQ(readAll(theirs), content);
        EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.path);
    };
    expectRefused(theirs, other.set);
    std::error_code error;
    std::filesystem::create_symlink(motrack::toFilesystemPath(theirs), motrack::toFilesystemPath(saving.elsewhere), error);
    if (!error)
    {
        expectRefused(saving.elsewhere, other.set);
        EXPECT_TRUE(QFile::remove(saving.elsewhere));
    }

    // Somebody is just opening the file, also if that begins during the save.
    writeAll(saving.elsewhere, "Another file.");
    {
        const motrack::OpeningFile opening(saving.session.files(), saving.elsewhere);
        expectRefused(saving.elsewhere, std::nullopt);
    }
    std::unique_ptr<motrack::OpeningFile> late;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Sync && !late)
            late = std::make_unique<motrack::OpeningFile>(saving.session.files(), saving.elsewhere);
    };
    expectRefused(saving.elsewhere, std::nullopt);
    EXPECT_TRUE(late);
    EXPECT_EQ(readAll(saving.elsewhere), "Another file.");
    saving.calls.before = {};
    late.reset();

    // The file is free again when the other project saves elsewhere or is closed.
    for (const auto tab : std::vector(saving.session.tabs()))
        saving.session.hideDocument(tab);
    ASSERT_TRUE(saving.sets.release(other.set));
    const auto request = saving.begin({.consent = {}, .nameChosen = true, .leaveOut = {}});
    const auto report = saving.write(request, theirs);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(saving.sets.completeSave(request, theirs, report), SaveOutcome::Saved);
    const auto again = saving.begin();
    EXPECT_EQ(saving.write(again, theirs).outcome, NativeSaveOutcome::Saved); // Its own file is never refused.
}

/// Two projects get the same new name. The first one has written the file, but its window does not know it yet.
struct Both : Saving
{
    QString theirs = base + "/Theirs.motrack";
    QString chosen = base + "/New.motrack";
    OpenedSet other;

    Both()
    {
        writeAll(theirs, setFileBytes());
        other = open(theirs);
        setMass(opened.sources.front().documents.front(), 41);
        setMass(other.sources.front().documents.front(), 42);
    }
    SetSaveRequest saveAs(const OpenedSet& project)
    {
        auto request = sets.beginSave(project.set, {.consent = {}, .nameChosen = true, .leaveOut = {}});
        if (!request)
            throw std::runtime_error("The save did not begin.");
        return *std::move(request);
    }
};

void expectTaken(const NativeSaveReport& report, QUuid user)
{
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
    EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
    EXPECT_FALSE(report.replaced());
    ASSERT_TRUE(report.user);
    EXPECT_EQ(report.user->source, user);
}

TEST(WorkspaceSetSaving, AFileOfASaveThatIsNotCompletedIsNeverReplaced)
{
    Both both;
    const auto first = both.saveAs(both.opened);
    const auto second = both.saveAs(both.other);
    const auto written = both.write(first, both.chosen);
    ASSERT_EQ(written.outcome, NativeSaveOutcome::Saved);
    const auto content = readAll(both.chosen);

    const auto refused = both.write(second, both.chosen);
    expectTaken(refused, both.opened.set);
    EXPECT_EQ(readAll(both.chosen), content);
    EXPECT_EQ(both.sets.completeSave(second, both.chosen, refused), SaveOutcome::Failed);
    EXPECT_TRUE(both.sets.isModified(both.other.set));

    // A copy of everything does not replace it either.
    {
        const auto copy = both.sets.beginCopy({.consent = {}, .nameChosen = true, .leaveOut = {}});
        ASSERT_TRUE(copy);
        const auto report = motrack::detail::writeNativeSetCopy(*copy, both.chosen, {}, both.calls);
        EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
        EXPECT_TRUE(both.sets.completeCopy(*copy));
        EXPECT_EQ(readAll(both.chosen), content);
    }
    EXPECT_EQ(both.sets.completeSave(first, both.chosen, written), SaveOutcome::Saved);

    // Now the project saves there. Its own next save works, also while the other one tries again.
    const auto third = both.saveAs(both.other);
    const auto own = both.saveAs(both.opened);
    expectTaken(both.write(third, both.chosen), both.opened.set);
    const auto saved = both.write(own, both.chosen);
    EXPECT_EQ(saved.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(both.sets.completeSave(own, both.chosen, saved), SaveOutcome::Saved);
    // The other project saves to its own file as before.
    const auto theirs = both.write(third, both.theirs);
    EXPECT_EQ(theirs.outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(both.sets.completeSave(third, both.theirs, theirs), SaveOutcome::Saved);
}

TEST(WorkspaceSetSaving, ASaveThatWroteNothingKeepsNoFile)
{
    enum End : std::uint8_t
    {
        Failed,
        Cancelled,
        Abandoned,
        Completed
    };
    for (const auto end : {Failed, Cancelled, Abandoned, Completed})
    {
        SCOPED_TRACE(static_cast<int>(end));
        Both both;
        auto first = std::optional(both.saveAs(both.opened));
        auto report = NativeSaveReport{};
        if (end == Failed)
        {
            both.calls.answer = [](const CallEvent& event)
            {
                return event.call == Call::Sync ? std::optional(HookedCalls::failure()) : std::nullopt;
            };
            report = both.write(*first, both.chosen);
            EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
            both.calls.answer = {};
        }
        else if (end == Cancelled)
        {
            *first->operation.cancelled = true;
            report = both.write(*first, both.chosen);
            EXPECT_EQ(report.outcome, NativeSaveOutcome::Cancelled);
        }
        else
        {
            first->claim->take(both.chosen); // As if the writer had stopped in the middle.
            if (end == Completed)
                EXPECT_EQ(both.sets.completeSave(*first, both.chosen, {}), SaveOutcome::Failed);
            else
                first.reset();
        }
        const auto second = both.saveAs(both.other);
        const auto written = both.write(second, both.chosen);
        EXPECT_EQ(written.outcome, NativeSaveOutcome::Saved);
        EXPECT_EQ(both.sets.completeSave(second, both.chosen, written), SaveOutcome::Saved);
    }
}

TEST(WorkspaceSetSaving, OfTwoSavesAtTheSameTimeOneGetsTheFile)
{
    // First in a fixed order: the second one begins in the middle of the first one.
    {
        Both both;
        const auto first = both.saveAs(both.opened);
        const auto second = both.saveAs(both.other);
        HookedCalls others;
        std::optional<NativeSaveReport> refused;
        both.calls.before = [&](const CallEvent& event)
        {
            if (event.call == Call::Sync && !refused)
                refused = motrack::detail::writeNativeSet(second, both.chosen, {}, others);
        };
        const auto written = both.write(first, both.chosen);
        EXPECT_EQ(written.outcome, NativeSaveOutcome::Saved);
        ASSERT_TRUE(refused);
        expectTaken(*refused, both.opened.set);
        EXPECT_EQ(both.sets.completeSave(second, both.chosen, *refused), SaveOutcome::Failed);
        EXPECT_EQ(both.sets.completeSave(first, both.chosen, written), SaveOutcome::Saved);
    }
    // Then as it comes.
    for (int round = 0; round < 5; ++round)
    {
        Both both;
        const std::array projects{both.opened.set, both.other.set};
        const std::array requests{both.saveAs(both.opened), both.saveAs(both.other)};
        std::array<HookedCalls, 2> calls;
        std::atomic_int ready{0};
        const auto write = [&](std::size_t number)
        {
            ++ready;
            while (ready < 2)
                std::this_thread::yield();
            return motrack::detail::writeNativeSet(requests.at(number), both.chosen, {}, calls.at(number));
        };
        auto other = std::async(std::launch::async, write, 1U);
        const auto mine = write(0);
        const std::array reports{mine, other.get()};
        const std::size_t winner = reports[0].replaced() ? 0 : 1;
        EXPECT_EQ(reports.at(winner).outcome, NativeSaveOutcome::Saved);
        expectTaken(reports.at(1 - winner), projects.at(winner));
        for (const std::size_t number : {0U, 1U})
            EXPECT_EQ(both.sets.completeSave(requests.at(number), both.chosen, reports.at(number)),
                      number == winner ? SaveOutcome::Saved : SaveOutcome::Failed);
        EXPECT_EQ(both.sets.savePath(projects.at(winner)), both.chosen);
        EXPECT_TRUE(both.sets.isModified(projects.at(1 - winner)));
    }
}

TEST(WorkspaceSetSaving, AFailedSaveUnderANewNameChangesNothing)
{
    Incomplete saving;
    const auto before = saving.sets.changes(saving.opened.set);
    const auto complete = [&](NativeSaveOutcome expected, bool cancel)
    {
        const auto request = saving.begin(saving.leaveOut());
        request.operation.cancelled->store(cancel);
        auto report = saving.write(request, saving.elsewhere);
        EXPECT_EQ(report.outcome, expected);
        EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Failed);
    };
    complete(NativeSaveOutcome::Cancelled, true);
    saving.expectUnchanged(before);
    const auto isReplacement = [&](const CallEvent& event)
    {
        const bool renames = event.call == Call::Rename || event.call == Call::PlainRename || event.call == Call::ByName;
        return renames && event.path == saving.elsewhere;
    };
    saving.calls.answer = [&](const CallEvent& event) -> std::optional<CallAnswer>
    {
        return isReplacement(event) ? std::optional(HookedCalls::failure()) : std::nullopt;
    };
    complete(NativeSaveOutcome::Failed, false);
    saving.expectUnchanged(before);
    saving.calls.answer = {};

    // Nobody can say what the new file is. The file of the set is as it was, and the same name can be tried again.
    {
        const auto request = saving.begin(saving.leaveOut());
        auto report = saving.write(request, saving.elsewhere);
        ASSERT_TRUE(report.replaced());
        report.outcome = NativeSaveOutcome::SavedNotAsExpected;
        EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Failed);
    }
    saving.expectUnchanged(before);
    {
        const auto request = saving.begin(saving.leaveOut());
        NativeSaveReport report;
        report.outcome = NativeSaveOutcome::Unclear;
        EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Failed);
    }
    saving.expectUnchanged(before);
    const auto request = saving.begin(saving.leaveOut());
    const auto report = saving.write(request, saving.elsewhere);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
}

TEST(WorkspaceSetSaving, EditsDuringASaveUnderANewNameGoToTheNewFileNext)
{
    for (const bool confirmed : {true, false})
    {
        SCOPED_TRACE(confirmed);
        Incomplete saving;
        if (!confirmed)
        {
            saving.failConfirmation();
        }
        const auto request = saving.begin(saving.leaveOut());
        const auto report = saving.write(request, saving.elsewhere);
        saving.calls.answer = {};
        saving.setMass(saving.edited(), 8);
        EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Stale);
        EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.elsewhere);
        EXPECT_EQ(saving.unconfirmed(), !confirmed);
        EXPECT_EQ(saving.sets.changes(saving.opened.set).documents, std::vector{saving.edited()});
        const auto next = saving.begin(); // Without any consent.
        const auto nextReport = saving.write(next, saving.elsewhere);
        EXPECT_EQ(saving.sets.completeSave(next, saving.elsewhere, nextReport), SaveOutcome::Saved);
        EXPECT_EQ(readAll(saving.path), setFileBytes());
    }
}

/// A group, an experiment whose Tracker file is missing, and a good one. No media is in the file.
QByteArray withMissingTrackerFile()
{
    const QTemporaryDir folder;
    const auto path = folder.filePath("Lesson.motrack");
    const auto linked = setFixture("linked-images.trk");
    motrack::NativeSave save;
    save.destination = path;
    save.sources.emplace_back(
        motrack::GroupToSave{.group = twoMembers(numbered(0), numbered(FirstMember), numbered(SecondMember)), .inside = {}});
    auto named = motrack::importTrackerDocument(linked);
    named.archiveReference = "missing.trz";
    save.sources.emplace_back(
        motrack::StandaloneToSave{.id = numbered(Stored), .document = std::move(named), .mediaProjectPath = linked, .inside = {}});
    save.sources.emplace_back(motrack::StandaloneToSave{
        .id = numbered(Linked), .document = motrack::importTrackerDocument(linked), .mediaProjectPath = linked, .inside = {}});
    if (motrack::saveNativeFile(std::move(save)).outcome != NativeSaveOutcome::Saved)
    {
        throw std::runtime_error("The test could not write its project.");
    }
    return readAll(path);
}

SetSaveOptions consentOf(const Saving& saving)
{
    SetSaveOptions options{.nameChosen = true};
    std::ranges::transform(saving.sets.blockingSave(saving.opened.set), std::back_inserter(options.leaveOut), &motrack::StoppedSource::id);
    return options;
}

/// The old file is not there during the save, and then it is again: a drive that was away, or another name.
TEST(WorkspaceSetSaving, AnAbsentOldFileIsStillTheOnlyCopy)
{
    const auto bytes = withMissingTrackerFile();
    Saving saving(bytes);
    ASSERT_EQ(saving.sets.blockingSave(saving.opened.set).size(), 1U);
    const auto renamed = saving.base + "/Renamed.motrack";
    ASSERT_TRUE(QFile::rename(saving.path, renamed));
    const auto saveTo = [&](const QString& path, SetSaveOptions options)
    {
        const auto request = saving.begin(std::move(options));
        auto report = saving.write(request, path);
        std::ignore = saving.sets.completeSave(request, path, report);
        return report.outcome;
    };
    ASSERT_EQ(saveTo(saving.elsewhere, consentOf(saving)), NativeSaveOutcome::Saved);
    EXPECT_TRUE(saving.sets.blockingSave(saving.opened.set).empty());

    EXPECT_EQ(saveTo(renamed, {.nameChosen = true}), NativeSaveOutcome::Refused);
    ASSERT_TRUE(QFile::rename(renamed, saving.path));
    EXPECT_EQ(saveTo(saving.path, {.nameChosen = true}), NativeSaveOutcome::Refused);
    const auto copy = saving.sets.beginCopy({.nameChosen = true});
    ASSERT_TRUE(copy);
    EXPECT_EQ(motrack::detail::writeNativeSetCopy(*copy, saving.path, {}, saving.calls).outcome, NativeSaveOutcome::Refused);
    EXPECT_TRUE(saving.sets.completeCopy(*copy));
    EXPECT_EQ(readAll(saving.path), bytes);

    // The new file can always be saved again, also if it gets the id of the old one after that is deleted.
    ASSERT_TRUE(QFile::remove(saving.path));
    for (int i = 0; i < 4; ++i)
    {
        EXPECT_EQ(saveTo(saving.elsewhere, {}), NativeSaveOutcome::Saved);
    }
}

/// The drive was full, so nobody ever read the archive of the old file.
TEST(WorkspaceSetSaving, AMovedOldFileIsFoundWithoutTheDigestOfItsArchive)
{
    const auto bytes = withMissingTrackerFile();
    enum class Moved : std::uint8_t
    {
        BeforeTheSave,
        AfterTheSave,
        OnlyACopyIsLeft
    };
    for (const auto moved : {Moved::BeforeTheSave, Moved::AfterTheSave, Moved::OnlyACopyIsLeft})
    {
        SCOPED_TRACE(static_cast<int>(moved));
        Saving saving(bytes, withoutSpace());
        ASSERT_EQ(saving.sets.blockingSave(saving.opened.set).size(), 2U);
        const auto renamed = saving.base + "/Renamed.motrack";
        if (moved == Moved::BeforeTheSave)
        {
            ASSERT_TRUE(QFile::rename(saving.path, renamed));
        }
        const auto request = saving.begin(consentOf(saving));
        auto report = saving.write(request, saving.elsewhere);
        ASSERT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
        report = {};
        if (moved == Moved::AfterTheSave)
        {
            ASSERT_TRUE(QFile::rename(saving.path, renamed));
        }
        else if (moved == Moved::OnlyACopyIsLeft)
        {
            ASSERT_TRUE(QFile::copy(saving.path, renamed));
            EXPECT_EQ(saving.session.files()->check(renamed), SessionFile::None); // Only a copy yet.
            ASSERT_TRUE(QFile::remove(saving.path));
        }
        const auto again = saving.begin({.nameChosen = true});
        const auto refused = saving.write(again, renamed);
        EXPECT_EQ(refused.outcome, NativeSaveOutcome::Refused);
        EXPECT_EQ(refused.refusal, NativeSaveRefusal::Protected);
        EXPECT_EQ(saving.sets.completeSave(again, renamed, refused), SaveOutcome::Failed);
        EXPECT_THROW(motrack::requireUnprotectedDestination(renamed), motrack::ProtectedDestinationError); // For all other writers.
        EXPECT_NE(saving.session.files()->check(renamed), SessionFile::None);
        EXPECT_EQ(readAll(renamed), bytes);

        // But no other file. A later version has the same archive and the same size, and only another save ID.
        const auto later = saving.base + "/Later.motrack";
        {
            Saving other(setFileBytes());
            ASSERT_EQ(other.save(NativeSaveOutcome::Saved), SaveOutcome::Saved);
            writeAll(later, readAll(other.path));
            EXPECT_EQ(motrack::checkDestination(later), motrack::DestinationCheck::Different);
        }
        writeAll(later, withMissingTrackerFile()); // The same project, saved once more.
        const auto before = motrack::readNativeContents(renamed);
        const auto after = motrack::readNativeContents(later);
        ASSERT_TRUE(before && after);
        EXPECT_EQ(after->size, before->size);
        EXPECT_EQ(after->archiveDigests, before->archiveDigests);
        EXPECT_NE(after->saveId, before->saveId);
        EXPECT_EQ(motrack::checkDestination(later), motrack::DestinationCheck::Different);
        for (int i = 0; i < 2; ++i)
        {
            const auto next = saving.begin();
            const auto saved = saving.write(next, saving.elsewhere);
            EXPECT_EQ(saving.sets.completeSave(next, saving.elsewhere, saved), SaveOutcome::Saved);
        }
    }
}

/// The file was read when it was protected. So a missing digest is a damaged header, and only the same damage is this file.
TEST(WorkspaceSetSaving, ADamagedHeaderIsComparedExactly)
{
    const QTemporaryDir folder;
    const auto base = QFileInfo(folder.path()).canonicalFilePath();
    const auto good = withMissingTrackerFile();
    auto bytes = good;
    const auto name = bytes.indexOf("tracker/0.trz");
    ASSERT_GT(name, 0);
    bytes[name] = 'T';
    const auto path = base + "/Damaged.motrack";
    writeAll(path, bytes);
    const auto contents = motrack::readNativeContents(path);
    ASSERT_TRUE(contents.has_value());
    ASSERT_TRUE(contents->archiveDigests.at(0).isEmpty());
    const auto original = motrack::protectNativeFile(path, *contents);
    writeAll(base + "/Copy.motrack", bytes);
    writeAll(base + "/Good.motrack", good);
    EXPECT_EQ(motrack::checkDestination(base + "/Copy.motrack"), motrack::DestinationCheck::SameContents);
    EXPECT_EQ(motrack::checkDestination(base + "/Good.motrack"), motrack::DestinationCheck::Different);
}

TEST(WorkspaceSetSaving, TheIdOfTheOldFileSaysNothingAfterItIsDeleted)
{
    const auto bytes = withMissingTrackerFile();
    Saving saving(bytes);
    const auto request = saving.begin(consentOf(saving));
    auto report = saving.write(request, saving.elsewhere);
    ASSERT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
    report = {};
    // Writing other bytes into the same file keeps its id, as if a new file had got it.
    const auto reused = saving.base + "/Reused.motrack";
    ASSERT_TRUE(QFile::rename(saving.path, reused));
    writeAll(reused, readAll(saving.elsewhere));
    EXPECT_EQ(motrack::checkDestination(reused), motrack::DestinationCheck::Different);
}

TEST(WorkspaceSetSaving, TheWarningNamesAllSourcesThatTheNewFileLacks)
{
    Saving saving(withDamagedGroup(withMissingTrackerFile()));
    const auto& stopped = saving.sets.stopped(saving.opened.set);
    ASSERT_EQ(stopped.size(), 2U);
    EXPECT_EQ(stopped.at(0).problem.kind, motrack::SourceProblem::Kind::Refused);
    EXPECT_EQ(stopped.at(1).problem.kind, motrack::SourceProblem::Kind::Unreadable);
    try
    {
        // Without the damaged one, this is not what the new file will lack.
        std::ignore = saving.sets.beginSave(saving.opened.set, {.nameChosen = true, .leaveOut = {stopped.at(1).id}});
        ADD_FAILURE() << "The user did not agree to lose the damaged source.";
    }
    catch (const motrack::UnreadableSourcesError& error)
    {
        EXPECT_EQ(error.sources().size(), 2U);
        EXPECT_TRUE(std::string(error.what()).contains("experiment.trk, second.trk")) << error.what();
    }
    const auto request = saving.begin(consentOf(saving));
    const auto report = saving.write(request, saving.elsewhere);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_EQ(saving.sets.completeSave(request, saving.elsewhere, report), SaveOutcome::Saved);
    EXPECT_TRUE(saving.sets.stopped(saving.opened.set).empty());
    EXPECT_EQ(motrack::checkDestination(saving.path), motrack::DestinationCheck::Protected);
}

/// Two saves to the same new file. Nobody knows what the second one left there.
TEST(WorkspaceSetSaving, AnUncertainSecondSaveToTheNewFileIsADoubt)
{
    for (const bool secondFirst : {false, true})
    {
        for (const bool unclear : {false, true})
        {
            SCOPED_TRACE(testing::Message() << secondFirst << ' ' << unclear);
            Incomplete saving;
            const auto first = saving.begin(saving.leaveOut());
            const auto second = saving.begin(saving.leaveOut());
            const auto firstReport = saving.write(first, saving.elsewhere);
            auto secondReport = saving.write(second, saving.elsewhere);
            ASSERT_TRUE(firstReport.replaced());
            ASSERT_TRUE(secondReport.replaced());
            secondReport.outcome = NativeSaveOutcome::SavedNotAsExpected;
            if (unclear)
            {
                secondReport = {};
                secondReport.outcome = NativeSaveOutcome::Unclear;
            }
            if (secondFirst)
            {
                EXPECT_EQ(saving.sets.completeSave(second, saving.elsewhere, secondReport), SaveOutcome::Failed);
                EXPECT_FALSE(saving.unconfirmed()); // The set still has its old file.
                EXPECT_EQ(saving.sets.completeSave(first, saving.elsewhere, firstReport), SaveOutcome::Stale);
            }
            else
            {
                EXPECT_EQ(saving.sets.completeSave(first, saving.elsewhere, firstReport), SaveOutcome::Saved);
                EXPECT_EQ(saving.sets.completeSave(second, saving.elsewhere, secondReport), SaveOutcome::Failed);
            }
            EXPECT_TRUE(saving.unconfirmed());
            while (!saving.session.tabs().empty())
            {
                saving.session.hideDocument(saving.session.tabs().front());
            }
            EXPECT_FALSE(saving.sets.release(saving.opened.set));
            const auto last = saving.begin();
            const auto lastReport = saving.write(last, saving.elsewhere);
            EXPECT_EQ(saving.sets.completeSave(last, saving.elsewhere, lastReport), SaveOutcome::Saved);
            EXPECT_TRUE(saving.sets.release(saving.opened.set));
        }
    }
}

TEST(WorkspaceSetSaving, DamagedMediaStopsTheSave)
{
    auto bytes = setFileBytes();
    const auto at = bytes.indexOf(storedPicture());
    ASSERT_GE(at, 0);
    bytes[at] = static_cast<char>(bytes.at(at) ^ 1);
    Saving saving(bytes); // Opening does not look at it.
    saving.setMass(saving.document(Hidden), 5);
    const auto request = saving.begin();
    const auto report = saving.write(request, saving.path);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Failed);
    ASSERT_TRUE(report.problem);
    EXPECT_EQ(report.problem->writing, NativeWriteFailure::MediaDamaged) << report.problem->message;
    EXPECT_EQ(saving.sets.completeSave(request, saving.path, report), SaveOutcome::Failed);
    EXPECT_EQ(readAll(saving.path), bytes);
    EXPECT_EQ(saving.sets.changes(saving.opened.set).documents, std::vector{saving.document(Hidden)});
}

// ---- Copies

TEST(WorkspaceSetSaving, ACopyOfEverythingChangesNothingInTheSession)
{
    Saving saving;
    const auto other = saving.openOther();
    saving.setMass(saving.document(Hidden), 5);
    saving.setMass(other.documents.front(), 6);
    auto& session = saving.session;
    const auto before = saving.sets.changes(saving.opened.set);
    const auto stored = session.storedMedia(saving.document(Stored));
    const auto tabs = session.tabs();
    const auto copy = saving.sets.beginCopy({.nameChosen = true});
    ASSERT_TRUE(copy);
    EXPECT_TRUE(session.hasPendingOperations(other.source));
    const auto report = motrack::detail::writeNativeSetCopy(*copy, saving.elsewhere, {}, saving.calls);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_TRUE(saving.sets.completeCopy(*copy));
    EXPECT_FALSE(saving.sets.completeCopy(*copy));

    EXPECT_EQ(session.tabs(), tabs);
    EXPECT_EQ(saving.sets.changes(saving.opened.set), before);
    EXPECT_EQ(session.storedMedia(saving.document(Stored)), stored);
    EXPECT_EQ(saving.sets.savePath(saving.opened.set), saving.path);
    EXPECT_FALSE(saving.sets.setOf(other.source));
    EXPECT_TRUE(session.isModified(other.source));
    EXPECT_TRUE(session.nativeSavePath(other.source).isEmpty());
    EXPECT_EQ(readAll(saving.path), setFileBytes());

    WorkspaceSession again;
    auto prepared = motrack::prepareNativeSet(saving.elsewhere);
    const auto opened = again.sets().adopt(prepared);
    ASSERT_EQ(opened.sources.size(), 5U);
    EXPECT_EQ(again.tabs().size(), 4U);
    EXPECT_EQ(massIn(again, opened.sources[3].documents[0]), 6);
    EXPECT_EQ(massIn(again, opened.sources[4].documents[0]), 5);
    EXPECT_EQ(storedBytes(again, opened.sources[4].documents[0]), storedPicture());
}

/// The user can remove it because the copy has it. If the copy fails, only the session still has the edits.
TEST(WorkspaceSetSaving, ASourceStaysWhileItIsCopied)
{
    Saving saving;
    auto& session = saving.session;
    saving.setMass(saving.document(Hidden), 5);
    const auto source = saving.opened.sources[3].source;
    const auto other = saving.openOther();
    session.hideDocument(other.documents.front());
    for (const bool everything : {false, true})
    {
        SCOPED_TRACE(everything);
        const auto copy = everything ? saving.sets.beginCopy() : saving.sets.beginCopy(saving.document(Hidden));
        ASSERT_TRUE(copy);
        EXPECT_FALSE(saving.sets.remove(source, WorkspaceDiscard::Confirmed));
        if (everything)
        {
            EXPECT_FALSE(session.releaseSource(other.source, WorkspaceDiscard::Confirmed));
        }
        EXPECT_EQ(massIn(session, saving.document(Hidden)), 5);
        EXPECT_TRUE(saving.sets.completeCopy(*copy));
    }
    EXPECT_TRUE(saving.sets.remove(source, WorkspaceDiscard::Confirmed));
    EXPECT_TRUE(session.releaseSource(other.source));
}

TEST(WorkspaceSetSaving, ACopyOfOneExperimentHasItsWholeGroup)
{
    Saving saving;
    for (const auto& [number, experiments] : {std::pair<int, std::size_t>(Hidden, 1), std::pair<int, std::size_t>(FirstMember, 2)})
    {
        SCOPED_TRACE(number);
        const auto copy = saving.sets.beginCopy(saving.document(number), {.nameChosen = true});
        ASSERT_TRUE(copy);
        const auto report = motrack::detail::writeNativeSetCopy(*copy, saving.elsewhere, {}, saving.calls);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved);
        EXPECT_TRUE(saving.sets.completeCopy(*copy));
        const auto prepared = motrack::prepareNativeSet(saving.elsewhere);
        ASSERT_EQ(prepared.sources.size(), 1U);
        EXPECT_EQ(prepared.sources.front().experiments.size(), experiments);
        EXPECT_FALSE(saving.sets.isModified(saving.opened.set));
        EXPECT_TRUE(QFile::remove(saving.elsewhere));
    }
}

TEST(WorkspaceSetSaving, TheSameProjectTwiceGetsOtherIdsOnlyInTheCopy)
{
    Saving saving;
    const auto second = saving.open(saving.path);
    const auto copy = saving.sets.beginCopy({.nameChosen = true});
    ASSERT_TRUE(copy);
    const auto report = motrack::detail::writeNativeSetCopy(*copy, saving.elsewhere, {}, saving.calls);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Saved) << (report.problem ? report.problem->message : "");
    EXPECT_TRUE(saving.sets.completeCopy(*copy));
    const auto prepared = motrack::prepareNativeSet(saving.elsewhere);
    EXPECT_EQ(prepared.sources.size(), 8U);
    EXPECT_EQ(prepared.view.shown.size(), 6U);
    const auto request = saving.sets.beginSave(second.set);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->content.sources.front().groupId, numbered(0));
    EXPECT_EQ(request->content.sources.front().experiments.front().id, numbered(FirstMember));
    EXPECT_EQ(saving.sets.completeSave(*request, saving.path, {}), SaveOutcome::Failed);
}

/// The session does not notice that the original is deleted. But from then on, its backup is the only file with all sources.
TEST(WorkspaceSetSaving, ACopyNeverReplacesTheLastCopyOfAnOpenProject)
{
    for (const bool throughLink : {false, true})
    {
        SCOPED_TRACE(throughLink);
        Saving saving;
        writeAll(saving.elsewhere, setFileBytes());
        const auto unrelated = saving.base + "/Unrelated.motrack";
        writeAll(unrelated, "Another file.");
        const auto link = saving.base + "/Link.motrack";
        const auto leadTo = [&](const QString& file)
        {
            std::error_code error;
            std::filesystem::create_symlink(motrack::toFilesystemPath(file), motrack::toFilesystemPath(link), error);
            return !error;
        };
        if (throughLink && !leadTo(saving.elsewhere))
        {
            GTEST_SKIP() << "This system allows no links.";
        }
        ASSERT_EQ(saving.session.files()->check(saving.elsewhere), SessionFile::None);
        const auto copy = saving.sets.beginCopy(saving.document(Linked), {.nameChosen = true});
        ASSERT_TRUE(copy);
        bool deleted = false;
        saving.calls.before = [&](const CallEvent& event)
        {
            if (event.call != Call::Sync || deleted)
            {
                return;
            }
            deleted = QFile::remove(saving.path);
            EXPECT_TRUE(deleted);
            if (throughLink) // The writer still replaces the file that the link led to.
            {
                EXPECT_TRUE(QFile::remove(link));
                EXPECT_TRUE(leadTo(unrelated));
            }
        };
        const auto report = motrack::detail::writeNativeSetCopy(*copy, throughLink ? link : saving.elsewhere, {}, saving.calls);
        EXPECT_TRUE(saving.sets.completeCopy(*copy));
        EXPECT_TRUE(deleted);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
        EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
        EXPECT_EQ(readAll(saving.elsewhere), setFileBytes());
        EXPECT_EQ(readAll(unrelated), "Another file.");
    }
}

TEST(WorkspaceSetSaving, CancellingASourceCancelsItsCopies)
{
    Saving saving;
    const auto source = saving.session.sourceId(saving.document(Linked));
    const auto other = saving.session.sourceId(saving.document(Stored));
    ASSERT_NE(source, other);
    for (const bool everything : {false, true})
    {
        SCOPED_TRACE(everything);
        const auto copy =
            everything ? saving.sets.beginCopy({.nameChosen = true}) : saving.sets.beginCopy(saving.document(Linked), {.nameChosen = true});
        ASSERT_TRUE(copy);
        saving.session.cancelSourceWork(other);
        EXPECT_EQ(copy->operation.cancelled->load(), everything); // A copy without that source goes on.
        saving.session.cancelSourceWork(source);
        EXPECT_TRUE(copy->operation.cancelled->load());
        const auto report = motrack::detail::writeNativeSetCopy(*copy, saving.elsewhere, {}, saving.calls);
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Cancelled);
        EXPECT_FALSE(QFile::exists(saving.elsewhere));
        EXPECT_TRUE(saving.session.hasPendingOperations(source)); // Until the worker has ended.
        EXPECT_TRUE(saving.sets.completeCopy(*copy));
        EXPECT_FALSE(saving.session.hasPendingOperations(source));
    }
}

TEST(WorkspaceSetSaving, ACopyNeverReplacesAFileOfTheSession)
{
    Saving saving;
    const auto copyTo = [&](const QString& path, SetSaveOptions options)
    {
        const auto copy = saving.sets.beginCopy(std::move(options));
        EXPECT_TRUE(copy);
        auto report = motrack::detail::writeNativeSetCopy(*copy, path, {}, saving.calls);
        EXPECT_TRUE(saving.sets.completeCopy(*copy));
        return report;
    };
    auto report = copyTo(saving.path, {.nameChosen = true});
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
    EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
    EXPECT_EQ(readAll(saving.path), setFileBytes());

    // A place that cannot be has nothing to do with the projects. Nothing can be below a file.
    for (const auto& impossible : {saving.base + "/missing/Copy.motrack", saving.path + "/below/Copy.motrack"})
    {
        report = copyTo(impossible, {.nameChosen = true});
        EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused) << impossible.toStdString();
        EXPECT_EQ(report.refusal, NativeSaveRefusal::InvalidTarget) << impossible.toStdString();
    }

    // Any other existing file needs an answer, as with every save.
    writeAll(saving.elsewhere, setFileBytes());
    report = copyTo(saving.elsewhere, {});
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Conflict);
    EXPECT_EQ(readAll(saving.elsewhere), setFileBytes());

    // Somebody opens the file while the copy is written.
    std::unique_ptr<motrack::OpeningFile> opening;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Sync && !opening)
        {
            opening = std::make_unique<motrack::OpeningFile>(saving.session.files(), saving.elsewhere);
        }
    };
    report = copyTo(saving.elsewhere, {.nameChosen = true});
    ASSERT_TRUE(opening);
    EXPECT_EQ(report.outcome, NativeSaveOutcome::Refused);
    EXPECT_EQ(report.refusal, NativeSaveRefusal::SessionFile);
    EXPECT_EQ(readAll(saving.elsewhere), setFileBytes());
    EXPECT_EQ(saving.fileCount(), 2U); // Neither the temporary file nor the record of leftovers stays.
    EXPECT_TRUE(report.leftoverRecord.isEmpty());
    saving.calls.before = {};
    opening.reset();
    // Nobody can begin to open it between the last look and the replacement.
    std::future<void> opened;
    auto waited = std::future_status::ready;
    saving.calls.before = [&](const CallEvent& event)
    {
        if (event.call == Call::Rename && event.path == saving.elsewhere)
        {
            opened = std::async(std::launch::async, [&] { const motrack::OpeningFile file(saving.session.files(), saving.elsewhere); });
            waited = opened.wait_for(std::chrono::milliseconds(50));
        }
    };
    EXPECT_EQ(copyTo(saving.elsewhere, {.nameChosen = true}).outcome, NativeSaveOutcome::Saved);
    EXPECT_EQ(waited, std::future_status::timeout);
    ASSERT_TRUE(opened.valid());
    opened.get(); // It only had to wait.
}

} // namespace
