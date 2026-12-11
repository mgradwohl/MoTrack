#include "archive_group_session.hpp"
#include "document_session.hpp"
#include "filesystem_path.hpp"
#include "legacy_track_edits.hpp"
#include "legacy_view.hpp"
#include "model/command_checks.hpp"
#include "model/commands.hpp"
#include "model/legacy_project_dump.hpp"
#include "reduced_documents.hpp"
#include "save_observation.hpp"
#include "tracker_archive.hpp"
#include "workspace_session.hpp"

#include <QString>
#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

/// The seams of the type switch (B2.4a, docs/tracker-document.md "Behind `WorkspaceDocument::project`"): a session
/// owns a typed document, its history is the index-based façade over commands, index-based consumers read a cached
/// legacy view, and updates that are not edits leave the history alone.
namespace
{

using motrack::DocumentSession;
using motrack::LegacyProject;
using motrack::SaveTarget;
using motrack::test::LegacyTrackEdits;
using motrack::test::required;

QString baselinePath()
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/native/baseline.trk";
}

QString linkedImagesPath(const char* name = "linked-images.trk")
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

std::unique_ptr<DocumentSession> openSession(const QString& path = baselinePath())
{
    auto session = std::make_unique<DocumentSession>();
    session->replace(motrack::importTrackerDocument(path), path);
    return session;
}

std::string text(const LegacyProject& project)
{
    return motrack::test::legacyProjectText(project);
}

/// One edit, applied through the session's façade and through B1's history on B1's import.
struct Step
{
    const char* name;
    std::function<bool(motrack::TrackEdits&, motrack::model::TrackerDocument&)> typed;
    std::function<bool(LegacyTrackEdits&, LegacyProject&)> legacy;
};

/// Both sides run the same member call; a macro keeps the two spellings of one edit together.
#define MOTRACK_STEP(name, call)                                                                                                           \
    Step                                                                                                                                   \
    {                                                                                                                                      \
        name, [](motrack::TrackEdits& edits, motrack::model::TrackerDocument& project) { return edits.call; },                             \
            [](LegacyTrackEdits& edits, LegacyProject& project)                                                                            \
        {                                                                                                                                  \
            return edits.call;                                                                                                             \
        }                                                                                                                                  \
    }

std::vector<Step> sessionSteps()
{
    return {
        MOTRACK_STEP("rename", renamePointMass(project, 0, "renamed")),
        MOTRACK_STEP("refused rename", renamePointMass(project, 9, "missing")),
        MOTRACK_STEP("mass", setPointMassValue(project, 0, 2.5)),
        MOTRACK_STEP("same mass", setPointMassValue(project, 0, 2.5)),
        MOTRACK_STEP("mark", markPointMass(project, 0, {.frame = 7, .x = 12.5, .y = -3.0})),
        MOTRACK_STEP("same mark", markPointMass(project, 0, {.frame = 7, .x = 12.5, .y = -3.0})),
        MOTRACK_STEP("move mark", markPointMass(project, 0, {.frame = 7, .x = 13.5, .y = -3.0})),
        MOTRACK_STEP("unmark", removeMark(project, 0, 7)),
        MOTRACK_STEP("refused unmark", removeMark(project, 0, 7)),
        MOTRACK_STEP("mass unit", setMassUnit(project, "g")),
        MOTRACK_STEP("time unit", setTimeUnit(project, "min")),
        MOTRACK_STEP("create mass", createPointMass(project, "created")),
        MOTRACK_STEP("mark created", markPointMass(project, 2, {.frame = 1, .x = 1.0, .y = 2.0})),
        MOTRACK_STEP("remove bound mass", removePointMass(project, 1)),
        MOTRACK_STEP("create vector", createVector(project, "force")),
        MOTRACK_STEP("duplicate vector", createVector(project, "force")),
        MOTRACK_STEP("mark vector", markVector(project, 1, {.frame = 2, .tailX = 1, .tailY = 2, .componentX = 3, .componentY = 4})),
        MOTRACK_STEP("move vector", markVector(project, 1, {.frame = 2, .tailX = 1, .tailY = 2, .componentX = 5, .componentY = 4})),
        MOTRACK_STEP("unmark vector", removeVectorSample(project, 1, 2)),
        MOTRACK_STEP("rename vector", renameVector(project, 0, "renamed vector")),
        MOTRACK_STEP("remove vector", removeVector(project, 0)),
        MOTRACK_STEP("calibrate",
                     calibrateDistance(project,
                                       {.frame = 0,
                                        .imageDeltaX = 30,
                                        .imageDeltaY = 40,
                                        .knownLength = 5,
                                        .defaultOriginX = 0,
                                        .defaultOriginY = 0,
                                        .unit = "cm"})),
        MOTRACK_STEP("axes", setCoordinateAxes(project, {.frame = 0, .originX = 4, .originY = 5, .positiveX = 9, .positiveY = 5})),
        MOTRACK_STEP("clip range", setClipRange(project, 1, 9, 2)),
        MOTRACK_STEP("refused clip range", setClipRange(project, 5, 1, 1)),
        MOTRACK_STEP("clip timing", setClipTiming(project, 50.0, 250.0)),
    };
}

