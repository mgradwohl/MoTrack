#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace motrack
{

inline constexpr double MIN_POINT_MASS = 1e-30;
inline constexpr auto MAX_TRACKER_XML_BYTES = std::size_t{32} * 1024 * 1024;
using TrackId = std::uint64_t;

struct Mark
{
    int frame;
    double x;
    double y;
    bool operator==(const Mark&) const = default;
};

struct PointMass
{
    std::string name;
    std::vector<Mark> marks;
    double mass = 1.0;
    TrackId id = 0;
    bool operator==(const PointMass&) const = default;
};

struct VectorSample
{
    int frame;
    double tailX;
    double tailY;
    double componentX;
    double componentY;
    bool operator==(const VectorSample&) const = default;
};

struct VectorTrack
{
    std::string name;
    std::vector<VectorSample> samples;
    TrackId id = 0;
    bool operator==(const VectorTrack&) const = default;
};

struct Clip
{
    int firstFrame = 0;
    int stepSize = 1;
    std::optional<int> stepCount;
    std::vector<std::string> mediaReferences;
    std::optional<double> frameDurationMs;
    double startTimeMs = 0.0;
    std::optional<int> sourceFrameCount = std::nullopt;
    bool operator==(const Clip&) const = default;
};

struct CalibrationKey
{
    int frame;
    double originX;
    double originY;
    double angleDegrees;
    double scaleX;
    double scaleY;
    bool operator==(const CalibrationKey&) const = default;
};

struct Calibration
{
    /// Sorted by original video frame. Each key applies until the next key.
    std::vector<CalibrationKey> keyframes;
    bool fixedOrigin = false;
    bool fixedAngle = false;
    bool fixedScale = false;
    bool operator==(const Calibration&) const = default;
};

struct LegacyProject
{
    std::string version;
    std::string description;
    Clip clip;
    std::optional<Calibration> calibration;
    std::string lengthUnit;
    std::string massUnit = "kg";
    /// Display label for the analysis time base; changing it does not convert stored times.
    std::string timeUnit = "s";
    std::vector<PointMass> pointMasses;
    std::vector<VectorTrack> vectors{};
    std::vector<std::string> unsupportedTrackTypes;
    /// Document-scoped allocation counter. Never rewind after deleting or undoing a track.
    TrackId nextTrackId = 1;
    bool operator==(const LegacyProject&) const = default;
};

class ProjectError : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

enum class TrackKind : std::uint8_t
{
    PointMass,
    Vector
};

struct TrackSourceBinding
{
    TrackId trackId;
    /// Zero-based ordinal among all direct property children of the original tracks property.
    std::size_t sourceIndex;
    TrackKind kind;
    bool operator==(const TrackSourceBinding&) const = default;
};

/// Revisions of MoTrack's reading of a Tracker source. Native documents record the revision their typed values follow
/// as `trackerReading`, numbered like the `readerRevision` of native version 7 (docs/tracker-document.md §3).
enum class TrackerReading : std::uint8_t
{
    /// Before #313/#314: track frames at their saved indices, ignoring a clip frame shift, and a coordinate system
    /// with a duplicate key read as no calibration. Kept only to recognize values saved by that reader.
    SavedIndices = 0,
    /// Tracker 6.3.5's loader: the clip frame shift applies and the last of duplicate coordinate keys wins.
    FrameShift = 1,
    /// Track `framedata` slots as Java's array loader assigns them too: the last of duplicate indices wins, a null one
    /// included (part of #315).
    LastTrackSlot = 2,
    /// A saved `mass_unit` shows as saved, an empty one included, as TrackerPanel.Loader assigns it (#315); earlier
    /// revisions showed "kg" for an empty or unreadable one.
    SavedMassUnit = 3,
};
inline constexpr auto CURRENT_TRACKER_READING = TrackerReading::SavedMassUnit;

/// Immutable import baseline, kept separately from editable measurements. Bytes retain the XML encoding,
/// comments, unknown objects and properties. This is not a serialization of subsequent edits.
struct TrackerSource
{
    std::string xml;
    /// Null means source associations were never recorded, including migration from native versions 1-3.
    /// Known bindings retain deleted tracks so their source objects can later be removed on export.
    std::optional<std::vector<TrackSourceBinding>> bindings = std::nullopt;
};

struct ImportedTrackerProject
{
    LegacyProject project;
    TrackerSource source;
};

LegacyProject parseLegacyProject(std::string_view xml);
/// Parse an owned XML snapshot and retain its original object associations.
ImportedTrackerProject parseTrackerProject(std::string xml);
LegacyProject readLegacyProject(const std::filesystem::path& path);
/// Reads and parses one bounded snapshot, retaining exactly the bytes that produced the project.
ImportedTrackerProject readTrackerProject(const std::filesystem::path& path);
/// Reads one bounded snapshot of a Tracker file's bytes. Throws ProjectError when it cannot be read or is too large.
[[nodiscard]] std::string readTrackerXml(const std::filesystem::path& path);
/// Validate source XML and, when known, complete and unambiguous bindings to its editable track objects.
/// Deleted track IDs are allowed, but all bound IDs must remain reserved by the document counter. Without bindings the
/// source only has to parse, so one the current reader refuses to import stays preserved (#315).
void validateTrackerSource(const TrackerSource& source, const LegacyProject& project);

} // namespace motrack
