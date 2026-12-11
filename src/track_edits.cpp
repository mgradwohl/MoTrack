#include "track_edits.hpp"

#include "measurements.hpp"
#include "model/codecs.hpp"
#include "model/families.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <utility>
#include <variant>
#include <vector>

namespace motrack
{
namespace
{

using model::Role;

Calibration initialCalibration(double x, double y)
{
    return {.keyframes = {{.frame = 0, .originX = x, .originY = y, .angleDegrees = 0.0, .scaleX = 1.0, .scaleY = 1.0}},
            .fixedOrigin = true,
            .fixedAngle = true,
            .fixedScale = true};
}

void writeCalibrationKey(Calibration& calibration, const CalibrationKey& key)
{
    const auto position = std::ranges::lower_bound(calibration.keyframes, key.frame, {}, &CalibrationKey::frame);
    if (position != calibration.keyframes.end() && position->frame == key.frame)
    {
        *position = key;
    }
    else
    {
        calibration.keyframes.insert(position, key);
    }
}

/// A calibration and length label computed from the legacy view, before commands apply them.
struct CalibrationEdit
{
    Calibration calibration;
    std::string lengthUnit;
};

/// B1's calibration arithmetic on the reduced model: the calibration and label that a known distance gives `project`,
/// or nothing when the request is refused.
std::optional<CalibrationEdit> distanceCalibration(const LegacyProject& project, CalibrationDistance distance)
{
    // The unit must survive standard export, which stores it as Tracker's length_unit label.
    if (distance.frame < 0 || !std::isfinite(distance.knownLength) || distance.knownLength <= 0.0 ||
        !model::isTrackerUnitLabel(distance.unit))
    {
        return std::nullopt;
    }
    auto next = project.calibration.value_or(Calibration{});
    if (next.keyframes.empty())
    {
        if (!std::isfinite(distance.defaultOriginX) || !std::isfinite(distance.defaultOriginY))
        {
            return std::nullopt;
        }
        next = initialCalibration(distance.defaultOriginX, distance.defaultOriginY);
    }
    auto key = calibrationAt(next, distance.frame);
    if (!key || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return std::nullopt;
    }
    const auto factor = std::hypot(distance.imageDeltaX / key->scaleX, distance.imageDeltaY / key->scaleY) / distance.knownLength;
    key->scaleX *= factor;
    key->scaleY *= factor;
    if (!std::isfinite(key->scaleX) || !std::isfinite(key->scaleY) || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return std::nullopt;
    }

    if (next.fixedScale)
    {
        for (auto& entry : next.keyframes)
        {
            entry.scaleX = key->scaleX;
            entry.scaleY = key->scaleY;
        }
    }
    else
    {
        writeCalibrationKey(next, *key);
    }
    return CalibrationEdit{.calibration = std::move(next), .lengthUnit = std::move(distance.unit)};
}

/// The calibration and label that placed axes give `project`, or nothing when the request is refused.
std::optional<CalibrationEdit> axesCalibration(const LegacyProject& project, const AxesPlacement& axes)
{
    if (axes.frame < 0 || !std::isfinite(axes.originX) || !std::isfinite(axes.originY))
    {
        return std::nullopt;
    }
    auto next = project.calibration.value_or(Calibration{});
    const bool initial = next.keyframes.empty();
    if (initial)
    {
        next = initialCalibration(axes.originX, axes.originY);
    }
    auto key = calibrationAt(next, axes.frame);
    if (!key || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return std::nullopt;
    }
    const auto dx = (axes.positiveX - axes.originX) / key->scaleX;
    const auto dy = (axes.originY - axes.positiveY) / key->scaleY;
    if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0.0 && dy == 0.0))
    {
        return std::nullopt;
    }
    key->originX = axes.originX;
    key->originY = axes.originY;
    key->angleDegrees = std::atan2(dy, dx) * (180.0 / std::numbers::pi);
    if (!next.fixedOrigin || !next.fixedAngle)
    {
        writeCalibrationKey(next, *key);
    }
    if (next.fixedOrigin)
    {
        next.keyframes.back().originX = key->originX;
        next.keyframes.back().originY = key->originY;
    }
    if (next.fixedAngle)
    {
        next.keyframes.back().angleDegrees = key->angleDegrees;
    }
    return CalibrationEdit{.calibration = std::move(next), .lengthUnit = initial ? "px" : project.lengthUnit};
}

model::ObjectId identity(TrackId id)
{
    return model::ObjectId{id};
}

