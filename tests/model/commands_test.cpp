#include "model/commands.hpp"

#include "../corpus_documents.hpp"
#include "../osp_layout.hpp"
#include "command_checks.hpp"
#include "command_json.hpp"
#include "document_dump.hpp"
#include "legacy_view.hpp"
#include "model/document_history.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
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
#include <vector>

namespace
{

using motrack::model::AffectedObject;
using motrack::model::AllocationRange;
using motrack::model::ApplyMode;
using motrack::model::Batch;
using motrack::model::Command;
using motrack::model::CommandErrorCode;
using motrack::model::CommandValue;
using motrack::model::DependencyKind;
using motrack::model::DocumentHistory;
using motrack::model::Facet;
using motrack::model::Family;
using motrack::model::FrameElement;
using motrack::model::HistoryStep;
using motrack::model::Insert;
using motrack::model::Mark;
using motrack::model::ObjectChange;
using motrack::model::ObjectId;
using motrack::model::ObjectSlot;
using motrack::model::ObjectState;
using motrack::model::Remove;
using motrack::model::Revision;
using motrack::model::Role;
using motrack::model::SetField;
using motrack::model::TrackerDocument;

constexpr std::string_view TRACKER = "org.opensourcephysics.cabrillo.tracker.";

std::string cls(std::string_view name)
{
    return std::string(TRACKER) + std::string(name);
}

std::string text(std::string_view name, std::string_view value)
{
    return "<property name='" + std::string(name) + "' type='string'><![CDATA[" + std::string(value) + "]]></property>";
}

std::string number(std::string_view name, std::string_view value, std::string_view type = "double")
{
    return "<property name='" + std::string(name) + "' type='" + std::string(type) + "'>" + std::string(value) + "</property>";
}

std::string track(std::string_view type, std::string_view name, std::string_view fields = {})
{
    return "<property name='item'><object class='" + cls(type) + "'>" + text("name", name) + std::string(fields) + "</object></property>";
}

std::string mark(int frame, std::string_view x, std::string_view y, std::string_view extra = {})
{
    return "<property name='[" + std::to_string(frame) + "]' type='object'><object class='" + cls("PointMass$FrameData") + "'>" +
           number("x", x) + number("y", y) + std::string(extra) + "</object></property>";
}

std::string marks(std::string_view frames)
{
    return "<property name='framedata' type='array' class='[L" + cls("PointMass$FrameData") + ";'>" + std::string(frames) + "</property>";
}

std::string strings(std::string_view name, std::string_view cells)
{
    return "<property name='" + std::string(name) + "' type='array' class='[Ljava.lang.String;'>" + std::string(cells) + "</property>";
}

std::string coordKey(int frame)
{
    return "<property name='[" + std::to_string(frame) +
           "]' type='object'><object class='org.opensourcephysics.media.core.ImageCoordSystem$FrameData'>" + number("xorigin", "10.0") +
           number("yorigin", "20.0") + number("angle", "0.0") + number("xscale", "2.0") + number("yscale", "2.0") + "</object></property>";
}

std::string panel(std::string_view properties)
{
    return motrack::test::ospLayout("<object class='" + cls("TrackerPanel") + "'>" + std::string(properties) + "</object>");
}

/// A media-free experiment: a bound point mass with saved key frames and an unknown frame property, one without marks,
/// a vector, and untyped owners of every reference-only slot kind, including a malformed one.
std::string experiment(bool coordinates = true)
{
    const auto clip = "<property name='videoclip' type='object'><object class='org.opensourcephysics.media.core.VideoClip'>" +
                      number("startframe", "0", "int") + number("stepsize", "1", "int") + number("stepcount", "10", "int") +
                      number("starttime", "0.0") + "</object></property>";
    const auto control = "<property name='clipcontrol' type='object'><object class='org.opensourcephysics.media.core.StepperClipControl'>" +
                         number("delta_t", "40.0") + "</object></property>";
    const auto coords = "<property name='coords' type='object'><object class='org.opensourcephysics.media.core.ImageCoordSystem'>" +
                        std::string("<property name='framedata' type='array' "
                                    "class='[Lorg.opensourcephysics.media.core.ImageCoordSystem$FrameData;'>") +
                        coordKey(0) + "</property></object></property>";
    const auto keys = "<property name='keyFrames' type='array' class='[I'><property name='array' type='string'>{0,1}</property></property>";
    const auto tracks =
        "<property name='tracks' type='collection' class='java.util.ArrayList'>" +
        track(
            "PointMass", "A", number("mass", "2.0") + marks(mark(0, "1.0", "2.0") + mark(1, "3.0", "4.0", number("extra", "7.0"))) + keys) +
        track("PointMass", "B") +
        track("Vector",
              "v",
              "<property name='framedata' type='array' class='[L" + cls("Vector$FrameData") +
                  ";'><property name='[1]' type='object'><object class='" + cls("Vector$FrameData") + "'>" + number("xtail", "1.0") +
                  number("ytail", "2.0") + number("xcomponent", "3.0") + number("ycomponent", "4.0") + "</object></property></property>") +
        track("CenterOfMass",
              "cm",
              "<property name='masses' type='collection' class='java.util.ArrayList'>" + text("item", "A") + text("item", "missing") +
                  "</property>") +
        track("TapeMeasure", "tape", strings("attachments", text("[0]", "A") + text("[1]", "v"))) +
        track("DynamicParticle", "model", text("booster", "A")) + track("Protractor", "bad", strings("attachments", text("[x]", "A"))) +
        "</property>";
    return panel(text("mass_unit", "g") + clip + control + (coordinates ? coords : std::string()) + tracks);
}

TrackerDocument import(const std::string& xml)
{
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

const ObjectSlot& named(const TrackerDocument& document, std::string_view className)
{
    for (const auto& object : document.objects())
    {
        if (object.className == className)
        {
            return object;
        }
    }
    throw std::runtime_error("No object of class " + std::string(className));
}

template <typename State> const State& stateOf(const TrackerDocument& document, ObjectId id)
{
    return std::get<State>(*document.object(id)->value);
}

using motrack::test::required;

constexpr ObjectId A{1};
constexpr ObjectId B{2};
constexpr ObjectId V{3};

CommandValue element(Mark value)
{
    return FrameElement<Mark>{.value = value};
}

/// Everything a refused command must leave unchanged.
struct Snapshot
{
    std::string document;
    std::string graph;
    std::uint64_t revision;
    std::uint64_t documentRevision;
    bool canUndo;
    bool canRedo;
    bool modified;
    bool trackerModified;

    bool operator==(const Snapshot&) const = default;
};

Snapshot snapshot(const TrackerDocument& document, const DocumentHistory& history)
{
    return {.document = motrack::test::documentDumpText(document),
            .graph = motrack::test::graphText(document),
            .revision = history.revision(),
            .documentRevision = history.documentRevision(),
            .canUndo = history.canUndo(),
            .canRedo = history.canRedo(),
            .modified = history.isModified(),
            .trackerModified = history.isModified(motrack::model::SaveTarget::Tracker)};
}

CommandErrorCode refusal(TrackerDocument& document, DocumentHistory& history, const Command& command)
{
    const auto before = snapshot(document, history);
    const auto result = history.apply(document, command);
    EXPECT_FALSE(result);
    EXPECT_EQ(snapshot(document, history), before);
    return result ? CommandErrorCode::NothingToUndo : result.error().code;
}

TEST(Commands, SetFieldEditsOneFieldAndRecordsItsExactInverse)
{
    const auto original = import(experiment());
    auto document = original;
    DocumentHistory history;
    const auto center = named(document, cls("CenterOfMass")).id;
    const auto computed = document.graph().revision();

    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.5}));
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(document, A).mass, motrack::model::Read<double>(3.5));
    // A mass is a Definition: the mass, its own positions and the center of mass that weights them are invalidated.
    EXPECT_FALSE(document.graph().isCurrent({.object = A, .facet = Facet::Definition}, computed));
    EXPECT_FALSE(document.graph().isCurrent({.object = center, .facet = Facet::Geometry}, computed));
    EXPECT_TRUE(document.graph().isCurrent({.object = B, .facet = Facet::Definition}, computed));
    // The original value shares nothing that changed.
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(original, A).mass, motrack::model::Read<double>(2.0));
    EXPECT_EQ(original.graph().revision(), computed);

    // A rename changes the label only.
    const auto renamed = document.graph().revision();
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "name", .before = std::string("A"), .after = std::string("Z")}));
    EXPECT_EQ(document.graph().object(A)->label, std::optional<std::string>("Z"));
    EXPECT_TRUE(document.graph().planSince(renamed).order.empty());
    // Unit labels change no value and leave the graph alone.
    const auto labels = document.graph().revision();
    const auto shared = document.sharedGraph();
    const auto panel = document.singleton(Role::Panel)->id;
    ASSERT_TRUE(
        history.apply(document, SetField{.object = panel, .field = "mass_unit", .before = std::string("g"), .after = std::string("kg")}));
    EXPECT_EQ(document.graph().revision(), labels);
    EXPECT_EQ(document.sharedGraph(), shared);

    while (history.canUndo())
    {
        ASSERT_TRUE(history.undo(document));
    }
    EXPECT_EQ(document, original);
    EXPECT_EQ(motrack::test::documentDumpText(document), motrack::test::documentDumpText(original));
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
    EXPECT_GT(document.graph().revision(), labels);
    while (history.canRedo())
    {
        ASSERT_TRUE(history.redo(document));
    }
    EXPECT_EQ(motrack::legacyProject(document).massUnit, "kg");
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.front().name, "Z");
}

