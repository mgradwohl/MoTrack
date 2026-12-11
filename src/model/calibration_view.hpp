#pragma once

#include "model/families.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/// The effective calibration and the unit labels of a document, derived from its `CoordinatesState` and `PanelState`
/// (B3.4a, docs/track-ui.md §4). Image coordinates are pixels with y downwards; world coordinates are in the document's
/// length unit with y upwards. Frames are original video frames.
namespace motrack::model
{

class TrackerDocument;

/// A point in world coordinates.
struct WorldPoint
{
    double x;
    double y;
};

/// The calibration that applies at an original frame: origin in image pixels, the x axis's angle in degrees
/// (counterclockwise on screen), and image pixels per world unit along each axis.
struct CalibrationTransform
{
    std::int32_t frame;
    double originX;
    double originY;
    double angleDegrees;
    double scaleX;
    double scaleY;

    bool operator==(const CalibrationTransform&) const = default;
};

/// ImageCoordSystem's keys by original frame and its fixed flags. Each key applies from its frame until the next one; a
/// fixed origin or angle takes the last key's value at every frame, and a fixed scale the first key's, as Tracker's
/// loader leaves them.
class CalibrationView
{
  public:
    explicit CalibrationView(const CoordinatesState& coordinates);
    /// `keys` sorted by frame, at most one per frame. Only for adapters that hold the keys in another form.
    CalibrationView(std::vector<CalibrationTransform> keys, bool fixedOrigin, bool fixedAngle, bool fixedScale);

    /// The calibration that applies at `frame`, or nullopt before the first key.
    [[nodiscard]] std::optional<CalibrationTransform> at(std::int32_t frame) const;
    /// An image-pixel point at `frame` in world coordinates, or nullopt where no key applies, a scale is 0 or the
    /// result is not finite.
    [[nodiscard]] std::optional<WorldPoint> world(std::int32_t frame, double imageX, double imageY) const;

  private:
    std::vector<CalibrationTransform> m_Keys;
    bool m_FixedOrigin = false;
    bool m_FixedAngle = false;
    bool m_FixedScale = false;
};

/// The document's calibration, or nullopt when it has no coordinate system.
[[nodiscard]] std::optional<CalibrationView> calibrationView(const TrackerDocument& document);

/// The unit labels a document shows. A panel read from a Tracker file shows Tracker's reading of its saved labels:
/// TrackerPanel keeps its preferred length unit (SI "m") unless the file saves one (#214), assigns a saved mass unit as
/// it is, an empty one included (#315), and VideoPanel keeps the time unit "s" unless the file saves a non-empty one;
/// an unreadable label shows empty. A panel that MoTrack created holds MoTrack's labels, which no Tracker loader reads,
/// so each shows as stored, an empty time unit included; only a missing one takes the default.
struct UnitLabels
{
    std::string length;
    std::string mass;
    std::string time;

    bool operator==(const UnitLabels&) const = default;
};
[[nodiscard]] UnitLabels unitLabels(const PanelState& panel, bool bound);
[[nodiscard]] UnitLabels unitLabels(const TrackerDocument& document);

} // namespace motrack::model
