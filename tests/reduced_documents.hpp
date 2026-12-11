#pragma once

#include "legacy_project.hpp"
#include "legacy_view.hpp"
#include "model/tracker_document.hpp"
#include "workspace_document.hpp"

#include <QHash>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// Test access to the reduced model of documents that hold a typed `TrackerDocument` since B2.4a. Tests written against
/// `LegacyProject` keep their expectations: they read the legacy view, and build or change a document through the
/// conversion the native reader of versions 1-6 uses. B3 replaces these with ID-based expectations.
namespace motrack::test
{

/// The legacy view of a typed document. Const, so that a test cannot write to a temporary view by mistake.
// NOLINTNEXTLINE(readability-const-return-type)
[[nodiscard]] inline const LegacyProject reduced(const model::TrackerDocument& project)
{
    return legacyProject(project);
}

/// A reduced project is its own view, so that helpers shared by both models read either one.
[[nodiscard]] inline const LegacyProject& reduced(const LegacyProject& project)
{
    // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter): callers pass a project that outlives the view.
    return project;
}

/// The identities of a reduced project's tracks as its lists show them: point masses, then vectors. A typed document
/// stores no list order, so for its view this is the export order.
[[nodiscard]] inline std::vector<TrackId> listedTracks(const LegacyProject& project)
{
    std::vector<TrackId> ids;
    ids.reserve(project.pointMasses.size() + project.vectors.size());
    for (const auto& track : project.pointMasses)
    {
        ids.push_back(track.id);
    }
    for (const auto& track : project.vectors)
    {
        ids.push_back(track.id);
    }
    return ids;
}

/// The `TrackerSource` view of a typed document: its baseline bytes and, with known associations, its bindings.
// NOLINTNEXTLINE(readability-const-return-type)
[[nodiscard]] inline const std::optional<TrackerSource> source(const model::TrackerDocument& project)
{
    return trackerSourceView(project);
}

/// The `TrackerSource` that the application's writers take for a document, with the bindings it keeps for them.
// NOLINTNEXTLINE(readability-const-return-type)
[[nodiscard]] inline const std::optional<TrackerSource> source(const WorkspaceDocument& document)
{
    return trackerSourceView(document);
}

/// The source a test requires its document to have. Throws ProjectError without one.
[[nodiscard]] inline TrackerSource requiredSource(const WorkspaceDocument& document)
{
    auto view = trackerSourceView(document);
    if (!view)
    {
        throw ProjectError("The test document has no Tracker source.");
    }
    return *std::move(view);
}

/// Changes the reduced model of a document that nothing owns: `change` edits the legacy view and the source view, and
/// the conversion from the reduced model gives the document its typed state again. Associations that the document had
/// dropped stay dropped.
template <typename Change> void changeReduced(WorkspaceDocument& document, Change change)
{
    auto project = legacyProject(document.project);
    auto preserved = trackerSourceView(document);
    const bool dropped = document.project.associations() == model::Associations::Stale && !document.trackerBindingsKept;
    change(project, preserved);
    auto fields = document; // A copy, so that a refused change leaves the document as it was.
    document = workspaceDocument(project, preserved, std::move(fields), dropped);
}

/// `changeReduced` for a change of the project alone.
template <typename Change> void changeProject(WorkspaceDocument& document, Change change)
{
    changeReduced(document, [&](LegacyProject& project, std::optional<TrackerSource>& /*source*/) { change(project); });
}

/// `changeProject` for a document that `history` edits: the change is installed as an update outside history, so the
/// history keeps its entries and its view follows.
template <typename History, typename Change>
    requires requires(History& history, model::TrackerDocument& live, model::TrackerDocument next) {
        history.update(live, std::move(next));
    }
void changeProject(WorkspaceDocument& document, History& history, Change change)
{
    auto copy = document;
    changeProject(copy, std::move(change));
    history.update(document.project, std::move(copy.project));
}

/// `changeProject` for the document of an owner. A live session installs the result as an update outside history
/// (`DocumentSession::updateProject`), as these tests changed a live project without recording an edit; any other
/// holder of a `document` (an archive group member, a snapshot) is simply changed.
template <typename Owner, typename Change>
    requires requires(Owner& owner) { owner.document.project; }
void changeProject(Owner& owner, Change change)
{
    if constexpr (requires(Owner& session, model::TrackerDocument next) { session.updateProject(std::move(next)); })
    {
        auto copy = owner.document;
        changeProject(copy, std::move(change));
        owner.updateProject(std::move(copy.project));
    }
    else
    {
        changeProject(owner.document, std::move(change));
    }
}

/// A document in the shape it had before B2.4a: the reduced project and its source beside the other fields. Tests of
/// B1's export and of the native codec build, change and inspect reduced models directly, invalid ones included; they
/// keep doing so on this value and hand it to the application through its conversion to a `WorkspaceDocument`, which
/// is the native reader's (`typedDocumentFromReduced`). A reduced model that no typed document can hold is refused by
/// that conversion with a ProjectError, where the application's writers refused it before.
struct ReducedWorkspaceDocument
{
    LegacyProject project;
    std::vector<double> movieFrameTimes;
    FrameTimeBase movieTimeBase = {};
    bool movie = false;
    bool useDisplayOrientation = false;
    bool alignMovieToClip = false;
    std::string archiveReference = {};
    std::optional<TrackerSource> trackerSource = std::nullopt;
    std::shared_ptr<const TrackerArchive> archivePayload = {};
    std::optional<std::string> archiveMember = std::nullopt;
    QHash<QString, QString> mediaLocations = {};
    bool trackerBindingsReset = false;
    TrackerReading trackerReading = CURRENT_TRACKER_READING;
    bool trackerReadingOutdated = false;
    bool trackerReadingMigrated = false;
    std::string trackerSourceRefusal = {};
    std::shared_ptr<const MovieTimeline> movieTimeline = {};
    /// Native version 7's stale bindings and extension data, carried so that a round trip through this shape keeps them.
    QJsonValue staleBindings = QJsonValue::Null;
    QJsonObject nativeExtensions = {};

    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): the application takes it as its own type.
    [[nodiscard]] operator WorkspaceDocument() const
    {
        WorkspaceDocument document;
        document.movieFrameTimes = movieFrameTimes;
        document.movieTimeBase = movieTimeBase;
        document.movie = movie;
        document.useDisplayOrientation = useDisplayOrientation;
        document.alignMovieToClip = alignMovieToClip;
        document.archiveReference = archiveReference;
        document.archivePayload = archivePayload;
        document.archiveMember = archiveMember;
        document.mediaLocations = mediaLocations;
        document.trackerReading = trackerReading;
        document.trackerReadingOutdated = trackerReadingOutdated;
        document.trackerReadingMigrated = trackerReadingMigrated;
        document.trackerSourceRefusal = trackerSourceRefusal;
        document.movieTimeline = movieTimeline;
        document.staleBindings = staleBindings;
        document.nativeExtensions = nativeExtensions;
        return workspaceDocument(project, trackerSource, std::move(document), trackerBindingsReset);
    }
};

