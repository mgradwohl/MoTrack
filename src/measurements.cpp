#include "measurements.hpp"

#include "model/families.hpp"
#include "model/track_rows.hpp"
#include "model/tracker_document.hpp"
#include "science/analysis/data_analysis.hpp"
#include "science/motion/motion_derivatives.hpp"
#include "science/motion/motion_types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iterator>
#include <limits>
#include <locale>
#include <numbers>
#include <optional>
#include <ranges>
#include <sstream>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace motrack
{
model::ClipTimeline clipTimeline(const Clip& clip)
{
    return {.firstFrame = clip.firstFrame,
            .stepSize = clip.stepSize,
            .stepCount = clip.stepCount,
            .frameDurationMs = clip.frameDurationMs,
            .startTimeMs = clip.startTimeMs,
            .media = !clip.mediaReferences.empty(),
            .sourceFrameCount = clip.sourceFrameCount};
}

model::CalibrationView calibrationView(const Calibration& calibration)
{
    std::vector<model::CalibrationTransform> keys;
    keys.reserve(calibration.keyframes.size());
    for (const auto& key : calibration.keyframes)
    {
        keys.push_back({.frame = key.frame,
                        .originX = key.originX,
                        .originY = key.originY,
                        .angleDegrees = key.angleDegrees,
                        .scaleX = key.scaleX,
                        .scaleY = key.scaleY});
    }
    return {std::move(keys), calibration.fixedOrigin, calibration.fixedAngle, calibration.fixedScale};
}

bool supportsConstantClipTimingEdits(const model::TrackerDocument& document)
{
    return model::supportsConstantClipTimingEdits(document.media().references, document.unknownTrackClasses());
}

bool supportsConstantClipTimingEdits(const LegacyProject& project)
{
    return model::supportsConstantClipTimingEdits(project.clip.mediaReferences, project.unsupportedTrackTypes);
}

bool validConstantClipTiming(const Clip& clip)
{
    return model::validConstantClipTiming(clipTimeline(clip));
}

std::optional<int> clipStepOfFrame(const Clip& clip, int frame)
{
    return model::clipStepOfFrame(clipTimeline(clip), frame);
}

std::optional<int> clipFrameOfStep(const Clip& clip, int step)
{
    return model::clipFrameOfStep(clipTimeline(clip), step);
}

std::optional<double> clipFrameTimeMs(const Clip& clip, int frame)
{
    return model::clipFrameTimeMs(clipTimeline(clip), frame);
}

namespace
{

bool includesFrame(const model::ClipTimeline& clip, std::int32_t frame)
{
    return model::clipStepOfFrame(clip, frame).has_value();
}

/// A saved mark of a point mass, in image pixels at an original frame.
struct PlotMark
{
    std::int32_t frame;
    double x;
    double y;
};

/// A point mass as the CSV and the plots read it.
struct MassMarks
{
    std::string name;
    double mass = 1.0;
    std::vector<PlotMark> marks;
};

MassMarks massMarks(const PointMass& track)
{
    MassMarks result{.name = track.name, .mass = track.mass, .marks = {}};
    result.marks.reserve(track.marks.size());
    for (const auto& mark : track.marks)
    {
        result.marks.push_back({.frame = mark.frame, .x = mark.x, .y = mark.y});
    }
    return result;
}

MassMarks massMarks(const model::PointMassState& state)
{
    MassMarks result{.name = model::loadedName(state.name), .mass = model::loadedMass(state), .marks = {}};
    result.marks.reserve(state.marks.size());
    state.marks.forEach([&result](std::int32_t frame, const model::FrameElement<model::Mark>& mark)
                        { result.marks.push_back({.frame = frame, .x = mark.value.x, .y = mark.value.y}); });
    return result;
}

/// The live point mass `id`, or nullptr.
const model::PointMassState* livePointMass(const model::TrackerDocument& document, model::ObjectId id)
{
    const auto* object = document.object(id);
    if (object == nullptr || object->role != model::Role::Track || object->state != model::ObjectState::Live)
    {
        return nullptr;
    }
    return std::get_if<model::PointMassState>(object->value.get());
}

void writeCsvField(std::ostream& output, std::string_view value)
{
    if (value.find_first_of(",\"\r\n") == std::string_view::npos)
    {
        output << value;
        return;
    }
    output << '"';
    for (const char character : value)
    {
        if (character == '"')
        {
            output << '"';
        }
        output << character;
    }
    output << '"';
}

} // namespace

std::optional<CalibrationKey> calibrationAt(const Calibration& calibration, int frame)
{
    const auto key = model::calibrationAt(std::span<const CalibrationKey>(calibration.keyframes),
                                          calibration.fixedOrigin,
                                          calibration.fixedAngle,
                                          calibration.fixedScale,
                                          frame);
    if (!key)
    {
        return std::nullopt;
    }
    return CalibrationKey{.frame = key->frame,
                          .originX = key->originX,
                          .originY = key->originY,
                          .angleDegrees = key->angleDegrees,
                          .scaleX = key->scaleX,
                          .scaleY = key->scaleY};
}

std::optional<WorldPoint> worldPosition(const Calibration& calibration, const Mark& mark)
{
    const auto key = model::calibrationAt(std::span<const CalibrationKey>(calibration.keyframes),
                                          calibration.fixedOrigin,
                                          calibration.fixedAngle,
                                          calibration.fixedScale,
                                          mark.frame);
    return key ? model::worldPoint(*key, mark.x, mark.y) : std::nullopt;
}

std::optional<double> pointDistance(WorldPoint first, WorldPoint second)
{
    const auto distance = std::hypot(second.x - first.x, second.y - first.y);
    return std::isfinite(distance) ? std::optional(distance) : std::nullopt;
}

std::optional<double> interiorAngleDegrees(WorldPoint vertex, WorldPoint first, WorldPoint second)
{
    const auto firstLength = pointDistance(vertex, first);
    const auto secondLength = pointDistance(vertex, second);
    if (!firstLength || !secondLength || *firstLength == 0.0 || *secondLength == 0.0)
    {
        return std::nullopt;
    }
    const auto ax = (first.x - vertex.x) / *firstLength;
    const auto ay = (first.y - vertex.y) / *firstLength;
    const auto bx = (second.x - vertex.x) / *secondLength;
    const auto by = (second.y - vertex.y) / *secondLength;
    return std::atan2(std::abs(ax * by - ay * bx), ax * bx + ay * by) * (180.0 / std::numbers::pi);
}

namespace
{

std::string measurementsCsv(std::span<const MassMarks> masses,
                            const model::ClipTimeline& clip,
                            const std::optional<model::CalibrationView>& calibration,
                            std::string_view lengthUnit)
{
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::setprecision(std::numeric_limits<double>::max_digits10);
    output << "track,frame,image_x_px,image_y_px,world_x,world_y,length_unit\r\n";
    for (const auto& track : masses)
    {
        for (const auto& mark : track.marks)
        {
            if (!includesFrame(clip, mark.frame))
            {
                continue;
            }
            writeCsvField(output, track.name);
            output << ',' << mark.frame << ',' << mark.x << ',' << mark.y << ',';
            const auto point = calibration ? calibration->world(mark.frame, mark.x, mark.y) : std::nullopt;
            if (point)
            {
                output << point->x << ',' << point->y << ',';
                writeCsvField(output, lengthUnit);
            }
            else
            {
                output << ",,";
            }
            output << "\r\n";
        }
    }
    return output.str();
}

} // namespace

std::string measurementsCsv(const model::TrackerDocument& document)
{
    std::vector<MassMarks> masses;
    for (const auto& row : model::trackRows(document))
    {
        if (const auto* mass = livePointMass(document, row.id))
        {
            masses.push_back(massMarks(*mass));
        }
    }
    return measurementsCsv(masses, model::clipTimeline(document), model::calibrationView(document), model::unitLabels(document).length);
}

std::string measurementsCsv(const LegacyProject& project)
{
    std::vector<MassMarks> masses;
    masses.reserve(project.pointMasses.size());
    for (const auto& track : project.pointMasses)
    {
        masses.push_back(massMarks(track));
    }
    return measurementsCsv(masses,
                           clipTimeline(project.clip),
                           project.calibration ? std::optional(calibrationView(*project.calibration)) : std::nullopt,
                           project.lengthUnit);
}

double movieTimeScale(std::optional<double> savedFrameDurationMs, const model::ClipTimeline& clip, std::span<const double> frameTimes)
{
    if (!savedFrameDurationMs || !std::isfinite(*savedFrameDurationMs) || *savedFrameDurationMs <= 0.0 || frameTimes.empty() ||
        clip.firstFrame < 0 || std::cmp_greater_equal(clip.firstFrame, frameTimes.size()))
    {
        return 1.0;
    }
    const auto last = static_cast<std::int64_t>(frameTimes.size()) - 1;
    auto end = last;
    if (clip.stepCount)
    {
        end = std::min(last, std::int64_t{clip.firstFrame} + (std::int64_t{std::max(*clip.stepCount, 1)} - 1) * clip.stepSize);
    }
    const auto first = static_cast<std::size_t>(clip.firstFrame);
    if (end <= clip.firstFrame)
    {
        return 1.0; // Tracker's average is 0 then, and its factor is not set.
    }
    const auto averageMs =
        1000.0 * (frameTimes[static_cast<std::size_t>(end)] - frameTimes[first]) / static_cast<double>(end - clip.firstFrame);
    if (!std::isfinite(averageMs) || averageMs <= 0.0)
    {
        return 1.0;
    }
    return *savedFrameDurationMs / averageMs;
}

double movieTimeScale(std::optional<double> savedFrameDurationMs, const Clip& clip, std::span<const double> frameTimes)
{
    return movieTimeScale(savedFrameDurationMs, clipTimeline(clip), frameTimes);
}

MoviePlotTiming moviePlotTiming(std::optional<double> savedFrameDurationMs,
                                const model::ClipTimeline& clip,
                                std::span<const double> frameTimes,
                                bool alignMovieToClip)
{
    const auto scale = movieTimeScale(savedFrameDurationMs, clip, frameTimes);
    const auto first = clip.firstFrame;
    const bool aligned = alignMovieToClip && first >= 0 && std::cmp_less(first, frameTimes.size());
    return {.scale = scale,
            .offsetSeconds = aligned ? clip.startTimeMs / 1000.0 - scale * frameTimes[static_cast<std::size_t>(first)] : 0.0};
}

MoviePlotTiming
moviePlotTiming(std::optional<double> savedFrameDurationMs, const Clip& clip, std::span<const double> frameTimes, bool alignMovieToClip)
{
    return moviePlotTiming(savedFrameDurationMs, clipTimeline(clip), frameTimes, alignMovieToClip);
}

namespace
{

PlotSeries measurementPlot(const MassMarks* mass,
                           const model::ClipTimeline& clip,
                           const std::optional<model::CalibrationView>& calibration,
                           const std::string& timeUnit,
                           PlotQuantity quantity,
                           std::span<const double> frameTimes,
                           double presentationOffsetSeconds,
                           FrameTimeBase frameTimeBase,
                           double timeScale)
{
    const auto frameDurationMs = clip.frameDurationMs.value_or(0.0);
    const auto displayOffset = frameTimes.empty() ? 0.0 : presentationOffsetSeconds;
    PlotSeries series{
        .samples = {}, .timed = !frameTimes.empty() || frameDurationMs > 0.0, .calibrated = calibration.has_value(), .timeUnit = timeUnit};
    const bool position = quantity == PlotQuantity::PositionX || quantity == PlotQuantity::PositionY;
    if (mass == nullptr || (!position && !series.timed))
    {
        return series;
    }

    const bool vertical = quantity == PlotQuantity::PositionY || quantity == PlotQuantity::VelocityY ||
                          quantity == PlotQuantity::AccelerationY || quantity == PlotQuantity::MomentumY;
    // The plotted time of an original frame in seconds, before the presentation offset: the decoded frame
    // time (NaN beyond the decoded frames), the saved constant timing, or the frame number when untimed.
    const auto frameTime = [&](std::int32_t frame)
    {
        if (!frameTimes.empty())
        {
            return frame >= 0 && std::cmp_less(frame, frameTimes.size()) ? timeScale * frameTimes[static_cast<std::size_t>(frame)]
                                                                         : std::numeric_limits<double>::quiet_NaN();
        }
        const auto time = model::clipFrameTimeMs(clip, frame);
        return time ? *time / 1000.0 : static_cast<double>(frame);
    };
    std::vector<science::FramePosition> marks;
    for (const auto& mark : mass->marks)
    {
        if (!includesFrame(clip, mark.frame))
        {
            continue;
        }
        const auto point =
            calibration ? calibration->world(mark.frame, mark.x, mark.y) : std::optional(WorldPoint{.x = mark.x, .y = mark.y});
        const auto horizontal = frameTime(mark.frame);
        if (!point || !std::isfinite(horizontal + displayOffset) || !std::isfinite(point->x) || !std::isfinite(point->y))
        {
            continue;
        }
        if (position)
        {
            series.samples.push_back(
                {.frame = mark.frame, .horizontal = horizontal + displayOffset, .vertical = vertical ? point->y : point->x});
        }
        else
        {
            marks.push_back({.frame = mark.frame, .position = {.x = point->x, .y = point->y}});
        }
    }
    if (position)
    {
        return series;
    }

    // Tracker's default algorithm (Finite Difference: velocity spill 1, acceleration spill 2) on the clip
    // steps, as PointMass.refreshData computes it (docs/motion-kernels.md). A derivative needs every step of
    // its window, so each run of consecutive marked steps is evaluated on its own; a later mark on a frame
    // replaces an earlier one, like Tracker's step array.
    std::ranges::stable_sort(marks, {}, &science::FramePosition::frame);
    std::vector<science::FramePosition> steps;
    for (const auto& mark : marks)
    {
        if (!steps.empty() && steps.back().frame == mark.frame)
        {
            steps.back() = mark;
        }
        else
        {
            steps.push_back(mark);
        }
    }
    const bool acceleration = quantity == PlotQuantity::AccelerationX || quantity == PlotQuantity::AccelerationY;
    const auto stride = clip.stepSize;
    for (auto begin = steps.begin(); begin != steps.end();)
    {
        auto end = std::next(begin);
        while (end != steps.end() && end->frame - std::prev(end)->frame == stride)
        {
            ++end;
        }
        std::vector<std::optional<science::PlanarValue>> positions;
        std::vector<double> times;
        for (const auto& mark : std::ranges::subrange(begin, end))
        {
            positions.emplace_back(mark.position);
            // Tracker's media-free step time is (k * duration * stride + start) / 1000 for clip step k, in that
            // operand order (StepperClipControl.getStepTime, VideoPlayer.getStepTime). Omitting the start time
            // shifts every step alike, so intervals are unchanged (bit for bit when the start is 0) and a large
            // time origin cannot distort them by rounding. Decoded frame times are used as they are.
            const auto clipStep = (std::int64_t{mark.frame} - clip.firstFrame) / stride;
            times.push_back(frameTimes.empty() ? static_cast<double>(clipStep) * frameDurationMs * static_cast<double>(stride) / 1000.0
                                               : frameTime(mark.frame));
        }
        const science::ClipLattice lattice{.firstFrame = begin->frame, .stepSize = stride, .stepCount = static_cast<int>(positions.size())};
        // Constant timing is evenly spaced by definition: Tracker's values. Decoded frame times get Tracker's
        // values wherever a window is evenly spaced within the timestamps' precision (the stream's time base, or
        // 1 ms for whole-millisecond timestamps in finer ticks), and a time-aware five-point fit elsewhere (#87,
        // #331, #335; docs/motion-kernels.md).
        const auto motion =
            frameTimes.empty() ? science::pointMassDerivatives(science::TRACKER_DEFAULT_DERIVATIVE_ALGORITHM, lattice, positions, times)
                               : science::measuredTimeDerivatives(lattice, positions, times, timeScale * frameTimeBase.resolutionSeconds());
        for (std::size_t step = 0; step < positions.size(); ++step)
        {
            const auto& derivative = acceleration ? motion.acceleration[step] : motion.velocity[step];
            if (!derivative)
            {
                continue;
            }
            const bool speed = quantity == PlotQuantity::Speed || quantity == PlotQuantity::KineticEnergy;
            auto value = speed ? std::hypot(derivative->x, derivative->y) : (vertical ? derivative->y : derivative->x);
            if (quantity == PlotQuantity::KineticEnergy)
            {
                value = 0.5 * mass->mass * value * value;
            }
            else if (quantity == PlotQuantity::MomentumX || quantity == PlotQuantity::MomentumY)
            {
                value *= mass->mass;
            }
            const auto frame = lattice.frame(static_cast<int>(step));
            if (std::isfinite(value))
            {
                series.samples.push_back({.frame = frame, .horizontal = frameTime(frame) + displayOffset, .vertical = value});
            }
        }
        begin = end;
    }
    return series;
}

} // namespace

PlotSeries measurementPlot(const model::TrackerDocument& document,
                           model::ObjectId track,
                           PlotQuantity quantity,
                           std::span<const double> frameTimes,
                           double presentationOffsetSeconds,
                           FrameTimeBase frameTimeBase,
                           double timeScale)
{
    const auto* state = livePointMass(document, track);
    const auto mass = state ? std::optional(massMarks(*state)) : std::nullopt;
    return measurementPlot(mass ? &*mass : nullptr,
                           model::clipTimeline(document),
                           model::calibrationView(document),
                           model::unitLabels(document).time,
                           quantity,
                           frameTimes,
                           presentationOffsetSeconds,
                           frameTimeBase,
                           timeScale);
}

PlotSeries measurementPlot(const LegacyProject& project,
                           std::size_t track,
                           PlotQuantity quantity,
                           std::span<const double> frameTimes,
                           double presentationOffsetSeconds,
                           FrameTimeBase frameTimeBase,
                           double timeScale)
{
    const auto mass = track < project.pointMasses.size() ? std::optional(massMarks(project.pointMasses[track])) : std::nullopt;
    return measurementPlot(mass ? &*mass : nullptr,
                           clipTimeline(project.clip),
                           project.calibration ? std::optional(calibrationView(*project.calibration)) : std::nullopt,
                           project.timeUnit,
                           quantity,
                           frameTimes,
                           presentationOffsetSeconds,
                           frameTimeBase,
                           timeScale);
}

std::string plotCsv(const PlotSeries& series, std::string_view quantity)
{
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::setprecision(std::numeric_limits<double>::max_digits10);
    output << "frame,";
    if (series.timed)
    {
        writeCsvField(output, "time_" + series.timeUnit);
        output << ',';
    }
    writeCsvField(output, quantity);
    output << "\r\n";
    for (const auto& sample : series.samples)
    {
        output << sample.frame << ',';
        if (series.timed)
        {
            output << sample.horizontal << ',';
        }
        output << sample.vertical << "\r\n";
    }
    return output.str();
}

std::optional<LinearFit> fitStraightLine(std::span<const PlotSample> samples)
{
    std::size_t count = 0;
    double meanX = 0.0;
    double meanY = 0.0;
    double varianceX = 0.0;
    double varianceY = 0.0;
    double covariance = 0.0;
    // Update the centered sums directly to preserve precision when coordinates have a large offset.
    for (const auto& sample : samples)
    {
        if (!std::isfinite(sample.horizontal) || !std::isfinite(sample.vertical))
        {
            continue;
        }
        const auto deltaX = sample.horizontal - meanX;
        const auto deltaY = sample.vertical - meanY;
        const auto size = static_cast<double>(++count);
        meanX += deltaX / size;
        meanY += deltaY / size;
        varianceX += deltaX * (sample.horizontal - meanX);
        varianceY += deltaY * (sample.vertical - meanY);
        covariance += deltaX * (sample.vertical - meanY);
    }
    if (count < 2 || varianceX <= 0.0 || !std::isfinite(varianceX) || !std::isfinite(varianceY) || !std::isfinite(covariance))
    {
        return std::nullopt;
    }
    const auto slope = covariance / varianceX;
    const auto intercept = std::fma(-slope, meanX, meanY);
    if (!std::isfinite(slope) || !std::isfinite(intercept))
    {
        return std::nullopt;
    }
    // R-squared is the Corrected one of the shared kernel, the value that a Corrected linear fit shows for the same
    // samples (#268, #426): none with fewer than three samples or for a constant quantity, and otherwise from 0 to 1.
    std::vector<double> horizontal;
    std::vector<double> vertical;
    horizontal.reserve(count);
    vertical.reserve(count);
    for (const auto& sample : samples)
    {
        if (std::isfinite(sample.horizontal) && std::isfinite(sample.vertical))
        {
            horizontal.push_back(sample.horizontal);
            vertical.push_back(sample.vertical);
        }
    }
    const double correlation = science::correctedLinearCorrelation(horizontal, vertical).rSquared;
    return LinearFit{
        .slope = slope, .intercept = intercept, .rSquared = std::isfinite(correlation) ? std::optional(correlation) : std::nullopt};
}

} // namespace motrack