TEST(Commands, RefusesInvalidCommandsWithoutChangingTheDocumentHistoryRevisionsOrSaveHeads)
{
    auto document = import(experiment());
    DocumentHistory history;
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}));
    history.markSaved(motrack::model::SaveTarget::Tracker);
    ASSERT_TRUE(history.undo(document));
    const auto panel = document.singleton(Role::Panel)->id;
    const auto clip = document.singleton(Role::Clip)->id;
    const auto control = document.singleton(Role::ClipControl)->id;
    const auto coords = document.singleton(Role::Coordinates)->id;
    const auto center = named(document, cls("CenterOfMass")).id;
    const auto mass = [](CommandValue before, CommandValue after)
    {
        return SetField{.object = A, .field = "mass", .before = std::move(before), .after = std::move(after)};
    };
    const std::vector<std::pair<Command, CommandErrorCode>> cases{
        {SetField{.object = ObjectId{999}, .field = "mass", .before = 2.0, .after = 3.0}, CommandErrorCode::UnknownObject},
        {SetField{.object = A, .field = "color", .before = 2.0, .after = 3.0}, CommandErrorCode::UnknownField},
        {SetField{.object = panel, .field = "description", .before = motrack::osp::DecodeError::Missing, .after = std::string("x")},
         CommandErrorCode::UnknownField},
        {SetField{.object = center, .field = "name", .before = std::string("cm"), .after = std::string("x")},
         CommandErrorCode::UnknownField},
        {SetField{.object = A, .field = "framedata", .before = {}, .after = element({.x = 1, .y = 2})}, CommandErrorCode::InvalidElement},
        {SetField{.object = A, .field = "mass", .frame = 3, .before = 2.0, .after = 3.0}, CommandErrorCode::InvalidElement},
        {SetField{.object = A, .field = "framedata", .frame = -1, .before = {}, .after = element({.x = 1, .y = 2})},
         CommandErrorCode::InvalidElement},
        {mass(9.0, 3.0), CommandErrorCode::StaleValue},
        {mass(2.0, std::numeric_limits<double>::quiet_NaN()), CommandErrorCode::InvalidValue},
        {mass(2.0, std::numeric_limits<double>::infinity()), CommandErrorCode::InvalidValue},
        {mass(2.0, 0.0), CommandErrorCode::InvalidValue},
        {mass(2.0, std::string("heavy")), CommandErrorCode::InvalidValue},
        {mass(2.0, motrack::osp::DecodeError::Missing), CommandErrorCode::InvalidValue},
        {mass(2.0, 2.0), CommandErrorCode::NoChange},
        {SetField{.object = A, .field = "name", .before = std::string("A"), .after = std::string("a,b")}, CommandErrorCode::InvalidValue},
        {SetField{.object = A, .field = "name", .before = std::string("A"), .after = std::string()}, CommandErrorCode::InvalidValue},
        {SetField{.object = panel, .field = "mass_unit", .before = std::string("g"), .after = std::string("kg2")},
         CommandErrorCode::InvalidValue},
        {SetField{.object = clip, .field = "startframe", .before = 0, .after = -1}, CommandErrorCode::InvalidValue},
        {SetField{.object = clip, .field = "stepsize", .before = 1, .after = 0}, CommandErrorCode::InvalidValue},
        {SetField{.object = control, .field = "delta_t", .before = 40.0, .after = 0.0}, CommandErrorCode::InvalidValue},
        {SetField{.object = A, .field = "framedata", .frame = 5, .before = {}, .after = element({.x = std::nan(""), .y = 1})},
         CommandErrorCode::InvalidValue},
        {SetField{.object = A,
                  .field = "framedata",
                  .frame = 5,
                  .before = {},
                  .after = FrameElement<Mark>{.value = {.x = 1, .y = 1}, .node = motrack::osp::NodeId{3}}},
         CommandErrorCode::InvalidValue},
        {SetField{.object = A, .field = "framedata", .frame = 5, .before = {}, .after = FrameElement<motrack::model::VectorSample>{}},
         CommandErrorCode::InvalidValue},
        {SetField{.object = V,
                  .field = "framedata",
                  .frame = 2,
                  .before = {},
                  .after = FrameElement<motrack::model::VectorSample>{.value = {.xTail = std::numeric_limits<double>::max(),
                                                                                .yTail = 0,
                                                                                .xComponent = std::numeric_limits<double>::max(),
                                                                                .yComponent = 0}}},
         CommandErrorCode::InvalidValue},
        {SetField{.object = coords,
                  .field = "framedata",
                  .frame = 3,
                  .before = {},
                  .after =
                      FrameElement<motrack::model::CoordKey>{.value = {.xOrigin = 1, .yOrigin = 2, .angle = 0, .xScale = 0, .yScale = 1}}},
         CommandErrorCode::InvalidValue},
        {SetField{.object = A, .field = "keyFrames", .before = std::vector<std::int32_t>{0, 1}, .after = std::vector<std::int32_t>{1, 0}},
         CommandErrorCode::InvalidValue},
        {SetField{.object = A, .field = "framedata", .frame = 9, .before = {}, .after = {}}, CommandErrorCode::NoChange},
        {Batch{}, CommandErrorCode::NoChange},
        // A batch commits all of its members or none.
        {Batch{.commands = {mass(2.0, 3.0),
                            SetField{.object = A, .field = "name", .before = std::string("stale"), .after = std::string("x")}}},
         CommandErrorCode::StaleValue},
        {Remove{.object = panel}, CommandErrorCode::NotRemovable},
        {Remove{.object = clip}, CommandErrorCode::NotRemovable},
        {Remove{.object = ObjectId{999}}, CommandErrorCode::UnknownObject},
    };
    for (const auto& [command, code] : cases)
    {
        SCOPED_TRACE(motrack::model::commandErrorName(code));
        EXPECT_EQ(refusal(document, history, command), code);
    }
    // The history kept its redo entry and its saved head through every refusal.
    EXPECT_TRUE(history.canRedo());
    EXPECT_TRUE(history.isModified(motrack::model::SaveTarget::Tracker));
    ASSERT_TRUE(history.redo(document));
    EXPECT_FALSE(history.isModified(motrack::model::SaveTarget::Tracker));
}

TEST(Commands, NoCommandChangesAWithheldTrack)
{
    using motrack::model::UnknownState;
    // Two withheld tracks, one with a known name, between ordinary ones.
    const auto withheld = [](std::string_view type, std::optional<std::string> label)
    {
        return ObjectSlot{
            .role = Role::Track,
            .className = cls(type),
            .value = std::make_shared<const motrack::model::TypedValue>(UnknownState{.label = std::move(label), .withheld = true})};
    };
    auto parts = TrackerDocument().parts();
    parts.objects.push_back(withheld("PointMass", "lost"));
    parts.objects.push_back(withheld("Vector", std::nullopt));
    auto assembled = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(assembled) << assembled.error().message;
    auto document = *std::move(assembled);
    std::vector<ObjectId> lost;
    for (const auto& object : document.objects())
    {
        if (const auto* unknown = std::get_if<UnknownState>(object.value.get()); unknown != nullptr && unknown->withheld)
        {
            lost.push_back(object.id);
        }
    }
    ASSERT_EQ(lost.size(), 2u);
    const auto original = document;
    const auto same = [&]
    {
        return std::ranges::all_of(
            lost, [&](ObjectId id) { return document.object(id) != nullptr && *document.object(id) == *original.object(id); });
    };

    DocumentHistory history;
    const auto create = required(motrack::model::createTrack(document, Family::PointMass, "A"));
    const auto a = create.object.id;
    ASSERT_TRUE(history.apply(document, create));
    ASSERT_TRUE(history.apply(document, SetField{.object = a, .field = "name", .before = std::string("A"), .after = std::string("B")}));
    ASSERT_TRUE(history.undo(document)); // A redo entry must survive every refusal too.
    const SetField rename{.object = a, .field = "name", .before = std::string("A"), .after = std::string("C")};
    for (const auto id : lost)
    {
        const auto& slot = *document.object(id);
        SCOPED_TRACE(slot.className);
        // The same object with values, as an unfinished repair could make it.
        auto repaired = slot;
        repaired.value = std::make_shared<const motrack::model::TypedValue>(motrack::model::PointMassState{});
        repaired.className = cls("PointMass");
        // Another withheld track, with an identity that no track has had.
        auto added = slot;
        added.id = required(motrack::model::freshIdentity(document, AllocationRange::Counter));
        ASSERT_NE(added.id, id);
        const std::vector<Command> commands{
            SetField{.object = id, .field = "name", .before = std::string("lost"), .after = std::string("x")},
            SetField{.object = id, .field = "mass", .before = motrack::osp::DecodeError::Missing, .after = 2.0},
            SetField{.object = id, .field = "framedata", .frame = 0, .before = {}, .after = element({.x = 1, .y = 2})},
            SetField{.object = id, .field = "no such field", .before = {}, .after = {}},
            Remove{.object = id},
            Remove{.object = id, .restoreAt = motrack::model::Placement{.position = 0}},
            Insert{.object = repaired, .position = 0},
            Insert{.object = added, .position = 0},
            // A removed withheld track cannot exist, so no undo or redo may bring one back, by its own or a new identity.
            Insert{.object = slot, .restores = motrack::model::RemovedObject{.id = id}},
            Insert{.object = added, .restores = motrack::model::RemovedObject{.id = added.id}},
        };
        for (std::size_t index = 0; index < commands.size(); ++index)
        {
            SCOPED_TRACE(index);
            EXPECT_EQ(refusal(document, history, commands[index]), CommandErrorCode::Withheld);
            // A batch that changes something else first commits nothing, however deep the member is.
            EXPECT_EQ(refusal(document, history, Batch{.commands = {rename, Batch{.commands = {commands[index]}}}}),
                      CommandErrorCode::Withheld);
            for (const auto mode : {ApplyMode::Undo, ApplyMode::Redo})
            {
                const auto replayed = motrack::model::prepare(document, commands[index], {.mode = mode});
                ASSERT_FALSE(replayed);
                EXPECT_EQ(replayed.error().code, CommandErrorCode::Withheld);
                EXPECT_FALSE(replayed.error().message.empty());
            }
        }
    }
    EXPECT_TRUE(same());
    EXPECT_EQ(motrack::model::commandErrorName(CommandErrorCode::Withheld), "withheld");

    // Other tracks can be edited, removed and restored around them, and their identities are never given out again.
    ASSERT_TRUE(history.redo(document));
    EXPECT_TRUE(same());
    for (const auto* name : {"D", "E"})
    {
        const auto next = required(motrack::model::createTrack(document, Family::Vector, name));
        EXPECT_FALSE(std::ranges::contains(lost, next.object.id));
        ASSERT_TRUE(history.apply(document, next));
    }
    ASSERT_TRUE(history.apply(document, Remove{.object = a}));
    EXPECT_TRUE(same());
    while (history.canUndo())
    {
        ASSERT_TRUE(history.undo(document));
        EXPECT_TRUE(same());
    }
    while (history.canRedo())
    {
        ASSERT_TRUE(history.redo(document));
        EXPECT_TRUE(same());
    }

    // A known name of a withheld track is taken. One that was lost takes no name.
    EXPECT_TRUE(motrack::model::trackLabelInUse(document, "lost"));
    EXPECT_FALSE(motrack::model::trackLabelInUse(document, ""));
    EXPECT_EQ(refusal(document, history, required(motrack::model::createTrack(document, Family::PointMass, "lost"))),
              CommandErrorCode::NameInUse);
}

