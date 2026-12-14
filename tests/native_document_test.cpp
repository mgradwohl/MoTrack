// libarchive's Windows headers, which archive_fixture.hpp includes, would otherwise define min and max macros.
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "native_document.hpp"

#include "archive_fixture.hpp"
#include "archive_group.hpp"
#include "archive_group_codec.hpp"
#include "document_session.hpp"
#include "legacy_view.hpp"
#include "model/commands.hpp"
#include "model/descriptors.hpp"
#include "model/document_dump.hpp"
#include "model/document_history.hpp"
#include "model/track_rows.hpp"
#include "native_files.hpp"
#include "native_version5.hpp"
#include "protected_originals.hpp"
#include "tracker_archive.hpp"
#include "tracker_writer.hpp"
#include "workspace_document.hpp"
#include "workspace_document_codec.hpp"
#include "workspace_storage.hpp"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QString>
#include <QTemporaryDir>
#include <QThread>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

/// Native version 7 (docs/tracker-document.md, "Native version 7"): the body's content, its reader's rules and refusals,
/// the reader-revision rules with a loader variant, and stale bindings (#317).
namespace
{

using motrack::WorkspaceDocument;
using motrack::detail::encodeNativeDocument;
using motrack::detail::NativeReader;
using motrack::model::AllocationRange;
using motrack::model::Associations;
using motrack::model::Command;
using motrack::model::CommandValue;
using motrack::model::DocumentParts;
using motrack::model::Family;
using motrack::model::FieldKind;
using motrack::model::Mark;
using motrack::model::ObjectId;
using motrack::model::ObjectSlot;
using motrack::model::ObjectState;
using motrack::model::Role;
using motrack::model::TrackerDocument;
using motrack::model::TypedValue;

/// A body of a file whose checksum matches, as most tests need. `nativeBody` and `sealedFile` are for whole files.
WorkspaceDocument decodeNativeDocument(const QJsonObject& body,
                                       std::shared_ptr<const motrack::TrackerArchive> archive,
                                       const NativeReader& reader = motrack::detail::currentNativeReader())
{
    return motrack::detail::decodeNativeDocument(body, std::move(archive), motrack::detail::ChecksumResult::Matches, reader);
}

QString fixture(const char* name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/" + name;
}

QByteArray readBytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

bool writeBytes(const QString& path, const QByteArray& bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

/// The native migration baseline: mass A (marks at 0, 1 and 3, saved key frames), coordinate axes, a vector without
/// samples, mass B (one mark), a fixed calibration and a selected track.
WorkspaceDocument baseline()
{
    return motrack::importTrackerDocument(fixture("native/baseline.trk"));
}

/// The value of an optional a test requires to hold one.
template <typename T> T required(std::optional<T> value)
{
    if (!value)
    {
        throw std::runtime_error("A test value is missing.");
    }
    return std::move(*value);
}

TrackerDocument applied(const TrackerDocument& document, const Command& command)
{
    auto prepared = motrack::model::prepare(document, command);
    if (!prepared)
    {
        throw std::runtime_error("A test command was refused: " + prepared.error().message);
    }
    return std::move(prepared->document);
}

const ObjectSlot& named(const TrackerDocument& document, std::string_view name)
{
    for (const auto& object : document.objects())
    {
        if (motrack::model::graphLabel(object) == std::optional(std::string(name)))
        {
            return object;
        }
    }
    throw std::runtime_error("The test document has no object named " + std::string(name));
}

TrackerDocument withMark(const TrackerDocument& document, ObjectId track, std::int32_t frame, std::optional<Mark> mark)
{
    auto command = motrack::model::setMark(document, track, frame, mark);
    if (!command)
    {
        throw std::runtime_error("A test mark was refused: " + command.error().message);
    }
    return applied(document, *command);
}

TrackerDocument withMark(const TrackerDocument& document, std::string_view name, std::int32_t frame, std::optional<Mark> mark)
{
    return withMark(document, named(document, name).id, frame, mark);
}

TrackerDocument withScalar(const TrackerDocument& document, ObjectId id, std::string_view field, CommandValue value)
{
    const auto before = motrack::model::fieldValue(*document.object(id)->value, field);
    return applied(
        document,
        motrack::model::SetField{
            .object = id, .field = std::string(field), .frame = std::nullopt, .before = required(before), .after = std::move(value)});
}

/// The fixture edits on the typed document: a renamed, weighed, marked and unmarked mass A, a deleted mass B, a
/// created and marked point mass, and a changed mass unit.
WorkspaceDocument edited()
{
    auto document = baseline();
    auto& project = document.project;
    const auto massA = named(project, "mass A").id;
    project = withScalar(project, massA, "name", std::string("renamed A"));
    project = withScalar(project, massA, "mass", 3.0);
    project = withMark(project, "renamed A", 1, Mark{.x = 111.5, .y = 78.25});
    project = withMark(project, "renamed A", 2, Mark{.x = 120.0, .y = 79.0});
    project = withMark(project, "renamed A", 3, std::nullopt);
    project = applied(project, motrack::model::Remove{.object = named(project, "mass B").id});
    project = applied(project, required(motrack::model::createTrack(project, Family::PointMass, "created")));
    project = withMark(project, "created", 4, Mark{.x = 40.0, .y = 41.0});
    project = withScalar(project, project.singleton(Role::Panel)->id, "mass_unit", std::string("g"));
    return document;
}

QJsonObject stateOf(const QJsonObject& body, ObjectId id)
{
    return body.value("state").toObject().value(QString::number(id.value)).toObject();
}

QJsonObject fieldOf(const QJsonObject& body, ObjectId id, const char* field)
{
    return stateOf(body, id).value("fields").toObject().value(QString::fromLatin1(field)).toObject();
}

/// The body with `change` applied to one object's entry among `objects`.
QJsonObject withEntry(QJsonObject body, ObjectId id, const std::function<void(QJsonObject&)>& change)
{
    auto objects = body.value("objects").toArray();
    for (qsizetype index = 0; index < objects.size(); ++index)
    {
        auto entry = objects.at(index).toObject();
        if (entry.value("id").toString() == QString::number(id.value))
        {
            change(entry);
            objects.replace(index, entry);
        }
    }
    body.insert("objects", objects);
    return body;
}

/// The body with `change` applied to one field of one object's state.
QJsonObject withField(QJsonObject body, ObjectId id, const char* field, const std::function<void(QJsonObject&)>& change)
{
    auto state = body.value("state").toObject();
    auto object = state.value(QString::number(id.value)).toObject();
    auto fields = object.value("fields").toObject();
    auto stored = fields.value(QString::fromLatin1(field)).toObject();
    change(stored);
    fields.insert(QString::fromLatin1(field), stored);
    object.insert("fields", fields);
    state.insert(QString::number(id.value), object);
    body.insert("state", state);
    return body;
}

QJsonObject with(QJsonObject body, const char* key, const QJsonValue& value)
{
    if (value.isUndefined())
    {
        body.remove(QString::fromLatin1(key));
    }
    else
    {
        body.insert(QString::fromLatin1(key), value);
    }
    return body;
}

QJsonObject withMedia(QJsonObject body, const char* key, const QJsonValue& value)
{
    auto media = body.value("media").toObject();
    if (value.isUndefined())
    {
        media.remove(QString::fromLatin1(key));
    }
    else
    {
        media.insert(QString::fromLatin1(key), value);
    }
    body.insert("media", media);
    return body;
}

/// The refusal of a body, or an empty string when it opens.
std::string refusal(const QJsonObject& body, const std::shared_ptr<const motrack::TrackerArchive>& archive = {})
{
    try
    {
        static_cast<void>(motrack::detail::decodeWorkspaceDocument(body, archive, motrack::detail::ChecksumResult::Matches));
    }
    catch (const motrack::ProjectError& error)
    {
        return error.what();
    }
    return {};
}

/// The body without one field of one object's state.
QJsonObject withoutField(QJsonObject body, ObjectId id, const char* field)
{
    auto state = body.value("state").toObject();
    const auto key = QString::number(id.value);
    auto object = state.value(key).toObject();
    auto fields = object.value("fields").toObject();
    if (!fields.contains(QString::fromLatin1(field)))
    {
        throw std::runtime_error("A test object does not store the field " + std::string(field));
    }
    fields.remove(QString::fromLatin1(field));
    object.insert("fields", fields);
    state.insert(key, object);
    body.insert("state", state);
    return body;
}

QJsonObject withoutState(QJsonObject body, ObjectId id)
{
    auto state = body.value("state").toObject();
    const auto key = QString::number(id.value);
    if (!state.contains(key))
    {
        throw std::runtime_error("A test object has no state.");
    }
    state.remove(key);
    body.insert("state", state);
    return body;
}

/// What a refused file lists as missing: each object's identity and its fields, in order.
std::vector<std::string> refusedMissing(const QJsonObject& body)
{
    std::vector<std::string> result;
    try
    {
        static_cast<void>(decodeNativeDocument(body, {}));
        return {"opened"};
    }
    catch (const motrack::MissingDataError& error)
    {
        for (const auto& data : error.missing())
        {
            for (const auto& field : data.fields)
            {
                result.push_back(std::to_string(data.object.value) + ':' + (field.id.empty() ? "all" : field.id));
            }
        }
    }
    return result;
}

#define EXPECT_REFUSED(body, part)                                                                                                         \
    do                                                                                                                                     \
    {                                                                                                                                      \
        const auto message = refusal(body);                                                                                                \
        EXPECT_NE(message.find(part), std::string::npos) << "refusal: \"" << message << "\"";                                              \
    } while (false)

/// A reader that reads baselines as this build does, then as `change` says, under another revision.
NativeReader variantReader(std::uint32_t revision, std::function<void(DocumentParts&)> change = {})
{
    return {.revision = revision,
            .import = [change = std::move(change)](std::shared_ptr<const motrack::osp::Source> source)
                -> std::expected<TrackerDocument, motrack::model::DocumentError>
            {
                auto imported = TrackerDocument::importBaseline(std::move(source));
                if (!imported || !change)
                {
                    return imported;
                }
                auto parts = imported->parts();
                change(parts);
                return TrackerDocument::assemble(std::move(parts));
            }};
}

ObjectSlot& slotNamed(DocumentParts& parts, std::string_view name)
{
    for (auto& object : parts.objects)
    {
        if (motrack::model::graphLabel(object) == std::optional(std::string(name)))
        {
            return object;
        }
    }
    throw std::runtime_error("The reading has no object named " + std::string(name));
}

/// The variant reads the mark of `name` at `frame` as `mark`, on the same baseline node.
void readsMark(DocumentParts& parts, std::string_view name, std::int32_t frame, Mark mark)
{
    auto& object = slotNamed(parts, name);
    auto state = std::get<motrack::model::PointMassState>(*object.value);
    const auto node = state.marks.find(frame)->node;
    state.marks.set(frame, {.value = mark, .node = node});
    object.value = std::make_shared<const TypedValue>(std::move(state));
}

void readsMass(DocumentParts& parts, std::string_view name, double mass)
{
    auto& object = slotNamed(parts, name);
    auto state = std::get<motrack::model::PointMassState>(*object.value);
    state.mass = mass;
    object.value = std::make_shared<const TypedValue>(std::move(state));
}

std::optional<Mark> markOf(const TrackerDocument& document, std::string_view name, std::int32_t frame)
{
    const auto& state = std::get<motrack::model::PointMassState>(*named(document, name).value);
    const auto* element = state.marks.find(frame);
    return element ? std::optional(element->value) : std::nullopt;
}

double massOf(const TrackerDocument& document, std::string_view name)
{
    return std::get<motrack::model::PointMassState>(*named(document, name).value).mass.value();
}

TEST(NativeDocument, AWithheldTrackIsNotSavedAsAnUnsupportedOne)
{
    auto parts = motrack::model::TrackerDocument().parts();
    parts.objects.push_back(
        {.role = motrack::model::Role::Track,
         .className = "org.opensourcephysics.cabrillo.tracker.PointMass",
         .value = std::make_shared<const motrack::model::TypedValue>(motrack::model::UnknownState{.label = "ball", .withheld = true})});
    auto project = motrack::model::TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(project.has_value()) << project.error().message;
    motrack::WorkspaceDocument document;
    document.project = std::move(*project);
    EXPECT_THROW(static_cast<void>(motrack::detail::encodeNativeDocument(document)), motrack::ProjectError);
}

TEST(NativeDocument, StoresTheBaselineTheSidecarAndEveryTypedFieldWithItsReadings)
{
    const auto document = edited();
    const auto& project = document.project;
    const auto body = motrack::detail::encodeWorkspaceDocument(document);
    EXPECT_EQ(body.value("format"), "MoTrack");
    EXPECT_EQ(body.value("version"), 7);
    EXPECT_EQ(body.value("requires"), QJsonArray{});
    EXPECT_EQ(body.value("readerRevision"), static_cast<int>(motrack::model::CURRENT_READER_REVISION));
    EXPECT_EQ(body.value("nextObjectId"), QString::number(project.nextObjectId()));
    EXPECT_EQ(body.value("countdownLowWater"), QString::number(project.countdownLowWater()));
    EXPECT_EQ(body.value("associations"), "known");
    EXPECT_FALSE(body.contains("staleBindings"));
    EXPECT_FALSE(body.contains("extensions"));
    // The baseline is the import's bytes, never a rendering of the edits.
    const auto xml = QByteArray::fromBase64(body.value("baseline").toObject().value("xmlBase64").toString().toLatin1());
    EXPECT_EQ(xml, readBytes(fixture("native/baseline.trk")));
    // No reduced model, no presentation order and no re-rendered XML.
    for (const auto* key : {"pointMasses", "vectors", "trackerSource", "calibration", "trackOrder", "currentXml"})
    {
        EXPECT_FALSE(body.contains(key)) << key;
    }

    // One sidecar entry per identity, in document order, with its range, class, baseline path and state.
    const auto objects = body.value("objects").toArray();
    ASSERT_EQ(static_cast<std::size_t>(objects.size()), project.objects().size());
    for (qsizetype index = 0; index < objects.size(); ++index)
    {
        const auto entry = objects.at(index).toObject();
        const auto& object = project.objects()[static_cast<std::size_t>(index)];
        EXPECT_EQ(entry.value("id"), QString::number(object.id.value));
        EXPECT_EQ(entry.value("range"), object.range == AllocationRange::Counter ? "counter" : "countdown");
        EXPECT_EQ(entry.value("class"), QString::fromStdString(object.className));
        EXPECT_EQ(entry.value("state"), object.state == ObjectState::Live ? "live" : "removed");
        EXPECT_EQ(entry.value("path").isNull(), !object.binding.has_value());
    }
    const auto& massA = named(project, "renamed A");
    const auto& created = named(project, "created");
    const auto panel = objects.at(0).toObject();
    EXPECT_EQ(panel.value("role"), "panel");
    EXPECT_EQ(panel.value("path"), QJsonArray{});
    const auto massEntry = withEntry(body, massA.id, [](QJsonObject&) {}).value("objects").toArray();
    bool found = false;
    for (const auto& entry : massEntry)
    {
        if (entry.toObject().value("id") == QString::number(massA.id.value))
        {
            found = true;
            // The `tracks` property, its first element and that element's object.
            const auto path = entry.toObject().value("path").toArray();
            ASSERT_EQ(path.size(), 3);
            EXPECT_EQ(path.at(0).toArray().at(1), "tracks");
            EXPECT_EQ(path.at(1).toArray(), (QJsonArray{0, "item"}));
        }
    }
    EXPECT_TRUE(found);

    // Every typed field of every typed object is stored by descriptor id, in full; an Unknown object has no state.
    for (const auto& object : project.objects())
    {
        const auto stored = stateOf(body, object.id);
        if (object.family() == Family::Unknown)
        {
            EXPECT_TRUE(stored.isEmpty());
            continue;
        }
        EXPECT_EQ(stored.value("family"), QString::fromUtf8(motrack::model::familyName(object.family()).data()));
        const auto fields = stored.value("fields").toObject();
        const auto descriptors = motrack::model::fieldDescriptors(object.family());
        EXPECT_EQ(static_cast<std::size_t>(fields.size()), descriptors.size());
        for (const auto& field : descriptors)
        {
            const auto entry = fields.value(QString::fromUtf8(field.id.data(), static_cast<qsizetype>(field.id.size()))).toObject();
            EXPECT_TRUE(entry.contains(field.kind == FieldKind::Scalar ? "value" : "elements")) << field.id;
        }
    }

    // An edited scalar records the writer's reading of the baseline; an unedited one records none.
    EXPECT_EQ(fieldOf(body, massA.id, "mass"), (QJsonObject{{"value", 3}, {"base", 2}}));
    EXPECT_EQ(fieldOf(body, massA.id, "name"), (QJsonObject{{"value", "renamed A"}, {"base", "mass A"}}));
    EXPECT_FALSE(fieldOf(body, named(project, "vector v").id, "name").contains("base"));
    EXPECT_EQ(fieldOf(body, project.singleton(Role::Panel)->id, "mass_unit"),
              (QJsonObject{{"value", "g"}, {"base", QJsonObject{{"unread", "missing"}}}}));
    // A frame-keyed field lists every differing element: the changed one with its reading, the inserted one as absent
    // and the deleted one as a tombstone; the unedited element is listed nowhere but among the elements.
    const auto frames = fieldOf(body, massA.id, "framedata");
    EXPECT_EQ(frames.value("elements"),
              (QJsonArray{QJsonArray{0, true, 100, 80}, QJsonArray{1, true, 111.5, 78.25}, QJsonArray{2, false, 120, 79}}));
    EXPECT_EQ(frames.value("base"),
              (QJsonArray{QJsonArray{1, QJsonArray{110, 78.5}}, QJsonArray{2, QJsonValue::Null}, QJsonArray{3, QJsonArray{130, 77.25}}}));
    // A created object has no baseline reading, so its fields record none.
    EXPECT_FALSE(fieldOf(body, created.id, "framedata").contains("base"));
    EXPECT_FALSE(fieldOf(body, created.id, "mass").contains("base"));
    EXPECT_EQ(fieldOf(body, created.id, "framedata").value("elements"), (QJsonArray{QJsonValue(QJsonArray{4, false, 40, 41})}));

    // Reopened, the document is equal: typed state, baseline bytes and sidecar.
    const auto reopened = decodeNativeDocument(body, nullptr);
    EXPECT_EQ(reopened.project, project);
    EXPECT_TRUE(motrack::detail::sameNativeDocument(reopened, document));
    EXPECT_EQ(motrack::test::documentDumpText(reopened.project), motrack::test::documentDumpText(project));
    EXPECT_FALSE(reopened.trackerReadingOutdated || reopened.trackerReadingMigrated);
    EXPECT_FALSE(motrack::trackerBindingsReset(reopened));
    EXPECT_TRUE(reopened.trackerSourceRefusal.empty());
    // And it is saved as the same bytes.
    EXPECT_EQ(motrack::detail::encodeWorkspaceDocument(reopened), body);
}

/// A sample value of a scalar descriptor's type; `variant` picks among the values that are hard to store.
std::vector<CommandValue> samples(const motrack::model::FieldDescriptor& field)
{
    using motrack::osp::PropertyType;
    switch (field.type)
    {
    case PropertyType::Boolean:
        return {true, false};
    case PropertyType::Int:
        // A clip's step size and count have the import's lower bounds; every other integer takes the whole range.
        return {std::int32_t{7},
                field.id == "stepsize" || field.id == "stepcount" ? std::int32_t{1} : std::numeric_limits<std::int32_t>::min(),
                std::numeric_limits<std::int32_t>::max()};
    case PropertyType::Double:
        return {0.1,
                -0.0,
                1e300,
                -4.9e-324,
                9007199254740993.0,
                std::numeric_limits<double>::quiet_NaN(),
                std::numeric_limits<double>::infinity(),
                -std::numeric_limits<double>::infinity()};
    case PropertyType::String:
        return {std::string("na\xC3\xAFve \xE2\x9C\x93 \t\"<&>\n"),
                std::string(),
                std::string("a\0b", 3),
                std::string("\xF0\x9F\x8E\xAF"),
                std::string("\xEF\xBB\xBFstart\xEF\xBB\xBF")};
    default:
        return {std::vector<std::string>{"frames/a.png", "caf\xC3\xA9.png"},
                std::vector<std::string>{},
                std::vector<std::int32_t>{0, 2, 500000},
                std::vector<std::int32_t>{}};
    }
}

CommandValue element(Family family, double seed)
{
    switch (family)
    {
    case Family::PointMass:
        return motrack::model::FrameElement<Mark>{.value = {.x = seed, .y = -seed / 3.0}, .node = std::nullopt};
    case Family::Vector:
        return motrack::model::FrameElement<motrack::model::VectorSample>{
            .value = {.xTail = seed, .yTail = 0.1, .xComponent = -0.0, .yComponent = 1e-300}, .node = std::nullopt};
    default:
        return motrack::model::FrameElement<motrack::model::CoordKey>{
            .value = {.xOrigin = seed, .yOrigin = 2.5, .angle = -179.75, .xScale = 1e9, .yScale = 1.0 / 3.0}, .node = std::nullopt};
    }
}

TypedValue emptyState(Family family)
{
    switch (family)
    {
    case Family::Panel:
        return motrack::model::PanelState{};
    case Family::Clip:
        return motrack::model::ClipState{};
    case Family::Video:
        return motrack::model::VideoState{};
    case Family::ClipControl:
        return motrack::model::ClipControlState{};
    case Family::Coordinates:
        return motrack::model::CoordinatesState{};
    case Family::PointMass:
        return motrack::model::PointMassState{};
    default:
        return motrack::model::VectorState{};
    }
}

/// A native-only document holding one object with `value` beside its panel (or as its panel).
TrackerDocument holding(const TypedValue& value)
{
    const auto family = motrack::model::familyOf(value);
    DocumentParts parts;
    const auto slot = [](Role role, std::string className, TypedValue state)
    {
        return ObjectSlot{.id = {},
                          .range = AllocationRange::Countdown,
                          .role = role,
                          .className = std::move(className),
                          .binding = std::nullopt,
                          .state = ObjectState::Live,
                          .value = std::make_shared<const TypedValue>(std::move(state))};
    };
    if (family == Family::Panel)
    {
        parts.objects.push_back(slot(Role::Panel, "org.opensourcephysics.cabrillo.tracker.TrackerPanel", value));
    }
    else
    {
        parts.objects.push_back(slot(Role::Panel, "org.opensourcephysics.cabrillo.tracker.TrackerPanel", motrack::model::PanelState{}));
        const auto role = family == Family::Clip          ? Role::Clip
                          : family == Family::Video       ? Role::Video
                          : family == Family::ClipControl ? Role::ClipControl
                          : family == Family::Coordinates ? Role::Coordinates
                                                          : Role::Track;
        auto object = slot(role, "test.Class", value);
        if (role == Role::Track)
        {
            object.range = AllocationRange::Counter;
            object.id = ObjectId{1};
            parts.nextObjectId = 2;
        }
        parts.objects.push_back(std::move(object));
    }
    return TrackerDocument::assemble(std::move(parts)).value();
}

TEST(NativeDocument, EveryDescriptorFieldOfEveryFamilyRoundTripsExactly)
{
    using motrack::model::fieldValue;
    using motrack::model::sameValue;
    using motrack::model::setFieldValue;
    std::size_t checked = 0;
    // Every family before Unknown, the last one, so that a new family is checked without a change here.
    for (std::uint8_t index = 0; index < static_cast<std::uint8_t>(Family::Unknown); ++index)
    {
        const auto family = static_cast<Family>(index);
        SCOPED_TRACE(std::string(motrack::model::familyName(family)));
        const auto descriptors = motrack::model::fieldDescriptors(family);
        ASSERT_FALSE(descriptors.empty());
        // Every value of each field in turn, the other fields unsaved; then every way a field can be unread.
        std::vector<TypedValue> values;
        for (const auto& field : descriptors)
        {
            if (field.kind == FieldKind::FrameKeyed)
            {
                auto value = emptyState(family);
                // Both sides of a chunk boundary and a sparse high frame.
                for (const auto frame : {0, 255, 256, 500000})
                {
                    ASSERT_TRUE(setFieldValue(value, field.id, frame, element(family, 1.0 + frame)));
                }
                values.push_back(std::move(value));
                continue;
            }
            std::size_t accepted = 0;
            for (const auto& sample : samples(field))
            {
                auto value = emptyState(family);
                if (setFieldValue(value, field.id, std::nullopt, sample))
                {
                    ++accepted;
                    values.push_back(std::move(value));
                }
            }
            EXPECT_GE(accepted, 2u) << field.id;
            for (const auto error : {motrack::osp::DecodeError::Missing,
                                     motrack::osp::DecodeError::WrongType,
                                     motrack::osp::DecodeError::Malformed,
                                     motrack::osp::DecodeError::OutOfRange,
                                     motrack::osp::DecodeError::Unsupported})
            {
                auto value = emptyState(family);
                // An image sequence's `paths` is saved or not; every other field keeps why it is unread.
                if (setFieldValue(value, field.id, std::nullopt, error))
                {
                    values.push_back(std::move(value));
                }
            }
        }
        for (const auto& value : values)
        {
            const WorkspaceDocument document{.project = holding(value), .movieFrameTimes = {}};
            const auto body = motrack::detail::encodeWorkspaceDocument(document);
            const auto reopened = decodeNativeDocument(QJsonDocument::fromJson(motrack::detail::nativeJson(body)).object(), {});
            ASSERT_TRUE(motrack::detail::sameTypedState(reopened.project, document.project));
            const auto& stored = *reopened.project.objects().back().value;
            for (const auto& field : descriptors)
            {
                if (field.kind == FieldKind::FrameKeyed)
                {
                    for (const auto frame : {0, 255, 256, 500000})
                    {
                        const auto before = fieldValue(value, field.id, frame).value();
                        const auto after = fieldValue(stored, field.id, frame).value();
                        EXPECT_TRUE(sameValue(before, after)) << field.id << ' ' << frame;
                        if (const auto* sample = std::get_if<motrack::model::FrameElement<motrack::model::VectorSample>>(&after))
                        {
                            EXPECT_TRUE(std::signbit(sample->value.xComponent)); // Negative zero keeps its sign.
                        }
                    }
                    continue;
                }
                const auto before = fieldValue(value, field.id).value();
                const auto after = fieldValue(stored, field.id).value();
                EXPECT_TRUE(sameValue(before, after)) << field.id;
                EXPECT_EQ(before.index(), after.index()) << field.id;
                if (const auto* number = std::get_if<double>(&before))
                {
                    EXPECT_EQ(std::signbit(*number), std::signbit(std::get<double>(after))) << field.id;
                }
                ++checked;
            }
        }
    }
    EXPECT_GT(checked, 400u);
}

TEST(NativeDocument, KeepsIdentitiesTheLowWaterMarkAndRemovedObjectsAcrossReopen)
{
    // A source without a coordinate system: calibrating inserts one from the countdown.
    auto document = motrack::importTrackerDocument(fixture("point-mass.trk"));
    auto& project = document.project;
    ASSERT_EQ(project.singleton(Role::Coordinates), nullptr);
    const auto lowWater = project.countdownLowWater();
    motrack::model::CoordinatesState coords{.fixedOrigin = true, .fixedAngle = true, .fixedScale = true};
    coords.keys.set(0, {.value = {.xOrigin = 1, .yOrigin = 2, .angle = 0, .xScale = 10, .yScale = 10}, .node = std::nullopt});
    const auto insert = required(motrack::model::createSingleton(project, Role::Coordinates, coords));
    const auto inserted = insert.object.id;
    EXPECT_LT(inserted.value, lowWater);
    project = applied(project, insert);
    // Undone: the object leaves the document, and its identity stays retired.
    project = applied(project, motrack::model::Remove{.object = inserted});
    EXPECT_EQ(project.countdownLowWater(), inserted.value);
    const auto reopened = decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(document), {});
    EXPECT_EQ(reopened.project.countdownLowWater(), inserted.value);
    EXPECT_EQ(reopened.project, project);
    // So the next insertion never reuses the value, after undo and after reopen alike.
    const auto next = required(motrack::model::createSingleton(reopened.project, Role::Coordinates, coords));
    EXPECT_LT(next.object.id.value, inserted.value);
    // Countdown identities of the baseline's objects are the stored ones, not derived again.
    for (const auto& object : project.objects())
    {
        const auto* same = reopened.project.object(object.id);
        ASSERT_NE(same, nullptr);
        EXPECT_EQ(same->range, object.range);
        EXPECT_EQ(same->binding, object.binding);
    }

    // A removed bound object keeps its slot, binding and identity; references to it stay dangling after reopen.
    auto removed = edited();
    const auto reread = decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(removed), {});
    const auto& massB = named(removed.project, "mass B");
    ASSERT_EQ(massB.state, ObjectState::Removed);
    const auto* kept = reread.project.object(massB.id);
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(kept->state, ObjectState::Removed);
    EXPECT_EQ(kept->binding, massB.binding);
    EXPECT_FALSE(reread.project.graph().contains(massB.id));
    // The counter never rewinds: the next track takes a value above the removed and the created ones.
    EXPECT_EQ(reread.project.nextObjectId(), removed.project.nextObjectId());
}

