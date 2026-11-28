#pragma once

#include "model/families.hpp"
#include "model/object_id.hpp"
#include "model/tracker_document.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/// The rows of the track list (docs/track-ui.md, "Rows"): one per live element of the panel's `tracks`, addressed by
/// identity. Derived from the document on every call and never stored. Standard-only interface; no Qt.
namespace motrack::model
{

/// Whether MoTrack edits the row's track.
enum class TrackRowKind : std::uint8_t
{
    Typed,     ///< A typed family (a point mass or vector in B3): commands edit it.
    Preserved, ///< An Unknown object, kept from the Tracker file: it can only be selected and inspected.
};

/// Where Tracker's Select menu lists a track.
enum class TrackRowGroup : std::uint8_t
{
    User, ///< A track of `TrackerPanel.getUserTracks`.
    Tool, ///< What that list leaves out: the axes, the calibration and measuring tools and perspective tracks.
};

struct TrackRow
{
    ObjectId id{};
    Family family = Family::Unknown;
    /// The exact Tracker class.
    std::string className{};
    /// A typed track's saved name or an Unknown object's TTrack name; empty when the file saves no readable name.
    std::string label{};
    TrackRowKind kind = TrackRowKind::Preserved;
    TrackRowGroup group = TrackRowGroup::User;
    /// Whether a reference slot of the track is bound to an object that has been deleted, which blocks standard export
    /// until the target returns. A saved name that never resolved is not counted.
    bool danglingReference = false;

    bool operator==(const TrackRow&) const = default;
};

/// The group of a track of this exact class, as `TrackerPanel.addTrack` sorts Tracker 6.3.5's classes: `CoordAxes`,
/// `TapeMeasure`, `Protractor`, `CircleFitter`, `Calibration`, `OffsetOrigin` and `PerspectiveTrack` are tools, and any
/// other class, an unknown one included, is a user track.
[[nodiscard]] TrackRowGroup trackRowGroup(std::string_view className) noexcept;

/// One row per live element of the panel's `tracks`: user tracks first, then tools, as Tracker's Select menu lists
/// them, and within each group in export order (the bound objects in baseline order, then created point masses, then
/// created vectors, each in ascending identity; unbound Unknown tracks, which standard export never writes, come
/// last in document order). Removed objects and the singletons are not rows.
[[nodiscard]] std::vector<TrackRow> trackRows(const TrackerDocument& document);

} // namespace motrack::model