/// The reduced shape of a document: its legacy view, its source view and every other field.
[[nodiscard]] inline ReducedWorkspaceDocument reducedDocument(const WorkspaceDocument& document)
{
    return {.project = legacyProject(document.project),
            .movieFrameTimes = document.movieFrameTimes,
            .movieTimeBase = document.movieTimeBase,
            .movie = document.movie,
            .useDisplayOrientation = document.useDisplayOrientation,
            .alignMovieToClip = document.alignMovieToClip,
            .archiveReference = document.archiveReference,
            .trackerSource = trackerSourceView(document),
            .archivePayload = document.archivePayload,
            .archiveMember = document.archiveMember,
            .mediaLocations = document.mediaLocations,
            .trackerBindingsReset = trackerBindingsReset(document),
            .trackerReading = document.trackerReading,
            .trackerReadingOutdated = document.trackerReadingOutdated,
            .trackerReadingMigrated = document.trackerReadingMigrated,
            .trackerSourceRefusal = document.trackerSourceRefusal,
            .movieTimeline = document.movieTimeline,
            .staleBindings = document.staleBindings,
            .nativeExtensions = document.nativeExtensions};
}

/// Where a state that must not be saved is refused since B2.4a.
enum class RefusedBy : std::uint8_t
{
    /// No typed document can hold the reduced state: building the document refuses, and no writer ever sees it.
    Document,
    /// The typed document holds the state and the writer refuses it.
    Writer,
};

/// Builds a document with `build` and, when that succeeds, hands it to a writer with `write`: which of the two refused
/// with a ProjectError, or nothing when the state was written. Tests of writer guards use it so that an assertion
/// never passes on the conversion's refusal while claiming the writer's.
template <typename Build, typename Write> std::optional<RefusedBy> refusedBy(Build build, Write write)
{
    try
    {
        build();
    }
    catch (const ProjectError&)
    {
        return RefusedBy::Document;
    }
    try
    {
        write();
    }
    catch (const ProjectError&)
    {
        return RefusedBy::Writer;
    }
    return std::nullopt;
}

/// `refusedBy` for a reduced document handed to a writer of typed documents.
template <typename Write> std::optional<RefusedBy> refusedBy(const ReducedWorkspaceDocument& document, Write write)
{
    WorkspaceDocument typed;
    return refusedBy([&] { typed = document; }, [&] { write(std::as_const(typed)); });
}

/// Runs an application function that changes a document on the typed form of a reduced one.
template <typename Change> void withTyped(ReducedWorkspaceDocument& document, Change change)
{
    WorkspaceDocument typed = document;
    change(typed);
    document = reducedDocument(typed);
}

} // namespace motrack::test

namespace motrack
{

// The application's functions that change a document in place, for the reduced shape.
inline void retainWorkspaceMediaLocations(test::ReducedWorkspaceDocument& document, const QString& sourcePath)
{
    test::withTyped(document, [&](WorkspaceDocument& typed) { retainWorkspaceMediaLocations(typed, sourcePath); });
}

inline void refreshWorkspaceMediaLocations(test::ReducedWorkspaceDocument& document, const QString& sourcePath)
{
    test::withTyped(document, [&](WorkspaceDocument& typed) { refreshWorkspaceMediaLocations(typed, sourcePath); });
}

inline void rebaseWorkspaceMedia(test::ReducedWorkspaceDocument& document, const QString& sourcePath, const QString& destinationPath)
{
    test::withTyped(document, [&](WorkspaceDocument& typed) { rebaseWorkspaceMedia(typed, sourcePath, destinationPath); });
}

} // namespace motrack