/// The session's view, revision and save heads against B1's history after each step.
void expectSame(const DocumentSession& session, const LegacyTrackEdits& edits, const LegacyProject& project, const char* step)
{
    SCOPED_TRACE(step);
    const auto view = motrack::legacyView(session);
    EXPECT_EQ(text(*view), text(project));
    EXPECT_EQ(*view, project);
    // A view built from scratch agrees with the cached one, which frame-keyed edits bring up to date in place.
    EXPECT_EQ(text(*view), text(motrack::legacyProject(session.document.project)));
    EXPECT_EQ(session.history.canUndo(), edits.canUndo());
    EXPECT_EQ(session.history.canRedo(), edits.canRedo());
    for (const auto target : {SaveTarget::Native, SaveTarget::Tracker})
    {
        EXPECT_EQ(session.history.isModified(target), edits.isModified(target));
    }
}

TEST(TypedSession, TheFacadeMatchesTheReferenceHistoryThroughEditsUndoAndRedo)
{
    const auto session = openSession();
    auto imported = motrack::readTrackerProject(motrack::toFilesystemPath(baselinePath()));
    auto& project = imported.project;
    LegacyTrackEdits edits;
    // The reference history starts at revision 0; a session counts its own replacement.
    const auto base = session->history.revision();
    expectSame(*session, edits, project, "opened");
    std::size_t applied = 0;
    for (const auto& step : sessionSteps())
    {
        const bool expected = step.legacy(edits, project);
        EXPECT_EQ(step.typed(session->history, session->document.project), expected) << step.name;
        expectSame(*session, edits, project, step.name);
        EXPECT_EQ(session->history.revision() - base, edits.revision()) << step.name;
        applied += expected ? 1 : 0;
    }
    ASSERT_GT(applied, 15u);
    session->history.markSaved(SaveTarget::Tracker);
    edits.markSaved(SaveTarget::Tracker);
    while (edits.canUndo())
    {
        ASSERT_TRUE(edits.undo(project));
        ASSERT_TRUE(session->history.undo(session->document.project));
        expectSame(*session, edits, project, "undo");
    }
    EXPECT_FALSE(session->history.undo(session->document.project));
    while (edits.canRedo())
    {
        ASSERT_TRUE(edits.redo(project));
        ASSERT_TRUE(session->history.redo(session->document.project));
        expectSame(*session, edits, project, "redo");
    }
    EXPECT_EQ(session->history.revision() - base, edits.revision());
}

TEST(TypedSession, ACalibrationThatChangesNothingStillRecordsAnUndoStep)
{
    const auto session = openSession();
    auto project = motrack::readTrackerProject(motrack::toFilesystemPath(baselinePath())).project;
    LegacyTrackEdits edits;
    ASSERT_TRUE(project.calibration);
    const auto& key = project.calibration->keyframes.front();
    // Axes placed where they are: the calibration and its label stay as they were.
    const motrack::AxesPlacement same{
        .frame = key.frame, .originX = key.originX, .originY = key.originY, .positiveX = key.originX + 1.0, .positiveY = key.originY};
    const auto before = text(*motrack::legacyView(*session));
    const auto typedBefore = session->document.project;
    ASSERT_TRUE(edits.setCoordinateAxes(project, same));
    ASSERT_EQ(text(project), before) << "The reference edit must change nothing for this test to mean anything.";
    const auto revision = session->history.revision();
    ASSERT_TRUE(session->history.setCoordinateAxes(session->document.project, same));
    EXPECT_EQ(session->document.project, typedBefore);
    EXPECT_EQ(session->history.revision(), revision + 1);
    EXPECT_TRUE(session->history.canUndo());
    EXPECT_TRUE(session->isModified());
    expectSame(*session, edits, project, "unchanged calibration");
    ASSERT_TRUE(session->history.undo(session->document.project));
    ASSERT_TRUE(edits.undo(project));
    EXPECT_FALSE(session->isModified());
    EXPECT_EQ(session->document.project, typedBefore);
    expectSame(*session, edits, project, "undo");
    ASSERT_TRUE(session->history.redo(session->document.project));
    ASSERT_TRUE(edits.redo(project));
    expectSame(*session, edits, project, "redo");
}

TEST(TypedSession, UpdatesOutsideHistoryAdvanceTheDocumentRevisionWithoutMarkingTheSessionModified)
{
    const auto session = openSession(linkedImagesPath());
    ASSERT_TRUE(session->history.setPointMassValue(session->document.project, 0, 4.0));
    session->history.markSaved();
    session->history.markSaved(SaveTarget::Tracker);
    ASSERT_FALSE(session->isModified());
    const auto revision = session->history.revision();
    const auto checkpoint = session->saveCheckpoint();
    const auto stamp = session->history.stamp();
    const auto view = motrack::legacyView(*session);
    const auto counter = session->document.project.nextObjectId();

    session->updateProject(motrack::model::adoptMediaExtent(session->document.project, 12));

    EXPECT_EQ(session->document.project.media().sourceFrameCount, 12);
    EXPECT_FALSE(session->isModified());
    EXPECT_FALSE(session->history.isModified(SaveTarget::Tracker));
    EXPECT_EQ(session->history.revision(), revision);
    EXPECT_EQ(session->saveCheckpoint().revision, checkpoint.revision);
    EXPECT_EQ(session->history.stamp().runtime, stamp.runtime);
    EXPECT_GT(session->history.stamp().revision, stamp.revision);
    EXPECT_EQ(session->document.project.nextObjectId(), counter);
    // The cached view never outlives the revision it was built for; the one handed out earlier is untouched.
    const auto updated = motrack::legacyView(*session);
    EXPECT_NE(updated, view);
    EXPECT_EQ(updated->clip.sourceFrameCount, 12);
    EXPECT_NE(view->clip.sourceFrameCount, 12);
    // The edit before the update can still be undone, and the update survives it.
    ASSERT_TRUE(session->history.undo(session->document.project));
    EXPECT_EQ(motrack::legacyView(*session)->clip.sourceFrameCount, 12);
    EXPECT_TRUE(session->isModified());

    auto references = session->document.project.media().references;
    ASSERT_FALSE(references.empty());
    references.front() = "resolved/frame.png";
    const auto afterUndo = session->history.revision();
    session->updateProject(motrack::model::resolveArchiveMedia(session->document.project, references));
    EXPECT_EQ(session->history.revision(), afterUndo);
    EXPECT_EQ(motrack::legacyView(*session)->clip.mediaReferences, references);
    EXPECT_TRUE(session->history.canRedo());
}