/// The live typed object of a singleton role; null when the document has none or only an Unknown one.
const model::ObjectSlot* typedSingleton(const model::TrackerDocument& document, Role role)
{
    const auto* slot = document.singleton(role);
    return slot != nullptr && slot->family() != model::Family::Unknown ? slot : nullptr;
}

/// A `SetField` of a scalar field from its current value to `after`; nothing when the object has no such field.
std::optional<model::SetField>
setCommand(const model::TrackerDocument& document, model::ObjectId object, std::string field, model::CommandValue after)
{
    const auto* slot = document.object(object);
    if (slot == nullptr)
    {
        return std::nullopt;
    }
    auto before = model::fieldValue(*slot->value, field);
    if (!before)
    {
        return std::nullopt;
    }
    return model::SetField{.object = object, .field = std::move(field), .before = *std::move(before), .after = std::move(after)};
}

model::CoordKey coordKey(const CalibrationKey& item)
{
    return {.xOrigin = item.originX, .yOrigin = item.originY, .angle = item.angleDegrees, .xScale = item.scaleX, .yScale = item.scaleY};
}

/// Writes (or, without a value, removes) the sample at `frame` of a list kept in frame order, as the legacy view lists
/// a track's frame-keyed field.
template <typename Sample> void writeSample(std::vector<Sample>& samples, int frame, const std::optional<Sample>& value)
{
    const auto position = std::ranges::lower_bound(samples, frame, {}, &Sample::frame);
    const bool existing = position != samples.end() && position->frame == frame;
    if (value && existing)
    {
        *position = *value;
    }
    else if (value)
    {
        samples.insert(position, *value);
    }
    else if (existing)
    {
        samples.erase(position);
    }
}

/// A mark or vector sample that the legacy view shows.
struct ViewedFrame
{
    model::ObjectId track{};
    int frame = 0;
};

/// The marks and samples that an applied command edited, when nothing else the legacy view shows can have changed; its
/// key frames are not shown. Nothing for any other command: a view with part of its changes would be wrong, so it is
/// rebuilt. Walks nested batches without recursion.
std::optional<std::vector<ViewedFrame>> viewedFrames(const model::TrackerDocument& document, const model::Command& command)
{
    std::vector<ViewedFrame> frames;
    std::vector<const model::Command*> pending{&command};
    while (!pending.empty())
    {
        const auto* next = pending.back();
        pending.pop_back();
        if (const auto* batch = std::get_if<model::Batch>(next))
        {
            for (const auto& member : batch->commands)
            {
                pending.push_back(&member);
            }
            continue;
        }
        const auto* set = std::get_if<model::SetField>(next);
        const auto* object = set != nullptr ? document.object(set->object) : nullptr;
        const auto family = object != nullptr ? object->family() : model::Family::Unknown;
        if ((family == model::Family::PointMass || family == model::Family::Vector) && set->field == "framedata" && set->frame)
        {
            frames.push_back({.track = set->object, .frame = *set->frame});
        }
        else if (family != model::Family::PointMass || set->field != "keyFrames")
        {
            return std::nullopt;
        }
    }
    return frames;
}

/// Gives the view the document's mark or sample at each frame, or takes it away where the document has none, whatever
/// the order of the edits was. False when the view does not list one of the tracks.
bool patchFrames(LegacyProject& view, const model::TrackerDocument& document, const std::vector<ViewedFrame>& frames)
{
    return std::ranges::all_of(
        frames,
        [&](const ViewedFrame& edited)
        {
            const auto& value = *document.object(edited.track)->value;
            if (const auto* mass = std::get_if<model::PointMassState>(&value))
            {
                const auto found = std::ranges::find(view.pointMasses, edited.track.value, &PointMass::id);
                const auto* mark = mass->marks.find(edited.frame);
                if (found != view.pointMasses.end())
                {
                    writeSample(found->marks,
                                edited.frame,
                                mark != nullptr ? std::optional(Mark{.frame = edited.frame, .x = mark->value.x, .y = mark->value.y})
                                                : std::nullopt);
                }
                return found != view.pointMasses.end();
            }
            const auto found = std::ranges::find(view.vectors, edited.track.value, &VectorTrack::id);
            const auto* sample = std::get<model::VectorState>(value).samples.find(edited.frame);
            if (found != view.vectors.end())
            {
                writeSample(found->samples,
                            edited.frame,
                            sample != nullptr ? std::optional(VectorSample{.frame = edited.frame,
                                                                           .tailX = sample->value.xTail,
                                                                           .tailY = sample->value.yTail,
                                                                           .componentX = sample->value.xComponent,
                                                                           .componentY = sample->value.yComponent})
                                              : std::nullopt);
            }
            return found != view.vectors.end();
        });
}

} // namespace

