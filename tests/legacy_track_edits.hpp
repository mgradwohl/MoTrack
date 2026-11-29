#pragma once

#include "legacy_project.hpp"
#include "measurements.hpp"
#include "model/codecs.hpp"
#include "track_edits.hpp"
#include "track_identity.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace motrack::test
{

/// B1's edit history, which edited a `LegacyProject` in place until B2.4a made `TrackEdits` a façade over the typed
/// document's commands. Kept for tests only: it is the reference the façade is compared with (history_parity_test.cpp),
/// and it prepares the edited reduced projects that the writer, composition and codec tests feed B1's export, which
/// still takes a `LegacyProject`. B3 deletes it with `LegacyProject`.
/// GUI indices are resolved to persistent IDs when commands are recorded. Undo/redo reject missing or ambiguous
/// targets without advancing history.
class LegacyTrackEdits
{
  public:
    void clear();
    void markSaved(SaveTarget target = SaveTarget::Native);
    /// The file no longer represents a known history state (for example, a completed stale save).
    void invalidateSaved(SaveTarget target = SaveTarget::Native);
    [[nodiscard]] bool isModified(SaveTarget target = SaveTarget::Native) const;
    /// Changes after each edit, undo, redo or document reset; detects stale asynchronous save snapshots.
    [[nodiscard]] std::uint64_t revision() const;
    bool createPointMass(LegacyProject& project, std::string name);
    bool renamePointMass(LegacyProject& project, std::size_t track, std::string name);
    bool setPointMassValue(LegacyProject& project, std::size_t track, double mass);
    /// Change the project-wide mass label without converting numerical mass values.
    bool setMassUnit(LegacyProject& project, std::string unit);
    /// Change the time label without converting timing or derived numerical data.
    bool setTimeUnit(LegacyProject& project, std::string unit);
    bool removePointMass(LegacyProject& project, std::size_t track);
    bool markPointMass(LegacyProject& project, std::size_t track, Mark mark);
    bool removeMark(LegacyProject& project, std::size_t track, int frame);
    bool createVector(LegacyProject& project, std::string name);
    bool renameVector(LegacyProject& project, std::size_t track, std::string name);
    bool removeVector(LegacyProject& project, std::size_t track);
    /// Store image-pixel tail and components at an original video frame, independent of calibration.
    bool markVector(LegacyProject& project, std::size_t track, VectorSample sample);
    bool removeVectorSample(LegacyProject& project, std::size_t track, int frame);
    bool calibrateDistance(LegacyProject& project, CalibrationDistance distance);
    bool setCoordinateAxes(LegacyProject& project, AxesPlacement axes);
    bool setClipRange(LegacyProject& project, int firstFrame, int lastFrame, int stepSize);
    /// Change an existing bounded media-free clip's constant timing, in milliseconds.
    /// Model/data and unknown track providers are refused without changing project or history.
    bool setClipTiming(LegacyProject& project, double frameDurationMs, double startTimeMs);
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    bool undo(LegacyProject& project);
    bool redo(LegacyProject& project);

  private:
    struct AddTrack
    {
        std::string name;
        TrackId id;
        std::size_t position;
    };

    struct ChangeMark
    {
        TrackId id;
        int frame;
        std::optional<Mark> after;
        std::optional<Mark> before;
    };

    struct RenameTrack
    {
        TrackId id;
        std::string after;
        std::string before;
    };

    struct RemoveTrack
    {
        std::size_t position;
        PointMass before;
    };

    struct ChangeMass
    {
        TrackId id;
        double after;
        double before;
    };

    struct ChangeCalibration
    {
        Calibration after;
        std::optional<Calibration> before;
        std::string afterUnit;
        std::string beforeUnit;
    };

    struct ChangeMassUnit
    {
        std::string after;
        std::string before;
    };

    struct ChangeClip
    {
        ClipRange after;
        ClipRange before;
        ClipTiming originalTiming;
    };

    struct ChangeTimeUnit
    {
        std::string after;
        std::string before;
    };

    struct ChangeClipTiming
    {
        ClipTiming after;
        ClipTiming before;
        ClipRange originalRange;
    };

    struct AddVector
    {
        std::string name;
        TrackId id;
        std::size_t position;
    };
    struct RenameVector
    {
        TrackId id;
        std::string after;
        std::string before;
    };
    struct RemoveVector
    {
        std::size_t position;
        VectorTrack before;
    };
    struct ChangeVectorSample
    {
        TrackId id;
        int frame;
        std::optional<VectorSample> after;
        std::optional<VectorSample> before;
    };

    using Edit = std::variant<AddTrack,
                              RenameTrack,
                              RemoveTrack,
                              ChangeMass,
                              ChangeMassUnit,
                              ChangeTimeUnit,
                              ChangeMark,
                              ChangeCalibration,
                              ChangeClip,
                              ChangeClipTiming,
                              AddVector,
                              RenameVector,
                              RemoveVector,
                              ChangeVectorSample>;
    static bool apply(LegacyProject& project, const Edit& edit, bool forward);
    bool append(LegacyProject& project, Edit edit);

    std::vector<Edit> m_Commands;
    std::size_t m_Head = 0;
    std::array<std::optional<std::size_t>, 2> m_SavedHeads{0, 0};
    std::uint64_t m_Revision = 0;
};

namespace legacy_edits
{

inline auto identityCount(const LegacyProject& project, TrackId id)
{
    return std::ranges::count(project.pointMasses, id, &PointMass::id) + std::ranges::count(project.vectors, id, &VectorTrack::id);
}

template <typename Track> auto findTrack(const LegacyProject& project, std::vector<Track>& tracks, TrackId id)
{
    if (id == 0 || identityCount(project, id) != 1)
    {
        return tracks.end();
    }
    return std::ranges::find(tracks, id, &Track::id);
}

template <typename Track> bool eraseTrack(const LegacyProject& project, std::vector<Track>& tracks, TrackId id)
{
    const auto found = findTrack(project, tracks, id);
    if (found == tracks.end())
    {
        return false;
    }
    tracks.erase(found);
    return true;
}

template <typename Track> bool insertTrack(const LegacyProject& project, std::vector<Track>& tracks, std::size_t position, Track track)
{
    if (track.id == 0 || identityCount(project, track.id) != 0 || position > tracks.size())
    {
        return false;
    }
    tracks.insert(tracks.begin() + static_cast<std::ptrdiff_t>(position), std::move(track));
    return true;
}

inline Calibration initialCalibration(double x, double y)
{
    return {.keyframes = {{.frame = 0, .originX = x, .originY = y, .angleDegrees = 0.0, .scaleX = 1.0, .scaleY = 1.0}},
            .fixedOrigin = true,
            .fixedAngle = true,
            .fixedScale = true};
}

inline void writeCalibrationKey(Calibration& calibration, const CalibrationKey& key)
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

} // namespace legacy_edits

inline void LegacyTrackEdits::clear()
{
    m_Commands.clear();
    m_Head = 0;
    ++m_Revision;
    m_SavedHeads.fill(0);
}

inline void LegacyTrackEdits::markSaved(SaveTarget target)
{
    m_SavedHeads.at(static_cast<std::size_t>(target)) = m_Head;
}

inline void LegacyTrackEdits::invalidateSaved(SaveTarget target)
{
    m_SavedHeads.at(static_cast<std::size_t>(target)).reset();
}

inline bool LegacyTrackEdits::isModified(SaveTarget target) const
{
    return m_SavedHeads.at(static_cast<std::size_t>(target)) != m_Head;
}

inline std::uint64_t LegacyTrackEdits::revision() const
{
    return m_Revision;
}

inline bool LegacyTrackEdits::createPointMass(LegacyProject& project, std::string name)
{
    if (!hasTrackIdCapacity(project))
    {
        return false;
    }
    if (!append(project, AddTrack{.name = std::move(name), .id = project.nextTrackId, .position = project.pointMasses.size()}))
    {
        return false;
    }
    ++project.nextTrackId; // Commit allocation only after the command succeeds.
    // Undo removes the track, but the advanced allocation counter must still be saved.
    invalidateSaved();
    invalidateSaved(SaveTarget::Tracker);
    return true;
}

inline bool LegacyTrackEdits::renamePointMass(LegacyProject& project, std::size_t track, std::string name)
{
    if (track >= project.pointMasses.size() || name.empty() ||
        std::ranges::any_of(project.pointMasses, [&name](const auto& mass) { return mass.name == name; }))
    {
        return false;
    }
    return append(
        project,
        RenameTrack{.id = project.pointMasses.at(track).id, .after = std::move(name), .before = project.pointMasses.at(track).name});
}

inline bool LegacyTrackEdits::removePointMass(LegacyProject& project, std::size_t track)
{
    if (track >= project.pointMasses.size())
    {
        return false;
    }
    return append(project, RemoveTrack{.position = track, .before = project.pointMasses.at(track)});
}

inline bool LegacyTrackEdits::setPointMassValue(LegacyProject& project, std::size_t track, double mass)
{
    if (track >= project.pointMasses.size() || !std::isfinite(mass) || mass < MIN_POINT_MASS)
    {
        return false;
    }
    const auto before = project.pointMasses.at(track).mass;
    if (mass != before)
    {
        return append(project, ChangeMass{.id = project.pointMasses.at(track).id, .after = mass, .before = before});
    }
    return true;
}

inline bool LegacyTrackEdits::setMassUnit(LegacyProject& project, std::string unit)
{
    if (unit.empty())
    {
        return false;
    }
    if (unit == project.massUnit)
    {
        return true;
    }
    return append(project, ChangeMassUnit{.after = std::move(unit), .before = project.massUnit});
}

inline bool LegacyTrackEdits::setTimeUnit(LegacyProject& project, std::string unit)
{
    if (unit.empty())
    {
        return false;
    }
    if (unit == project.timeUnit)
    {
        return true;
    }
    return append(project, ChangeTimeUnit{.after = std::move(unit), .before = project.timeUnit});
}

inline bool LegacyTrackEdits::markPointMass(LegacyProject& project, std::size_t track, Mark mark)
{
    if (track >= project.pointMasses.size() || mark.frame < 0 || !std::isfinite(mark.x) || !std::isfinite(mark.y))
    {
        return false;
    }
    const auto& marks = project.pointMasses.at(track).marks;
    const auto previous = std::ranges::lower_bound(marks, mark.frame, {}, &Mark::frame);
    const auto before = previous != marks.end() && previous->frame == mark.frame ? std::optional(*previous) : std::nullopt;
    if (!before || before->x != mark.x || before->y != mark.y)
    {
        return append(project, ChangeMark{.id = project.pointMasses.at(track).id, .frame = mark.frame, .after = mark, .before = before});
    }
    return true;
}

inline bool LegacyTrackEdits::removeMark(LegacyProject& project, std::size_t track, int frame)
{
    if (track >= project.pointMasses.size())
    {
        return false;
    }
    const auto& marks = project.pointMasses.at(track).marks;
    const auto mark = std::ranges::lower_bound(marks, frame, {}, &Mark::frame);
    if (mark == marks.end() || mark->frame != frame)
    {
        return false;
    }
    return append(project, ChangeMark{.id = project.pointMasses.at(track).id, .frame = frame, .after = std::nullopt, .before = *mark});
}

inline bool LegacyTrackEdits::createVector(LegacyProject& project, std::string name)
{
    if (!hasTrackIdCapacity(project) || name.empty() ||
        std::ranges::any_of(project.vectors, [&name](const auto& track) { return track.name == name; }))
    {
        return false;
    }
    if (!append(project, AddVector{.name = std::move(name), .id = project.nextTrackId, .position = project.vectors.size()}))
    {
        return false;
    }
    ++project.nextTrackId;
    invalidateSaved();
    invalidateSaved(SaveTarget::Tracker);
    return true;
}

inline bool LegacyTrackEdits::renameVector(LegacyProject& project, std::size_t track, std::string name)
{
    if (track >= project.vectors.size() || name.empty() ||
        std::ranges::any_of(project.vectors, [&name](const auto& vector) { return vector.name == name; }))
    {
        return false;
    }
    return append(project,
                  RenameVector{.id = project.vectors.at(track).id, .after = std::move(name), .before = project.vectors.at(track).name});
}

inline bool LegacyTrackEdits::removeVector(LegacyProject& project, std::size_t track)
{
    if (track >= project.vectors.size())
    {
        return false;
    }
    return append(project, RemoveVector{.position = track, .before = project.vectors.at(track)});
}

inline bool LegacyTrackEdits::markVector(LegacyProject& project, std::size_t track, VectorSample sample)
{
    if (track >= project.vectors.size() || sample.frame < 0 || !std::isfinite(sample.tailX) || !std::isfinite(sample.tailY) ||
        !std::isfinite(sample.componentX) || !std::isfinite(sample.componentY) || !std::isfinite(sample.tailX + sample.componentX) ||
        !std::isfinite(sample.tailY + sample.componentY))
    {
        return false;
    }
    const auto& samples = project.vectors.at(track).samples;
    const auto previous = std::ranges::lower_bound(samples, sample.frame, {}, &VectorSample::frame);
    const auto before = previous != samples.end() && previous->frame == sample.frame ? std::optional(*previous) : std::nullopt;
    if (!before || before->tailX != sample.tailX || before->tailY != sample.tailY || before->componentX != sample.componentX ||
        before->componentY != sample.componentY)
    {
        return append(project,
                      ChangeVectorSample{.id = project.vectors.at(track).id, .frame = sample.frame, .after = sample, .before = before});
    }
    return true;
}

inline bool LegacyTrackEdits::removeVectorSample(LegacyProject& project, std::size_t track, int frame)
{
    if (track >= project.vectors.size())
    {
        return false;
    }
    const auto& samples = project.vectors.at(track).samples;
    const auto sample = std::ranges::lower_bound(samples, frame, {}, &VectorSample::frame);
    if (sample == samples.end() || sample->frame != frame)
    {
        return false;
    }
    return append(project,
                  ChangeVectorSample{.id = project.vectors.at(track).id, .frame = frame, .after = std::nullopt, .before = *sample});
}

inline bool LegacyTrackEdits::calibrateDistance(LegacyProject& project, CalibrationDistance distance)
{
    // The unit must survive standard export, which stores it as Tracker's length_unit label.
    if (distance.frame < 0 || !std::isfinite(distance.knownLength) || distance.knownLength <= 0.0 ||
        !model::isTrackerUnitLabel(distance.unit))
    {
        return false;
    }
    auto next = project.calibration.value_or(Calibration{});
    if (next.keyframes.empty())
    {
        if (!std::isfinite(distance.defaultOriginX) || !std::isfinite(distance.defaultOriginY))
        {
            return false;
        }
        next = legacy_edits::initialCalibration(distance.defaultOriginX, distance.defaultOriginY);
    }
    auto key = calibrationAt(next, distance.frame);
    if (!key || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return false;
    }
    const auto factor = std::hypot(distance.imageDeltaX / key->scaleX, distance.imageDeltaY / key->scaleY) / distance.knownLength;
    key->scaleX *= factor;
    key->scaleY *= factor;
    if (!std::isfinite(key->scaleX) || !std::isfinite(key->scaleY) || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return false;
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
        legacy_edits::writeCalibrationKey(next, *key);
    }
    return append(project,
                  ChangeCalibration{.after = std::move(next),
                                    .before = project.calibration,
                                    .afterUnit = std::move(distance.unit),
                                    .beforeUnit = project.lengthUnit});
}

inline bool LegacyTrackEdits::setCoordinateAxes(LegacyProject& project, AxesPlacement axes)
{
    if (axes.frame < 0 || !std::isfinite(axes.originX) || !std::isfinite(axes.originY))
    {
        return false;
    }
    auto next = project.calibration.value_or(Calibration{});
    const bool initial = next.keyframes.empty();
    if (initial)
    {
        next = legacy_edits::initialCalibration(axes.originX, axes.originY);
    }
    auto key = calibrationAt(next, axes.frame);
    if (!key || key->scaleX == 0.0 || key->scaleY == 0.0)
    {
        return false;
    }
    const auto dx = (axes.positiveX - axes.originX) / key->scaleX;
    const auto dy = (axes.originY - axes.positiveY) / key->scaleY;
    if (!std::isfinite(dx) || !std::isfinite(dy) || (dx == 0.0 && dy == 0.0))
    {
        return false;
    }
    key->originX = axes.originX;
    key->originY = axes.originY;
    key->angleDegrees = std::atan2(dy, dx) * (180.0 / std::numbers::pi);
    if (!next.fixedOrigin || !next.fixedAngle)
    {
        legacy_edits::writeCalibrationKey(next, *key);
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
    return append(project,
                  ChangeCalibration{.after = std::move(next),
                                    .before = project.calibration,
                                    .afterUnit = initial ? "px" : project.lengthUnit,
                                    .beforeUnit = project.lengthUnit});
}

inline bool LegacyTrackEdits::canUndo() const
{
    return m_Head != 0;
}

inline bool LegacyTrackEdits::setClipRange(LegacyProject& project, int firstFrame, int lastFrame, int stepSize)
{
    if (firstFrame < 0 || lastFrame < firstFrame || stepSize < 1 ||
        (project.clip.sourceFrameCount && lastFrame >= project.clip.sourceFrameCount.value()))
    {
        return false;
    }
    const auto count = 1 + (static_cast<std::int64_t>(lastFrame) - firstFrame) / stepSize;
    if (!std::in_range<int>(count))
    {
        return false;
    }
    const ClipRange after{.firstFrame = firstFrame, .stepSize = stepSize, .stepCount = static_cast<int>(count)};
    const auto before = clipRange(project.clip);
    if (after == before)
    {
        return false;
    }
    return append(project, ChangeClip{.after = after, .before = before, .originalTiming = clipTiming(project.clip)});
}

inline bool LegacyTrackEdits::canRedo() const
{
    return m_Head < m_Commands.size();
}

inline bool LegacyTrackEdits::setClipTiming(LegacyProject& project, double frameDurationMs, double startTimeMs)
{
    auto candidate = project.clip;
    candidate.frameDurationMs = frameDurationMs;
    candidate.startTimeMs = startTimeMs;
    const auto before = clipTiming(project.clip);
    const auto after = clipTiming(candidate);
    if (!supportsConstantClipTimingEdits(project) || !validConstantClipTiming(candidate) || after == before)
    {
        return false;
    }
    return append(project, ChangeClipTiming{.after = after, .before = before, .originalRange = clipRange(project.clip)});
}

inline bool LegacyTrackEdits::undo(LegacyProject& project)
{
    if (!canUndo())
    {
        return false;
    }
    if (!apply(project, m_Commands.at(m_Head - 1), false))
    {
        return false;
    }
    --m_Head;
    ++m_Revision;
    return true;
}

inline bool LegacyTrackEdits::redo(LegacyProject& project)
{
    if (!canRedo())
    {
        return false;
    }
    if (!apply(project, m_Commands.at(m_Head), true))
    {
        return false;
    }
    ++m_Head;
    ++m_Revision;
    return true;
}

inline bool LegacyTrackEdits::apply(LegacyProject& project, const Edit& edit, bool forward)
{
    if (const auto* track = std::get_if<AddVector>(&edit))
    {
        if (forward)
        {
            return legacy_edits::insertTrack(
                project, project.vectors, track->position, VectorTrack{.name = track->name, .samples = {}, .id = track->id});
        }
        return legacy_edits::eraseTrack(project, project.vectors, track->id);
    }
    if (const auto* rename = std::get_if<RenameVector>(&edit))
    {
        const auto track = legacy_edits::findTrack(project, project.vectors, rename->id);
        if (track == project.vectors.end())
        {
            return false;
        }
        track->name = forward ? rename->after : rename->before;
        return true;
    }
    if (const auto* remove = std::get_if<RemoveVector>(&edit))
    {
        if (forward)
        {
            return legacy_edits::eraseTrack(project, project.vectors, remove->before.id);
        }
        return legacy_edits::insertTrack(project, project.vectors, remove->position, remove->before);
    }
    if (const auto* change = std::get_if<ChangeVectorSample>(&edit))
    {
        const auto track = legacy_edits::findTrack(project, project.vectors, change->id);
        if (track == project.vectors.end())
        {
            return false;
        }
        auto& samples = track->samples;
        const auto position = std::ranges::lower_bound(samples, change->frame, {}, &VectorSample::frame);
        const bool existing = position != samples.end() && position->frame == change->frame;
        const auto& replacement = forward ? change->after : change->before;
        if (replacement && existing)
        {
            *position = *replacement;
        }
        else if (replacement)
        {
            samples.insert(position, *replacement);
        }
        else if (existing)
        {
            samples.erase(position);
        }
        return true;
    }
    if (const auto* track = std::get_if<AddTrack>(&edit))
    {
        if (forward)
        {
            return legacy_edits::insertTrack(
                project, project.pointMasses, track->position, PointMass{.name = track->name, .marks = {}, .id = track->id});
        }
        return legacy_edits::eraseTrack(project, project.pointMasses, track->id);
    }
    if (const auto* rename = std::get_if<RenameTrack>(&edit))
    {
        const auto track = legacy_edits::findTrack(project, project.pointMasses, rename->id);
        if (track == project.pointMasses.end())
        {
            return false;
        }
        track->name = forward ? rename->after : rename->before;
        return true;
    }
    if (const auto* remove = std::get_if<RemoveTrack>(&edit))
    {
        if (forward)
        {
            return legacy_edits::eraseTrack(project, project.pointMasses, remove->before.id);
        }
        return legacy_edits::insertTrack(project, project.pointMasses, remove->position, remove->before);
    }
    if (const auto* mass = std::get_if<ChangeMass>(&edit))
    {
        const auto track = legacy_edits::findTrack(project, project.pointMasses, mass->id);
        if (track == project.pointMasses.end())
        {
            return false;
        }
        track->mass = forward ? mass->after : mass->before;
        return true;
    }
    if (const auto* change = std::get_if<ChangeMassUnit>(&edit))
    {
        project.massUnit = forward ? change->after : change->before;
        return true;
    }
    if (const auto* change = std::get_if<ChangeTimeUnit>(&edit))
    {
        project.timeUnit = forward ? change->after : change->before;
        return true;
    }
    if (const auto* change = std::get_if<ChangeCalibration>(&edit))
    {
        auto calibration = forward ? std::optional(change->after) : change->before;
        auto unit = forward ? change->afterUnit : change->beforeUnit;
        project.calibration = std::move(calibration);
        project.lengthUnit = std::move(unit);
        return true;
    }
    if (const auto* change = std::get_if<ChangeClip>(&edit))
    {
        const auto& range = forward ? change->after : change->before;
        auto candidate = project.clip;
        candidate.firstFrame = range.firstFrame;
        candidate.stepSize = range.stepSize;
        candidate.stepCount = range.stepCount;
        const bool restoringOriginal = !forward && clipTiming(project.clip) == change->originalTiming;
        if (candidate.mediaReferences.empty() && candidate.frameDurationMs && !restoringOriginal && !validConstantClipTiming(candidate))
            return false;
        project.clip = std::move(candidate);
        return true;
    }
    if (const auto* change = std::get_if<ChangeClipTiming>(&edit))
    {
        if (!supportsConstantClipTimingEdits(project))
        {
            return false;
        }
        const auto& timing = forward ? change->after : change->before;
        auto candidate = project.clip;
        candidate.frameDurationMs = timing.frameDurationMs;
        candidate.startTimeMs = timing.startTimeMs;
        const bool restoringOriginal = !forward && clipRange(project.clip) == change->originalRange;
        if (candidate.frameDurationMs && !restoringOriginal && !validConstantClipTiming(candidate))
            return false;
        project.clip = std::move(candidate);
        return true;
    }

    const auto& change = std::get<ChangeMark>(edit);
    const auto track = legacy_edits::findTrack(project, project.pointMasses, change.id);
    if (track == project.pointMasses.end())
    {
        return false;
    }
    auto& marks = track->marks;
    const auto position = std::ranges::lower_bound(marks, change.frame, {}, &Mark::frame);
    const bool existing = position != marks.end() && position->frame == change.frame;
    const auto& replacement = forward ? change.after : change.before;
    if (replacement && existing)
    {
        *position = *replacement;
    }
    else if (replacement)
    {
        marks.insert(position, *replacement);
    }
    else if (existing)
    {
        marks.erase(position);
    }
    return true;
}

inline bool LegacyTrackEdits::append(LegacyProject& project, Edit edit)
{
    // Reserve history first so a failed allocation leaves both the project and history intact.
    if (m_Head == m_Commands.capacity())
    {
        m_Commands.reserve(m_Head + std::max<std::size_t>(1, m_Head / 2));
    }
    if (!apply(project, edit, true))
    {
        return false;
    }
    for (auto& saved : m_SavedHeads)
    {
        if (saved > m_Head)
            saved.reset();
    }
    m_Commands.resize(m_Head);
    m_Commands.push_back(std::move(edit));
    ++m_Head;
    ++m_Revision;
    return true;
}

} // namespace motrack::test