TEST(Commands, InsertionTakesFreshIdentitiesAndUndoNeverRewindsTheAllocators)
{
    const auto original = import(experiment(false));
    auto document = original;
    DocumentHistory history;
    const auto next = document.nextObjectId();
    auto created = motrack::model::createTrack(document, Family::PointMass, "C");
    ASSERT_TRUE(created);
    EXPECT_EQ(created->object.id, ObjectId{next});
    // A created track carries no list position: the list follows the export order, its family's bound tracks first.
    EXPECT_EQ(created->position, document.objects().size());
    const auto before = snapshot(document, history);
    history.markSaved();
    ASSERT_TRUE(history.apply(document, *created));
    const auto afterCreation = motrack::test::documentDumpText(document);
    EXPECT_EQ(document.nextObjectId(), next + 1);
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.back().id, next);
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.size(), 3u); // After the two imported point masses.
    EXPECT_EQ(document.graph().object(ObjectId{next})->label, std::optional<std::string>("C"));
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.back().name, "C");
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.back().mass, 1.0);

    // Undo removes the created object from the document; the counter and the graph keep the identity from reuse.
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document.object(ObjectId{next}), nullptr);
    EXPECT_EQ(document.nextObjectId(), next + 1);
    EXPECT_TRUE(document.graph().wasRemoved(ObjectId{next}));
    EXPECT_TRUE(history.isModified()); // The advanced counter is unsaved.
    EXPECT_NE(snapshot(document, history).document, before.document);
    // A fresh creation cannot reuse the identity, and redo brings back the same object.
    EXPECT_EQ(motrack::model::freshIdentity(document, AllocationRange::Counter), ObjectId{next + 1});
    EXPECT_EQ(refusal(document, history, *created), CommandErrorCode::InvalidIdentity);
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(motrack::test::documentDumpText(document), afterCreation);
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));

    // Countdown identities: an inserted coordinate system takes the value below the low-water mark, which never rises.
    const auto lowWater = document.countdownLowWater();
    auto coordinates = motrack::model::createSingleton(
        document,
        Role::Coordinates,
        motrack::model::CoordinatesState{
            .fixedOrigin = true, .fixedAngle = true, .fixedScale = true, .locked = motrack::model::missing<bool>(), .keys = {}});
    ASSERT_TRUE(coordinates);
    EXPECT_EQ(coordinates->object.id, ObjectId{lowWater - 1});
    history.markSaved();
    ASSERT_TRUE(history.apply(document, *coordinates));
    EXPECT_EQ(document.countdownLowWater(), lowWater - 1);
    EXPECT_EQ(refusal(document,
                      history,
                      required(motrack::model::createSingleton(document, Role::Coordinates, motrack::model::CoordinatesState{}))),
              CommandErrorCode::InvalidObject); // One typed coordinate system.
    ASSERT_TRUE(history.undo(document));
    EXPECT_FALSE(history.isModified()); // The low-water mark is not saved before native version 7.
    EXPECT_EQ(document.countdownLowWater(), lowWater - 1);
    EXPECT_EQ(motrack::model::freshIdentity(document, AllocationRange::Countdown), ObjectId{lowWater - 2});
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(document.singleton(Role::Coordinates)->id, ObjectId{lowWater - 1});

    // Malformed insertions.
    auto insert = required(motrack::model::createTrack(document, Family::Vector, "w"));
    const auto expectRefused = [&](const std::function<void(Insert&)>& change, CommandErrorCode code)
    {
        auto changed = insert;
        change(changed);
        EXPECT_EQ(refusal(document, history, changed), code);
    };
    expectRefused([](Insert& item) { item.object.binding = motrack::osp::NodeId{1}; }, CommandErrorCode::InvalidObject);
    expectRefused([](Insert& item) { item.object.className = cls("PointMass"); }, CommandErrorCode::InvalidObject);
    expectRefused([](Insert& item)
                  { item.object.value = std::make_shared<const motrack::model::TypedValue>(motrack::model::UnknownState{}); },
                  CommandErrorCode::InvalidObject);
    expectRefused([](Insert& item) { item.object.role = Role::Panel; }, CommandErrorCode::InvalidObject);
    expectRefused([](Insert& item) { item.object.state = ObjectState::Removed; }, CommandErrorCode::InvalidObject);
    expectRefused([](Insert& item) { item.object.id = ObjectId{item.object.id.value + 1}; }, CommandErrorCode::InvalidIdentity);
    expectRefused([](Insert& item) { item.object.id = A; }, CommandErrorCode::InvalidIdentity);
    expectRefused([](Insert& item) { item.object.range = AllocationRange::Countdown; }, CommandErrorCode::InvalidIdentity);
    expectRefused([](Insert& item) { item.position = 1000; }, CommandErrorCode::InvalidPosition);
    expectRefused([](Insert& item) { item.restores = motrack::model::RemovedObject{.id = item.object.id}; },
                  CommandErrorCode::InvalidObject);
    expectRefused(
        [](Insert& item)
        {
            item.object.value =
                std::make_shared<const motrack::model::TypedValue>(motrack::model::VectorState{.name = std::string("bad;name")});
        },
        CommandErrorCode::InvalidValue);
    expectRefused(
        [](Insert& item)
        {
            motrack::model::VectorState state{.name = std::string("w")};
            state.samples.set(-1, {});
            item.object.value = std::make_shared<const motrack::model::TypedValue>(state);
        },
        CommandErrorCode::InvalidValue);
}

TEST(Commands, CreationStopsAtTheCountdownLowWaterMark)
{
    auto parts = TrackerDocument().parts();
    parts.nextObjectId = parts.countdownLowWater - 1;
    auto document = *TrackerDocument::assemble(parts);
    DocumentHistory history;
    const auto last = motrack::model::createTrack(document, Family::PointMass, "last");
    ASSERT_TRUE(last);
    ASSERT_TRUE(history.apply(document, *last));
    EXPECT_FALSE(document.hasCounterCapacity());
    EXPECT_FALSE(motrack::model::createTrack(document, Family::Vector, "overflow"));
    EXPECT_FALSE(motrack::model::freshIdentity(document, AllocationRange::Countdown));
    EXPECT_FALSE(motrack::model::createSingleton(document, Role::Coordinates, motrack::model::CoordinatesState{}));
    EXPECT_FALSE(motrack::model::createTrack(TrackerDocument(), Family::Unknown, "x"));
    EXPECT_FALSE(motrack::model::createSingleton(TrackerDocument(), Role::Track, motrack::model::PointMassState{}));
    ASSERT_TRUE(history.undo(document));
    EXPECT_FALSE(motrack::model::createTrack(document, Family::Vector, "reused"));
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.front().id, parts.countdownLowWater - 1);
}

TEST(Commands, RemovalKeepsBoundSlotsWhileReferencesDangleAndUndoBindsThemAgain)
{
    const auto original = import(experiment());
    auto document = original;
    DocumentHistory history;
    const auto references = original.graph().referencesTo(A);
    ASSERT_EQ(references.size(), 3u); // Center-of-mass member, tape attachment, model booster.
    const auto rendered = motrack::test::renderedReferences(original);

    ASSERT_TRUE(history.apply(document, Remove{.object = A}));
    const auto* removed = document.object(A);
    ASSERT_NE(removed, nullptr);
    EXPECT_EQ(removed->state, ObjectState::Removed);
    EXPECT_EQ(removed->binding, original.object(A)->binding);
    EXPECT_TRUE(std::ranges::none_of(motrack::legacyProject(document).pointMasses, [](const auto& mass) { return mass.id == A.value; }));
    EXPECT_FALSE(document.graph().contains(A));
    EXPECT_TRUE(document.graph().wasRemoved(A));
    for (const auto& reference : references)
    {
        const auto* dependency = document.graph().dependency(reference);
        ASSERT_NE(dependency, nullptr);
        EXPECT_EQ(dependency->target, A);
    }
    const auto plan = document.graph().plan();
    EXPECT_EQ(std::ranges::count(plan.references, motrack::model::ReferenceState::Dangling, &motrack::model::ReferenceDiagnostic::state),
              3);
    std::size_t dangling = 0;
    for (const auto& line : motrack::test::renderedReferences(document))
    {
        dangling += line.ends_with("status " + std::to_string(static_cast<int>(motrack::model::RenderStatus::Dangling))) ? 1 : 0;
    }
    EXPECT_EQ(dangling, 3u);
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.size(), 1u);
    EXPECT_EQ(refusal(document, history, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}),
              CommandErrorCode::UnknownObject);

    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(motrack::test::documentDumpText(document), motrack::test::documentDumpText(original));
    EXPECT_EQ(motrack::test::renderedReferences(document), rendered);
    EXPECT_EQ(document, original);

    // An owner takes its own dependencies and reference issues with it, and brings them back in document order.
    const auto protractor = named(document, cls("Protractor")).id;
    const auto tape = named(document, cls("TapeMeasure")).id;
    ASSERT_EQ(document.referenceIssues().size(), 1u);
    ASSERT_TRUE(history.apply(document, Batch{.commands = {Remove{.object = protractor}, Remove{.object = tape}}}));
    EXPECT_TRUE(document.referenceIssues().empty());
    EXPECT_TRUE(document.graph().dependencies({.object = tape, .facet = Facet::Geometry}).empty());
    EXPECT_EQ(document.graph().referencesTo(A).size(), 2u);
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(motrack::test::documentDumpText(document), motrack::test::documentDumpText(original));
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));

    // A created object leaves the document entirely; the counter keeps its identity.
    auto created = required(motrack::model::createTrack(document, Family::PointMass, "C"));
    ASSERT_TRUE(history.apply(document, created));
    ASSERT_TRUE(history.apply(document, Remove{.object = created.object.id}));
    EXPECT_EQ(document.object(created.object.id), nullptr);
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document.object(created.object.id)->state, ObjectState::Live);
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(Commands, MarksKeepTheirFrameObjectsAndTheKeyFramesB1Writes)
{
    const auto original = import(experiment());
    auto document = original;
    DocumentHistory history;
    const auto& baseline = stateOf<motrack::model::PointMassState>(original, A);
    const auto node = baseline.marks.find(1)->node;
    ASSERT_TRUE(node);
    const auto keys = [&](ObjectId id)
    {
        return stateOf<motrack::model::PointMassState>(document, id).keyFrames;
    };
    const auto apply = [&](ObjectId id, std::int32_t frame, std::optional<Mark> value)
    {
        auto command = motrack::model::setMark(document, id, frame, value);
        ASSERT_TRUE(command);
        ASSERT_TRUE(history.apply(document, *command));
    };

    // Changing a saved key frame's mark keeps the keys and the frame object with its unknown property.
    auto changed = motrack::model::setMark(document, A, 1, Mark{.x = 5, .y = 6});
    ASSERT_TRUE(changed);
    EXPECT_TRUE(std::holds_alternative<SetField>(*changed));
    ASSERT_TRUE(history.apply(document, *changed));
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(document, A).marks.find(1)->node, node);
    EXPECT_EQ(keys(A), baseline.keyFrames);
    // A new mark is a key frame; removing a saved mark drops its key.
    apply(A, 4, Mark{.x = 1, .y = 1});
    EXPECT_EQ(keys(A), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{0, 1, 4}));
    apply(A, 0, std::nullopt);
    EXPECT_EQ(keys(A), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{1, 4}));
    // Returning to the baseline's marks restores the baseline's own reading, not an equal edit.
    apply(A, 4, std::nullopt);
    apply(A, 0, Mark{.x = 1, .y = 2});
    EXPECT_EQ(keys(A), baseline.keyFrames);
    apply(A, 1, Mark{.x = 3, .y = 4});
    EXPECT_EQ(keys(A), baseline.keyFrames);
    // A mark added again after its removal is a new frame object.
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(document, A).marks.find(0)->value, baseline.marks.find(0)->value);
    EXPECT_FALSE(stateOf<motrack::model::PointMassState>(document, A).marks.find(0)->node);

    // A track whose file saves no key frames reads every mark as a key, and keeps its unsaved reading when unchanged.
    apply(B, 2, Mark{.x = 1, .y = 1});
    EXPECT_EQ(keys(B), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{2}));
    apply(B, 2, std::nullopt);
    EXPECT_EQ(keys(B), motrack::model::missing<std::vector<std::int32_t>>());

    // A created point mass keys every mark, and saves none without marks.
    auto created = required(motrack::model::createTrack(document, Family::PointMass, "C"));
    ASSERT_TRUE(history.apply(document, created));
    const auto id = created.object.id;
    apply(id, 3, Mark{.x = 1, .y = 1});
    apply(id, 1, Mark{.x = 2, .y = 2});
    EXPECT_EQ(keys(id), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{1, 3}));
    apply(id, 1, std::nullopt);
    apply(id, 3, std::nullopt);
    EXPECT_EQ(keys(id), motrack::model::missing<std::vector<std::int32_t>>());

    // Removing a mark and undoing brings back its frame object, so export can write the original element again.
    apply(A, 1, std::nullopt);
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(document, A).marks.find(1), nullptr);
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(document, A).marks.find(1)->node, node);
    while (history.canUndo())
    {
        ASSERT_TRUE(history.undo(document));
    }
    const auto restored = motrack::test::documentDumpText(document);
    auto expected = original.parts();
    expected.nextObjectId = document.nextObjectId();
    EXPECT_EQ(restored, motrack::test::documentDumpText(*TrackerDocument::assemble(expected)));
    EXPECT_FALSE(motrack::model::setMark(document, ObjectId{999}, 0, Mark{}));
    EXPECT_FALSE(motrack::model::setMark(document, V, 0, Mark{}));
}

