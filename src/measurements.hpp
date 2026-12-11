#pragma once

#include "frame_time_base.hpp"
#include "legacy_project.hpp"
#include "model/calibration_view.hpp"
#include "model/clip_view.hpp"
#include "model/object_id.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace motrack
{
namespace model
{
class TrackerDocument;
}

using WorldPoint = model::WorldPoint;

enum class PlotQuantity : std::uint8_t
{
    PositionX,
    PositionY,
    VelocityX,
    VelocityY,
    Speed,
    AccelerationX,
    AccelerationY,
    MomentumX,
    MomentumY,
    KineticEnergy,
};

struct PlotSample
{
    int frame;
    double horizontal;
    double vertical;
};

struct PlotSeries
{
    std::vector<PlotSample> samples;
    bool timed = false;
    bool calibrated = false;
    std::string timeUnit = "s";
};

struct LinearFit
{
    double slope;
    double intercept;
    std::optional<double> rSquared;
};

// Adapters of the legacy view's `Clip` and `Calibration` to the model's clip and calibration views
// (`model/clip_view.hpp`, `model/calibration_view.hpp`), which hold the rules. Only code that still reads the legacy
// view uses them; B3.5b removes them with it.

/// The model's clip timeline of a legacy clip.
[[nodiscard]] model::ClipTimeline clipTimeline(const Clip& clip);
/// The model's calibration view of a legacy calibration.
[[nodiscard]] model::CalibrationView calibrationView(const Calibration& calibration);

/// `model::clipStepOfFrame` of a legacy clip.
[[nodiscard]] std::optional<int> clipStepOfFrame(const Clip& clip, int frame);
/// `model::clipFrameOfStep` of a legacy clip.
[[nodiscard]] std::optional<int> clipFrameOfStep(const Clip& clip, int step);
/// `model::clipFrameTimeMs` of a legacy clip.
[[nodiscard]] std::optional<double> clipFrameTimeMs(const Clip& clip, int frame);
/// `model::CalibrationView::at` of a legacy calibration.
[[nodiscard]] std::optional<CalibrationKey> calibrationAt(const Calibration& calibration, int frame);
/// `model::CalibrationView::world` of a saved image-pixel mark, at its original frame.
[[nodiscard]] std::optional<WorldPoint> worldPosition(const Calibration& calibration, const Mark& mark);
[[nodiscard]] std::optional<double> pointDistance(WorldPoint first, WorldPoint second);
[[nodiscard]] std::optional<double> interiorAngleDegrees(WorldPoint vertex, WorldPoint first, WorldPoint second);

/// Checks a media-free constant timebase over original frames (0..500000), in milliseconds.
/// Every frame must have a finite, strictly increasing time both in milliseconds and seconds.
/// Adjacent absolute timestamps must retain the requested interval within relative 1e-9. The rule belongs to the
/// typed model (model::validConstantClipTiming), whose commands check it; this applies it to the legacy view.
[[nodiscard]] bool validConstantClipTiming(const Clip& clip);

/// Timing edits/history require media-free projects with no unverified model or data time source.
/// Point masses, independent vectors and retained axes/protractors are currently supported. The guard itself
/// belongs to the typed model (model::supportsConstantClipTimingEdits); this applies it to a document.
[[nodiscard]] bool supportsConstantClipTimingEdits(const model::TrackerDocument& document);
/// The same guard on the legacy view.
[[nodiscard]] bool supportsConstantClipTimingEdits(const LegacyProject& project);

/// Exports the saved marks of the live point masses that fall inside the clip, one row per mark, the point masses in
/// export order (`model::trackRows`). Unknown world coordinates stay blank.
[[nodiscard]] std::string measurementsCsv(const model::TrackerDocument& document);
/// The same export of the legacy view.
[[nodiscard]] std::string measurementsCsv(const LegacyProject& project);

/// Plots one quantity of a point mass against time (seconds, or frame numbers when untimed). A track that is not a live
/// point mass gives an empty series.
///
/// `frameTimes` are decoded movie times in seconds from the movie's first frame, indexed by original frame
/// number, and `frameTimeBase` is the stream time base they were quantized to, with the precision inferred from
/// the timestamps; its resolutionSeconds() is what the evenly spaced test allows. `timeScale` (movieTimeScale) multiplies
/// both the decoded times and that precision before anything else uses them. Without frame times the saved
/// constant timing applies. Positions are world coordinates in the project's length unit (image pixels when
/// uncalibrated), velocity is per second, acceleration per second squared, momentum and kinetic energy use
/// the point mass's mass. Sample frames are original frame numbers; horizontal values include
/// `presentationOffsetSeconds` for decoded times.
///
/// Derived quantities follow Tracker's default Finite Difference algorithm on the clip steps: velocity
/// (x[k+1] - x[k-1]) / 2 and acceleration (2x[k-2] - x[k-1] - 2x[k] - x[k+1] + 2x[k+2]) / 7 per step, scaled
/// by the mean step interval (motrack_motion's pointMassDerivatives). A value needs every clip step of its
/// window (three for velocity, five for acceleration); missing values stay absent, never zero. Where decoded
/// times are not evenly spaced within the timestamps' precision, velocity is the time-aware three-point slope and
/// acceleration the time-aware five-point least-squares fit (measuredTimeDerivatives; #87, #331, #335).
[[nodiscard]] PlotSeries measurementPlot(const model::TrackerDocument& document,
                                         model::ObjectId track,
                                         PlotQuantity quantity,
                                         std::span<const double> frameTimes = {},
                                         double presentationOffsetSeconds = 0.0,
                                         FrameTimeBase frameTimeBase = {},
                                         double timeScale = 1.0);
/// The same plot of the legacy view's point mass at `track`, an index into its list.
[[nodiscard]] PlotSeries measurementPlot(const LegacyProject& project,
                                         std::size_t track,
                                         PlotQuantity quantity,
                                         std::span<const double> frameTimes = {},
                                         double presentationOffsetSeconds = 0.0,
                                         FrameTimeBase frameTimeBase = {},
                                         double timeScale = 1.0);

/// Tracker's factor for a movie's times (#483): the saved frame duration divided by the movie's average frame duration
/// from the clip's first frame to its end frame (Video.getAverageFrameDuration), which Tracker takes when it loads the
/// project. `frameTimes` are the decoded times in seconds by original frame. It is 1 without a saved duration or decoded
/// times, for a clip of one frame, and when the average is not positive. Unlike Tracker, which loses a movie's last
/// frames when they are reordered (#209), the end frame can be any decoded frame, and the present clip is used.
[[nodiscard]] double
movieTimeScale(std::optional<double> savedFrameDurationMs, const model::ClipTimeline& clip, std::span<const double> frameTimes);
/// The same factor for a legacy clip.
[[nodiscard]] double movieTimeScale(std::optional<double> savedFrameDurationMs, const Clip& clip, std::span<const double> frameTimes);

/// How MainWindow plots a movie's times: the factor, and the offset that measurementPlot adds to the stretched decoded
/// times, so that a frame's time is the clip start time + scale * (t - t[first frame]). Without alignment to the clip, or
/// without the clip's first frame among the times, the offset is 0.
struct MoviePlotTiming
{
    double scale = 1.0;
    double offsetSeconds = 0.0;
};
[[nodiscard]] MoviePlotTiming moviePlotTiming(std::optional<double> savedFrameDurationMs,
                                              const model::ClipTimeline& clip,
                                              std::span<const double> frameTimes,
                                              bool alignMovieToClip);
/// The same timing for a legacy clip.
[[nodiscard]] MoviePlotTiming
moviePlotTiming(std::optional<double> savedFrameDurationMs, const Clip& clip, std::span<const double> frameTimes, bool alignMovieToClip);

/// Exports the exact samples displayed in a plot, including the source frame.
[[nodiscard]] std::string plotCsv(const PlotSeries& series, std::string_view quantity);

/// Fits a straight line to finite plotted samples with at least two distinct horizontal values.
[[nodiscard]] std::optional<LinearFit> fitStraightLine(std::span<const PlotSample> samples);

} // namespace motrack