TEST(NativeDocument, DeletedTracksThatOthersNameStayDeletedAfterAReopenAndLaterEdits)
{
    // Other parts of these files, which Tracker wrote, name the point masses: plots and their guests, table columns, and
    // the members of a center of mass. After a reopen, a new track with the name of a deleted one is another track.
    struct File
    {
        const char* name;
        std::vector<std::string> masses;
    };
    const std::vector<File> files{{.name = "plot-guests.trk", .masses = {"mass A", "mass B", "mass C"}},
                                  {.name = "table-default-format-owners.trk", .masses = {"mass A", "mass B", "mass C"}},
                                  {.name = "center-of-mass.trk", .masses = {"mass A", "mass B"}}};
    const QTemporaryDir temporary;
    const auto path = temporary.filePath("deleted.motrack");
    const auto reopen = [&](const WorkspaceDocument& document)
    {
        motrack::writeWorkspaceDocument(path, document);
        auto reopened = motrack::readWorkspaceDocument(path);
        EXPECT_EQ(reopened.project, document.project);
        return reopened;
    };
    for (const auto& file : files)
    {
        const auto original = motrack::importTrackerDocument(fixture((std::string("../corpus/fixtures/") + file.name).c_str())).project;
        for (unsigned removed = 1; removed < 1U << file.masses.size(); ++removed)
        {
            SCOPED_TRACE(std::string(file.name) + ' ' + std::to_string(removed));
            auto document = motrack::importTrackerDocument(fixture((std::string("../corpus/fixtures/") + file.name).c_str()));
            std::vector<ObjectId> deleted;
            std::vector<std::string> live;
            std::string reused;
            for (std::size_t mass = 0; mass < file.masses.size(); ++mass)
            {
                const auto& name = file.masses[mass];
                const auto id = named(document.project, name).id;
                if ((removed & (1U << mass)) == 0)
                {
                    live.push_back("survivor of " + name);
                    document.project = withScalar(document.project, id, "name", live.back());
                    continue;
                }
                document.project = applied(document.project, motrack::model::Remove{.object = id});
                deleted.push_back(id);
                reused = name;
            }
            document = reopen(document);

            // The later edit: a new point mass with the name of a deleted one, and a mark.
            const auto created = required(motrack::model::createTrack(document.project, Family::PointMass, reused));
            for (const auto id : deleted)
            {
                EXPECT_LT(id.value, created.object.id.value);
            }
            document.project = applied(document.project, created);
            document.project = withMark(document.project, created.object.id, 4, Mark{.x = 40.0, .y = 41.0});
            live.push_back(reused);
            document = reopen(document);

            std::vector<std::string> listed;
            for (const auto& mass : motrack::legacyProject(document.project).pointMasses)
            {
                listed.push_back(mass.name);
            }
            EXPECT_EQ(listed, live);
            const auto& graph = document.project.graph();
            EXPECT_TRUE(graph.referencesTo(created.object.id).empty());
            for (const auto id : deleted)
            {
                ASSERT_NE(document.project.object(id), nullptr);
                EXPECT_EQ(document.project.object(id)->state, ObjectState::Removed);
                EXPECT_FALSE(graph.contains(id));
                EXPECT_EQ(graph.referencesTo(id), original.graph().referencesTo(id)); // They still mean the deleted track.
            }
            // The original file stays, and so does the place in it that each track comes from: what its names mean.
            EXPECT_EQ(document.project.baseline()->bytes(), original.baseline()->bytes());
            for (const auto& object : original.objects())
            {
                ASSERT_NE(document.project.object(object.id), nullptr);
                EXPECT_EQ(document.project.object(object.id)->binding, object.binding);
            }
            EXPECT_FALSE(document.project.object(created.object.id)->binding);
        }
    }
    const auto center = motrack::importTrackerDocument(fixture("../corpus/fixtures/center-of-mass.trk")).project;
    EXPECT_FALSE(center.graph().referencesTo(named(center, "mass A").id).empty()); // So the comparison above compares something.
}

TEST(NativeDocument, ListsTheTracksOfTheFileFirstAndThenCreatedOnesInTheOrderOfTheirCreation)
{
    // baseline.trk saves mass A, the axes, a vector and mass B, in this order. Names that sort the other way show that
    // the order does not follow them. The track list shows tools, here the axes, after the other tracks.
    auto document = baseline();
    const auto vector = std::ranges::find(document.project.objects(), Family::Vector, &ObjectSlot::family);
    ASSERT_NE(vector, document.project.objects().end());
    document.project = applied(document.project, motrack::model::Remove{.object = vector->id});
    for (const auto* name : {"z first created", "a second created"})
    {
        document.project = applied(document.project, required(motrack::model::createTrack(document.project, Family::PointMass, name)));
    }
    const auto check = [](const TrackerDocument& project)
    {
        std::vector<std::string> rows;
        for (const auto& row : motrack::model::trackRows(project))
        {
            rows.push_back(row.label);
        }
        EXPECT_EQ(rows, (std::vector<std::string>{"mass A", "mass B", "z first created", "a second created", "axes"}));
        std::vector<std::string> masses;
        for (const auto& mass : motrack::legacyProject(project).pointMasses)
        {
            masses.push_back(mass.name);
        }
        EXPECT_EQ(masses, (std::vector<std::string>{"mass A", "mass B", "z first created", "a second created"}));
    };
    check(document.project);
    const QTemporaryDir temporary;
    const auto path = temporary.filePath("order.motrack");
    motrack::writeWorkspaceDocument(path, document);
    check(motrack::readWorkspaceDocument(path).project);
}

TEST(NativeDocument, KeepsATrackOfEveryTrackerClassThroughAnEditAndAReopenWithoutTheOriginal)
{
    // Every class that Tracker 6.3.5 saves in `tracks`, besides the point mass, vector and axes that baseline.trk has,
    // and one that no Tracker has. MoTrack does not model them yet: it must show them by name and keep all they say.
    constexpr std::array CLASSES{"AnalyticParticle",
                                 "Calibration",
                                 "CenterOfMass",
                                 "CircleFitter",
                                 "DynamicParticle",
                                 "DynamicParticlePolar",
                                 "DynamicSystem",
                                 "LineProfile",
                                 "OffsetOrigin",
                                 "ParticleDataTrack",
                                 "PerspectiveTrack",
                                 "Protractor",
                                 "RGBRegion",
                                 "TapeMeasure",
                                 "VectorSum",
                                 "FutureTrack"};
    const QByteArray start = R"(<property name="tracks" type="collection" class="java.util.ArrayList">)";
    auto xml = readBytes(fixture("native/baseline.trk"));
    ASSERT_EQ(xml.count(start), 1);
    // One property on each line, as Tracker writes them and its reader needs them.
    const auto item = [](const std::string& name)
    {
        return QString(R"(
        <property name="item" type="object">
            <object class="org.opensourcephysics.cabrillo.tracker.%1">
                <property name="name" type="string">the %1</property>
                <property name="only_in_%1" type="double">1.25</property>
            </object>
        </property>)")
            .arg(QString::fromStdString(name))
            .toUtf8();
    };
    QByteArray tracks;
    for (const std::string name : CLASSES)
    {
        tracks += item(name);
    }
    xml.insert(xml.indexOf(start) + start.size(), tracks);
    const QTemporaryDir temporary;
    const auto input = temporary.filePath("classes.trk");
    const auto native = temporary.filePath("classes.motrack");
    ASSERT_TRUE(writeBytes(input, xml));
    auto document = motrack::importTrackerDocument(input);
    document.project = withMark(document.project, "mass A", 1, Mark{.x = 111.0, .y = 79.0});
    motrack::writeWorkspaceDocument(native, document);
    ASSERT_TRUE(QFile::remove(input));
    const auto reopened = motrack::readWorkspaceDocument(native);
    EXPECT_EQ(reopened.project, document.project);
    ASSERT_TRUE(reopened.project.baseline());
    EXPECT_EQ(reopened.project.baseline()->bytes(), xml.toStdString());
    for (const std::string name : CLASSES)
    {
        SCOPED_TRACE(name);
        const auto& object = named(reopened.project, std::string("the ").append(name));
        EXPECT_EQ(object.className, std::string("org.opensourcephysics.cabrillo.tracker.").append(name));
        EXPECT_TRUE(object.binding);
        EXPECT_EQ(object.state, ObjectState::Live);
    }
}

TEST(NativeDocument, LockedAxesStayLockedAfterImportAndReopen)
{
    const QByteArray saved = R"(<property name="locked" type="boolean">false</property>)";
    const auto original = readBytes(fixture("native/baseline.trk"));
    ASSERT_EQ(original.count(saved), 1);
    const QTemporaryDir temporary;
    const auto input = temporary.filePath("axes.trk");
    const auto native = temporary.filePath("axes.motrack");
    const auto locked = [](const TrackerDocument& project)
    {
        const auto& state = std::get<motrack::model::CoordinatesState>(*project.singleton(Role::Coordinates)->value);
        return state.locked ? std::optional(*state.locked) : std::nullopt;
    };
    for (const bool value : {false, true})
    {
        SCOPED_TRACE(value);
        auto xml = original;
        xml.replace(saved, value ? R"(<property name="locked" type="boolean">true</property>)" : saved);
        ASSERT_TRUE(writeBytes(input, xml));
        const auto document = motrack::importTrackerDocument(input);
        EXPECT_EQ(locked(document.project), std::optional(value));
        motrack::writeWorkspaceDocument(native, document);
        EXPECT_EQ(locked(motrack::readWorkspaceDocument(native).project), std::optional(value));
    }
}

TEST(NativeDocument, AnElementThatLostItsBaselineNodeStaysUnbound)
{
    // Removing a mark and marking the frame again gives an element without a baseline node; it is stored as such, with
    // the reading it replaced, and never silently bound again.
    auto document = baseline();
    document.project = withMark(document.project, "mass A", 1, std::nullopt);
    document.project = withMark(document.project, "mass A", 1, Mark{.x = 110.0, .y = 78.5});
    const auto& massA = named(document.project, "mass A");
    const auto* remarked = std::get<motrack::model::PointMassState>(*massA.value).marks.find(1);
    ASSERT_NE(remarked, nullptr);
    ASSERT_FALSE(remarked->node);
    const auto body = motrack::detail::encodeWorkspaceDocument(document);
    const auto frames = fieldOf(body, massA.id, "framedata");
    EXPECT_EQ(frames.value("elements").toArray().at(1), (QJsonArray{1, false, 110, 78.5}));
    EXPECT_EQ(frames.value("base"), (QJsonArray{QJsonValue(QJsonArray{1, QJsonArray{110, 78.5}})}));
    const auto reopened = decodeNativeDocument(body, {});
    EXPECT_EQ(reopened.project, document.project);
    for (const auto revision : {motrack::model::CURRENT_READER_REVISION, motrack::model::CURRENT_READER_REVISION + 1})
    {
        const auto other = decodeNativeDocument(body, {}, variantReader(revision));
        EXPECT_EQ(other.project.associations(), Associations::Known);
        const auto* element = std::get<motrack::model::PointMassState>(*named(other.project, "mass A").value).marks.find(1);
        ASSERT_NE(element, nullptr);
        EXPECT_FALSE(element->node);
    }
}

TEST(NativeDocument, DocumentsWithoutKnownAssociationsRoundTripAsStored)
{
    QTemporaryDir temporary;
    // Versions 1 to 3 open without associations; a save writes them as version 7 and they reopen equal.
    for (const auto* name : {"native/v1-cd710be.motrack", "native/v2-ecd43dd.motrack", "native/v3-69be876.motrack"})
    {
        SCOPED_TRACE(name);
        const auto opened = motrack::readWorkspaceDocument(fixture(name));
        const auto body = motrack::detail::encodeWorkspaceDocument(opened);
        EXPECT_EQ(body.value("version"), 7);
        ASSERT_NE(opened.project.associations(), Associations::Known);
        EXPECT_EQ(body.value("associations"), QString::fromUtf8(motrack::model::associationsName(opened.project.associations()).data()));
        EXPECT_EQ(opened.project.associations() == Associations::None, !opened.project.baseline());
        EXPECT_EQ(body.value("baseline").isNull(), !opened.project.baseline());
        for (const auto& entry : body.value("objects").toArray())
        {
            EXPECT_TRUE(entry.toObject().value("path").isNull());
        }
        const auto path = temporary.filePath("resaved.motrack");
        motrack::writeWorkspaceDocument(path, opened);
        const auto reopened = motrack::readWorkspaceDocument(path);
        EXPECT_EQ(reopened.project, opened.project);
        EXPECT_EQ(motrack::legacyProject(reopened.project), motrack::legacyProject(opened.project));
        EXPECT_FALSE(motrack::trackerBindingsReset(reopened));
        // The placeholders of unsupported tracks keep their classes and identities.
        EXPECT_EQ(reopened.project.unknownTrackClasses(), opened.project.unknownTrackClasses());
    }
}