TEST(TypedSession, TheRegistryAdoptsAMovieIndexWithoutMarkingTheDocumentModified)
{
    motrack::WorkspaceSession workspace;
    auto incoming = std::make_unique<DocumentSession>();
    LegacyProject movie;
    movie.clip.stepCount = 2;
    movie.clip.mediaReferences = {"movie.mov"};
    incoming->replace(motrack::workspaceDocument(movie), "movie.mov", motrack::DocumentSourceKind::Media);
    const auto opened = workspace.addDocument(incoming, "movie.mov");
    const auto id = opened.documents.front();
    ASSERT_TRUE(workspace.history(id).createPointMass(workspace.project(id), "A"));
    const auto revision = workspace.history(id).revision();
    const auto stamp = workspace.history(id).stamp();
    const auto token = workspace.beginMovieIndex(id);
    ASSERT_TRUE(workspace.applyMovieIndex(token, {0.0, 0.5, 1.0, 1.5}, 4));
    EXPECT_EQ(workspace.legacyView(id)->clip.sourceFrameCount, 4);
    EXPECT_EQ(workspace.history(id).revision(), revision);
    EXPECT_GT(workspace.history(id).stamp().revision, stamp.revision);
    EXPECT_TRUE(workspace.history(id).canUndo());
    // A second index of the same extent changes nothing, not even the document revision.
    const auto indexed = workspace.history(id).stamp();
    const auto again = workspace.beginMovieIndex(id);
    ASSERT_TRUE(workspace.applyMovieIndex(again, {0.0, 0.5, 1.0, 1.5}, 4));
    EXPECT_EQ(workspace.history(id).stamp(), indexed);
}

TEST(TypedSession, RevertKeepsTheIdentityCounterAndTheDiscoveredMovieExtent)
{
    DocumentSession session;
    LegacyProject movie;
    movie.clip.stepCount = 2;
    movie.clip.mediaReferences = {"movie.mov"};
    auto document = motrack::workspaceDocument(movie);
    document.movie = true;
    session.replace(std::move(document), "movie.motrack");
    const auto opened = session.document.project;
    const auto stamp = session.history.stamp();
    const auto revision = session.history.revision();

    ASSERT_TRUE(session.history.createPointMass(session.document.project, "A"));
    ASSERT_TRUE(session.history.createPointMass(session.document.project, "B"));
    ASSERT_TRUE(session.history.setClipRange(session.document.project, 0, 0, 1));
    session.updateProject(motrack::model::adoptMediaExtent(session.document.project, 9));
    const auto counter = session.document.project.nextObjectId();
    ASSERT_EQ(counter, opened.nextObjectId() + 2);
    const auto edited = motrack::legacyView(session);

    ASSERT_TRUE(session.restoreSavedProject());

    const auto view = motrack::legacyView(session);
    EXPECT_NE(view, edited);
    EXPECT_TRUE(view->pointMasses.empty());
    EXPECT_EQ(view->clip.stepCount, 2);                          // The saved clip selection returns,
    EXPECT_EQ(view->clip.sourceFrameCount, 9);                   // the extent indexing discovered stays,
    EXPECT_EQ(session.document.project.nextObjectId(), counter); // and no discarded identity is handed out again.
    EXPECT_EQ(view->nextTrackId, counter);
    EXPECT_FALSE(session.history.canUndo());
    EXPECT_FALSE(session.isModified());
    EXPECT_EQ(session.history.stamp().runtime, stamp.runtime);
    EXPECT_GT(session.history.stamp().revision, stamp.revision);
    EXPECT_GT(session.history.revision(), revision);
    ASSERT_TRUE(session.history.createPointMass(session.document.project, "C"));
    EXPECT_EQ(motrack::legacyView(session)->pointMasses.front().id, counter);

    // Other media: the extent of the edited document's movie does not carry over.
    DocumentSession other;
    auto first = motrack::workspaceDocument(movie);
    first.movie = true;
    other.replace(std::move(first), "other.motrack");
    auto renamed = session.document.project.media().references;
    renamed.front() = "another.mov";
    other.updateProject(motrack::model::adoptMediaExtent(motrack::model::resolveArchiveMedia(other.document.project, renamed), 9));
    ASSERT_TRUE(other.restoreSavedProject());
    EXPECT_FALSE(motrack::legacyView(other)->clip.sourceFrameCount);
}

