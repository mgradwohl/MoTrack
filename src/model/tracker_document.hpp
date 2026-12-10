#pragma once

#include "model/dependencies/dependency_graph.hpp"
#include "model/families.hpp"
#include "model/object_id.hpp"
#include "osp/source.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/// The typed Tracker document (docs/tracker-document.md, "Type model"): the immutable import baseline, the typed
/// objects bound to its nodes, the identity allocators, the media extension and the derived dependency graph.
/// A copyable value; copies share the baseline, typed values and graph. Mutate only through the owner's commands
/// (B2.2), on the owner's thread; workers receive copies. Standard-only interface.
namespace motrack::model
{

/// Whether typed objects are bound to baseline nodes.
enum class Associations : std::uint8_t
{
    None,    ///< No baseline (native version 1, or a document never imported from Tracker).
    Known,   ///< Every addressable baseline object has exactly one typed or Unknown object.
    Unknown, ///< A baseline is preserved but was never indexed (native versions 2 and 3).
    Stale,   ///< Bindings no longer match the current reader, or the reader refuses the baseline (#317).
};

[[nodiscard]] std::string_view associationsName(Associations associations) noexcept;

enum class ObjectState : std::uint8_t
{
    Live,
    /// Kept with its binding so that undo restores the same node and export removes exactly that element.
    Removed,
};

/// The allocator an identity came from. It classifies the identity for life, whatever its class later becomes.
enum class AllocationRange : std::uint8_t
{
    /// Typed tracks: 1, 2, ... in source order at import, then creation. The counter never rewinds.
    Counter,
    /// Unknown tracks and every other object: down from 2^64 - 1, skipping values counter identities use.
    Countdown,
};

[[nodiscard]] std::string_view allocationRangeName(AllocationRange range) noexcept;

/// The loader revision this build reads Tracker sources with (native v5's `trackerReading`, v7's `readerRevision`):
/// 1 applies Tracker's clip frame shift and the last of duplicate coordinate keys (#313, #314), 2 also takes Java's
/// slots for track frames, and 3 shows a saved mass unit as saved, an empty one included (#315). Native versions 1 to 4
/// count as revision 0.
inline constexpr std::uint32_t CURRENT_READER_REVISION = 3;

/// The first countdown identity; also the low-water mark of a document that has handed out none below it.
// Parenthesized so that a function-like `max` macro of <windows.h> (libarchive's headers include it) cannot expand.
inline constexpr std::uint64_t COUNTDOWN_START = (std::numeric_limits<std::uint64_t>::max)();

/// One addressable object.
struct ObjectSlot
{
    ObjectId id{};
    AllocationRange range = AllocationRange::Countdown;
    Role role = Role::Track;
    /// The exact (effective) Tracker class.
    std::string className{};
    /// The object node in the baseline, or none for an object MoTrack created or a document without associations.
    std::optional<osp::NodeId> binding{};
    ObjectState state = ObjectState::Live;
    /// Never null. Shared by copies and replaced, not modified, by edits.
    std::shared_ptr<const TypedValue> value{};

    [[nodiscard]] Family family() const noexcept
    {
        return familyOf(*value);
    }

    friend bool operator==(const ObjectSlot& left, const ObjectSlot& right);
};

/// The clip values Tracker XML does not hold in this form: the current media reference spellings (relative to the
/// document, or archive-root-relative) and the discovered source frame count.
struct MediaExtension
{
    std::vector<std::string> references{};
    std::optional<std::int32_t> sourceFrameCount{};

    bool operator==(const MediaExtension&) const = default;
};

/// A saved reference of the baseline that did not become a graph dependency, reported instead of dropped. The
/// reference stays in the baseline bytes; only its relationship is unknown.
struct ReferenceIssue
{
    ObjectId owner{};
    std::string field{}; ///< The reference descriptor's id.
    std::string reason{};

