#include "model/calibration_view.hpp"

#include "model/tracker_document.hpp"
#include "model/tracker_loaders.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>
#include <string_view>
#include <utility>
#include <variant>

namespace motrack::model
{
namespace
{

constexpr std::string_view DEFAULT_MASS_UNIT = "kg";
constexpr std::string_view DEFAULT_TIME_UNIT = "s";

/// Whether the file saves the property, readable or not: an unreadable label shows empty.
bool saved(const Read<std::string>& value)
{
    return value || value.error() != osp::DecodeError::Missing;
}

std::string savedLabel(const Read<std::string>& value, std::string_view fallback)
{
    return saved(value) ? loadedName(value) : std::string(fallback);
}

std::string timeLabel(const Read<std::string>& value)
{
    auto label = loadedName(value);
    return label.empty() ? std::string(DEFAULT_TIME_UNIT) : label;
}

} // namespace

CalibrationView::CalibrationView(const CoordinatesState& coordinates)
    : m_FixedOrigin(coordinates.fixedOrigin.value_or(false)), m_FixedAngle(coordinates.fixedAngle.value_or(false)),
      m_FixedScale(coordinates.fixedScale.value_or(false))
{
    m_Keys.reserve(coordinates.keys.size());
    coordinates.keys.forEach(
        [this](std::int32_t frame, const FrameElement<CoordKey>& key)
        {
            m_Keys.push_back({.frame = frame,
                              .originX = key.value.xOrigin,
                              .originY = key.value.yOrigin,
                              .angleDegrees = key.value.angle,
                              .scaleX = key.value.xScale,
                              .scaleY = key.value.yScale});
        });
}

CalibrationView::CalibrationView(std::vector<CalibrationTransform> keys, bool fixedOrigin, bool fixedAngle, bool fixedScale)
    : m_Keys(std::move(keys)), m_FixedOrigin(fixedOrigin), m_FixedAngle(fixedAngle), m_FixedScale(fixedScale)
{}

std::optional<CalibrationTransform> CalibrationView::at(std::int32_t frame) const
{
    const auto next = std::ranges::upper_bound(m_Keys, frame, {}, &CalibrationTransform::frame);
    if (next == m_Keys.begin())
    {
        return std::nullopt;
    }
    const auto& active = *std::prev(next);
    const auto& origin = m_FixedOrigin ? m_Keys.back() : active;
    const auto& rotation = m_FixedAngle ? m_Keys.back() : active;
    const auto& scale = m_FixedScale ? m_Keys.front() : active;
    return CalibrationTransform{.frame = frame,
                                .originX = origin.originX,
                                .originY = origin.originY,
                                .angleDegrees = rotation.angleDegrees,
                                .scaleX = scale.scaleX,
                                .scaleY = scale.scaleY};
}

std::optional<WorldPoint> CalibrationView::world(std::int32_t frame, double imageX, double imageY) const
{
    const auto key = at(frame);
    if (!key || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return std::nullopt;
    }
    // Invert OSP's world-to-image transform, including the downward image y axis.
    const auto angle = key->angleDegrees * (std::numbers::pi / 180.0);
    const auto cosAngle = std::cos(angle);
    const auto sinAngle = std::sin(angle);
    const auto x = (imageX - key->originX) / key->scaleX;
    const auto y = (imageY - key->originY) / key->scaleY;
    const WorldPoint point{.x = (cosAngle * x) - (sinAngle * y), .y = (-sinAngle * x) - (cosAngle * y)};
    if (!std::isfinite(point.x) || !std::isfinite(point.y))
    {
        return std::nullopt;
    }
    return point;
}

std::optional<CalibrationView> calibrationView(const TrackerDocument& document)
{
    const auto* coordinates = document.singleton(Role::Coordinates);
    const auto* state = coordinates ? std::get_if<CoordinatesState>(coordinates->value.get()) : nullptr;
    return state ? std::optional(CalibrationView(*state)) : std::nullopt;
}

UnitLabels unitLabels(const PanelState& panel, bool bound)
{
    if (!bound)
    {
        const auto stored = [](const Read<std::string>& value, std::string_view fallback)
        {
            return value ? *value : std::string(fallback);
        };
        return {.length = stored(panel.lengthUnit, tracker::DEFAULT_LENGTH_UNIT),
                .mass = stored(panel.massUnit, DEFAULT_MASS_UNIT),
                .time = stored(panel.timeUnit, DEFAULT_TIME_UNIT)};
    }
    return {.length = savedLabel(panel.lengthUnit, tracker::DEFAULT_LENGTH_UNIT),
            .mass = savedLabel(panel.massUnit, DEFAULT_MASS_UNIT),
            .time = timeLabel(panel.timeUnit)};
}

UnitLabels unitLabels(const TrackerDocument& document)
{
    const auto& panel = *document.singleton(Role::Panel);
    return unitLabels(std::get<PanelState>(*panel.value), panel.binding.has_value());
}

} // namespace motrack::model