TEST(TypedSession, RevertMatchesBaselinesByWhatTheSavedFilesHoldNotByTypedOnlyState)
{
    // Revert of a paired experiment needs the native and the Tracker baseline to match. Placing axes inserts a
    // coordinate system with a countdown identity, and undoing it leaves the countdown's low-water mark lowered: typed
    // state that no native version 5 or 6 file and no Tracker file stores. A native save of that state writes what the
    // opened state wrote, so the baselines match and Revert stays available, as before the type switch.
    DocumentSession session;
    LegacyProject project;
    project.clip.stepCount = 3;
    session.replace(motrack::workspaceDocument(project), "experiment.motrack");
    const auto opened = session.document.project;
    auto& live = session.document.project;
    ASSERT_TRUE(session.history.setCoordinateAxes(live, {.frame = 0, .originX = 1, .originY = 2, .positiveX = 5, .positiveY = 2}));
    ASSERT_TRUE(session.history.undo(live));
    ASSERT_EQ(motrack::legacyProject(live), motrack::legacyProject(opened));
    ASSERT_NE(live, opened) << "The typed values differ, by the low-water mark alone.";
    ASSERT_LT(live.countdownLowWater(), opened.countdownLowWater());
    const auto saved = live;
    ASSERT_EQ(session.completeSave(
                  session.saveCheckpoint(), "experiment.motrack", {.saved = true, .observation = motrack::nextSaveObservation()}),
              motrack::SaveOutcome::Saved);

    EXPECT_TRUE(session.canRestoreSavedProject());
    EXPECT_TRUE(session.canRestoreSavedProject(true));
    ASSERT_TRUE(session.history.createPointMass(live, "edit"));
    ASSERT_TRUE(session.restoreSavedProject(true));
    EXPECT_TRUE(motrack::legacyView(session)->pointMasses.empty());
    EXPECT_EQ(live.countdownLowWater(), saved.countdownLowWater());
    // The baselines matched, so both outputs count as saved.
    EXPECT_FALSE(session.history.isModified(SaveTarget::Native));
    EXPECT_FALSE(session.history.isModified(SaveTarget::Tracker));

    // Baselines whose saved content differs still do not match: a native save of an edit the Tracker file lacks.
    ASSERT_TRUE(session.history.createPointMass(live, "native only"));
    ASSERT_EQ(session.completeSave(
                  session.saveCheckpoint(), "experiment.motrack", {.saved = true, .observation = motrack::nextSaveObservation()}),
              motrack::SaveOutcome::Saved);
    EXPECT_TRUE(session.canRestoreSavedProject());
    EXPECT_FALSE(session.canRestoreSavedProject(true));
    EXPECT_FALSE(session.restoreSavedProject(true));
}

TEST(TypedSession, AReplacementInstallsExactlyTheIncomingDocument)
{
    DocumentSession session;
    session.replace(motrack::importTrackerDocument(baselinePath()), baselinePath());
    ASSERT_TRUE(session.history.createPointMass(session.document.project, "A"));
    ASSERT_TRUE(session.history.createPointMass(session.document.project, "B"));
    const auto stamp = session.history.stamp();
    const auto view = motrack::legacyView(session);

    auto incoming = motrack::importTrackerDocument(linkedImagesPath());
    const auto expected = incoming.project;
    session.replace(std::move(incoming), linkedImagesPath());

    // Another document: nothing of the replaced one's identities or history survives.
    EXPECT_EQ(session.document.project, expected);
    EXPECT_EQ(session.document.project.nextObjectId(), expected.nextObjectId());
    EXPECT_FALSE(session.history.canUndo());
    EXPECT_FALSE(session.isModified());
    EXPECT_EQ(session.history.stamp().runtime, stamp.runtime);
    EXPECT_GT(session.history.stamp().revision, stamp.revision);
    const auto replaced = motrack::legacyView(session);
    EXPECT_NE(replaced, view);
    EXPECT_EQ(text(*replaced), text(motrack::legacyProject(expected)));
}

TEST(TypedSession, TheViewIsCachedPerDocumentRevisionAndRebuiltAfterEveryChange)
{
    const auto session = openSession();
    const auto first = motrack::legacyView(*session);
    EXPECT_EQ(motrack::legacyView(*session), first) << "No change: the same view.";

    ASSERT_TRUE(session->history.renamePointMass(session->document.project, 0, "renamed"));
    const auto renamed = motrack::legacyView(*session);
    EXPECT_NE(renamed, first);
    EXPECT_EQ(renamed->pointMasses.front().name, "renamed");
    EXPECT_NE(first->pointMasses.front().name, "renamed") << "A view that was handed out never changes.";

    ASSERT_TRUE(session->history.undo(session->document.project));
    const auto undone = motrack::legacyView(*session);
    EXPECT_NE(undone, renamed);
    EXPECT_EQ(text(*undone), text(*first));

    // A refused edit changes nothing, so the view stays.
    ASSERT_FALSE(session->history.renamePointMass(session->document.project, 0, ""));
    EXPECT_EQ(motrack::legacyView(*session), undone);
}