ClipRange clipRange(const Clip& clip)
{
    return {.firstFrame = clip.firstFrame, .stepSize = clip.stepSize, .stepCount = clip.stepCount};
}

ClipTiming clipTiming(const Clip& clip)
{
    return {.frameDurationMs = clip.frameDurationMs, .startTimeMs = clip.startTimeMs};
}

void TrackEdits::clear()
{
    m_History.clear();
}

void TrackEdits::markSaved(SaveTarget target)
{
    m_History.markSaved(target);
}

void TrackEdits::invalidateSaved(SaveTarget target)
{
    m_History.invalidateSaved(target);
}

bool TrackEdits::isModified(SaveTarget target) const
{
    return m_History.isModified(target);
}

std::uint64_t TrackEdits::revision() const
{
    return m_History.revision();
}

DocumentStamp TrackEdits::stamp() const
{
    return {.runtime = m_History.runtimeIdentity(), .revision = m_History.documentRevision()};
}

std::shared_ptr<const LegacyProject> TrackEdits::view(const model::TrackerDocument& document) const
{
    if (m_Viewed != &document)
    {
        // The stamp identifies this history's live document only; never serve its view for another one.
        m_Views.clear();
        m_Viewed = &document;
    }
    return m_Views.view(document, stamp());
}

void TrackEdits::assign(model::TrackerDocument& document, model::TrackerDocument incoming)
{
    m_History.assign(document, std::move(incoming));
}

void TrackEdits::replace(model::TrackerDocument& document, model::TrackerDocument incoming)
{
    m_History.replace(document, std::move(incoming));
}

void TrackEdits::update(model::TrackerDocument& document, model::TrackerDocument next)
{
    m_History.update(document, std::move(next));
}

std::expected<void, model::CommandError> TrackEdits::apply(model::TrackerDocument& document, const model::Command& command)
{
    const auto before = stamp();
    auto applied = m_History.apply(document, command);
    if (applied && m_Viewed == &document)
    {
        if (const auto frames = viewedFrames(document, command))
        {
            bool complete = true;
            m_Views.patch(before, stamp(), [&](LegacyProject& view) { complete = patchFrames(view, document, *frames); });
            if (!complete)
            {
                m_Views.clear(); // Never serve a view that lacks part of an edit; the next request rebuilds it.
            }
        }
    }
    return applied;
}

const model::DocumentHistory& TrackEdits::documentHistory() const noexcept
{
    return m_History;
}

bool TrackEdits::record(model::TrackerDocument& document, const model::Command& command)
{
    return m_History.apply(document, command).has_value();
}

bool TrackEdits::set(model::TrackerDocument& document, model::ObjectId object, std::string field, model::CommandValue after)
{
    const auto command = setCommand(document, object, std::move(field), std::move(after));
    return command && record(document, *command);
}

bool TrackEdits::applyFrameEdit(model::TrackerDocument& document,
                                const model::Command& command,
                                const std::function<void(LegacyProject&)>& patch)
{
    const auto before = stamp();
    if (!record(document, command))
    {
        return false;
    }
    // Without this, a tracking run would rebuild the whole view for every mark (docs/tracker-document.md, open
    // question 5). A view that a worker holds, or that is out of date, is left alone and rebuilt on demand.
    if (m_Viewed == &document)
    {
        m_Views.patch(before, stamp(), patch);
    }
    return true;
}

bool TrackEdits::createPointMass(model::TrackerDocument& document, std::string name)
{
    const auto insert = model::createTrack(document, model::Family::PointMass, std::move(name));
    return insert && record(document, *insert);
}

bool TrackEdits::renamePointMass(model::TrackerDocument& document, std::size_t track, std::string name)
{
    const auto project = view(document);
    if (track >= project->pointMasses.size() || name.empty() ||
        std::ranges::any_of(project->pointMasses, [&name](const auto& mass) { return mass.name == name; }))
    {
        return false;
    }
    return set(document, identity(project->pointMasses[track].id), "name", std::move(name));
}

bool TrackEdits::removePointMass(model::TrackerDocument& document, std::size_t track)
{
    const auto project = view(document);
    return track < project->pointMasses.size() && record(document, model::Remove{.object = identity(project->pointMasses[track].id)});
}

