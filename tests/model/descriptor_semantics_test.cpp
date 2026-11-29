#include "../corpus_documents.hpp"
#include "../osp_layout.hpp"
#include "model/commands.hpp"
#include "model/descriptors.hpp"
#include "model/families.hpp"
#include "model/tracker_document.hpp"
#include "osp/source.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

using motrack::model::Batch;
using motrack::model::Bound;
using motrack::model::CommandErrorCode;
using motrack::model::CommandValue;
using motrack::model::CoordinateSpace;
using motrack::model::CoordKey;
using motrack::model::DomainKind;
using motrack::model::Family;
using motrack::model::FieldDescriptor;
using motrack::model::FieldKind;
using motrack::model::FieldRefusal;
using motrack::model::FieldSemantics;
using motrack::model::FrameElement;
using motrack::model::KeyPolicy;
using motrack::model::Mark;
using motrack::model::NumberRange;
using motrack::model::ObjectSlot;
using motrack::model::ObjectState;
using motrack::model::Quantity;
using motrack::model::QuantityKind;
using motrack::model::QuantityPowers;
using motrack::model::SavedKeyIndex;
using motrack::model::SetField;
using motrack::model::SlotLayout;
using motrack::model::SlotSemantics;
using motrack::model::StoredUnit;
using motrack::model::TrackerDocument;
using motrack::model::ValueForm;
using motrack::model::VectorSample;
using motrack::osp::DecodeError;

constexpr std::array FAMILIES{Family::Panel,
                              Family::Clip,
                              Family::Video,
                              Family::ClipControl,
                              Family::Coordinates,
                              Family::PointMass,
                              Family::Vector,
                              Family::Unknown};

using FieldKey = std::pair<Family, std::string_view>;

constexpr double NAN_VALUE = std::numeric_limits<double>::quiet_NaN();
constexpr double INFINITY_VALUE = std::numeric_limits<double>::infinity();

std::optional<FieldRefusal> refusalOf(Family family, std::string_view field, const CommandValue& value, ValueForm form = ValueForm::Whole)
{
    const auto valid = motrack::model::validateField(family, field, value, form);
    return valid ? std::nullopt : std::optional(valid.error());
}

std::optional<FieldRefusal> refusalOf(const NumberRange& range, double value)
{
    const auto valid = motrack::model::validateNumber(range, value);
    return valid ? std::nullopt : std::optional(valid.error());
}

const FieldSemantics& semanticsOf(Family family, std::string_view field)
{
    const auto* semantics = motrack::model::fieldSemantics(family, field);
    if (semantics == nullptr)
    {
        throw std::runtime_error("No semantics for field " + std::string(field));
    }
    return *semantics;
}

/// The key policy of a frame-keyed field.
const motrack::model::KeySemantics& keysOf(const FieldSemantics& semantics)
{
    if (!semantics.keys)
    {
        throw std::runtime_error("The field is not frame-keyed.");
    }
    return *semantics.keys;
}

/// The insertion that creates a point mass or vector named `name`.
motrack::model::Insert newTrack(const TrackerDocument& document, Family family, std::string name)
{
    auto created = motrack::model::createTrack(document, family, std::move(name));
    if (!created)
    {
        throw std::runtime_error("The document cannot create a track.");
    }
    return std::move(*created);
}

std::vector<std::string_view> componentIds(const FieldSemantics& semantics)
{
    std::vector<std::string_view> ids;
    ids.reserve(semantics.components.size());
    for (const auto& component : semantics.components)
    {
        ids.push_back(component.id);
    }
    return ids;
}

TEST(DescriptorSemantics, EveryTypedFieldHasSemantics)
{
    std::size_t described = 0;
    for (const auto family : FAMILIES)
    {
        for (const auto& field : motrack::model::fieldDescriptors(family))
        {
            SCOPED_TRACE(std::string(motrack::model::familyName(family)) + "." + std::string(field.id));
            const auto* semantics = motrack::model::fieldSemantics(family, field.id);
            ASSERT_NE(semantics, nullptr);
            ++described;
            const bool keyed = field.kind == FieldKind::FrameKeyed;
            const auto kind = semantics->domain.kind;
            EXPECT_EQ(kind == DomainKind::Element, keyed);
            EXPECT_EQ(!semantics->components.empty(), keyed);
            // A command addresses by frame the elements of a frame-keyed field and the items of a frame list.
            EXPECT_EQ(semantics->keys.has_value(), keyed || kind == DomainKind::FrameList);
            EXPECT_EQ(semantics->referenceSlots.has_value(), kind == DomainKind::Reference);
            EXPECT_EQ(kind == DomainKind::Name, field.label);
            // The number kinds and the frame list carry a quantity, and nothing else does.
            const bool number = kind == DomainKind::Integer || kind == DomainKind::Number || kind == DomainKind::FrameList;
            EXPECT_EQ(semantics->quantity.kind != QuantityKind::None, number);
            for (const auto& component : semantics->components)
            {
                EXPECT_FALSE(component.id.empty());
                EXPECT_NE(component.quantity.kind, QuantityKind::None);
            }
        }
    }
    // Panel 7, clip 6, video 3, clip control 4, coordinates 5, point mass 4, vector 2.
    EXPECT_EQ(described, 31u);
    EXPECT_TRUE(motrack::model::fieldDescriptors(Family::Unknown).empty());
    EXPECT_EQ(motrack::model::fieldSemantics(Family::Unknown, "name"), nullptr);
    EXPECT_EQ(motrack::model::fieldSemantics(Family::PointMass, "nope"), nullptr);
    EXPECT_EQ(motrack::model::fieldSemantics(Family::Vector, "mass"), nullptr);
}

TEST(DescriptorSemantics, QuantitiesNameUnitsFramesAndStoredUnits)
{
    const Quantity milliseconds{.kind = QuantityKind::Physical, .powers = {.time = 1}, .stored = StoredUnit::Milliseconds};
    const Quantity savedFrame{.kind = QuantityKind::SavedFrame};
    const Quantity count{.kind = QuantityKind::Count};
    EXPECT_EQ(semanticsOf(Family::PointMass, "mass").quantity, (Quantity{.kind = QuantityKind::Physical, .powers = {.mass = 1}}));
    EXPECT_EQ(semanticsOf(Family::Clip, "starttime").quantity, milliseconds);
    EXPECT_EQ(semanticsOf(Family::ClipControl, "delta_t").quantity, milliseconds);
    EXPECT_EQ(semanticsOf(Family::Video, "delta_t").quantity, milliseconds);
    // The two saved frame numbers and the saved frame count are in the file's numbering, before the frame shift; only
    // a point mass's key frames are loaded frames.
    EXPECT_EQ(semanticsOf(Family::Clip, "startframe").quantity, savedFrame);
    EXPECT_EQ(semanticsOf(Family::ClipControl, "frame").quantity, savedFrame);
    EXPECT_EQ(semanticsOf(Family::Clip, "video_framecount").quantity, (Quantity{.kind = QuantityKind::SavedFrameCount}));
    for (const auto* field : {"stepsize", "stepcount", "frameshift"})
    {
        EXPECT_EQ(semanticsOf(Family::Clip, field).quantity, count) << field;
    }
    for (const auto family : FAMILIES)
    {
        for (const auto& field : motrack::model::fieldDescriptors(family))
        {
            const bool keyFrames = family == Family::PointMass && field.id == "keyFrames";
            EXPECT_EQ(semanticsOf(family, field.id).quantity.kind == QuantityKind::LoadedFrame, keyFrames) << field.id;
        }
    }
    EXPECT_EQ(semanticsOf(Family::ClipControl, "rate").quantity, (Quantity{.kind = QuantityKind::Dimensionless}));
    EXPECT_EQ(semanticsOf(Family::Panel, "length_unit").quantity, Quantity{});
    EXPECT_NE((QuantityPowers{.length = 1, .time = -1}), (QuantityPowers{.length = 1}));
}

