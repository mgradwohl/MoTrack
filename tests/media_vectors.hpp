#pragma once

#include "reduced_documents.hpp"
#include "track_edits.hpp"

#include <QString>

// Public authoring operations shared by native tests and the reference export probe.
// Expected XML and scientific values live in an independent Python oracle.
/// `Project` and `Edits` are the application's pair (a typed document and the `TrackEdits` façade) or the tests'
/// reference pair (a `LegacyProject` and `LegacyTrackEdits`); the reduced model is read through `current()`.
template <typename Project, typename Edits> void editMediaVectors(Project& project, Edits& edits, const QString& mode)
{
    const auto current = [&project]() -> decltype(auto)
    {
        return motrack::test::reduced(project);
    };
    if (current().vectors.size() != 3 || current().vectors[0].name != "vector A" || current().vectors[1].name != "vector B" ||
        current().vectors[2].name != "empty vector" || !current().vectors[2].samples.empty())
        throw motrack::ProjectError("Unexpected media vector baseline.");
    auto before = current();
    int count = 0;
    const auto apply = [&](bool result)
    {
        if (!result)
            throw motrack::ProjectError("Could not edit media vector.");
        ++count;
    };
    if (mode == "keyed-calibration")
    {
        apply(edits.calibrateDistance(project, {.frame = 2, .imageDeltaX = 8, .imageDeltaY = 0, .knownLength = 1, .unit = "cm"}));
        apply(edits.setCoordinateAxes(project, {.frame = 2, .originX = 12, .originY = 16, .positiveX = 20, .positiveY = 16}));
        apply(edits.setCoordinateAxes(project, {.frame = 1, .originX = 6, .originY = 14, .positiveX = 6, .positiveY = 22}));
        apply(edits.markVector(project, 0, {.frame = 0, .tailX = 0, .tailY = 0, .componentX = 4, .componentY = 4}));
        apply(edits.removeVectorSample(project, 0, 2));
        apply(edits.markVector(project, 0, {.frame = 3, .tailX = 32, .tailY = 0, .componentX = -2, .componentY = -4}));
    }
    else if (mode == "samples")
    {
        apply(edits.markVector(project, 0, {.frame = 0, .tailX = 0, .tailY = 0, .componentX = 4, .componentY = 4}));
        apply(edits.removeVectorSample(project, 0, 2));
        apply(edits.markVector(project, 0, {.frame = 3, .tailX = 0, .tailY = 12, .componentX = 4, .componentY = 4}));
        apply(edits.markVector(project, 2, {.frame = 2, .tailX = 32, .tailY = 0, .componentX = -2, .componentY = -4}));
    }
    else if (mode == "geometry")
    {
        apply(edits.setCoordinateAxes(project, {.frame = 1, .originX = 10, .originY = 18, .positiveX = 10, .positiveY = 10}));
        apply(edits.calibrateDistance(project, {.frame = 2, .imageDeltaX = 8, .imageDeltaY = 0, .knownLength = 2, .unit = "cm"}));
        apply(edits.setClipRange(project, 1, 3, 2));
    }
    else if (mode == "empty")
    {
        for (std::size_t index = 0; index < current().vectors.size(); ++index)
            while (!current().vectors[index].samples.empty())
                apply(edits.removeVectorSample(project, index, current().vectors[index].samples.back().frame));
    }
    else if (mode == "authoring")
    {
        apply(edits.renameVector(project, 0, QString::fromUtf8("élève β & <B>").toStdString()));
        apply(edits.removeVector(project, 1));
        apply(edits.createVector(project, QString::fromUtf8("nouvelle β & <C>").toStdString()));
        apply(edits.markVector(project, 2, {.frame = 3, .tailX = 32, .tailY = 0, .componentX = -2, .componentY = -4}));
        apply(edits.createVector(project, "new empty vector"));
    }
    else if (mode == "replace")
    {
        apply(edits.renameVector(project, 1, QString::fromUtf8("élève β & <B>").toStdString()));
        apply(edits.removeVector(project, 0));
        apply(edits.createVector(project, "vector A"));
        apply(edits.markVector(project, 2, {.frame = 2, .tailX = 32, .tailY = 0, .componentX = -2, .componentY = -4}));
    }
    else if (mode == "delete-all")
    {
        while (!current().vectors.empty())
            apply(edits.removeVector(project, current().vectors.size() - 1));
    }
    else
        throw motrack::ProjectError("Unknown media vector scenario.");
    // NOLINTNEXTLINE(performance-unnecessary-copy-initialization): a copy, since the undo below changes the project.
    const auto edited = current();
    before.nextTrackId = edited.nextTrackId;
    for (int index = 0; index < count; ++index)
        if (!edits.undo(project))
            throw motrack::ProjectError("Could not undo media vector edits.");
    if (current() != before)
        throw motrack::ProjectError("Media vector undo changed original identity or data.");
    for (int index = 0; index < count; ++index)
        if (!edits.redo(project))
            throw motrack::ProjectError("Could not redo media vector edits.");
    if (current() != edited)
        throw motrack::ProjectError("Media vector redo changed the edited experiment.");
}
