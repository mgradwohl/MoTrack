#include "corpus_edits.hpp"

#include "legacy_project.hpp"
#include "media_vectors.hpp"
#include "movie_authoring.hpp"
#include "reduced_documents.hpp"

#include <array>

namespace motrack::test
{
namespace
{

void editMovieCalibration(model::TrackerDocument& project, TrackEdits& edits)
{
    const auto before = reduced(project);
    if (!edits.setCoordinateAxes(project, {.frame = 1, .originX = 10, .originY = 18, .positiveX = 10, .positiveY = 10}) ||
        !edits.calibrateDistance(project, {.frame = 2, .imageDeltaX = 8, .imageDeltaY = 0, .knownLength = 2, .unit = "cm"}))
        throw ProjectError("Could not calibrate the movie reference.");
    const auto edited = reduced(project);
    if (!edits.undo(project) || !edits.undo(project) || reduced(project) != before || !edits.redo(project) || !edits.redo(project) ||
        reduced(project) != edited)
        throw ProjectError("Movie calibration history did not preserve the experiment.");
}

void editKeyedMovieCalibration(model::TrackerDocument& project, TrackEdits& edits)
{
    const auto before = reduced(project);
    if (!edits.calibrateDistance(project, {.frame = 2, .imageDeltaX = 8, .imageDeltaY = 0, .knownLength = 1, .unit = "cm"}) ||
        !edits.setCoordinateAxes(project, {.frame = 2, .originX = 12, .originY = 16, .positiveX = 20, .positiveY = 16}) ||
        !edits.setCoordinateAxes(project, {.frame = 1, .originX = 6, .originY = 14, .positiveX = 6, .positiveY = 22}))
        throw ProjectError("Could not edit keyed movie calibration.");
    const auto edited = reduced(project);
    for (int index = 0; index < 3; ++index)
        if (!edits.undo(project))
            throw ProjectError("Could not undo keyed movie calibration.");
    if (reduced(project) != before)
        throw ProjectError("Undo changed the original keyed movie project.");
    for (int index = 0; index < 3; ++index)
        if (!edits.redo(project))
            throw ProjectError("Could not redo keyed movie calibration.");
    if (reduced(project) != edited)
        throw ProjectError("Redo changed the edited keyed movie project.");
}

/// The edit that every case with media gets first: the mass of its first point mass, and a mark in frame 1.
void editMedia(model::TrackerDocument& project, TrackEdits& edits, std::size_t member)
{
    const auto shift = static_cast<double>(member);
    if (!edits.setPointMassValue(project, 0, 5.0 + (2.0 * shift)) ||
        !edits.markPointMass(project, 0, {.frame = 1, .x = 8.0 + shift, .y = 12.0 - shift}) || !edits.undo(project) || !edits.redo(project))
        throw ProjectError("Could not edit a reference with media.");
}

void editMediaClip(model::TrackerDocument& project, TrackEdits& edits, bool single)
{
    if (!edits.setClipRange(project, single ? 2 : 1, single ? 2 : 3, single ? 1 : 2) || !edits.undo(project) || !edits.redo(project))
        throw ProjectError("Could not edit the clip range of a reference with media.");
}

/// The edits of the cases without media.
void editProject(model::TrackerDocument& project, TrackEdits& edits, const QString& edit)
{
    if (edit == "delete-first-table-owner" || edit == "delete-selected-table-owner" || edit == "delete-last-table-owner" ||
        edit == "delete-all-table-owners")
    {
        if (reduced(project).pointMasses.size() != 3)
            throw ProjectError("Expected the round-trip table owners.");
        const std::size_t index = edit == "delete-selected-table-owner" ? 1 : edit == "delete-last-table-owner" ? 2 : 0;
        const int count = edit == "delete-all-table-owners" ? 3 : 1;
        for (int i = 0; i < count; ++i)
            if (!edits.removePointMass(project, index))
                throw ProjectError("Could not delete the round-trip table owner.");
        if (!edits.undo(project) || !edits.redo(project))
            throw ProjectError("Could not replay the round-trip table deletion.");
    }
    else if (edit == "delete-plot-owner" || edit == "delete-plot-guest" || edit == "delete-first-plot-guest")
    {
        const std::size_t index = edit == "delete-plot-owner" ? 0 : edit == "delete-plot-guest" ? 1 : 2;
        if (reduced(project).pointMasses.size() != 3 || !edits.removePointMass(project, index) || !edits.undo(project) ||
            !edits.redo(project))
            throw ProjectError("Could not replay the round-trip plot deletion.");
    }
    else if (edit == "delete-mass" || edit == "delete-vector" || edit == "delete-all-vectors" || edit == "delete-selected-mass" ||
             edit == "delete-all-masses")
    {
        const bool mass = edit == "delete-mass" || edit == "delete-selected-mass" || edit == "delete-all-masses";
        const std::size_t massIndex = edit == "delete-mass" ? 0 : 1;
        if ((mass && (reduced(project).pointMasses.size() != 2 || !edits.removePointMass(project, massIndex))) ||
            (!mass && (reduced(project).vectors.size() != 2 || !edits.removeVector(project, 0))))
            throw ProjectError("Could not delete the round-trip track.");
        if (edit == "delete-all-vectors" && !edits.removeVector(project, 0))
            throw ProjectError("Could not delete the final round-trip vector.");
        if (edit == "delete-all-masses" && !edits.removePointMass(project, 0))
            throw ProjectError("Could not delete the final round-trip mass.");
        if (!edits.undo(project) || !edits.redo(project))
            throw ProjectError("Could not replay the round-trip deletion.");
    }
    else if (edit == "create-vector" || edit == "create-empty-vector")
    {
        const auto name = QString::fromUtf8("vecteur β & <C>").toStdString();
        if (reduced(project).vectors.size() != 2 || !edits.createVector(project, "discarded") || !edits.undo(project) ||
            !edits.createVector(project, name))
            throw ProjectError("Could not create the round-trip vector.");
        if (edit == "create-vector")
            for (const auto& sample :
                 std::array<VectorSample, 3>{{{.frame = 1, .tailX = 100, .tailY = 120, .componentX = 4, .componentY = -8},
                                              {.frame = 6, .tailX = 200, .tailY = 180, .componentX = 0, .componentY = 0},
                                              {.frame = 8, .tailX = 160, .tailY = 100, .componentX = -6, .componentY = 12}}})
                if (!edits.markVector(project, 2, sample))
                    throw ProjectError("Could not mark the new round-trip vector.");
        if (!edits.undo(project) || !edits.redo(project) || !edits.removeVector(project, 2) || !edits.undo(project))
            throw ProjectError("Could not restore the new round-trip vector.");
        // No list order is stored: the list is the export order, the imported vectors and then the created one.
        if (const auto listed = reduced(project).vectors;
            listed.size() != 3 || listed[0].id >= listed[2].id || listed[1].id >= listed[2].id || listed[2].name != name)
            throw ProjectError("The created round-trip vector is not listed in export order.");
    }
    else if (edit == "create-mass" || edit == "create-empty-mass")
    {
        const auto name = QString::fromUtf8("nouvelle β & <C>").toStdString();
        if (reduced(project).pointMasses.size() != 2 || !edits.createPointMass(project, "discarded") || !edits.undo(project) ||
            !edits.createPointMass(project, name) || !edits.setPointMassValue(project, 2, 3))
            throw ProjectError("Could not create the round-trip point mass.");
        if (edit == "create-mass")
            for (const auto& mark : std::array<Mark, 3>{
                     {{.frame = 1, .x = 330, .y = 220}, {.frame = 4, .x = 340, .y = 210}, {.frame = 8, .x = 360, .y = 230}}})
                if (!edits.markPointMass(project, 2, mark))
                    throw ProjectError("Could not mark the new round-trip point mass.");
        if (!edits.undo(project) || !edits.redo(project) || !edits.removePointMass(project, 2) || !edits.undo(project))
            throw ProjectError("Could not restore the new round-trip point mass.");
        // No list order is stored: the list is the export order, the imported point masses and then the created one.
        if (const auto listed = reduced(project).pointMasses;
            listed.size() != 3 || listed[0].id >= listed[2].id || listed[1].id >= listed[2].id || listed[2].name != name)
            throw ProjectError("The created round-trip point mass is not listed in export order.");
    }
    else if (edit == "model-booster-name")
    {
        const auto name = QString::fromUtf8("élève β & <B>").toStdString();
        if (reduced(project).pointMasses.size() != 1 || !edits.renamePointMass(project, 0, "temporary rename") ||
            !edits.renamePointMass(project, 0, name) || !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not rename the round-trip model booster.");
        }
    }
    else if (edit == "attachment-first-name" || edit == "attachment-last-name")
    {
        const std::size_t index = edit == "attachment-first-name" ? 0 : 1;
        const auto name = QString::fromUtf8("élève β & <B>").toStdString();
        if (reduced(project).pointMasses.size() != 2 || !edits.renamePointMass(project, index, "temporary rename") ||
            !edits.renamePointMass(project, index, name) || !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not rename the round-trip attachment target.");
        }
    }
    else if (edit == "center-member-name")
    {
        const auto name = QString::fromUtf8("élève β & <B>").toStdString();
        if (reduced(project).pointMasses.size() != 2 || !edits.renamePointMass(project, 0, "temporary rename") ||
            !edits.renamePointMass(project, 0, name) || !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not rename the round-trip center constituent.");
        }
    }
    else if (edit == "plot-owner-name" || edit == "plot-guest-name")
    {
        const std::size_t index = edit == "plot-owner-name" ? 0 : 1;
        const auto name = QString::fromUtf8("élève β & <B>").toStdString();
        if (reduced(project).pointMasses.size() != 3 || !edits.renamePointMass(project, index, "temporary rename") ||
            !edits.renamePointMass(project, index, name) || !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not rename the round-trip comparison track.");
        }
    }
    else if (edit == "vector-name")
    {
        const auto name = QString::fromUtf8("élève β & <B>").toStdString();
        if (reduced(project).vectors.size() != 2 || !edits.renameVector(project, 1, "temporary rename") ||
            !edits.renameVector(project, 1, name) || !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not rename the round-trip vector.");
        }
    }
    else if (edit == "name" || edit == "unselected-name")
    {
        const std::size_t index = edit == "name" ? 1 : 0;
        const auto name = QString::fromUtf8("élève β & <B>").toStdString();
        if (reduced(project).pointMasses.size() != 2 || !edits.renamePointMass(project, index, "temporary rename") ||
            !edits.renamePointMass(project, index, name) || !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not rename the round-trip point mass.");
        }
    }
    else if (edit == "mass")
    {
        if (reduced(project).pointMasses.empty() || !edits.setPointMassValue(project, 0, reduced(project).pointMasses.front().mass * 2.5))
        {
            throw ProjectError("Could not edit round-trip mass.");
        }
    }
    else if (edit == "time-unit")
    {
        if (!edits.setTimeUnit(project, "temporary") || !edits.setTimeUnit(project, QString::fromUtf8("τ & <tick>").toStdString()) ||
            !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not edit round-trip time unit.");
        }
    }
    else if (edit == "mass-unit")
    {
        if (!edits.setMassUnit(project, "g"))
        {
            throw ProjectError("Could not edit round-trip mass unit.");
        }
    }
    else if (edit == "length-unit")
    {
        if (!edits.calibrateDistance(project,
                                     {.frame = 0,
                                      .imageDeltaX = 4,
                                      .imageDeltaY = 0,
                                      .knownLength = 2,
                                      .defaultOriginX = 320,
                                      .defaultOriginY = 240,
                                      .unit = "\xC2\xB5m"}))
        {
            throw ProjectError("Could not edit round-trip length unit.");
        }
    }
    else if (edit == "keyed-calibration" || edit == "mixed-calibration")
    {
        if (!edits.calibrateDistance(project,
                                     {.frame = 4,
                                      .imageDeltaX = 8,
                                      .imageDeltaY = 0,
                                      .knownLength = 1,
                                      .defaultOriginX = 0,
                                      .defaultOriginY = 0,
                                      .unit = reduced(project).lengthUnit}) ||
            !edits.setCoordinateAxes(project, {.frame = 4, .originX = 120, .originY = 140, .positiveX = 128, .positiveY = 140}) ||
            !edits.setCoordinateAxes(project, {.frame = 3, .originX = 80, .originY = 90, .positiveX = 80, .positiveY = 98}))
        {
            throw ProjectError("Could not edit round-trip calibration keys.");
        }
    }
    else if (edit == "calibration")
    {
        if (!edits.calibrateDistance(project,
                                     {.frame = 0,
                                      .imageDeltaX = 8,
                                      .imageDeltaY = 0,
                                      .knownLength = 2,
                                      .defaultOriginX = 320,
                                      .defaultOriginY = 240,
                                      .unit = reduced(project).lengthUnit}) ||
            !edits.setCoordinateAxes(project, {.frame = 0, .originX = 100, .originY = 120, .positiveX = 100, .positiveY = 112}))
        {
            throw ProjectError("Could not edit round-trip calibration.");
        }
    }
    else if (edit == "clip-timing" || edit == "clip-timing-range")
    {
        if ((edit == "clip-timing-range" && !edits.setClipRange(project, 2, 8, 2)) || !edits.setClipTiming(project, 250, -500) ||
            !edits.undo(project) || !edits.redo(project))
        {
            throw ProjectError("Could not edit round-trip clip timing.");
        }
    }
    else if (edit == "clip" || edit == "clip-boundary")
    {
        const bool boundary = edit == "clip-boundary";
        if (!edits.setClipRange(project, boundary ? 500000 : 2, boundary ? 500000 : 8, boundary ? 1 : 2))
        {
            throw ProjectError("Could not edit round-trip clip range.");
        }
    }
    else if (edit.startsWith("snap-"))
    {
        const bool origin = edit == "snap-origin";
        if (reduced(project).vectors.size() != 2 ||
            !edits.markVector(project,
                              origin ? 0 : 1,
                              origin ? VectorSample{.frame = 0, .tailX = 321, .tailY = 240, .componentX = 3, .componentY = -4}
                                     : VectorSample{.frame = 2, .tailX = 14, .tailY = 16, .componentX = 0, .componentY = 0}))
        {
            throw ProjectError("Could not prepare rejected snapping export.");
        }
    }
    else if (edit.contains("vector"))
    {
        if (reduced(project).vectors.size() != 2)
        {
            throw ProjectError("Expected the pinned two-vector case.");
        }
        if (edit == "vectors")
        {
            if (!edits.markVector(project, 0, {.frame = 0, .tailX = 22.5, .tailY = 16.75, .componentX = -6.5, .componentY = 8.25}) ||
                !edits.markVector(project, 0, {.frame = 3, .tailX = 100.125, .tailY = 200.5, .componentX = 0, .componentY = -2.5}) ||
                !edits.removeVectorSample(project, 0, 5) || !edits.removeVectorSample(project, 1, 2) ||
                !edits.markVector(project, 1, {.frame = 7, .tailX = 50, .tailY = 60, .componentX = -10, .componentY = 20}))
            {
                throw ProjectError("Could not edit round-trip vectors.");
            }
        }
        else if (edit == "empty-vectors")
        {
            const auto original = reduced(project).vectors.front().samples;
            for (const auto& sample : original)
            {
                if (!edits.removeVectorSample(project, 0, sample.frame))
                {
                    throw ProjectError("Could not clear round-trip vector samples.");
                }
            }
        }
        else if (!reduced(project).vectors.front().samples.empty() ||
                 !edits.markVector(project, 0, {.frame = 4, .tailX = 11.25, .tailY = 22.5, .componentX = 0, .componentY = 0}))
        {
            throw ProjectError("Could not add the first round-trip vector sample.");
        }
    }
    else if (edit == "marks")
    {
        if (reduced(project).pointMasses.size() != 2 || reduced(project).pointMasses.front().marks.empty())
        {
            throw ProjectError("Expected the pinned two-point-mass mark case.");
        }
        const auto original = reduced(project).pointMasses.front().marks.front();
        if (!edits.markPointMass(project, 0, {.frame = original.frame, .x = original.x + 12.5, .y = original.y - 3.25}) ||
            !edits.markPointMass(project, 0, {.frame = 3, .x = 100.125, .y = 200.5}) || !edits.removeMark(project, 1, 0) ||
            !edits.markPointMass(project, 1, {.frame = 7, .x = 50, .y = 60}))
        {
            throw ProjectError("Could not edit round-trip marks.");
        }
    }
    else
    {
        if (reduced(project).pointMasses.size() != 2)
        {
            throw ProjectError("Expected the pinned empty-mark case.");
        }
        if (edit == "empty-marks")
        {
            const auto original = reduced(project).pointMasses.front().marks;
            for (const auto& mark : original)
            {
                if (!edits.removeMark(project, 0, mark.frame))
                {
                    throw ProjectError("Could not clear round-trip marks.");
                }
            }
        }
        else if (!reduced(project).pointMasses.front().marks.empty() ||
                 !edits.markPointMass(project, 0, {.frame = 4, .x = 11.25, .y = 22.5}))
        {
            throw ProjectError("Could not add the first round-trip mark.");
        }
    }
}

} // namespace

const QStringList& corpusEdits()
{
    static const QStringList names{
        "mass",
        "marks",
        "empty-marks",
        "first-mark",
        "vectors",
        "empty-vectors",
        "first-vector",
        "clip",
        "clip-boundary",
        "clip-timing",
        "clip-timing-range",
        "snap-origin",
        "snap-vector",
        "length-unit",
        "mass-unit",
        "time-unit",
        "calibration",
        "keyed-calibration",
        "mixed-calibration",
        "name",
        "unselected-name",
        "vector-name",
        "plot-owner-name",
        "plot-guest-name",
        "center-member-name",
        "attachment-first-name",
        "attachment-last-name",
        "model-booster-name",
        "create-mass",
        "create-empty-mass",
        "create-vector",
        "create-empty-vector",
        "delete-mass",
        "delete-selected-mass",
        "delete-all-masses",
        "delete-vector",
        "delete-all-vectors",
        "delete-plot-owner",
        "delete-plot-guest",
        "delete-first-plot-guest",
        "delete-first-table-owner",
        "delete-selected-table-owner",
        "delete-last-table-owner",
        "delete-all-table-owners",
        "media",
        "media-clip",
        "media-clip-single",
        "media-calibration",
        "media-keyed-calibration",
        "archive-group",
        "archive-group-reverse",
        "movie-tracks-selected-name",
        "movie-tracks-unselected-name",
        "movie-tracks-create",
        "movie-tracks-delete-selected",
        "movie-tracks-delete-unselected",
        "movie-tracks-delete-all",
        "movie-tracks-replace",
        "media-vectors-samples",
        "media-vectors-geometry",
        "media-vectors-empty",
        "media-vectors-authoring",
        "media-vectors-replace",
        "media-vectors-delete-all",
        "media-vectors-keyed-calibration",
    };
    return names;
}

void applyCorpusEdit(model::TrackerDocument& project, TrackEdits& edits, const QString& edit, std::size_t member)
{
    if (!corpusEdits().contains(edit))
        throw ProjectError("Unknown corpus edit: " + edit.toStdString());
    if (const QString vectors = "media-vectors-"; edit.startsWith(vectors))
        return editMediaVectors(project, edits, edit.sliced(vectors.size()));
    const QString tracks = "movie-tracks-";
    if (!edit.startsWith("media") && !edit.startsWith("archive-group") && !edit.startsWith(tracks))
        return editProject(project, edits, edit);
    editMedia(project, edits, member);
    if (edit.startsWith(tracks))
        editMovieTracks(project, edits, edit.sliced(tracks.size()));
    else if (edit == "media-clip" || edit == "media-clip-single")
        editMediaClip(project, edits, edit == "media-clip-single");
    else if (edit == "media-calibration")
        editMovieCalibration(project, edits);
    else if (edit == "media-keyed-calibration")
        editKeyedMovieCalibration(project, edits);
}

} // namespace motrack::test