TEST(TypedSession, FrameEditsUpdateAnUnsharedViewInPlaceAndNeverAViewAWorkerHolds)
{
    const auto session = openSession();
    const LegacyProject* cached = motrack::legacyView(*session).get(); // Not held: only the owner's cache keeps it.
    const auto marks = cached->pointMasses.front().marks.size();

    ASSERT_TRUE(session->history.markPointMass(session->document.project, 0, {.frame = 40, .x = 1.0, .y = 2.0}));
    {
        const auto view = motrack::legacyView(*session);
        EXPECT_EQ(view.get(), cached) << "An unshared view is brought up to date in place.";
        EXPECT_EQ(view->pointMasses.front().marks.size(), marks + 1);
        EXPECT_EQ(text(*view), text(motrack::legacyProject(session->document.project)));
    }

    // A worker snapshot: the view it holds is immutable, so the next edit must leave it alone and rebuild.
    const auto snapshot = motrack::legacyView(*session);
    const auto frozen = text(*snapshot);
    ASSERT_TRUE(session->history.markPointMass(session->document.project, 0, {.frame = 41, .x = 3.0, .y = 4.0}));
    ASSERT_TRUE(session->history.removeMark(session->document.project, 0, 40));
    EXPECT_EQ(text(*snapshot), frozen);
    const auto current = motrack::legacyView(*session);
    EXPECT_NE(current, snapshot);
    EXPECT_EQ(text(*current), text(motrack::legacyProject(session->document.project)));
    EXPECT_EQ(current->pointMasses.front().marks.size(), marks + 1);

    // A copy of the document (what a save worker receives) shares no view with the owner: it builds its own.
    const auto copy = session->document;
    ASSERT_TRUE(session->history.markPointMass(session->document.project, 0, {.frame = 42, .x = 5.0, .y = 6.0}));
    EXPECT_EQ(motrack::legacyProject(copy.project).pointMasses.front().marks.size(), marks + 1);
    EXPECT_EQ(motrack::legacyView(*session)->pointMasses.front().marks.size(), marks + 2);
}

namespace model = motrack::model;

/// The tracks of the baseline fixture: a point mass with marks at frames 0, 1 and 3, all key frames, a vector without
/// samples and a point mass with one mark.
constexpr model::ObjectId MASS_A{1};
constexpr model::ObjectId VECTOR_V{2};
constexpr model::ObjectId MASS_B{3};

model::Command markEdit(const model::TrackerDocument& document, model::ObjectId id, int frame, std::optional<model::Mark> mark)
{
    return model::setMark(document, id, frame, mark).value();
}

/// A `SetField` of a frame-keyed element or a scalar field from its current value.
model::Command
setEdit(const model::TrackerDocument& document, model::ObjectId id, const char* field, std::optional<int> frame, model::CommandValue after)
{
    return model::SetField{.object = id,
                           .field = field,
                           .frame = frame,
                           .before = required(model::fieldValue(*document.object(id)->value, field, frame)),
                           .after = std::move(after)};
}

model::Command sampleEdit(const model::TrackerDocument& document, int frame, std::optional<model::VectorSample> sample)
{
    return setEdit(document,
                   VECTOR_V,
                   "framedata",
                   frame,
                   sample ? model::CommandValue(model::FrameElement<model::VectorSample>{.value = *sample}) : model::CommandValue{});
}

/// One command by identity, and whether a view that nobody else holds takes it in place.
struct IdentityEdit
{
    const char* name;
    bool inPlace;
    std::function<model::Command(const model::TrackerDocument&)> make;
};