bool TrackEdits::setPointMassValue(model::TrackerDocument& document, std::size_t track, double mass)
{
    const auto project = view(document);
    if (track >= project->pointMasses.size() || !std::isfinite(mass) || mass < MIN_POINT_MASS)
    {
        return false;
    }
    return mass == project->pointMasses[track].mass || set(document, identity(project->pointMasses[track].id), "mass", mass);
}

bool TrackEdits::setMassUnit(model::TrackerDocument& document, std::string unit)
{
    if (unit.empty())
    {
        return false;
    }
    if (unit == view(document)->massUnit)
    {
        return true;
    }
    return set(document, document.singleton(Role::Panel)->id, "mass_unit", std::move(unit));
}

bool TrackEdits::setTimeUnit(model::TrackerDocument& document, std::string unit)
{
    if (unit.empty())
    {
        return false;
    }
    if (unit == view(document)->timeUnit)
    {
        return true;
    }
    return set(document, document.singleton(Role::Panel)->id, "time_unit", std::move(unit));
}

bool TrackEdits::markPointMass(model::TrackerDocument& document, std::size_t track, Mark mark)
{
    TrackId id = 0;
    {
        const auto project = view(document);
        if (track >= project->pointMasses.size() || mark.frame < 0 || !std::isfinite(mark.x) || !std::isfinite(mark.y))
        {
            return false;
        }
        const auto& marks = project->pointMasses[track].marks;
        const auto previous = std::ranges::lower_bound(marks, mark.frame, {}, &Mark::frame);
        if (previous != marks.end() && previous->frame == mark.frame && previous->x == mark.x && previous->y == mark.y)
        {
            return true;
        }
        id = project->pointMasses[track].id;
    } // The view is released here, so that the edit below can bring it up to date in place.
    const auto command = model::setMark(document, identity(id), mark.frame, model::Mark{.x = mark.x, .y = mark.y});
    return command && applyFrameEdit(document,
                                     *command,
                                     [&](LegacyProject& project)
                                     {
                                         const auto found = std::ranges::find(project.pointMasses, id, &PointMass::id);
                                         writeSample(found->marks, mark.frame, std::optional(mark));
                                     });
}

bool TrackEdits::removeMark(model::TrackerDocument& document, std::size_t track, int frame)
{
    TrackId id = 0;
    {
        const auto project = view(document);
        if (track >= project->pointMasses.size() || !std::ranges::binary_search(project->pointMasses[track].marks, frame, {}, &Mark::frame))
        {
            return false;
        }
        id = project->pointMasses[track].id;
    }
    const auto command = model::setMark(document, identity(id), frame, std::nullopt);
    return command && applyFrameEdit(document,
                                     *command,
                                     [&](LegacyProject& project)
                                     {
                                         const auto found = std::ranges::find(project.pointMasses, id, &PointMass::id);
                                         writeSample(found->marks, frame, std::optional<Mark>{});
                                     });
}

bool TrackEdits::createVector(model::TrackerDocument& document, std::string name)
{
    if (name.empty() || std::ranges::any_of(view(document)->vectors, [&name](const auto& track) { return track.name == name; }))
    {
        return false;
    }
    const auto insert = model::createTrack(document, model::Family::Vector, std::move(name));
    return insert && record(document, *insert);
}

bool TrackEdits::renameVector(model::TrackerDocument& document, std::size_t track, std::string name)
{
    const auto project = view(document);
    if (track >= project->vectors.size() || name.empty() ||
        std::ranges::any_of(project->vectors, [&name](const auto& vector) { return vector.name == name; }))
    {
        return false;
    }
    return set(document, identity(project->vectors[track].id), "name", std::move(name));
}

bool TrackEdits::removeVector(model::TrackerDocument& document, std::size_t track)
{
    const auto project = view(document);
    return track < project->vectors.size() && record(document, model::Remove{.object = identity(project->vectors[track].id)});
}

bool TrackEdits::writeVectorSample(model::TrackerDocument& document, TrackId id, int frame, const std::optional<VectorSample>& sample)
{
    const auto* slot = document.object(identity(id));
    if (slot == nullptr)
    {
        return false;
    }
    auto before = model::fieldValue(*slot->value, "framedata", frame);
    if (!before)
    {
        return false;
    }
    // A command's `before` is compared by value; the element it replaces keeps its own baseline node.
    if (auto* element = std::get_if<model::FrameElement<model::VectorSample>>(&*before))
    {
        element->node.reset();
    }
    model::CommandValue after;
    if (sample)
    {
        after = model::FrameElement<model::VectorSample>{
            .value = {.xTail = sample->tailX, .yTail = sample->tailY, .xComponent = sample->componentX, .yComponent = sample->componentY}};
    }
    return applyFrameEdit(
        document,
        model::SetField{
            .object = identity(id), .field = "framedata", .frame = frame, .before = *std::move(before), .after = std::move(after)},
        [&](LegacyProject& project)
        {
            const auto found = std::ranges::find(project.vectors, id, &VectorTrack::id);
            writeSample(found->samples, frame, sample);
        });
}

