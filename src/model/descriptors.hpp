#pragma once

#include "model/dependencies/name_binding.hpp"
#include "model/families.hpp"
#include "osp/source.hpp"
#include "osp/value.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

/// Field descriptors of the typed families and the reference-only descriptors of untyped classes
/// (docs/tracker-document.md, "Field descriptors" and "Reference-only descriptors"). One static table per family
/// names every typed field: its stable id, OSP property and type, whether a command edits it and the graph facet
/// that edit changes, and Tracker's loader default. Descriptors also give each typed object's saver tree, the
/// properties Tracker's saver writes for the values its loaded object holds (oracle O3). Standard-only interface.
namespace motrack::model
{

/// A Qt-free scalar value: one of the OSP value types; the accessor's reason when the file saves none or an unreadable
/// one (`Missing` versus another `osp::DecodeError`, which B1's policy and native v7 tell apart); or `std::monostate`
/// for a field that is not a scalar.
using FieldValue = std::
    variant<std::monostate, osp::DecodeError, bool, std::int32_t, double, std::string, std::vector<std::string>, std::vector<std::int32_t>>;

enum class FieldKind : std::uint8_t
{
    Scalar,
    /// `framedata`: Tracker's loaded frame number to an element (a mark, vector sample or calibration key).
    FrameKeyed,
};

struct FieldDescriptor
{
    /// Stable within the family; commands, native v7 and dumps address the field by it.
    std::string_view id{};
    /// The OSP property, which is the id for every B2 field.
    std::string_view property{};
    /// The type Tracker's saver writes.
    osp::PropertyType type = osp::PropertyType::String;
    FieldKind kind = FieldKind::Scalar;
    /// Whether a command edits the field. Other fields are typed so that they are stored and dumped, never edited.
    bool commandEdits = false;
    /// The facet an edit changes (`markChanged`); absent for a track name, which renames instead, for the panel's unit
    /// labels, which change no value, and for fields no command edits.
    std::optional<Facet> facet{};
    /// Whether an edit is a rename (`renameObject`).
    bool label = false;
    /// Tracker's value when the file does not save the property (#214), as Tracker writes it; empty when the loader
    /// keeps no default of its own or depends on other objects (the frame duration).
    std::string_view loaderDefault{};
};

/// The family's typed fields in Tracker's saver order; empty for Unknown.
[[nodiscard]] std::span<const FieldDescriptor> fieldDescriptors(Family family) noexcept;
/// The descriptor with this id, or null.
[[nodiscard]] const FieldDescriptor* findField(Family family, std::string_view id) noexcept;
/// A scalar field's loaded value, or the accessor's reason it has none. Frame-keyed fields are read through their
/// series and return `std::monostate` here.
[[nodiscard]] FieldValue scalarValue(const TypedValue& value, const FieldDescriptor& field);

/// The shape of a saved reference slot.
enum class SlotShape : std::uint8_t
{
    String,      ///< One string property, e.g. `booster`.
    StringArray, ///< A `[Ljava.lang.String;` array of `[n]` elements; typed nulls are empty slots.
    Collection,  ///< A `java.util.ArrayList` of string items.
};

/// A reference slot of an untyped owner class, from the audit behind the source reference index
/// (src/tracker_references.hpp), or the panel's `referenceframe`. Each saved name binds through `NameIndex` with
/// the field's filter at load and becomes one graph dependency per slot.
struct ReferenceDescriptor
{
    std::string_view id{};
    /// Owner classes that store the field.
    std::span<const std::string_view> ownerClasses{};
    std::string_view property{};
    SlotShape shape = SlotShape::String;
    /// The largest number of slots the field can hold (DynamicSystem has two particles).
    std::uint32_t maxSlots = 10000;
    /// Whether array indices must be exactly 0 to n-1 (DynamicSystem.particles); otherwise gaps are empty slots.
    bool contiguous = false;
    DependencyKind kind = DependencyKind::MemberOf;
    Facet ownerFacet = Facet::Geometry;
    Facet targetFacet = Facet::Geometry;
    MissingTarget onMissing = MissingTarget::Blocks;
    /// The first dependency slot; fields of one kind on one owner use disjoint ranges.
    std::uint32_t slotBase = 0;
    /// Tracker's type rule for the target, as the source reference index applies it.
    CandidateFilter filter{};
};

/// Every reference-only descriptor: CenterOfMass.masses, VectorSum.vectors, the tools' attachments,
/// CircleFitter.step_attachment, the models' booster, DynamicSystem.particles and TrackerPanel.referenceframe.
[[nodiscard]] std::span<const ReferenceDescriptor> referenceDescriptors();

/// The saved names of one reference field, in slot order; an empty slot (typed null) is absent. Nothing when the
/// owner does not save the field, and `malformed` when it saves it in a shape Tracker's loader would not read the
/// same way, which the source reference index also reports.
struct SavedReferences
{
    std::vector<std::optional<std::string>> names{};
    bool malformed = false;
};
[[nodiscard]] std::optional<SavedReferences> readReferences(const osp::Source& source, osp::NodeId owner, const ReferenceDescriptor& field);

/// TTrack's saved `name` as the source reference index reads it: one string property of at most 4096 UTF-16 units,
/// otherwise none (an object without a readable name, which no saved name can refer to).
[[nodiscard]] std::optional<std::string> savedLabel(const osp::Source& source, osp::NodeId object);

/// Tracker's saver tree for an object's typed fields, in its saver order, with the values its loaded object holds.
/// Point masses: `mass`, `name`, `framedata` and `keyFrames` (as PointMass.Loader fills them). Vectors:
/// `name`, `framedata`. Other families return their scalar fields that hold a value; Unknown objects return none.
[[nodiscard]] std::vector<osp::PropertyValue> saverProperties(const TypedValue& value);

// Field semantics (docs/track-ui.md, "Descriptor metadata"): what a field's value means and which values it accepts,
// shared by the commands and the editors. They are kept beside the descriptor tables, not in `FieldDescriptor`, and
// are read with `fieldSemantics`. Every typed field has them. Wave-2 slices add the variants their fields need.

/// Exponents of the document's length, mass and time units in a quantity: a velocity is {1, 0, -1}.
struct QuantityPowers
{
    std::int8_t length = 0;
    std::int8_t mass = 0;
    std::int8_t time = 0;