    bool operator==(const ReferenceIssue&) const = default;
};

/// Everything a document holds except the derived index and graph: the input of `TrackerDocument::assemble`.
struct DocumentParts
{
    std::shared_ptr<const osp::Source> baseline{};
    Associations associations = Associations::None;
    /// Imported objects in baseline order (singletons, then the elements of `tracks`), then objects MoTrack added.
    std::vector<ObjectSlot> objects{};
    /// The next counter identity (today's `nextTrackId`).
    std::uint64_t nextObjectId = 1;
    /// The lowest countdown identity handed out; it never rises.
    std::uint64_t countdownLowWater = COUNTDOWN_START;
    MediaExtension media{};
    /// The loader revision the typed values follow. A document imported by this build follows the current one; one
    /// converted from a native file keeps the revision that file records, never transformed again. Known associations
    /// require the current revision; values without them may follow an earlier or a newer one.
    std::uint32_t readerRevision = CURRENT_READER_REVISION;
};

struct DocumentError
{
    std::string message{};

    bool operator==(const DocumentError&) const = default;
};

/// The commands' access to a document's parts and derived state (commands.cpp); nothing else writes a document.
class DocumentEditor;

/// A bound point mass as its baseline node reads with this build's import policy, with PointMass.Loader's key frames
/// of that reading in ascending order: what B1's key rule compares edits with.
struct BaselinePointMass
{
    PointMassState state;
    std::vector<std::int32_t> keys;
};

/// The baseline readings a document has taken so far, shared by its copies; see `baselineReading`.
class BaselineReadings;

// The implicit move constructor can throw with MSVC's STL, whose std::map allocates a sentinel when moved.
class TrackerDocument // NOLINT(bugprone-exception-escape)
{
  public:
    /// An empty native document: a panel, clip and clip control holding the values of an empty project, without a
    /// baseline or tracks.
    TrackerDocument();

    /// Types a parsed Tracker document with B1's import policy: refusals where B1 refuses (with its messages),
    /// Unknown objects where it cannot present a class, counter identities for the typed tracks in source order
    /// and countdown identities for everything else. Associations are known.
    [[nodiscard]] static std::expected<TrackerDocument, DocumentError> importBaseline(std::shared_ptr<const osp::Source> baseline);
    /// Validates the parts (identity ranges and uniqueness, roles and families, bindings to baseline objects of the
    /// recorded class at their role's place, exactly one object per addressable baseline object with known
    /// associations and the reader revision) and derives the index and the graph. Countdown objects
    /// without an identity receive one, in baseline order.
    [[nodiscard]] static std::expected<TrackerDocument, DocumentError> assemble(DocumentParts parts);

    [[nodiscard]] const std::shared_ptr<const osp::Source>& baseline() const noexcept;
    [[nodiscard]] Associations associations() const noexcept;
    [[nodiscard]] std::span<const ObjectSlot> objects() const noexcept;
    /// Borrowed until the document changes; null for an unknown identity.
    [[nodiscard]] const ObjectSlot* object(ObjectId id) const;
    /// The live typed object of a singleton role, else its live Unknown object; null when there is none.
    [[nodiscard]] const ObjectSlot* singleton(Role role) const;
    [[nodiscard]] std::uint64_t nextObjectId() const noexcept;
    [[nodiscard]] std::uint64_t countdownLowWater() const noexcept;
    /// Whether creation can still take a counter identity: the counter stays below the countdown low-water mark.
    [[nodiscard]] bool hasCounterCapacity() const noexcept;
    [[nodiscard]] const MediaExtension& media() const noexcept;
    [[nodiscard]] std::uint32_t readerRevision() const noexcept;
    [[nodiscard]] const DependencyGraph& graph() const noexcept;
    [[nodiscard]] const std::shared_ptr<const DependencyGraph>& sharedGraph() const noexcept;
    [[nodiscard]] std::span<const ReferenceIssue> referenceIssues() const noexcept;
    /// Classes of the live Unknown elements of `tracks`, in document order (`unsupportedTrackTypes`).
    [[nodiscard]] std::vector<std::string> unknownTrackClasses() const;
    [[nodiscard]] const DocumentParts& parts() const noexcept;

    /// Compares the baseline (pointer first, then bytes), associations, reader revision, objects, counters
    /// and media extension; never the graph, which is derived.
    friend bool operator==(const TrackerDocument& left, const TrackerDocument& right);

    /// Exchanges two documents member by member without allocating, so that a prepared command commits atomically.
    void swap(TrackerDocument& other) noexcept;
    friend void swap(TrackerDocument& left, TrackerDocument& right) noexcept
    {
        left.swap(right);
    }

  private:
    friend class DocumentEditor;

