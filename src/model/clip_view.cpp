#include "model/clip_view.hpp"

#include <utility>

namespace motrack::model
{

std::optional<std::int32_t> clipStepOfFrame(const ClipTimeline& clip, std::int32_t frame)
{
    if (clip.firstFrame < 0 || frame < clip.firstFrame || clip.stepSize < 1)
    {
        return std::nullopt;
    }
    const auto offset = std::int64_t{frame} - clip.firstFrame;
    const auto step = offset / clip.stepSize;
    if (offset % clip.stepSize != 0 || (clip.stepCount && step >= *clip.stepCount))
    {
        return std::nullopt;
    }
    return static_cast<std::int32_t>(step);
}

std::optional<std::int32_t> clipFrameOfStep(const ClipTimeline& clip, std::int32_t step)
{
    if (clip.firstFrame < 0 || clip.stepSize < 1 || step < 0 || (clip.stepCount && step >= *clip.stepCount))
    {
        return std::nullopt;
    }
    const auto frame = std::int64_t{clip.firstFrame} + (std::int64_t{step} * clip.stepSize);
    if (!std::in_range<std::int32_t>(frame))
    {
        return std::nullopt;
    }
    return static_cast<std::int32_t>(frame);
}

std::optional<double> clipFrameTimeMs(const ClipTimeline& clip, std::int32_t frame)
{
    const auto duration = clip.frameDurationMs.value_or(0.0);
    if (!(duration > 0.0))
    {
        return std::nullopt;
    }
    return clip.startTimeMs + (static_cast<double>(std::int64_t{frame} - clip.firstFrame) * duration);
}

} // namespace motrack::model