    bool operator==(const QuantityPowers&) const = default;
};

enum class QuantityKind : std::uint8_t
{
    None,          ///< Not a measured value: text, a flag, a reference, or a list of them.
    Dimensionless, ///< A pure number, such as a play rate.
    /// A whole number that no frame numbering changes: steps, frames per step, or the frame shift itself.
    Count,
    /// A frame number as the file saves it, before the clip's frame shift: VideoClip `startframe` and ClipControl
    /// `frame`. Tracker loads it as `loadedFrameNumber` gives, the saved number minus `frameshift`. It is not the
    /// numbering of element keys, clip steps or times: convert it before showing it beside any of them.
    SavedFrame,
    /// A number of frames in the saved numbering (VideoClip `video_framecount`), from which Tracker's loader subtracts
    /// the frame shift as it does from a `SavedFrame` (`loadedFrameNumber`).
    SavedFrameCount,
    /// A frame number as Tracker loads it: the frame the clip steps over, the key of every frame-keyed element
    /// (`KeySemantics`) and each item of a point mass's `keyFrames`. Never a clip step.
    LoadedFrame,
    Angle,    ///< An angle, displayed in degrees or radians as the panel's `radians` setting says (C1).
    Pixels,   ///< Image pixels times the unit powers: a scale in pixels per length is `Pixels` with length -1.
    Physical, ///< The unit powers alone, displayed with the panel's unit labels.
};

/// The unit a field's number is stored in, where the file fixes one.
enum class StoredUnit : std::uint8_t
{
    Document,     ///< The panel's own units, pixels or none: the number is displayed as stored.
    Milliseconds, ///< Clip and frame times.
    /// ImageCoordSystem angles: the world x-axis measured from the image x-axis, positive counterclockwise as the
    /// image is displayed, that is toward the top of the image, where image y decreases (for positive scales).
    Degrees,
};

struct Quantity
{
    QuantityKind kind = QuantityKind::None;
    QuantityPowers powers{};
    StoredUnit stored = StoredUnit::Document;

    bool operator==(const Quantity&) const = default;
};

/// Tracker's loaded number for a `SavedFrame` or `SavedFrameCount` value: the saved number minus the clip's frame
/// shift (`clipFrameShift` of VideoClip `frameshift`), in Java's wrapping int arithmetic, as VideoClip.Loader and
/// ClipControl.Loader compute it. A clip's first frame is also kept at or after frame 0 (`loadedStartFrame`).
[[nodiscard]] std::int32_t loadedFrameNumber(std::int32_t saved, const Read<std::int32_t>& frameShift) noexcept;

/// One end of a number range.
struct Bound
{
    double value = 0.0;
    /// Whether the bound itself is accepted.
    bool inclusive = true;