TEST(Commands, BatchesCommitOnceAndUndoTheirMembersInReverseOrder)
{
    const auto original = import(experiment(false));
    auto document = original;
    DocumentHistory history;
    const auto created = required(motrack::model::createTrack(document, Family::Vector, "w"));
    const Batch batch{
        .commands = {SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0},
                     Batch{.commands = {SetField{.object = A, .field = "name", .before = std::string("A"), .after = std::string("Z")}}},
                     created,
                     SetField{.object = created.object.id,
                              .field = "framedata",
                              .frame = 0,
                              .before = {},
                              .after = FrameElement<motrack::model::VectorSample>{
                                  .value = {.xTail = 1, .yTail = 2, .xComponent = 3, .yComponent = 4}}}}};
    const auto prepared = motrack::model::prepare(document, batch);
    ASSERT_TRUE(prepared);
    const auto& inverse = std::get<Batch>(prepared->inverse);
    ASSERT_EQ(inverse.commands.size(), 4u);
    EXPECT_TRUE(std::holds_alternative<SetField>(inverse.commands[0]));
    EXPECT_EQ(std::get<Remove>(inverse.commands[1]).object, created.object.id);
    EXPECT_TRUE(std::holds_alternative<Batch>(inverse.commands[2]));
    EXPECT_EQ(std::get<SetField>(inverse.commands[3]).field, "mass");
    EXPECT_EQ(document, original); // Preparing changes nothing.

    const auto revision = history.revision();
    ASSERT_TRUE(history.apply(document, batch));
    EXPECT_EQ(history.revision(), revision + 1);
    EXPECT_EQ(motrack::legacyProject(document).vectors.back().samples.size(), 1u);
    ASSERT_TRUE(history.undo(document));
    EXPECT_FALSE(history.canUndo());
    auto expected = original.parts();
    expected.nextObjectId = document.nextObjectId();
    EXPECT_EQ(motrack::test::documentDumpText(document), motrack::test::documentDumpText(*TrackerDocument::assemble(expected)));
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.front().name, "Z");
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(Commands, InsertedDependenciesRefuseCyclesWithTheirPath)
{
    auto document = import(experiment(false));
    DocumentHistory history;
    auto member = required(motrack::model::createTrack(document, Family::PointMass, "C"));
    member.dependencies = {
        {.facet = Facet::Geometry, .dependency = motrack::model::boundDependency(DependencyKind::MemberOf, 0, A, Facet::Geometry)}};
    auto cyclic = member;
    cyclic.dependencies = {{.facet = Facet::Geometry,
                            .dependency = motrack::model::boundDependency(DependencyKind::MemberOf, 0, member.object.id, Facet::Data)}};
    const auto before = snapshot(document, history);
    const auto refused = history.apply(document, cyclic);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, CommandErrorCode::GraphRefused);
    EXPECT_NE(refused.error().message.find("cycle"), std::string::npos);
    EXPECT_EQ(snapshot(document, history), before);
    ASSERT_TRUE(history.apply(document, member));
    EXPECT_EQ(document.graph().referencesTo(A).size(), 4u);
    // Undo and redo restore the object with its dependencies.
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document.graph().referencesTo(A).size(), 3u);
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(document.graph().dependencies({.object = member.object.id, .facet = Facet::Geometry}).size(), 1u);
}

TEST(Commands, LabelChangesAndCreationsRenderEveryReferenceAgain)
{
    auto document = import(experiment());
    DocumentHistory history;
    const auto status = [&](std::string_view needle)
    {
        for (const auto& line : motrack::test::renderedReferences(document))
        {
            if (line.contains(needle))
            {
                return line.substr(line.rfind("status ") + 7);
            }
        }
        return std::string("none");
    };
    const auto faithful = std::to_string(static_cast<int>(motrack::model::RenderStatus::Faithful));
    EXPECT_EQ(status("member-of 0 -> 1 "), faithful);
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "name", .before = std::string("A"), .after = std::string("Z")}));
    EXPECT_EQ(status("member-of 0 -> 1 "), faithful);
    EXPECT_TRUE(status("booster-of").contains(faithful));
    // A label another point mass has makes a reload ambiguous. A new command refuses to make one, but a document can hold
    // one: here an update outside history gives B the label that A has now, and the undo of A's rename ends the ambiguity.
    EXPECT_EQ(refusal(document, history, SetField{.object = A, .field = "name", .before = std::string("Z"), .after = std::string("B")}),
              CommandErrorCode::NameInUse);
    auto parts = document.parts();
    auto& slot = *std::ranges::find(parts.objects, B, &ObjectSlot::id);
    auto state = std::get<motrack::model::PointMassState>(*slot.value);
    state.name = std::string("Z");
    slot.value = std::make_shared<const motrack::model::TypedValue>(state);
    history.update(document, *TrackerDocument::assemble(parts));
    EXPECT_EQ(status("member-of 0 -> 1 "), std::to_string(static_cast<int>(motrack::model::RenderStatus::Ambiguous)));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(status("member-of 0 -> 1 "), faithful);
    // A created track named like an unresolved saved name would capture it on reload.
    EXPECT_EQ(status("'missing' binding"), faithful);
    ASSERT_TRUE(history.apply(document, required(motrack::model::createTrack(document, Family::PointMass, "missing"))));
    EXPECT_EQ(status("'missing' binding"), std::to_string(static_cast<int>(motrack::model::RenderStatus::Rebinds)));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(status("'missing' binding"), faithful);
}

SetField renaming(ObjectId id, std::string_view before, std::string_view after)
{
    return {.object = id, .field = "name", .before = std::string(before), .after = std::string(after)};
}

std::vector<std::string> trackLabels(const TrackerDocument& document)
{
    std::vector<std::string> labels;
    for (const auto& object : document.objects())
    {
        if (object.role == Role::Track && object.state == ObjectState::Live)
        {
            labels.push_back(motrack::model::graphLabel(object).value_or("(none)"));
        }
    }
    return labels;
}

TEST(Commands, ANewNameMustBeFreeInTheWholeDocument)
{
    auto document = import(experiment());
    DocumentHistory history;
    const std::vector<std::string> labels{"A", "B", "v", "cm", "tape", "model", "bad"};
    ASSERT_EQ(trackLabels(document), labels);
    // The name of any other track: a point mass, a vector, a preserved track or a tool, for a rename and for either
    // kind of creation. The value itself is valid, so no field refusal comes with it.
    for (const auto& name : labels)
    {
        SCOPED_TRACE(name);
        for (const auto& [id, own] : std::map<ObjectId, std::string>{{A, "A"}, {B, "B"}, {V, "v"}})
        {
            EXPECT_EQ(motrack::model::trackLabelInUse(document, name, id), name != own);
            const auto refused = history.apply(document, renaming(id, own, name));
            ASSERT_FALSE(refused);
            EXPECT_EQ(refused.error().code, name == own ? CommandErrorCode::NoChange : CommandErrorCode::NameInUse);
            EXPECT_EQ(refused.error().refusal, std::nullopt);
        }
        EXPECT_TRUE(motrack::model::trackLabelInUse(document, name));
        for (const auto family : {Family::PointMass, Family::Vector})
        {
            EXPECT_EQ(refusal(document, history, required(motrack::model::createTrack(document, family, name))),
                      CommandErrorCode::NameInUse);
        }
    }
    EXPECT_FALSE(history.canUndo());

    // Names are compared exactly: another case or another Unicode form of the same text is another name. A name that
    // fails its own check is refused for that.
    const std::string composed = "\xC3\xA9";
    const std::string decomposed = "e\xCC\x81";
    for (const auto& [before, after] : std::vector<std::pair<std::string, std::string>>{{"A", "b"}, {"b", "V"}, {"V", composed}})
    {
        EXPECT_FALSE(motrack::model::trackLabelInUse(document, after));
        ASSERT_TRUE(history.apply(document, renaming(A, before, after))) << after;
    }
    ASSERT_TRUE(history.apply(document, renaming(B, "B", decomposed)));
    EXPECT_EQ(refusal(document, history, renaming(V, "v", composed)), CommandErrorCode::NameInUse);
    EXPECT_EQ(refusal(document, history, renaming(V, "v", "")), CommandErrorCode::InvalidValue);
    EXPECT_FALSE(motrack::model::trackLabelInUse(document, ""));

    // A name is free again once its track is renamed or removed, and taken again once the step is undone.
    ASSERT_TRUE(history.apply(document, required(motrack::model::createTrack(document, Family::Vector, "A"))));
    EXPECT_EQ(refusal(document, history, renaming(A, composed, "A")), CommandErrorCode::NameInUse);
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.apply(document, Remove{.object = named(document, cls("TapeMeasure")).id}));
    EXPECT_FALSE(motrack::model::trackLabelInUse(document, "tape"));
    ASSERT_TRUE(history.apply(document, renaming(V, "v", "tape")));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.undo(document));
    EXPECT_TRUE(motrack::model::trackLabelInUse(document, "tape"));
    EXPECT_EQ(refusal(document, history, renaming(V, "v", "tape")), CommandErrorCode::NameInUse);
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(Commands, ABatchComparesEachNameWithThoseOfTheMembersBeforeIt)
{
    const auto original = import(experiment());
    auto document = original;
    DocumentHistory history;
    const auto created = required(motrack::model::createTrack(document, Family::PointMass, "new"));
    auto second = created;
    second.object.id.value += 1;
    second.position += 1;
    const std::vector<Batch> refused{
        // Exchanging two names directly: the first rename still meets the second track's name.
        {.commands = {renaming(A, "A", "B"), renaming(B, "B", "A")}},
        {.commands = {renaming(A, "A", "X"), renaming(B, "B", "X")}},
        {.commands = {created, renaming(A, "A", "new")}},
        {.commands = {renaming(A, "A", "new"), created}},
        {.commands = {created, second}},
        // The name is free only after the removal or rename, not before it, however the members are nested.
        {.commands = {renaming(A, "A", "B"), Remove{.object = B}}},
        {.commands = {Batch{.commands = {renaming(A, "A", "X")}}, Batch{.commands = {renaming(V, "v", "X")}}}},
    };
    for (std::size_t index = 0; index < refused.size(); ++index)
    {
        SCOPED_TRACE(index);
        EXPECT_EQ(refusal(document, history, refused[index]), CommandErrorCode::NameInUse);
    }

    // With a third name in between, two tracks exchange names in one step, which undo and redo cross as a whole.
    ASSERT_TRUE(
        history.apply(document, Batch{.commands = {renaming(A, "A", "temporary"), renaming(B, "B", "A"), renaming(A, "temporary", "B")}}));
    const std::vector<std::string> exchanged{"B", "A", "v", "cm", "tape", "model", "bad"};
    EXPECT_EQ(trackLabels(document), exchanged);
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document, original);
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(trackLabels(document), exchanged);
    ASSERT_TRUE(history.undo(document));

    // A name that an earlier member frees can be used by a later one.
    ASSERT_TRUE(history.apply(document, Batch{.commands = {Remove{.object = B}, renaming(A, "A", "B")}}));
    EXPECT_EQ(trackLabels(document), (std::vector<std::string>{"B", "v", "cm", "tape", "model", "bad"}));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.apply(
        document, Batch{.commands = {renaming(A, "A", "Z"), required(motrack::model::createTrack(document, Family::PointMass, "A"))}}));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(trackLabels(document), trackLabels(original));
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(Commands, DocumentsThatAlreadyHoldDuplicateNamesOpenAndKeepTheirHistory)
{
    const auto original =
        import(panel("<property name='tracks' type='collection' class='java.util.ArrayList'>" + track("PointMass", "same") +
                     track("PointMass", "same") + track("Vector", "same") + track("CoordAxes", "same") + "</property>"));
    auto document = original;
    DocumentHistory history;
    const std::vector<std::string> same(4, "same");
    ASSERT_EQ(trackLabels(document), same);
    const auto missing = motrack::osp::DecodeError::Missing;

    // Every edit other than taking the name works, and a track keeps its own name without a name refusal.
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = missing, .after = 3.0}));
    ASSERT_TRUE(history.apply(document, motrack::model::setMark(document, B, 2, Mark{.x = 1, .y = 2}).value()));
    EXPECT_EQ(refusal(document, history, renaming(A, "same", "same")), CommandErrorCode::NoChange);
    EXPECT_EQ(refusal(document, history, required(motrack::model::createTrack(document, Family::Vector, "same"))),
              CommandErrorCode::NameInUse);

    // A rename leaves the duplicates and cannot be repeated backwards as a new edit, but its undo returns to them.
    ASSERT_TRUE(history.apply(document, renaming(B, "same", "other")));
    EXPECT_EQ(refusal(document, history, renaming(B, "other", "same")), CommandErrorCode::NameInUse);
    ASSERT_TRUE(history.apply(document, Remove{.object = A}));
    ASSERT_TRUE(history.apply(document, Remove{.object = V}));
    const std::vector<std::string> left{"other", "same"};
    EXPECT_EQ(trackLabels(document), left);
    while (history.canUndo())
    {
        ASSERT_TRUE(history.undo(document));
        EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
    }
    EXPECT_EQ(document, original);
    while (history.canRedo())
    {
        ASSERT_TRUE(history.redo(document));
        EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
    }
    EXPECT_EQ(trackLabels(document), left);

    // Undo restores a track even when its name has been given to another one outside the history.
    auto parts = document.parts();
    auto& slot = *std::ranges::find(parts.objects, B, &ObjectSlot::id);
    auto state = std::get<motrack::model::PointMassState>(*slot.value);
    state.name = std::string("same");
    slot.value = std::make_shared<const motrack::model::TypedValue>(state);
    history.update(document, *TrackerDocument::assemble(parts));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(trackLabels(document), same);
}