std::vector<IdentityEdit> identityEdits()
{
    using Document = model::TrackerDocument;
    using model::Mark;
    using model::VectorSample;
    const auto mark = [](double x) -> model::CommandValue
    {
        return model::FrameElement<Mark>{.value = {.x = x, .y = 1.0}};
    };
    return {
        // Marks: with and without a key frame of their own, after, between and instead of the saved ones.
        {.name = "new mark", .inPlace = true, .make = [](const Document& d) { return markEdit(d, MASS_A, 7, Mark{.x = 12.5, .y = -3.0}); }},
        {.name = "moved new mark",
         .inPlace = true,
         .make = [](const Document& d) { return markEdit(d, MASS_A, 7, Mark{.x = 13.5, .y = -3.0}); }},
        {.name = "mark between others",
         .inPlace = true,
         .make = [](const Document& d) { return markEdit(d, MASS_A, 2, Mark{.x = 1.0, .y = 2.0}); }},
        {.name = "moved saved mark",
         .inPlace = true,
         .make = [](const Document& d) { return markEdit(d, MASS_A, 1, Mark{.x = 5.0, .y = 6.0}); }},
        {.name = "removed saved mark", .inPlace = true, .make = [](const Document& d) { return markEdit(d, MASS_A, 3, std::nullopt); }},
        {.name = "removed new mark", .inPlace = true, .make = [](const Document& d) { return markEdit(d, MASS_A, 7, std::nullopt); }},
        // Key frames alone, which the view does not show.
        {.name = "one key frame",
         .inPlace = true,
         .make = [](const Document&)
         { return model::SetField{.object = MASS_A, .field = "keyFrames", .frame = 9, .before = false, .after = true}; }},
        {.name = "every key frame",
         .inPlace = true,
         .make = [](const Document& d) { return setEdit(d, MASS_A, "keyFrames", std::nullopt, std::vector<std::int32_t>{0}); }},
        // Vector samples.
        {.name = "new sample",
         .inPlace = true,
         .make = [](const Document& d)
         { return sampleEdit(d, 4, VectorSample{.xTail = 1, .yTail = 2, .xComponent = 3, .yComponent = 4}); }},
        {.name = "sample before another",
         .inPlace = true,
         .make = [](const Document& d)
         { return sampleEdit(d, 2, VectorSample{.xTail = 5, .yTail = 6, .xComponent = 7, .yComponent = 8}); }},
        {.name = "moved sample",
         .inPlace = true,
         .make = [](const Document& d)
         { return sampleEdit(d, 4, VectorSample{.xTail = 1, .yTail = 2, .xComponent = -3, .yComponent = 4}); }},
        {.name = "removed sample", .inPlace = true, .make = [](const Document& d) { return sampleEdit(d, 4, std::nullopt); }},
        // Several at once, whatever the nesting, and one frame twice, where the last value counts.
        {.name = "three tracks in nested batches",
         .inPlace = true,
         .make =
             [](const Document& d)
         {
             return model::Batch{.commands = {markEdit(d, MASS_A, 9, Mark{.x = 9.0, .y = 9.0}),
                                              model::Batch{.commands = {markEdit(d, MASS_B, 5, Mark{.x = 5.0, .y = 5.0}),
                                                                        sampleEdit(d, 6, VectorSample{.xTail = 6, .xComponent = 1})}}}};
         }},
        {.name = "one mark twice",
         .inPlace = true,
         .make =
             [mark](const Document&)
         {
             const auto set = [](model::CommandValue before, model::CommandValue after)
             {
                 return model::SetField{
                     .object = MASS_B, .field = "framedata", .frame = 20, .before = std::move(before), .after = std::move(after)};
             };
             return model::Batch{.commands = {set({}, mark(1.0)), set(mark(1.0), mark(2.0))}};
         }},
        // Everything else the view shows is rebuilt, also when a batch edits a mark as well.
        {.name = "name",
         .inPlace = false,
         .make = [](const Document& d) { return setEdit(d, MASS_A, "name", std::nullopt, std::string("renamed")); }},
        {.name = "mass", .inPlace = false, .make = [](const Document& d) { return setEdit(d, MASS_A, "mass", std::nullopt, 2.5); }},
        {.name = "mark, then name",
         .inPlace = false,
         .make =
             [](const Document& d)
         {
             return model::Batch{.commands = {markEdit(d, MASS_B, 8, Mark{.x = 8.0, .y = 8.0}),
                                              setEdit(d, MASS_B, "name", std::nullopt, std::string("both"))}};
         }},
        {.name = "name, then mark",
         .inPlace = false,
         .make =
             [](const Document& d)
         {
             return model::Batch{.commands = {setEdit(d, VECTOR_V, "name", std::nullopt, std::string("arrow")),
                                              sampleEdit(d, 8, VectorSample{.xTail = 8})}};
         }},
        // A calibration key is frame-keyed too, but the view holds it with the whole calibration.
        {.name = "calibration key",
         .inPlace = false,
         .make =
             [](const Document& d)
         {
             const model::CoordKey key{.xOrigin = 4, .yOrigin = 5, .angle = 6, .xScale = 7, .yScale = 8};
             return setEdit(
                 d, d.singleton(model::Role::Coordinates)->id, "framedata", 0, model::FrameElement<model::CoordKey>{.value = key});
         }},
        {.name = "unit",
         .inPlace = false,
         .make = [](const Document& d)
         { return setEdit(d, d.singleton(model::Role::Panel)->id, "mass_unit", std::nullopt, std::string("g")); }},
        {.name = "created track",
         .inPlace = false,
         .make = [](const Document& d) { return required(model::createTrack(d, model::Family::PointMass, "created")); }},
        {.name = "mark of the created track",
         .inPlace = true,
         .make = [](const Document& d) { return markEdit(d, model::ObjectId{d.nextObjectId() - 1}, 0, Mark{.x = 1.0, .y = 1.0}); }},
        {.name = "created and marked vector",
         .inPlace = false,
         .make =
             [](const Document& d)
         {
             auto created = required(model::createTrack(d, model::Family::Vector, "made"));
             const model::SetField sample{.object = created.object.id,
                                          .field = "framedata",
                                          .frame = 3,
                                          .before = {},
                                          .after = model::FrameElement<VectorSample>{.value = {.xTail = 3}}};
             return model::Batch{.commands = {std::move(created), sample}};
         }},
        {.name = "mark, then removal",
         .inPlace = false,
         .make = [](const Document& d)
         { return model::Batch{.commands = {markEdit(d, MASS_B, 30, Mark{.x = 3.0, .y = 3.0}), model::Remove{.object = MASS_B}}}; }},
    };
}