TEST(NativeDocument, StaleBindingsPersistVerbatimAndTheNoteReturnsOnEveryOpen)
{
    // #317: version 4 bindings that no longer name the source's tracks. Versions 5 and 6 wrote `bindings: null` on the
    // next save, so the note lasted one session. Version 7 keeps the bindings verbatim, ignored, with stale associations.
    QTemporaryDir temporary;
    const auto original = QJsonDocument::fromJson(readBytes(fixture("native/v4-stale.motrack"))).object();
    const auto recorded = original.value("trackerSource").toObject().value("bindings").toArray();
    ASSERT_FALSE(recorded.isEmpty());
    auto opened = motrack::readWorkspaceDocument(fixture("native/v4-stale.motrack"));
    ASSERT_TRUE(motrack::trackerBindingsReset(opened));
    EXPECT_EQ(opened.staleBindings, QJsonValue(QJsonObject{{"trackOrdinals", recorded}}));
    auto path = temporary.filePath("first.motrack");
    for (int save = 0; save < 3; ++save)
    {
        SCOPED_TRACE(save);
        motrack::writeWorkspaceDocument(path, opened);
        const auto body = QJsonDocument::fromJson(readBytes(path)).object();
        EXPECT_EQ(body.value("associations"), "stale");
        EXPECT_EQ(body.value("staleBindings").toObject().value("trackOrdinals"), recorded);
        const auto reopened = motrack::readWorkspaceDocument(path);
        EXPECT_TRUE(motrack::trackerBindingsReset(reopened));
        EXPECT_FALSE(reopened.trackerBindingsKept);
        EXPECT_EQ(reopened.project, opened.project);
        EXPECT_EQ(reopened.project.associations(), Associations::Stale);
        // Ignored at run time: nothing is bound, and standard export has no associations to use.
        EXPECT_FALSE(required(motrack::trackerSourceView(reopened)).bindings);
        // An edit and another save keep them too.
        opened = reopened;
        opened.project = withScalar(opened.project, named(opened.project, "renamed A").id, "mass", 10.0 + save);
        path = temporary.filePath(QString("save-%1.motrack").arg(save));
    }

    // Bindings that still name the source's tracks, for a document the typed import cannot hold, stay available to
    // B1's writers after a version-7 reopen, as they were after a version-5 one.
    const auto kept = motrack::readWorkspaceDocument(fixture("native/v5-dom-unknown-track.motrack"));
    ASSERT_TRUE(kept.trackerBindingsKept);
    ASSERT_FALSE(motrack::trackerBindingsReset(kept));
    const auto keptBody = motrack::detail::encodeWorkspaceDocument(kept);
    EXPECT_EQ(keptBody.value("associations"), "stale");
    EXPECT_EQ(keptBody.value("staleBindings"), QJsonValue(motrack::detail::staleTrackOrdinals(*kept.trackerBindingsKept)));
    const auto keptAgain = decodeNativeDocument(keptBody, {});
    EXPECT_EQ(keptAgain.trackerBindingsKept, kept.trackerBindingsKept);
    EXPECT_FALSE(motrack::trackerBindingsReset(keptAgain));
    EXPECT_EQ(keptAgain.project, kept.project);
    // With lost data they are not used: they stay in the file as they are.
    const auto lossy = decodeNativeDocument(withoutField(keptBody, kept.project.singleton(Role::Panel)->id, "description"), {});
    EXPECT_EQ(lossy.missingData.size(), 1u);
    EXPECT_FALSE(lossy.trackerBindingsKept);
    EXPECT_EQ(lossy.staleBindings, keptBody.value("staleBindings"));
    EXPECT_EQ(motrack::detail::encodeWorkspaceDocument(lossy).value("staleBindings"), keptBody.value("staleBindings"));

    // Values of an earlier reading that could not be migrated, and a refused source, keep their notes as well.
    const auto outdated = motrack::readWorkspaceDocument(fixture("native/v4-frame-shift.motrack"));
    ASSERT_TRUE(outdated.trackerReadingOutdated);
    const auto outdatedBody = motrack::detail::encodeWorkspaceDocument(outdated);
    EXPECT_EQ(outdatedBody.value("readerRevision"), 0);
    EXPECT_TRUE(outdatedBody.value("staleBindings").toObject().value("trackOrdinals").isArray());
    const auto outdatedAgain = decodeNativeDocument(outdatedBody, {});
    EXPECT_TRUE(outdatedAgain.trackerReadingOutdated);
    EXPECT_EQ(outdatedAgain.trackerReading, motrack::TrackerReading::SavedIndices);
    EXPECT_EQ(outdatedAgain.project, outdated.project);
    const auto refused = motrack::readWorkspaceDocument(fixture("native/v5-unloadable-track-frames.motrack"));
    ASSERT_FALSE(refused.trackerSourceRefusal.empty());
    const auto refusedAgain = decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(refused), {});
    EXPECT_EQ(refusedAgain.trackerSourceRefusal, refused.trackerSourceRefusal);
    EXPECT_FALSE(refusedAgain.trackerReadingOutdated);
    EXPECT_EQ(refusedAgain.project, refused.project);
}

TEST(NativeDocument, UneditedFieldsFollowANewerOrOlderReader)
{
    const auto document = baseline();
    const auto body = encodeNativeDocument(document);
    // A newer reader reads mass A's mass and its first mark differently. Nothing was edited, so its fixes reach both.
    const auto changes = [](DocumentParts& parts)
    {
        readsMass(parts, "mass A", 2.5);
        readsMark(parts, "mass A", 0, Mark{.x = 101.0, .y = 81.0});
    };
    const auto newer = decodeNativeDocument(body, {}, variantReader(motrack::model::CURRENT_READER_REVISION + 1, changes));
    EXPECT_EQ(newer.project.associations(), Associations::Known);
    EXPECT_TRUE(newer.trackerReadingMigrated);
    EXPECT_FALSE(newer.trackerReadingOutdated);
    EXPECT_EQ(massOf(newer.project, "mass A"), 2.5);
    EXPECT_EQ(markOf(newer.project, "mass A", 0), std::optional(Mark{.x = 101.0, .y = 81.0}));
    EXPECT_EQ(markOf(newer.project, "mass A", 1), std::optional(Mark{.x = 110.0, .y = 78.5}));
    // The identities and bindings are the stored ones.
    EXPECT_EQ(named(newer.project, "mass A").id, named(document.project, "mass A").id);
    EXPECT_EQ(named(newer.project, "mass A").binding, named(document.project, "mass A").binding);

    // Symmetric: a file a newer reader wrote, opened by this (older) one, follows this reader.
    const auto writer = variantReader(motrack::model::CURRENT_READER_REVISION + 1, changes);
    auto written = document;
    written.project = writer.import(document.project.baseline()).value();
    const auto newerBody = encodeNativeDocument(written, writer);
    EXPECT_EQ(newerBody.value("readerRevision"), static_cast<int>(motrack::model::CURRENT_READER_REVISION + 1));
    const auto older = decodeNativeDocument(newerBody, {});
    EXPECT_EQ(older.project.associations(), Associations::Known);
    EXPECT_TRUE(older.trackerReadingMigrated);
    EXPECT_EQ(massOf(older.project, "mass A"), 2.0);
    EXPECT_EQ(markOf(older.project, "mass A", 0), std::optional(Mark{.x = 100.0, .y = 80.0}));
    EXPECT_EQ(older.project, document.project);

    // Another revision that reads the same values changes nothing and reports nothing.
    const auto same = decodeNativeDocument(body, {}, variantReader(motrack::model::CURRENT_READER_REVISION + 1));
    EXPECT_EQ(same.project, document.project);
    EXPECT_FALSE(same.trackerReadingMigrated);
}

TEST(NativeDocument, EditedFieldsKeepTheirValuesUnderAnotherReaderWhenTheirReadingsAgree)
{
    // Mass A: frame 3 deleted, frame 1 changed, frame 2 inserted, the mass edited. The reader's fixes concern other
    // fields (mass B's mass and mark), so every edit, the tombstone included, is kept and the fixes still arrive.
    auto document = baseline();
    auto& project = document.project;
    project = withMark(project, "mass A", 3, std::nullopt);
    project = withMark(project, "mass A", 1, Mark{.x = 111.0, .y = 79.0});
    project = withMark(project, "mass A", 2, Mark{.x = 120.0, .y = 79.5});
    project = withScalar(project, named(project, "mass A").id, "mass", 4.0);
    const auto body = encodeNativeDocument(document);
    const auto reader = variantReader(motrack::model::CURRENT_READER_REVISION + 1,
                                      [](DocumentParts& parts)
                                      {
                                          readsMass(parts, "mass B", 1.5);
                                          readsMark(parts, "mass B", 0, Mark{.x = 51.0, .y = 61.0});
                                      });
    const auto reopened = decodeNativeDocument(body, {}, reader);
    EXPECT_EQ(reopened.project.associations(), Associations::Known);
    EXPECT_FALSE(reopened.trackerReadingOutdated);
    EXPECT_TRUE(reopened.trackerReadingMigrated);
    EXPECT_EQ(markOf(reopened.project, "mass A", 3), std::nullopt);
    EXPECT_EQ(markOf(reopened.project, "mass A", 1), std::optional(Mark{.x = 111.0, .y = 79.0}));
    EXPECT_EQ(markOf(reopened.project, "mass A", 2), std::optional(Mark{.x = 120.0, .y = 79.5}));
    EXPECT_EQ(markOf(reopened.project, "mass A", 0), std::optional(Mark{.x = 100.0, .y = 80.0}));
    EXPECT_EQ(massOf(reopened.project, "mass A"), 4.0);
    EXPECT_EQ(massOf(reopened.project, "mass B"), 1.5);
    EXPECT_EQ(markOf(reopened.project, "mass B", 0), std::optional(Mark{.x = 51.0, .y = 61.0}));
    // The retained elements keep their baseline nodes, the inserted one has none.
    const auto& marks = std::get<motrack::model::PointMassState>(*named(reopened.project, "mass A").value).marks;
    EXPECT_TRUE(marks.find(0)->node && marks.find(1)->node);
    EXPECT_FALSE(marks.find(2)->node);

    // A field with only deletions keeps them, whatever else the reader fixes.
    auto deleted = baseline();
    deleted.project = withMark(deleted.project, "mass A", 1, std::nullopt);
    deleted.project = withMark(deleted.project, "mass A", 3, std::nullopt);
    const auto onlyDeletions = decodeNativeDocument(encodeNativeDocument(deleted), {}, reader);
    EXPECT_EQ(onlyDeletions.project.associations(), Associations::Known);
    EXPECT_EQ(markOf(onlyDeletions.project, "mass A", 1), std::nullopt);
    EXPECT_EQ(markOf(onlyDeletions.project, "mass A", 3), std::nullopt);
    EXPECT_EQ(markOf(onlyDeletions.project, "mass A", 0), std::optional(Mark{.x = 100.0, .y = 80.0}));
    EXPECT_EQ(massOf(onlyDeletions.project, "mass B"), 1.5);
}

TEST(NativeDocument, AConflictingFieldKeepsEveryStoredValueAndMakesTheDocumentStale)
{
    auto document = baseline();
    auto& project = document.project;
    project = withMark(project, "mass A", 1, Mark{.x = 111.0, .y = 79.0});
    const auto body = encodeNativeDocument(document);
    const auto view = motrack::legacyProject(project);
    const auto expectStale = [&](const WorkspaceDocument& opened, std::uint32_t revision)
    {
        EXPECT_EQ(opened.project.associations(), Associations::Stale);
        EXPECT_TRUE(opened.trackerReadingOutdated);
        EXPECT_FALSE(opened.trackerReadingMigrated);
        EXPECT_EQ(opened.project.readerRevision(), revision);
        // Every stored value is kept, in one frame space: nothing of the reader's reading is mixed in.
        EXPECT_EQ(motrack::legacyProject(opened.project), view);
        for (const auto& object : opened.project.objects())
        {
            EXPECT_FALSE(object.binding);
        }
        // The bindings stay in the file verbatim, ignored: the sidecar entries that named baseline nodes.
        const auto kept = opened.staleBindings.toObject().value("objects").toArray();
        std::size_t bound = 0;
        for (const auto& entry : body.value("objects").toArray())
        {
            if (!entry.toObject().value("path").isNull())
            {
                EXPECT_TRUE(kept.contains(entry));
                ++bound;
            }
        }
        EXPECT_EQ(static_cast<std::size_t>(kept.size()), bound);
        // Standard export refuses, and the note is derived from the saved state, so it returns after a save.
        EXPECT_FALSE(required(motrack::trackerSourceView(opened)).bindings);
        const auto resaved = decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(opened), {});
        EXPECT_EQ(resaved.project.associations(), Associations::Stale);
        EXPECT_EQ(resaved.staleBindings, opened.staleBindings);
        EXPECT_EQ(resaved.project, opened.project);
    };
    const auto current = motrack::model::CURRENT_READER_REVISION;

    // The reader reads the edited element's baseline value differently from the writer's recorded reading.
    const auto edited = decodeNativeDocument(
        body, {}, variantReader(current + 1, [](DocumentParts& parts) { readsMark(parts, "mass A", 1, Mark{.x = 109.0, .y = 78.5}); }));
    expectStale(edited, current);
    EXPECT_EQ(markOf(edited.project, "mass A", 1), std::optional(Mark{.x = 111.0, .y = 79.0}));

    // An edit at frame 1 while the reader reads the unedited frame 3 differently: the whole field keeps its stored
    // values, the earlier reading of frame 3 included, instead of exporting it silently beside the edit.
    const auto unedited = decodeNativeDocument(
        body, {}, variantReader(current + 1, [](DocumentParts& parts) { readsMark(parts, "mass A", 3, Mark{.x = 131.0, .y = 77.25}); }));
    expectStale(unedited, current);
    EXPECT_EQ(markOf(unedited.project, "mass A", 3), std::optional(Mark{.x = 130.0, .y = 77.25}));
    EXPECT_EQ(markOf(unedited.project, "mass A", 1), std::optional(Mark{.x = 111.0, .y = 79.0}));

    // An edited scalar whose reading the reader no longer gives.
    auto weighed = baseline();
    weighed.project = withScalar(weighed.project, named(weighed.project, "mass A").id, "mass", 4.0);
    const auto scalar = decodeNativeDocument(
        encodeNativeDocument(weighed), {}, variantReader(current + 1, [](DocumentParts& parts) { readsMass(parts, "mass A", 2.5); }));
    EXPECT_EQ(scalar.project.associations(), Associations::Stale);
    EXPECT_EQ(massOf(scalar.project, "mass A"), 4.0);

    // Symmetric: a newer writer's edited file opened by this older reader. The values follow the newer revision, which
    // the document keeps, so every later open explains it again.
    const auto writer =
        variantReader(current + 1, [](DocumentParts& parts) { readsMark(parts, "mass A", 3, Mark{.x = 131.0, .y = 77.25}); });
    auto written = document;
    written.project = withMark(writer.import(document.project.baseline()).value(), "mass A", 1, Mark{.x = 111.0, .y = 79.0});
    const auto older = decodeNativeDocument(encodeNativeDocument(written, writer), {});
    EXPECT_EQ(older.project.associations(), Associations::Stale);
    EXPECT_TRUE(older.trackerReadingOutdated);
    EXPECT_EQ(older.project.readerRevision(), current + 1);
    EXPECT_EQ(markOf(older.project, "mass A", 3), std::optional(Mark{.x = 131.0, .y = 77.25}));
    const auto olderAgain = decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(older), {});
    EXPECT_TRUE(olderAgain.trackerReadingOutdated);
    EXPECT_EQ(olderAgain.project, older.project);
}

TEST(NativeDocument, AClassOnlyAnotherReaderTypesKeepsItsCountdownIdentityAndKnownAssociations)
{
    const auto document = baseline();
    const auto& axes = named(document.project, "axes");
    ASSERT_EQ(axes.family(), Family::Unknown);
    ASSERT_EQ(axes.range, AllocationRange::Countdown);
    const auto body = encodeNativeDocument(document);
    // A newer reader types the coordinate axes (here as an independent vector). The file stores no state for them.
    const auto typesAxes = [](DocumentParts& parts)
    {
        slotNamed(parts, "axes").value = std::make_shared<const TypedValue>(motrack::model::VectorState{.name = std::string("axes")});
    };
    const auto current = motrack::model::CURRENT_READER_REVISION;
    const auto newer = decodeNativeDocument(body, {}, variantReader(current + 1, typesAxes));
    EXPECT_EQ(newer.project.associations(), Associations::Known);
    const auto* typed = newer.project.object(axes.id);
    ASSERT_NE(typed, nullptr);
    EXPECT_EQ(typed->family(), Family::Vector);
    EXPECT_EQ(typed->range, AllocationRange::Countdown);
    EXPECT_EQ(typed->binding, axes.binding);
    // The counter still concerns counter identities only.
    EXPECT_EQ(newer.project.nextObjectId(), document.project.nextObjectId());

    // The other way: the newer build wrote typed, unedited state for the class; this reader, which does not type it,
    // takes its own reading and keeps the identity.
    const auto writer = variantReader(current + 1, typesAxes);
    auto written = document;
    written.project = writer.import(document.project.baseline()).value();
    const auto typedBody = encodeNativeDocument(written, writer);
    EXPECT_FALSE(stateOf(typedBody, axes.id).isEmpty());
    const auto older = decodeNativeDocument(typedBody, {});
    EXPECT_EQ(older.project.associations(), Associations::Known);
    EXPECT_EQ(older.project.object(axes.id)->family(), Family::Unknown);
    EXPECT_EQ(older.project, document.project);
    // Edited typed state of a class this reader does not type cannot follow it: every stored value is kept, stale.
    written.project = withScalar(written.project, axes.id, "name", std::string("renamed axes"));
    const auto conflict = decodeNativeDocument(encodeNativeDocument(written, writer), {});
    EXPECT_EQ(conflict.project.associations(), Associations::Stale);
    EXPECT_EQ(std::get<motrack::model::VectorState>(*conflict.project.object(axes.id)->value).name.value(), "renamed axes");
}

TEST(NativeDocument, BindingsThatDoNotHoldOpenTheStoredValuesNativeOnly)
{
    const auto document = edited();
    const auto& project = document.project;
    const auto body = encodeNativeDocument(document);
    const auto view = motrack::legacyProject(project);
    const auto& massA = named(project, "renamed A");
    const auto& vector = named(project, "vector v");
    const auto& axes = named(project, "axes");
    const auto pathOf = [&](ObjectId id)
    {
        QJsonValue path;
        static_cast<void>(withEntry(body, id, [&](QJsonObject& entry) { path = entry.value("path"); }));
        return path;
    };
    const std::vector<std::pair<const char*, QJsonObject>> broken{
        {"a path beyond the baseline's children",
         withEntry(body, massA.id, [](QJsonObject& entry) { entry.insert("path", QJsonArray{QJsonValue(QJsonArray{999, "tracks"})}); })},
        {"a path whose property has another name",
         withEntry(body,
                   massA.id,
                   [](QJsonObject& entry)
                   {
                       auto path = entry.value("path").toArray();
                       auto step = path.at(0).toArray();
                       step.replace(1, "other");
                       path.replace(0, step);
                       entry.insert("path", path);
                   })},
        {"a path that names a property, not an object",
         withEntry(body,
                   massA.id,
                   [](QJsonObject& entry)
                   {
                       auto path = entry.value("path").toArray();
                       path.removeLast();
                       entry.insert("path", path);
                   })},
        {"a path that names an object of another class",
         withEntry(body, massA.id, [&](QJsonObject& entry) { entry.insert("path", pathOf(vector.id)); })},
        {"another class than the baseline's", withEntry(body, axes.id, [](QJsonObject& entry) { entry.insert("class", "other.Class"); })},
        {"an addressable object without an entry",
         [&]
         {
             auto changed = body;
             QJsonArray objects;
             for (const auto& entry : body.value("objects").toArray())
             {
                 if (entry.toObject().value("id") != QString::number(axes.id.value))
                 {
                     objects.append(entry);
                 }
             }
             changed.insert("objects", objects);
             return changed;
         }()},
        {"a bound element the baseline has no frame for",
         withField(body,
                   massA.id,
                   "framedata",
                   [](QJsonObject& field)
                   {
                       auto elements = field.value("elements").toArray();
                       elements.replace(2, QJsonArray{2, true, 120, 79});
                       field.insert("elements", elements);
                   })},
    };
    for (const auto& [what, changed] : broken)
    {
        SCOPED_TRACE(what);
        WorkspaceDocument opened;
        ASSERT_NO_THROW(opened = decodeNativeDocument(changed, {}));
        EXPECT_EQ(opened.project.associations(), Associations::Stale);
        EXPECT_TRUE(motrack::trackerBindingsReset(opened));
        EXPECT_TRUE(opened.staleBindings.toObject().value("objects").isArray());
        const auto shown = motrack::legacyProject(opened.project);
        // Stale associations never lose a measurement: every typed value is the stored one.
        EXPECT_EQ(shown.pointMasses, view.pointMasses);
        EXPECT_EQ(shown.vectors, view.vectors);
        EXPECT_EQ(shown.calibration, view.calibration);
        EXPECT_EQ(shown.clip, view.clip);
        EXPECT_EQ(shown.massUnit, view.massUnit);
        EXPECT_EQ(shown.lengthUnit, view.lengthUnit);
        EXPECT_EQ(shown.timeUnit, view.timeUnit);
        EXPECT_EQ(shown.nextTrackId, view.nextTrackId);
        EXPECT_EQ(opened.project.baseline()->bytes(), project.baseline()->bytes());
    }
    // Two entries on one node are a broken binding too, unless they are one identity twice, which no reader accepts.
    WorkspaceDocument twice;
    ASSERT_NO_THROW(
        twice = decodeNativeDocument(withEntry(body, vector.id, [&](QJsonObject& entry) { entry.insert("path", pathOf(axes.id)); }), {}));
    EXPECT_EQ(twice.project.associations(), Associations::Stale);

    // A baseline this reader refuses to import: the bytes are kept, the values open native-only and the refusal is shown.
    const auto refusing = NativeReader{
        .revision = motrack::model::CURRENT_READER_REVISION,
        .import = [](const std::shared_ptr<const motrack::osp::Source>&) -> std::expected<TrackerDocument, motrack::model::DocumentError>
        { return std::unexpected(motrack::model::DocumentError{.message = "Refused for the test."}); }};
    const auto refused = decodeNativeDocument(body, {}, refusing);
    EXPECT_EQ(refused.project.associations(), Associations::Stale);
    EXPECT_EQ(refused.trackerSourceRefusal, "Refused for the test.");
    EXPECT_FALSE(refused.trackerReadingOutdated);
    EXPECT_FALSE(motrack::trackerBindingsReset(refused));
    EXPECT_EQ(motrack::legacyProject(refused.project).pointMasses, view.pointMasses);
    EXPECT_EQ(refused.project.baseline()->bytes(), project.baseline()->bytes());
}