TEST(DescriptorSemantics, DomainsHoldTheBoundsCommandsApply)
{
    const auto minimum = [](Family family, std::string_view field)
    {
        return semanticsOf(family, field).domain.range.minimum;
    };
    EXPECT_EQ(minimum(Family::PointMass, "mass"), (Bound{.value = motrack::model::MINIMUM_POINT_MASS, .inclusive = true}));
    EXPECT_EQ(minimum(Family::ClipControl, "delta_t"), (Bound{.value = 0.0, .inclusive = false}));
    EXPECT_EQ(minimum(Family::Clip, "startframe"), (Bound{.value = 0.0}));
    EXPECT_EQ(minimum(Family::Clip, "stepsize"), (Bound{.value = 1.0}));
    EXPECT_EQ(minimum(Family::Clip, "stepcount"), (Bound{.value = 1.0}));
    EXPECT_EQ(semanticsOf(Family::Clip, "starttime").domain.range, NumberRange{});
    // Fields no command edits keep an open range: nothing is refused that a file may hold.
    EXPECT_EQ(semanticsOf(Family::Clip, "frameshift").domain.range, NumberRange{});
    EXPECT_EQ(semanticsOf(Family::Video, "delta_t").domain.range, NumberRange{});

    const std::map<FieldKey, DomainKind> kinds{
        {{Family::Panel, "description"}, DomainKind::Text},
        {{Family::Panel, "mass_unit"}, DomainKind::UnitLabel},
        {{Family::Panel, "selectedtrack"}, DomainKind::Reference},
        {{Family::Clip, "stepcount"}, DomainKind::Integer},
        {{Family::Video, "paths"}, DomainKind::TextList},
        {{Family::Video, "path"}, DomainKind::Text},
        {{Family::ClipControl, "looping"}, DomainKind::Boolean},
        {{Family::Coordinates, "locked"}, DomainKind::Boolean},
        {{Family::PointMass, "mass"}, DomainKind::Number},
        {{Family::Vector, "name"}, DomainKind::Name},
    };
    for (const auto& [key, kind] : kinds)
    {
        EXPECT_EQ(semanticsOf(key.first, key.second).domain.kind, kind) << key.second;
    }
}

TEST(DescriptorSemantics, FrameKeyedFieldsListTheirComponentsSpacesAndKeyPolicies)
{
    const Quantity pixels{.kind = QuantityKind::Pixels};
    const auto& marks = semanticsOf(Family::PointMass, "framedata");
    EXPECT_EQ(componentIds(marks), (std::vector<std::string_view>{"x", "y"}));
    for (const auto& component : marks.components)
    {
        EXPECT_EQ(component.quantity, pixels);
        EXPECT_EQ(component.space, CoordinateSpace::ImagePosition);
        EXPECT_EQ(component.range, NumberRange{});
    }
    EXPECT_EQ(keysOf(marks).policy, KeyPolicy::Sparse);
    EXPECT_EQ(keysOf(marks).savedIndex, SavedKeyIndex::ShiftedByTrackFrameShift);
    EXPECT_TRUE(keysOf(marks).fixedBy.empty());

    const auto& samples = semanticsOf(Family::Vector, "framedata");
    EXPECT_EQ(componentIds(samples), (std::vector<std::string_view>{"xtail", "ytail", "xcomponent", "ycomponent"}));
    EXPECT_EQ(samples.components[1].space, CoordinateSpace::ImagePosition);
    EXPECT_EQ(samples.components[2].space, CoordinateSpace::ImageDisplacement);
    EXPECT_EQ(samples.components[3].quantity, pixels);
    EXPECT_EQ(keysOf(samples).policy, KeyPolicy::Sparse);
    EXPECT_EQ(keysOf(samples).savedIndex, SavedKeyIndex::ShiftedByTrackFrameShift);

    const auto& keys = semanticsOf(Family::Coordinates, "framedata");
    EXPECT_EQ(componentIds(keys), (std::vector<std::string_view>{"xorigin", "yorigin", "angle", "xscale", "yscale"}));
    EXPECT_EQ(keys.components[0].space, CoordinateSpace::ImagePosition);
    EXPECT_EQ(keys.components[2].quantity, (Quantity{.kind = QuantityKind::Angle, .stored = StoredUnit::Degrees}));
    EXPECT_EQ(keys.components[2].space, CoordinateSpace::None);
    // A scale is pixels per world length and must be invertible.
    for (const auto index : {std::size_t{3}, std::size_t{4}})
    {
        EXPECT_EQ(keys.components[index].quantity, (Quantity{.kind = QuantityKind::Pixels, .powers = {.length = -1}}));
        EXPECT_TRUE(keys.components[index].range.nonZero);
    }
    ASSERT_EQ(keysOf(keys).policy, KeyPolicy::HeldUntilNextKey);
    EXPECT_EQ(keysOf(keys).savedIndex, SavedKeyIndex::LoadedFrame);

    // A point mass's key frames are no frame-keyed field, but a command addresses them by frame too: each frame is a
    // key frame or not on its own, and the list saves loaded frames, which the frame shift does not move.
    const auto& keyFrames = semanticsOf(Family::PointMass, "keyFrames");
    EXPECT_EQ(keyFrames.domain.kind, DomainKind::FrameList);
    EXPECT_EQ(keyFrames.domain.range.minimum, (Bound{.value = 0.0}));
    EXPECT_EQ(keyFrames.quantity, (Quantity{.kind = QuantityKind::LoadedFrame}));
    EXPECT_TRUE(keyFrames.components.empty());
    EXPECT_EQ(keysOf(keyFrames).policy, KeyPolicy::Sparse);
    EXPECT_EQ(keysOf(keyFrames).savedIndex, SavedKeyIndex::LoadedFrame);
    // Each fixing flag is a boolean field of the family and fixes components of the element.
    std::map<std::string_view, std::vector<std::string_view>> fixed;
    for (const auto& flag : keysOf(keys).fixedBy)
    {
        EXPECT_EQ(semanticsOf(Family::Coordinates, flag.field).domain.kind, DomainKind::Boolean);
        fixed[flag.field].assign(flag.components.begin(), flag.components.end());
    }
    const std::map<std::string_view, std::vector<std::string_view>> expected{
        {"fixedorigin", {"xorigin", "yorigin"}}, {"fixedangle", {"angle"}}, {"fixedscale", {"xscale", "yscale"}}};
    EXPECT_EQ(fixed, expected);
}

