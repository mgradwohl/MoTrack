#pragma once

#include "model/commands.hpp"
#include "model/families.hpp"
#include "model/object_id.hpp"
#include "model/tracker_document.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <vector>

/// The undo history and revisions of one live document (docs/tracker-document.md, "Ownership, revisions and caches").
/// The owner (a document session or archive-group member) holds the live `TrackerDocument` and this history together;
/// revisions belong to the owner, not to the value, so copying or restoring a value never moves them backward. GUI
/// (owner) thread only. Standard-only interface.
namespace motrack::model
{

/// The outputs whose saved state a history tracks: the native companion and the standard Tracker file.
enum class SaveTarget : std::uint8_t
{
    Native,
    Tracker,
};

/// A step that moves a history by one entry.
enum class HistoryStep : std::uint8_t
{
    Undo,
    Redo,
};

/// What a history step does to an object it addresses.
enum class ObjectChange : std::uint8_t
{
    Edited,   ///< It is live before and after the step.
    Restored, ///< It is live only after the step: an undone removal or a redone insertion.
    Removed,  ///< It is not live after the step: an undone insertion, a redone removal or both in one batch.
};

struct AffectedObject
{
    ObjectId object{};
    ObjectChange change = ObjectChange::Edited;

    bool operator==(const AffectedObject&) const = default;
};

/// The history binds to the live document it is first given and refuses any other: undo entries address that document's
/// identities and state. The owner keeps the live document at a stable address for the history's lifetime.
class DocumentHistory
{
  public:
    /// An empty history with a runtime identity no other history of this process has.
    DocumentHistory();
    // A copy would share the runtime identity, so caches keyed by it could confuse the two owners.
    DocumentHistory(const DocumentHistory&) = delete;
    DocumentHistory& operator=(const DocumentHistory&) = delete;
    DocumentHistory(DocumentHistory&&) = delete;
    DocumentHistory& operator=(DocumentHistory&&) = delete;
    ~DocumentHistory() = default;

    /// Identifies the live owner for the process's lifetime; Revert and replacement keep it.
    [[nodiscard]] std::uint64_t runtimeIdentity() const noexcept;
    /// Advances on every command, undo, redo and clear, as TrackEdits' revision does; save checkpoints use it.
    [[nodiscard]] std::uint64_t revision() const noexcept;
    /// Advances whenever the history revision does and on every update outside history, so caches keyed by
    /// (runtime identity, document revision) never match an earlier or replaced value.
    [[nodiscard]] std::uint64_t documentRevision() const noexcept;
    /// How often another value has been assigned to the live document: by `assign` and `replace`, after they installed
    /// it. Commands, undo, redo, `update` and `clear` leave it. A replacement's identities can start at 1 again, so an
    /// identity kept outside the document is valid only with the runtime identity and the count it was taken at.
    [[nodiscard]] std::uint64_t assignmentCount() const noexcept;

    [[nodiscard]] bool canUndo() const noexcept;
    [[nodiscard]] bool canRedo() const noexcept;
    /// The objects that the next undo or redo addresses, each once, in the order the step first reaches them, batches
    /// within batches included. Empty when there is no such step or it changes nothing (`recordUnchanged`). It describes
    /// the stored command and does not check that the step would be accepted.
    [[nodiscard]] std::vector<AffectedObject> affectedObjects(HistoryStep step) const;
    /// The command that the next undo or redo applies: the inverse of the entry it undoes, or the command it redoes. Null
    /// when there is no such step or it changes nothing (`recordUnchanged`). It describes the stored command, as
    /// `affectedObjects` does, and does not check that the step would be accepted. Valid until the history changes.
    [[nodiscard]] const Command* stepCommand(HistoryStep step) const noexcept;
    /// `storedValues` of every entry: a size proxy for tests and the benchmark.
    [[nodiscard]] std::size_t storedValues() const noexcept;

    /// Applies a new command to `live` and records it, or refuses it and changes nothing: not the document, the
    /// history, either revision or the save heads. A command that advances the identity counter leaves every saved
    /// output stale, since undo never rewinds the counter.
    std::expected<void, CommandError> apply(TrackerDocument& live, const Command& command);
    /// Records a step that leaves the document as it is, so that undo and redo cross it and the saved outputs become
    /// stale, as after a command. Only for the TrackEdits façade, which until B3 keeps the undo step TrackEdits recorded
    /// for a calibration that changes nothing (docs/tracker-document.md, "Validation and atomicity"); a command must
    /// change something.
    std::expected<void, CommandError> recordUnchanged(TrackerDocument& live);
    /// Applies the inverse of the last applied command, or refuses without moving the head.
    std::expected<void, CommandError> undo(TrackerDocument& live);
    std::expected<void, CommandError> redo(TrackerDocument& live);

    /// Installs a replacement or a reverted value: `live` becomes `installedValue(incoming, live)` (the allocators never
    /// rewind, so a reverted value keeps the counter's high-water mark; its graph's nodes are marked changed above both
    /// graphs' revisions), the history is cleared and both revisions advance. Throws std::logic_error for a document
    /// other than the history's own.
    void assign(TrackerDocument& live, TrackerDocument incoming);
    /// Installs another document in the owner's place (`replacementValue`): exactly `incoming`, with its own allocators,
    /// because nothing of the replaced document survives. The history is cleared and both revisions advance, as for
    /// `assign`. Throws std::logic_error for a document other than the history's own.
    void replace(TrackerDocument& live, TrackerDocument incoming);
    /// Installs a value changed outside history (such as a discovered media extent) as `installedValue(next, live)`: the
    /// history and save heads stay and the document revision advances. The carried allocators keep the identities the
    /// history's entries hold from being allocated again.
    void update(TrackerDocument& live, TrackerDocument next);
    /// Forgets every entry and marks the current state saved for every output.
    void clear() noexcept;

    void markSaved(SaveTarget target = SaveTarget::Native) noexcept;
    /// The output no longer represents a known history state (for example, a completed stale save).
    void invalidateSaved(SaveTarget target = SaveTarget::Native) noexcept;
    [[nodiscard]] bool isModified(SaveTarget target = SaveTarget::Native) const noexcept;

  private:
    struct Entry
    {
        /// The command that moves the document across this entry next: its undo while the head is past it, its redo
        /// otherwise.
        Command next;
        /// The clip timeline before the command was first applied (see ApplyOptions::restoresTimeline).
        ClipTimeline timelineBefore;
        /// A step recorded by `recordUnchanged`: undo and redo cross it without touching the document.
        bool unchanged = false;
    };

    void reserveEntry();
    void record(Entry entry) noexcept;
    void install(TrackerDocument& live, TrackerDocument value);
    [[nodiscard]] bool bind(const TrackerDocument& live) noexcept;
    [[nodiscard]] static std::unexpected<CommandError> foreign();

    std::uint64_t m_RuntimeIdentity;
    /// The live document this history belongs to, once it has been given one; never dereferenced.
    const TrackerDocument* m_Live = nullptr;
    std::vector<Entry> m_Entries;
    std::size_t m_Head = 0;
    std::array<std::optional<std::size_t>, 2> m_SavedHeads{0, 0};
    std::uint64_t m_Revision = 0;
    std::uint64_t m_DocumentRevision = 0;
    std::uint64_t m_AssignmentCount = 0;
};

} // namespace motrack::model