TEST(NativeDocument, UnbindingKeepsTheUnitLabelsABoundPanelShows)
{
    // A bound panel shows Tracker's reading of its saved labels: an empty time unit as "s". Unbound, a panel shows its
    // labels as stored, so the stale document stores what was shown.
    QTemporaryDir temporary;
    const auto source = temporary.filePath("labels.trk");
    ASSERT_TRUE(writeBytes(source,
                           "<object class=\"org.opensourcephysics.cabrillo.tracker.TrackerPanel\">\n"
                           "    <property name=\"time_unit\" type=\"string\"></property>\n"
                           "    <property name=\"mass_unit\" type=\"string\"></property>\n"
                           "</object>\n"));
    const auto document = motrack::importTrackerDocument(source);
    const auto view = motrack::legacyProject(document.project);
    ASSERT_EQ(view.timeUnit, "s");
    ASSERT_EQ(view.massUnit, "");
    ASSERT_EQ(view.lengthUnit, "m");
    auto body = encodeNativeDocument(document);
    body = withEntry(body, document.project.singleton(Role::Panel)->id, [](QJsonObject& entry) { entry.insert("class", "other.Panel"); });
    const auto opened = decodeNativeDocument(body, {});
    ASSERT_EQ(opened.project.associations(), Associations::Stale);
    EXPECT_EQ(motrack::legacyProject(opened.project), view);
}

TEST(NativeDocument, RefusesNewerVersionsAndRequiredFeaturesWithoutMisreading)
{
    const auto body = encodeNativeDocument(edited());
    EXPECT_EQ(refusal(body), "");
    // A higher version names the newer MoTrack; nothing of it is read.
    EXPECT_EQ(refusal(with(body, "version", 8)),
              "This project was saved by a newer MoTrack (format version 8). Open it with that version.");
    EXPECT_EQ(refusal(QJsonObject{{"format", "MoTrack"}, {"version", 999}}),
              "This project was saved by a newer MoTrack (format version 999). Open it with that version.");
    // A required feature this build does not implement is refused by name, whatever else the file holds.
    EXPECT_EQ(refusal(with(body, "requires", QJsonArray{"view-identities"})),
              "This project needs a newer MoTrack: it requires the feature \"view-identities\". Open it with that version.");
    EXPECT_REFUSED(with(body, "requires", QJsonArray{7}), "a required feature is not a string");
    EXPECT_REFUSED(with(body, "requires", QJsonObject{}), "the required features are not a list");
    EXPECT_REFUSED(with(body, "requires", QJsonValue::Undefined), "the required features are not a list");
    // The versions between the reduced model and the typed one do not exist as standalone documents, and a standalone
    // reader refuses a group envelope.
    EXPECT_EQ(refusal(with(body, "version", 6)), "Invalid MoTrack workspace.");
    EXPECT_EQ(refusal(with(body, "kind", "archive-group")), "Invalid MoTrack workspace.");
    EXPECT_EQ(refusal(with(body, "format", "Other")), "Invalid MoTrack workspace.");
    EXPECT_EQ(refusal(with(body, "version", 7.5)), "Invalid MoTrack workspace.");
    EXPECT_EQ(refusal(with(body, "version", "7")), "Invalid MoTrack workspace.");

    // What a build before version 7 does with this body: its reader accepted versions 1 to 5 only and refused
    // everything else before reading any other key ("Invalid MoTrack workspace."), as the version-5 reader kept here
    // still does for a version it does not know. The body holds none of the keys that reader requires, so even a
    // reader that ignored the version could not take it for a reduced model.
    for (const auto* key : {"trackerSource", "trackerVersion", "pointMasses", "clip", "movie", "movieFrameTimes", "embeddedArchive"})
    {
        EXPECT_FALSE(body.contains(key)) << key;
    }
    EXPECT_THROW(static_cast<void>(motrack::detail::decodeReducedDocument(body, {})), motrack::ProjectError);
    for (const int version : {1, 2, 3, 4, 5})
    {
        EXPECT_THROW(static_cast<void>(motrack::detail::decodeReducedDocument(with(body, "version", version), {})), motrack::ProjectError)
            << version;
    }
}

TEST(NativeDocument, KeepsUnknownExtensionsUnchanged)
{
    auto document = edited();
    const QJsonObject extensions{{"org.example.notes", QJsonObject{{"text", "kept"}, {"list", QJsonArray{1, 2.5, QJsonValue::Null, true}}}},
                                 {"later.layout", "opaque"}};
    const auto body = with(encodeNativeDocument(document), "extensions", extensions);
    const auto opened = decodeNativeDocument(body, {});
    EXPECT_EQ(opened.nativeExtensions, extensions);
    // Written back unchanged, also after an edit.
    auto changed = opened;
    changed.project = withScalar(changed.project, named(changed.project, "created").id, "mass", 9.0);
    const auto resaved = motrack::detail::encodeWorkspaceDocument(changed);
    EXPECT_EQ(resaved.value("extensions"), QJsonValue(extensions));
    EXPECT_EQ(decodeNativeDocument(resaved, {}).nativeExtensions, extensions);
    EXPECT_REFUSED(with(body, "extensions", QJsonArray{}), "the extensions are not an object");
    EXPECT_REFUSED(with(body, "extensions", "text"), "the extensions are not an object");
}

TEST(NativeDocument, RejectsInvalidEnvelopesIdentitiesAndSidecars)
{
    const auto document = edited();
    const auto& project = document.project;
    const auto body = encodeNativeDocument(document);
    const auto& massA = named(project, "renamed A");
    const auto& created = named(project, "created");
    ASSERT_EQ(refusal(body), "");

    EXPECT_REFUSED(with(body, "future", 1), "the document holds the unknown key \"future\"");
    for (const auto& revision : {QJsonValue(-1), QJsonValue(1.5), QJsonValue("3"), QJsonValue(QJsonValue::Undefined), QJsonValue(1e12)})
    {
        EXPECT_REFUSED(with(body, "readerRevision", revision), "the reader revision is invalid");
    }
    for (const auto& id : {QJsonValue(QJsonValue::Undefined),
                           QJsonValue(QJsonValue::Null),
                           QJsonValue(4),
                           QJsonValue("0"),
                           QJsonValue("-1"),
                           QJsonValue("+1"),
                           QJsonValue("01"),
                           QJsonValue("1 "),
                           QJsonValue("1.0"),
                           QJsonValue("18446744073709551616"),
                           QJsonValue("999999999999999999999999999999999999999999")})
    {
        EXPECT_REFUSED(with(body, "nextObjectId", id), "the identity counter is not a positive decimal string");
        EXPECT_REFUSED(with(body, "countdownLowWater", id), "the countdown low-water mark is not a positive decimal string");
        EXPECT_REFUSED(withEntry(body, massA.id, [&](QJsonObject& entry) { entry.insert("id", id); }),
                       "an object identity is not a positive decimal string");
    }
    // Identity ranges and uniqueness.
    EXPECT_REFUSED(with(body, "nextObjectId", QString::number(created.id.value)), "an object identity lies outside its allocation range");
    EXPECT_REFUSED(with(body, "countdownLowWater", QString::number(project.countdownLowWater() + 1)),
                   "an object identity lies outside its allocation range");
    EXPECT_REFUSED(withEntry(body, created.id, [&](QJsonObject& entry) { entry.insert("id", QString::number(massA.id.value)); }),
                   "an object identity is used twice");
    EXPECT_REFUSED(withEntry(body, massA.id, [](QJsonObject& entry) { entry.insert("range", "countdown"); }),
                   "an object identity lies outside its allocation range");
    EXPECT_REFUSED(with(withEntry(body, project.singleton(Role::Clip)->id, [](QJsonObject& entry) { entry.insert("range", "counter"); }),
                        "nextObjectId",
                        QString::number(std::numeric_limits<std::uint64_t>::max())),
                   "an object that is not a track holds a counter identity");
    // Sidecar entries.
    EXPECT_REFUSED(with(body, "objects", QJsonObject{}), "the objects are not a list");
    EXPECT_REFUSED(with(body, "objects", QJsonArray{5}), "an object entry is not an object");
    EXPECT_REFUSED(with(body, "objects", QJsonArray{}), "a typed state names no object");
    EXPECT_REFUSED(with(with(body, "objects", QJsonArray{}), "state", QJsonObject{}), "A document has exactly one panel");
    // An object whose family does not fit its role contradicts the file itself, whatever the reader.
    EXPECT_REFUSED(withEntry(body, project.singleton(Role::Clip)->id, [](QJsonObject& entry) { entry.insert("role", "coords"); }),
                   "Document object does not belong to its role");
    const auto entryRefused = [&](const char* key, const QJsonValue& value, const char* part)
    {
        EXPECT_REFUSED(withEntry(body,
                                 massA.id,
                                 [&](QJsonObject& entry)
                                 {
                                     if (value.isUndefined())
                                     {
                                         entry.remove(QString::fromLatin1(key));
                                     }
                                     else
                                     {
                                         entry.insert(QString::fromLatin1(key), value);
                                     }
                                 }),
                       part);
    };
    entryRefused("unknown", 1, "an object entry holds the unknown key \"unknown\"");
    entryRefused("range", "middle", "an object's allocation range is invalid");
    entryRefused("range", QJsonValue::Undefined, "an object's allocation range is invalid");
    entryRefused("role", "tracks", "an object's role is invalid");
    entryRefused("role", 3, "an object's role is invalid");
    entryRefused("state", "deleted", "an object's state is invalid");
    entryRefused("class", QJsonValue::Null, "an object class is not a string");
    entryRefused("path", QJsonValue::Undefined, "an object entry has no baseline path");
    entryRefused("path", "tracks/0", "an object's baseline path is not a list");
    entryRefused("path", QJsonArray{QJsonValue(QJsonArray{0})}, "a baseline path step is not a pair");
    entryRefused("path", QJsonArray{"tracks"}, "a baseline path step is not a pair");
    entryRefused("path", QJsonArray{QJsonValue(QJsonArray{-1, "tracks"})}, "a baseline path ordinal is invalid");
    entryRefused("path", QJsonArray{QJsonValue(QJsonArray{0.5, "tracks"})}, "a baseline path ordinal is invalid");
    entryRefused("path", QJsonArray{QJsonValue(QJsonArray{0, 7})}, "a baseline path name is invalid");
    entryRefused("label", "bound", "an object bound to the baseline stores a label");
    QJsonArray deep;
    for (int step = 0; step < 257; ++step)
    {
        deep.append(QJsonArray{0, "p"});
    }
    entryRefused("path", deep, "an object's baseline path is too deep");
    // A lone surrogate has no UTF-8 form.
    entryRefused("class", QString(QChar(0xD800)), "an object class is not a string");
    // A removed object exists only as its baseline node; a created one that was removed left the document.
    EXPECT_REFUSED(withEntry(body, created.id, [](QJsonObject& entry) { entry.insert("state", "removed"); }),
                   "a removed object has no baseline path");

    // Associations and the baseline.
    EXPECT_REFUSED(with(body, "associations", "bound"), "the associations are invalid");
    EXPECT_REFUSED(with(body, "associations", QJsonValue::Undefined), "the associations are invalid");
    EXPECT_REFUSED(with(body, "associations", "none"), "the associations do not match the baseline");
    EXPECT_REFUSED(with(body, "baseline", QJsonValue::Null), "the associations do not match the baseline");
    EXPECT_REFUSED(with(body, "baseline", QJsonValue::Undefined), "the baseline is neither null nor an object");
    EXPECT_REFUSED(with(body, "baseline", "xml"), "the baseline is neither null nor an object");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{}), "the baseline does not hold exactly one form");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xml", "text"}}), "the baseline holds an unknown form");
    const auto encoded = body.value("baseline").toObject().value("xmlBase64").toString();
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", encoded}, {"archiveMember", "a.trk"}}),
                   "the baseline does not hold exactly one form");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", 1}}), "the baseline's XML is not Base64 text");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", "%%%="}}), "the baseline's XML is not canonical Base64");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", encoded + "\n"}}), "the baseline's XML is not canonical Base64");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", QString::fromUtf8("\xE2\x98\x83")}}),
                   "the baseline's XML is not canonical Base64");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", QString::fromLatin1(QByteArray("not XML").toBase64())}}),
                   "The copy of the original Tracker file kept in this MoTrack project can no longer be read");
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"archiveMember", "a.trk"}}),
                   "the baseline names an archive member that is not the document's");
    // An oversized baseline is refused by its encoded length, before anything is decoded.
    const auto oversized = QString((static_cast<qsizetype>(motrack::MAX_TRACKER_XML_BYTES) + 2) / 3 * 4 + 4, QChar('A'));
    EXPECT_REFUSED(with(body, "baseline", QJsonObject{{"xmlBase64", oversized}}), "the baseline exceeds the Tracker XML size limit");
    // Objects with baseline paths need known associations, and stale bindings stale ones.
    EXPECT_REFUSED(with(body, "associations", "unknown"), "an object has a baseline path although the associations are not known");
    EXPECT_REFUSED(with(body, "staleBindings", QJsonValue::Null), "stale bindings are stored although the associations are not stale");
    auto stale = body;
    stale.insert("associations", "stale");
    QJsonArray unbound;
    auto unboundState = body.value("state").toObject();
    for (const auto& entry : body.value("objects").toArray())
    {
        auto object = entry.toObject();
        if (object.value("state") == "live")
        {
            object.insert("path", QJsonValue::Null);
            unbound.append(object);
        }
        else
        {
            unboundState.remove(object.value("id").toString());
        }
    }
    stale.insert("objects", unbound);
    stale.insert("state", unboundState);
    // Stale associations always say what they keep, null included.
    EXPECT_REFUSED(stale, "the stale bindings are neither null nor an object");
    stale.insert("staleBindings", QJsonValue::Null);
    EXPECT_REFUSED(stale, "an object without a baseline path records baseline readings");
    EXPECT_REFUSED(with(stale, "staleBindings", QJsonArray{}), "the stale bindings are neither null nor an object");
    EXPECT_REFUSED(with(stale, "staleBindings", 5), "the stale bindings are neither null nor an object");
}

TEST(NativeDocument, RejectsInvalidTypedState)
{
    const auto document = edited();
    const auto& project = document.project;
    const auto body = encodeNativeDocument(document);
    const auto& massA = named(project, "renamed A");
    const auto& created = named(project, "created");
    const auto withState = [&](const QString& key, const QJsonValue& value)
    {
        auto changed = body;
        auto state = changed.value("state").toObject();
        if (value.isUndefined())
        {
            state.remove(key);
        }
        else
        {
            state.insert(key, value);
        }
        changed.insert("state", state);
        return changed;
    };
    const auto massKey = QString::number(massA.id.value);
    const auto massState = stateOf(body, massA.id);
    const auto withMassState = [&](const char* key, const QJsonValue& value)
    {
        auto changed = massState;
        changed.insert(QString::fromLatin1(key), value);
        return withState(massKey, changed);
    };
    const auto withMassField = [&](const char* field, const QJsonValue& value)
    {
        auto fields = massState.value("fields").toObject();
        if (value.isUndefined())
        {
            fields.remove(QString::fromLatin1(field));
        }
        else
        {
            fields.insert(QString::fromLatin1(field), value);
        }
        return withMassState("fields", fields);
    };
    EXPECT_REFUSED(with(body, "state", QJsonArray{}), "the typed state is not an object");
    EXPECT_REFUSED(withState("first", massState), "a typed state's key is not an object identity");
    EXPECT_REFUSED(withState("01", massState), "a typed state's key is not an object identity");
    EXPECT_REFUSED(withState("987654", massState), "a typed state names no object");
    EXPECT_REFUSED(withState(massKey, 5), "an object's state is not an object");
    EXPECT_REFUSED(withMassState("extra", 1), "an object's state holds the unknown key \"extra\"");
    // A family or field this build does not know is refused, never dropped.
    EXPECT_REFUSED(withMassState("family", "tape-measure"), "the typed family \"tape-measure\" is unknown");
    EXPECT_REFUSED(withMassState("family", "unknown"), "the typed family \"unknown\" is unknown");
    EXPECT_REFUSED(withMassField("color", QJsonObject{{"value", "red"}}), "the field \"color\" is unknown");
    // Every version-7 file stores these fields. One that lacks one is damaged: opening it with the baseline's value
    // would undo the edit without a word, at any revision. It is refused, or opens and lists what is missing.
    for (const auto revision : {motrack::model::CURRENT_READER_REVISION, motrack::model::CURRENT_READER_REVISION - 1})
    {
        for (const auto* const field : {"mass", "name", "framedata", "keyFrames"})
        {
            const auto damaged = with(withMassField(field, QJsonValue::Undefined), "readerRevision", static_cast<int>(revision));
            const auto opened = decodeNativeDocument(damaged, {});
            EXPECT_EQ(opened.project.associations(), motrack::model::Associations::Stale);
            ASSERT_EQ(opened.missingData.size(), 1u);
            EXPECT_EQ(opened.missingData.front().object, massA.id);
            EXPECT_EQ(opened.missingData.front().withheld, std::string_view(field) != "name");
            ASSERT_EQ(opened.missingData.front().fields.size(), 1u);
            EXPECT_EQ(opened.missingData.front().fields.front().id, field);
            EXPECT_TRUE(opened.missingData.front().fields.front().foundNow);
        }
    }
    // A field that a later build adds is absent from earlier files, never an edit: a bound object takes the reader's
    // reading of it and keeps every stored field. `mass` and then `framedata` stand in for that field.
    for (const auto revision : {motrack::model::CURRENT_READER_REVISION, motrack::model::CURRENT_READER_REVISION - 1})
    {
        const auto without = [&](const char* field)
        {
            auto reader = motrack::detail::currentNativeReader();
            reader.requiresField = [field](Family family, std::string_view id)
            {
                return id != field && motrack::detail::isFirstVersion7Field(family, id);
            };
            return decodeNativeDocument(
                with(withMassField(field, QJsonValue::Undefined), "readerRevision", static_cast<int>(revision)), {}, reader);
        };
        const auto untyped = without("mass");
        EXPECT_EQ(untyped.project.associations(), Associations::Known);
        EXPECT_EQ(massOf(untyped.project, "renamed A"), 2.0);
        EXPECT_EQ(markOf(untyped.project, "renamed A", 1), std::optional(Mark{.x = 111.5, .y = 78.25}));
        const auto unframed = without("framedata");
        EXPECT_EQ(unframed.project.associations(), Associations::Known);
        EXPECT_EQ(massOf(unframed.project, "renamed A"), 3.0);
        EXPECT_EQ(markOf(unframed.project, "renamed A", 1), std::optional(Mark{.x = 110.0, .y = 78.5}));
        EXPECT_EQ(markOf(unframed.project, "renamed A", 3), std::optional(Mark{.x = 130.0, .y = 77.25}));
    }
    EXPECT_REFUSED(withMassState("family", "vector"), "is unknown");
    EXPECT_REFUSED(withMassField("mass", 3), "a field is not an object");
    EXPECT_REFUSED(withMassField("mass", QJsonObject{}), "a field has no value");
    EXPECT_REFUSED(withMassField("mass", QJsonObject{{"value", 3}, {"old", 2}}), "a field holds the unknown key \"old\"");
    // Values have the type of their field; numbers are finite JSON numbers or the named values.
    for (const auto& value : {QJsonValue("3"),
                              QJsonValue(true),
                              QJsonValue(QJsonValue::Null),
                              QJsonValue(QJsonArray{3}),
                              QJsonValue("nan"),
                              QJsonValue("3,5"),
                              QJsonValue(QJsonObject{{"unread", "lost"}}),
                              QJsonValue(QJsonObject{{"unread", "missing"}, {"more", 1}}),
                              QJsonValue(QJsonObject{{"value", 3}})})
    {
        EXPECT_REFUSED(withMassField("mass", QJsonObject{{"value", value}}), "the field \"mass\" holds an invalid value");
    }
    for (const auto& value : {QJsonValue(3), QJsonValue(QJsonArray{"a"}), QJsonValue(QString(QChar(0xDC00)))})
    {
        EXPECT_REFUSED(withMassField("name", QJsonObject{{"value", value}}), "the field \"name\" holds an invalid value");
    }
    for (const auto& value : {QJsonValue(QJsonArray{0.5}), QJsonValue(QJsonArray{0, "1"}), QJsonValue(QJsonArray{3e9}), QJsonValue(4)})
    {
        EXPECT_REFUSED(withMassField("keyFrames", QJsonObject{{"value", value}}), "the field \"keyFrames\" holds an invalid value");
    }
    EXPECT_REFUSED(withMassField("keyFrames", QJsonObject{{"value", QJsonArray{"a", "b"}}}),
                   "the field \"keyFrames\" holds a value of another type");
    EXPECT_EQ(refusal(withMassField("mass", QJsonObject{{"value", "NaN"}, {"base", 2}})), "");
    EXPECT_EQ(refusal(withMassField("mass", QJsonObject{{"value", "-0"}, {"base", 2}})), "");
    EXPECT_REFUSED(withMassField("mass", QJsonObject{{"value", 2}, {"base", 2}}), "an edited field's reading equals its value");
    // Frame elements: ascending frames from 0, a binding flag, the family's number of finite values.
    const auto frames = massState.value("fields").toObject().value("framedata").toObject();
    const auto withElements = [&](const QJsonValue& elements)
    {
        auto changed = frames;
        changed.insert("elements", elements);
        return withMassField("framedata", changed);
    };
    const auto withBase = [&](const QJsonValue& base)
    {
        auto changed = frames;
        changed.insert("base", base);
        return withMassField("framedata", changed);
    };
    EXPECT_REFUSED(withElements(QJsonValue::Undefined), "a frame-keyed field has no element list");
    EXPECT_REFUSED(withElements(QJsonArray{5}), "a frame element is not a list");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{0})}), "a frame element is not a list");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{-1, false, 1, 2})}), "a frame number is invalid");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{0.5, false, 1, 2})}), "a frame number is invalid");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{3e9, false, 1, 2})}), "a frame number is invalid");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonArray{1, false, 1, 2}, QJsonArray{1, false, 1, 2}}),
                   "frame elements are not in ascending frame order");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonArray{2, false, 1, 2}, QJsonArray{1, false, 1, 2}}),
                   "frame elements are not in ascending frame order");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{0, 1, 1, 2})}), "a frame element's binding flag is invalid");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{0, false, 1})}), "a frame element has the wrong number of values");
    EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{0, false, 1, 2, 3})}), "a frame element has the wrong number of values");
    for (const auto& number : {QJsonValue("NaN"), QJsonValue("Infinity"), QJsonValue(QJsonValue::Null), QJsonValue("1"), QJsonValue(true)})
    {
        EXPECT_REFUSED(withElements(QJsonArray{QJsonValue(QJsonArray{0, false, 1, number})}), "a frame element holds an invalid number");
    }
    EXPECT_REFUSED(withBase(QJsonArray{}), "an edited frame-keyed field lists no reading");
    EXPECT_REFUSED(withBase(QJsonObject{}), "a frame-keyed field's readings are not a list");
    EXPECT_REFUSED(withBase(QJsonArray{QJsonValue(QJsonArray{1})}), "a frame reading is not a pair");
    EXPECT_REFUSED(withBase(QJsonArray{QJsonValue(QJsonArray{1, 5})}), "a frame reading is invalid");
    EXPECT_REFUSED(withBase(QJsonArray{QJsonValue(QJsonArray{1, QJsonArray{1}})}), "a frame element has the wrong number of values");
    EXPECT_REFUSED(withBase(QJsonArray{QJsonArray{3, QJsonArray{1, 2}}, QJsonArray{1, QJsonArray{1, 2}}}),
                   "frame readings are not in ascending frame order");
    // An absent reading belongs to an inserted element, which the elements must hold.
    EXPECT_REFUSED(withBase(QJsonArray{QJsonValue(QJsonArray{7, QJsonValue::Null})}), "a frame reading names no element");
    // Readings and bound elements need a baseline node.
    EXPECT_REFUSED(withField(body, created.id, "mass", [](QJsonObject& field) { field.insert("base", 2); }),
                   "an object without a baseline path records baseline readings");
    EXPECT_REFUSED(withField(body,
                             created.id,
                             "framedata",
                             [](QJsonObject& field) { field.insert("elements", QJsonArray{QJsonValue(QJsonArray{4, true, 40, 41})}); }),
                   "an object without a baseline path records baseline readings");
    // An Unknown object stores no typed state, and a typed one no label.
    EXPECT_REFUSED(withEntry(body, created.id, [](QJsonObject& entry) { entry.insert("label", "created"); }),
                   "a typed object stores a label");
}