TEST(DescriptorSemantics, ReferenceFieldsDescribeTheirSlots)
{
    // The panel's reference frame binds through its reference descriptor; the saved selection is a view reference.
    EXPECT_EQ(semanticsOf(Family::Panel, "referenceframe").referenceSlots,
              (SlotSemantics{.layout = SlotLayout::Single, .maxSlots = 1, .reference = "panel.referenceframe"}));
    EXPECT_EQ(semanticsOf(Family::Panel, "selectedtrack").referenceSlots, SlotSemantics{});

    const std::map<std::string_view, std::pair<SlotLayout, std::uint32_t>> expected{
        {"center-of-mass.masses", {SlotLayout::Ordered, 10000}},
        {"vector-sum.vectors", {SlotLayout::Ordered, 10000}},
        {"tool.attachments", {SlotLayout::Positional, 10000}},
        {"circle-fitter.step_attachment", {SlotLayout::Single, 1}},
        {"model.booster", {SlotLayout::Single, 1}},
        {"dynamic-system.particles", {SlotLayout::Ordered, 2}},
        {"panel.referenceframe", {SlotLayout::Single, 1}},
    };
    const auto references = motrack::model::referenceDescriptors();
    ASSERT_EQ(references.size(), expected.size());
    for (const auto& reference : references)
    {
        SCOPED_TRACE(std::string(reference.id));
        const auto layout = motrack::model::slotSemantics(reference);
        ASSERT_TRUE(expected.contains(reference.id));
        EXPECT_EQ(layout.layout, expected.at(reference.id).first);
        EXPECT_EQ(layout.maxSlots, expected.at(reference.id).second);
        EXPECT_EQ(layout.reference, reference.id);
    }
}

TEST(DescriptorSemantics, NumberRangesRefuseWhatLiesOutside)
{
    const NumberRange open{};
    EXPECT_EQ(refusalOf(open, -1e300), std::nullopt);
    EXPECT_EQ(refusalOf(open, 0.0), std::nullopt);
    EXPECT_EQ(refusalOf(open, NAN_VALUE), FieldRefusal::NotFinite);
    EXPECT_EQ(refusalOf(open, -INFINITY_VALUE), FieldRefusal::NotFinite);

    const NumberRange closed{.minimum = Bound{.value = -2.0}, .maximum = Bound{.value = 5.0}};
    EXPECT_EQ(refusalOf(closed, -2.0), std::nullopt);
    EXPECT_EQ(refusalOf(closed, 5.0), std::nullopt);
    EXPECT_EQ(refusalOf(closed, -2.5), FieldRefusal::BelowMinimum);
    EXPECT_EQ(refusalOf(closed, 5.5), FieldRefusal::AboveMaximum);
    EXPECT_EQ(refusalOf(closed, INFINITY_VALUE), FieldRefusal::NotFinite);

    const NumberRange exclusive{.minimum = Bound{.value = 0.0, .inclusive = false}, .maximum = Bound{.value = 1.0, .inclusive = false}};
    EXPECT_EQ(refusalOf(exclusive, 0.5), std::nullopt);
    EXPECT_EQ(refusalOf(exclusive, 0.0), FieldRefusal::BelowMinimum);
    EXPECT_EQ(refusalOf(exclusive, 1.0), FieldRefusal::AboveMaximum);

    const NumberRange nonZero{.minimum = Bound{.value = -1.0}, .nonZero = true};
    EXPECT_EQ(refusalOf(nonZero, -0.5), std::nullopt);
    EXPECT_EQ(refusalOf(nonZero, 0.0), FieldRefusal::Zero);
    EXPECT_EQ(refusalOf(nonZero, -0.0), FieldRefusal::Zero);
}

TEST(DescriptorSemantics, RefusalsHaveDistinctStableNames)
{
    const std::array refusals{FieldRefusal::UnknownField,
                              FieldRefusal::ReadOnly,
                              FieldRefusal::WrongType,
                              FieldRefusal::NotFinite,
                              FieldRefusal::BelowMinimum,
                              FieldRefusal::AboveMaximum,
                              FieldRefusal::Zero,
                              FieldRefusal::EmptyText,
                              FieldRefusal::InvalidName,
                              FieldRefusal::InvalidUnit,
                              FieldRefusal::NotAscending,
                              FieldRefusal::ElementNode};
    std::set<std::string_view> names;
    for (const auto refusal : refusals)
    {
        const auto name = motrack::model::fieldRefusalName(refusal);
        EXPECT_FALSE(name.empty());
        names.insert(name);
    }
    EXPECT_EQ(names.size(), refusals.size());
    EXPECT_EQ(motrack::model::fieldRefusalName(FieldRefusal::BelowMinimum), "below-minimum");
    EXPECT_EQ(motrack::model::fieldRefusalName(FieldRefusal::ElementNode), "element-node");
}

// The samples: for every field a command edits, values the domain accepts and values it refuses, with the refusal.

struct Sample
{
    // A constructor keeps each row of the table on one line.
    Sample(Family sampleFamily,
           std::string_view sampleField,
           std::optional<std::int32_t> sampleFrame,
           CommandValue sampleValue,
           std::optional<FieldRefusal> sampleRefusal)
        : family(sampleFamily), field(sampleField), frame(sampleFrame), value(std::move(sampleValue)), refusal(sampleRefusal)
    {}

    Family family;
    std::string_view field;
    /// The loaded frame of a frame-keyed field's element.
    std::optional<std::int32_t> frame;
    CommandValue value;
    /// Nothing when the domain accepts the value.
    std::optional<FieldRefusal> refusal;
};

CommandValue mark(double x, double y)
{
    return FrameElement<Mark>{.value = {.x = x, .y = y}};
}

CommandValue sample(double xTail, double yTail, double xComponent, double yComponent)
{
    return FrameElement<VectorSample>{.value = {.xTail = xTail, .yTail = yTail, .xComponent = xComponent, .yComponent = yComponent}};
}

CommandValue key(double xOrigin, double yOrigin, double angle, double xScale, double yScale)
{
    return FrameElement<CoordKey>{.value = {.xOrigin = xOrigin, .yOrigin = yOrigin, .angle = angle, .xScale = xScale, .yScale = yScale}};
}