bool TrackEdits::markVector(model::TrackerDocument& document, std::size_t track, VectorSample sample)
{
    TrackId id = 0;
    {
        const auto project = view(document);
        if (track >= project->vectors.size() || sample.frame < 0 || !std::isfinite(sample.tailX) || !std::isfinite(sample.tailY) ||
            !std::isfinite(sample.componentX) || !std::isfinite(sample.componentY) || !std::isfinite(sample.tailX + sample.componentX) ||
            !std::isfinite(sample.tailY + sample.componentY))
        {
            return false;
        }
        const auto& samples = project->vectors[track].samples;
        const auto previous = std::ranges::lower_bound(samples, sample.frame, {}, &VectorSample::frame);
        if (previous != samples.end() && *previous == sample)
        {
            return true;
        }
        id = project->vectors[track].id;
    }
    return writeVectorSample(document, id, sample.frame, sample);
}

bool TrackEdits::removeVectorSample(model::TrackerDocument& document, std::size_t track, int frame)
{
    TrackId id = 0;
    {
        const auto project = view(document);
        if (track >= project->vectors.size() ||
            !std::ranges::binary_search(project->vectors[track].samples, frame, {}, &VectorSample::frame))
        {
            return false;
        }
        id = project->vectors[track].id;
    }
    return writeVectorSample(document, id, frame, std::nullopt);
}

bool TrackEdits::calibrate(model::TrackerDocument& document, const Calibration& next, const std::string& lengthUnit)
{
    model::Batch batch;
    if (const auto* coords = typedSingleton(document, Role::Coordinates))
    {
        const auto& state = std::get<model::CoordinatesState>(*coords->value);
        if (state.fixedOrigin.value_or(false) != next.fixedOrigin || state.fixedAngle.value_or(false) != next.fixedAngle ||
            state.fixedScale.value_or(false) != next.fixedScale)
        {
            return false; // The fixed flags are set only when a calibration is created.
        }
        for (const auto& [frame, element] : state.keys.entries())
        {
            if (std::ranges::find(next.keyframes, frame, &CalibrationKey::frame) == next.keyframes.end())
            {
                batch.commands.emplace_back(model::SetField{.object = coords->id,
                                                            .field = "framedata",
                                                            .frame = frame,
                                                            .before = model::FrameElement<model::CoordKey>{.value = element.value},
                                                            .after = std::monostate{}});
            }
        }
        for (const auto& item : next.keyframes)
        {
            const auto* current = state.keys.find(item.frame);
            if (current == nullptr || current->value != coordKey(item))
            {
                batch.commands.emplace_back(model::SetField{
                    .object = coords->id,
                    .field = "framedata",
                    .frame = item.frame,
                    .before = current != nullptr ? model::CommandValue(model::FrameElement<model::CoordKey>{.value = current->value})
                                                 : model::CommandValue{},
                    .after = model::FrameElement<model::CoordKey>{.value = coordKey(item)}});
            }
        }
    }
    else
    {
        model::CoordinatesState state{.fixedOrigin = next.fixedOrigin, .fixedAngle = next.fixedAngle, .fixedScale = next.fixedScale};
        for (const auto& item : next.keyframes)
        {
            state.keys.set(item.frame, {.value = coordKey(item)});
        }
        auto insert = model::createSingleton(document, Role::Coordinates, std::move(state));
        if (!insert)
        {
            return false;
        }
        batch.commands.emplace_back(*std::move(insert));
    }
    if (view(document)->lengthUnit != lengthUnit)
    {
        auto label = setCommand(document, document.singleton(Role::Panel)->id, "length_unit", lengthUnit);
        if (!label)
        {
            return false;
        }
        batch.commands.emplace_back(*std::move(label));
    }
    if (batch.commands.empty())
    {
        // A command must change something. B1's history recorded an undo step for a calibration that changes nothing,
        // which marks the document modified; the façade keeps that until B3 (docs/tracker-document.md, "Validation and
        // atomicity").
        return m_History.recordUnchanged(document).has_value();
    }
    return record(document, batch);
}

