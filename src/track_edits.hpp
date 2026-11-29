#pragma once

#include "legacy_project.hpp"
#include "legacy_view.hpp"
#include "model/commands.hpp"
#include "model/document_history.hpp"
#include "model/tracker_document.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace motrack
{

struct CalibrationDistance
{
    int frame;
    double imageDeltaX;
    double imageDeltaY;
    double knownLength;
    double defaultOriginX;
    double defaultOriginY;
    std::string unit;
};

struct ClipRange
{
    int firstFrame;
    int stepSize;
    std::optional<int> stepCount;
    bool operator==(const ClipRange&) const = default;
};

struct AxesPlacement
{
    int frame;
    double originX;
    double originY;
    double positiveX;
    double positiveY;
};

struct ClipTiming
{
    std::optional<double> frameDurationMs;
    double startTimeMs;
    bool operator==(const ClipTiming&) const = default;
};

[[nodiscard]] ClipRange clipRange(const Clip& clip);
[[nodiscard]] ClipTiming clipTiming(const Clip& clip);

using SaveTarget = model::SaveTarget;

/// The edit history of one live document: the index-based operations of the track list, marks table and dialogs as a
/// façade over the typed document's ID-addressed commands and its `DocumentHistory` (docs/tracker-document.md, "What
/// `LegacyProject` keeps until B3"). List positions are resolved to identities through the legacy view when an edit is
/// made; undo and redo refuse a missing target without moving the history. The façade also owns the live owner's
/// legacy view cache, keyed by (runtime identity, document revision).
///
/// A history belongs to the live document it is first given, which must stay at one address, and refuses any other.
/// Owner (GUI) thread only. B3 replaces it with ID-based consumers.
class TrackEdits
{
  public:
    TrackEdits() = default;
    TrackEdits(const TrackEdits&) = delete;
    TrackEdits& operator=(const TrackEdits&) = delete;
    TrackEdits(TrackEdits&&) = delete;
    TrackEdits& operator=(TrackEdits&&) = delete;
    ~TrackEdits() = default;

    /// Forgets every entry and marks the current state saved for every output.
    void clear();
    void markSaved(SaveTarget target = SaveTarget::Native);
    /// The file no longer represents a known history state (for example, a completed stale save).
    void invalidateSaved(SaveTarget target = SaveTarget::Native);
    [[nodiscard]] bool isModified(SaveTarget target = SaveTarget::Native) const;
    /// Changes after each edit, undo, redo or document reset; detects stale asynchronous save snapshots. Updates outside
    /// history leave it unchanged.
    [[nodiscard]] std::uint64_t revision() const;
    /// The key of this owner's caches: it also changes with every update outside history and every assignment.
    [[nodiscard]] DocumentStamp stamp() const;

    /// The read-only legacy view of `document`, which must be this history's live document. Built at most once per
    /// document revision; frame-keyed edits made through this façade edit a view nobody else holds in place.
    [[nodiscard]] std::shared_ptr<const LegacyProject> view(const model::TrackerDocument& document) const;

    /// Installs a replacement or a reverted value (`DocumentHistory::assign`): the history is cleared, both revisions
    /// advance and the identity allocators never rewind.
    void assign(model::TrackerDocument& document, model::TrackerDocument incoming);
    /// Installs another document in the owner's place (`DocumentHistory::replace`): exactly `incoming`, history cleared.
    void replace(model::TrackerDocument& document, model::TrackerDocument incoming);
    /// Installs a value changed outside history (`DocumentHistory::update`), such as `adoptMediaExtent`'s: the history,
    /// its revision and the save heads stay, so the document is not marked modified.
    void update(model::TrackerDocument& document, model::TrackerDocument next);

    /// Applies an ID-addressed command and records it, or refuses it and changes nothing (`DocumentHistory::apply`).
    /// When the command edits only point-mass marks (with their key frames) and vector samples, a view that nobody else
    /// holds takes the document's new values in place, so that a tracking run does not rebuild it for every mark. Any
    /// other command leaves the cached view out of date, and the next request rebuilds it.
    /// A caller that ignored the result would hide a refusal from the user.
    [[nodiscard]] std::expected<void, model::CommandError> apply(model::TrackerDocument& document, const model::Command& command);
    /// The history the commands are recorded in, to read: the runtime identity, the assignment count and what the next
    /// undo or redo affects. Only this class's methods change it.
    [[nodiscard]] const model::DocumentHistory& documentHistory() const noexcept;

    bool createPointMass(model::TrackerDocument& document, std::string name);
    bool renamePointMass(model::TrackerDocument& document, std::size_t track, std::string name);
    bool setPointMassValue(model::TrackerDocument& document, std::size_t track, double mass);
    /// Change the project-wide mass label without converting numerical mass values.
    bool setMassUnit(model::TrackerDocument& document, std::string unit);
    /// Change the time label without converting timing or derived numerical data.
    bool setTimeUnit(model::TrackerDocument& document, std::string unit);
    bool removePointMass(model::TrackerDocument& document, std::size_t track);
    bool markPointMass(model::TrackerDocument& document, std::size_t track, Mark mark);
    bool removeMark(model::TrackerDocument& document, std::size_t track, int frame);
    bool createVector(model::TrackerDocument& document, std::string name);
    bool renameVector(model::TrackerDocument& document, std::size_t track, std::string name);
    bool removeVector(model::TrackerDocument& document, std::size_t track);
    /// Store image-pixel tail and components at an original video frame, independent of calibration.
    bool markVector(model::TrackerDocument& document, std::size_t track, VectorSample sample);
    bool removeVectorSample(model::TrackerDocument& document, std::size_t track, int frame);
    /// A calibration that changes nothing still records an undo step, as before the façade.
    bool calibrateDistance(model::TrackerDocument& document, CalibrationDistance distance);
    bool setCoordinateAxes(model::TrackerDocument& document, AxesPlacement axes);
    bool setClipRange(model::TrackerDocument& document, int firstFrame, int lastFrame, int stepSize);
    /// Change an existing bounded media-free clip's constant timing, in milliseconds.
    /// Model/data and unknown track providers are refused without changing project or history.
    bool setClipTiming(model::TrackerDocument& document, double frameDurationMs, double startTimeMs);
    [[nodiscard]] bool canUndo() const;
    [[nodiscard]] bool canRedo() const;
    bool undo(model::TrackerDocument& document);
    bool redo(model::TrackerDocument& document);

  private:
    /// Applies and records a command for an index-based method, without touching the cached view.
    bool record(model::TrackerDocument& document, const model::Command& command);
    bool set(model::TrackerDocument& document, model::ObjectId object, std::string field, model::CommandValue after);
    /// Applies an edit of one frame-keyed element and brings an unshared cached view up to date in place.
    bool applyFrameEdit(model::TrackerDocument& document, const model::Command& command, const std::function<void(LegacyProject&)>& patch);
    bool writeVectorSample(model::TrackerDocument& document, TrackId id, int frame, const std::optional<VectorSample>& sample);
    bool calibrate(model::TrackerDocument& document, const Calibration& next, const std::string& lengthUnit);

    model::DocumentHistory m_History;
    mutable LegacyViewCache m_Views;
    /// The document `m_Views` was last built for; never dereferenced.
    mutable const model::TrackerDocument* m_Viewed = nullptr;
};

} // namespace motrack