const std::vector<Sample>& samples()
{
    using enum FieldRefusal;
    constexpr auto NODE = motrack::osp::NodeId{1};
    static const std::vector<Sample> all{
        // Unit labels: the unit codec.
        {Family::Panel, "time_unit", {}, std::string("ms"), {}},
        {Family::Panel, "time_unit", {}, std::string(), EmptyText},
        {Family::Panel, "time_unit", {}, std::string(" s"), InvalidUnit},
        {Family::Panel, "time_unit", {}, std::string("m2"), InvalidUnit},
        {Family::Panel, "time_unit", {}, 1.0, WrongType},
        {Family::Panel, "time_unit", {}, DecodeError::Missing, WrongType},
        {Family::Panel, "length_unit", {}, std::string("cm"), {}},
        {Family::Panel, "length_unit", {}, std::string(), EmptyText},
        {Family::Panel, "length_unit", {}, std::string("c\tm"), InvalidUnit},
        {Family::Panel, "mass_unit", {}, std::string("lb"), {}},
        {Family::Panel, "mass_unit", {}, std::string("kg "), InvalidUnit},
        {Family::Panel, "mass_unit", {}, true, WrongType},
        // Clip frames: Tracker's bounds.
        {Family::Clip, "startframe", {}, std::int32_t{2}, {}},
        {Family::Clip, "startframe", {}, std::int32_t{0}, {}},
        {Family::Clip, "startframe", {}, std::int32_t{-1}, BelowMinimum},
        {Family::Clip, "startframe", {}, 2.0, WrongType},
        {Family::Clip, "stepsize", {}, std::int32_t{2}, {}},
        {Family::Clip, "stepsize", {}, std::int32_t{0}, BelowMinimum},
        {Family::Clip, "stepsize", {}, std::string("2"), WrongType},
        {Family::Clip, "stepcount", {}, std::int32_t{5}, {}},
        {Family::Clip, "stepcount", {}, std::int32_t{0}, BelowMinimum},
        {Family::Clip, "stepcount", {}, std::int32_t{-3}, BelowMinimum},
        {Family::Clip, "stepcount", {}, DecodeError::Malformed, WrongType},
        {Family::Clip, "starttime", {}, 250.0, {}},
        {Family::Clip, "starttime", {}, -100.0, {}},
        {Family::Clip, "starttime", {}, NAN_VALUE, NotFinite},
        {Family::Clip, "starttime", {}, INFINITY_VALUE, NotFinite},
        {Family::Clip, "starttime", {}, std::int32_t{1}, WrongType},
        // The frame duration: positive.
        {Family::ClipControl, "delta_t", {}, 50.0, {}},
        {Family::ClipControl, "delta_t", {}, 0.0, BelowMinimum},
        {Family::ClipControl, "delta_t", {}, -1.0, BelowMinimum},
        {Family::ClipControl, "delta_t", {}, INFINITY_VALUE, NotFinite},
        {Family::ClipControl, "delta_t", {}, std::string("50"), WrongType},
        // Calibration keys: finite, with scales that can be inverted.
        {Family::Coordinates, "framedata", 3, key(1.0, 2.0, 30.0, 2.0, -2.0), {}},
        {Family::Coordinates, "framedata", 0, std::monostate{}, {}},
        {Family::Coordinates, "framedata", 3, key(1.0, 2.0, 30.0, 0.0, 2.0), Zero},
        {Family::Coordinates, "framedata", 3, key(1.0, 2.0, 30.0, 2.0, 0.0), Zero},
        {Family::Coordinates, "framedata", 3, key(NAN_VALUE, 2.0, 30.0, 2.0, 2.0), NotFinite},
        {Family::Coordinates, "framedata", 3, key(1.0, -INFINITY_VALUE, 30.0, 2.0, 2.0), NotFinite},
        {Family::Coordinates, "framedata", 3, key(1.0, 2.0, INFINITY_VALUE, 2.0, 2.0), NotFinite},
        {Family::Coordinates, "framedata", 3, key(1.0, 2.0, 30.0, NAN_VALUE, 2.0), NotFinite},
        {Family::Coordinates, "framedata", 3, FrameElement<CoordKey>{.value = {.xScale = 1.0, .yScale = 1.0}, .node = NODE}, ElementNode},
        {Family::Coordinates, "framedata", 3, mark(1.0, 2.0), WrongType},
        {Family::Coordinates, "framedata", 3, 1.0, WrongType},
        // Mass: at least Tracker's minimum.
        {Family::PointMass, "mass", {}, 3.5, {}},
        {Family::PointMass, "mass", {}, motrack::model::MINIMUM_POINT_MASS, {}},
        {Family::PointMass, "mass", {}, 0.0, BelowMinimum},
        {Family::PointMass, "mass", {}, -2.0, BelowMinimum},
        {Family::PointMass, "mass", {}, 1e-31, BelowMinimum},
        {Family::PointMass, "mass", {}, NAN_VALUE, NotFinite},
        {Family::PointMass, "mass", {}, std::int32_t{3}, WrongType},
        {Family::PointMass, "mass", {}, DecodeError::Missing, WrongType},
        // Names: the name codec.
        {Family::PointMass, "name", {}, std::string("Ball 2"), {}},
        {Family::PointMass, "name", {}, std::string(), EmptyText},
        {Family::PointMass, "name", {}, std::string(" Ball"), InvalidName},
        {Family::PointMass, "name", {}, std::string("null"), InvalidName},
        {Family::PointMass, "name", {}, std::string("a,b"), InvalidName},
        {Family::PointMass, "name", {}, false, WrongType},
        // Marks: finite image positions.
        {Family::PointMass, "framedata", 5, mark(11.5, -3.0), {}},
        {Family::PointMass, "framedata", 0, std::monostate{}, {}},
        {Family::PointMass, "framedata", 5, mark(NAN_VALUE, 2.0), NotFinite},
        {Family::PointMass, "framedata", 5, mark(1.0, INFINITY_VALUE), NotFinite},
        {Family::PointMass, "framedata", 5, FrameElement<Mark>{.value = {.x = 1.0, .y = 2.0}, .node = NODE}, ElementNode},
        {Family::PointMass, "framedata", 5, sample(1.0, 2.0, 3.0, 4.0), WrongType},
        {Family::PointMass, "framedata", 5, std::vector<std::int32_t>{5}, WrongType},
        // Key frames as a whole list: loaded frames at or after 0, strictly ascending.
        {Family::PointMass, "keyFrames", {}, std::vector<std::int32_t>{0, 3, 7}, {}},
        {Family::PointMass, "keyFrames", {}, std::vector<std::int32_t>{}, {}},
        {Family::PointMass, "keyFrames", {}, std::vector<std::int32_t>{-1, 2}, BelowMinimum},
        {Family::PointMass, "keyFrames", {}, std::vector<std::int32_t>{2, 1}, NotAscending},
        {Family::PointMass, "keyFrames", {}, std::vector<std::int32_t>{4, 4}, NotAscending},
        {Family::PointMass, "keyFrames", {}, true, WrongType},
        {Family::PointMass, "keyFrames", {}, std::int32_t{3}, WrongType},
        // One key frame, addressed by its frame: whether the frame is a key frame.
        {Family::PointMass, "keyFrames", 5, true, {}},
        {Family::PointMass, "keyFrames", 0, false, {}},
        {Family::PointMass, "keyFrames", 5, std::vector<std::int32_t>{5}, WrongType},
        {Family::PointMass, "keyFrames", 5, std::int32_t{1}, WrongType},
        {Family::PointMass, "keyFrames", 5, std::monostate{}, WrongType},
        {Family::PointMass, "keyFrames", 5, DecodeError::Missing, WrongType},
        {Family::Vector, "name", {}, std::string("force"), {}},
        {Family::Vector, "name", {}, std::string(), EmptyText},
        {Family::Vector, "name", {}, std::string("a;b"), InvalidName},
        {Family::Vector, "name", {}, 1.0, WrongType},
        // Vector samples: a finite tail, finite components and a finite tip.
        {Family::Vector, "framedata", 4, sample(1.0, 2.0, 3.0, 4.0), {}},
        {Family::Vector, "framedata", 1, std::monostate{}, {}},
        {Family::Vector, "framedata", 4, sample(NAN_VALUE, 2.0, 3.0, 4.0), NotFinite},
        {Family::Vector, "framedata", 4, sample(1.0, 2.0, 3.0, -INFINITY_VALUE), NotFinite},
        {Family::Vector, "framedata", 4, sample(1e308, 0.0, 1e308, 0.0), NotFinite},
        {Family::Vector, "framedata", 4, sample(0.0, -1e308, 0.0, -1e308), NotFinite},
        {Family::Vector, "framedata", 4, FrameElement<VectorSample>{.value = {}, .node = NODE}, ElementNode},
        {Family::Vector, "framedata", 4, mark(1.0, 2.0), WrongType},
        {Family::Vector, "framedata", 4, key(1.0, 2.0, 0.0, 1.0, 1.0), WrongType},
    };
    return all;
}