TEST(TypedSession, CommandsByIdentityPatchExactlyTheFrameEditsAndRebuildTheViewOtherwise)
{
    const auto session = openSession();
    auto& project = session->document.project;
    const auto fresh = [&]
    {
        const auto view = motrack::legacyView(*session);
        EXPECT_EQ(*view, motrack::legacyProject(project));
        EXPECT_EQ(text(*view), text(motrack::legacyProject(project)));
        return *view;
    };
    std::size_t patched = 0;
    for (const auto& edit : identityEdits())
    {
        SCOPED_TRACE(edit.name);
        auto before = fresh();
        // Only the cache keeps the view, so it lives on exactly when it was edited in place: a rebuild replaces it.
        const std::weak_ptr<const LegacyProject> cached = motrack::legacyView(*session);
        const auto applied = session->history.apply(project, edit.make(project));
        ASSERT_TRUE(applied) << applied.error().message;
        const auto after = fresh();
        EXPECT_EQ(cached.expired(), !edit.inPlace);
        EXPECT_TRUE(!edit.inPlace || cached.lock() == motrack::legacyView(*session));
        patched += edit.inPlace ? 1 : 0;

        ASSERT_TRUE(session->history.undo(project));
        before.nextTrackId = after.nextTrackId; // Undoing a creation never rewinds the identity counter.
        EXPECT_EQ(text(fresh()), text(before));
        EXPECT_EQ(fresh(), before);
        ASSERT_TRUE(session->history.redo(project));
        EXPECT_EQ(fresh(), after);
    }
    EXPECT_GE(patched, 15u);

    // All the way back and forth: every view equals a fresh one, whatever was patched on the way.
    const auto last = fresh();
    while (session->history.canUndo())
    {
        ASSERT_TRUE(session->history.undo(project));
        fresh();
    }
    while (session->history.canRedo())
    {
        ASSERT_TRUE(session->history.redo(project));
        fresh();
    }
    EXPECT_EQ(fresh(), last);
}

TEST(TypedSession, ACommandByIdentityNeverChangesAViewThatSomeoneHolds)
{
    const auto session = openSession();
    auto& project = session->document.project;
    const auto held = motrack::legacyView(*session);
    const auto frozen = text(*held);
    ASSERT_TRUE(session->history.apply(project, markEdit(project, MASS_A, 7, model::Mark{.x = 1.0, .y = 2.0})));
    EXPECT_EQ(text(*held), frozen);
    const auto current = motrack::legacyView(*session);
    EXPECT_NE(current, held);
    EXPECT_EQ(*current, motrack::legacyProject(project));

    // A refused command changes neither the document nor the view, a stale one, one that changes nothing and one for
    // another document alike.
    const auto stamp = session->history.stamp();
    const auto value = project;
    auto stale = std::get<model::Batch>(markEdit(project, MASS_A, 8, model::Mark{}));
    std::get<model::SetField>(stale.commands.front()).before = model::FrameElement<model::Mark>{.value = {.x = 9.0, .y = 9.0}};
    const auto refused = session->history.apply(project, stale);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, model::CommandErrorCode::StaleValue);
    const auto same = session->history.apply(project, markEdit(project, MASS_A, 7, model::Mark{.x = 1.0, .y = 2.0}));
    ASSERT_FALSE(same);
    EXPECT_EQ(same.error().code, model::CommandErrorCode::NoChange);
    auto other = project;
    const auto foreign = session->history.apply(other, markEdit(other, MASS_A, 9, model::Mark{}));
    ASSERT_FALSE(foreign);
    EXPECT_EQ(foreign.error().code, model::CommandErrorCode::ForeignDocument);
    EXPECT_EQ(other, value);
    EXPECT_EQ(project, value);
    EXPECT_EQ(session->history.stamp(), stamp);
    EXPECT_EQ(motrack::legacyView(*session), current);

    // A history whose view was never asked for has none to patch; the first request builds it.
    auto unseen = value;
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.apply(unseen, markEdit(unseen, MASS_B, 4, model::Mark{.x = 4.0, .y = 4.0})));
    EXPECT_EQ(*edits.view(unseen), motrack::legacyProject(unseen));
}

TEST(TypedSession, ATrackingRunOfCommandsByIdentityNeverRebuildsTheView)
{
    const auto session = openSession();
    auto& project = session->document.project;
    const std::weak_ptr<const LegacyProject> cached = motrack::legacyView(*session);
    const auto marks = cached.lock()->pointMasses.front().marks.size();
    for (int frame = 100; frame < 400; ++frame)
    {
        // As the editor does for each match: the mark, then a read of the view.
        ASSERT_TRUE(session->history.apply(project, markEdit(project, MASS_A, frame, model::Mark{.x = frame * 0.5, .y = 1.0})));
        const auto view = motrack::legacyView(*session);
        ASSERT_FALSE(cached.expired()) << "The view was rebuilt at frame " << frame;
        ASSERT_EQ(view, cached.lock());
        ASSERT_EQ(view->pointMasses.front().marks.back().frame, frame);
    }
    EXPECT_EQ(cached.lock()->pointMasses.front().marks.size(), marks + 300);
    EXPECT_EQ(*motrack::legacyView(*session), motrack::legacyProject(project));
    // The check above can fail: an edit that is not frame-keyed does rebuild the view.
    ASSERT_TRUE(session->history.apply(project, setEdit(project, MASS_A, "mass", std::nullopt, 7.0)));
    EXPECT_EQ(motrack::legacyView(*session)->pointMasses.front().mass, 7.0);
    EXPECT_TRUE(cached.expired());
}

