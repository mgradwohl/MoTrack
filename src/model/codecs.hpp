#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

/// The label and name codecs that standard export applies to edited Tracker text. They are part of the typed
/// model's domain checks (docs/tracker-document.md, "Validation and atomicity"). The implementation classifies
/// characters with Qt Core's QChar tables, linked privately, so the rules match the ones MoTrack has always applied;
/// the interface is standard-only.
namespace motrack::model
{

/// Whether standard export can store `unit` as a Tracker unit label: non-empty, without surrounding white space,
/// at most 256 UTF-16 units of valid UTF-8, and free of control, format and digit characters.
[[nodiscard]] bool isTrackerUnitLabel(std::string_view unit);

/// The first rule of `isTrackerTrackName` that a name breaks, so that a refusal can say which (#401).
enum class TrackNameProblem : std::uint8_t
{
    NotUtf8,            ///< Not valid UTF-8.
    Empty,              ///< No characters.
    TooLong,            ///< More than 4096 UTF-16 units.
    SurroundingSpace,   ///< White space at the start or end.
    Null,               ///< Exactly "null", which Tracker reads as no name.
    Separator,          ///< ',' or ';', which separate names in Tracker's packed views.
    CdataEnd,           ///< "]]>", which would end its CDATA section.
    InvisibleCharacter, ///< A control or format character.
};

/// The rule that `name` breaks as a Tracker track name, or nothing when `isTrackerTrackName(name)`.
[[nodiscard]] std::optional<TrackNameProblem> trackerTrackNameProblem(std::string_view name);

/// Whether standard export can store `name` as a Tracker track name that saved views and references can name again:
/// valid UTF-8 of 1 to 4096 UTF-16 units, without surrounding white space, not "null", free of the packed view
/// separators ',' and ';', of "]]>" (which would end its CDATA section) and of control and format characters.
[[nodiscard]] bool isTrackerTrackName(std::string_view name);

} // namespace motrack::model