/// A media-free, timed experiment with one point mass and no other time provider.
std::string timed()
{
    const auto clip = "<property name='videoclip' type='object'><object class='org.opensourcephysics.media.core.VideoClip'>" +
                      number("startframe", "0", "int") + number("stepsize", "1", "int") + number("stepcount", "10", "int") +
                      number("starttime", "0.0") + "</object></property>";
    const auto control = "<property name='clipcontrol' type='object'><object class='org.opensourcephysics.media.core.StepperClipControl'>" +
                         number("delta_t", "40.0") + "</object></property>";
    return panel(clip + control + "<property name='tracks' type='collection' class='java.util.ArrayList'>" + track("PointMass", "A") +
                 "</property>");
}

TEST(Commands, ClipCommandsKeepConstantTimingAndTheTimingProviderGuard)
{
    auto document = import(timed());
    DocumentHistory history;
    const auto clip = document.singleton(Role::Clip)->id;
    const auto control = document.singleton(Role::ClipControl)->id;
    const auto duration = [&](double value)
    {
        auto parts = document.parts();
        auto& slot = *std::ranges::find(parts.objects, control, &ObjectSlot::id);
        auto state = std::get<motrack::model::ClipControlState>(*slot.value);
        state.deltaT = value;
        slot.value = std::make_shared<const motrack::model::TypedValue>(state);
        history.update(document, *TrackerDocument::assemble(parts));
    };
    ASSERT_TRUE(history.apply(document, SetField{.object = control, .field = "delta_t", .before = 40.0, .after = 50.0}));
    EXPECT_EQ(motrack::model::clipTimeline(document).frameDurationMs, std::optional<double>(50.0));

    // A model can supply its own time, so constant timing edits are refused while one is present.
    auto parts = document.parts();
    parts.objects.push_back({.id = {},
                             .role = Role::Track,
                             .className = cls("DynamicParticle"),
                             .value = std::make_shared<const motrack::model::TypedValue>(motrack::model::UnknownState{})});
    auto guarded = *TrackerDocument::assemble(parts);
    DocumentHistory guardedHistory;
    EXPECT_EQ(refusal(guarded, guardedHistory, SetField{.object = control, .field = "delta_t", .before = 50.0, .after = 60.0}),
              CommandErrorCode::TimingInvariant);
    // So are media.
    parts = document.parts();
    parts.media.references = {"movie.mp4"};
    auto media = *TrackerDocument::assemble(parts);
    DocumentHistory mediaHistory;
    EXPECT_EQ(refusal(media, mediaHistory, SetField{.object = control, .field = "delta_t", .before = 50.0, .after = 60.0}),
              CommandErrorCode::TimingInvariant);

    // A clip whose step times overflow, or that ends past the source frames, is refused.
    EXPECT_EQ(refusal(document, history, SetField{.object = control, .field = "delta_t", .before = 50.0, .after = 1e308}),
              CommandErrorCode::TimingInvariant);
    parts = document.parts();
    parts.media.sourceFrameCount = 5;
    history.update(document, *TrackerDocument::assemble(parts));
    EXPECT_EQ(refusal(document, history, SetField{.object = clip, .field = "stepcount", .before = 10, .after = 6}),
              CommandErrorCode::TimingInvariant);
    parts.media.sourceFrameCount.reset();
    history.update(document, *TrackerDocument::assemble(parts));

    // A legacy duration whose step times overflow: shortening the clip repairs it, and undo restores it exactly, but
    // only while the duration is still the one the command started from.
    duration(1e308);
    ASSERT_TRUE(history.apply(document, SetField{.object = clip, .field = "stepcount", .before = 10, .after = 1}));
    duration(9e307);
    EXPECT_EQ(history.undo(document).error().code, CommandErrorCode::TimingInvariant);
    duration(1e308);
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(motrack::model::clipTimeline(document).stepCount, std::optional<std::int32_t>(10));
    // Redo always checks: the shortened clip is valid with this duration.
    ASSERT_TRUE(history.redo(document));
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(Commands, ValueAccessorsReachEveryTypedField)
{
    using namespace motrack::model;
    for (const auto family :
         {Family::Panel, Family::Clip, Family::Video, Family::ClipControl, Family::Coordinates, Family::PointMass, Family::Vector})
    {
        SCOPED_TRACE(std::string(familyName(family)));
        TypedValue value = UnknownState{};
        switch (family)
        {
        case Family::Panel:
            value = PanelState{};
            break;
        case Family::Clip:
            value = ClipState{};
            break;
        case Family::Video:
            value = VideoState{};
            break;
        case Family::ClipControl:
            value = ClipControlState{};
            break;
        case Family::Coordinates:
            value = CoordinatesState{};
            break;
        case Family::PointMass:
            value = PointMassState{};
            break;
        default:
            value = VectorState{};
            break;
        }
        for (const auto& field : fieldDescriptors(family))
        {
            SCOPED_TRACE(std::string(field.id));
            if (field.kind == FieldKind::FrameKeyed)
            {
                EXPECT_EQ(fieldValue(value, field.id, 2), std::optional<CommandValue>(CommandValue{}));
                EXPECT_FALSE(fieldValue(value, field.id));
                EXPECT_FALSE(setFieldValue(value, field.id, 2, 1.0));
                continue;
            }
            EXPECT_EQ(fieldValue(value, field.id), std::optional<CommandValue>(motrack::osp::DecodeError::Missing));
            EXPECT_FALSE(fieldValue(value, field.id, 2));
            if (field.id == "paths")
            {
                continue; // An optional array rather than an accessor result; checked below.
            }
            EXPECT_FALSE(setFieldValue(value, field.id, 2, motrack::osp::DecodeError::Malformed));
            ASSERT_TRUE(setFieldValue(value, field.id, std::nullopt, motrack::osp::DecodeError::Malformed));
            EXPECT_EQ(fieldValue(value, field.id), std::optional<CommandValue>(motrack::osp::DecodeError::Malformed));
            EXPECT_FALSE(setFieldValue(value, field.id, std::nullopt, FrameElement<Mark>{}));
        }
        EXPECT_FALSE(fieldValue(value, "nothing"));
        EXPECT_FALSE(setFieldValue(value, "nothing", std::nullopt, 1.0));
    }
    TypedValue video = VideoState{};
    ASSERT_TRUE(setFieldValue(video, "paths", std::nullopt, std::vector<std::string>{"a.png"}));
    EXPECT_EQ(fieldValue(video, "paths"), std::optional<CommandValue>(std::vector<std::string>{"a.png"}));
    ASSERT_TRUE(setFieldValue(video, "paths", std::nullopt, motrack::osp::DecodeError::Missing));
    EXPECT_FALSE(std::get<VideoState>(video).paths);
    EXPECT_FALSE(setFieldValue(video, "paths", std::nullopt, 1.0));
    EXPECT_FALSE(fieldValue(TypedValue(UnknownState{}), "name"));
    EXPECT_TRUE(sameValue(std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::quiet_NaN()));
    EXPECT_FALSE(sameValue(1.0, 1));
    EXPECT_TRUE(sameValue(FrameElement<Mark>{.value = {.x = 1, .y = 2}, .node = motrack::osp::NodeId{4}},
                          FrameElement<Mark>{.value = {.x = 1, .y = 2}}));
    for (auto code = 0; code <= static_cast<int>(CommandErrorCode::NothingToUndo); ++code)
    {
        EXPECT_FALSE(commandErrorName(static_cast<CommandErrorCode>(code)).empty());
    }
}

TEST(DocumentHistory, AssignmentNeverLowersARevisionAndKeepsTheRuntimeIdentity)
{
    auto document = import(experiment());
    DocumentHistory history;
    const DocumentHistory other;
    EXPECT_NE(history.runtimeIdentity(), other.runtimeIdentity());
    for (const auto mass : {3.0, 4.0, 5.0})
    {
        const auto before = std::get<double>(required(motrack::model::fieldValue(*document.object(A)->value, "mass")));
        ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = before, .after = mass}));
    }
    const auto saved = std::make_shared<const TrackerDocument>(document);
    const auto computed = document.graph().revision();
    const auto revision = history.revision();
    const auto documentRevision = history.documentRevision();
    const auto identity = history.runtimeIdentity();

    // A replacement whose graph revisions are all lower than the live graph's.
    const auto incoming = import(experiment());
    ASSERT_LT(incoming.graph().revision(), computed);
    history.assign(document, incoming);
    EXPECT_GT(document.graph().revision(), computed);
    for (const auto& object : document.objects())
    {
        for (const auto facet : {Facet::Definition, Facet::Geometry, Facet::Data})
        {
            EXPECT_FALSE(document.graph().isCurrent({.object = object.id, .facet = facet}, computed));
        }
    }
    EXPECT_EQ(document, incoming);
    EXPECT_LT(incoming.graph().revision(), computed); // The incoming value's own graph is shared, not changed.
    EXPECT_FALSE(history.canUndo());
    EXPECT_FALSE(history.isModified());
    EXPECT_GT(history.revision(), revision);
    EXPECT_GT(history.documentRevision(), documentRevision);
    EXPECT_EQ(history.runtimeIdentity(), identity);

    // Revert to a value whose graph revision is higher still: the floor follows it.
    const auto live = document.graph().revision();
    history.assign(document, *saved);
    EXPECT_EQ(document.graph().revision(), Revision{std::max(saved->graph().revision().value, live.value) + 1});

    // An update outside history keeps the entries and save heads and advances only the document revision.
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 5.0, .after = 6.0}));
    history.markSaved();
    const auto beforeUpdate = history.revision();
    const auto documentBeforeUpdate = history.documentRevision();
    const auto graphBefore = document.graph().revision();
    auto parts = document.parts();
    parts.media.sourceFrameCount = 100;
    history.update(document, *TrackerDocument::assemble(parts));
    EXPECT_EQ(history.revision(), beforeUpdate);
    EXPECT_EQ(history.documentRevision(), documentBeforeUpdate + 1);
    EXPECT_GT(document.graph().revision(), graphBefore);
    EXPECT_FALSE(history.isModified());
    EXPECT_TRUE(history.canUndo());
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document.media().sourceFrameCount, std::optional<std::int32_t>(100));

    TrackerDocument empty;
    DocumentHistory fresh;
    EXPECT_EQ(fresh.undo(empty).error().code, CommandErrorCode::NothingToUndo);
    EXPECT_EQ(fresh.redo(empty).error().code, CommandErrorCode::NothingToUndo);
}