/// The form a sample addresses: one item of a frame list when it has an element key, otherwise the field's own value
/// (an element of a frame-keyed field included).
ValueForm formOf(const Sample& item)
{
    return item.frame && semanticsOf(item.family, item.field).domain.kind == DomainKind::FrameList ? ValueForm::Element : ValueForm::Whole;
}

TEST(DescriptorSemantics, ValidateFieldGivesEachSampleItsRefusal)
{
    for (const auto& item : samples())
    {
        SCOPED_TRACE(std::string(motrack::model::familyName(item.family)) + "." + std::string(item.field) + " value alternative " +
                     std::to_string(item.value.index()));
        EXPECT_EQ(refusalOf(item.family, item.field, item.value, formOf(item)), item.refusal);
    }
}

TEST(DescriptorSemantics, EveryEditableFieldHasValidAndInvalidSamples)
{
    std::set<FieldKey> valid;
    std::set<FieldKey> invalid;
    for (const auto& item : samples())
    {
        (item.refusal ? invalid : valid).emplace(item.family, item.field);
    }
    std::size_t editable = 0;
    for (const auto family : FAMILIES)
    {
        for (const auto& field : motrack::model::fieldDescriptors(family))
        {
            const FieldKey fieldKey{family, field.id};
            if (!field.commandEdits)
            {
                EXPECT_FALSE(valid.contains(fieldKey) || invalid.contains(fieldKey)) << field.id;
                continue;
            }
            ++editable;
            EXPECT_TRUE(valid.contains(fieldKey)) << motrack::model::familyName(family) << "." << field.id;
            EXPECT_TRUE(invalid.contains(fieldKey)) << motrack::model::familyName(family) << "." << field.id;
        }
    }
    // Three unit labels, four clip fields, the frame duration, calibration keys, mass, name, marks and key frames, name
    // and samples.
    EXPECT_EQ(editable, 15u);
    // Both forms of the key frames have accepted and refused samples.
    for (const auto form : {ValueForm::Whole, ValueForm::Element})
    {
        for (const bool refused : {false, true})
        {
            EXPECT_TRUE(
                std::ranges::any_of(samples(),
                                    [&](const Sample& item)
                                    { return item.field == "keyFrames" && formOf(item) == form && item.refusal.has_value() == refused; }));
        }
    }
}

TEST(DescriptorSemantics, RefusesFieldsNoCommandEditsAndFieldsItDoesNotKnow)
{
    for (const auto family : FAMILIES)
    {
        for (const auto& field : motrack::model::fieldDescriptors(family))
        {
            if (!field.commandEdits)
            {
                EXPECT_EQ(refusalOf(family, field.id, std::string("x")), FieldRefusal::ReadOnly) << field.id;
                EXPECT_EQ(refusalOf(family, field.id, true), FieldRefusal::ReadOnly) << field.id;
            }
        }
    }
    EXPECT_EQ(refusalOf(Family::PointMass, "nope", 1.0), FieldRefusal::UnknownField);
    EXPECT_EQ(refusalOf(Family::Unknown, "name", std::string("x")), FieldRefusal::UnknownField);
    EXPECT_EQ(refusalOf(Family::Vector, "mass", 1.0), FieldRefusal::UnknownField);
    // Only a frame list has items: any other field refuses a value addressed to one, whatever it is.
    EXPECT_EQ(refusalOf(Family::PointMass, "mass", 2.0, ValueForm::Element), FieldRefusal::WrongType);
    EXPECT_EQ(refusalOf(Family::PointMass, "mass", true, ValueForm::Element), FieldRefusal::WrongType);
    EXPECT_EQ(refusalOf(Family::Clip, "frameshift", true, ValueForm::Element), FieldRefusal::ReadOnly);
    // A frame-keyed field has only elements, so the form changes nothing.
    EXPECT_EQ(refusalOf(Family::PointMass, "framedata", mark(1.0, 2.0), ValueForm::Element), std::nullopt);
}

// Agreement with SetField: the command refuses a sample for its domain exactly when validateField does, and reports the
// same refusal.

constexpr std::string_view TRACKER = "org.opensourcephysics.cabrillo.tracker.";
constexpr std::string_view MEDIA = "org.opensourcephysics.media.core.";

std::string number(std::string_view name, std::string_view value, std::string_view type = "double")
{
    return "<property name='" + std::string(name) + "' type='" + std::string(type) + "'>" + std::string(value) + "</property>";
}

std::string text(std::string_view name, std::string_view value)
{
    return "<property name='" + std::string(name) + "' type='string'><![CDATA[" + std::string(value) + "]]></property>";
}

std::string object(std::string_view name, const std::string& className, const std::string& properties)
{
    return "<property name='" + std::string(name) + "' type='object'><object class='" + className + "'>" + properties +
           "</object></property>";
}

std::string frames(const std::string& frameClass, const std::string& elements)
{
    return "<property name='framedata' type='array' class='[L" + frameClass + ";'>" + elements + "</property>";
}

TrackerDocument imported(const std::string& panelProperties)
{
    const auto xml = motrack::test::ospLayout("<object class='" + std::string(TRACKER) + "TrackerPanel'>" + panelProperties + "</object>");
    auto source = motrack::osp::parse(xml);
    if (!source)
    {
        throw std::runtime_error(source.error().message);
    }
    auto document = TrackerDocument::importBaseline(std::move(*source));
    if (!document)
    {
        throw std::runtime_error(document.error().message);
    }
    return std::move(*document);
}

