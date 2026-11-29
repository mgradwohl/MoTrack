#include "model/descriptors.hpp"

#include "model/codecs.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <functional>
#include <map>
#include <ranges>
#include <string>
#include <utility>

namespace motrack::model
{
namespace
{

using osp::PropertyType;
using enum Facet;

constexpr std::size_t MAX_NAME_UNITS = 4096;
constexpr std::string_view TRACKER_PACKAGE = "org.opensourcephysics.cabrillo.tracker.";

// Saver order of each family's typed fields (TrackerPanel, VideoClip, ImageVideo, ClipControl, ImageCoordSystem,
// PointMass and Vector loaders of Tracker 6.3.5), with the untyped properties between them omitted.
constexpr std::array PANEL_FIELDS{
    FieldDescriptor{.id = "semantic_version", .property = "semantic_version", .type = PropertyType::String},
    FieldDescriptor{.id = "description", .property = "description", .type = PropertyType::String},
    FieldDescriptor{.id = "time_unit", .property = "time_unit", .type = PropertyType::String, .commandEdits = true, .loaderDefault = "s"},
    FieldDescriptor{
        .id = "length_unit", .property = "length_unit", .type = PropertyType::String, .commandEdits = true, .loaderDefault = "m"},
    FieldDescriptor{.id = "mass_unit", .property = "mass_unit", .type = PropertyType::String, .commandEdits = true, .loaderDefault = "kg"},
    FieldDescriptor{.id = "referenceframe", .property = "referenceframe", .type = PropertyType::String},
    FieldDescriptor{.id = "selectedtrack", .property = "selectedtrack", .type = PropertyType::String},
};
constexpr std::array CLIP_FIELDS{
    FieldDescriptor{.id = "video_framecount", .property = "video_framecount", .type = PropertyType::Int},
    FieldDescriptor{.id = "startframe",
                    .property = "startframe",
                    .type = PropertyType::Int,
                    .commandEdits = true,
                    .facet = Definition,
                    .loaderDefault = "0"},
    FieldDescriptor{.id = "stepsize",
                    .property = "stepsize",
                    .type = PropertyType::Int,
                    .commandEdits = true,
                    .facet = Definition,
                    .loaderDefault = "1"},
    FieldDescriptor{.id = "stepcount", .property = "stepcount", .type = PropertyType::Int, .commandEdits = true, .facet = Definition},
    FieldDescriptor{.id = "starttime",
                    .property = "starttime",
                    .type = PropertyType::Double,
                    .commandEdits = true,
                    .facet = Definition,
                    .loaderDefault = "0.0"},
    FieldDescriptor{.id = "frameshift", .property = "frameshift", .type = PropertyType::Int, .loaderDefault = "0"},
};
constexpr std::array VIDEO_FIELDS{
    FieldDescriptor{.id = "paths", .property = "paths", .type = PropertyType::Array},
    FieldDescriptor{.id = "path", .property = "path", .type = PropertyType::String},
    FieldDescriptor{.id = "delta_t", .property = "delta_t", .type = PropertyType::Double},
};
constexpr std::array CLIP_CONTROL_FIELDS{
    FieldDescriptor{.id = "rate", .property = "rate", .type = PropertyType::Double},
    FieldDescriptor{.id = "delta_t", .property = "delta_t", .type = PropertyType::Double, .commandEdits = true, .facet = Definition},
    FieldDescriptor{.id = "frame", .property = "frame", .type = PropertyType::Int},
    FieldDescriptor{.id = "looping", .property = "looping", .type = PropertyType::Boolean},
};
constexpr std::array COORDINATES_FIELDS{
    FieldDescriptor{.id = "fixedorigin", .property = "fixedorigin", .type = PropertyType::Boolean, .loaderDefault = "false"},
    FieldDescriptor{.id = "fixedangle", .property = "fixedangle", .type = PropertyType::Boolean, .loaderDefault = "false"},
    FieldDescriptor{.id = "fixedscale", .property = "fixedscale", .type = PropertyType::Boolean, .loaderDefault = "false"},
    FieldDescriptor{.id = "locked", .property = "locked", .type = PropertyType::Boolean, .loaderDefault = "false"},
    FieldDescriptor{.id = "framedata",
                    .property = "framedata",
                    .type = PropertyType::Array,
                    .kind = FieldKind::FrameKeyed,
                    .commandEdits = true,
                    .facet = Geometry},
};
constexpr std::array POINT_MASS_FIELDS{
    FieldDescriptor{
        .id = "mass", .property = "mass", .type = PropertyType::Double, .commandEdits = true, .facet = Definition, .loaderDefault = "1.0"},
    FieldDescriptor{.id = "name", .property = "name", .type = PropertyType::String, .commandEdits = true, .label = true},
    FieldDescriptor{.id = "framedata",
                    .property = "framedata",
                    .type = PropertyType::Array,
                    .kind = FieldKind::FrameKeyed,
                    .commandEdits = true,
                    .facet = Geometry},
    // Mark commands keep the key frames with the marks they change.
    FieldDescriptor{.id = "keyFrames", .property = "keyFrames", .type = PropertyType::Array, .commandEdits = true, .facet = Geometry},
};
constexpr std::array VECTOR_FIELDS{
    FieldDescriptor{.id = "name", .property = "name", .type = PropertyType::String, .commandEdits = true, .label = true},
    FieldDescriptor{.id = "framedata",
                    .property = "framedata",
                    .type = PropertyType::Array,
                    .kind = FieldKind::FrameKeyed,
                    .commandEdits = true,
                    .facet = Geometry},
};

template <typename T> FieldValue fromRead(const Read<T>& value)
{
    if (!value)
    {
        return value.error();
    }
    return FieldValue(*value);
}

/// UTF-16 code units of UTF-8 text, as Java's String.length() counts them.
std::size_t utf16Units(std::string_view text)
{
    std::size_t units = 0;
    for (const auto byte : text)
    {
        const auto value = static_cast<unsigned char>(byte);
        if ((value & 0xC0U) != 0x80U)
        {
            units += value >= 0xF0U ? 2 : 1;
        }
    }
    return units;
}

/// The only property of this name among an object's children; nothing when absent, and `duplicate` when repeated.
struct NamedProperty
{
    std::optional<osp::NodeId> node;
    bool duplicate = false;
};

NamedProperty namedProperty(const osp::Source& source, osp::NodeId owner, std::string_view name)
{
    NamedProperty result;
    for (const auto child : source.node(owner).children)
    {
        const auto& node = source.node(child);
        if (node.kind == osp::NodeKind::Property && node.name == name)
        {
            if (result.node)
            {
                result.duplicate = true;
            }
            else
            {
                result.node = child;
            }
        }
    }
    return result;
}

/// A string property's value of at most 4096 UTF-16 units, as the source reference index reads names.
std::optional<std::string> boundedString(const osp::Source& source, osp::NodeId property)
{
    if (source.node(property).type != PropertyType::String)
    {
        return std::nullopt;
    }
    auto text = osp::PropertyView(source, property).stringValue();
    if (!text || utf16Units(*text) > MAX_NAME_UNITS)
    {
        return std::nullopt;
    }
    return std::move(*text);
}

/// The canonical decimal index of an "[n]" element name.
std::optional<std::uint32_t> elementIndex(const std::optional<std::string>& label, std::uint32_t bound)
{
    if (!label || label->size() <= 2 || label->front() != '[' || label->back() != ']')
    {
        return std::nullopt;
    }
    const auto* begin = label->c_str() + 1;
    const auto* end = label->c_str() + label->size() - 1;
    std::uint32_t value = 0;
    const auto [last, error] = std::from_chars(begin, end, value);
    if (error != std::errc{} || last != end || std::to_string(value) != std::string_view(begin, end) || value >= bound)
    {
        return std::nullopt;
    }
    return value;
}

SavedReferences malformedReferences()
{
    return {.names = {}, .malformed = true};
}

std::optional<SavedReferences> readArray(const osp::Source& source, osp::NodeId property, const ReferenceDescriptor& field)
{
    const auto& node = source.node(property);
    if (node.type != PropertyType::Array || node.className != "[Ljava.lang.String;")
    {
        return malformedReferences();
    }
    std::map<std::uint32_t, osp::NodeId> elements;
    for (const auto child : node.children)
    {
        const auto index = elementIndex(source.node(child).name, field.maxSlots);
        if (!index || !elements.emplace(*index, child).second)
        {
            return malformedReferences();
        }
    }
    if (field.contiguous && !elements.empty() && (elements.begin()->first != 0 || elements.rbegin()->first != elements.size() - 1))
    {
        return malformedReferences();
    }
    SavedReferences result;
    result.names.resize(elements.empty() ? 0 : elements.rbegin()->first + 1);
    for (const auto& [index, element] : elements)
    {
        const auto& item = source.node(element);
        if (!field.contiguous && item.type == PropertyType::Object && item.children.empty())
        {
            continue; // A typed null element is an explicitly empty slot.
        }
        auto name = boundedString(source, element);
        if (!name)
        {
            return malformedReferences();
        }
        result.names[index] = std::move(name);
    }
    return result;
}

std::optional<SavedReferences> readCollection(const osp::Source& source, const NamedProperty& property)
{
    // CenterOfMass and VectorSum always save their member list; an absent or repeated one is not read as Tracker does.
    if (!property.node || property.duplicate)
    {
        return malformedReferences();
    }
    const auto& node = source.node(*property.node);
    if (node.type != PropertyType::Collection || node.className != "java.util.ArrayList")
    {
        return malformedReferences();
    }
    SavedReferences result;
    for (const auto item : node.children)
    {
        auto name = boundedString(source, item);
        if (!name)
        {
            return malformedReferences();
        }
        result.names.push_back(std::move(name));
    }
    return result;
}

std::vector<std::string> classes(std::initializer_list<std::string_view> names)
{
    std::vector<std::string> result;
    for (const auto name : names)
    {
        result.push_back(std::string(TRACKER_PACKAGE) + std::string(name));
    }
    return result;
}

} // namespace

std::span<const FieldDescriptor> fieldDescriptors(Family family) noexcept
{
    switch (family)
    {
    case Family::Panel:
        return PANEL_FIELDS;
    case Family::Clip:
        return CLIP_FIELDS;
    case Family::Video:
        return VIDEO_FIELDS;
    case Family::ClipControl:
        return CLIP_CONTROL_FIELDS;
    case Family::Coordinates:
        return COORDINATES_FIELDS;
    case Family::PointMass:
        return POINT_MASS_FIELDS;
    case Family::Vector:
        return VECTOR_FIELDS;
    case Family::Unknown:
        break;
    }
    return {};
}

const FieldDescriptor* findField(Family family, std::string_view id) noexcept
{
    const auto fields = fieldDescriptors(family);
    const auto found = std::ranges::find(fields, id, &FieldDescriptor::id);
    return found == fields.end() ? nullptr : &*found;
}

FieldValue scalarValue(const TypedValue& value, const FieldDescriptor& field)
{
    const auto id = field.id;
    if (field.kind == FieldKind::FrameKeyed)
    {
        return std::monostate{};
    }
    return std::visit(
        [id](const auto& state) -> FieldValue
        {
            using State = std::decay_t<decltype(state)>;
            if constexpr (std::is_same_v<State, PanelState>)
            {
                const std::array<std::pair<std::string_view, const Read<std::string>*>, 7> fields{
                    {{"semantic_version", &state.semanticVersion},
                     {"description", &state.description},
                     {"time_unit", &state.timeUnit},
                     {"length_unit", &state.lengthUnit},
                     {"mass_unit", &state.massUnit},
                     {"referenceframe", &state.referenceFrame},
                     {"selectedtrack", &state.selectedTrack}}};
                const auto found = std::ranges::find(fields, id, &std::pair<std::string_view, const Read<std::string>*>::first);
                return found == fields.end() ? FieldValue{} : fromRead(*found->second);
            }
            else if constexpr (std::is_same_v<State, ClipState>)
            {
                if (id == "starttime")
                {
                    return fromRead(state.startTime);
                }
                const std::array<std::pair<std::string_view, const Read<std::int32_t>*>, 5> fields{{{"video_framecount", &state.frameCount},
                                                                                                    {"startframe", &state.startFrame},
                                                                                                    {"stepsize", &state.stepSize},
                                                                                                    {"stepcount", &state.stepCount},
                                                                                                    {"frameshift", &state.frameShift}}};
                const auto found = std::ranges::find(fields, id, &std::pair<std::string_view, const Read<std::int32_t>*>::first);
                return found == fields.end() ? FieldValue{} : fromRead(*found->second);
            }
            else if constexpr (std::is_same_v<State, VideoState>)
            {
                if (id == "paths")
                {
                    return state.paths ? FieldValue(*state.paths) : FieldValue(osp::DecodeError::Missing);
                }
                return id == "path" ? fromRead(state.path) : id == "delta_t" ? fromRead(state.deltaT) : FieldValue{};
            }
            else if constexpr (std::is_same_v<State, ClipControlState>)
            {
                if (id == "frame")
                {
                    return fromRead(state.frame);
                }
                if (id == "looping")
                {
                    return fromRead(state.looping);
                }
                return id == "rate" ? fromRead(state.rate) : id == "delta_t" ? fromRead(state.deltaT) : FieldValue{};
            }
            else if constexpr (std::is_same_v<State, CoordinatesState>)
            {
                const std::array<std::pair<std::string_view, const Read<bool>*>, 4> fields{{{"fixedorigin", &state.fixedOrigin},
                                                                                            {"fixedangle", &state.fixedAngle},
                                                                                            {"fixedscale", &state.fixedScale},
                                                                                            {"locked", &state.locked}}};
                const auto found = std::ranges::find(fields, id, &std::pair<std::string_view, const Read<bool>*>::first);
                return found == fields.end() ? FieldValue{} : fromRead(*found->second);
            }
            else if constexpr (std::is_same_v<State, PointMassState>)
            {
                if (id == "keyFrames")
                {
                    return fromRead(state.keyFrames);
                }
                return id == "mass" ? fromRead(state.mass) : id == "name" ? fromRead(state.name) : FieldValue{};
            }
            else if constexpr (std::is_same_v<State, VectorState>)
            {
                return id == "name" ? fromRead(state.name) : FieldValue{};
            }
            else
            {
                return FieldValue{};
            }
        },
        value);
}

std::span<const ReferenceDescriptor> referenceDescriptors()
{
    static const std::array<std::string_view, 1> centerOwners{"org.opensourcephysics.cabrillo.tracker.CenterOfMass"};
    static const std::array<std::string_view, 1> sumOwners{"org.opensourcephysics.cabrillo.tracker.VectorSum"};
    static const std::array<std::string_view, 3> toolOwners{"org.opensourcephysics.cabrillo.tracker.TapeMeasure",
                                                            "org.opensourcephysics.cabrillo.tracker.Protractor",
                                                            "org.opensourcephysics.cabrillo.tracker.CircleFitter"};
    static const std::array<std::string_view, 1> circleOwners{"org.opensourcephysics.cabrillo.tracker.CircleFitter"};
    static const std::array<std::string_view, 3> modelOwners{"org.opensourcephysics.cabrillo.tracker.DynamicParticle",
                                                             "org.opensourcephysics.cabrillo.tracker.DynamicParticlePolar",
                                                             "org.opensourcephysics.cabrillo.tracker.DynamicSystem"};
    static const std::array<std::string_view, 1> systemOwners{"org.opensourcephysics.cabrillo.tracker.DynamicSystem"};
    static const std::array<std::string_view, 1> panelOwners{tracker::TRACKER_PANEL_CLASS};
    // The source reference index's type rules (src/tracker_references.cpp; tests/model/name_binding_test.cpp).
    static const std::array<ReferenceDescriptor, 7> descriptors{
        ReferenceDescriptor{.id = "center-of-mass.masses",
                            .ownerClasses = centerOwners,
                            .property = "masses",
                            .shape = SlotShape::Collection,
                            .kind = DependencyKind::MemberOf,
                            .filter = {.eligibleClasses = classes({"PointMass"}), .excludedClasses = classes({"Vector"})}},
        ReferenceDescriptor{.id = "vector-sum.vectors",
                            .ownerClasses = sumOwners,
                            .property = "vectors",
                            .shape = SlotShape::Collection,
                            .kind = DependencyKind::MemberOf,
                            .filter = {.eligibleClasses = classes({"Vector"}), .excludedClasses = classes({"PointMass"})}},
        ReferenceDescriptor{.id = "tool.attachments",
                            .ownerClasses = toolOwners,
                            .property = "attachments",
                            .shape = SlotShape::StringArray,
                            .kind = DependencyKind::AttachedTo,
                            .onMissing = MissingTarget::FallsBack},
        // The circle fitter's step attachment shares AttachedTo with its point attachments, in a separate slot range.
        ReferenceDescriptor{.id = "circle-fitter.step_attachment",
                            .ownerClasses = circleOwners,
                            .property = "step_attachment",
                            .kind = DependencyKind::AttachedTo,
                            .onMissing = MissingTarget::FallsBack,
                            .slotBase = 0x8000'0000U},
        ReferenceDescriptor{.id = "model.booster",
                            .ownerClasses = modelOwners,
                            .property = "booster",
                            .kind = DependencyKind::BoosterOf,
                            .targetFacet = Data,
                            .onMissing = MissingTarget::FallsBack,
                            .filter = {.eligibleClasses = classes({"PointMass"}), .excludedClasses = classes({"Vector"})}},
        ReferenceDescriptor{.id = "dynamic-system.particles",
                            .ownerClasses = systemOwners,
                            .property = "particles",
                            .shape = SlotShape::StringArray,
                            .maxSlots = 2,
                            .contiguous = true,
                            .kind = DependencyKind::MemberOf,
                            .targetFacet = Definition,
                            .filter = {.eligibleClasses = classes({"DynamicParticle", "DynamicParticlePolar"}),
                                       .excludedClasses = classes({"PointMass", "Vector"})}},
        // A missing origin silently gives Tracker's default frame.
        ReferenceDescriptor{.id = "panel.referenceframe",
                            .ownerClasses = panelOwners,
                            .property = "referenceframe",
                            .kind = DependencyKind::FrameOf,
                            .onMissing = MissingTarget::FallsBack},
    };
    return descriptors;
}

std::optional<SavedReferences> readReferences(const osp::Source& source, osp::NodeId owner, const ReferenceDescriptor& field)
{
    const auto property = namedProperty(source, owner, field.property);
    if (field.shape == SlotShape::Collection)
    {
        return readCollection(source, property);
    }
    if (!property.node)
    {
        return std::nullopt;
    }
    if (property.duplicate)
    {
        return malformedReferences();
    }
    if (field.shape == SlotShape::StringArray)
    {
        return readArray(source, *property.node, field);
    }
    auto name = boundedString(source, *property.node);
    if (!name)
    {
        return malformedReferences();
    }
    return SavedReferences{.names = {std::move(name)}, .malformed = false};
}

std::optional<std::string> savedLabel(const osp::Source& source, osp::NodeId object)
{
    const auto property = namedProperty(source, object, "name");
    if (!property.node || property.duplicate)
    {
        return std::nullopt;
    }
    return boundedString(source, *property.node);
}

namespace
{

template <typename T, typename Properties>
osp::PropertyValue frameArray(std::string_view frameClass, const FrameSeries<T>& series, Properties properties)
{
    osp::PropertyValue array{.name = "framedata", .typeName = "array", .className = "[L" + std::string(frameClass) + ";"};
    series.forEach(
        [&](std::int32_t frame, const FrameElement<T>& element)
        {
            if (frame >= 0)
            {
                array.elements.push_back(
                    osp::objectProperty("[" + std::to_string(frame) + "]",
                                        osp::ObjectValue{.className = std::string(frameClass), .properties = properties(element.value)}));
            }
        });
    return array;
}

void appendScalar(std::vector<osp::PropertyValue>& properties, const FieldDescriptor& field, const FieldValue& value)
{
    const auto name = std::string(field.property);
    std::visit(
        [&](const auto& item)
        {
            using Item = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<Item, bool>)
            {
                properties.push_back(osp::booleanProperty(name, item));
            }
            else if constexpr (std::is_same_v<Item, std::int32_t>)
            {
                properties.push_back(osp::intProperty(name, item));
            }
            else if constexpr (std::is_same_v<Item, double>)
            {
                properties.push_back(osp::doubleProperty(name, item));
            }
            else if constexpr (std::is_same_v<Item, std::string>)
            {
                properties.push_back(osp::stringProperty(name, item));
            }
            else if constexpr (std::is_same_v<Item, std::vector<std::string>>)
            {
                std::vector<std::optional<osp::PropertyValue>> elements;
                elements.reserve(item.size());
                for (const auto& text : item)
                {
                    elements.emplace_back(osp::stringProperty("item", text));
                }
                properties.push_back(osp::arrayProperty(name, "[Ljava.lang.String;", elements));
            }
            else if constexpr (std::is_same_v<Item, std::vector<std::int32_t>>)
            {
                auto array = osp::primitiveArrayProperty(name, "[I", osp::CompactArray{.kind = osp::CompactArray::Kind::Int, .ints = item});
                if (array)
                {
                    properties.push_back(std::move(*array));
                }
            }
        },
        value);
}

} // namespace

std::vector<osp::PropertyValue> saverProperties(const TypedValue& value)
{
    std::vector<osp::PropertyValue> properties;
    if (const auto* mass = std::get_if<PointMassState>(&value))
    {
        properties.push_back(osp::doubleProperty("mass", loadedMass(*mass)));
        properties.push_back(osp::stringProperty("name", loadedName(mass->name)));
        properties.push_back(frameArray(tracker::POINT_MASS_FRAME_CLASS,
                                        mass->marks,
                                        [](const Mark& mark)
                                        { return std::vector{osp::doubleProperty("x", mark.x), osp::doubleProperty("y", mark.y)}; }));
        appendScalar(properties, POINT_MASS_FIELDS[3], loadedKeyFrames(*mass));
        return properties;
    }
    if (const auto* vector = std::get_if<VectorState>(&value))
    {
        properties.push_back(osp::stringProperty("name", loadedName(vector->name)));
        properties.push_back(frameArray(tracker::VECTOR_FRAME_CLASS,
                                        vector->samples,
                                        [](const VectorSample& sample)
                                        {
                                            return std::vector{osp::doubleProperty("xtail", sample.xTail),
                                                               osp::doubleProperty("ytail", sample.yTail),
                                                               osp::doubleProperty("xcomponent", sample.xComponent),
                                                               osp::doubleProperty("ycomponent", sample.yComponent)};
                                        }));
        return properties;
    }
    for (const auto& field : fieldDescriptors(familyOf(value)))
    {
        if (field.kind == FieldKind::Scalar)
        {
            appendScalar(properties, field, scalarValue(value, field));
        }
        else if (const auto* coords = std::get_if<CoordinatesState>(&value))
        {
            properties.push_back(frameArray(tracker::COORD_FRAME_CLASS,
                                            coords->keys,
                                            [](const CoordKey& key)
                                            {
                                                return std::vector{osp::doubleProperty("xorigin", key.xOrigin),
                                                                   osp::doubleProperty("yorigin", key.yOrigin),
                                                                   osp::doubleProperty("angle", key.angle),
                                                                   osp::doubleProperty("xscale", key.xScale),
                                                                   osp::doubleProperty("yscale", key.yScale)};
                                            }));
        }
    }
    return properties;
}

// Field semantics (docs/track-ui.md, "Descriptor metadata"): one entry per descriptor, in the tables' order.
namespace
{

constexpr Quantity SAVED_FRAME{.kind = QuantityKind::SavedFrame};
constexpr Quantity SAVED_FRAME_COUNT{.kind = QuantityKind::SavedFrameCount};
constexpr Quantity COUNT{.kind = QuantityKind::Count};
constexpr Quantity PIXELS{.kind = QuantityKind::Pixels};
constexpr Quantity PIXELS_PER_LENGTH{.kind = QuantityKind::Pixels, .powers = {.length = -1}};
constexpr Quantity MASS{.kind = QuantityKind::Physical, .powers = {.mass = 1}};
constexpr Quantity MILLISECONDS{.kind = QuantityKind::Physical, .powers = {.time = 1}, .stored = StoredUnit::Milliseconds};
constexpr Quantity DEGREES{.kind = QuantityKind::Angle, .stored = StoredUnit::Degrees};

constexpr FieldDomain BOOLEAN{.kind = DomainKind::Boolean};
constexpr FieldDomain TEXT{.kind = DomainKind::Text};
constexpr FieldDomain NAME{.kind = DomainKind::Name};
constexpr FieldDomain UNIT_LABEL{.kind = DomainKind::UnitLabel};
constexpr FieldDomain REFERENCE{.kind = DomainKind::Reference};
constexpr FieldDomain ELEMENT{.kind = DomainKind::Element};
constexpr FieldDomain ANY_INTEGER{.kind = DomainKind::Integer};
constexpr FieldDomain ANY_NUMBER{.kind = DomainKind::Number};

constexpr FieldDomain integerFrom(double minimum)
{
    return {.kind = DomainKind::Integer, .range = {.minimum = Bound{.value = minimum}}};
}

// PointMass$FrameData: a mark in image pixels.
constexpr std::array MARK_COMPONENTS{
    ComponentSemantics{.id = "x", .quantity = PIXELS, .space = CoordinateSpace::ImagePosition},
    ComponentSemantics{.id = "y", .quantity = PIXELS, .space = CoordinateSpace::ImagePosition},
};
// Vector$FrameData: the tail's position and the components from tail to tip, in image pixels.
constexpr std::array VECTOR_COMPONENTS{
    ComponentSemantics{.id = "xtail", .quantity = PIXELS, .space = CoordinateSpace::ImagePosition},
    ComponentSemantics{.id = "ytail", .quantity = PIXELS, .space = CoordinateSpace::ImagePosition},
    ComponentSemantics{.id = "xcomponent", .quantity = PIXELS, .space = CoordinateSpace::ImageDisplacement},
    ComponentSemantics{.id = "ycomponent", .quantity = PIXELS, .space = CoordinateSpace::ImageDisplacement},
};
// ImageCoordSystem$FrameData: the origin in image pixels; the angle of the world x-axis from the image x-axis in
// degrees, positive counterclockwise as displayed (ImageCoordSystem maps the world x unit vector to the image direction
// (xscale cos, -yscale sin), toward decreasing image y); and pixels per world length, which must be invertible into
// world coordinates.
constexpr std::array COORD_COMPONENTS{
    ComponentSemantics{.id = "xorigin", .quantity = PIXELS, .space = CoordinateSpace::ImagePosition},
    ComponentSemantics{.id = "yorigin", .quantity = PIXELS, .space = CoordinateSpace::ImagePosition},
    ComponentSemantics{.id = "angle", .quantity = DEGREES},
    ComponentSemantics{.id = "xscale", .quantity = PIXELS_PER_LENGTH, .range = {.nonZero = true}},
    ComponentSemantics{.id = "yscale", .quantity = PIXELS_PER_LENGTH, .range = {.nonZero = true}},
};

constexpr std::array<std::string_view, 2> ORIGIN_COMPONENTS{"xorigin", "yorigin"};
constexpr std::array<std::string_view, 1> ANGLE_COMPONENTS{"angle"};
constexpr std::array<std::string_view, 2> SCALE_COMPONENTS{"xscale", "yscale"};
constexpr std::array COORD_FIXING_FLAGS{
    FixingFlag{.field = "fixedorigin", .components = ORIGIN_COMPONENTS},
    FixingFlag{.field = "fixedangle", .components = ANGLE_COMPONENTS},
    FixingFlag{.field = "fixedscale", .components = SCALE_COMPONENTS},
};

// Marks and vector samples: each frame stands alone, and Tracker's loader moves the saved array by the frame shift.
// Coordinate keys are saved at their loaded frames: the frame shift never moves them.
constexpr KeySemantics TRACK_KEYS{.policy = KeyPolicy::Sparse, .savedIndex = SavedKeyIndex::ShiftedByTrackFrameShift};

struct SemanticsEntry
{
    std::string_view id{};
    FieldSemantics semantics{};
};

constexpr std::array PANEL_SEMANTICS{
    SemanticsEntry{.id = "semantic_version", .semantics = {.domain = TEXT}},
    SemanticsEntry{.id = "description", .semantics = {.domain = TEXT}},
    SemanticsEntry{.id = "time_unit", .semantics = {.domain = UNIT_LABEL}},
    SemanticsEntry{.id = "length_unit", .semantics = {.domain = UNIT_LABEL}},
    SemanticsEntry{.id = "mass_unit", .semantics = {.domain = UNIT_LABEL}},
    SemanticsEntry{.id = "referenceframe",
                   .semantics = {.domain = REFERENCE, .referenceSlots = SlotSemantics{.reference = "panel.referenceframe"}}},
    // A view reference: the saved selection is no graph dependency and may name any track.
    SemanticsEntry{.id = "selectedtrack", .semantics = {.domain = REFERENCE, .referenceSlots = SlotSemantics{}}},
};
// `startframe` and `video_framecount` are in the file's saved numbering, before `frameshift`: Tracker's clip starts at
// the saved start minus the shift (VideoClip.Loader; `loadedStartFrame`). The step size, the step count and the shift
// itself are whole numbers that the shift does not change.
constexpr std::array CLIP_SEMANTICS{
    SemanticsEntry{.id = "video_framecount", .semantics = {.quantity = SAVED_FRAME_COUNT, .domain = ANY_INTEGER}},
    SemanticsEntry{.id = "startframe", .semantics = {.quantity = SAVED_FRAME, .domain = integerFrom(0.0)}},
    SemanticsEntry{.id = "stepsize", .semantics = {.quantity = COUNT, .domain = integerFrom(1.0)}},
    SemanticsEntry{.id = "stepcount", .semantics = {.quantity = COUNT, .domain = integerFrom(1.0)}},
    SemanticsEntry{.id = "starttime", .semantics = {.quantity = MILLISECONDS, .domain = ANY_NUMBER}},
    SemanticsEntry{.id = "frameshift", .semantics = {.quantity = COUNT, .domain = ANY_INTEGER}},
};
constexpr std::array VIDEO_SEMANTICS{
    SemanticsEntry{.id = "paths", .semantics = {.domain = {.kind = DomainKind::TextList}}},
    SemanticsEntry{.id = "path", .semantics = {.domain = TEXT}},
    SemanticsEntry{.id = "delta_t", .semantics = {.quantity = MILLISECONDS, .domain = ANY_NUMBER}},
};
constexpr std::array CLIP_CONTROL_SEMANTICS{
    SemanticsEntry{.id = "rate", .semantics = {.quantity = {.kind = QuantityKind::Dimensionless}, .domain = ANY_NUMBER}},
    // A frame lasts a positive time.
    SemanticsEntry{.id = "delta_t",
                   .semantics = {.quantity = MILLISECONDS,
                                 .domain = {.kind = DomainKind::Number, .range = {.minimum = Bound{.value = 0.0, .inclusive = false}}}}},
    // The saved current frame, before the clip's frame shift (ClipControl.Loader steps to `frame - frameshift`).
    SemanticsEntry{.id = "frame", .semantics = {.quantity = SAVED_FRAME, .domain = ANY_INTEGER}},
    SemanticsEntry{.id = "looping", .semantics = {.domain = BOOLEAN}},
};
constexpr std::array COORDINATES_SEMANTICS{
    SemanticsEntry{.id = "fixedorigin", .semantics = {.domain = BOOLEAN}},
    SemanticsEntry{.id = "fixedangle", .semantics = {.domain = BOOLEAN}},
    SemanticsEntry{.id = "fixedscale", .semantics = {.domain = BOOLEAN}},
    SemanticsEntry{.id = "locked", .semantics = {.domain = BOOLEAN}},
    SemanticsEntry{.id = "framedata",
                   .semantics = {.domain = ELEMENT,
                                 .components = COORD_COMPONENTS,
                                 .keys = KeySemantics{.policy = KeyPolicy::HeldUntilNextKey,
                                                      .savedIndex = SavedKeyIndex::LoadedFrame,
                                                      .fixedBy = COORD_FIXING_FLAGS}}},
};
constexpr std::array POINT_MASS_SEMANTICS{
    SemanticsEntry{
        .id = "mass",
        .semantics = {.quantity = MASS, .domain = {.kind = DomainKind::Number, .range = {.minimum = Bound{.value = MINIMUM_POINT_MASS}}}}},
    SemanticsEntry{.id = "name", .semantics = {.domain = NAME}},
    SemanticsEntry{.id = "framedata", .semantics = {.domain = ELEMENT, .components = MARK_COMPONENTS, .keys = TRACK_KEYS}},
    // The frames of manually or automatically marked steps (PointMass.Loader), as loaded frames at or after 0 in
    // ascending order. Each frame is a key frame or not on its own, and the file saves the numbers unshifted.
    SemanticsEntry{.id = "keyFrames",
                   .semantics = {.quantity = {.kind = QuantityKind::LoadedFrame},
                                 .domain = {.kind = DomainKind::FrameList, .range = {.minimum = Bound{.value = 0.0}}},
                                 .keys = KeySemantics{.policy = KeyPolicy::Sparse, .savedIndex = SavedKeyIndex::LoadedFrame}}},
};
constexpr std::array VECTOR_SEMANTICS{
    SemanticsEntry{.id = "name", .semantics = {.domain = NAME}},
    SemanticsEntry{.id = "framedata", .semantics = {.domain = ELEMENT, .components = VECTOR_COMPONENTS, .keys = TRACK_KEYS}},
};

/// The domain kinds `validateField` checks. A slice that lets a command edit a field of another kind adds its check.
constexpr bool hasDomainCheck(DomainKind kind)
{
    return kind == DomainKind::Integer || kind == DomainKind::Number || kind == DomainKind::Name || kind == DomainKind::UnitLabel ||
           kind == DomainKind::FrameList || kind == DomainKind::Element;
}

/// Whether a property of the type Tracker's saver writes can hold a value of the domain kind.
constexpr bool savedAs(PropertyType type, DomainKind kind)
{
    switch (kind)
    {
    case DomainKind::Boolean:
        return type == PropertyType::Boolean;
    case DomainKind::Integer:
        return type == PropertyType::Int;
    case DomainKind::Number:
        return type == PropertyType::Double;
    case DomainKind::Text:
    case DomainKind::Name:
    case DomainKind::UnitLabel:
    case DomainKind::Reference:
        return type == PropertyType::String;
    case DomainKind::TextList:
    case DomainKind::FrameList:
    case DomainKind::Element:
        break;
    }
    return type == PropertyType::Array;
}

/// Whether every descriptor has its semantics at the same index, with the shape its kind needs: a domain of the saved
/// property's type, components for exactly the frame-keyed fields, a key policy for exactly the fields a command
/// addresses by frame (the frame-keyed ones and frame lists), slots for exactly the references, the name codec for
/// exactly the labels, and a domain check for every field a command edits.
template <std::size_t Count>
constexpr bool describes(const std::array<FieldDescriptor, Count>& fields, const std::array<SemanticsEntry, Count>& entries)
{
    for (std::size_t index = 0; index < Count; ++index)
    {
        const auto& field = fields[index];
        const auto& semantics = entries[index].semantics;
        const bool keyed = field.kind == FieldKind::FrameKeyed;
        const auto kind = semantics.domain.kind;
        if (field.id != entries[index].id || !savedAs(field.type, kind) || keyed != (kind == DomainKind::Element) ||
            keyed == semantics.components.empty() || (keyed || kind == DomainKind::FrameList) != semantics.keys.has_value() ||
            (kind == DomainKind::Reference) != semantics.referenceSlots.has_value() || field.label != (kind == DomainKind::Name) ||
            (field.commandEdits && !hasDomainCheck(kind)))
        {
            return false;
        }
    }
    return true;
}

static_assert(describes(PANEL_FIELDS, PANEL_SEMANTICS));
static_assert(describes(CLIP_FIELDS, CLIP_SEMANTICS));
static_assert(describes(VIDEO_FIELDS, VIDEO_SEMANTICS));
static_assert(describes(CLIP_CONTROL_FIELDS, CLIP_CONTROL_SEMANTICS));
static_assert(describes(COORDINATES_FIELDS, COORDINATES_SEMANTICS));
static_assert(describes(POINT_MASS_FIELDS, POINT_MASS_SEMANTICS));
static_assert(describes(VECTOR_FIELDS, VECTOR_SEMANTICS));

std::span<const SemanticsEntry> semanticsEntries(Family family) noexcept
{
    switch (family)
    {
    case Family::Panel:
        return PANEL_SEMANTICS;
    case Family::Clip:
        return CLIP_SEMANTICS;
    case Family::Video:
        return VIDEO_SEMANTICS;
    case Family::ClipControl:
        return CLIP_CONTROL_SEMANTICS;
    case Family::Coordinates:
        return COORDINATES_SEMANTICS;
    case Family::PointMass:
        return POINT_MASS_SEMANTICS;
    case Family::Vector:
        return VECTOR_SEMANTICS;
    case Family::Unknown:
        break;
    }
    return {};
}

using Validity = std::expected<void, FieldRefusal>;

Validity refused(FieldRefusal refusal)
{
    return std::unexpected(refusal);
}

/// The family whose frame-keyed field holds elements of this type, and the element's members in component order.
template <typename T> struct ElementTraits;
template <> struct ElementTraits<Mark>
{
    static constexpr Family FAMILY = Family::PointMass;
    static constexpr auto& COMPONENTS = MARK_COMPONENTS;
    static constexpr std::array MEMBERS{&Mark::x, &Mark::y};
};
template <> struct ElementTraits<VectorSample>
{
    static constexpr Family FAMILY = Family::Vector;
    static constexpr auto& COMPONENTS = VECTOR_COMPONENTS;
    static constexpr std::array MEMBERS{&VectorSample::xTail, &VectorSample::yTail, &VectorSample::xComponent, &VectorSample::yComponent};
};
template <> struct ElementTraits<CoordKey>
{
    static constexpr Family FAMILY = Family::Coordinates;
    static constexpr auto& COMPONENTS = COORD_COMPONENTS;
    static constexpr std::array MEMBERS{&CoordKey::xOrigin, &CoordKey::yOrigin, &CoordKey::angle, &CoordKey::xScale, &CoordKey::yScale};
};
static_assert(ElementTraits<Mark>::MEMBERS.size() == MARK_COMPONENTS.size());
static_assert(ElementTraits<VectorSample>::MEMBERS.size() == VECTOR_COMPONENTS.size());
static_assert(ElementTraits<CoordKey>::MEMBERS.size() == COORD_COMPONENTS.size());

/// Whether the point an element implies beyond its members is finite: a vector's tip is drawn and exported too.
bool finiteTip(const VectorSample& sample)
{
    return std::isfinite(sample.xTail + sample.xComponent) && std::isfinite(sample.yTail + sample.yComponent);
}

template <typename T> bool finiteTip(const T& /*value*/)
{
    return true;
}

/// A new element of a frame-keyed field: of the family's type, without a node of its own, every member in its range.
template <typename T> Validity validateElement(Family family, const FrameElement<T>& element)
{
    if (family != ElementTraits<T>::FAMILY)
    {
        return refused(FieldRefusal::WrongType);
    }
    if (element.node)
    {
        return refused(FieldRefusal::ElementNode);
    }
    const auto& members = ElementTraits<T>::MEMBERS;
    for (std::size_t index = 0; index < members.size(); ++index)
    {
        if (const auto valid = validateNumber(ElementTraits<T>::COMPONENTS[index].range, element.value.*members[index]); !valid)
        {
            return valid;
        }
    }
    return finiteTip(element.value) ? Validity{} : refused(FieldRefusal::NotFinite);
}

/// The name and unit codecs, which also keep every string representable in OSP XML (#194).
Validity validateLabel(DomainKind kind, std::string_view text)
{
    if (text.empty())
    {
        return refused(FieldRefusal::EmptyText);
    }
    if (kind == DomainKind::Name)
    {
        return isTrackerTrackName(text) ? Validity{} : refused(FieldRefusal::InvalidName);
    }
    return isTrackerUnitLabel(text) ? Validity{} : refused(FieldRefusal::InvalidUnit);
}

/// Frames within the range, strictly ascending.
Validity validateFrames(const NumberRange& range, std::span<const std::int32_t> frames)
{
    for (const auto frame : frames)
    {
        if (const auto valid = validateNumber(range, frame); !valid)
        {
            return valid;
        }
    }
    return std::ranges::adjacent_find(frames, std::greater_equal<>{}) == frames.end() ? Validity{} : refused(FieldRefusal::NotAscending);
}

} // namespace

std::int32_t loadedFrameNumber(std::int32_t saved, const Read<std::int32_t>& frameShift) noexcept
{
    // Java's int subtraction wraps.
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(saved) - static_cast<std::uint32_t>(clipFrameShift(frameShift)));
}