bool TrackEdits::calibrateDistance(model::TrackerDocument& document, CalibrationDistance distance)
{
    const auto next = distanceCalibration(*view(document), std::move(distance));
    return next && calibrate(document, next->calibration, next->lengthUnit);
}

bool TrackEdits::setCoordinateAxes(model::TrackerDocument& document, AxesPlacement axes)
{
    const auto next = axesCalibration(*view(document), axes);
    return next && calibrate(document, next->calibration, next->lengthUnit);
}

bool TrackEdits::canUndo() const
{
    return m_History.canUndo();
}

bool TrackEdits::setClipRange(model::TrackerDocument& document, int firstFrame, int lastFrame, int stepSize)
{
    const auto clip = view(document)->clip;
    if (firstFrame < 0 || lastFrame < firstFrame || stepSize < 1 || (clip.sourceFrameCount && lastFrame >= *clip.sourceFrameCount))
    {
        return false;
    }
    const auto count = 1 + (static_cast<std::int64_t>(lastFrame) - firstFrame) / stepSize;
    if (!std::in_range<int>(count) ||
        ClipRange{.firstFrame = firstFrame, .stepSize = stepSize, .stepCount = static_cast<int>(count)} == clipRange(clip))
    {
        return false;
    }
    const auto* slot = typedSingleton(document, Role::Clip);
    if (slot == nullptr)
    {
        const auto insert = model::createSingleton(
            document,
            Role::Clip,
            model::ClipState{.startFrame = firstFrame, .stepSize = stepSize, .stepCount = static_cast<std::int32_t>(count)});
        return insert && record(document, *insert);
    }
    const auto& state = std::get<model::ClipState>(*slot->value);
    model::Batch batch;
    const auto add = [&](std::string field, std::int32_t value)
    {
        auto command = setCommand(document, slot->id, std::move(field), value);
        if (!command)
        {
            return false;
        }
        batch.commands.emplace_back(*std::move(command));
        return true;
    };
    if (clip.firstFrame != firstFrame)
    {
        // The saved start that loads at the first frame: VideoClip.Loader subtracts the frame shift.
        const auto saved = std::int64_t{firstFrame} + model::clipFrameShift(state.frameShift);
        if (!add("startframe", std::in_range<std::int32_t>(saved) ? static_cast<std::int32_t>(saved) : firstFrame))
        {
            return false;
        }
    }
    if (clip.stepSize != stepSize && !add("stepsize", stepSize))
    {
        return false;
    }
    if (clip.stepCount != count && !add("stepcount", static_cast<std::int32_t>(count)))
    {
        return false;
    }
    return record(document, batch);
}

bool TrackEdits::canRedo() const
{
    return m_History.canRedo();
}

bool TrackEdits::setClipTiming(model::TrackerDocument& document, double frameDurationMs, double startTimeMs)
{
    const auto project = view(document);
    auto candidate = project->clip;
    candidate.frameDurationMs = frameDurationMs;
    candidate.startTimeMs = startTimeMs;
    if (!supportsConstantClipTimingEdits(*project) || !validConstantClipTiming(candidate) ||
        clipTiming(candidate) == clipTiming(project->clip))
    {
        return false;
    }
    model::Batch batch;
    if (project->clip.frameDurationMs != frameDurationMs)
    {
        if (const auto* control = typedSingleton(document, Role::ClipControl))
        {
            auto command = setCommand(document, control->id, "delta_t", frameDurationMs);
            if (!command)
            {
                return false;
            }
            batch.commands.emplace_back(*std::move(command));
        }
        else
        {
            auto insert = model::createSingleton(document, Role::ClipControl, model::ClipControlState{.deltaT = frameDurationMs});
            if (!insert)
            {
                return false;
            }
            batch.commands.emplace_back(*std::move(insert));
        }
    }
    if (project->clip.startTimeMs != startTimeMs)
    {
        const auto* clip = typedSingleton(document, Role::Clip);
        auto command = clip != nullptr ? setCommand(document, clip->id, "starttime", startTimeMs) : std::nullopt;
        if (!command)
        {
            return false;
        }
        batch.commands.emplace_back(*std::move(command));
    }
    return record(document, batch);
}

bool TrackEdits::undo(model::TrackerDocument& document)
{
    return m_History.undo(document).has_value();
}

bool TrackEdits::redo(model::TrackerDocument& document)
{
    return m_History.redo(document).has_value();
}

} // namespace motrack