TEST(DocumentHistory, UndoAndRedoCheckTheCurrentValueAndKeepTheHeadWhenRefused)
{
    auto document = import(experiment());
    DocumentHistory history;
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}));
    auto parts = document.parts();
    auto& slot = *std::ranges::find(parts.objects, A, &ObjectSlot::id);
    auto state = std::get<motrack::model::PointMassState>(*slot.value);
    state.mass = 9.0;
    slot.value = std::make_shared<const motrack::model::TypedValue>(state);
    history.update(document, *TrackerDocument::assemble(parts));
    const auto revision = history.revision();
    const auto undone = history.undo(document);
    ASSERT_FALSE(undone);
    EXPECT_EQ(undone.error().code, CommandErrorCode::StaleValue);
    EXPECT_EQ(history.revision(), revision);
    EXPECT_TRUE(history.canUndo());
    EXPECT_FALSE(history.canRedo());
}

TEST(DocumentHistory, InstalledValuesNeverRewindTheAllocators)
{
    auto document = import(experiment(false));
    DocumentHistory history;
    const auto created = required(motrack::model::createTrack(document, Family::Vector, "w"));
    const auto reused = created.object.id;
    ASSERT_TRUE(history.apply(document, created));
    ASSERT_TRUE(history.apply(document, Remove{.object = reused}));
    // An update whose counter is back at the removed identity's value keeps the live counter, so creation cannot hand the
    // identity out again while the history still holds it.
    auto parts = document.parts();
    parts.nextObjectId = reused.value;
    history.update(document, *TrackerDocument::assemble(parts));
    EXPECT_EQ(document.nextObjectId(), reused.value + 1);
    EXPECT_EQ(required(motrack::model::createTrack(document, Family::Vector, "x")).object.id, ObjectId{reused.value + 1});
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document.object(reused), nullptr);

    // An inserted coordinate system lowers the low-water mark; Revert to a value from before keeps it lowered, and the
    // counter's high-water mark.
    const auto saved = import(experiment(false));
    const auto coordinates = required(motrack::model::createSingleton(document, Role::Coordinates, motrack::model::CoordinatesState{}));
    ASSERT_TRUE(history.apply(document, coordinates));
    const auto lowWater = document.countdownLowWater();
    ASSERT_LT(lowWater, saved.countdownLowWater());
    history.assign(document, saved);
    EXPECT_EQ(document.countdownLowWater(), lowWater);
    EXPECT_EQ(document.nextObjectId(), reused.value + 1);
    EXPECT_EQ(document.objects().size(), saved.objects().size());
    EXPECT_EQ(required(motrack::model::freshIdentity(document, AllocationRange::Countdown)), ObjectId{lowWater - 1});
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(DocumentHistory, BelongsToTheLiveDocumentItWasFirstGiven)
{
    auto document = import(experiment(false));
    auto other = document;
    DocumentHistory history;
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}));
    EXPECT_EQ(history.apply(other, SetField{.object = A, .field = "mass", .before = 2.0, .after = 4.0}).error().code,
              CommandErrorCode::ForeignDocument);
    EXPECT_EQ(history.undo(other).error().code, CommandErrorCode::ForeignDocument);
    EXPECT_EQ(history.redo(other).error().code, CommandErrorCode::ForeignDocument);
    EXPECT_THROW(history.assign(other, document), std::logic_error);
    EXPECT_THROW(history.update(other, document), std::logic_error);
    EXPECT_TRUE(history.canUndo());
    EXPECT_EQ(stateOf<motrack::model::PointMassState>(other, A).mass, motrack::model::Read<double>(2.0));
    ASSERT_TRUE(history.undo(document));
}

TEST(DocumentHistory, CountsOnlyAssignmentsThatInstalledAValue)
{
    auto document = import(experiment(false));
    const auto original = document;
    DocumentHistory history;
    EXPECT_EQ(history.assignmentCount(), 0u);

    // Nothing that keeps the live document counts: commands, refusals, undo, redo, steps that change nothing, saves,
    // updates outside history and clearing the history.
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}));
    ASSERT_FALSE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 4.0}));
    ASSERT_TRUE(history.recordUnchanged(document));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.redo(document));
    history.markSaved();
    history.invalidateSaved();
    history.update(document, motrack::model::adoptMediaExtent(document, 100));
    history.clear();
    EXPECT_EQ(history.assignmentCount(), 0u);

    // Revert and replacement each count once, an equal value included.
    history.assign(document, original);
    EXPECT_EQ(history.assignmentCount(), 1u);
    history.replace(document, original);
    EXPECT_EQ(history.assignmentCount(), 2u);
    history.replace(document, document);
    EXPECT_EQ(history.assignmentCount(), 3u);

    // A refused foreign document installs nothing, so it counts nothing.
    auto other = original;
    EXPECT_THROW(history.assign(other, original), std::logic_error);
    EXPECT_THROW(history.replace(other, original), std::logic_error);
    EXPECT_THROW(history.update(other, original), std::logic_error);
    EXPECT_FALSE(history.apply(other, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}));
    EXPECT_EQ(history.assignmentCount(), 3u);
}

/// The objects that differ between two documents, found without the history: those live in only one of them and those
/// live in both with another value.
std::map<ObjectId, ObjectChange> realChanges(const TrackerDocument& before, const TrackerDocument& after)
{
    const auto live = [](const TrackerDocument& document)
    {
        std::map<ObjectId, const ObjectSlot*> objects;
        for (const auto& object : document.objects())
        {
            if (object.state == ObjectState::Live)
            {
                objects.emplace(object.id, &object);
            }
        }
        return objects;
    };
    const auto first = live(before);
    const auto second = live(after);
    std::map<ObjectId, ObjectChange> changes;
    for (const auto& [id, object] : first)
    {
        const auto found = second.find(id);
        if (found == second.end())
        {
            changes.emplace(id, ObjectChange::Removed);
        }
        else if (*object->value != *found->second->value)
        {
            changes.emplace(id, ObjectChange::Edited);
        }
    }
    for (const auto& [id, object] : second)
    {
        if (!first.contains(id))
        {
            changes.emplace(id, ObjectChange::Restored);
        }
    }
    return changes;
}

std::map<ObjectId, ObjectChange> asMap(const std::vector<AffectedObject>& affected)
{
    std::map<ObjectId, ObjectChange> result;
    for (const auto& [object, change] : affected)
    {
        EXPECT_TRUE(result.emplace(object, change).second) << "listed twice: " << object.value;
    }
    return result;
}

TEST(DocumentHistory, AffectedObjectsAreWhatUndoAndRedoReallyChange)
{
    auto document = import(experiment(false));
    DocumentHistory history;
    EXPECT_TRUE(history.affectedObjects(HistoryStep::Undo).empty());
    EXPECT_TRUE(history.affectedObjects(HistoryStep::Redo).empty());

    const auto panelId = document.singleton(Role::Panel)->id;
    const auto tape = named(document, cls("TapeMeasure")).id;
    const std::vector<std::function<Command()>> edits{
        [] { return SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}; },
        [] { return SetField{.object = B, .field = "name", .before = std::string("B"), .after = std::string("Ball")}; },
        // A mark and its key frame: two commands on one object.
        [&] { return motrack::model::setMark(document, A, 5, Mark{.x = 5, .y = 6}).value(); },
        // A created track, then its removal; a bound typed track; a preserved track; a singleton.
        [&] { return required(motrack::model::createTrack(document, Family::Vector, "w")); },
        [&] { return Remove{.object = ObjectId{document.nextObjectId() - 1}}; },
        [] { return Remove{.object = V}; },
        [&] { return Remove{.object = tape}; },
        [&] { return required(motrack::model::createSingleton(document, Role::Coordinates, motrack::model::CoordinatesState{})); },
        // Batches within batches: an object inserted and edited, one edited and removed, one edited at two depths.
        [&]
        {
            const auto created = required(motrack::model::createTrack(document, Family::PointMass, "C"));
            const SetField unit{.object = panelId, .field = "mass_unit", .before = std::string("g"), .after = std::string("kg")};
            const SetField createdMass{.object = created.object.id, .field = "mass", .before = 1.0, .after = 8.0};
            return Batch{
                .commands = {Batch{.commands = {unit, Batch{.commands = {created, createdMass}}}},
                             SetField{.object = B, .field = "name", .before = std::string("Ball"), .after = std::string("Cart")},
                             Batch{.commands = {Batch{.commands = {SetField{.object = A, .field = "mass", .before = 3.0, .after = 4.0}}},
                                                Remove{.object = B}}},
                             SetField{.object = A, .field = "name", .before = std::string("A"), .after = std::string("Z")}}};
        },
    };
    for (std::size_t index = 0; index < edits.size(); ++index)
    {
        ASSERT_TRUE(history.apply(document, edits[index]())) << index;
        EXPECT_TRUE(history.affectedObjects(HistoryStep::Redo).empty()) << index;
    }

    // Down to the opened document, back up and down again: each step lists exactly what differs between the documents
    // around it.
    std::size_t crossed = 0;
    for (const auto step : {HistoryStep::Undo, HistoryStep::Redo, HistoryStep::Undo})
    {
        while (step == HistoryStep::Undo ? history.canUndo() : history.canRedo())
        {
            SCOPED_TRACE(crossed);
            const auto before = document;
            const auto affected = history.affectedObjects(step);
            ASSERT_TRUE(step == HistoryStep::Undo ? history.undo(document) : history.redo(document));
            EXPECT_FALSE(affected.empty());
            EXPECT_EQ(asMap(affected), realChanges(before, document));
            ++crossed;
        }
        EXPECT_TRUE(history.affectedObjects(step).empty());
    }
    EXPECT_EQ(crossed, 3 * edits.size());
}

TEST(DocumentHistory, StepCommandIsWhatTheNextUndoOrRedoApplies)
{
    auto document = import(experiment(false));
    DocumentHistory history;
    EXPECT_EQ(history.stepCommand(HistoryStep::Undo), nullptr);
    EXPECT_EQ(history.stepCommand(HistoryStep::Redo), nullptr);

    const SetField mass{.object = A, .field = "mass", .before = 2.0, .after = 3.0};
    ASSERT_TRUE(history.apply(document, mass));
    const auto* undo = history.stepCommand(HistoryStep::Undo);
    ASSERT_NE(undo, nullptr);
    const Command undone = SetField{.object = A, .field = "mass", .before = 3.0, .after = 2.0};
    EXPECT_EQ(*undo, undone);
    EXPECT_EQ(history.stepCommand(HistoryStep::Redo), nullptr);

    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(history.stepCommand(HistoryStep::Undo), nullptr);
    const auto* redo = history.stepCommand(HistoryStep::Redo);
    ASSERT_NE(redo, nullptr);
    const Command redone = mass;
    EXPECT_EQ(*redo, redone);

    // A step that changes nothing has no command to name.
    ASSERT_TRUE(history.redo(document));
    ASSERT_TRUE(history.recordUnchanged(document));
    EXPECT_EQ(history.stepCommand(HistoryStep::Undo), nullptr);
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(history.stepCommand(HistoryStep::Redo), nullptr);
    EXPECT_NE(history.stepCommand(HistoryStep::Undo), nullptr);
}