SlotSemantics slotSemantics(const ReferenceDescriptor& field) noexcept
{
    if (field.shape == SlotShape::String)
    {
        return {.layout = SlotLayout::Single, .maxSlots = 1, .reference = field.id};
    }
    const bool ordered = field.shape == SlotShape::Collection || field.contiguous;
    return {.layout = ordered ? SlotLayout::Ordered : SlotLayout::Positional, .maxSlots = field.maxSlots, .reference = field.id};
}

const FieldSemantics* fieldSemantics(Family family, std::string_view id) noexcept
{
    const auto entries = semanticsEntries(family);
    const auto found = std::ranges::find(entries, id, &SemanticsEntry::id);
    return found == entries.end() ? nullptr : &found->semantics;
}

std::string_view fieldRefusalName(FieldRefusal refusal) noexcept
{
    switch (refusal)
    {
    case FieldRefusal::UnknownField:
        return "unknown-field";
    case FieldRefusal::ReadOnly:
        return "read-only";
    case FieldRefusal::WrongType:
        return "wrong-type";
    case FieldRefusal::NotFinite:
        return "not-finite";
    case FieldRefusal::BelowMinimum:
        return "below-minimum";
    case FieldRefusal::AboveMaximum:
        return "above-maximum";
    case FieldRefusal::Zero:
        return "zero";
    case FieldRefusal::EmptyText:
        return "empty-text";
    case FieldRefusal::InvalidName:
        return "invalid-name";
    case FieldRefusal::InvalidUnit:
        return "invalid-unit";
    case FieldRefusal::NotAscending:
        return "not-ascending";
    case FieldRefusal::ElementNode:
        break;
    }
    return "element-node";
}