TEST(NativeDocument, TheRequiredFieldsAreTheOnesTheFirstWriterStores)
{
    // A descriptor that a later build adds must not join the required fields: files saved before it lack the field.
    // Leave the list alone then, and name the new field here as one that may be missing.
    for (const auto family :
         {Family::Panel, Family::Clip, Family::Video, Family::ClipControl, Family::Coordinates, Family::PointMass, Family::Vector})
    {
        for (const auto& field : motrack::model::fieldDescriptors(family))
        {
            EXPECT_TRUE(motrack::detail::isFirstVersion7Field(family, field.id)) << motrack::model::familyName(family) << ' ' << field.id;
        }
    }
    EXPECT_FALSE(motrack::detail::isFirstVersion7Field(Family::PointMass, "color"));
    EXPECT_FALSE(motrack::detail::isFirstVersion7Field(Family::Unknown, "name"));
}

TEST(NativeDocument, RefusesAnObjectWhoseStateIsMissingOrUnexpected)
{
    // Without its state, a created track would open without its name, mass and marks, and a bound one as its baseline.
    auto document = edited();
    auto created = motrack::model::createTrack(document.project, Family::PointMass, "created here");
    ASSERT_TRUE(created.has_value());
    const auto createdId = created->object.id;
    document.project = applied(document.project, *created);
    document.project = withScalar(document.project, createdId, "mass", 4.5);
    const auto body = encodeNativeDocument(document);
    EXPECT_EQ(refusal(body), "");
    const auto all = [](ObjectId id)
    {
        return std::vector{std::to_string(id.value) + ":all"};
    };
    const auto bound = named(document.project, "renamed A").id;
    // A track is withheld, so it has none of those values and is listed.
    for (const auto id : {createdId, bound})
    {
        const auto opened = decodeNativeDocument(withoutState(body, id), {});
        ASSERT_EQ(opened.missingData.size(), 1u);
        EXPECT_EQ(opened.missingData.front().object, id);
        EXPECT_EQ(opened.missingData.front().fields.front().kind, motrack::MissingKind::WholeObject);
        const auto* state = std::get_if<motrack::model::UnknownState>(opened.project.object(id)->value.get());
        ASSERT_NE(state, nullptr);
        EXPECT_TRUE(state->withheld);
        EXPECT_FALSE(state->label); // Never the baseline's name.
    }
    for (const auto role : {motrack::model::Role::Panel, motrack::model::Role::Clip, motrack::model::Role::ClipControl})
    {
        const auto* object = document.project.singleton(role);
        ASSERT_NE(object, nullptr);
        EXPECT_EQ(refusedMissing(withoutState(body, object->id)), all(object->id));
    }
    for (const auto* const field : {"mass", "keyFrames"})
    {
        const auto opened = decodeNativeDocument(withoutField(body, createdId, field), {});
        ASSERT_EQ(opened.missingData.size(), 1u);
        EXPECT_TRUE(opened.missingData.front().withheld);
        EXPECT_EQ(opened.missingData.front().name, "created here");
    }
    // The entry says whether it is typed, because the class cannot: an object the import cannot present is Unknown
    // whatever its class. A contradiction in either direction, or no answer, is damage.
    EXPECT_REFUSED(withEntry(body, bound, [](QJsonObject& entry) { entry.insert("typed", false); }),
                   "an object that is not typed has a state");
    const auto unknown = named(document.project, "axes").id;
    EXPECT_EQ(refusedMissing(withEntry(body, unknown, [](QJsonObject& entry) { entry.insert("typed", true); })), all(unknown));
    EXPECT_REFUSED(withEntry(body, bound, [](QJsonObject& entry) { entry.remove("typed"); }),
                   "an object entry does not say whether it is typed");
    EXPECT_REFUSED(withEntry(body, bound, [](QJsonObject& entry) { entry.insert("typed", 1); }),
                   "an object entry does not say whether it is typed");
}

TEST(MissingData, FieldsThatNoResultNeedsStayWithoutAValueUntilTheyAreSet)
{
    const auto document = edited();
    const auto body = encodeNativeDocument(document);
    EXPECT_FALSE(body.contains("missing"));
    const auto mass = named(document.project, "renamed A").id;
    const auto panel = document.project.singleton(Role::Panel)->id;
    const auto control = document.project.singleton(Role::ClipControl)->id;
    struct Case
    {
        ObjectId object;
        const char* field;
        motrack::MissingKind kind;
    };
    using Kind = motrack::MissingKind;
    for (const auto& [object, field, kind] : {Case{.object = mass, .field = "name", .kind = Kind::TrackName},
                                              Case{.object = panel, .field = "description", .kind = Kind::Description},
                                              Case{.object = panel, .field = "selectedtrack", .kind = Kind::SelectedTrack},
                                              Case{.object = panel, .field = "semantic_version", .kind = Kind::SavedVersion},
                                              Case{.object = control, .field = "rate", .kind = Kind::PlaybackRate},
                                              Case{.object = control, .field = "frame", .kind = Kind::CurrentFrame},
                                              Case{.object = control, .field = "looping", .kind = Kind::Looping}})
    {
        SCOPED_TRACE(field);
        const auto opened = decodeNativeDocument(withoutField(body, object, field), {});
        ASSERT_EQ(opened.missingData.size(), 1u);
        EXPECT_FALSE(opened.missingData.front().withheld);
        EXPECT_EQ(opened.missingData.front().fields, (std::vector{motrack::MissingField{.id = field, .kind = kind, .foundNow = true}}));
        EXPECT_TRUE(motrack::detail::foundDamage(opened));
        // Not a default, and not the baseline's value.
        const auto value = required(motrack::model::fieldValue(*opened.project.object(object)->value, field));
        EXPECT_EQ(value,
                  required(motrack::model::fieldValue(
                      TypedValue(*decodeNativeDocument(withField(body,
                                                                 object,
                                                                 field,
                                                                 [](QJsonObject& stored)
                                                                 { stored = QJsonObject{{"value", QJsonObject{{"unread", "missing"}}}}; }),
                                                       {})
                                      .project.object(object)
                                      ->value),
                      field)));
        // A saved copy lists it as known, and marks the value as lost. Opening and saving it again changes nothing.
        const auto saved = motrack::detail::encodeWorkspaceDocument(opened);
        EXPECT_EQ(fieldOf(saved, object, field), (QJsonObject{{"lost", true}}));
        const auto again = decodeNativeDocument(saved, {});
        EXPECT_FALSE(motrack::detail::foundDamage(again));
        EXPECT_TRUE(motrack::detail::sameNativeDocument(again, opened));
        EXPECT_EQ(motrack::detail::encodeWorkspaceDocument(again), saved);
        // Lost again: the marker itself is missing, so this is new damage although the field is listed.
        EXPECT_TRUE(motrack::detail::foundDamage(decodeNativeDocument(withoutField(saved, object, field), {})));
        // A file that lost its list is not read as if the value had never been saved.
        EXPECT_REFUSED(with(saved, "missing", QJsonValue::Undefined), "a field is marked as lost and not listed");
    }
    // A new value is kept, and so is the record. Deleting the track keeps the record too.
    auto opened = decodeNativeDocument(withoutField(body, mass, "name"), {});
    EXPECT_EQ(opened.missingData.front().name, "");
    opened.project = withScalar(opened.project, mass, "name", std::string("new name"));
    const auto saved = motrack::detail::encodeWorkspaceDocument(opened);
    EXPECT_EQ(fieldOf(saved, mass, "name").value("value"), "new name");
    auto again = decodeNativeDocument(saved, {});
    ASSERT_EQ(again.missingData.size(), 1u);
    EXPECT_EQ(again.missingData.front().name, "new name");
    again.project = applied(again.project, motrack::model::Remove{.object = mass});
    const auto removed = decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(again), {});
    ASSERT_EQ(removed.missingData.size(), 1u);
    EXPECT_EQ(removed.missingData.front().object, mass);
    EXPECT_EQ(removed.missingData.front().fields.front().kind, Kind::TrackName);
}

TEST(MissingData, OnlyUndoCanTakeAwayTheNewValueOfALostField)
{
    const auto document = edited();
    const auto body = encodeNativeDocument(document);
    const auto mass = named(document.project, "renamed A").id;
    const auto panel = document.project.singleton(Role::Panel)->id;
    const auto control = document.project.singleton(Role::ClipControl)->id;
    // No new command writes a missing value: not over the stored one, and not over a lost one.
    const CommandValue missing = motrack::osp::DecodeError::Missing;
    for (const auto& [id, field] : {std::pair{mass, "name"},
                                    std::pair{panel, "description"},
                                    std::pair{panel, "selectedtrack"},
                                    std::pair{panel, "semantic_version"},
                                    std::pair{control, "rate"},
                                    std::pair{control, "frame"},
                                    std::pair{control, "looping"}})
    {
        SCOPED_TRACE(field);
        for (const auto& project : {document.project, decodeNativeDocument(withoutField(body, id, field), {}).project})
        {
            const auto current = required(motrack::model::fieldValue(*project.object(id)->value, field));
            const auto prepared = motrack::model::prepare(
                project,
                motrack::model::SetField{.object = id, .field = field, .frame = std::nullopt, .before = current, .after = missing});
            EXPECT_FALSE(prepared.has_value());
        }
    }
    // Undo gives the lost value back, and redo the new one. Each is saved as what it is, and the record stays.
    auto opened = decodeNativeDocument(withoutField(body, mass, "name"), {});
    motrack::model::DocumentHistory history;
    const auto before = required(motrack::model::fieldValue(*opened.project.object(mass)->value, "name"));
    EXPECT_EQ(before, missing);
    ASSERT_TRUE(
        history.apply(opened.project,
                      motrack::model::SetField{
                          .object = mass, .field = "name", .frame = std::nullopt, .before = before, .after = std::string("new name")}));
    const auto check = [&](const QJsonObject& stored)
    {
        const auto saved = motrack::detail::encodeWorkspaceDocument(opened);
        EXPECT_EQ(fieldOf(saved, mass, "name"), stored);
        const auto again = decodeNativeDocument(saved, {});
        ASSERT_EQ(again.missingData.size(), 1u);
        EXPECT_FALSE(motrack::detail::foundDamage(again));
    };
    check({{"value", "new name"}});
    ASSERT_TRUE(history.undo(opened.project));
    check({{"lost", true}});
    ASSERT_TRUE(history.redo(opened.project));
    check({{"value", "new name"}});
}

TEST(MissingData, ARemovedTrackWithDamagedDataIsListedAndStaysRemoved)
{
    // The point mass "mass B" and the vector of the fixture, removed.
    auto document = edited();
    const auto mass = named(document.project, "mass B").id;
    ObjectId vector;
    for (const auto& object : document.project.objects())
    {
        if (object.family() == Family::Vector && object.state == ObjectState::Live)
        {
            vector = object.id;
        }
    }
    ASSERT_TRUE(vector.isValid());
    const auto vectorName = required(motrack::model::graphLabel(*document.project.object(vector)));
    document.project = applied(document.project, motrack::model::Remove{.object = vector});
    ASSERT_EQ(document.project.object(vector)->state, ObjectState::Removed);
    const auto live = named(document.project, "renamed A").id;
    const auto body = encodeNativeDocument(document);
    const auto whole = decodeNativeDocument(withoutField(body, document.project.singleton(Role::Panel)->id, "description"), {});

    const auto check = [&](const QJsonObject& damaged, ObjectId id, const std::string& name, const std::vector<std::string>& lost)
    {
        auto opened = decodeNativeDocument(damaged, {});
        EXPECT_EQ(opened.project.associations(), motrack::model::Associations::Stale);
        ASSERT_EQ(opened.missingData.size(), 1u);
        const auto& data = opened.missingData.front();
        EXPECT_EQ(data.object, id);
        EXPECT_TRUE(data.removed);
        EXPECT_FALSE(data.withheld);
        EXPECT_TRUE(data.kept.isEmpty());
        EXPECT_EQ(data.name, name);
        EXPECT_TRUE(motrack::detail::foundDamage(opened));
        std::vector<std::string> listed;
        listed.reserve(data.fields.size());
        for (const auto& field : data.fields)
        {
            listed.push_back(field.id);
        }
        EXPECT_EQ(listed, lost);
        // The track is not in the document, and every other object is as in another damaged file.
        EXPECT_EQ(opened.project.object(id), nullptr);
        ASSERT_EQ(opened.project.objects().size(), whole.project.objects().size());
        for (const auto& object : whole.project.objects())
        {
            if (object.role != Role::Panel)
            {
                EXPECT_EQ(*opened.project.object(object.id)->value, *object.value);
            }
        }
        // Saving and opening it again finds nothing new, and edits, undo, redo and Revert keep the record.
        const auto saved = motrack::detail::encodeWorkspaceDocument(opened);
        EXPECT_TRUE(stateOf(saved, id).isEmpty());
        const auto again = decodeNativeDocument(saved, {});
        EXPECT_FALSE(motrack::detail::foundDamage(again));
        EXPECT_TRUE(motrack::detail::sameNativeDocument(again, opened));
        EXPECT_EQ(motrack::detail::encodeWorkspaceDocument(again), saved);
        EXPECT_EQ(again.missingData.front().name, "");
        const auto records = saved.value("missing");
        motrack::DocumentSession session;
        session.replace(opened, "damaged.motrack");
        const auto same = [&]
        {
            return session.document.project.object(id) == nullptr &&
                   motrack::detail::encodeWorkspaceDocument(session.document).value("missing") == records;
        };
        ASSERT_TRUE(session.history.createPointMass(session.document.project, "new"));
        EXPECT_TRUE(same());
        ASSERT_TRUE(session.history.undo(session.document.project));
        EXPECT_TRUE(same());
        ASSERT_TRUE(session.history.redo(session.document.project));
        EXPECT_TRUE(same());
        ASSERT_TRUE(session.restoreSavedProject());
        EXPECT_TRUE(same());
        EXPECT_THROW(motrack::requireUndamaged(opened), motrack::DamagedProjectExportError);
    };
    for (const auto& [id, family, name] :
         {std::tuple{mass, Family::PointMass, std::string("mass B")}, std::tuple{vector, Family::Vector, vectorName}})
    {
        SCOPED_TRACE(name);
        for (const auto& descriptor : motrack::model::fieldDescriptors(family))
        {
            const std::string field(descriptor.id);
            SCOPED_TRACE(field);
            check(withoutField(body, id, field.c_str()), id, field == "name" ? "" : name, {field});
        }
        check(withoutField(withoutField(body, id, "name"), id, "framedata"), id, "", {"framedata", "name"});
        check(withoutState(body, id), id, "", {""});
    }

    // A removed and a live track in one file.
    const auto both = decodeNativeDocument(withoutField(withoutField(body, live, "mass"), mass, "mass"), {});
    ASSERT_EQ(both.missingData.size(), 2u);
    for (const auto& data : both.missingData)
    {
        EXPECT_EQ(data.removed, data.object == mass);
        EXPECT_EQ(data.withheld, data.object == live);
    }
    const auto saved = motrack::detail::encodeWorkspaceDocument(both);
    EXPECT_TRUE(motrack::detail::sameNativeDocument(decodeNativeDocument(saved, {}), both));

    // Contradictions are refused.
    const auto withRemoved = [&saved, mass](const std::function<void(QJsonObject&)>& change)
    {
        auto records = saved.value("missing").toArray();
        for (qsizetype index = 0; index < records.size(); ++index)
        {
            auto record = records.at(index).toObject();
            if (record.value("object").toString() == QString::number(mass.value))
            {
                change(record);
                records.replace(index, record);
            }
        }
        return with(saved, "missing", records);
    };
    const auto form = [&](const QJsonValue& value)
    {
        return withRemoved([&value](QJsonObject& record) { record.insert("removed", value); });
    };
    EXPECT_EQ(refusal(form(QJsonObject{{"all", true}})), "");
    EXPECT_REFUSED(form(QJsonObject{{"all", false}}), "lost everything is invalid");
    EXPECT_REFUSED(form(QJsonObject{{"all", 1}}), "lost everything is invalid");
    EXPECT_REFUSED(form(QJsonObject{{"all", true}, {"fields", QJsonArray{"mass"}}}), "exactly one form");
    EXPECT_REFUSED(form(QJsonObject{}), "exactly one form");
    EXPECT_REFUSED(form(QJsonObject{{"fields", QJsonArray{}}}), "names no field");
    EXPECT_REFUSED(form(QJsonObject{{"fields", QJsonArray{"name", "mass"}}}), "ascending order");
    EXPECT_REFUSED(form(QJsonObject{{"fields", QJsonArray{"mass", "mass"}}}), "ascending order");
    EXPECT_REFUSED(form(QJsonObject{{"fields", QJsonArray{"color"}}}), "which it does not have");
    EXPECT_REFUSED(form(QJsonObject{{"all", true}, {"kept", QJsonObject{}}}), "unknown key");
    EXPECT_REFUSED(form(5), "a removed track is not an object");
    EXPECT_REFUSED(withRemoved([](QJsonObject& record) { record.insert("fields", QJsonArray{"name"}); }), "exactly one form");
    EXPECT_REFUSED(withRemoved([](QJsonObject& record) { record.insert("class", "org.opensourcephysics.cabrillo.tracker.Protractor"); }),
                   "names no object");
    // Its identity is in use, was never issued, or is in two records.
    const auto withOther = [&saved](const QString& id, bool replace)
    {
        QJsonArray records;
        const QJsonObject other{
            {"object", id}, {"class", "org.opensourcephysics.cabrillo.tracker.PointMass"}, {"removed", QJsonObject{{"all", true}}}};
        for (const auto& record : saved.value("missing").toArray())
        {
            records.append(replace && record.toObject().contains("withheld") ? QJsonValue(other) : record);
        }
        if (!replace)
        {
            records.append(other);
        }
        return with(saved, "missing", records);
    };
    EXPECT_REFUSED(withOther(QString::number(live.value), true), "names an object of the document");
    EXPECT_REFUSED(withOther("987654", false), "names no object");
    EXPECT_REFUSED(
        withOther(QString::number(saved.value("missing").toArray().last().toObject().value("object").toString().toULongLong()), false),
        "ascending order of their identities");
    // Only opening a file with known associations finds a damaged removed track, and that makes them stale.
    EXPECT_REFUSED(with(body, "missing", saved.value("missing")), "with known associations");
    EXPECT_REFUSED(with(with(saved, "associations", "unknown"), "staleBindings", QJsonValue::Undefined), "without stale associations");

    // Only known associations have paths, so a removed entry cannot be damaged without them.
    for (const auto& damaged : {withoutField(body, mass, "mass"), withoutField(body, mass, "name"), withoutState(body, mass)})
    {
        EXPECT_REFUSED(with(damaged, "associations", "unknown"), "although the associations are not known");
        EXPECT_REFUSED(with(with(damaged, "associations", "stale"), "staleBindings", QJsonValue::Null),
                       "although the associations are not known");
    }

    // The writer refuses a record of a removed track that is in the document.
    auto inDocument = both;
    for (auto& data : inDocument.missingData)
    {
        if (data.removed)
        {
            data.object = named(inDocument.project, "created").id;
        }
    }
    EXPECT_THROW(static_cast<void>(encodeNativeDocument(inDocument)), motrack::ProjectError);
}