/// A media-free experiment with one object of every family commands edit: unit labels, a clip of ten steps, a clip
/// control, a coordinate system with a key at frame 0, a point mass marked at frames 0 and 1 and a vector with a sample
/// at frame 1.
TrackerDocument experiment()
{
    const auto tracker = std::string(TRACKER);
    const auto media = std::string(MEDIA);
    const auto markClass = tracker + "PointMass$FrameData";
    const auto sampleClass = tracker + "Vector$FrameData";
    const auto keyClass = media + "ImageCoordSystem$FrameData";
    const auto clip = object("videoclip",
                             media + "VideoClip",
                             number("startframe", "0", "int") + number("stepsize", "1", "int") + number("stepcount", "10", "int") +
                                 number("starttime", "0.0"));
    const auto control = object("clipcontrol", media + "StepperClipControl", number("delta_t", "40.0"));
    const auto coords = object("coords",
                               media + "ImageCoordSystem",
                               frames(keyClass,
                                      object("[0]",
                                             keyClass,
                                             number("xorigin", "10.0") + number("yorigin", "20.0") + number("angle", "0.0") +
                                                 number("xscale", "2.0") + number("yscale", "2.0"))));
    const auto mass = "<property name='item'><object class='" + tracker + "PointMass'>" + number("mass", "2.0") + text("name", "A") +
                      frames(markClass,
                             object("[0]", markClass, number("x", "1.0") + number("y", "2.0")) +
                                 object("[1]", markClass, number("x", "3.0") + number("y", "4.0"))) +
                      "</object></property>";
    const auto vector =
        "<property name='item'><object class='" + tracker + "Vector'>" + text("name", "v") +
        frames(sampleClass,
               object("[1]",
                      sampleClass,
                      number("xtail", "1.0") + number("ytail", "2.0") + number("xcomponent", "3.0") + number("ycomponent", "4.0"))) +
        "</object></property>";
    return imported(text("time_unit", "s") + text("length_unit", "m") + text("mass_unit", "g") + clip + control + coords +
                    "<property name='tracks' type='collection' class='java.util.ArrayList'>" + mass + vector + "</property>");
}

/// The experiment of the frame numbering test: a clip saved with `frameshift` 5, `startframe` 8 and `video_framecount`
/// 20, a clip control saved at `frame` 9, coordinate keys saved at indices 0 and 7, a point mass with marks saved at
/// indices 6 and 8 and a vector with a sample saved at index 7.
TrackerDocument shiftedExperiment()
{
    const auto tracker = std::string(TRACKER);
    const auto media = std::string(MEDIA);
    const auto markClass = tracker + "PointMass$FrameData";
    const auto sampleClass = tracker + "Vector$FrameData";
    const auto keyClass = media + "ImageCoordSystem$FrameData";
    const auto coordKey = [&](std::string_view index)
    {
        return object(index,
                      keyClass,
                      number("xorigin", "10.0") + number("yorigin", "20.0") + number("angle", "0.0") + number("xscale", "2.0") +
                          number("yscale", "2.0"));
    };
    const auto savedMark = [&](std::string_view index)
    {
        return object(index, markClass, number("x", "1.0") + number("y", "2.0"));
    };
    const auto clip = object("videoclip",
                             media + "VideoClip",
                             number("video_framecount", "20", "int") + number("startframe", "8", "int") + number("stepsize", "1", "int") +
                                 number("stepcount", "4", "int") + number("starttime", "0.0") + number("frameshift", "5", "int"));
    const auto control = object("clipcontrol", media + "StepperClipControl", number("delta_t", "40.0") + number("frame", "9", "int"));
    const auto coords = object("coords", media + "ImageCoordSystem", frames(keyClass, coordKey("[0]") + coordKey("[7]")));
    const auto mass = "<property name='item'><object class='" + tracker + "PointMass'>" + number("mass", "2.0") + text("name", "A") +
                      frames(markClass, savedMark("[6]") + savedMark("[8]")) + "</object></property>";
    const auto vector =
        "<property name='item'><object class='" + tracker + "Vector'>" + text("name", "v") +
        frames(sampleClass,
               object("[7]",
                      sampleClass,
                      number("xtail", "1.0") + number("ytail", "2.0") + number("xcomponent", "3.0") + number("ycomponent", "4.0"))) +
        "</object></property>";
    return imported(clip + control + coords + "<property name='tracks' type='collection' class='java.util.ArrayList'>" + mass + vector +
                    "</property>");
}

template <typename State> const State& stateOf(const TrackerDocument& document, Family family)
{
    for (const auto& slot : document.objects())
    {
        if (slot.family() == family)
        {
            return std::get<State>(*slot.value);
        }
    }
    throw std::runtime_error("The document has no object of the family.");
}

std::vector<std::int32_t> framesOf(const auto& series)
{
    std::vector<std::int32_t> result;
    result.reserve(series.size());
    series.forEach([&](std::int32_t frame, const auto& /*element*/) { result.push_back(frame); });
    return result;
}

// Expected values are Tracker's, computed by hand from its loaders: VideoClip.Loader subtracts `frameshift` from the
// saved start frame and frame count, ClipControl.Loader from the saved frame, and `adjustFrameData` moves track frames
// down by it, while coordinate keys stay where they are saved.
TEST(DescriptorSemantics, SavedFrameNumbersAreNotLoadedFramesWhenTheClipIsShifted)
{
    using motrack::model::ClipControlState;
    using motrack::model::ClipState;
    using motrack::model::loadedFrameNumber;
    const auto document = shiftedExperiment();
    const auto& clip = stateOf<ClipState>(document, Family::Clip);
    const auto& control = stateOf<ClipControlState>(document, Family::ClipControl);

    // The typed fields hold the saved numbers, and their semantics say so.
    const auto savedStart = clip.startFrame.value_or(-1);
    const auto savedCount = clip.frameCount.value_or(-1);
    const auto savedFrame = control.frame.value_or(-1);
    EXPECT_EQ(savedStart, 8);
    EXPECT_EQ(savedCount, 20);
    EXPECT_EQ(clip.frameShift.value_or(-1), 5);
    EXPECT_EQ(savedFrame, 9);
    EXPECT_EQ(semanticsOf(Family::Clip, "startframe").quantity.kind, QuantityKind::SavedFrame);
    EXPECT_EQ(semanticsOf(Family::ClipControl, "frame").quantity.kind, QuantityKind::SavedFrame);
    EXPECT_EQ(semanticsOf(Family::Clip, "video_framecount").quantity.kind, QuantityKind::SavedFrameCount);

    // Tracker's clip starts at frame 3, has 15 frames and stands at frame 4: the named conversion gives those numbers,
    // and the document's own timeline agrees on the start.
    EXPECT_EQ(loadedFrameNumber(savedStart, clip.frameShift), 3);
    EXPECT_EQ(loadedFrameNumber(savedCount, clip.frameShift), 15);
    EXPECT_EQ(loadedFrameNumber(savedFrame, clip.frameShift), 4);
    EXPECT_EQ(motrack::model::loadedStartFrame(clip), 3);
    EXPECT_EQ(motrack::model::clipTimeline(document).firstFrame, 3);

    // Element keys are loaded frames. The marks saved at 6 and 8 load at 1 and 3 and the vector sample saved at 7 at 2,
    // so the clip's loaded start, 3, is the frame of the second mark; the saved start, 8, is the frame of nothing here.
    const auto marks = framesOf(stateOf<motrack::model::PointMassState>(document, Family::PointMass).marks);
    EXPECT_EQ(marks, (std::vector<std::int32_t>{1, 3}));
    EXPECT_EQ(framesOf(stateOf<motrack::model::VectorState>(document, Family::Vector).samples), (std::vector<std::int32_t>{2}));
    EXPECT_EQ(keysOf(semanticsOf(Family::PointMass, "framedata")).savedIndex, SavedKeyIndex::ShiftedByTrackFrameShift);
    ASSERT_FALSE(marks.empty());
    EXPECT_EQ(marks.back(), loadedFrameNumber(savedStart, clip.frameShift));
    EXPECT_NE(marks.back(), savedStart);
    // Coordinate keys never shift: saved at 0 and 7, loaded at 0 and 7.
    EXPECT_EQ(framesOf(stateOf<motrack::model::CoordinatesState>(document, Family::Coordinates).keys), (std::vector<std::int32_t>{0, 7}));
    EXPECT_EQ(keysOf(semanticsOf(Family::Coordinates, "framedata")).savedIndex, SavedKeyIndex::LoadedFrame);
}