    explicit TrackerDocument(DocumentParts parts);
    [[nodiscard]] std::expected<void, DocumentError> derive();

    DocumentParts m_Parts;
    std::unordered_map<ObjectId, std::size_t> m_Index;
    std::shared_ptr<const DependencyGraph> m_Graph;
    std::vector<ReferenceIssue> m_ReferenceIssues;
    /// Derived from the immutable baseline and never compared: readings of baseline point masses, taken on demand and
    /// shared by copies and by the documents commands produce, so that an edit does not read the baseline again.
    std::shared_ptr<BaselineReadings> m_Baselines;

    friend std::shared_ptr<const BaselinePointMass> baselineReading(const TrackerDocument& document, ObjectId id);
};

/// The English refusal of a source whose containers Tracker's loader cannot build (#315), which `importBaseline` and
/// B1's import both give. `motrack_project` shows the same text through Qt's translation (legacy_project.cpp).
[[nodiscard]] std::string unloadableMessage(const tracker::Unloadable& problem);

/// One step of a baseline path: the child ordinal under the parent node and the property name there.
struct PathStep
{
    std::size_t ordinal = 0;
    std::string name{};

    bool operator==(const PathStep&) const = default;
};

/// The path from the root object to a node, through the properties that contain it; it generalizes native v4's
/// `sourceIndex` and is stable across parses of the same bytes.
[[nodiscard]] std::vector<PathStep> baselinePath(const osp::Source& source, osp::NodeId node);

/// The object's label in the dependency graph: a typed track's saved name, an Unknown object's TTrack name, or none
/// (a singleton, or a track without a readable name).
[[nodiscard]] std::optional<std::string> graphLabel(const ObjectSlot& object);

/// The live typed object of a singleton role among `objects`, else its live Unknown object; null when there is none.
[[nodiscard]] const ObjectSlot* findSingleton(std::span<const ObjectSlot> objects, Role role);

/// B1's frame duration in milliseconds: an image sequence or media-free clip takes its clip control's positive
/// `delta_t`, else the video's; without a video, Tracker's stepper keeps 100 ms unless the clip control replaces it with
/// a non-zero value (#214). Movies have none here; their decoder times them.
[[nodiscard]] std::optional<double> loadedFrameDuration(const ObjectSlot* video, const ObjectSlot* control);

/// The frame duration in milliseconds that a movie's clip control saves (`delta_t`), as a positive number, or none.
/// Tracker stretches a movie's own times with it (#483; StepperClipControl and VideoClipControl.setFrameDuration): it
/// ignores the sign and a duration of 0. None for an image sequence, a project without a video, and a missing or
/// non-finite value (Tracker gives NaN or infinite times then; MoTrack keeps the movie's own times). A document without
/// typed video objects reads the Tracker baseline's clip control, but only while its one media reference is the
/// baseline's movie.
[[nodiscard]] std::optional<double> savedMovieFrameDuration(const TrackerDocument& document);

/// The clip of these objects and media extension as B1's import policy presents it (the legacy view's clip).
[[nodiscard]] ClipTimeline clipTimeline(std::span<const ObjectSlot> objects, const MediaExtension& media);
[[nodiscard]] ClipTimeline clipTimeline(const TrackerDocument& document);

/// The point mass that a bound object's baseline node reads as with this build's import policy: its marks by Tracker's
/// loaded frame and its saved key frames, which B1's key rule compares edits with. Nothing for an unbound object, one
/// that is not a point mass, or a document without known associations. Reads the object's frames again: O(marks).
[[nodiscard]] std::optional<PointMassState> baselinePointMass(const TrackerDocument& document, ObjectId id);
/// How many saved steps of the live, bound point masses Tracker loads without a position, a missing, unreadable or
/// non-finite x or y, whose frame still has no mark (#229). Tracker drops the NaN ones too; it keeps an infinite one,
/// which MoTrack cannot show. 0 without known associations.
[[nodiscard]] std::size_t ignoredPointMassSteps(const TrackerDocument& document);
/// `baselinePointMass` with the reading's key frames, read once per document and baseline object and then shared: null
/// where `baselinePointMass` gives nothing. Safe to call from any thread that holds a copy of the document.
[[nodiscard]] std::shared_ptr<const BaselinePointMass> baselineReading(const TrackerDocument& document, ObjectId id);

} // namespace motrack::model