TEST(MissingData, ATrackWithoutItsEntryAndItsStateNeverComesBackFromTheBaseline)
{
    // Nothing is listed, and the file is not protected. The associations become stale, because the baseline still has
    // the track.
    const auto document = edited();
    const auto body = encodeNativeDocument(document);
    for (const auto* const name : {"renamed A", "mass B"})
    {
        SCOPED_TRACE(name);
        const auto id = named(document.project, name).id;
        auto damaged = withoutState(body, id);
        QJsonArray entries;
        for (const auto& entry : damaged.value("objects").toArray())
        {
            if (entry.toObject().value("id").toString() != QString::number(id.value))
            {
                entries.append(entry);
            }
        }
        ASSERT_EQ(entries.size() + 1, damaged.value("objects").toArray().size());
        damaged.insert("objects", entries);
        const auto opened = decodeNativeDocument(damaged, {});
        EXPECT_EQ(opened.project.associations(), motrack::model::Associations::Stale);
        EXPECT_TRUE(opened.missingData.empty());
        EXPECT_FALSE(motrack::detail::foundDamage(opened));
        EXPECT_EQ(opened.project.object(id), nullptr);
        for (const auto& object : opened.project.objects())
        {
            const auto label = motrack::model::graphLabel(object);
            EXPECT_NE(label, std::optional(std::string("mass A")));
            EXPECT_NE(label, std::optional(std::string("mass B")));
        }
    }
}

TEST(MissingData, ATrackWithoutItsMarksIsWithheldAndKeepsTheRest)
{
    const auto document = edited();
    const auto body = encodeNativeDocument(document);
    const auto mass = named(document.project, "renamed A").id;
    const auto opened = decodeNativeDocument(withoutField(withoutField(body, mass, "framedata"), mass, "keyFrames"), {});
    ASSERT_EQ(opened.missingData.size(), 1u);
    const auto& data = opened.missingData.front();
    EXPECT_TRUE(data.withheld);
    EXPECT_EQ(data.name, "renamed A");
    using Kind = motrack::MissingKind;
    EXPECT_EQ(data.fields,
              (std::vector{motrack::MissingField{.id = "framedata", .kind = Kind::Marks, .foundNow = true},
                           motrack::MissingField{.id = "keyFrames", .kind = Kind::KeyFrames, .foundNow = true}}));
    EXPECT_EQ(*opened.project.object(mass)->value, TypedValue(motrack::model::UnknownState{.label = "renamed A", .withheld = true}));
    const auto saved = motrack::detail::encodeWorkspaceDocument(opened);
    EXPECT_FALSE(saved.value("state").toObject().contains(QString::number(mass.value)));
    const auto again = decodeNativeDocument(saved, {});
    EXPECT_FALSE(motrack::detail::foundDamage(again));
    EXPECT_TRUE(motrack::detail::sameNativeDocument(again, opened));
    EXPECT_EQ(motrack::detail::encodeWorkspaceDocument(again), saved);
    EXPECT_EQ(again.missingData.front().kept, data.kept);
    EXPECT_EQ(again.missingData.front().kept.value("fields").toObject().value("mass").toObject().value("value").toDouble(), 3.0);

    // Damage to what was kept is added to the record.
    const auto withWithheld = [&saved](const std::function<void(QJsonObject&)>& change)
    {
        auto records = saved.value("missing").toArray();
        auto record = records.at(0).toObject();
        auto withheld = record.value("withheld").toObject();
        change(withheld);
        record.insert("withheld", withheld);
        records.replace(0, record);
        return with(saved, "missing", records);
    };
    const auto withKept = [&](const std::function<void(QJsonObject&)>& change)
    {
        return withWithheld(
            [&](QJsonObject& withheld)
            {
                auto kept = withheld.value("kept").toObject();
                auto fields = kept.value("fields").toObject();
                change(fields);
                kept.insert("fields", fields);
                withheld.insert("kept", kept);
            });
    };
    const auto more = decodeNativeDocument(withKept([](QJsonObject& fields) { fields.remove("name"); }), {});
    ASSERT_EQ(more.missingData.front().fields.size(), 3u);
    EXPECT_EQ(more.missingData.front().fields.back(), (motrack::MissingField{.id = "name", .kind = Kind::TrackName, .foundNow = true}));
    EXPECT_FALSE(more.missingData.front().fields.front().foundNow);
    EXPECT_EQ(more.missingData.front().name, "");
    EXPECT_FALSE(motrack::detail::foundDamage(decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(more), {})));
    const auto none = decodeNativeDocument(withWithheld([](QJsonObject& withheld) { withheld.remove("kept"); }), {});
    EXPECT_EQ(none.missingData.front().fields, (std::vector{motrack::MissingField{.id = {}, .kind = Kind::WholeObject, .foundNow = true}}));
    const auto noneSaved = motrack::detail::encodeWorkspaceDocument(none);
    EXPECT_EQ(noneSaved.value("missing").toArray().at(0).toObject().value("withheld").toObject(), (QJsonObject{{"all", true}}));
    EXPECT_FALSE(motrack::detail::foundDamage(decodeNativeDocument(noneSaved, {})));

    // Contradictions are refused.
    EXPECT_REFUSED(withWithheld([](QJsonObject& withheld) { withheld.insert("fields", QJsonArray{"mass"}); }), "which it keeps");
    EXPECT_REFUSED(withWithheld([](QJsonObject& withheld) { withheld.insert("fields", QJsonArray{"color"}); }), "which it keeps");
    EXPECT_REFUSED(withWithheld([](QJsonObject& withheld) { withheld.insert("fields", QJsonArray{}); }), "names no field");
    EXPECT_REFUSED(withWithheld([](QJsonObject& withheld) { withheld.insert("fields", QJsonArray{"name", "mass"}); }), "ascending order");
    EXPECT_REFUSED(withWithheld([](QJsonObject& withheld) { withheld.insert("all", true); }), "exactly one form");
    EXPECT_REFUSED(withWithheld(
                       [](QJsonObject& withheld)
                       {
                           withheld.remove("fields");
                           withheld.insert("all", true);
                       }),
                   "keeps something");
    EXPECT_REFUSED(withWithheld([](QJsonObject& withheld) { withheld.insert("future", 1); }), "unknown key");
    EXPECT_REFUSED(withKept([](QJsonObject& fields) { fields.insert("name", QJsonObject{{"lost", true}}); }), "contradicts its record");
    EXPECT_REFUSED(with(saved, "missing", QJsonArray{}), "is empty");
    EXPECT_REFUSED(withEntry(saved, mass, [](QJsonObject& entry) { entry.insert("state", "removed"); }),
                   "a removed object has no baseline path");
    EXPECT_REFUSED(withEntry(saved, mass, [](QJsonObject& entry) { entry.insert("label", "x"); }), "unbound, live track");
    EXPECT_REFUSED(withEntry(saved,
                             mass,
                             [](QJsonObject& entry)
                             { entry.insert("class", QString::fromUtf8("org.opensourcephysics.cabrillo.tracker.Vector")); }),
                   "another class");
    auto twice = saved.value("missing").toArray();
    twice.append(twice.at(0));
    EXPECT_REFUSED(with(saved, "missing", twice), "ascending order of their identities");

    // A record that no object has is only for a deleted track that had lost its name. Mass B was deleted before the
    // damage, so the saved copy has no object with its identity, which was issued.
    const auto withRecord = [&saved](ObjectId id, const char* type, const QString& form, const QJsonValue& value)
    {
        auto records = saved.value("missing").toArray();
        records.append(QJsonObject{{"object", QString::number(id.value)}, {"class", QString::fromLatin1(type)}, {form, value}});
        return with(saved, "missing", records);
    };
    constexpr auto* MASS_CLASS = "org.opensourcephysics.cabrillo.tracker.PointMass";
    const auto deleted = named(document.project, "mass B").id;
    ASSERT_EQ(opened.project.object(deleted), nullptr);
    ASSERT_GT(deleted.value, mass.value);
    const QJsonArray name{"name"};
    EXPECT_EQ(refusal(withRecord(deleted, MASS_CLASS, "fields", name)), "");
    EXPECT_REFUSED(withRecord(ObjectId{987654}, MASS_CLASS, "fields", name), "names no object");
    EXPECT_REFUSED(withRecord(deleted, MASS_CLASS, "fields", QJsonArray{"framedata"}), "names no object");
    EXPECT_REFUSED(withRecord(deleted, "org.opensourcephysics.cabrillo.tracker.Protractor", "fields", name), "names no object");
    EXPECT_REFUSED(withRecord(deleted, MASS_CLASS, "withheld", QJsonObject{{"all", true}}), "names no object");

    // The comparison before a save sees the list.
    auto shorter = again;
    shorter.missingData.front().fields.pop_back();
    EXPECT_FALSE(motrack::detail::sameNativeDocument(again, shorter));

    // The list and the tracks must match when the project is written.
    const auto writes = [](const WorkspaceDocument& project)
    {
        try
        {
            static_cast<void>(encodeNativeDocument(project));
            return std::string{};
        }
        catch (const motrack::ProjectError& error)
        {
            return std::string(error.what());
        }
    };
    const std::string mismatch = "This project cannot be saved: its list of lost data does not match its tracks.";
    auto unlisted = opened;
    unlisted.missingData.clear();
    EXPECT_EQ(writes(unlisted), mismatch);
    // The numbers are equal here, so only comparing each track with its record finds this. The record names a track
    // that the document no longer has, so it cannot be the one that is compared first.
    auto swapped = opened;
    swapped.missingData.front().object = deleted;
    EXPECT_EQ(writes(swapped), mismatch);
    // No track has this record, so only the numbers find this.
    auto extra = opened;
    extra.missingData.push_back(extra.missingData.front());
    extra.missingData.back().object = deleted;
    EXPECT_EQ(writes(extra), mismatch);
    // Nothing is withheld here, so only the rule on associations finds this.
    auto known = document;
    known.missingData = decodeNativeDocument(withoutField(body, mass, "name"), {}).missingData;
    EXPECT_NE(writes(known).find("could be taken from its Tracker source"), std::string::npos) << writes(known);
}

TEST(MissingData, ATrackThatLostAnyFieldButItsNameIsWithheldAndKeepsTheRest)
{
    auto document = edited();
    const auto mass = named(document.project, "created").id;
    auto vector = required(motrack::model::createTrack(document.project, Family::Vector, "force"));
    const auto force = vector.object.id;
    document.project = applied(document.project, vector);
    const auto body = encodeNativeDocument(document);
    for (const auto& [id, family, name] : {std::tuple{mass, Family::PointMass, "created"}, std::tuple{force, Family::Vector, "force"}})
    {
        const auto stored = stateOf(body, id);
        for (const auto& descriptor : motrack::model::fieldDescriptors(family))
        {
            const std::string field(descriptor.id);
            if (field == "name")
            {
                continue;
            }
            for (const bool nameToo : {false, true})
            {
                SCOPED_TRACE(std::string(name) + ' ' + field + (nameToo ? " and its name" : ""));
                auto damaged = withoutField(body, id, field.c_str());
                if (nameToo)
                {
                    damaged = withoutField(damaged, id, "name");
                }
                const auto opened = decodeNativeDocument(damaged, {});
                EXPECT_EQ(opened.project.associations(), motrack::model::Associations::Stale);
                ASSERT_EQ(opened.missingData.size(), 1u);
                const auto& data = opened.missingData.front();
                EXPECT_TRUE(data.withheld);
                EXPECT_EQ(data.name, nameToo ? "" : name);
                std::vector<std::string> lost{field};
                if (nameToo)
                {
                    lost.emplace_back("name");
                }
                std::ranges::sort(lost);
                std::vector<std::string> listed;
                for (const auto& entry : data.fields)
                {
                    EXPECT_TRUE(entry.foundNow);
                    EXPECT_EQ(entry.kind, motrack::missingKind(family, entry.id));
                    listed.push_back(entry.id);
                }
                EXPECT_EQ(listed, lost);
                // All that the file still had is kept as it was, and only there.
                auto expected = stored;
                auto fields = expected.value("fields").toObject();
                for (const auto& entry : lost)
                {
                    fields.remove(QString::fromStdString(entry));
                }
                expected.insert("fields", fields);
                EXPECT_EQ(data.kept, expected);
                const auto* object = opened.project.object(id);
                ASSERT_NE(object, nullptr);
                EXPECT_EQ(object->family(), Family::Unknown);
                const auto saved = motrack::detail::encodeWorkspaceDocument(opened);
                EXPECT_TRUE(stateOf(saved, id).isEmpty());
                const auto again = decodeNativeDocument(saved, {});
                EXPECT_TRUE(motrack::detail::sameNativeDocument(again, opened));
                EXPECT_FALSE(motrack::detail::foundDamage(again));
                EXPECT_EQ(motrack::detail::encodeWorkspaceDocument(again), saved);
            }
        }
    }
}

TEST(MissingData, ANameThatIsStillLostIsNotKeptWhenTheTrackIsWithheldLater)
{
    const auto document = edited();
    const auto mass = named(document.project, "renamed A").id;
    const auto first = decodeNativeDocument(withoutField(encodeNativeDocument(document), mass, "name"), {});
    const auto saved = motrack::detail::encodeWorkspaceDocument(first);
    const auto second = decodeNativeDocument(withoutField(saved, mass, "framedata"), {});
    ASSERT_EQ(second.missingData.size(), 1u);
    ASSERT_EQ(second.missingData.front().fields.size(), 2u);
    EXPECT_TRUE(second.missingData.front().fields[0].foundNow);
    EXPECT_FALSE(second.missingData.front().fields[1].foundNow);
    EXPECT_FALSE(second.missingData.front().kept.value("fields").toObject().contains("name"));
    EXPECT_TRUE(motrack::detail::sameNativeDocument(decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(second), {}), second));
}

TEST(MissingData, ANameThatWasGivenAgainIsKeptWhenTheTrackIsWithheldLater)
{
    const auto document = edited();
    const auto mass = named(document.project, "renamed A").id;
    auto first = decodeNativeDocument(withoutField(encodeNativeDocument(document), mass, "name"), {});
    first.project = withScalar(first.project, mass, "name", std::string("new name"));
    const auto second = decodeNativeDocument(withoutField(motrack::detail::encodeWorkspaceDocument(first), mass, "framedata"), {});
    ASSERT_EQ(second.missingData.size(), 1u);
    EXPECT_EQ(second.missingData.front().name, "new name");
    ASSERT_EQ(second.missingData.front().fields.size(), 1u);
    EXPECT_EQ(second.missingData.front().fields.front().id, "framedata");
    EXPECT_EQ(motrack::model::graphLabel(*second.project.object(mass)), std::optional(std::string("new name")));
    EXPECT_TRUE(motrack::detail::sameNativeDocument(decodeNativeDocument(motrack::detail::encodeWorkspaceDocument(second), {}), second));
}

TEST(MissingData, DataThatCannotBeLeftOutIsRefusedWithAllThatIsMissing)
{
    const auto document = edited();
    const auto body = encodeNativeDocument(document);
    const auto mass = named(document.project, "renamed A").id;
    const auto created = named(document.project, "created").id;
    const auto panel = document.project.singleton(Role::Panel)->id;
    const auto clip = document.project.singleton(Role::Clip)->id;
    const auto entry = [](ObjectId id, const char* field)
    {
        return std::to_string(id.value) + ':' + field;
    };
    EXPECT_EQ(refusedMissing(withoutField(body, panel, "mass_unit")), (std::vector{entry(panel, "mass_unit")}));
    // Everything that stops the file is listed, not only the first one.
    const auto several = refusedMissing(withoutState(withoutField(body, panel, "mass_unit"), clip));
    auto expected = std::vector{entry(panel, "mass_unit"), entry(clip, "all")};
    if (clip.value < panel.value)
    {
        std::ranges::reverse(expected);
    }
    EXPECT_EQ(several, expected);
    // Tracks that could be withheld are not listed, because they do not stop the file from opening.
    EXPECT_EQ(refusedMissing(withoutState(withoutField(withoutField(body, created, "keyFrames"), mass, "mass"), clip)),
              (std::vector{entry(clip, "all")}));
    // Its class says that this is a vector, and its state that it is a point mass. That cannot be withheld.
    const auto contradiction =
        withEntry(withoutField(body, created, "mass"),
                  created,
                  [](QJsonObject& object) { object.insert("class", "org.opensourcephysics.cabrillo.tracker.Vector"); });
    EXPECT_EQ(refusedMissing(contradiction), (std::vector{entry(created, "mass")}));
    // Damage that does not refuse the file is not in the error. A removed track can be damaged like that.
    ObjectId removed;
    for (const auto& object : document.project.objects())
    {
        if (object.state == ObjectState::Removed)
        {
            removed = object.id;
        }
    }
    ASSERT_TRUE(removed.isValid());
    EXPECT_EQ(refusedMissing(withoutField(withoutState(body, removed), panel, "mass_unit")), (std::vector{entry(panel, "mass_unit")}));
    // Its class says that this is a vector, and its state that it is a point mass.
    EXPECT_EQ(
        refusedMissing(withEntry(withoutField(body, removed, "name"),
                                 removed,
                                 [](QJsonObject& object) { object.insert("class", "org.opensourcephysics.cabrillo.tracker.Vector"); })),
        (std::vector{entry(removed, "name")}));
}

TEST(MissingData, EveryTrackerWriterRefusesAProjectWithLostData)
{
    QTemporaryDir temporary;
    const auto document = edited();
    const auto mass = named(document.project, "renamed A").id;
    auto damaged = decodeNativeDocument(withoutField(encodeNativeDocument(document), mass, "name"), {});
    // A project with no Tracker source has no associations that could refuse it.
    auto created = motrack::WorkspaceDocument{};
    created.missingData = damaged.missingData;
    for (const auto* candidate : {&damaged, &created})
    {
        const auto& project = *candidate;
        const auto out = [&](const char* name)
        {
            return temporary.filePath(QString::fromLatin1(name));
        };
        EXPECT_THROW(motrack::writeTrackerDocument(out("a.trk"), project, out("a.motrack")), motrack::DamagedProjectExportError);
        EXPECT_THROW(motrack::writeTrackerArchiveDocument(out("a.trz"), project), motrack::DamagedProjectExportError);
        const std::vector documents{document, project};
        EXPECT_THROW(motrack::writeTrackerArchiveDocuments(out("b.trz"), documents), motrack::DamagedProjectExportError);
        EXPECT_THROW(motrack::writeTrackerImagePackage(out("c.trz"), project, out("a.motrack")), motrack::DamagedProjectExportError);
        EXPECT_THROW(motrack::writeTrackerMoviePackage(out("d.trz"), project, out("a.motrack")), motrack::DamagedProjectExportError);
    }
    EXPECT_TRUE(QDir(temporary.path()).entryList(QDir::Files).isEmpty());
}