TEST(DocumentHistory, AffectedObjectsListEachObjectOnceInTheOrderTheStepReachesIt)
{
    auto document = import(experiment(false));
    DocumentHistory history;
    const auto created = required(motrack::model::createTrack(document, Family::PointMass, "C"));
    const auto id = created.object.id;
    const SetField createdMass{.object = id, .field = "mass", .before = 1.0, .after = 8.0};
    ASSERT_TRUE(history.apply(document,
                              Batch{.commands = {SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0},
                                                 Batch{.commands = {created, createdMass}},
                                                 Remove{.object = B},
                                                 SetField{.object = A, .field = "mass", .before = 3.0, .after = 4.0}}}));
    // Undo applies the inverses in reverse order.
    EXPECT_EQ(history.affectedObjects(HistoryStep::Undo),
              (std::vector<AffectedObject>{{.object = A, .change = ObjectChange::Edited},
                                           {.object = B, .change = ObjectChange::Restored},
                                           {.object = id, .change = ObjectChange::Removed}}));
    ASSERT_TRUE(history.undo(document));
    EXPECT_TRUE(history.affectedObjects(HistoryStep::Undo).empty());
    EXPECT_EQ(history.affectedObjects(HistoryStep::Redo),
              (std::vector<AffectedObject>{{.object = A, .change = ObjectChange::Edited},
                                           {.object = id, .change = ObjectChange::Restored},
                                           {.object = B, .change = ObjectChange::Removed}}));

    // Asking changes nothing.
    const auto before = snapshot(document, history);
    static_cast<void>(history.affectedObjects(HistoryStep::Redo));
    EXPECT_EQ(snapshot(document, history), before);

    // An object that one batch creates and removes is addressed in both directions and live after neither.
    const auto passing = required(motrack::model::createTrack(document, Family::Vector, "passing"));
    ASSERT_TRUE(history.apply(document, Batch{.commands = {passing, Remove{.object = passing.object.id}}}));
    const std::vector<AffectedObject> removed{{.object = passing.object.id, .change = ObjectChange::Removed}};
    EXPECT_EQ(history.affectedObjects(HistoryStep::Undo), removed);
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(history.affectedObjects(HistoryStep::Redo), removed);
    EXPECT_EQ(document.object(passing.object.id), nullptr);

    // A step that changes nothing addresses nothing, and neither does a history that was cleared.
    ASSERT_TRUE(history.recordUnchanged(document));
    EXPECT_TRUE(history.canUndo());
    EXPECT_TRUE(history.affectedObjects(HistoryStep::Undo).empty());
    ASSERT_TRUE(history.undo(document));
    EXPECT_TRUE(history.canRedo());
    EXPECT_TRUE(history.affectedObjects(HistoryStep::Redo).empty());
    ASSERT_TRUE(history.apply(document, SetField{.object = A, .field = "mass", .before = 2.0, .after = 3.0}));
    history.clear();
    EXPECT_TRUE(history.affectedObjects(HistoryStep::Undo).empty());
}

TEST(DocumentHistory, AnUnboundRestorationTakesTheEndOfAListThatShrank)
{
    // A native document with an unsupported track's placeholder.
    auto parts = TrackerDocument().parts();
    parts.objects.push_back({.id = {},
                             .role = Role::Track,
                             .className = cls("ParticleDataTrack"),
                             .value = std::make_shared<const motrack::model::TypedValue>(motrack::model::UnknownState{})});
    auto document = *TrackerDocument::assemble(parts);
    DocumentHistory history;
    const auto created = required(motrack::model::createTrack(document, Family::PointMass, "created"));
    ASSERT_TRUE(history.apply(document, created));
    ASSERT_TRUE(history.apply(document, Remove{.object = created.object.id}));
    // Outside history, the placeholder leaves the document: the index the removal recorded is now past the end.
    parts = document.parts();
    std::erase_if(parts.objects, [](const ObjectSlot& object) { return object.family() == Family::Unknown; });
    history.update(document, *TrackerDocument::assemble(parts));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(document.objects().back().id, created.object.id);
    EXPECT_EQ(motrack::legacyProject(document).pointMasses.front().name, "created");
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

TEST(Commands, NewValuesSaveOnlyWhatTheirFieldsAccept)
{
    auto document = import(experiment());
    DocumentHistory history;
    // A key list may return to the baseline's own unsaved reading, never to another unreadable value.
    ASSERT_TRUE(history.apply(
        document,
        SetField{.object = B, .field = "keyFrames", .before = motrack::osp::DecodeError::Missing, .after = std::vector<std::int32_t>{2}}));
    EXPECT_EQ(refusal(document,
                      history,
                      SetField{.object = B,
                               .field = "keyFrames",
                               .before = std::vector<std::int32_t>{2},
                               .after = motrack::osp::DecodeError::Malformed}),
              CommandErrorCode::InvalidValue);
    ASSERT_TRUE(history.apply(
        document,
        SetField{.object = B, .field = "keyFrames", .before = std::vector<std::int32_t>{2}, .after = motrack::osp::DecodeError::Missing}));
    EXPECT_EQ(refusal(document,
                      history,
                      SetField{.object = A,
                               .field = "keyFrames",
                               .before = std::vector<std::int32_t>{0, 1},
                               .after = motrack::osp::DecodeError::Missing}),
              CommandErrorCode::InvalidValue);
    // A new singleton saves no value for a field no command edits, except a coordinate system's flags.
    auto parts = TrackerDocument().parts();
    std::erase_if(parts.objects, [](const ObjectSlot& object) { return object.role != Role::Panel; });
    auto bare = *TrackerDocument::assemble(parts);
    DocumentHistory other;
    EXPECT_EQ(refusal(bare, other, required(motrack::model::createSingleton(bare, Role::Clip, motrack::model::ClipState{.frameShift = 3}))),
              CommandErrorCode::InvalidValue);
    EXPECT_EQ(refusal(bare,
                      other,
                      required(motrack::model::createSingleton(bare, Role::ClipControl, motrack::model::ClipControlState{.rate = 2.0}))),
              CommandErrorCode::InvalidValue);
    ASSERT_TRUE(other.apply(bare,
                            required(motrack::model::createSingleton(
                                bare, Role::Coordinates, motrack::model::CoordinatesState{.fixedOrigin = true, .locked = false}))));
    ASSERT_TRUE(other.apply(bare, required(motrack::model::createSingleton(bare, Role::Clip, motrack::model::ClipState{.stepCount = 5}))));

    // Only a key list may take the baseline's unsaved reading: no other field becomes unsaved through a new command, even
    // on an object without saved key frames.
    const auto missing = motrack::osp::DecodeError::Missing;
    const auto panel = document.singleton(Role::Panel)->id;
    const auto clip = document.singleton(Role::Clip)->id;
    const auto created = required(motrack::model::createTrack(document, Family::PointMass, "C"));
    ASSERT_TRUE(history.apply(document, created));
    for (const auto& command :
         {Command{SetField{.object = B, .field = "mass", .before = missing, .after = 2.0}},
          Command{SetField{.object = panel, .field = "mass_unit", .before = std::string("g"), .after = missing}},
          Command{SetField{.object = panel, .field = "time_unit", .before = missing, .after = std::string("ms")}},
          Command{SetField{.object = clip, .field = "stepcount", .before = 10, .after = missing}},
          Command{SetField{.object = created.object.id, .field = "mass", .before = 1.0, .after = missing}},
          Command{SetField{.object = created.object.id, .field = "name", .before = std::string("C"), .after = missing}}})
    {
        if (const auto* set = std::get_if<SetField>(&command); set->after == CommandValue(missing))
        {
            SCOPED_TRACE(set->field);
            EXPECT_EQ(refusal(document, history, command), CommandErrorCode::InvalidValue);
        }
        else
        {
            // A field the file does not save can be set; the refusals above are of the reverse.
            EXPECT_TRUE(history.apply(document, command));
        }
    }
    EXPECT_EQ(refusal(document, history, SetField{.object = B, .field = "mass", .before = 2.0, .after = missing}),
              CommandErrorCode::InvalidValue);
    EXPECT_EQ(refusal(document, history, SetField{.object = panel, .field = "time_unit", .before = std::string("ms"), .after = missing}),
              CommandErrorCode::InvalidValue);
}

TEST(DocumentHistory, RestorationsSurviveAGraphRebuiltByAnUpdate)
{
    auto document = import(experiment(false));
    DocumentHistory history;
    const auto created = required(motrack::model::createTrack(document, Family::Vector, "w"));
    ASSERT_TRUE(history.apply(document, created));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.apply(document, Remove{.object = B}));
    // An update with a graph derived from the document again, which no longer lists the created identity.
    history.update(document, *TrackerDocument::assemble(document.parts()));
    EXPECT_FALSE(document.graph().wasRemoved(created.object.id));
    ASSERT_TRUE(history.undo(document));
    EXPECT_TRUE(document.graph().contains(B));
    // The entry before is the undone creation's redo, which the new branch discarded.
    EXPECT_FALSE(history.canUndo());

    DocumentHistory second;
    ASSERT_TRUE(second.apply(document, required(motrack::model::createTrack(document, Family::Vector, "x"))));
    const ObjectId id{motrack::legacyProject(document).vectors.back().id};
    ASSERT_TRUE(second.undo(document));
    second.update(document, *TrackerDocument::assemble(document.parts()));
    ASSERT_TRUE(second.redo(document));
    EXPECT_TRUE(document.graph().contains(id));
    EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
}

/// Exit criterion of B2.2: deleting and restoring members, attachment targets and boosters (and their owners) in the
/// corpus keeps every reference bound or explicitly dangling, and undo restores each one exactly.
TEST(Commands, DeletingAndRestoringReferencedObjectsInTheCorpusKeepsTheirReferences)
{
    std::set<DependencyKind> kinds;
    std::size_t targets = 0;
    std::size_t owners = 0;
    for (const auto& corpus : motrack::test::corpusDocuments())
    {
        std::optional<TrackerDocument> imported;
        try
        {
            imported = motrack::importTypedTracker(corpus.bytes);
        }
        catch (const motrack::ProjectError&)
        {
            continue; // B1 refuses the file; the typed document refuses it too (legacy view parity).
        }
        for (const auto& object : imported->objects())
        {
            const auto& graph = imported->graph();
            const auto references = graph.referencesTo(object.id);
            bool owns = false;
            for (const auto facet : {Facet::Definition, Facet::Geometry, Facet::Data})
            {
                owns = owns || !graph.dependencies({.object = object.id, .facet = facet}).empty();
            }
            if (object.role != Role::Track || (references.empty() && !owns))
            {
                continue;
            }
            SCOPED_TRACE(corpus.label + " #" + std::to_string(object.id.value));
            auto document = *imported;
            DocumentHistory history;
            const auto dump = motrack::test::documentDumpText(document);
            const auto rendered = motrack::test::renderedReferences(document);
            ASSERT_TRUE(history.apply(document, Remove{.object = object.id}));
            for (const auto& key : references)
            {
                const auto* dependency = document.graph().dependency(key);
                ASSERT_NE(dependency, nullptr);
                EXPECT_EQ(dependency->target, object.id);
                kinds.insert(key.kind);
            }
            EXPECT_FALSE(document.graph().contains(object.id));
            EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
            const auto removed = motrack::test::documentDumpText(document);
            ASSERT_TRUE(history.undo(document));
            EXPECT_EQ(motrack::test::documentDumpText(document), dump);
            EXPECT_EQ(motrack::test::renderedReferences(document), rendered);
            ASSERT_TRUE(history.redo(document));
            EXPECT_EQ(motrack::test::documentDumpText(document), removed);
            ASSERT_TRUE(history.undo(document));
            EXPECT_TRUE(motrack::test::graphMatchesRebuild(document));
            targets += references.empty() ? 0 : 1;
            owners += owns ? 1 : 0;
        }
    }
    EXPECT_TRUE(kinds.contains(DependencyKind::MemberOf));
    EXPECT_TRUE(kinds.contains(DependencyKind::AttachedTo));
    EXPECT_TRUE(kinds.contains(DependencyKind::BoosterOf));
    EXPECT_GE(targets, 5u);
    EXPECT_GE(owners, 5u);
}

