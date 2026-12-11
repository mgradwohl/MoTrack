#pragma once

#include "model/families.hpp"

#include <cstdint>
#include <optional>

/// The clip's frames and timing, derived from a `ClipTimeline` (`clipTimeline(document)`): which original video frames
/// the clip shows, at which step, and at which time under the saved constant timing (B3.4a, docs/track-ui.md §4).
/// Frames are original video frames; times are milliseconds.
namespace motrack::model
{

/// Clip step of an original frame (its zero-based index among the clip's frames), or nullopt when the frame is outside
/// the clip. An unknown step count leaves the clip unbounded after its first frame.
[[nodiscard]] std::optional<std::int32_t> clipStepOfFrame(const ClipTimeline& clip, std::int32_t frame);

/// Original frame of a clip step, or nullopt for a step outside the clip or a frame beyond `std::int32_t`.
[[nodiscard]] std::optional<std::int32_t> clipFrameOfStep(const ClipTimeline& clip, std::int32_t step);

/// Time of an original frame in milliseconds under the saved constant timing (start time plus the frame offset times
/// the frame duration), or nullopt when the clip has no positive frame duration.
[[nodiscard]] std::optional<double> clipFrameTimeMs(const ClipTimeline& clip, std::int32_t frame);

} // namespace motrack::model