TEST(MissingData, OpeningADamagedFileProtectsIt)
{
    QTemporaryDir temporary;
    const auto document = edited();
    const auto mass = named(document.project, "renamed A").id;
    const auto bytes = motrack::test::sealedFile(withoutField(encodeNativeDocument(document), mass, "name"));
    const auto path = temporary.filePath("damaged.motrack");
    ASSERT_TRUE(writeBytes(path, bytes));
    const auto copy = temporary.filePath("copy.motrack");
    const auto check = [&path]
    {
        return motrack::checkDestination(path);
    };
    for (int time = 0; time < 2; ++time)
    {
        {
            const auto opened = motrack::readWorkspaceDocument(path);
            ASSERT_TRUE(opened.protectedOriginal);
            EXPECT_EQ(check(), motrack::DestinationCheck::Protected);
            EXPECT_THROW(motrack::writeWorkspaceDocument(path, opened), motrack::ProtectedDestinationError);
            EXPECT_EQ(readBytes(path), bytes);
            // A saved copy lists the loss, so it can be replaced. The original stays protected.
            motrack::writeWorkspaceDocument(copy, opened);
            const auto reopened = motrack::readWorkspaceDocument(copy);
            EXPECT_FALSE(reopened.protectedOriginal);
            EXPECT_EQ(reopened.missingData.size(), 1u);
            motrack::writeWorkspaceDocument(copy, reopened);
            EXPECT_EQ(check(), motrack::DestinationCheck::Protected);
        }
        EXPECT_EQ(check(), motrack::DestinationCheck::Different);
    }
    // A file that changed after it was read is refused, and the new file is not left protected.
    const auto storage = motrack::readWorkspaceStorage(path, nullptr);
    ASSERT_TRUE(writeBytes(path, bytes + "\n"));
    EXPECT_THROW(static_cast<void>(motrack::protectWorkspaceStorage(path, storage, nullptr)), motrack::ProjectError);
    EXPECT_EQ(check(), motrack::DestinationCheck::Different);
    auto sameSize = bytes;
    const auto at = sameSize.indexOf("renamed A");
    if (at < 0)
    {
        sameSize[sameSize.size() / 2] = sameSize.at(sameSize.size() / 2) == 'x' ? 'y' : 'x';
    }
    else
    {
        sameSize.replace(at, 9, "changed A");
    }
    ASSERT_NE(sameSize, bytes);
    ASSERT_EQ(sameSize.size(), bytes.size());
    ASSERT_TRUE(writeBytes(path, sameSize));
    EXPECT_THROW(static_cast<void>(motrack::protectWorkspaceStorage(path, storage, nullptr)), motrack::ProjectError);
    EXPECT_EQ(check(), motrack::DestinationCheck::Different);
    // Opening an undamaged file protects nothing.
    ASSERT_TRUE(writeBytes(path, motrack::test::sealedFile(encodeNativeDocument(document))));
    EXPECT_FALSE(motrack::readWorkspaceDocument(path).protectedOriginal);
}

TEST(MissingData, OneDamagedMemberProtectsAGroupThroughEveryMember)
{
    QTemporaryDir temporary;
    const auto archivePath = temporary.filePath("source.trz");
    const auto xml = readBytes(fixture("native/baseline.trk"));
    ASSERT_TRUE(motrack::test::writeArchive(archivePath, {{.name = "a.trk", .bytes = xml}, {.name = "b.trk", .bytes = xml}}));
    const auto payload = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(archivePath));
    const auto member = [&payload](const char* name)
    {
        auto result = motrack::importTrackerDocument(payload->projectPath(QString::fromLatin1(name)));
        payload->resolveMedia(result.project, QString::fromLatin1(name));
        result.archivePayload = payload;
        result.archiveMember = name;
        return result;
    };
    auto group = motrack::makeArchiveGroup(member("a.trk"));
    static_cast<void>(motrack::appendArchiveGroupDocument(group, member("b.trk")));
    const auto whole = temporary.filePath("whole.motrack");
    motrack::writeArchiveGroup(whole, group);
    // Damage only the second member's track name.
    const auto storage = motrack::readWorkspaceStorage(whole, nullptr);
    auto body = motrack::test::nativeBody(storage.json);
    auto members = body.value("members").toArray();
    ASSERT_EQ(members.size(), 2);
    auto second = members.at(1).toObject();
    const auto mass = named(group.members.at(1).document.project, "mass A").id;
    second.insert("document", withoutField(second.value("document").toObject(), mass, "name"));
    members.replace(1, second);
    body.insert("members", members);
    // The same JSON with another archive is not the file that was read.
    const auto otherArchive = temporary.filePath("other.trz");
    ASSERT_TRUE(motrack::test::writeArchive(otherArchive, {{.name = "a.trk", .bytes = xml}}));
    const auto otherPath = temporary.filePath("other.motrack");
    ASSERT_TRUE(motrack::test::writeArchive(
        otherPath, {{.name = "project.json", .bytes = storage.json}, {.name = "tracker/source.trz", .bytes = readBytes(otherArchive)}}));
    EXPECT_EQ(motrack::readWorkspaceStorage(otherPath, nullptr).json, storage.json);
    EXPECT_THROW(static_cast<void>(motrack::protectWorkspaceStorage(otherPath, storage, nullptr)), motrack::ProjectError);
    EXPECT_EQ(motrack::checkDestination(otherPath), motrack::DestinationCheck::Different);

    // Nor is the same archive with other JSON.
    const auto otherJson = temporary.filePath("json.motrack");
    ASSERT_TRUE(motrack::test::writeArchive(
        otherJson,
        {{.name = "project.json", .bytes = storage.json + "\n"}, {.name = "tracker/source.trz", .bytes = readBytes(archivePath)}}));
    EXPECT_EQ(motrack::readWorkspaceStorage(otherJson, nullptr).archive->sourceDigest(), storage.archive->sourceDigest());
    EXPECT_THROW(static_cast<void>(motrack::protectWorkspaceStorage(otherJson, storage, nullptr)), motrack::ProjectError);
    EXPECT_EQ(motrack::checkDestination(otherJson), motrack::DestinationCheck::Different);

    // Nothing is extracted again, so this needs no temporary space. Opening the file does.
    {
        constexpr std::array<const char*, 3> NAMES{"TMPDIR", "TMP", "TEMP"};
        std::vector<std::pair<const char*, std::optional<QByteArray>>> previous;
        previous.reserve(NAMES.size());
        for (const auto* name : NAMES)
        {
            previous.emplace_back(name, qEnvironmentVariableIsSet(name) ? std::optional(qgetenv(name)) : std::nullopt);
        }
        const auto restore = qScopeGuard(
            [&previous]
            {
                for (const auto& [name, value] : previous)
                {
                    if (value)
                    {
                        qputenv(name, *value);
                    }
                    else
                    {
                        qunsetenv(name);
                    }
                }
            });
        const auto absent = QDir::toNativeSeparators(temporary.filePath("absent")).toUtf8();
        for (const auto* name : NAMES)
        {
            ASSERT_TRUE(qputenv(name, absent));
        }
        EXPECT_THROW(static_cast<void>(motrack::readWorkspaceStorage(whole, nullptr)), motrack::ProjectError);
        const auto original = motrack::protectWorkspaceStorage(whole, storage, nullptr);
        EXPECT_EQ(motrack::checkDestination(whole), motrack::DestinationCheck::Protected);
    }
    EXPECT_EQ(motrack::checkDestination(whole), motrack::DestinationCheck::Different);
    // A cancelled open does not protect the file.
    const std::atomic_bool cancelled = true;
    EXPECT_THROW(static_cast<void>(motrack::protectWorkspaceStorage(whole, storage, &cancelled)), motrack::ProjectError);
    EXPECT_EQ(motrack::checkDestination(whole), motrack::DestinationCheck::Different);

    // So does a damaged track that was removed from one member.
    {
        auto removedGroup = group;
        auto& project = removedGroup.members.at(1).document.project;
        const auto removed = named(project, "mass B").id;
        project = applied(project, motrack::model::Remove{.object = removed});
        const auto removedWhole = temporary.filePath("removed-whole.motrack");
        motrack::writeArchiveGroup(removedWhole, removedGroup);
        auto removedBody = motrack::test::nativeBody(motrack::readWorkspaceStorage(removedWhole, nullptr).json);
        auto entries = removedBody.value("members").toArray();
        auto entry = entries.at(1).toObject();
        entry.insert("document", withoutState(entry.value("document").toObject(), removed));
        entries.replace(1, entry);
        removedBody.insert("members", entries);
        const auto removedPath = temporary.filePath("removed.motrack");
        ASSERT_TRUE(motrack::test::writeArchive(removedPath,
                                                {{.name = "project.json", .bytes = motrack::test::sealedFile(removedBody, payload)},
                                                 {.name = "tracker/source.trz", .bytes = readBytes(archivePath)}}));
        const auto opened = motrack::readArchiveGroup(removedPath);
        EXPECT_TRUE(opened.members.at(0).document.missingData.empty());
        EXPECT_TRUE(opened.members.at(0).document.protectedOriginal);
        ASSERT_EQ(opened.members.at(1).document.missingData.size(), 1u);
        EXPECT_TRUE(opened.members.at(1).document.missingData.front().removed);
        EXPECT_EQ(motrack::checkDestination(removedPath), motrack::DestinationCheck::Protected);
    }

    // Every member that cannot be opened is in the error.
    auto refusedMembers = body.value("members").toArray();
    std::vector<std::string> expected;
    for (qsizetype index = 0; index < refusedMembers.size(); ++index)
    {
        auto entry = refusedMembers.at(index).toObject();
        const auto panel = group.members.at(static_cast<std::size_t>(index)).document.project.singleton(Role::Panel)->id;
        const auto name = entry.value("member").toString().toStdString();
        auto damaged = withoutField(entry.value("document").toObject(), panel, "mass_unit");
        if (index == 1)
        {
            // It could be shown without this, but the record of an object that is refused lists all that it has lost.
            damaged = withoutField(damaged, panel, "description");
            expected.push_back(name + ":description");
        }
        entry.insert("document", damaged);
        refusedMembers.replace(index, entry);
        expected.push_back(name + ":mass_unit");
    }
    std::vector<std::string> found;
    try
    {
        static_cast<void>(motrack::detail::decodeArchiveGroup(
            with(body, "members", refusedMembers), storage.archive, motrack::detail::ChecksumResult::Matches, nullptr));
    }
    catch (const motrack::MissingDataError& error)
    {
        for (const auto& data : error.missing())
        {
            for (const auto& field : data.fields)
            {
                found.push_back(data.archiveMember + ':' + field.id);
            }
        }
    }
    // A track of the second member has lost its name. That does not stop the group from opening, so it is not here.
    EXPECT_EQ(found, expected);

    const auto path = temporary.filePath("group.motrack");
    ASSERT_TRUE(motrack::test::writeArchive(path,
                                            {{.name = "project.json", .bytes = motrack::test::sealedFile(body, payload)},
                                             {.name = "tracker/source.trz", .bytes = readBytes(archivePath)}}));

    {
        std::optional<WorkspaceDocument> first;
        {
            const auto opened = motrack::readArchiveGroup(path);
            EXPECT_TRUE(opened.members.at(0).document.missingData.empty());
            EXPECT_EQ(opened.members.at(1).document.missingData.size(), 1u);
            first = opened.members.at(0).document;
        }
        // Only the undamaged member is still open.
        EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Protected);
        first.reset();
        EXPECT_EQ(motrack::checkDestination(path), motrack::DestinationCheck::Different);
    }
}

TEST(NativeDocument, RejectsInvalidMediaFields)
{
    auto document = motrack::importTrackerDocument(fixture("point-mass.trk"));
    document.movie = true;
    document.movieFrameTimes = {0.0, 0.04, 0.08};
    document.movieTimeBase = {.numerator = 1, .denominator = 16000, .precisionNumerator = 1, .precisionDenominator = 1000};
    document.useDisplayOrientation = true;
    document.alignMovieToClip = true;
    const auto body = motrack::detail::encodeWorkspaceDocument(document);
    const auto reopened = decodeNativeDocument(body, {});
    EXPECT_EQ(reopened.movieFrameTimes, document.movieFrameTimes);
    EXPECT_EQ(reopened.movieTimeBase, document.movieTimeBase);
    EXPECT_TRUE(reopened.movie && reopened.useDisplayOrientation && reopened.alignMovieToClip);
    EXPECT_REFUSED(with(body, "media", QJsonArray{}), "the media fields are not an object");
    EXPECT_REFUSED(withMedia(body, "future", 1), "the media fields holds the unknown key \"future\"");
    for (const auto* flag : {"movie", "displayOrientation", "alignMovieToClip", "embeddedArchive"})
    {
        EXPECT_REFUSED(withMedia(body, flag, 1), "flag is invalid");
        EXPECT_REFUSED(withMedia(body, flag, QJsonValue::Undefined), "flag is invalid");
    }
    EXPECT_REFUSED(withMedia(body, "embeddedArchive", true), "the archive flag does not match the container");
    EXPECT_REFUSED(withMedia(body, "archiveMember", "a.trk"), "an archive member is named without an archive");
    EXPECT_REFUSED(withMedia(body, "archive", 5), "the archive reference is not a string");
    EXPECT_REFUSED(withMedia(body, "references", "a.png"), "the media references are not a list");
    EXPECT_REFUSED(withMedia(body, "references", QJsonArray{1}), "a media reference is not a string");
    for (const auto& count : {QJsonValue(0), QJsonValue(-3), QJsonValue(1.5), QJsonValue("4")})
    {
        EXPECT_REFUSED(withMedia(body, "sourceFrameCount", count), "the source frame count is invalid");
    }
    // The saved clip must fit the frames the source is known to have.
    const auto clip = motrack::model::clipTimeline(document.project);
    ASSERT_TRUE(clip.stepCount && *clip.stepCount > 1);
    EXPECT_REFUSED(withMedia(body, "sourceFrameCount", 1), "the clip does not fit the source frame count");
    // Frame times start at zero and increase; they are finite JSON numbers.
    for (const auto& times : {QJsonValue(QJsonArray{0.5, 1.0}),
                              QJsonValue(QJsonArray{0, 0.04, 0.04}),
                              QJsonValue(QJsonArray{0, 0.08, 0.04}),
                              QJsonValue(QJsonArray{0, "0.04"}),
                              QJsonValue(QJsonArray{"-0", 0.04}),
                              QJsonValue(QJsonArray{0, QJsonValue::Null})})
    {
        const auto message = refusal(withMedia(body, "movieFrameTimes", times));
        EXPECT_TRUE(message.find("movie frame time") != std::string::npos) << message;
    }
    EXPECT_REFUSED(withMedia(body, "movieFrameTimes", 5), "the movie frame times are not a list");
    // The time base describes frame times, and the precision lies between the tick and max(tick, 1 ms).
    EXPECT_REFUSED(withMedia(withMedia(withMedia(body, "movieFrameTimes", QJsonArray{}), "movieTimestampPrecision", QJsonValue::Null),
                             "movieTimeBase",
                             QJsonArray{1, 1000}),
                   "the movie time base is invalid");
    for (const auto& base :
         {QJsonValue(QJsonArray{0, 1000}), QJsonValue(QJsonArray{1, 0}), QJsonValue(QJsonArray{1}), QJsonValue("1/1000")})
    {
        EXPECT_REFUSED(withMedia(body, "movieTimeBase", base), "the movie time base is invalid");
    }
    for (const auto& valid : {QJsonArray{1, 1000}, QJsonArray{1, 16000}, QJsonArray{2, 4000}})
    {
        EXPECT_EQ(refusal(withMedia(body, "movieTimestampPrecision", valid)), "");
    }
    for (const auto& precision : {QJsonValue(QJsonArray{1, 500}),
                                  QJsonValue(QJsonArray{1, 32000}),
                                  QJsonValue(QJsonArray{0, 1000}),
                                  QJsonValue(QJsonArray{1}),
                                  QJsonValue(1000)})
    {
        EXPECT_REFUSED(withMedia(body, "movieTimestampPrecision", precision), "the movie timestamp precision is invalid");
    }
    EXPECT_REFUSED(withMedia(withMedia(body, "movieTimeBase", QJsonValue::Null), "movieTimestampPrecision", QJsonArray{1, 1000}),
                   "the movie timestamp precision is invalid");
    // The writer refuses times it could not read back, before any file is replaced.
    auto invalid = document;
    invalid.movieFrameTimes = {0.0, std::numeric_limits<double>::quiet_NaN()};
    EXPECT_THROW(static_cast<void>(motrack::detail::encodeWorkspaceDocument(invalid)), motrack::ProjectError);
    invalid.movieFrameTimes = {0.5, 1.0};
    EXPECT_THROW(static_cast<void>(motrack::detail::encodeWorkspaceDocument(invalid)), motrack::ProjectError);
}

TEST(NativeDocument, ArchiveBackedDocumentsStoreTheirBaselineOnceAsTheMember)
{
    QTemporaryDir temporary;
    const auto xml = readBytes(fixture("native/baseline.trk"));
    const auto other = readBytes(fixture("point-mass.trk"));
    const auto archivePath = temporary.filePath("source.trz");
    ASSERT_TRUE(
        motrack::test::writeArchive(archivePath, {{.name = "tabs/selected.trk", .bytes = xml}, {.name = "other.trk", .bytes = other}}));
    const auto payload = std::make_shared<motrack::TrackerArchive>(motrack::TrackerArchive::open(archivePath));
    auto document = motrack::importTrackerDocument(payload->projectPath("tabs/selected.trk"));
    document.archivePayload = payload;
    document.archiveMember = "tabs/selected.trk";
    document.project = withScalar(document.project, named(document.project, "mass A").id, "mass", 3.5);
    const auto native = temporary.filePath("saved.motrack");
    motrack::writeWorkspaceDocument(native, document);
    const auto storage = motrack::readWorkspaceStorage(native, nullptr);
    const auto body = motrack::test::nativeBody(storage.json);
    // The bytes are that member of `tracker/source.trz`, so they are not stored a second time.
    EXPECT_EQ(body.value("baseline"), QJsonValue(QJsonObject{{"archiveMember", "tabs/selected.trk"}}));
    EXPECT_FALSE(storage.json.contains("xmlBase64"));
    EXPECT_EQ(body.value("media").toObject().value("embeddedArchive"), true);
    EXPECT_EQ(body.value("media").toObject().value("archiveMember"), "tabs/selected.trk");
    const auto reopened = motrack::readWorkspaceDocument(native);
    EXPECT_EQ(reopened.project, document.project);
    EXPECT_EQ(reopened.project.baseline()->bytes(), xml.toStdString());
    EXPECT_EQ(reopened.archiveMember, document.archiveMember);
    ASSERT_TRUE(reopened.archivePayload);

    const auto rejected = [&](const QJsonObject& changed)
    {
        return refusal(changed, storage.archive);
    };
    EXPECT_EQ(rejected(body), "");
    // The member form needs the payload and must name the document's own project member.
    EXPECT_NE(refusal(body).find("the archive flag does not match the container"), std::string::npos);
    EXPECT_NE(rejected(with(body, "baseline", QJsonObject{{"archiveMember", "other.trk"}}))
                  .find("the baseline names an archive member that is not the document's"),
              std::string::npos);
    EXPECT_NE(rejected(with(body, "baseline", QJsonObject{{"archiveMember", 5}})).find("the baseline's archive member is not a string"),
              std::string::npos);
    EXPECT_NE(rejected(with(body, "baseline", QJsonObject{{"xmlBase64", QString::fromLatin1(xml.toBase64())}}))
                  .find("the baseline of an archive member is stored beside the archive"),
              std::string::npos);
    EXPECT_NE(rejected(withMedia(body, "embeddedArchive", false)).find("the archive flag does not match the container"), std::string::npos);
    EXPECT_NE(rejected(withMedia(body, "archiveMember", "")).find("the archive member is empty"), std::string::npos);
    EXPECT_NE(rejected(withMedia(body, "archiveMember", 1)).find("the archive member is not a string"), std::string::npos);
    for (const auto* member : {"missing.trk", "../selected.trk", "tabs"})
    {
        auto changed = withMedia(body, "archiveMember", member);
        changed.insert("baseline", QJsonObject{{"archiveMember", member}});
        EXPECT_NE(rejected(changed), "") << member;
    }
    // Another member's bytes under this document's bindings: the baseline is that member, so nothing binds, and the
    // values open native-only instead of being attached to the wrong objects.
    auto swapped = withMedia(body, "archiveMember", "other.trk");
    swapped.insert("baseline", QJsonObject{{"archiveMember", "other.trk"}});
    WorkspaceDocument wrong;
    ASSERT_NO_THROW(wrong = motrack::detail::decodeWorkspaceDocument(swapped, storage.archive, motrack::detail::ChecksumResult::Matches));
    EXPECT_EQ(wrong.project.associations(), Associations::Stale);
    EXPECT_EQ(massOf(wrong.project, "mass A"), 3.5);

    // A document whose member is unknown keeps the payload beside its own copy of the baseline.
    auto unknownMember = document;
    unknownMember.archiveMember.reset();
    const auto unknownBody = motrack::detail::encodeWorkspaceDocument(unknownMember);
    EXPECT_TRUE(unknownBody.value("baseline").toObject().contains("xmlBase64"));
    EXPECT_TRUE(unknownBody.value("media").toObject().value("archiveMember").isNull());
    EXPECT_EQ(motrack::detail::decodeWorkspaceDocument(unknownBody, payload, motrack::detail::ChecksumResult::Matches).project,
              document.project);
}