    bool operator==(const Bound&) const = default;
};

/// The finite numbers a field or component accepts. Integer fields use whole bounds.
struct NumberRange
{
    std::optional<Bound> minimum{};
    std::optional<Bound> maximum{};
    /// Whether zero is refused (a coordinate scale, which must be inverted).
    bool nonZero = false;

    bool operator==(const NumberRange&) const = default;
};

/// The kind of value a field holds, which decides its check and its editor.
enum class DomainKind : std::uint8_t
{
    Boolean,
    Integer,   ///< A 32-bit integer within `range`.
    Number,    ///< A finite double within `range`.
    Text,      ///< Free text.
    Name,      ///< A track name: the name codec (`isTrackerTrackName`).
    UnitLabel, ///< A unit label: the unit codec (`isTrackerUnitLabel`).
    TextList,  ///< Strings in index order (ImageVideo `paths`).
    /// Frames within `range` in strictly ascending order (PointMass `keyFrames`). A command sets the whole list, or
    /// with an element key adds or removes that one frame, writing a boolean: whether the frame is in the list
    /// (`ValueForm`).
    FrameList,
    Reference, ///< Saved track names in the field's `referenceSlots`.
    Element,   ///< A frame-keyed element with the field's `components`; an absent element removes it.
};

struct FieldDomain
{
    DomainKind kind = DomainKind::Text;
    NumberRange range{};

    bool operator==(const FieldDomain&) const = default;
};

/// How a reference field's slots are arranged.
enum class SlotLayout : std::uint8_t
{
    Single,     ///< One target or none.
    Positional, ///< One slot per end or vertex; an empty slot is a free point (the tools' `attachments`).
    Ordered,    ///< A list of targets without gaps, of at most `maxSlots`.
};

struct SlotSemantics
{
    SlotLayout layout = SlotLayout::Single;
    /// The most slots the field can hold. For `Positional` slots this is only the reader's bound on the array index
    /// (`ReferenceDescriptor::maxSlots`), not the number of ends or vertices of the owner's class (two for a tape,
    /// three for a protractor), which the slice that types the tools adds.
    std::uint32_t maxSlots = 1;
    /// The id of the reference descriptor that binds the slots and gives their `CandidateFilter`. Empty for a view
    /// reference (the panel's `selectedtrack`), which is no graph dependency and accepts any track of the panel.
    std::string_view reference{};

    bool operator==(const SlotSemantics&) const = default;
};

/// The slots of a reference-only descriptor: a string is `Single`, a collection or a contiguous array `Ordered`, and
/// an array with gaps `Positional`. `maxSlots` is the descriptor's, the reader's bound.
[[nodiscard]] SlotSemantics slotSemantics(const ReferenceDescriptor& field) noexcept;

/// The coordinate space of an element's component.
enum class CoordinateSpace : std::uint8_t
{
    None,              ///< Not a coordinate (an angle or a scale).
    ImagePosition,     ///< A position in image pixels: origin at the top left, x right, y down.
    ImageDisplacement, ///< A difference of two image positions, in image pixels with y down.
};

/// One member of a frame-keyed field's element, in the order Tracker saves them.
struct ComponentSemantics
{
    /// The OSP property of the member in the frame object, e.g. `xtail`.
    std::string_view id{};
    Quantity quantity{};
    CoordinateSpace space = CoordinateSpace::None;
    NumberRange range{};