std::expected<void, FieldRefusal> validateNumber(const NumberRange& range, double value) noexcept
{
    if (!std::isfinite(value))
    {
        return refused(FieldRefusal::NotFinite);
    }
    if (range.minimum && (value < range.minimum->value || (!range.minimum->inclusive && value == range.minimum->value)))
    {
        return refused(FieldRefusal::BelowMinimum);
    }
    if (range.maximum && (value > range.maximum->value || (!range.maximum->inclusive && value == range.maximum->value)))
    {
        return refused(FieldRefusal::AboveMaximum);
    }
    if (range.nonZero && value == 0.0)
    {
        return refused(FieldRefusal::Zero);
    }
    return {};
}

std::expected<void, FieldRefusal> validateField(Family family, std::string_view field, const FieldInput& value, ValueForm form)
{
    const auto* semantics = fieldSemantics(family, field);
    // Every field with semantics has a descriptor (`describes`).
    const auto* descriptor = semantics != nullptr ? findField(family, field) : nullptr;
    if (descriptor == nullptr)
    {
        return refused(FieldRefusal::UnknownField);
    }
    if (!descriptor->commandEdits)
    {
        return refused(FieldRefusal::ReadOnly);
    }
    const auto& domain = semantics->domain;
    if (form == ValueForm::Element && domain.kind != DomainKind::Element)
    {
        // Only a frame list has items a command addresses: whether the frame is in the list.
        return domain.kind == DomainKind::FrameList && std::holds_alternative<bool>(value) ? Validity{} : refused(FieldRefusal::WrongType);
    }
    switch (domain.kind)
    {
    case DomainKind::Integer:
        if (const auto* number = std::get_if<std::int32_t>(&value))
        {
            return validateNumber(domain.range, *number);
        }
        break;
    case DomainKind::Number:
        if (const auto* number = std::get_if<double>(&value))
        {
            return validateNumber(domain.range, *number);
        }
        break;
    case DomainKind::Name:
    case DomainKind::UnitLabel:
        if (const auto* text = std::get_if<std::string>(&value))
        {
            return validateLabel(domain.kind, *text);
        }
        break;
    case DomainKind::FrameList:
        if (const auto* frames = std::get_if<std::vector<std::int32_t>>(&value))
        {
            return validateFrames(domain.range, *frames);
        }
        break;
    case DomainKind::Element:
        return std::visit(
            [family](const auto& item) -> Validity
            {
                using Item = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<Item, std::monostate>)
                {
                    return {}; // An absent element removes the one at the frame.
                }
                else if constexpr (requires { item.node; })
                {
                    return validateElement(family, item);
                }
                else
                {
                    return refused(FieldRefusal::WrongType);
                }
            },
            value);
    case DomainKind::Boolean:
    case DomainKind::Text:
    case DomainKind::TextList:
    case DomainKind::Reference:
        break; // No command edits a field of these kinds (`describes`), so nothing is accepted.
    }
    return refused(FieldRefusal::WrongType);
}

} // namespace motrack::model
