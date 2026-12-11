#include "native_document.hpp"

#include "legacy_view.hpp"
#include "model/commands.hpp"
#include "model/descriptors.hpp"
#include "model/tracker_loaders.hpp"
#include "native_checksum.hpp"
#include "tracker_archive.hpp"
#include "tracker_import.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QByteArray>
#include <QByteArrayView>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QString>
#include <QStringDecoder>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace motrack
{
namespace
{

using model::AllocationRange;
using model::Associations;
using model::CommandValue;
using model::Family;
using model::FieldDescriptor;
using model::FieldKind;
using model::ObjectId;
using model::ObjectSlot;
using model::ObjectState;
using model::Role;
using model::TypedValue;

/// A baseline path is as deep as the object it names; OSP's reader accepts no deeper nesting (osp::ParseLimits).
constexpr qsizetype MAX_PATH_STEPS = 256;
constexpr std::array<std::string_view, 5> UNREAD_NAMES{"missing", "wrong-type", "malformed", "out-of-range", "unsupported"};
constexpr std::array ROLES{Role::Panel, Role::Clip, Role::Video, Role::ClipControl, Role::Coordinates, Role::Track};
constexpr std::array FAMILIES{
    Family::Panel, Family::Clip, Family::Video, Family::ClipControl, Family::Coordinates, Family::PointMass, Family::Vector};
constexpr std::array ASSOCIATIONS{Associations::None, Associations::Known, Associations::Unknown, Associations::Stale};

[[noreturn]] void invalid(std::string_view what)
{
    throw ProjectError("Invalid MoTrack project: " + std::string(what));
}

void require(bool valid, std::string_view what)
{
    if (!valid)
    {
        invalid(what);
    }
}

/// The exact UTF-16 form of UTF-8 text. `QString::fromUtf8` and `fromStdString` drop a leading U+FEFF.
QString text(std::string_view value)
{
    QStringDecoder decoder(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless | QStringDecoder::Flag::ConvertInitialBom);
    return decoder.decode(QByteArrayView(value.data(), static_cast<qsizetype>(value.size())));
}

/// Refuses keys the format does not define: a reader that ignored one would drop it on the next save.
void requireKeys(const QJsonObject& object, std::initializer_list<QLatin1StringView> allowed, std::string_view where)
{
    for (auto key = object.constBegin(); key != object.constEnd(); ++key)
    {
        if (std::ranges::find(allowed, key.key()) == allowed.end())
        {
            invalid(std::string(where) + " holds the unknown key \"" + key.key().toStdString() + "\".");
        }
    }
}

std::string readString(const QJsonValue& value, std::string_view what)
{
    require(value.isString(), what);
    const auto string = value.toString();
    // JSON escapes can spell a lone surrogate, which has no UTF-8 form.
    require(string.isValidUtf16(), what);
    return string.toStdString();
}

QJsonObject readObject(const QJsonValue& value, std::string_view what)
{
    require(value.isObject(), what);
    return value.toObject();
}

QJsonArray readArray(const QJsonValue& value, std::string_view what)
{
    require(value.isArray(), what);
    return value.toArray();
}

bool readBool(const QJsonValue& value, std::string_view what)
{
    require(value.isBool(), what);
    return value.toBool();
}

/// A JSON number that is an integer of the 32-bit range, at least `minimum`.
std::int32_t readInteger(const QJsonValue& value, std::int32_t minimum, std::string_view what)
{
    require(value.isDouble(), what);
    const auto number = value.toDouble();
    require(std::isfinite(number) && number == std::floor(number) && number >= static_cast<double>(minimum) &&
                number <= static_cast<double>(std::numeric_limits<std::int32_t>::max()),
            what);
    return static_cast<std::int32_t>(number);
}

/// A canonical positive decimal string, so the whole unsigned 64-bit range survives JSON.
std::uint64_t readIdentity(const QJsonValue& value, std::string_view what)
{
    const auto string = readString(value, what);
    std::uint64_t result = 0;
    const auto parsed = std::from_chars(string.data(), string.data() + string.size(), result);
    require(parsed.ec == std::errc{} && parsed.ptr == string.data() + string.size() && result > 0 && std::to_string(result) == string,
            what);
    return result;
}

QJsonValue writeIdentity(std::uint64_t value)
{
    return QString::fromStdString(std::to_string(value));
}

/// A double as a JSON number, which round-trips every finite value except the sign of zero; negative zero and the
/// values JSON has no number for are named, so an accessor result such as a saved `NaN` survives.
QJsonValue writeDouble(double value)
{
    if (std::isnan(value))
    {
        return QStringLiteral("NaN");
    }
    if (std::isinf(value))
    {
        return value > 0 ? QStringLiteral("Infinity") : QStringLiteral("-Infinity");
    }
    if (value == 0.0 && std::signbit(value))
    {
        return QStringLiteral("-0");
    }
    return value;
}

double readDouble(const QJsonValue& value, bool finiteOnly, std::string_view what)
{
    if (value.isDouble())
    {
        const auto number = value.toDouble();
        require(std::isfinite(number), what);
        return number;
    }
    require(value.isString(), what);
    const auto name = value.toString();
    if (name == QLatin1StringView("-0"))
    {
        return -0.0;
    }
    require(!finiteOnly, what);
    if (name == QLatin1StringView("NaN"))
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (name == QLatin1StringView("Infinity"))
    {
        return std::numeric_limits<double>::infinity();
    }
    require(name == QLatin1StringView("-Infinity"), what);
    return -std::numeric_limits<double>::infinity();
}

template <typename Value, std::size_t Size, typename Name>
std::optional<Value> named(const std::array<Value, Size>& values, std::string_view name, Name nameOf)
{
    const auto found = std::ranges::find_if(values, [&](Value value) { return nameOf(value) == name; });
    return found == values.end() ? std::nullopt : std::optional(*found);
}

// Frame-keyed elements. A family has at most one frame-keyed field, `framedata`.

/// How many numbers an element of the family's `framedata` holds; 0 for a family without frames.
std::size_t elementArity(Family family)
{
    switch (family)
    {
    case Family::PointMass:
        return 2;
    case Family::Vector:
        return 4;
    case Family::Coordinates:
        return 5;
    default:
        return 0;
    }
}

CommandValue makeElement(Family family, std::span<const double> numbers, std::optional<osp::NodeId> node)
{
    switch (family)
    {
    case Family::PointMass:
        return model::FrameElement<model::Mark>{.value = {.x = numbers[0], .y = numbers[1]}, .node = node};
    case Family::Vector:
        return model::FrameElement<model::VectorSample>{
            .value = {.xTail = numbers[0], .yTail = numbers[1], .xComponent = numbers[2], .yComponent = numbers[3]}, .node = node};
    default:
        return model::FrameElement<model::CoordKey>{
            .value = {.xOrigin = numbers[0], .yOrigin = numbers[1], .angle = numbers[2], .xScale = numbers[3], .yScale = numbers[4]},
            .node = node};
    }
}

struct ElementParts
{
    std::vector<double> numbers;
    std::optional<osp::NodeId> node;
};

/// The numbers and node of a frame element; nothing for any other value.
std::optional<ElementParts> elementParts(const CommandValue& value)
{
    if (const auto* mark = std::get_if<model::FrameElement<model::Mark>>(&value))
    {
        return ElementParts{.numbers = {mark->value.x, mark->value.y}, .node = mark->node};
    }
    if (const auto* sample = std::get_if<model::FrameElement<model::VectorSample>>(&value))
    {
        const auto& item = sample->value;
        return ElementParts{.numbers = {item.xTail, item.yTail, item.xComponent, item.yComponent}, .node = sample->node};
    }
    if (const auto* key = std::get_if<model::FrameElement<model::CoordKey>>(&value))
    {
        const auto& item = key->value;
        return ElementParts{.numbers = {item.xOrigin, item.yOrigin, item.angle, item.xScale, item.yScale}, .node = key->node};
    }
    return std::nullopt;
}

/// The numbers of a value that is a frame element.
std::vector<double> numbersOf(const CommandValue& element)
{
    auto parts = elementParts(element);
    if (!parts)
    {
        throw ProjectError("A frame-keyed field holds a value that is no frame element.");
    }
    return std::move(parts->numbers);
}

/// The baseline node of a frame element; none for any other value.
std::optional<osp::NodeId> nodeOf(const CommandValue& element)
{
    const auto parts = elementParts(element);
    return parts ? parts->node : std::nullopt;
}

CommandValue withNode(const CommandValue& element, Family family, std::optional<osp::NodeId> node)
{
    return makeElement(family, numbersOf(element), node);
}

/// The elements of a value's frame-keyed field in ascending frame order; none for a family without one.
std::vector<std::pair<std::int32_t, CommandValue>> frameElements(const TypedValue& value)
{
    std::vector<std::pair<std::int32_t, CommandValue>> result;
    const auto collect = [&](const auto& series)
    {
        result.reserve(series.size());
        series.forEach([&](std::int32_t frame, const auto& element) { result.emplace_back(frame, CommandValue(element)); });
    };
    if (const auto* mass = std::get_if<model::PointMassState>(&value))
    {
        collect(mass->marks);
    }
    else if (const auto* vector = std::get_if<model::VectorState>(&value))
    {
        collect(vector->samples);
    }
    else if (const auto* coords = std::get_if<model::CoordinatesState>(&value))
    {
        collect(coords->keys);
    }
    return result;
}

/// A value of the family with every field unsaved, which the stored fields then fill.
TypedValue emptyValue(Family family)
{
    switch (family)
    {
    case Family::Panel:
        return model::PanelState{};
    case Family::Clip:
        return model::ClipState{};
    case Family::Video:
        return model::VideoState{};
    case Family::ClipControl:
        return model::ClipControlState{};
    case Family::Coordinates:
        return model::CoordinatesState{};
    case Family::PointMass:
        return model::PointMassState{};
    case Family::Vector:
        return model::VectorState{};
    case Family::Unknown:
        break;
    }
    return model::UnknownState{};
}

CommandValue scalarOf(const TypedValue& value, const FieldDescriptor& field)
{
    auto result = model::fieldValue(value, field.id);
    if (!result)
    {
        throw ProjectError("A typed field has no accessor: " + std::string(field.id));
    }
    return std::move(*result);
}

void setScalar(TypedValue& value, const FieldDescriptor& field, const CommandValue& written)
{
    if (!model::setFieldValue(value, field.id, std::nullopt, written))
    {
        invalid("the field \"" + std::string(field.id) + "\" holds a value of another type.");
    }
}

void setElement(TypedValue& value, std::int32_t frame, const CommandValue& written)
{
    if (!model::setFieldValue(value, "framedata", frame, written))
    {
        invalid("a frame element does not fit its object.");
    }
}

CommandValue elementAt(const TypedValue& value, std::int32_t frame)
{
    return model::fieldValue(value, "framedata", frame).value_or(CommandValue{});
}

bool absent(const CommandValue& value)
{
    return std::holds_alternative<std::monostate>(value);
}

// Values as JSON.

QJsonValue writeScalar(const CommandValue& value)
{
    return std::visit(
        [](const auto& item) -> QJsonValue
        {
            using Item = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<Item, osp::DecodeError>)
            {
                return QJsonObject{{"unread", text(UNREAD_NAMES.at(static_cast<std::size_t>(item)))}};
            }
            else if constexpr (std::is_same_v<Item, bool> || std::is_same_v<Item, std::int32_t>)
            {
                return item;
            }
            else if constexpr (std::is_same_v<Item, double>)
            {
                return writeDouble(item);
            }
            else if constexpr (std::is_same_v<Item, std::string>)
            {
                return text(item);
            }
            else if constexpr (std::is_same_v<Item, std::vector<std::string>>)
            {
                QJsonArray array;
                for (const auto& entry : item)
                {
                    array.append(text(entry));
                }
                return array;
            }
            else if constexpr (std::is_same_v<Item, std::vector<std::int32_t>>)
            {
                QJsonArray array;
                for (const auto entry : item)
                {
                    array.append(entry);
                }
                return array;
            }
            else
            {
                throw ProjectError("A typed field holds no storable value.");
            }
        },
        value);
}

/// Writes a scalar field from JSON. The descriptor's type decides how the JSON reads; an array field takes the list
/// its family holds (strings for an image sequence's paths, integers for key frames).
void readScalar(TypedValue& target, const FieldDescriptor& field, const QJsonValue& value, CommandValue* written = nullptr)
{
    const std::string what = "the field \"" + std::string(field.id) + "\" holds an invalid value.";
    const auto store = [&](const CommandValue& item)
    {
        setScalar(target, field, item);
        if (written != nullptr)
        {
            *written = item;
        }
    };
    if (value.isObject())
    {
        const auto object = value.toObject();
        require(object.size() == 1, what);
        const auto reason = named(std::array{osp::DecodeError::Missing,
                                             osp::DecodeError::WrongType,
                                             osp::DecodeError::Malformed,
                                             osp::DecodeError::OutOfRange,
                                             osp::DecodeError::Unsupported},
                                  readString(object.value("unread"), what),
                                  [](osp::DecodeError error) { return UNREAD_NAMES.at(static_cast<std::size_t>(error)); });
        if (!reason)
        {
            invalid(what);
        }
        store(*reason);
        return;
    }
    switch (field.type)
    {
    case osp::PropertyType::Boolean:
        store(readBool(value, what));
        return;
    case osp::PropertyType::Int:
        store(readInteger(value, std::numeric_limits<std::int32_t>::min(), what));
        return;
    case osp::PropertyType::Double:
        store(readDouble(value, false, what));
        return;
    case osp::PropertyType::String:
        store(readString(value, what));
        return;
    case osp::PropertyType::Array:
    {
        const auto array = readArray(value, what);
        const bool strings = std::ranges::all_of(array, [](const QJsonValue& entry) { return entry.isString(); });
        if (strings && !array.isEmpty())
        {
            std::vector<std::string> list;
            list.reserve(static_cast<std::size_t>(array.size()));
            for (const auto& entry : array)
            {
                list.push_back(readString(entry, what));
            }
            store(std::move(list));
            return;
        }
        std::vector<std::int32_t> list;
        list.reserve(static_cast<std::size_t>(array.size()));
        for (const auto& entry : array)
        {
            list.push_back(readInteger(entry, std::numeric_limits<std::int32_t>::min(), what));
        }
        // An empty list fits either kind; the field takes the one it holds.
        if (list.empty() && model::setFieldValue(target, field.id, std::nullopt, CommandValue(std::vector<std::string>{})))
        {
            if (written != nullptr)
            {
                *written = std::vector<std::string>{};
            }
            return;
        }
        store(std::move(list));
        return;
    }
    default:
        break;
    }
    invalid(what);
}

QJsonArray writeNumbers(const std::vector<double>& numbers)
{
    QJsonArray array;
    for (const auto number : numbers)
    {
        array.append(writeDouble(number));
    }
    return array;
}

/// The numbers of one frame element, from `first` on; each is finite, as every loaded frame value is.
CommandValue readElement(Family family, const QJsonArray& numbers, qsizetype first)
{
    const auto arity = elementArity(family);
    require(std::cmp_equal(numbers.size() - first, arity), "a frame element has the wrong number of values.");
    std::array<double, 5> values{};
    for (std::size_t index = 0; index < arity; ++index)
    {
        values.at(index) = readDouble(numbers.at(first + static_cast<qsizetype>(index)), true, "a frame element holds an invalid number.");
    }
    return makeElement(family, std::span(values).first(arity), std::nullopt);
}

// The identity sidecar.

struct Entry
{
    ObjectId id{};
    AllocationRange range = AllocationRange::Countdown;
    Role role = Role::Track;
    std::string className;
    std::optional<std::vector<model::PathStep>> path;
    ObjectState state = ObjectState::Live;
    /// The label of an unbound Unknown object, which no baseline gives it.
    std::optional<std::string> label;
    /// Whether the writer typed the object, so that the body must hold its state.
    bool typed = false;
    QJsonObject json; ///< As stored, for `staleBindings`.
};

QJsonValue writePath(const osp::Source& source, osp::NodeId node)
{
    QJsonArray steps;
    for (const auto& step : model::baselinePath(source, node))
    {
        steps.append(QJsonArray{static_cast<qint64>(step.ordinal), text(step.name)});
    }
    return steps;
}

std::vector<model::PathStep> readPath(const QJsonValue& value)
{
    const auto steps = readArray(value, "an object's baseline path is not a list.");
    require(steps.size() <= MAX_PATH_STEPS, "an object's baseline path is too deep.");
    std::vector<model::PathStep> path;
    path.reserve(static_cast<std::size_t>(steps.size()));
    for (const auto& entry : steps)
    {
        const auto step = readArray(entry, "a baseline path step is not a pair.");
        require(step.size() == 2, "a baseline path step is not a pair.");
        path.push_back({.ordinal = static_cast<std::size_t>(readInteger(step.at(0), 0, "a baseline path ordinal is invalid.")),
                        .name = readString(step.at(1), "a baseline path name is invalid.")});
    }
    return path;
}

/// The node a path names with this parse of the baseline, or none.
std::optional<osp::NodeId> resolvePath(const osp::Source& source, const std::vector<model::PathStep>& path)
{
    auto node = source.root();
    for (const auto& step : path)
    {
        const auto& children = source.node(node).children;
        if (step.ordinal >= children.size())
        {
            return std::nullopt;
        }
        node = children[step.ordinal];
        if (source.node(node).name.value_or(std::string{}) != step.name)
        {
            return std::nullopt;
        }
    }
    return node;
}

QJsonObject writeEntry(const model::TrackerDocument& document, const ObjectSlot& object)
{
    QJsonObject entry{{"id", writeIdentity(object.id.value)},
                      {"range", text(model::allocationRangeName(object.range))},
                      {"role", text(model::roleName(object.role))},
                      {"class", text(object.className)},
                      {"path", object.binding ? writePath(*document.baseline(), *object.binding) : QJsonValue(QJsonValue::Null)},
                      {"state", object.state == ObjectState::Live ? "live" : "removed"},
                      {"typed", object.family() != Family::Unknown}};
    if (const auto* unknown = std::get_if<model::UnknownState>(object.value.get());
        unknown && unknown->label && !unknown->withheld && !object.binding)
    {
        entry.insert("label", text(*unknown->label));
    }
    return entry;
}

Entry readEntry(const QJsonValue& value)
{
    const auto object = readObject(value, "an object entry is not an object.");
    requireKeys(object,
                {QLatin1StringView("id"),
                 QLatin1StringView("range"),
                 QLatin1StringView("role"),
                 QLatin1StringView("class"),
                 QLatin1StringView("path"),
                 QLatin1StringView("state"),
                 QLatin1StringView("typed"),
                 QLatin1StringView("label")},
                "an object entry");
    Entry entry;
    entry.id = ObjectId{readIdentity(object.value("id"), "an object identity is not a positive decimal string.")};
    entry.className = readString(object.value("class"), "an object class is not a string.");
    entry.json = object;
    const auto range = readString(object.value("range"), "an object's allocation range is invalid.");
    require(range == "counter" || range == "countdown", "an object's allocation range is invalid.");
    entry.range = range == "counter" ? AllocationRange::Counter : AllocationRange::Countdown;
    const auto role = named(ROLES, readString(object.value("role"), "an object's role is invalid."), model::roleName);
    if (!role)
    {
        invalid("an object's role is invalid.");
    }
    entry.role = *role;
    const auto state = readString(object.value("state"), "an object's state is invalid.");
    require(state == "live" || state == "removed", "an object's state is invalid.");
    entry.state = state == "live" ? ObjectState::Live : ObjectState::Removed;
    require(object.contains("path"), "an object entry has no baseline path.");
    if (!object.value("path").isNull())
    {
        entry.path = readPath(object.value("path"));
    }
    entry.typed = readBool(object.value("typed"), "an object entry does not say whether it is typed.");
    if (object.contains("label"))
    {
        entry.label = readString(object.value("label"), "an object's label is not a string.");
    }
    return entry;
}

// Typed state.

/// One object's stored state: every field as written, the elements without nodes, and what the writer recorded about
/// its edits. A field the writer's build did not type yet is absent, never an edit.
struct StoredObject
{
    Family family = Family::Unknown;
    TypedValue value;
    /// The writer's reading of each edited scalar field, by field id.
    std::map<std::string, CommandValue, std::less<>> scalarBase;
    /// Frames whose element the writer held bound to the baseline node of that frame.
    std::set<std::int32_t> boundFrames;
    /// Whether the frame-keyed field records edits, and the writer's reading of every element that differed: absent
    /// for an inserted element, its value for a changed or deleted one.
    bool framesEdited = false;
    std::map<std::int32_t, CommandValue> frameBase;
    /// Fields that every version-7 file stores and this one does not, so they were lost.
    std::set<std::string, std::less<>> missing;
    /// Fields that the writer marked as lost, and that have had no value since.
    std::set<std::string, std::less<>> lost;
    QJsonObject json; ///< As stored, for what a withheld track keeps.
    /// Fields of the family that the state does not store, by field id: an earlier build wrote it before the family
    /// typed them. A bound object takes this reader's reading of them; an unbound one saves none.
    std::set<std::string, std::less<>> absent;

    [[nodiscard]] bool edited() const
    {
        return framesEdited || !scalarBase.empty();
    }
};

/// Whether the object holds its element at `frame` on the node the reading has there.
bool boundToReading(const std::optional<osp::NodeId>& node, const CommandValue& reading)
{
    const auto parts = elementParts(reading);
    return node && parts && parts->node == node;
}

/// The state of one typed object. `reading` is the writer's reading of the baseline node it is bound to, or null for an
/// unbound object, whose fields record no edits.
QJsonObject writeState(const ObjectSlot& object, const TypedValue* reading)
{
    const auto family = object.family();
    const auto& value = *object.value;
    QJsonObject fields;
    for (const auto& field : model::fieldDescriptors(family))
    {
        QJsonObject stored;
        if (field.kind == FieldKind::Scalar)
        {
            const auto current = scalarOf(value, field);
            stored.insert("value", writeScalar(current));
            if (reading != nullptr)
            {
                if (const auto base = scalarOf(*reading, field); !model::sameValue(current, base))
                {
                    stored.insert("base", writeScalar(base));
                }
            }
        }
        else
        {
            QJsonArray elements;
            QJsonArray base;
            std::set<std::int32_t> held;
            for (const auto& [frame, element] : frameElements(value))
            {
                const auto node = nodeOf(element);
                const auto read = reading != nullptr ? elementAt(*reading, frame) : CommandValue{};
                const bool bound = boundToReading(node, read);
                if (node && !bound)
                {
                    // Commands keep an element on the node of its own frame; anything else cannot be stored.
                    throw ProjectError("This project cannot be saved: a frame element is bound to another frame's source node.");
                }
                QJsonArray row{frame, bound};
                for (const auto& number : writeNumbers(numbersOf(element)))
                {
                    row.append(number);
                }
                elements.append(row);
                held.insert(frame);
                if (reading != nullptr && (absent(read) || !model::sameValue(element, read) || !bound))
                {
                    base.append(QJsonArray{frame, absent(read) ? QJsonValue(QJsonValue::Null) : QJsonValue(writeNumbers(numbersOf(read)))});
                }
            }
            if (reading != nullptr)
            {
                // A deleted element has no entry among the elements that could carry its reading: a tombstone.
                for (const auto& [frame, read] : frameElements(*reading))
                {
                    if (!held.contains(frame))
                    {
                        base.append(QJsonArray{frame, writeNumbers(numbersOf(read))});
                    }
                }
            }
            stored.insert("elements", elements);
            if (!base.isEmpty())
            {
                // By frame, so the same state always gives the same bytes.
                std::vector<QJsonValue> rows(base.begin(), base.end());
                std::ranges::sort(rows, {}, [](const QJsonValue& row) { return row.toArray().at(0).toInt(); });
                QJsonArray sorted;
                for (const auto& row : rows)
                {
                    sorted.append(row);
                }
                stored.insert("base", sorted);
            }
        }
        fields.insert(text(field.id), stored);
    }
    return {{"family", text(model::familyName(family))}, {"fields", fields}};
}

/// What the import refuses holds for stored state too, so that no file gives the application a clip it never builds
/// itself: a step size below 1 or a negative step count (the start frame is the file's, before the frame shift, and may
/// be negative with a negative shift).
void requireLoadable(const TypedValue& value)
{
    if (const auto* clip = std::get_if<model::ClipState>(&value))
    {
        require(!clip->stepSize || *clip->stepSize >= 1, "the clip's step size is below 1.");
        require(!clip->stepCount || *clip->stepCount >= 0, "the clip's step count is negative.");
    }
}

/// Whether an object can be shown without this field, because no result depends on it.
bool isShownWithout(Family family, std::string_view field)
{
    switch (family)
    {
    case Family::PointMass:
    case Family::Vector:
        return field == "name";
    case Family::Panel:
        return field == "description" || field == "selectedtrack" || field == "semantic_version";
    case Family::ClipControl:
        return field == "rate" || field == "frame" || field == "looping";
    case Family::Clip:
    case Family::Video:
    case Family::Coordinates:
    case Family::Unknown:
        break;
    }
    return false;
}

StoredObject readState(const QJsonValue& input, const detail::NativeReader& reader)
{
    const auto object = readObject(input, "an object's state is not an object.");
    requireKeys(object, {QLatin1StringView("family"), QLatin1StringView("fields")}, "an object's state");
    const auto family = named(FAMILIES, readString(object.value("family"), "an object's family is invalid."), model::familyName);
    if (!family)
    {
        // A family this build does not type: its writer lists the feature in `requires`, so this is not reached by a
        // well-formed file; it is refused, never dropped.
        invalid("the typed family \"" + object.value("family").toString().toStdString() + "\" is unknown.");
    }
    StoredObject stored;
    stored.family = *family;
    stored.value = emptyValue(*family);
    stored.json = object;
    const auto fields = readObject(object.value("fields"), "an object's fields are not an object.");
    for (auto key = fields.constBegin(); key != fields.constEnd(); ++key)
    {
        if (model::findField(*family, key.key().toStdString()) == nullptr)
        {
            invalid("the field \"" + key.key().toStdString() + "\" is unknown.");
        }
    }
    for (const auto& field : model::fieldDescriptors(*family))
    {
        const auto id = text(field.id);
        if (!fields.contains(id))
        {
            // Only a field that a later build added is absent in a whole file. Reading the baseline's value for any
            // other one would silently undo an edit, so it stays without a value and is listed (resolveMissing).
            (reader.requiresField(*family, field.id) ? stored.missing : stored.absent).emplace(field.id);
            continue;
        }
        const auto entry = readObject(fields.value(id), "a field is not an object.");
        if (entry.contains("lost"))
        {
            require(entry.size() == 1 && entry.value("lost").isBool() && entry.value("lost").toBool() && isShownWithout(*family, field.id),
                    "a field is marked as lost in a way that the format does not allow.");
            stored.lost.emplace(field.id);
            continue;
        }
        if (field.kind == FieldKind::Scalar)
        {
            requireKeys(entry, {QLatin1StringView("value"), QLatin1StringView("base")}, "a field");
            require(entry.contains("value"), "a field has no value.");
            CommandValue current;
            readScalar(stored.value, field, entry.value("value"), &current);
            if (entry.contains("base"))
            {
                auto scratch = emptyValue(*family);
                CommandValue base;
                readScalar(scratch, field, entry.value("base"), &base);
                require(!model::sameValue(current, base), "an edited field's reading equals its value.");
                stored.scalarBase.emplace(std::string(field.id), std::move(base));
            }
            continue;
        }
        requireKeys(entry, {QLatin1StringView("elements"), QLatin1StringView("base")}, "a frame-keyed field");
        std::optional<std::int32_t> last;
        for (const auto& item : readArray(entry.value("elements"), "a frame-keyed field has no element list."))
        {
            const auto row = readArray(item, "a frame element is not a list.");
            require(row.size() >= 2, "a frame element is not a list.");
            const auto frame = readInteger(row.at(0), 0, "a frame number is invalid.");
            require(!last || *last < frame, "frame elements are not in ascending frame order.");
            last = frame;
            if (readBool(row.at(1), "a frame element's binding flag is invalid."))
            {
                stored.boundFrames.insert(frame);
            }
            setElement(stored.value, frame, readElement(*family, row, 2));
        }
        if (entry.contains("base"))
        {
            stored.framesEdited = true;
            const auto base = readArray(entry.value("base"), "a frame-keyed field's readings are not a list.");
            require(!base.isEmpty(), "an edited frame-keyed field lists no reading.");
            last.reset();
            for (const auto& item : base)
            {
                const auto row = readArray(item, "a frame reading is not a pair.");
                require(row.size() == 2, "a frame reading is not a pair.");
                const auto frame = readInteger(row.at(0), 0, "a frame number is invalid.");
                require(!last || *last < frame, "frame readings are not in ascending frame order.");
                last = frame;
                auto reading =
                    row.at(1).isNull() ? CommandValue{} : readElement(*family, readArray(row.at(1), "a frame reading is invalid."), 0);
                // An absent reading belongs to an inserted element; a deleted one has a reading and no element.
                require(!absent(reading) || !absent(elementAt(stored.value, frame)), "a frame reading names no element.");
                stored.frameBase.emplace(frame, std::move(reading));
            }
        }
    }
    requireLoadable(stored.value);
    return stored;
}

/// The stored value with each bound element on the node the reading has at its frame. Nothing when the reading has no
/// element where the object holds a bound one, so the object cannot be bound as written.
std::optional<TypedValue> boundAsWritten(const StoredObject& stored, const TypedValue& reading)
{
    auto value = stored.value;
    for (const auto frame : stored.boundFrames)
    {
        const auto read = elementParts(elementAt(reading, frame));
        if (!read || !read->node)
        {
            return std::nullopt;
        }
        setElement(value, frame, withNode(elementAt(stored.value, frame), stored.family, read->node));
    }
    for (const auto& field : model::fieldDescriptors(stored.family))
    {
        if (!stored.absent.contains(field.id))
        {
            continue;
        }
        if (field.kind == FieldKind::Scalar)
        {
            setScalar(value, field, scalarOf(reading, field));
            continue;
        }
        for (const auto& [frame, read] : frameElements(reading))
        {
            setElement(value, frame, read);
        }
    }
    return value;
}

/// A stored object under another reader (docs/tracker-document.md, "Reader changes"): a field without recorded edits
/// takes this reader's value; an edited field keeps its stored values, tombstones included, when every recorded reading
/// and every element it does not list equal this reader's reading. Nothing on any other difference: a conflict, which
/// keeps every stored value of the document and makes its associations stale. `migrated`: some value changed.
std::optional<TypedValue> mergedWithReading(const StoredObject& stored, const TypedValue& reading, bool& migrated)
{
    auto value = reading;
    for (const auto& field : model::fieldDescriptors(stored.family))
    {
        if (stored.absent.contains(field.id))
        {
            continue; // The writer did not type the field: this reader's reading stands.
        }
        if (field.kind == FieldKind::Scalar)
        {
            const auto written = scalarOf(stored.value, field);
            const auto read = scalarOf(reading, field);
            if (const auto base = stored.scalarBase.find(field.id); base != stored.scalarBase.end())
            {
                if (!model::sameValue(base->second, read))
                {
                    return std::nullopt;
                }
                setScalar(value, field, written);
            }
            else if (!model::sameValue(written, read))
            {
                migrated = true;
            }
            continue;
        }
        const auto written = frameElements(stored.value);
        const auto read = frameElements(reading);
        if (!stored.framesEdited)
        {
            migrated =
                migrated || !std::ranges::equal(written,
                                                read,
                                                [](const auto& left, const auto& right)
                                                { return left.first == right.first && model::sameValue(left.second, right.second); });
            continue;
        }
        for (const auto& [frame, base] : stored.frameBase)
        {
            const auto now = elementAt(reading, frame);
            if (absent(base) != absent(now) || (!absent(base) && !model::sameValue(base, now)))
            {
                return std::nullopt;
            }
        }
        std::set<std::int32_t> held;
        for (const auto& [frame, element] : written)
        {
            held.insert(frame);
            const auto now = elementAt(reading, frame);
            if (!stored.frameBase.contains(frame) && (absent(now) || !model::sameValue(element, now)))
            {
                return std::nullopt; // The reader reads an unedited frame differently.
            }
            std::optional<osp::NodeId> node;
            if (stored.boundFrames.contains(frame))
            {
                const auto parts = elementParts(now);
                if (!parts || !parts->node)
                {
                    return std::nullopt;
                }
                node = parts->node;
            }
            setElement(value, frame, withNode(element, stored.family, node));
        }
        for (const auto& [frame, element] : read)
        {
            if (held.contains(frame))
            {
                continue;
            }
            if (!stored.frameBase.contains(frame))
            {
                return std::nullopt; // The reader reads a frame the writer neither read nor deleted.
            }
            setElement(value, frame, CommandValue{}); // Deleted: the tombstone stays.
        }
    }
    return value;
}

// The baseline.

std::string decodeXml(const QJsonValue& encoded)
{
    require(encoded.isString(), "the baseline's XML is not Base64 text.");
    const auto content = encoded.toString();
    constexpr auto MAX_ENCODED_SIZE = (static_cast<qsizetype>(MAX_TRACKER_XML_BYTES) + 2) / 3 * 4;
    require(content.size() <= MAX_ENCODED_SIZE, "the baseline exceeds the Tracker XML size limit.");
    const auto bytes = QByteArray::fromBase64Encoding(content.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    // Canonical ASCII Base64 only: no ignored characters and no non-Latin substitutions.
    require(static_cast<bool>(bytes) && QString::fromLatin1(bytes.decoded.toBase64()) == content,
            "the baseline's XML is not canonical Base64.");
    return bytes.decoded.toStdString();
}

std::string memberXml(const TrackerArchive& archive, const std::string& member)
{
    QFile original(archive.projectPath(QString::fromStdString(member)));
    require(original.open(QIODevice::ReadOnly) && original.size() <= static_cast<qint64>(MAX_TRACKER_XML_BYTES),
            "the baseline's archive member cannot be read within the Tracker XML size limit.");
    const auto bytes = original.read(static_cast<qint64>(MAX_TRACKER_XML_BYTES) + 1);
    require(bytes.size() <= static_cast<qsizetype>(MAX_TRACKER_XML_BYTES),
            "the baseline's archive member exceeds the Tracker XML size limit.");
    return bytes.toStdString();
}

std::shared_ptr<const osp::Source> parseBaseline(const std::string& xml)
{
    try
    {
        return detail::parseTrackerXml(xml);
    }
    catch (const ProjectError& error)
    {
        // The typed document needs a parsed baseline, so bytes this reader cannot parse cannot be kept as a source.
        throw ProjectError(std::string("The copy of the original Tracker file kept in this MoTrack project can no longer be read (") +
                           error.what() +
                           ") Open the project with the MoTrack version that saved it, or import the original Tracker file again.");
    }
}

// Media.

QJsonObject writeMedia(const WorkspaceDocument& document)
{
    QJsonArray references;
    for (const auto& reference : document.project.media().references)
    {
        references.append(text(reference));
    }
    QJsonArray frameTimes;
    for (const auto time : document.movieFrameTimes)
    {
        if (!std::isfinite(time))
        {
            throw ProjectError("This project cannot be saved: a movie frame time is not finite.");
        }
        frameTimes.append(time);
    }
    // The time base describes the frame times, so it is written only with them, and the precision only with it.
    const auto& timeBase = document.movieTimeBase;
    const bool writeTimeBase = timeBase.known() && !document.movieFrameTimes.empty();
    const bool writePrecision = writeTimeBase && timeBase.precisionKnown();
    const auto count = document.project.media().sourceFrameCount;
    return {
        {"references", references},
        {"sourceFrameCount", count ? QJsonValue(*count) : QJsonValue(QJsonValue::Null)},
        {"movie", document.movie},
        {"displayOrientation", document.useDisplayOrientation},
        {"alignMovieToClip", document.alignMovieToClip},
        {"archive", text(document.archiveReference)},
        {"embeddedArchive", static_cast<bool>(document.archivePayload)},
        {"archiveMember", document.archiveMember ? QJsonValue(text(*document.archiveMember)) : QJsonValue(QJsonValue::Null)},
        {"movieFrameTimes", frameTimes},
        {"movieTimeBase", writeTimeBase ? QJsonValue(QJsonArray{timeBase.numerator, timeBase.denominator}) : QJsonValue(QJsonValue::Null)},
        {"movieTimestampPrecision",
         writePrecision ? QJsonValue(QJsonArray{timeBase.precisionNumerator, timeBase.precisionDenominator})
                        : QJsonValue(QJsonValue::Null)}};
}

/// The media fields except the archive association, which the baseline needs first.
void readMedia(const QJsonObject& media, WorkspaceDocument& document, model::MediaExtension& extension)
{
    for (const auto& reference : readArray(media.value("references"), "the media references are not a list."))
    {
        extension.references.push_back(readString(reference, "a media reference is not a string."));
    }
    if (const auto count = media.value("sourceFrameCount"); !count.isNull())
    {
        extension.sourceFrameCount = readInteger(count, 1, "the source frame count is invalid.");
    }
    document.movie = readBool(media.value("movie"), "the movie flag is invalid.");
    document.useDisplayOrientation = readBool(media.value("displayOrientation"), "the display orientation flag is invalid.");
    document.alignMovieToClip = readBool(media.value("alignMovieToClip"), "the movie alignment flag is invalid.");
    document.archiveReference = readString(media.value("archive"), "the archive reference is not a string.");
    for (const auto& entry : readArray(media.value("movieFrameTimes"), "the movie frame times are not a list."))
    {
        const auto time = readDouble(entry, true, "a movie frame time is invalid.");
        require(entry.isDouble() && (document.movieFrameTimes.empty() ? time == 0.0 : time > document.movieFrameTimes.back()),
                "the movie frame times do not start at zero and increase.");
        document.movieFrameTimes.push_back(time);
    }
    if (const auto timeBase = media.value("movieTimeBase"); !timeBase.isNull())
    {
        const auto parts = readArray(timeBase, "the movie time base is invalid.");
        require(parts.size() == 2 && !document.movieFrameTimes.empty(), "the movie time base is invalid.");
        document.movieTimeBase = {.numerator = readInteger(parts.at(0), 1, "the movie time base is invalid."),
                                  .denominator = readInteger(parts.at(1), 1, "the movie time base is invalid.")};
    }
    if (const auto precision = media.value("movieTimestampPrecision"); !precision.isNull())
    {
        const auto parts = readArray(precision, "the movie timestamp precision is invalid.");
        require(parts.size() == 2, "the movie timestamp precision is invalid.");
        auto& timeBase = document.movieTimeBase;
        timeBase.precisionNumerator = readInteger(parts.at(0), 1, "the movie timestamp precision is invalid.");
        timeBase.precisionDenominator = readInteger(parts.at(1), 1, "the movie timestamp precision is invalid.");
        // As inferred, the precision is at least the tick and at most max(tick, 1 ms); each product is below 2^62.
        const auto precisionTimesDenominator = std::int64_t{timeBase.precisionNumerator} * timeBase.denominator;
        const auto tickTimesPrecisionDenominator = std::int64_t{timeBase.numerator} * timeBase.precisionDenominator;
        require(timeBase.known() && precisionTimesDenominator >= tickTimesPrecisionDenominator &&
                    (precisionTimesDenominator == tickTimesPrecisionDenominator ||
                     std::int64_t{timeBase.precisionNumerator} * 1000 <= timeBase.precisionDenominator),
                "the movie timestamp precision is invalid.");
    }
}

// Decoding.

struct Body
{
    std::vector<Entry> entries;
    std::unordered_map<ObjectId, StoredObject> state;
    std::uint64_t nextObjectId = 1;
    std::uint64_t countdownLowWater = model::COUNTDOWN_START;
    std::uint32_t readerRevision = 0;
    model::MediaExtension media;
    /// The withheld tracks and their names, if the file still holds them. They have no state any more.
    std::unordered_map<ObjectId, std::optional<std::string>> withheld;
};

/// The identity rules of a body, which hold whatever the reader: an identity is used once, lies in the range it was
/// allocated from, and a singleton comes from the countdown.
void requireIdentities(const Body& body)
{
    // Only the metadata size bounds the objects, so each state finds its object without a search.
    std::unordered_map<ObjectId, const Entry*> entries;
    entries.reserve(body.entries.size());
    for (const auto& entry : body.entries)
    {
        require(entries.emplace(entry.id, &entry).second, "an object identity is used twice.");
        require(entry.range == AllocationRange::Counter ? entry.id.value < body.nextObjectId : entry.id.value >= body.countdownLowWater,
                "an object identity lies outside its allocation range.");
        require(entry.role == Role::Track || entry.range == AllocationRange::Countdown,
                "an object that is not a track holds a counter identity.");
        require(entry.path || entry.state == ObjectState::Live, "a removed object has no baseline path.");
        require(!entry.label || !entry.path, "an object bound to the baseline stores a label.");
    }
    for (const auto& entry : body.entries)
    {
        // The class cannot decide this: an object that the import cannot present is Unknown whatever its class. A typed
        // object without a state has lost it (resolveMissing).
        require(entry.typed || !body.state.contains(entry.id), "an object that is not typed has a state.");
    }
    for (const auto& [id, stored] : body.state)
    {
        const auto found = entries.find(id);
        require(found != entries.end(), "a typed state names no object.");
        const auto* entry = found->second;
        require(!entry->label, "a typed object stores a label.");
        if (!entry->path)
        {
            require(!stored.edited() && stored.boundFrames.empty(), "an object without a baseline path records baseline readings.");
        }
    }
}

// Missing data (docs/native-format.md, "Missing data").

/// One entry of `missing`, as stored.
struct MissingRecord
{
    ObjectId object{};
    std::string className;
    std::vector<std::string> fields; ///< Empty for a withheld or removed track that has lost everything.
    bool withheld = false;
    bool removed = false;
    std::optional<StoredObject> kept;
};

std::vector<std::string> readMissingFields(const QJsonValue& input)
{
    std::vector<std::string> fields;
    for (const auto& entry : readArray(input, "the missing fields are not a list."))
    {
        fields.push_back(readString(entry, "a missing field is not a string."));
        require(fields.size() == 1 || fields[fields.size() - 2] < fields.back(), "the missing fields are not in ascending order.");
    }
    require(!fields.empty(), "a record of missing data names no field.");
    return fields;
}

std::vector<MissingRecord> readMissing(const QJsonValue& input, const detail::NativeReader& reader)
{
    std::vector<MissingRecord> records;
    const auto entries = readArray(input, "the missing data is not a list.");
    require(!entries.isEmpty(), "the list of missing data is empty.");
    for (const auto& entry : entries)
    {
        const auto object = readObject(entry, "a record of missing data is not an object.");
        requireKeys(object,
                    {QLatin1StringView("object"),
                     QLatin1StringView("class"),
                     QLatin1StringView("fields"),
                     QLatin1StringView("withheld"),
                     QLatin1StringView("removed")},
                    "a record of missing data");
        require(int{object.contains("fields")} + int{object.contains("withheld")} + int{object.contains("removed")} == 1,
                "a record of missing data does not have exactly one form.");
        MissingRecord record;
        record.object = ObjectId{readIdentity(object.value("object"), "a record of missing data has no valid identity.")};
        record.className = readString(object.value("class"), "a record of missing data has no class.");
        require(records.empty() || records.back().object.value < record.object.value,
                "the records of missing data are not in ascending order of their identities.");
        if (object.contains("fields"))
        {
            record.fields = readMissingFields(object.value("fields"));
            records.push_back(std::move(record));
            continue;
        }
        if (object.contains("removed"))
        {
            record.removed = true;
            const auto removed = readObject(object.value("removed"), "a removed track is not an object.");
            requireKeys(removed, {QLatin1StringView("all"), QLatin1StringView("fields")}, "a removed track");
            require(removed.contains("all") != removed.contains("fields"), "a removed track does not have exactly one form.");
            if (removed.contains("all"))
            {
                require(removed.value("all").isBool() && removed.value("all").toBool(), "a removed track that lost everything is invalid.");
            }
            else
            {
                record.fields = readMissingFields(removed.value("fields"));
            }
            records.push_back(std::move(record));
            continue;
        }
        record.withheld = true;
        const auto withheld = readObject(object.value("withheld"), "a withheld track is not an object.");
        requireKeys(withheld, {QLatin1StringView("all"), QLatin1StringView("fields"), QLatin1StringView("kept")}, "a withheld track");
        require(withheld.contains("all") != withheld.contains("fields"), "a withheld track does not have exactly one form.");
        if (withheld.contains("all"))
        {
            require(withheld.value("all").isBool() && withheld.value("all").toBool() && !withheld.contains("kept"),
                    "a withheld track that lost everything keeps something.");
        }
        else
        {
            record.fields = readMissingFields(withheld.value("fields"));
            if (withheld.contains("kept"))
            {
                record.kept = readState(withheld.value("kept"), reader);
            }
        }
        records.push_back(std::move(record));
    }
    return records;
}

/// The family of a track class that can be typed, or Unknown for any other class.
Family trackFamily(std::string_view className)
{
    return className == tracker::POINT_MASS_CLASS ? Family::PointMass
           : className == tracker::VECTOR_CLASS   ? Family::Vector
                                                  : Family::Unknown;
}

std::optional<std::string> trackName(const TypedValue& value)
{
    if (const auto* mass = std::get_if<model::PointMassState>(&value); mass != nullptr && mass->name)
    {
        return *mass->name;
    }
    if (const auto* vector = std::get_if<model::VectorState>(&value); vector != nullptr && vector->name)
    {
        return *vector->name;
    }
    return std::nullopt;
}

MissingData missingData(const Entry& entry)
{
    return {.object = entry.id, .className = entry.className, .name = {}, .withheld = false, .removed = false, .fields = {}, .kept = {}};
}

void addMissing(MissingData& data, Family family, std::string_view field, bool foundNow)
{
    data.fields.push_back({.id = std::string(field), .kind = missingKind(family, field), .foundNow = foundNow});
}

/// The state of a track that will be withheld, without the fields that have no value.
QJsonObject keptState(const StoredObject& stored)
{
    auto fields = stored.json.value("fields").toObject();
    for (const auto& field : stored.lost)
    {
        fields.remove(text(field));
    }
    auto kept = stored.json;
    kept.insert("fields", fields);
    return kept;
}

/// A track that the file lists as withheld. What it lost since then is added.
MissingData withheldBefore(const Entry& entry, const MissingRecord& record, const detail::NativeReader& reader)
{
    require(entry.role == Role::Track && entry.state == ObjectState::Live && !entry.typed && !entry.path && !entry.label,
            "a withheld object is not an unbound, live track without typed state.");
    const auto family = trackFamily(entry.className);
    require(entry.className == record.className && family != Family::Unknown, "a withheld track has another class than its record.");
    auto data = missingData(entry);
    data.withheld = true;
    if (!record.kept)
    {
        // Either it had lost everything, or it has lost what was kept.
        data.fields = {{.id = {}, .kind = MissingKind::WholeObject, .foundNow = !record.fields.empty()}};
        return data;
    }
    require(record.kept->family == family && record.kept->lost.empty(), "what a withheld track keeps contradicts its record.");
    for (const auto& field : record.fields)
    {
        // Not a required field of the family, or one that is kept too.
        require(reader.requiresField(family, field) && record.kept->missing.contains(field),
                "a withheld track lists the field \"" + field + "\", which it keeps or does not have.");
    }
    for (const auto& field : record.kept->missing)
    {
        addMissing(data, family, field, std::ranges::find(record.fields, field) == record.fields.end());
    }
    data.kept = record.kept->json;
    data.name = trackName(record.kept->value).value_or(std::string{});
    return data;
}

/// Finds what the file lost before anything uses its values: what it lists, and what is missing from it. Tracks that
/// cannot be shown without it leave the typed state and are withheld. Throws MissingDataError, with all that it found,
/// when the file cannot be opened without what it lost.
std::vector<MissingData>
resolveMissing(Body& body, Associations associations, const std::vector<MissingRecord>& records, const detail::NativeReader& reader)
{
    require(records.empty() || associations != Associations::Known, "missing data is listed with known associations.");
    std::unordered_map<ObjectId, const MissingRecord*> unused;
    for (const auto& record : records)
    {
        unused.emplace(record.object, &record);
    }
    std::vector<MissingData> result;
    std::vector<MissingData> refused;
    for (const auto& entry : body.entries)
    {
        const auto listed = unused.find(entry.id);
        const auto* record = listed == unused.end() ? nullptr : listed->second;
        if (record != nullptr)
        {
            unused.erase(listed);
        }
        require(record == nullptr || !record->removed, "a record of a removed track names an object of the document.");
        if (record != nullptr && record->withheld)
        {
            auto data = withheldBefore(entry, *record, reader);
            // The name can be empty and still be saved, so it is asked for again.
            body.withheld.emplace(entry.id, record->kept ? trackName(record->kept->value) : std::nullopt);
            result.push_back(std::move(data));
            continue;
        }
        require(record == nullptr || (entry.typed && entry.className == record->className),
                "a record of missing data names another kind of object.");
        if (!entry.typed)
        {
            continue;
        }
        auto data = missingData(entry);
        const auto found = body.state.find(entry.id);
        if (found == body.state.end())
        {
            data.fields = {{.id = {}, .kind = MissingKind::WholeObject, .foundNow = true}};
            if (entry.role != Role::Track || trackFamily(entry.className) == Family::Unknown)
            {
                refused.push_back(std::move(data));
                continue;
            }
            if (entry.state == ObjectState::Removed)
            {
                data.removed = true;
                result.push_back(std::move(data));
                continue;
            }
            data.withheld = true;
            body.withheld.emplace(entry.id, std::nullopt);
            result.push_back(std::move(data));
            continue;
        }
        const auto& stored = found->second;
        const auto& fields = record != nullptr ? record->fields : std::vector<std::string>{};
        for (const auto& field : fields)
        {
            require(isShownWithout(stored.family, field) && reader.requiresField(stored.family, field),
                    "a record of missing data lists the field \"" + field + "\", which its object cannot be shown without.");
        }
        for (const auto& field : stored.lost)
        {
            require(std::ranges::find(fields, field) != fields.end(), "a field is marked as lost and not listed.");
        }
        if (fields.empty() && stored.missing.empty())
        {
            continue;
        }
        const auto family = stored.family;
        const auto name = trackName(stored.value);
        data.name = name.value_or(std::string{});
        const bool shown = std::ranges::all_of(stored.missing, [family](const auto& field) { return isShownWithout(family, field); });
        // Results can need any field of a track but its name. Its key frames say which marks were placed by hand, and an
        // edit without them would count every mark as placed by hand.
        // The role and the class contradict each other in no file that MoTrack wrote. Such a file is refused, and checking
        // the role here only makes its error list what is missing.
        const bool withhold =
            !shown && entry.role == Role::Track && entry.state == ObjectState::Live && trackFamily(entry.className) == family;
        std::set<std::string, std::less<>> all = stored.missing;
        if (withhold)
        {
            all.insert(stored.lost.begin(), stored.lost.end());
        }
        else
        {
            all.insert(fields.begin(), fields.end());
        }
        for (const auto& field : all)
        {
            addMissing(data, family, field, stored.missing.contains(field));
        }
        if (withhold)
        {
            data.withheld = true;
            data.kept = keptState(stored);
            body.withheld.emplace(entry.id, name);
            body.state.erase(found);
            result.push_back(std::move(data));
            continue;
        }
        if (entry.state == ObjectState::Removed)
        {
            // Opening unbinds the document, so the track leaves it like every removed one, and nothing uses its state.
            const bool track = entry.role == Role::Track && trackFamily(entry.className) == family;
            data.removed = track;
            (track ? result : refused).push_back(std::move(data));
            continue;
        }
        (shown ? result : refused).push_back(std::move(data));
    }
    for (const auto& [id, record] : unused)
    {
        // A track whose data was already damaged when it had been removed, or one that was shown without its name and
        // removed later. The project still lost data.
        const bool issued = id.value < body.nextObjectId || id.value >= body.countdownLowWater;
        const auto family = trackFamily(record->className);
        require(!record->withheld && issued && family != Family::Unknown &&
                    (record->removed || record->fields == std::vector<std::string>{"name"}),
                "a record of missing data names no object.");
        // Only opening a file with known associations finds such a track, and that makes them stale.
        require(!record->removed || associations == Associations::Stale, "a removed track is listed without stale associations.");
        MissingData data{.object = id,
                         .className = record->className,
                         .name = {},
                         .withheld = false,
                         .removed = record->removed,
                         .fields = {},
                         .kept = {}};
        for (const auto& field : record->fields)
        {
            require(reader.requiresField(family, field), "a removed track lists the field \"" + field + "\", which it does not have.");
            addMissing(data, family, field, false);
        }
        if (record->fields.empty())
        {
            data.fields = {{.id = {}, .kind = MissingKind::WholeObject, .foundNow = false}};
        }
        result.push_back(std::move(data));
    }
    if (!refused.empty())
    {
        std::ranges::sort(refused, {}, [](const MissingData& data) { return data.object.value; });
        throw MissingDataError(std::move(refused));
    }
    std::ranges::sort(result, {}, [](const MissingData& data) { return data.object.value; });
    return result;
}

QJsonObject writeMissing(const MissingData& data)
{
    QJsonObject record{{"object", writeIdentity(data.object.value)}, {"class", text(data.className)}};
    QJsonArray fields;
    for (const auto& field : data.fields)
    {
        fields.append(text(field.id));
    }
    if (data.removed)
    {
        const bool all = data.fields.size() == 1 && data.fields.front().kind == MissingKind::WholeObject;
        record.insert("removed", all ? QJsonObject{{"all", true}} : QJsonObject{{"fields", fields}});
    }
    else if (!data.withheld)
    {
        record.insert("fields", fields);
    }
    else if (data.kept.isEmpty())
    {
        record.insert("withheld", QJsonObject{{"all", true}});
    }
    else
    {
        record.insert("withheld", QJsonObject{{"fields", fields}, {"kept", data.kept}});
    }
    return record;
}

/// Writes the listed fields that still have no value as lost. An unsaved value looks the same in memory, so only the
/// list can tell them apart.
void markLost(QJsonObject& state, const MissingData& data)
{
    static const QJsonObject unsaved{{"value", QJsonObject{{"unread", "missing"}}}};
    auto fields = state.value("fields").toObject();
    for (const auto& field : data.fields)
    {
        if (const auto id = text(field.id); fields.value(id).toObject() == unsaved)
        {
            fields.insert(id, QJsonObject{{"lost", true}});
        }
    }
    state.insert("fields", fields);
}

/// Whether two lists of missing data are saved alike.
bool sameMissing(const std::vector<MissingData>& left, const std::vector<MissingData>& right)
{
    return std::ranges::equal(left, right, [](const auto& a, const auto& b) { return writeMissing(a) == writeMissing(b); });
}

std::shared_ptr<const TypedValue> shared(TypedValue value)
{
    return std::make_shared<const TypedValue>(std::move(value));
}

ObjectSlot slotOf(const Entry& entry, std::optional<osp::NodeId> binding, std::shared_ptr<const TypedValue> value)
{
    return {.id = entry.id,
            .range = entry.range,
            .role = entry.role,
            .className = entry.className,
            .binding = binding,
            .state = entry.state,
            .value = std::move(value)};
}

/// The objects as stored, without bindings: what a document without known associations holds, and what a document
/// whose bindings do not hold falls back to. With `unbind`, entries that were bound are converted: a typed object keeps
/// every stored value (a panel as the labels it showed while bound), an Unknown track becomes a class-only placeholder,
/// and removed objects and Unknown singletons, which exist only as baseline nodes, leave the document.
std::vector<ObjectSlot> storedObjects(const Body& body, bool unbind)
{
    std::vector<ObjectSlot> objects;
    for (const auto& entry : body.entries)
    {
        const bool bound = entry.path.has_value();
        require(!bound || unbind, "an object has a baseline path although the associations are not known.");
        const auto stored = body.state.find(entry.id);
        if (bound && entry.state == ObjectState::Removed)
        {
            continue;
        }
        if (const auto withheld = body.withheld.find(entry.id); withheld != body.withheld.end())
        {
            objects.push_back(slotOf(entry, std::nullopt, shared(model::UnknownState{.label = withheld->second, .withheld = true})));
            continue;
        }
        if (stored != body.state.end())
        {
            auto value = stored->second.value;
            if (bound)
            {
                if (const auto* panel = std::get_if<model::PanelState>(&value))
                {
                    value = nativeOnlyPanel(*panel);
                }
            }
            objects.push_back(slotOf(entry, std::nullopt, shared(std::move(value))));
        }
        else if (!bound)
        {
            objects.push_back(slotOf(entry, std::nullopt, shared(model::UnknownState{.label = entry.label})));
        }
        else if (entry.role == Role::Track && !entry.className.empty())
        {
            // A bound track without a class is listed among no unsupported types; a placeholder without one would be.
            objects.push_back(slotOf(entry, std::nullopt, shared(model::UnknownState{})));
        }
    }
    return objects;
}

struct Binding
{
    std::vector<ObjectSlot> objects;
    bool migrated = false;
};

/// The objects bound to the baseline as `reader` reads it, or nothing when the stored bindings do not hold with it.
std::optional<Binding> boundObjects(const Body& body, const osp::Source& source, const model::TrackerDocument& reading, bool sameRevision)
{
    std::unordered_map<std::size_t, const ObjectSlot*> readings;
    for (const auto& object : reading.objects())
    {
        if (object.binding)
        {
            readings.emplace(static_cast<std::size_t>(std::to_underlying(*object.binding)), &object);
        }
    }
    Binding result;
    for (const auto& entry : body.entries)
    {
        const auto stored = body.state.find(entry.id);
        const auto* state = stored == body.state.end() ? nullptr : &stored->second;
        if (!entry.path)
        {
            result.objects.push_back(
                slotOf(entry, std::nullopt, shared(state ? state->value : TypedValue(model::UnknownState{.label = entry.label}))));
            continue;
        }
        const auto node = resolvePath(source, *entry.path);
        const auto found = node ? readings.find(static_cast<std::size_t>(std::to_underlying(*node))) : readings.end();
        if (found == readings.end())
        {
            return std::nullopt; // No object there, or one already bound.
        }
        const auto& read = *found->second;
        readings.erase(found);
        if (read.className != entry.className || read.role != entry.role)
        {
            return std::nullopt;
        }
        std::optional<TypedValue> value;
        if (state == nullptr)
        {
            // An object the writer did not type takes the current reading, with the identity it has.
            value = *read.value;
        }
        else if (entry.state == ObjectState::Removed)
        {
            // Nothing reads a removed object's value; it follows the reader unless the stored one still binds.
            value = sameRevision && state->family == read.family() ? boundAsWritten(*state, *read.value) : std::nullopt;
            value = value ? std::move(value) : std::optional(*read.value);
        }
        else if (state->family != read.family())
        {
            // This reader does not type the object as the writer did. Unedited, it follows the reader.
            if (sameRevision || state->edited())
            {
                return std::nullopt;
            }
            value = *read.value;
            result.migrated = true;
        }
        else
        {
            value = sameRevision ? boundAsWritten(*state, *read.value) : mergedWithReading(*state, *read.value, result.migrated);
        }
        if (!value)
        {
            return std::nullopt;
        }
        result.objects.push_back(slotOf(entry, node, shared(std::move(*value))));
    }
    if (!readings.empty())
    {
        return std::nullopt; // An addressable object of the baseline has no entry.
    }
    return result;
}

model::TrackerDocument assembled(model::DocumentParts parts)
{
    auto document = model::TrackerDocument::assemble(std::move(parts));
    if (!document)
    {
        invalid(document.error().message);
    }
    return std::move(*document);
}

/// The bindings of native versions 4-6 among stale bindings, when they are well formed.
std::optional<std::vector<TrackSourceBinding>> readTrackOrdinals(const QJsonValue& staleBindings)
{
    const auto ordinals = staleBindings.toObject().value("trackOrdinals");
    if (!ordinals.isArray())
    {
        return std::nullopt;
    }
    std::vector<TrackSourceBinding> result;
    for (const auto& entry : ordinals.toArray())
    {
        const auto binding = entry.toObject();
        const auto kind = binding.value("kind").toString();
        const auto index = binding.value("sourceIndex").toDouble(-1.0);
        const auto id = binding.value("trackId").toString().toStdString();
        std::uint64_t trackId = 0;
        const auto parsed = std::from_chars(id.data(), id.data() + id.size(), trackId);
        if ((kind != QLatin1StringView("pointMass") && kind != QLatin1StringView("vector")) || index < 0.0 || index != std::floor(index) ||
            index > static_cast<double>(std::numeric_limits<std::int32_t>::max()) || parsed.ec != std::errc{} ||
            parsed.ptr != id.data() + id.size() || trackId == 0)
        {
            return std::nullopt;
        }
        result.push_back({.trackId = trackId,
                          .sourceIndex = static_cast<std::size_t>(index),
                          .kind = kind == QLatin1StringView("pointMass") ? TrackKind::PointMass : TrackKind::Vector});
    }
    return result;
}

/// Whether bindings of versions 4-6 still name exactly the tracks of the document's baseline. Stale bindings are
/// ignored at run time, so ones that contradict the document, or a baseline the legacy import refuses, only say no.
bool namesSourceTracks(const std::vector<TrackSourceBinding>& bindings, const model::TrackerDocument& document)
{
    try
    {
        return detail::trackerBindingsMatch(bindings, legacyProject(document), detail::importTracker(document.baseline()));
    }
    catch (const ProjectError&)
    {
        return false;
    }
}

/// What a document stores as `staleBindings`: the bindings B1's writers still take, else the ones it keeps verbatim.
QJsonValue storedStaleBindings(const WorkspaceDocument& document)
{
    return document.trackerBindingsKept ? QJsonValue(detail::staleTrackOrdinals(*document.trackerBindingsKept)) : document.staleBindings;
}

bool sameSlot(const ObjectSlot& left, const ObjectSlot& right)
{
    if (left.id != right.id || left.range != right.range || left.role != right.role || left.className != right.className ||
        left.binding != right.binding || left.state != right.state || left.family() != right.family())
    {
        return false;
    }
    if (left.value == right.value)
    {
        return true;
    }
    if (const auto* unknown = std::get_if<model::UnknownState>(left.value.get()))
    {
        return *unknown == std::get<model::UnknownState>(*right.value);
    }
    for (const auto& field : model::fieldDescriptors(left.family()))
    {
        if (field.kind == FieldKind::Scalar)
        {
            if (!model::sameValue(scalarOf(*left.value, field), scalarOf(*right.value, field)))
            {
                return false;
            }
            continue;
        }
        const auto same = [](const auto& a, const auto& b)
        {
            return a.first == b.first && model::sameValue(a.second, b.second) && nodeOf(a.second) == nodeOf(b.second);
        };
        if (!std::ranges::equal(frameElements(*left.value), frameElements(*right.value), same))
        {
            return false;
        }
    }
    return true;
}

} // namespace

QJsonObject detail::staleTrackOrdinals(const std::vector<TrackSourceBinding>& bindings)
{
    QJsonArray result;
    for (const auto& binding : bindings)
    {
        result.append(QJsonObject{{"trackId", writeIdentity(binding.trackId)},
                                  {"sourceIndex", static_cast<qint64>(binding.sourceIndex)},
                                  {"kind", binding.kind == TrackKind::PointMass ? "pointMass" : "vector"}});
    }
    return {{"trackOrdinals", result}};
}

bool detail::isFirstVersion7Field(Family family, std::string_view field)
{
    // Written out on purpose, not taken from the descriptors: a field they gain later is not in earlier files.
    static constexpr std::array PANEL{std::string_view("semantic_version"),
                                      std::string_view("description"),
                                      std::string_view("time_unit"),
                                      std::string_view("length_unit"),
                                      std::string_view("mass_unit"),
                                      std::string_view("referenceframe"),
                                      std::string_view("selectedtrack")};
    static constexpr std::array CLIP{std::string_view("video_framecount"),
                                     std::string_view("startframe"),
                                     std::string_view("stepsize"),
                                     std::string_view("stepcount"),
                                     std::string_view("starttime"),
                                     std::string_view("frameshift")};
    static constexpr std::array VIDEO{std::string_view("paths"), std::string_view("path"), std::string_view("delta_t")};
    static constexpr std::array CLIP_CONTROL{
        std::string_view("rate"), std::string_view("delta_t"), std::string_view("frame"), std::string_view("looping")};
    static constexpr std::array COORDINATES{std::string_view("fixedorigin"),
                                            std::string_view("fixedangle"),
                                            std::string_view("fixedscale"),
                                            std::string_view("locked"),
                                            std::string_view("framedata")};
    static constexpr std::array POINT_MASS{
        std::string_view("mass"), std::string_view("name"), std::string_view("framedata"), std::string_view("keyFrames")};
    static constexpr std::array VECTOR{std::string_view("name"), std::string_view("framedata")};
    const auto stored = [field](const auto& fields)
    {
        return std::ranges::find(fields, field) != fields.end();
    };
    switch (family)
    {
    case Family::Panel:
        return stored(PANEL);
    case Family::Clip:
        return stored(CLIP);
    case Family::Video:
        return stored(VIDEO);
    case Family::ClipControl:
        return stored(CLIP_CONTROL);
    case Family::Coordinates:
        return stored(COORDINATES);
    case Family::PointMass:
        return stored(POINT_MASS);
    case Family::Vector:
        return stored(VECTOR);
    case Family::Unknown:
        return false;
    }
    return false;
}

const detail::NativeReader& detail::currentNativeReader()
{
    static const NativeReader reader{
        .revision = model::CURRENT_READER_REVISION,
        .import = [](std::shared_ptr<const osp::Source> source) -> std::expected<model::TrackerDocument, model::DocumentError>
        {
            // The typed import refuses these too, in English; give B1's translated message (#315).
            if (const auto panel = tracker::loadPanel(*source); panel.className == tracker::TRACKER_PANEL_CLASS)
            {
                if (const auto problem = tracker::findUnloadable(*source, panel))
                {
                    return std::unexpected(model::DocumentError{.message = detail::unloadableMessage(*problem)});
                }
            }
            return model::TrackerDocument::importBaseline(std::move(source));
        }};
    return reader;
}

bool detail::sameTypedState(const model::TrackerDocument& left, const model::TrackerDocument& right)
{
    const auto& a = left.parts();
    const auto& b = right.parts();
    const bool sameBaseline = a.baseline == b.baseline || (a.baseline && b.baseline && a.baseline->bytes() == b.baseline->bytes());
    return sameBaseline && a.associations == b.associations && a.readerRevision == b.readerRevision && a.nextObjectId == b.nextObjectId &&
           a.countdownLowWater == b.countdownLowWater && a.media == b.media && std::ranges::equal(a.objects, b.objects, sameSlot);
}

QByteArray detail::nativeJson(const QJsonObject& object)
{
    requireWorkspaceJsonDepth(object);
    auto bytes = QJsonDocument(object).toJson(QJsonDocument::Compact);
    // Non-ASCII text is written as it is, only ever inside a string, and no other character's bytes contain these.
    bytes.replace(QByteArrayView("\xEF\xBB\xBF"), QByteArrayView("\\ufeff"));
    return bytes;
}

bool detail::foundDamage(const WorkspaceDocument& document)
{
    return document.verification == Verification::FoundUnverified ||
           std::ranges::any_of(document.missingData,
                               [](const MissingData& data) { return std::ranges::any_of(data.fields, &MissingField::foundNow); });
}

bool detail::sameNativeDocument(const WorkspaceDocument& left, const WorkspaceDocument& right)
{
    // Member identities are NFC (#308); a document may still hold the spelling it was given.
    const auto member = [](const WorkspaceDocument& document)
    {
        return document.archiveMember ? std::optional(archiveMemberKey(*document.archiveMember)) : std::nullopt;
    };
    const auto& a = left.movieTimeBase;
    const auto& b = right.movieTimeBase;
    // The time base is stored with the frame times it describes, and the precision with the time base.
    const bool stored = !left.movieFrameTimes.empty();
    const bool sameTimeBase =
        !stored ||
        (a.known() == b.known() &&
         (!a.known() ||
          (a.numerator == b.numerator && a.denominator == b.denominator && a.precisionKnown() == b.precisionKnown() &&
           (!a.precisionKnown() || (a.precisionNumerator == b.precisionNumerator && a.precisionDenominator == b.precisionDenominator)))));
    return sameTypedState(left.project, right.project) && left.movieFrameTimes == right.movieFrameTimes && sameTimeBase &&
           left.movie == right.movie && left.useDisplayOrientation == right.useDisplayOrientation &&
           left.alignMovieToClip == right.alignMovieToClip && left.archiveReference == right.archiveReference &&
           left.archivePayload == right.archivePayload && member(left) == member(right) &&
           storedStaleBindings(left) == storedStaleBindings(right) && left.nativeExtensions == right.nativeExtensions &&
           sameMissing(left.missingData, right.missingData) &&
           // Found now or listed: both are saved alike.
           (left.verification == Verification::Verified) == (right.verification == Verification::Verified);
}

QJsonObject detail::encodeNativeDocument(const WorkspaceDocument& document, const NativeReader& reader)
{
    validateDocumentArchive(document);
    const auto& project = document.project;
    const auto& baseline = project.baseline();
    if (document.trackerBindingsKept)
    {
        // B1's writers still take these bindings, so they must name the source's tracks completely and agree with the
        // document's identities, as the version-5 writer required before it stored them.
        if (const auto view = trackerSourceView(document))
        {
            validateTrackerSource(*view, legacyProject(project));
        }
    }
    const bool known = project.associations() == Associations::Known;
    std::unordered_map<ObjectId, const MissingData*> missing;
    for (const auto& data : document.missingData)
    {
        missing.emplace(data.object, &data);
    }
    if (known && hasDamage(document))
    {
        throw ProjectError("This project cannot be saved: it is damaged, and its values could be taken from its Tracker source.");
    }
    // The writer's reading of the baseline, which the edited fields of bound objects record.
    std::unordered_map<std::size_t, std::shared_ptr<const TypedValue>> readings;
    if (known)
    {
        const auto reading = reader.import(baseline);
        if (!reading)
        {
            throw ProjectError("This project cannot be saved: its Tracker source can no longer be read (" + reading.error().message + ")");
        }
        for (const auto& object : reading->objects())
        {
            if (object.binding)
            {
                readings.emplace(static_cast<std::size_t>(std::to_underlying(*object.binding)), object.value);
            }
        }
    }
    QJsonArray objects;
    QJsonObject state;
    std::size_t withheldWritten = 0;
    for (const auto& object : project.objects())
    {
        const auto* unknown = std::get_if<model::UnknownState>(object.value.get());
        const bool withheld = unknown != nullptr && unknown->withheld;
        const auto found = missing.find(object.id);
        const auto* data = found == missing.end() ? nullptr : found->second;
        if (withheld != (data != nullptr && data->withheld) || (data != nullptr && data->removed))
        {
            // Without its record, a withheld track would open as an ordinary unsupported one. A removed one is not here.
            throw ProjectError("This project cannot be saved: its list of lost data does not match its tracks.");
        }
        withheldWritten += withheld ? 1U : 0U;
        objects.append(writeEntry(project, object));
        if (object.family() == Family::Unknown)
        {
            continue;
        }
        const TypedValue* reading = nullptr;
        if (object.binding)
        {
            const auto found = readings.find(static_cast<std::size_t>(std::to_underlying(*object.binding)));
            // A reading of another family gives the fields nothing to compare with.
            reading = found != readings.end() && model::familyOf(*found->second) == object.family() ? found->second.get() : nullptr;
        }
        auto stored = writeState(object, reading);
        if (data != nullptr)
        {
            markLost(stored, *data);
        }
        if (object.state == ObjectState::Removed)
        {
            // Nothing edits a removed object, so it records no readings; its elements still name the nodes they hold.
            auto fields = stored.value("fields").toObject();
            for (auto field = fields.begin(); field != fields.end(); ++field)
            {
                auto entry = field.value().toObject();
                entry.remove("base");
                field.value() = entry;
            }
            stored.insert("fields", fields);
        }
        state.insert(QString::fromStdString(std::to_string(object.id.value)), stored);
    }
    if (std::cmp_not_equal(withheldWritten, std::ranges::count_if(document.missingData, &MissingData::withheld)))
    {
        throw ProjectError("This project cannot be saved: its list of lost data does not match its tracks.");
    }
    QJsonValue storedBaseline = QJsonValue::Null;
    if (baseline)
    {
        if (document.archivePayload && document.archiveMember)
        {
            // The bytes are that member of the container's payload (checked above), so they are not stored twice.
            storedBaseline = QJsonObject{{"archiveMember", text(*document.archiveMember)}};
        }
        else
        {
            const auto bytes = baseline->bytes();
            if (bytes.size() > MAX_TRACKER_XML_BYTES)
            {
                throw ProjectError("Tracker XML exceeds the supported size limit.");
            }
            storedBaseline = QJsonObject{
                {"xmlBase64", QString::fromLatin1(QByteArray::fromRawData(bytes.data(), static_cast<qsizetype>(bytes.size())).toBase64())}};
        }
    }
    QJsonObject output{{"format", "MoTrack"},
                       {"version", NATIVE_DOCUMENT_VERSION},
                       {"requires", QJsonArray{}},
                       // Known associations follow the writer's reader; any other values keep the reading they follow.
                       {"readerRevision", static_cast<qint64>(known ? reader.revision : project.readerRevision())},
                       {"nextObjectId", writeIdentity(project.nextObjectId())},
                       {"countdownLowWater", writeIdentity(project.countdownLowWater())},
                       {"baseline", storedBaseline},
                       {"associations", text(model::associationsName(project.associations()))},
                       {"objects", objects},
                       {"state", state},
                       {"media", writeMedia(document)}};
    if (project.associations() == Associations::Stale)
    {
        output.insert("staleBindings", storedStaleBindings(document));
    }
    if (!document.nativeExtensions.isEmpty())
    {
        output.insert("extensions", document.nativeExtensions);
    }
    if (document.verification != Verification::Verified)
    {
        output.insert("unverified", true);
    }
    if (!document.missingData.empty())
    {
        QJsonArray records;
        for (const auto& data : document.missingData)
        {
            records.append(writeMissing(data));
        }
        output.insert("missing", records);
    }
    return output;
}

WorkspaceDocument detail::decodeNativeDocument(const QJsonObject& input,
                                               std::shared_ptr<const TrackerArchive> archive,
                                               ChecksumResult checksum,
                                               const NativeReader& reader)
{
    require(input.value("format") == "MoTrack" && input.value("version").isDouble() &&
                input.value("version").toDouble() == NATIVE_DOCUMENT_VERSION && !input.contains("kind"),
            "not a version-7 document.");
    requireKeys(input,
                {QLatin1StringView("format"),
                 QLatin1StringView("version"),
                 QLatin1StringView("requires"),
                 QLatin1StringView("readerRevision"),
                 QLatin1StringView("nextObjectId"),
                 QLatin1StringView("countdownLowWater"),
                 QLatin1StringView("baseline"),
                 QLatin1StringView("associations"),
                 QLatin1StringView("staleBindings"),
                 QLatin1StringView("objects"),
                 QLatin1StringView("state"),
                 QLatin1StringView("media"),
                 QLatin1StringView("extensions"),
                 QLatin1StringView("missing"),
                 QLatin1StringView("unverified")},
                "the document");
    for (const auto& feature : readArray(input.value("requires"), "the required features are not a list."))
    {
        // This build implements no optional feature, so any entry names something only a newer MoTrack can keep valid.
        throw ProjectError("This project needs a newer MoTrack: it requires the feature \"" +
                           readString(feature, "a required feature is not a string.") + "\". Open it with that version.");
    }
    WorkspaceDocument result;
    Body body;
    body.readerRevision = static_cast<std::uint32_t>(readInteger(input.value("readerRevision"), 0, "the reader revision is invalid."));
    body.nextObjectId = readIdentity(input.value("nextObjectId"), "the identity counter is not a positive decimal string.");
    body.countdownLowWater =
        readIdentity(input.value("countdownLowWater"), "the countdown low-water mark is not a positive decimal string.");

    const auto media = readObject(input.value("media"), "the media fields are not an object.");
    requireKeys(media,
                {QLatin1StringView("references"),
                 QLatin1StringView("sourceFrameCount"),
                 QLatin1StringView("movie"),
                 QLatin1StringView("displayOrientation"),
                 QLatin1StringView("alignMovieToClip"),
                 QLatin1StringView("archive"),
                 QLatin1StringView("embeddedArchive"),
                 QLatin1StringView("archiveMember"),
                 QLatin1StringView("movieFrameTimes"),
                 QLatin1StringView("movieTimeBase"),
                 QLatin1StringView("movieTimestampPrecision")},
                "the media fields");
    readMedia(media, result, body.media);
    require(readBool(media.value("embeddedArchive"), "the archive flag is invalid.") == static_cast<bool>(archive),
            "the archive flag does not match the container.");
    result.archivePayload = std::move(archive);
    if (const auto member = media.value("archiveMember"); !member.isNull())
    {
        require(static_cast<bool>(result.archivePayload), "an archive member is named without an archive.");
        result.archiveMember = archiveMemberKey(readString(member, "the archive member is not a string."));
        require(!result.archiveMember->empty(), "the archive member is empty.");
    }

    const auto associationsName = readString(input.value("associations"), "the associations are invalid.");
    const auto knownAssociations = named(ASSOCIATIONS, associationsName, model::associationsName);
    if (!knownAssociations)
    {
        invalid("the associations are invalid.");
    }
    const auto associations = *knownAssociations;
    require(associations == Associations::Stale || !input.contains("staleBindings"),
            "stale bindings are stored although the associations are not stale.");
    if (associations == Associations::Stale)
    {
        const auto stale = input.value("staleBindings");
        require(stale.isNull() || stale.isObject(), "the stale bindings are neither null nor an object.");
        result.staleBindings = stale;
    }

    std::shared_ptr<const osp::Source> source;
    if (const auto baseline = input.value("baseline"); !baseline.isNull())
    {
        const auto object = readObject(baseline, "the baseline is neither null nor an object.");
        require(object.size() == 1, "the baseline does not hold exactly one form.");
        if (object.contains("archiveMember"))
        {
            const auto member =
                archiveMemberKey(readString(object.value("archiveMember"), "the baseline's archive member is not a string."));
            require(result.archivePayload && result.archiveMember == member,
                    "the baseline names an archive member that is not the document's.");
            source = parseBaseline(memberXml(*result.archivePayload, member));
        }
        else
        {
            require(object.contains("xmlBase64"), "the baseline holds an unknown form.");
            // A known member's bytes are the baseline, so a second copy could only disagree with them.
            require(!result.archiveMember, "the baseline of an archive member is stored beside the archive.");
            source = parseBaseline(decodeXml(object.value("xmlBase64")));
        }
    }
    require((associations == Associations::None) == !source, "the associations do not match the baseline.");

    for (const auto& entry : readArray(input.value("objects"), "the objects are not a list."))
    {
        body.entries.push_back(readEntry(entry));
    }
    const auto state = readObject(input.value("state"), "the typed state is not an object.");
    for (auto item = state.constBegin(); item != state.constEnd(); ++item)
    {
        const ObjectId id{readIdentity(item.key(), "a typed state's key is not an object identity.")};
        body.state.emplace(id, readState(item.value(), reader));
    }
    requireIdentities(body);
    const bool listed = input.contains("unverified");
    require(!listed || readBool(input.value("unverified"), "the record of an earlier mismatch is invalid."),
            "the record of an earlier mismatch is invalid.");
    require(!listed || associations != Associations::Known, "an earlier mismatch is listed with known associations.");
    result.verification = checksum != ChecksumResult::Matches ? Verification::FoundUnverified
                          : listed                            ? Verification::ListedUnverified
                                                              : Verification::Verified;
    // Before anything uses the values, and before an object that has lost its state could leave the document.
    result.missingData = resolveMissing(
        body, associations, input.contains("missing") ? readMissing(input.value("missing"), reader) : std::vector<MissingRecord>{}, reader);
    if (input.contains("extensions"))
    {
        result.nativeExtensions = readObject(input.value("extensions"), "the extensions are not an object.");
    }

    // What this reader makes of the baseline: its refusal is shown on every open, and known bindings bind to it.
    std::optional<model::TrackerDocument> reading;
    if (source)
    {
        if (auto imported = reader.import(source))
        {
            reading = std::move(*imported);
        }
        else
        {
            result.trackerSourceRefusal = imported.error().message;
        }
    }
    const bool sameRevision = body.readerRevision == reader.revision;
    model::DocumentParts parts{.baseline = source,
                               .associations = associations,
                               .objects = {},
                               .nextObjectId = body.nextObjectId,
                               .countdownLowWater = body.countdownLowWater,
                               .media = body.media,
                               .readerRevision = body.readerRevision};
    std::optional<model::TrackerDocument> document;
    if (associations == Associations::Known)
    {
        // In a damaged project, nothing may take a value of the baseline or be merged with it, so it opens native-only.
        if (auto bound = reading && !hasDamage(result) ? boundObjects(body, *source, *reading, sameRevision) : std::nullopt)
        {
            auto candidate = parts;
            candidate.objects = std::move(bound->objects);
            candidate.readerRevision = model::CURRENT_READER_REVISION;
            if (auto valid = model::TrackerDocument::assemble(std::move(candidate)))
            {
                document = std::move(*valid);
                result.trackerReadingMigrated = bound->migrated;
            }
        }
        if (!document)
        {
            // The bindings do not hold with this reader. Every stored value is kept, native-only; the bindings stay in the
            // file verbatim and are ignored (#317).
            parts.associations = Associations::Stale;
            parts.objects = storedObjects(body, true);
            QJsonArray kept;
            for (const auto& entry : body.entries)
            {
                if (entry.path)
                {
                    kept.append(entry.json);
                }
            }
            result.staleBindings = QJsonObject{{"objects", kept}};
            document = assembled(std::move(parts));
        }
    }
    else
    {
        parts.objects = storedObjects(body, false);
        document = assembled(std::move(parts));
    }
    result.project = std::move(*document);

    if (const auto count = result.project.media().sourceFrameCount)
    {
        const auto clip = model::clipTimeline(result.project);
        const auto steps = std::int64_t{clip.stepCount.value_or(1)};
        const auto last = std::int64_t{clip.firstFrame} + (steps - 1) * clip.stepSize;
        require(steps == 0 || last < *count, "the clip does not fit the source frame count.");
    }
    const bool stale = result.project.associations() == Associations::Stale;
    const auto revision = result.project.readerRevision();
    result.trackerReading = static_cast<TrackerReading>(std::min(revision, model::CURRENT_READER_REVISION));
    // Values of another reading that could not follow this reader: explained on every open.
    result.trackerReadingOutdated = stale && result.trackerSourceRefusal.empty() && revision != reader.revision;
    // No Tracker writer may run for a damaged project, so the bindings stay as they are stored.
    if (stale && result.trackerSourceRefusal.empty() && !result.trackerReadingOutdated && !hasDamage(result))
    {
        // Bindings of versions 4-6 that still name the baseline's tracks, though the typed document cannot hold them,
        // stay available to B1's writers, as before version 7 (WorkspaceDocument::trackerBindingsKept).
        if (auto ordinals = readTrackOrdinals(result.staleBindings); ordinals && namesSourceTracks(*ordinals, result.project))
        {
            result.trackerBindingsKept = std::move(ordinals);
            result.staleBindings = QJsonValue::Null;
        }
    }
    validateDocumentArchive(result);
    return result;
}

} // namespace motrack