TEST(NativeDocument, KeepsTextThatStartsWithAByteOrderMark)
{
    // Qt drops a leading U+FEFF from UTF-8 text, and its JSON parser drops one that begins an unescaped string.
    const std::string mark = "\xEF\xBB\xBF";
    auto xml = readBytes(fixture("native/baseline.trk")).toStdString();
    const std::string name = ">mass A</property>";
    const auto found = xml.find(name);
    ASSERT_NE(found, std::string::npos);
    xml.insert(found + 1, mark);
    const std::string coords = R"(    <property name="coords")";
    ASSERT_NE(xml.find(coords), std::string::npos);
    xml.insert(xml.find(coords), R"(    <property name="mass_unit" type="string">)" + mark + "kg</property>\n");
    QTemporaryDir temporary;
    const auto source = temporary.filePath("marked.trk");
    ASSERT_TRUE(writeBytes(source, QByteArray::fromStdString(xml)));
    auto document = motrack::importTrackerDocument(source);
    document.project = motrack::model::resolveArchiveMedia(std::move(document.project), {mark + "clip.png", "plain" + mark + ".png"});
    document.nativeExtensions.insert("example.test", QJsonObject{{"value", QString(QChar(0xFEFF)) + "kept"}});
    const auto view = motrack::legacyProject(document.project);
    ASSERT_EQ(view.pointMasses.front().name, mark + "mass A");
    ASSERT_EQ(view.massUnit, mark + "kg");

    const auto native = temporary.filePath("marked.motrack");
    motrack::writeWorkspaceDocument(native, document);
    const auto stored = readBytes(native);
    EXPECT_TRUE(stored.contains("\\ufeffmass A"));
    EXPECT_TRUE(stored.contains("\\ufeffclip.png"));
    EXPECT_FALSE(stored.contains("\xEF\xBB\xBF"));
    const auto reopened = motrack::readWorkspaceDocument(native);
    EXPECT_TRUE(motrack::detail::sameNativeDocument(reopened, document));
    EXPECT_EQ(motrack::legacyProject(reopened.project), view);
    EXPECT_EQ(reopened.project.media().references, document.project.media().references);
    // And again from the reopened document, to the same bytes.
    motrack::writeWorkspaceDocument(native, reopened);
    EXPECT_EQ(readBytes(native), stored);
}

TEST(NativeDocument, ReopensADocumentWithManyObjects)
{
    // Each stored state finds its object without searching them all.
    constexpr std::uint64_t OBJECTS = 20'000;
    auto parts = TrackerDocument().parts();
    for (std::uint64_t id = 1; id <= OBJECTS; ++id)
    {
        parts.objects.push_back({.id = ObjectId{id},
                                 .range = motrack::model::AllocationRange::Counter,
                                 .role = motrack::model::Role::Track,
                                 .className = std::string(motrack::tracker::POINT_MASS_CLASS),
                                 .binding = std::nullopt,
                                 .state = motrack::model::ObjectState::Live,
                                 .value = std::make_shared<const TypedValue>(
                                     motrack::model::PointMassState{.name = "mass " + std::to_string(id), .mass = 1.0})});
    }
    parts.nextObjectId = OBJECTS + 1;
    auto assembled = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(assembled.has_value()) << assembled.error().message;
    WorkspaceDocument document;
    document.project = *std::move(assembled);
    const auto body = motrack::detail::encodeNativeDocument(document);
    EXPECT_TRUE(motrack::detail::sameNativeDocument(
        motrack::detail::decodeWorkspaceDocument(body, {}, motrack::detail::ChecksumResult::Matches), document));
}

TEST(NativeDocument, RefusesTruncatedOversizedAndDeeplyNestedFiles)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("broken.motrack");
    const auto valid = temporary.filePath("valid.motrack");
    motrack::writeWorkspaceDocument(valid, edited());
    const auto bytes = readBytes(valid);
    ASSERT_GT(bytes.size(), 400);
    const auto refused = [&](const QByteArray& content)
    {
        EXPECT_TRUE(writeBytes(path, content));
        try
        {
            static_cast<void>(motrack::readWorkspaceDocument(path));
        }
        catch (const motrack::ProjectError&)
        {
            return true;
        }
        return false;
    };
    // Every truncation is refused; none crashes or opens as a shorter document.
    for (const auto length :
         {qsizetype{0}, qsizetype{1}, qsizetype{20}, bytes.size() / 4, bytes.size() / 2, bytes.size() - 2, bytes.size() - 1})
    {
        EXPECT_TRUE(refused(bytes.first(length))) << length;
    }
    for (qsizetype length = 1; length < bytes.size(); length += 97)
    {
        EXPECT_TRUE(refused(bytes.first(length))) << length;
    }
    EXPECT_TRUE(refused("[]"));
    EXPECT_TRUE(refused("{}"));
    EXPECT_TRUE(refused("null"));
    EXPECT_TRUE(refused(R"({"format":"MoTrack","version":7})"));
    EXPECT_TRUE(refused(R"({"format":"MoTrack","version":7,"requires":[]})"));
    EXPECT_TRUE(refused(QByteArray(bytes).replace("\"version\":7", "\"version\":7e400")));
    // Duplicate keys: the JSON reader keeps one, and a body with a second, conflicting state is not half-applied.
    EXPECT_TRUE(refused(QByteArray(bytes).replace("\"objects\":[", "\"objects\":[],\"objects\":[5,")));
    // Nesting deeper than a native file may have, in the one place that holds arbitrary data.
    const auto deep = QByteArray(2000, '[') + QByteArray(2000, ']');
    EXPECT_TRUE(
        refused(QByteArray(bytes).replace("\"format\":\"MoTrack\"", "\"extensions\":{\"deep\":" + deep + "},\"format\":\"MoTrack\"")));
    // Nesting within that limit is kept as data and never interpreted.
    const auto nested = QByteArray(100, '[') + QByteArray(100, ']');
    EXPECT_FALSE(
        refused(QByteArray(bytes).replace("\"format\":\"MoTrack\"", "\"extensions\":{\"deep\":" + nested + "},\"format\":\"MoTrack\"")));
    // A ZIP container that is cut short, or holds a version-7 body that promises no payload.
    EXPECT_TRUE(refused("PK\x03\x04 truncated"));
    // Metadata beyond the 128 MiB limit is refused by size before it is parsed (the storage layer's bound).
    QFile large(path);
    ASSERT_TRUE(large.open(QIODevice::WriteOnly));
    ASSERT_TRUE(large.resize(motrack::MAX_WORKSPACE_JSON_BYTES + 1));
    large.close();
    EXPECT_THROW(static_cast<void>(motrack::readWorkspaceDocument(path)), motrack::ProjectError);
}

/// Calls `visit` with `root` changed at one place, for every place: each value replaced by values of every JSON type,
/// each object key removed, each array element removed or repeated.
void forEachMutation(const QJsonValue& node,
                     const std::function<QJsonValue(const QJsonValue&)>& rebuild,
                     const std::function<void(const QJsonValue&)>& visit)
{
    static const std::vector<QJsonValue> replacements{QJsonValue(QJsonValue::Null),
                                                      QJsonValue(true),
                                                      QJsonValue(0),
                                                      QJsonValue(-1),
                                                      QJsonValue(0.5),
                                                      QJsonValue(1e308),
                                                      QJsonValue(4294967296.0),
                                                      QJsonValue(QString()),
                                                      QJsonValue(QStringLiteral("x")),
                                                      QJsonValue(QStringLiteral("18446744073709551615")),
                                                      QJsonValue(QJsonArray{}),
                                                      QJsonValue(QJsonArray{QJsonValue(QJsonArray{})}),
                                                      QJsonValue(QJsonObject{}),
                                                      QJsonValue(QJsonObject{{"unread", "missing"}})};
    for (const auto& replacement : replacements)
    {
        if (replacement != node)
        {
            visit(rebuild(replacement));
        }
    }
    if (node.isObject())
    {
        const auto object = node.toObject();
        for (auto item = object.constBegin(); item != object.constEnd(); ++item)
        {
            auto without = object;
            without.remove(item.key());
            visit(rebuild(without));
            const auto key = item.key();
            forEachMutation(
                item.value(),
                [&](const QJsonValue& child)
                {
                    auto changed = object;
                    changed.insert(key, child);
                    return rebuild(changed);
                },
                visit);
        }
    }
    else if (node.isArray())
    {
        const auto array = node.toArray();
        for (qsizetype index = 0; index < array.size(); ++index)
        {
            auto without = array;
            without.removeAt(index);
            visit(rebuild(without));
            auto repeated = array;
            repeated.insert(index, array.at(index));
            visit(rebuild(repeated));
            forEachMutation(
                array.at(index),
                [&](const QJsonValue& child)
                {
                    auto changed = array;
                    changed.replace(index, child);
                    return rebuild(changed);
                },
                visit);
        }
    }
}

TEST(NativeDocument, EveryOnePlaceCorruptionIsRefusedOrOpensADocumentThatSavesAgain)
{
    // An adversarial sweep: every value of real version-7 bodies replaced by a value of each JSON type, every key and
    // element removed, every element repeated. The reader must refuse with a ProjectError or open a document; it must
    // never crash, throw anything else or open something the writer cannot store again.
    std::size_t refused = 0;
    std::size_t opened = 0;
    std::size_t stale = 0;
    std::size_t unsaved = 0;
    for (const auto* name :
         {"native/v7-plain.motrack", "native/v7-stale-ordinals.motrack", "native/v7-kept-ordinals.motrack", "native/v7-none.motrack"})
    {
        SCOPED_TRACE(name);
        const auto body = motrack::test::nativeBody(readBytes(fixture(name)));
        ASSERT_FALSE(body.isEmpty());
        WorkspaceDocument original;
        ASSERT_NO_THROW(original = motrack::detail::decodeWorkspaceDocument(body, {}, motrack::detail::ChecksumResult::Matches));
        forEachMutation(
            body,
            [](const QJsonValue& changed) { return changed; },
            [&](const QJsonValue& changed)
            {
                WorkspaceDocument document;
                try
                {
                    document = motrack::detail::decodeWorkspaceDocument(changed.toObject(), {}, motrack::detail::ChecksumResult::Matches);
                }
                catch (const motrack::ProjectError&)
                {
                    ++refused;
                    return;
                }
                ++opened;
                stale += document.project.associations() == Associations::Stale && original.project.associations() == Associations::Known;
                // Whatever opened is a document the application can hold: it has a view, and it is stored again as a body
                // that reopens equal (the writer checks that itself) or is refused cleanly.
                static_cast<void>(motrack::legacyProject(document.project));
                try
                {
                    static_cast<void>(motrack::detail::encodeWorkspaceDocument(document));
                }
                catch (const motrack::ProjectError&)
                {
                    ++unsaved;
                }
            });
    }
    // The writer stores everything the reader opened.
    EXPECT_EQ(unsaved, 0u);
    EXPECT_GT(refused, 5000u);
    EXPECT_GT(opened, 100u);
    EXPECT_GT(stale, 20u);
}

TEST(NativeDocument, RemovingAnyStoredKeyIsRefusedListedOrLosesNothing)
{
    // The sweep above accepts any document that opens and saves again, so it cannot notice lost work. A key removed
    // from the objects or their state must be refused, or leave exactly the document that was saved, or be listed as
    // missing from the one object that changed.
    auto document = edited();
    auto created = motrack::model::createTrack(document.project, Family::PointMass, "created here");
    ASSERT_TRUE(created.has_value());
    document.project = applied(document.project, *created);
    document.project = withScalar(document.project, created->object.id, "mass", 4.5);
    const auto body = encodeNativeDocument(document);
    const auto panel = document.project.singleton(Role::Panel)->id;
    const auto control = document.project.singleton(Role::ClipControl)->id;
    // Every other value as two other damaged files give it: the same, without the baseline's nodes. Only the field that
    // each of them lost is not compared with it, so the two compare every field that the test did not remove.
    struct Reference
    {
        ObjectId object;
        const char* field;
        QJsonObject state;
    };
    const auto storedState = [](const WorkspaceDocument& project)
    {
        return motrack::detail::encodeWorkspaceDocument(project).value("state").toObject();
    };
    std::vector<Reference> references;
    for (const auto& [id, field] : {std::pair{panel, "description"}, std::pair{control, "looping"}})
    {
        const auto reference = decodeNativeDocument(withoutField(body, id, field), {});
        ASSERT_EQ(reference.project.associations(), motrack::model::Associations::Stale);
        references.push_back({.object = id, .field = field, .state = storedState(reference)});
    }
    const auto unbound = decodeNativeDocument(withoutField(body, panel, "description"), {});
    EXPECT_TRUE(document.missingData.empty());
    std::size_t refused = 0;
    std::size_t unchanged = 0;
    std::size_t listed = 0;
    const std::function<void(const QJsonValue&, const std::string&, const std::function<QJsonObject(const QJsonValue&)>&)> sweep =
        [&](const QJsonValue& node, const std::string& where, const std::function<QJsonObject(const QJsonValue&)>& rebuild)
    {
        if (node.isArray())
        {
            const auto array = node.toArray();
            for (qsizetype index = 0; index < array.size(); ++index)
            {
                sweep(array.at(index),
                      where + '/' + std::to_string(index),
                      [&, index](const QJsonValue& child)
                      {
                          auto changed = array;
                          changed.replace(index, child);
                          return rebuild(changed);
                      });
            }
            return;
        }
        if (!node.isObject())
        {
            return;
        }
        const auto object = node.toObject();
        for (const auto& key : object.keys())
        {
            auto without = object;
            without.remove(key);
            const auto path = where + '/' + key.toStdString();
            try
            {
                const auto opened = decodeNativeDocument(rebuild(without), {});
                if (opened.missingData.empty())
                {
                    EXPECT_TRUE(motrack::detail::sameTypedState(opened.project, document.project))
                        << path << " was removed and work was lost";
                    ++unchanged;
                }
                else
                {
                    ++listed;
                    ASSERT_EQ(opened.missingData.size(), 1u) << path;
                    const auto& data = opened.missingData.front();
                    ASSERT_EQ(data.fields.size(), 1u) << path;
                    EXPECT_TRUE(data.fields.front().foundNow) << path;
                    const auto& lost = data.fields.front().id;
                    auto damaged = "state/" + std::to_string(data.object.value);
                    if (!lost.empty())
                    {
                        damaged.append("/fields/").append(lost);
                    }
                    EXPECT_EQ(path, damaged);
                    EXPECT_EQ(opened.project.associations(), motrack::model::Associations::Stale) << path;
                    ASSERT_EQ(opened.project.objects().size(), unbound.project.objects().size()) << path;
                    for (const auto& other : unbound.project.objects())
                    {
                        const auto* object = opened.project.object(other.id);
                        ASSERT_NE(object, nullptr) << path;
                        EXPECT_EQ(object->role, other.role) << path;
                    }
                    const auto state = storedState(opened);
                    for (const auto& reference : references)
                    {
                        for (const auto& id : state.keys())
                        {
                            EXPECT_TRUE(reference.state.contains(id)) << path << " added object " << id.toStdString();
                        }
                        for (const auto& id : reference.state.keys())
                        {
                            const bool changed = id == QString::number(data.object.value);
                            if (changed && data.withheld)
                            {
                                EXPECT_FALSE(state.contains(id)) << path;
                                continue;
                            }
                            const auto without = [&](const QJsonObject& all)
                            {
                                auto entry = all.value(id).toObject();
                                auto fields = entry.value("fields").toObject();
                                if (id == QString::number(reference.object.value))
                                {
                                    fields.remove(QLatin1StringView(reference.field));
                                }
                                if (changed)
                                {
                                    fields.remove(QString::fromStdString(lost));
                                }
                                EXPECT_FALSE(fields.isEmpty()) << path;
                                entry.insert("fields", fields);
                                return entry;
                            };
                            EXPECT_EQ(without(state), without(reference.state)) << path << " changed object " << id.toStdString();
                        }
                    }
                }
            }
            catch (const motrack::ProjectError&)
            {
                ++refused;
            }
            sweep(object.value(key),
                  path,
                  [&, key](const QJsonValue& child)
                  {
                      auto changed = object;
                      changed.insert(key, child);
                      return rebuild(changed);
                  });
        }
    };
    for (const auto* const part : {"objects", "state"})
    {
        sweep(body.value(QLatin1StringView(part)), part, [&body, part](const QJsonValue& changed) { return with(body, part, changed); });
    }
    EXPECT_GT(refused, 50u);
    EXPECT_GT(listed, 8u);
    std::cout << "removed keys: " << refused << " refused, " << unchanged << " opened unchanged, " << listed << " listed\n";
}

/// Runs `work` on a thread that asks for a 512 KB stack, macOS's default for a worker and the smallest on a supported
/// platform. Windows ignores the request and gives the program's 1 MB (measured), so only macOS and Linux test 512 KB.
void onSmallStack(const std::function<void()>& work)
{
    std::exception_ptr failure;
    const std::unique_ptr<QThread> thread(QThread::create(
        [&]
        {
            try
            {
                work();
            }
            catch (...)
            {
                failure = std::current_exception();
            }
        }));
    thread->setStackSize(512U * 1024U);
    thread->start();
    thread->wait();
    if (failure)
    {
        std::rethrow_exception(failure);
    }
}

TEST(NativeDocument, SavesAndOpensTheDeepestDataOnASmallStackAndRefusesDeeper)
{
    // Qt parses and writes nested JSON recursively, which can overflow a worker's stack long before Qt's own limit.
    const auto nested = [](int levels)
    {
        QJsonObject value{{"end", true}};
        for (int level = 1; level < levels; ++level)
        {
            value = QJsonObject{{"n", value}};
        }
        return value;
    };
    QTemporaryDir temporary;
    const auto path = temporary.filePath("deep.motrack");
    auto document = baseline();
    // The body and `extensions` are the two levels around it.
    constexpr int DEEPEST = motrack::MAX_WORKSPACE_JSON_DEPTH - 2;
    document.nativeExtensions = QJsonObject{{"example.test", nested(DEEPEST)}};
    onSmallStack(
        [&]
        {
            motrack::writeWorkspaceDocument(path, document);
            EXPECT_TRUE(motrack::detail::sameNativeDocument(motrack::readWorkspaceDocument(path), document));
        });
    const auto saved = readBytes(path);
    // No deeper: freeing a value is recursive too. On Windows, 4,100 levels overflow the main thread's stack, in this
    // test and not in MoTrack, which never opens a value that deep.
    for (const int levels : {DEEPEST + 1, 1'100})
    {
        SCOPED_TRACE(levels);
        document.nativeExtensions = QJsonObject{{"example.test", nested(levels)}};
        onSmallStack([&] { EXPECT_THROW(motrack::writeWorkspaceDocument(path, document), motrack::ProjectError); });
        EXPECT_EQ(readBytes(path), saved);
    }
    // Opening: the depth check itself must refuse the file, before Qt parses it. Other checks would refuse some of these
    // files too, so the message matters. The first text is a valid project but for its depth.
    const auto refusesDepth = [&](const QByteArray& text)
    {
        ASSERT_TRUE(writeBytes(path, text));
        std::string message;
        onSmallStack(
            [&]
            {
                try
                {
                    (void)motrack::readWorkspaceDocument(path);
                }
                catch (const motrack::ProjectError& error)
                {
                    message = error.what();
                }
            });
        EXPECT_NE(message.find("nested too deeply"), std::string::npos) << message;
    };
    const auto end = QByteArray("{\"end\":true}");
    ASSERT_EQ(saved.count(end), 1);
    refusesDepth(QByteArray(saved).replace(end, "{\"end\":{}}"));
    for (const int levels : {motrack::MAX_WORKSPACE_JSON_DEPTH + 1, 1'000, 1'000'000})
    {
        SCOPED_TRACE(levels);
        refusesDepth(QByteArray(levels, '['));
        refusesDepth(QByteArray(levels, '[') + QByteArray(levels, ']'));
    }
}

TEST(NativeDocument, RefusesAClipTheImportNeverBuilds)
{
    const auto document = baseline();
    const auto body = encodeNativeDocument(document);
    const auto clip = document.project.singleton(Role::Clip)->id;
    EXPECT_REFUSED(withField(body, clip, "stepsize", [](QJsonObject& field) { field = QJsonObject{{"value", 0}, {"base", 1}}; }),
                   "the clip's step size is below 1");
    EXPECT_REFUSED(withField(body, clip, "stepsize", [](QJsonObject& field) { field = QJsonObject{{"value", -2147483647}, {"base", 1}}; }),
                   "the clip's step size is below 1");
    EXPECT_REFUSED(withField(body, clip, "stepcount", [](QJsonObject& field) { field = QJsonObject{{"value", -1}, {"base", 10}}; }),
                   "the clip's step count is negative");
    // Extreme but well-formed values open without overflow.
    const auto extreme =
        withField(withField(body, clip, "stepsize", [](QJsonObject& field) { field = QJsonObject{{"value", 2147483647}, {"base", 1}}; }),
                  clip,
                  "stepcount",
                  [](QJsonObject& field) { field = QJsonObject{{"value", 2147483647}, {"base", 10}}; });
    EXPECT_EQ(refusal(extreme), "");
    EXPECT_REFUSED(withMedia(extreme, "sourceFrameCount", 2147483647), "the clip does not fit the source frame count");
}

TEST(NativeDocument, WritesAtomicallyAndHonoursCancellation)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("saved.motrack");
    const auto document = edited();
    motrack::writeWorkspaceDocument(path, document);
    const auto saved = readBytes(path);
    ASSERT_EQ(QJsonDocument::fromJson(saved).object().value("version"), 7);
    // A cancelled save leaves the existing file as it was.
    const std::atomic_bool cancelled{true};
    auto changed = document;
    changed.project = withScalar(changed.project, named(changed.project, "created").id, "mass", 9.0);
    EXPECT_THROW(motrack::writeWorkspaceDocument(path, changed, &cancelled), motrack::ProjectError);
    EXPECT_EQ(readBytes(path), saved);
    // So does a document the writer cannot store.
    changed.movieFrameTimes = {1.0};
    EXPECT_THROW(motrack::writeWorkspaceDocument(path, changed), motrack::ProjectError);
    EXPECT_EQ(readBytes(path), saved);
    // The same document is written as the same bytes.
    const auto again = temporary.filePath("again.motrack");
    motrack::writeWorkspaceDocument(again, motrack::readWorkspaceDocument(path));
    EXPECT_EQ(readBytes(again), saved);
}

} // namespace
