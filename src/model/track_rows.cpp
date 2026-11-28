#include "model/track_rows.hpp"

#include "model/dependencies/dependency_graph.hpp"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace motrack::model
{
namespace
{

constexpr std::string_view TRACKER_PACKAGE = "org.opensourcephysics.cabrillo.tracker.";

// The classes TrackerPanel.getUserTracks leaves out (Tracker 6.3.5, TrackerPanel.addTrack's switch on the base type):
// the axes; the calibration tools (a calibration tape or stick, the offset origin and calibration points); the
// measuring tools (a read-only tape, the protractor and the circle fitter); and perspective tracks. A TapeMeasure is a
// calibration or a measuring tool by its saved `readonly` flag, and a tool either way.
constexpr std::array<std::string_view, 7> TOOL_CLASSES{
    "CoordAxes",
    "TapeMeasure",
    "Protractor",
    "CircleFitter",
    "Calibration",
    "OffsetOrigin",
    "PerspectiveTrack",
};

/// Where a live track stands in the export order: the bound objects by baseline node (which follows the source), then
/// created point masses and created vectors by identity, then the unbound Unknown tracks as the document lists them.
struct ExportPlace
{
    int section = 0;
    std::uint64_t order = 0;

    auto operator<=>(const ExportPlace&) const = default;
};

ExportPlace exportPlace(const ObjectSlot& object, std::size_t index)
{
    if (object.binding)
    {
        return {.section = 0, .order = std::to_underlying(*object.binding)};
    }
    switch (object.family())
    {
    case Family::PointMass:
        return {.section = 1, .order = object.id.value};
    case Family::Vector:
        return {.section = 2, .order = object.id.value};
    default:
        return {.section = 3, .order = index};
    }
}

/// Whether one of the object's references is bound to an identity that is no longer live.
bool danglingReference(const DependencyGraph& graph, ObjectId id)
{
    return std::ranges::any_of(std::array{Facet::Definition, Facet::Geometry, Facet::Data},
                               [&](Facet facet)
                               {
                                   return std::ranges::any_of(graph.dependencies({.object = id, .facet = facet}),
                                                              [&](const Dependency& dependency)
                                                              { return dependency.target && !graph.contains(*dependency.target); });
                               });
}

} // namespace

TrackRowGroup trackRowGroup(std::string_view className) noexcept
{
    if (!className.starts_with(TRACKER_PACKAGE))
    {
        return TrackRowGroup::User;
    }
    className.remove_prefix(TRACKER_PACKAGE.size());
    return std::ranges::find(TOOL_CLASSES, className) != TOOL_CLASSES.end() ? TrackRowGroup::Tool : TrackRowGroup::User;
}

std::vector<TrackRow> trackRows(const TrackerDocument& document)
{
    std::vector<std::pair<ExportPlace, const ObjectSlot*>> tracks;
    const auto objects = document.objects();
    for (std::size_t index = 0; index < objects.size(); ++index)
    {
        if (objects[index].role == Role::Track && objects[index].state == ObjectState::Live)
        {
            tracks.emplace_back(exportPlace(objects[index], index), &objects[index]);
        }
    }
    std::ranges::sort(tracks, {}, [](const auto& track) { return track.first; });
    std::vector<TrackRow> rows;
    rows.reserve(tracks.size());
    for (const auto& [place, object] : tracks)
    {
        const auto family = object->family();
        rows.push_back({.id = object->id,
                        .family = family,
                        .className = object->className,
                        .label = graphLabel(*object).value_or(std::string()),
                        .kind = family == Family::Unknown ? TrackRowKind::Preserved : TrackRowKind::Typed,
                        .group = trackRowGroup(object->className),
                        .danglingReference = danglingReference(document.graph(), object->id)});
    }
    std::ranges::stable_partition(rows, [](const TrackRow& row) { return row.group == TrackRowGroup::User; });
    return rows;
}

} // namespace motrack::model
