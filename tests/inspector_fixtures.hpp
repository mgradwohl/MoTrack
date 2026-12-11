#pragma once

// What the generic inspector test needs for each family that the inspector presents (docs/track-ui.md, "Testing"): an
// experiment with one track of the family and, for each field it edits, a value that is accepted and one that is not.

#include "model/commands.hpp"
#include "model/families.hpp"
#include "track_ui_bench.hpp"

#include <QString>
#include <QTemporaryDir>

#include <functional>
#include <string_view>
#include <vector>

namespace motrack::test::ui
{

struct FieldSamples
{
    std::string_view field;
    /// Text the user types that the command accepts, and the value it writes.
    QString valid;
    model::CommandValue written;
    /// Text that the field refuses before any command, and the start of the problem that says why.
    QString invalid;
    QString problem;
};

struct InspectorFixture
{
    model::Family family = model::Family::Unknown;
    /// The track's name in the list.
    QString track;
    std::function<QString(const QTemporaryDir&)> write;
    std::vector<FieldSamples> samples;
};

inline const std::vector<InspectorFixture>& inspectorFixtures()
{
    static const std::vector<InspectorFixture> fixtures{
        {.family = model::Family::PointMass,
         .track = "A",
         .write = [](const QTemporaryDir& folder)
         { return writeExperiment(folder, "point-mass.trk", {massTrack("A", {{1, {.x = 3, .y = 4}}}), massTrack("B")}, "A"); },
         .samples = {{.field = "name", .valid = "Ball", .written = std::string("Ball"), .invalid = "", .problem = "Enter a track name."},
                     {.field = "mass", .valid = "2.5", .written = 2.5, .invalid = "0", .problem = "Enter a mass of at least"}}},
        {.family = model::Family::Vector,
         .track = "v (vector)",
         .write = [](const QTemporaryDir& folder) { return writeExperiment(folder, "vector.trk", {vectorTrack("v")}, "v"); },
         .samples = {{.field = "name",
                      .valid = "Push",
                      .written = std::string("Push"),
                      .invalid = "a;b",
                      .problem = "A track name cannot contain a comma or semicolon"}}},
    };
    return fixtures;
}

} // namespace motrack::test::ui