TEST(DescriptorSemantics, LoadedFrameNumbersFollowJavasFrameShiftRules)
{
    using motrack::model::loadedFrameNumber;
    using Shift = motrack::model::Read<std::int32_t>;
    constexpr auto LOWEST = std::numeric_limits<std::int32_t>::lowest();
    EXPECT_EQ(loadedFrameNumber(8, Shift(5)), 3);
    EXPECT_EQ(loadedFrameNumber(8, Shift(-2)), 10);
    EXPECT_EQ(loadedFrameNumber(2, Shift(5)), -3); // Only the clip's start is kept at or after frame 0.
    // No shift: none saved, an unreadable one, or Java's Integer.MIN_VALUE, which the loader ignores.
    EXPECT_EQ(loadedFrameNumber(8, motrack::model::missing<std::int32_t>()), 8);
    EXPECT_EQ(loadedFrameNumber(8, Shift(motrack::osp::makeUnexpected(DecodeError::Malformed))), 8);
    EXPECT_EQ(loadedFrameNumber(8, Shift(LOWEST)), 8);
    // Java's int subtraction wraps.
    EXPECT_EQ(loadedFrameNumber(LOWEST, Shift(1)), std::numeric_limits<std::int32_t>::max());
}

/// Sends every sample of the object's family to the object as a new `SetField` with a current `before`, and requires
/// the command's verdict on the domain to be `validateField`'s. Returns the fields whose accepted samples committed.
using CommittedForm = std::pair<FieldKey, ValueForm>;

std::set<CommittedForm> expectAgreement(const TrackerDocument& document, const ObjectSlot& target)
{
    std::set<CommittedForm> committed;
    const auto family = target.family();
    for (const auto& item : samples())
    {
        if (item.family != family)
        {
            continue;
        }
        SCOPED_TRACE(std::string(motrack::model::familyName(family)) + "." + std::string(item.field) + " value alternative " +
                     std::to_string(item.value.index()));
        const auto form = formOf(item);
        // An item of a frame list is present or absent: the command is asked to change it, so `before` is the opposite
        // of the sample (and `false` for a sample that is no boolean). Where the frame's state is the other one, the
        // command is stale, which is no verdict on the domain.
        const auto* present = std::get_if<bool>(&item.value);
        const auto before = form == ValueForm::Element
                                ? CommandValue(present != nullptr && !*present)
                                : motrack::model::fieldValue(*target.value, item.field, item.frame).value_or(CommandValue{});
        const auto prepared = motrack::model::prepare(
            document,
            SetField{.object = target.id, .field = std::string(item.field), .frame = item.frame, .before = before, .after = item.value});
        const auto refusal = refusalOf(family, item.field, item.value, form);
        if (refusal)
        {
            // Refused by the domain: the command refuses it as an invalid value, for the same reason.
            EXPECT_FALSE(prepared.has_value());
            if (!prepared)
            {
                EXPECT_EQ(prepared.error().code, CommandErrorCode::InvalidValue) << prepared.error().message;
                EXPECT_EQ(prepared.error().refusal, refusal);
            }
        }
        else if (prepared)
        {
            committed.emplace(FieldKey{family, item.field}, form);
        }
        else
        {
            // Accepted by the domain: only another check may refuse it (a value that changes nothing, the clip's
            // invariants), and it names no domain refusal.
            EXPECT_NE(prepared.error().code, CommandErrorCode::InvalidValue) << prepared.error().message;
            EXPECT_EQ(prepared.error().refusal, std::nullopt);
        }
    }
    return committed;
}

TEST(DescriptorSemantics, ValidateFieldAgreesWithSetFieldOnEverySample)
{
    const auto document = experiment();
    std::set<CommittedForm> committed;
    std::set<Family> families;
    for (const auto& target : document.objects())
    {
        committed.merge(expectAgreement(document, target));
        families.insert(target.family());
    }
    EXPECT_EQ(families,
              (std::set{Family::Panel, Family::Clip, Family::ClipControl, Family::Coordinates, Family::PointMass, Family::Vector}));
    // The comparison is not vacuous: every editable field has an accepted sample that the command commits.
    for (const auto family : FAMILIES)
    {
        for (const auto& field : motrack::model::fieldDescriptors(family))
        {
            if (field.commandEdits)
            {
                EXPECT_TRUE(committed.contains({FieldKey{family, field.id}, ValueForm::Whole}))
                    << motrack::model::familyName(family) << "." << field.id;
            }
        }
    }
    // The point mass's marks at frames 0 and 1 are its key frames: frame 5 is added and frame 0 removed.
    EXPECT_TRUE(committed.contains({FieldKey{Family::PointMass, "keyFrames"}, ValueForm::Element}));
}

// The one value a command accepts although the domain refuses it, because only the document can tell: a point mass's
// key frames returning to the unsaved or unreadable reading of its own baseline (B1's key rule, `setMark`).
TEST(DescriptorSemantics, ACommandAcceptsTheBaselinesKeyFrameReadingThatTheDomainRefuses)
{
    const motrack::model::ObjectId mass{1};
    const CommandValue unsaved = DecodeError::Missing;
    const CommandValue list = std::vector<std::int32_t>{0};
    EXPECT_EQ(refusalOf(Family::PointMass, "keyFrames", unsaved), FieldRefusal::WrongType);

    // The experiment's point mass saves no key frames. Give it a list, then return to the baseline's reading.
    const auto edited =
        motrack::model::prepare(experiment(), SetField{.object = mass, .field = "keyFrames", .before = unsaved, .after = list});
    ASSERT_TRUE(edited.has_value());
    const auto& document = edited->document;
    EXPECT_TRUE(
        motrack::model::prepare(document, SetField{.object = mass, .field = "keyFrames", .before = list, .after = unsaved}).has_value());
    // Any other unreadable value is refused, as the domain says.
    const auto other =
        motrack::model::prepare(document, SetField{.object = mass, .field = "keyFrames", .before = list, .after = DecodeError::Malformed});
    ASSERT_FALSE(other.has_value());
    EXPECT_EQ(other.error().code, CommandErrorCode::InvalidValue);
    EXPECT_EQ(other.error().refusal, FieldRefusal::WrongType);
}