TEST(TypedSession, TheAssignmentCountFollowsReplacementAndRevertButNoEditOrUpdate)
{
    const auto session = openSession();
    auto& project = session->document.project;
    const auto& history = session->history.documentHistory();
    EXPECT_EQ(history.runtimeIdentity(), session->history.stamp().runtime);
    EXPECT_EQ(history.documentRevision(), session->history.stamp().revision);
    EXPECT_EQ(history.revision(), session->history.revision());
    const auto opened = history.assignmentCount();
    EXPECT_EQ(opened, 1u) << "Opening replaced the empty document of the new session.";

    ASSERT_TRUE(session->history.apply(project, setEdit(project, MASS_A, "mass", std::nullopt, 7.0)));
    EXPECT_EQ(history.affectedObjects(model::HistoryStep::Undo),
              (std::vector<model::AffectedObject>{{.object = MASS_A, .change = model::ObjectChange::Edited}}));
    ASSERT_TRUE(session->history.renamePointMass(project, 0, "renamed"));
    ASSERT_TRUE(session->history.undo(project));
    ASSERT_TRUE(session->history.redo(project));
    session->updateProject(model::adoptMediaExtent(project, 99));
    EXPECT_EQ(history.assignmentCount(), opened);

    const auto runtime = history.runtimeIdentity();
    ASSERT_TRUE(session->restoreSavedProject());
    EXPECT_EQ(history.assignmentCount(), opened + 1);
    session->replace(motrack::importTrackerDocument(baselinePath()), baselinePath());
    EXPECT_EQ(history.assignmentCount(), opened + 2);
    EXPECT_EQ(history.runtimeIdentity(), runtime) << "Only the count tells the replacement's identities apart.";
    EXPECT_EQ(project.object(MASS_A)->family(), model::Family::PointMass);
}

TEST(TypedSession, TwoDocumentsKeepIndependentHistoriesRevisionsAndViews)
{
    const auto first = openSession();
    const auto second = openSession();
    EXPECT_NE(first->history.stamp().runtime, second->history.stamp().runtime);
    const auto secondStamp = second->history.stamp();
    const auto secondView = motrack::legacyView(*second);
    const auto secondText = text(*secondView);

    ASSERT_TRUE(first->history.renamePointMass(first->document.project, 0, "only in the first"));
    ASSERT_TRUE(first->history.createPointMass(first->document.project, "created in the first"));
    ASSERT_TRUE(first->history.markPointMass(first->document.project, 0, {.frame = 30, .x = 1.0, .y = 1.0}));

    EXPECT_EQ(second->history.stamp(), secondStamp);
    EXPECT_EQ(motrack::legacyView(*second), secondView);
    EXPECT_EQ(text(*motrack::legacyView(*second)), secondText);
    EXPECT_FALSE(second->history.canUndo());
    EXPECT_FALSE(second->isModified());
    EXPECT_TRUE(first->isModified());
    // Both documents share the immutable baseline bytes' content, never a history: one refuses the other's document.
    EXPECT_FALSE(second->history.undo(first->document.project));
    EXPECT_FALSE(first->history.renamePointMass(second->document.project, 0, "foreign"));
    EXPECT_EQ(text(*motrack::legacyView(*second)), secondText);
    ASSERT_TRUE(second->history.renamePointMass(second->document.project, 0, "only in the second"));
    EXPECT_EQ(motrack::legacyView(*first)->pointMasses.front().name, "only in the first");
    EXPECT_EQ(motrack::legacyView(*second)->pointMasses.front().name, "only in the second");
}

TEST(TypedSession, ArchiveMembersOwnTheirViewsAndUpdates)
{
    const auto archive = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(linkedImagesPath("multitab-images.trz")));
    const auto member = [&](const char* name)
    {
        auto document = motrack::importTrackerDocument(archive->projectPath(name));
        archive->resolveMedia(document.project, name);
        document.archivePayload = archive;
        document.archiveMember = name;
        return document;
    };
    auto prepared = motrack::makeArchiveGroup(member("experiment.trk"));
    (void)motrack::appendArchiveGroupDocument(prepared, member("second.trk"));
    motrack::ArchiveGroupSession group;
    group.replace(std::move(prepared), linkedImagesPath("multitab-images.trz"), motrack::ArchiveGroupSource::Tracker);
    const auto ids = group.memberIds();
    ASSERT_EQ(ids.size(), 2u);
    const auto other = motrack::legacyView(group, ids[1]);

    ASSERT_TRUE(group.history(ids[0]).setPointMassValue(group.project(ids[0]), 0, 6.0));
    EXPECT_EQ(motrack::legacyView(group, ids[0])->pointMasses.front().mass, 6.0);
    EXPECT_EQ(motrack::legacyView(group, ids[1]), other) << "Another member's view is untouched.";

    const auto revision = group.history(ids[1]).revision();
    group.updateProject(ids[1], motrack::model::adoptMediaExtent(group.project(ids[1]), 77));
    EXPECT_EQ(group.history(ids[1]).revision(), revision);
    EXPECT_FALSE(group.history(ids[1]).isModified());
    EXPECT_EQ(motrack::legacyView(group, ids[1])->clip.sourceFrameCount, 77);
    EXPECT_NE(motrack::legacyView(group, ids[1]), other);
    // The save snapshot holds copies, so the worker's legacy view is its own.
    const auto request = group.prepareSave();
    ASSERT_TRUE(group.history(ids[0]).setPointMassValue(group.project(ids[0]), 0, 8.0));
    EXPECT_EQ(motrack::legacyProject(request.snapshot.members[0].document.project).pointMasses.front().mass, 6.0);
}

} // namespace