/// B1's key rule, computed from the whole track as an independent expectation: for a bound point mass the baseline's
/// keys without its removed marks and with every mark that differs from the baseline's, restored to the baseline's own
/// reading when the frames are the baseline's; for a created one every mark, unsaved without marks.
motrack::model::Read<std::vector<std::int32_t>> ruleKeys(const TrackerDocument& document, ObjectId id)
{
    const auto& marks = stateOf<motrack::model::PointMassState>(document, id).marks;
    std::set<std::int32_t> keys;
    const auto baseline = motrack::model::baselinePointMass(document, id);
    std::vector<std::int32_t> baselineKeys;
    if (baseline)
    {
        baselineKeys = motrack::model::loadedKeyFrames(*baseline);
        keys.insert(baselineKeys.begin(), baselineKeys.end());
        baseline->marks.forEach(
            [&](std::int32_t frame, const FrameElement<Mark>& /*mark*/)
            {
                if (marks.find(frame) == nullptr)
                {
                    keys.erase(frame);
                }
            });
    }
    marks.forEach(
        [&](std::int32_t frame, const FrameElement<Mark>& mark)
        {
            const auto* original = baseline ? baseline->marks.find(frame) : nullptr;
            if (original == nullptr || original->value != mark.value)
            {
                keys.insert(frame);
            }
        });
    if (baseline && std::ranges::equal(keys, baselineKeys))
    {
        return baseline->keyFrames;
    }
    if (!baseline && keys.empty())
    {
        return motrack::model::missing<std::vector<std::int32_t>>();
    }
    return std::vector<std::int32_t>(keys.begin(), keys.end());
}

/// Point masses with every shape of saved key frames: a list, none, an empty list (Tracker then keys every mark), a
/// single mark under an empty list, and a list out of order that names a frame without a mark.
std::string keyedExperiment()
{
    const auto keys = [](std::string_view list)
    {
        return "<property name='keyFrames' type='array' class='[I'><property name='array' type='string'>" + std::string(list) +
               "</property></property>";
    };
    const std::string empty = "<property name='keyFrames' type='array' class='[I'/>";
    const auto three = marks(mark(0, "1.0", "2.0") + mark(1, "3.0", "4.0") + mark(3, "5.0", "6.0"));
    return panel("<property name='tracks' type='collection' class='java.util.ArrayList'>" +
                 track("PointMass", "listed", three + keys("{0,1}")) + track("PointMass", "unsaved", three) +
                 track("PointMass", "empty", three + empty) + track("PointMass", "single", marks(mark(2, "1.0", "2.0")) + empty) +
                 track("PointMass", "bare", empty) + track("PointMass", "unordered", three + keys("{5,0}")) + "</property>");
}

TEST(Commands, AMarksKeyFrameFollowsB1sRuleForEverySavedShapeThroughEditsUndoAndRedo)
{
    const auto original = import(keyedExperiment());
    auto document = original;
    // The creation has its own history, so that the walk below never undoes it.
    DocumentHistory setup;
    auto created = required(motrack::model::createTrack(document, Family::PointMass, "created"));
    ASSERT_TRUE(setup.apply(document, created));
    DocumentHistory history;
    std::vector<ObjectId> masses;
    for (const auto& object : document.objects())
    {
        if (object.family() == Family::PointMass)
        {
            masses.push_back(object.id);
        }
    }
    ASSERT_EQ(masses.size(), 7u);
    for (const auto id : masses)
    {
        ASSERT_EQ(stateOf<motrack::model::PointMassState>(document, id).keyFrames, ruleKeys(document, id));
    }
    // A fixed pseudo-random walk (a linear congruential generator, the same on every platform).
    std::uint32_t seed = 20261128;
    const auto pick = [&seed](std::uint32_t bound)
    {
        seed = seed * 1664525U + 1013904223U;
        return (seed >> 8U) % bound;
    };
    std::size_t applied = 0;
    std::size_t keyed = 0;
    for (int step = 0; step < 6000; ++step)
    {
        const auto choice = pick(12);
        if (choice == 0 && history.canUndo())
        {
            ASSERT_TRUE(history.undo(document)) << step;
        }
        else if (choice == 1 && history.canRedo())
        {
            ASSERT_TRUE(history.redo(document)) << step;
        }
        else
        {
            const auto id = masses[pick(static_cast<std::uint32_t>(masses.size()))];
            const auto frame = static_cast<std::int32_t>(pick(7));
            std::optional<Mark> value;
            const auto baseline = motrack::model::baselinePointMass(document, id);
            const auto* saved = baseline ? baseline->marks.find(frame) : nullptr;
            if (const auto kind = pick(4); kind == 0 && saved != nullptr)
            {
                value = saved->value; // Back to the baseline's own mark.
            }
            else if (kind != 1)
            {
                value = Mark{.x = static_cast<double>(pick(5)), .y = 1.0};
            }
            const auto command = motrack::model::setMark(document, id, frame, value);
            ASSERT_TRUE(command) << step;
            // One mark, and at most one key frame: never a list.
            EXPECT_LE(motrack::model::storedValues(*command), 4u);
            if (const auto* batch = std::get_if<Batch>(&*command))
            {
                ASSERT_EQ(batch->commands.size(), 2u);
                const auto& key = std::get<SetField>(batch->commands[1]);
                EXPECT_EQ(key.field, "keyFrames");
                EXPECT_EQ(key.frame, std::optional(frame));
                EXPECT_TRUE(std::holds_alternative<bool>(key.before) && std::holds_alternative<bool>(key.after));
                ++keyed;
            }
            const auto result = history.apply(document, *command);
            if (!result)
            {
                EXPECT_EQ(result.error().code, CommandErrorCode::NoChange) << result.error().message; // The same mark again.
                continue;
            }
            ++applied;
        }
        for (const auto id : masses)
        {
            ASSERT_EQ(stateOf<motrack::model::PointMassState>(document, id).keyFrames, ruleKeys(document, id)) << "step " << step;
        }
    }
    EXPECT_GT(applied, 3000u);
    EXPECT_GT(keyed, 500u);
    while (history.canUndo())
    {
        ASSERT_TRUE(history.undo(document));
    }
    ASSERT_TRUE(setup.undo(document));
    // Everything undone, the creation included: the imported document, except the allocators, which never rewind.
    auto expected = original.parts();
    expected.nextObjectId = document.nextObjectId();
    expected.countdownLowWater = document.countdownLowWater();
    EXPECT_EQ(motrack::test::documentDumpText(document), motrack::test::documentDumpText(*TrackerDocument::assemble(expected)));
}

TEST(Commands, WhatAHistoryKeepsForAMarkDoesNotGrowWithTheTrack)
{
    // A tracking run: marks at new frames, on a created point mass and on bound ones with listed and with unsaved
    // keys. Each new mark is a key frame; its undo entry holds that one frame, not the track's key list.
    auto document = import(keyedExperiment());
    DocumentHistory history;
    auto created = required(motrack::model::createTrack(document, Family::PointMass, "created"));
    ASSERT_TRUE(history.apply(document, created));
    const auto listed = named(document, cls("PointMass")).id;
    constexpr int RUN = 1500;
    std::size_t entries = 1;
    for (const auto id : {created.object.id, listed, ObjectId{listed.value + 1}})
    {
        const auto before = history.storedValues();
        for (int frame = 10; frame < 10 + RUN; ++frame)
        {
            const auto command = motrack::model::setMark(document, id, frame, Mark{.x = 1.0 + frame, .y = 2.0});
            ASSERT_TRUE(command);
            ASSERT_TRUE(std::holds_alternative<Batch>(*command));
            ASSERT_EQ(motrack::model::storedValues(*command), 4u) << "frame " << frame;
            ASSERT_TRUE(history.apply(document, *command));
            ++entries;
        }
        // The entries hold the inverses: still four values each, whatever the track's length.
        EXPECT_EQ(history.storedValues() - before, 4u * RUN);
        const auto& keys = stateOf<motrack::model::PointMassState>(document, id).keyFrames;
        ASSERT_TRUE(keys.has_value());
        EXPECT_GE(keys->size(), static_cast<std::size_t>(RUN));
        EXPECT_EQ(keys, ruleKeys(document, id));
    }
    EXPECT_EQ(history.storedValues(), 1u + 4u * (entries - 1));
    // The whole-list form still exists and is what counts as large.
    EXPECT_GT(motrack::model::storedValues(SetField{.object = listed,
                                                    .field = "keyFrames",
                                                    .before = std::vector<std::int32_t>{0, 1},
                                                    .after = std::vector<std::int32_t>{0, 1, 2, 3, 4, 5}}),
              4u);
}

TEST(Commands, AKeyFrameCommandChecksItsFrameAndRestoresAnyListItReplaces)
{
    auto document = import(experiment());
    DocumentHistory history;
    const auto key = [](std::int32_t frame, bool before, bool after)
    {
        return SetField{.object = A, .field = "keyFrames", .frame = frame, .before = before, .after = after};
    };
    // A saves the keys {0, 1}. A stale expectation, a command that changes nothing, a value that is not a boolean and
    // a negative frame are refused.
    EXPECT_EQ(refusal(document, history, key(0, false, true)), CommandErrorCode::StaleValue);
    EXPECT_EQ(refusal(document, history, key(4, true, false)), CommandErrorCode::StaleValue);
    EXPECT_EQ(refusal(document, history, key(4, false, false)), CommandErrorCode::NoChange);
    EXPECT_EQ(refusal(document, history, key(-1, false, true)), CommandErrorCode::InvalidElement);
    EXPECT_EQ(refusal(document,
                      history,
                      SetField{.object = A, .field = "keyFrames", .frame = 4, .before = false, .after = std::vector<std::int32_t>{4}}),
              CommandErrorCode::InvalidValue);
    // Only a point mass's key frames take an element key among the scalar fields.
    EXPECT_EQ(refusal(document, history, SetField{.object = A, .field = "mass", .frame = 0, .before = 2.0, .after = 3.0}),
              CommandErrorCode::InvalidElement);
    const auto keys = [&]
    {
        return stateOf<motrack::model::PointMassState>(document, A).keyFrames;
    };
    const auto baseline = keys();
    ASSERT_TRUE(history.apply(document, key(4, false, true)));
    EXPECT_EQ(keys(), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{0, 1, 4}));
    ASSERT_TRUE(history.apply(document, key(0, true, false)));
    EXPECT_EQ(keys(), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{1, 4}));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(keys(), baseline);
    ASSERT_TRUE(history.redo(document));
    EXPECT_EQ(keys(), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{0, 1, 4}));
    // The command has a JSON form like every other.
    EXPECT_EQ(motrack::test::decodeCommand(motrack::test::encodeCommand(key(4, false, true))), Command(key(4, false, true)));

    // B saves no keys and has no marks. A whole-list command can give it an explicit empty list, which is not the form
    // a key frame command leaves for no key frames (the unsaved reading). Undoing a key frame added to such a list
    // restores that exact list, as a whole.
    const auto keysOf = [&](ObjectId id)
    {
        return stateOf<motrack::model::PointMassState>(document, id).keyFrames;
    };
    const motrack::model::Read<std::vector<std::int32_t>> explicitEmpty = std::vector<std::int32_t>{};
    ASSERT_TRUE(history.apply(
        document,
        SetField{.object = B, .field = "keyFrames", .before = motrack::osp::DecodeError::Missing, .after = std::vector<std::int32_t>{}}));
    ASSERT_EQ(keysOf(B), explicitEmpty);
    ASSERT_TRUE(history.apply(document, SetField{.object = B, .field = "keyFrames", .frame = 3, .before = false, .after = true}));
    EXPECT_EQ(keysOf(B), motrack::model::Read<std::vector<std::int32_t>>(std::vector<std::int32_t>{3}));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(keysOf(B), explicitEmpty);
    ASSERT_TRUE(history.redo(document));
    ASSERT_TRUE(history.undo(document));
    ASSERT_TRUE(history.undo(document));
    EXPECT_EQ(keysOf(B), motrack::model::missing<std::vector<std::int32_t>>());
}

} // namespace
