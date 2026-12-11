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

/// Where Tracker's track control (the track bar's Select menu, `TTrackBar.getSelectTrackPopup`) lists a track.
enum class TrackRowGroup : std::uint8_t
{
    /// A track of `TrackerPanel.getUserTracks`, listed first. The menu lists every one, hidden and locked ones included.
    User,
    /// Listed after the separator: the axes, the calibration tools and the measuring tools. Choosing a hidden one shows
    /// it. Tracker leaves out the axes and the calibration tools that the file's enabled-features configuration turns
    /// off (`TrackerPanel.isEnabled`), which MoTrack does not read: such a tool is still a `Tool` row.
    Tool,
    /// Never listed there: a perspective track, which Tracker saves in `tracks` and uses to autotrack the corners of
    /// its perspective filter. Tracker selects it itself while that filter's dialog is open and deselects it when the
    /// dialog closes; it has no Select menu item, no track button, no entry in Edit > Copy Object and no plot or table
    /// view. The row exists so that every saved track has an identity and a place in export order; a track list
    /// leaves it out or marks it.
    Unlisted,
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
    /// A `Preserved` track that is withheld because part of its data was lost (`UnknownState::withheld`). Its label is
    /// its saved name, or empty when that was lost too.
    bool withheld = false;

    bool operator==(const TrackRow&) const = default;
};

/// The group of a track of this exact class, as `TrackerPanel.addTrack` and `getUserTracks` sort Tracker 6.3.5's
/// classes: `CoordAxes`, `TapeMeasure`, `Protractor`, `CircleFitter`, `Calibration` and `OffsetOrigin` are tools,
/// `PerspectiveTrack` is unlisted, and any other class, an unknown one included, is a user track. No Tracker class
/// extends one of these seven.
[[nodiscard]] TrackRowGroup trackRowGroup(std::string_view className) noexcept;

/// One row per live element of the panel's `tracks`: user tracks, then tools, in the two parts of Tracker's Select
/// menu, then the unlisted tracks, which that menu omits. Within each group rows are in export order (the bound objects
/// in baseline order, then created point masses, then created vectors, each in ascending identity; unbound Unknown
/// tracks, which standard export never writes, come last in document order). Removed objects and the singletons are
/// not rows.
[[nodiscard]] std::vector<TrackRow> trackRows(const TrackerDocument& document);

} // namespace motrack::model