TEST(DescriptorSemantics, ValidateFieldAgreesWithSetFieldOnEveryTypedObjectOfTheCorpus)
{
    std::size_t documents = 0;
    std::map<Family, std::size_t> targets;
    for (const auto& corpus : motrack::test::corpusDocuments())
    {
        auto source = motrack::osp::parse(corpus.bytes);
        if (!source)
        {
            continue; // Not an OSP document the reader takes (a synthetic reader fixture).
        }
        const auto document = TrackerDocument::importBaseline(std::move(*source));
        if (!document)
        {
            continue; // B1's import policy refuses the file.
        }
        ++documents;
        for (const auto& target : document->objects())
        {
            if (target.state != ObjectState::Live || target.family() == Family::Unknown)
            {
                continue;
            }
            SCOPED_TRACE(corpus.label + " #" + std::to_string(target.id.value));
            expectAgreement(*document, target);
            ++targets[target.family()];
        }
    }
    EXPECT_GE(documents, 20u);
    for (const auto family : {Family::Panel, Family::Clip, Family::ClipControl, Family::Coordinates, Family::PointMass, Family::Vector})
    {
        EXPECT_GE(targets[family], 5u) << motrack::model::familyName(family);
    }
}

TEST(DescriptorSemantics, SetFieldRefusesReadOnlyAndUnknownFieldsBeforeTheirValues)
{
    const auto document = experiment();
    for (const auto& target : document.objects())
    {
        for (const auto& field : motrack::model::fieldDescriptors(target.family()))
        {
            if (field.commandEdits)
            {
                continue;
            }
            const auto before = motrack::model::fieldValue(*target.value, field.id).value_or(CommandValue{});
            const auto prepared = motrack::model::prepare(
                document, SetField{.object = target.id, .field = std::string(field.id), .before = before, .after = std::string("x")});
            ASSERT_FALSE(prepared.has_value()) << field.id;
            EXPECT_EQ(prepared.error().code, CommandErrorCode::UnknownField);
            EXPECT_EQ(prepared.error().refusal, std::nullopt);
        }
    }
}

TEST(DescriptorSemantics, RefusedInsertionsAndBatchMembersCarryTheFieldRefusal)
{
    const auto document = experiment();
    using motrack::model::prepare;

    // A created track with a name the codec refuses.
    const auto unnamed = prepare(document, newTrack(document, Family::Vector, ""));
    ASSERT_FALSE(unnamed.has_value());
    EXPECT_EQ(unnamed.error().code, CommandErrorCode::InvalidValue);
    EXPECT_EQ(unnamed.error().refusal, FieldRefusal::EmptyText);
    const auto padded = prepare(document, newTrack(document, Family::PointMass, "B "));
    ASSERT_FALSE(padded.has_value());
    EXPECT_EQ(padded.error().refusal, FieldRefusal::InvalidName);

    // A created point mass below the minimum mass.
    auto light = newTrack(document, Family::PointMass, "B");
    light.object.value =
        std::make_shared<const motrack::model::TypedValue>(motrack::model::PointMassState{.name = std::string("B"), .mass = 0.0});
    const auto refused = prepare(document, light);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code, CommandErrorCode::InvalidValue);
    EXPECT_EQ(refused.error().refusal, FieldRefusal::BelowMinimum);

    // A batch is refused with the refusal of the member that fails, checked against the state its predecessors leave.
    const motrack::model::ObjectId mass{1};
    const Batch batch{.commands = {SetField{.object = mass, .field = "mass", .before = 2.0, .after = 3.0},
                                   SetField{.object = mass, .field = "mass", .before = 3.0, .after = NAN_VALUE}}};
    const auto member = prepare(document, batch);
    ASSERT_FALSE(member.has_value());
    EXPECT_EQ(member.error().code, CommandErrorCode::InvalidValue);
    EXPECT_EQ(member.error().refusal, FieldRefusal::NotFinite);
}

TEST(DescriptorSemantics, RefusedInsertionsCarryTheRefusalOfElementsAndReadOnlyFields)
{
    using motrack::model::PointMassState;
    using motrack::model::prepare;
    const auto document = experiment();
    const auto refusedWith = [&](const std::function<void(PointMassState&)>& change)
    {
        auto insert = newTrack(document, Family::PointMass, "B");
        PointMassState state{.name = std::string("B"), .mass = 1.0};
        change(state);
        insert.object.value = std::make_shared<const motrack::model::TypedValue>(std::move(state));
        const auto prepared = prepare(document, insert);
        EXPECT_FALSE(prepared.has_value());
        EXPECT_EQ(prepared ? CommandErrorCode::UnknownObject : prepared.error().code, CommandErrorCode::InvalidValue);
        return prepared ? std::nullopt : prepared.error().refusal;
    };
    // A created point mass with a mark that is not finite, or that names a node of its own.
    EXPECT_EQ(refusedWith([](PointMassState& state) { state.marks.set(2, {.value = {.x = NAN_VALUE, .y = 1.0}}); }),
              FieldRefusal::NotFinite);
    EXPECT_EQ(refusedWith(
                  [](PointMassState& state)
                  {
                      state.marks.set(1, {.value = {.x = 1.0, .y = 1.0}});
                      state.marks.set(2, {.value = {.x = 1.0, .y = 1.0}, .node = motrack::osp::NodeId{1}});
                  }),
              FieldRefusal::ElementNode);
    // A mark at a negative frame is refused for its key, which no field refusal describes.
    EXPECT_EQ(refusedWith([](PointMassState& state) { state.marks.set(-1, {.value = {.x = 1.0, .y = 1.0}}); }), std::nullopt);

    // A created clip control that saves a value for a field no command edits.
    const auto bare =
        imported("<property name='tracks' type='collection' class='java.util.ArrayList'><property name='item'><object class='" +
                 std::string(TRACKER) + "PointMass'>" + text("name", "A") + "</object></property></property>");
    ASSERT_EQ(bare.singleton(motrack::model::Role::ClipControl), nullptr);
    const auto control = motrack::model::createSingleton(
        bare, motrack::model::Role::ClipControl, motrack::model::ClipControlState{.rate = 2.0, .deltaT = 40.0});
    ASSERT_TRUE(control.has_value());
    const auto saved = prepare(bare, control ? *control : motrack::model::Insert{});
    ASSERT_FALSE(saved.has_value());
    EXPECT_EQ(saved.error().code, CommandErrorCode::InvalidValue);
    EXPECT_EQ(saved.error().refusal, FieldRefusal::ReadOnly);

    // Refusals for another reason name no field refusal.
    const motrack::model::ObjectId mass{1};
    const auto stale = prepare(document, SetField{.object = mass, .field = "mass", .before = 7.0, .after = 3.0});
    ASSERT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error().code, CommandErrorCode::StaleValue);
    EXPECT_EQ(stale.error().refusal, std::nullopt);
    const auto unchanged = prepare(document, SetField{.object = mass, .field = "mass", .before = 2.0, .after = 2.0});
    ASSERT_FALSE(unchanged.has_value());
    EXPECT_EQ(unchanged.error().code, CommandErrorCode::NoChange);
    EXPECT_EQ(unchanged.error().refusal, std::nullopt);
}

} // namespace