    bool operator==(const ComponentSemantics&) const = default;
};

/// What an element means for the frames between keys.
enum class KeyPolicy : std::uint8_t
{
    Sparse,           ///< Each frame stands alone: marks and vector samples.
    HeldUntilNextKey, ///< A key holds until the next one: coordinate keys.
};

/// Where the file saves an element whose key is a given loaded frame. The key itself (`SetField::frame`, the series)
/// is always a `QuantityKind::LoadedFrame`, so keys of different fields compare directly; only the saved index differs.
enum class SavedKeyIndex : std::uint8_t
{
    /// At the loaded frame: coordinate keys, which Tracker loads without its frame adjuster, and a point mass's key
    /// frames, an int array that the adjuster does not move either, so PointMass.Loader takes the saved numbers as
    /// loaded frames.
    LoadedFrame,
    /// `trackFrameShift(clip)` slots later: Tracker's `adjustFrameData` moves a track's `framedata` down by a positive
    /// frame shift when it loads (docs/tracker-document.md, "`frameshift` (#313)", with the cases it leaves alone).
    ShiftedByTrackFrameShift,
};

/// A boolean field of the same object that fixes components for every frame, as `fixedorigin` fixes the origin.
struct FixingFlag
{
    std::string_view field{};
    /// Ids of the components the flag fixes.
    std::span<const std::string_view> components{};
};

struct KeySemantics
{
    KeyPolicy policy = KeyPolicy::Sparse;
    SavedKeyIndex savedIndex = SavedKeyIndex::LoadedFrame;
    std::span<const FixingFlag> fixedBy{};
};

struct FieldSemantics
{
    Quantity quantity{};
    FieldDomain domain{};
    /// Reference fields only. (Not `slots`, which Qt defines as a macro.)
    std::optional<SlotSemantics> referenceSlots{};
    /// Frame-keyed fields only: the element's members, in saver order.
    std::span<const ComponentSemantics> components{};
    /// Fields a command addresses by frame: the frame-keyed fields, and a `FrameList`, whose frames each stand alone.
    std::optional<KeySemantics> keys{};
};

/// The semantics of a typed field; null when the family has no field with this id.
[[nodiscard]] const FieldSemantics* fieldSemantics(Family family, std::string_view id) noexcept;

/// Why a value cannot be stored in a field. User interfaces translate by code, with the field's domain for the bound.
enum class FieldRefusal : std::uint8_t
{
    UnknownField, ///< The family has no field with this id.
    ReadOnly,     ///< No command edits the field.
    WrongType,    ///< Not a value of the field's type; an unsaved or unreadable value, and an element of another family.
    NotFinite,    ///< NaN or an infinity, or a vector whose tip is not finite.
    BelowMinimum, ///< Below the domain's minimum, or equal to an exclusive one.
    /// Above the domain's maximum, or equal to an exclusive one. No typed field has a maximum yet, so only
    /// `validateNumber` returns it.
    AboveMaximum,
    Zero,        ///< Zero where the domain excludes it.
    EmptyText,   ///< An empty name or unit label.
    InvalidName, ///< A name the track name codec refuses.
    InvalidUnit, ///< A label the unit codec refuses.
    /// A frame list that repeats a frame or is out of order.
    NotAscending,
    ElementNode, ///< A new element that names a baseline node; it keeps the node of the element it replaces.
};

/// Stable diagnostic spelling for logs and tests, e.g. "below-minimum".
[[nodiscard]] std::string_view fieldRefusalName(FieldRefusal refusal) noexcept;

/// A value that `validateField` checks: the scalar a command writes to a field, or an element of a frame-keyed field
/// (`std::monostate` is an absent element). The commands' `CommandValue` is this type.
using FieldInput = std::variant<std::monostate,
                                osp::DecodeError,
                                bool,
                                std::int32_t,
                                double,
                                std::string,
                                std::vector<std::string>,
                                std::vector<std::int32_t>,
                                FrameElement<Mark>,
                                FrameElement<VectorSample>,
                                FrameElement<CoordKey>>;

/// Whether a finite number lies in `range`.
[[nodiscard]] std::expected<void, FieldRefusal> validateNumber(const NumberRange& range, double value) noexcept;

/// Which form of a field a value is written to.
enum class ValueForm : std::uint8_t
{
    /// The field's own value, or an element of a frame-keyed field, which has no other form.
    Whole,
    /// One item of a `FrameList`, addressed by its frame (a `SetField` of `keyFrames` with an element key): a boolean.
    Element,
};

/// The domain check of a value that a new command writes to a field: the check `SetField` applies, which editors call
/// on every change so that they never offer what the command refuses for its domain. It reads no document, so it knows
/// nothing of stale values, element keys or family invariants (unique names, clip timing), nor of the one value a
/// command accepts outside the domain: a point mass's whole `keyFrames` returning to the unsaved or unreadable reading
/// of its own baseline, which this function refuses as `WrongType`.
[[nodiscard]] std::expected<void, FieldRefusal>
validateField(Family family, std::string_view field, const FieldInput& value, ValueForm form = ValueForm::Whole);

} // namespace motrack::model
