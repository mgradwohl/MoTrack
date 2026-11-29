#include "model/track_rows.hpp"

#include "../corpus_documents.hpp"
#include "../osp_layout.hpp"
#include "model/commands.hpp"
#include "model/families.hpp"
#include "model/object_id.hpp"
#include "model/tracker_document.hpp"
#include "osp/source.hpp"
#include "tracker_compose.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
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

using motrack::model::ApplyMode;
using motrack::model::Command;
using motrack::model::Family;
using motrack::model::ObjectId;
using motrack::model::ObjectState;
using motrack::model::Remove;
using motrack::model::Role;
using motrack::model::SetField;
using motrack::model::TrackerDocument;
using motrack::model::TrackRow;
using motrack::model::TrackRowGroup;
using motrack::model::TrackRowKind;
using motrack::model::trackRows;

constexpr std::string_view TRACKER = "org.opensourcephysics.cabrillo.tracker.";

std::string cls(std::string_view name)
{
    return std::string(TRACKER) + std::string(name);
}

std::string text(std::string_view name, std::string_view value)
{
    return "<property name='" + std::string(name) + "' type='string'><![CDATA[" + std::string(value) + "]]></property>";
}

/// An element of `tracks` of a Tracker class, with a saved name unless `name` is absent.
std::string track(std::string_view type, std::optional<std::string_view> name, std::string_view fields = {})
{
    return "<property name='item'><object class='" + cls(type) + "'>" + (name ? text("name", *name) : std::string()) + std::string(fields) +
           "</object></property>";
}

std::string strings(std::string_view name, std::string_view cells)
{
    return "<property name='" + std::string(name) + "' type='array' class='[Ljava.lang.String;'>" + std::string(cells) + "</property>";
}

TrackerDocument import(const std::string& tracks)
{
    const auto xml = motrack::test::ospLayout("<object class='" + cls("TrackerPanel") +
                                              "'><property name='tracks' type='collection' class='java.util.ArrayList'>" + tracks +
                                              "</property></object>");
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

/// Tracks in a file order that mixes user tracks, tools and a perspective track: axes first, as Tracker saves them, a
/// point mass, a tape attached to it, a vector, a center of mass with the point mass as a member, measuring tools, the
/// perspective track before the calibration tools, a model boosted by the point mass and a track without a name.
TrackerDocument mixed()
{
    return import(track("CoordAxes", "axes") + track("PointMass", "A") +
                  track("TapeMeasure", "tape", strings("attachments", text("[0]", "A"))) + track("Vector", "v") +
                  track("CenterOfMass",
                        "cm",
                        "<property name='masses' type='collection' class='java.util.ArrayList'>" + text("item", "A") +
                            text("item", "gone") + "</property>") +
                  track("Protractor", "angle") + track("CircleFitter", "circle") + track("PerspectiveTrack", "perspective") +
                  track("Calibration", "points") + track("OffsetOrigin", "offset") +
                  track("DynamicParticle", "model", text("booster", "A")) + track("LineProfile", std::nullopt) + track("PointMass", "B"));
}

std::vector<std::string> labels(const std::vector<TrackRow>& rows)
{
    std::vector<std::string> result;
    result.reserve(rows.size());
    for (const auto& row : rows)
    {
        result.push_back(row.label);
    }
    return result;
}

const TrackRow& rowOf(const std::vector<TrackRow>& rows, std::string_view label)
{
    const auto found = std::ranges::find(rows, label, &TrackRow::label);
    if (found == rows.end())
    {
        throw std::runtime_error("No row labelled " + std::string(label));
    }
    return *found;
}

ObjectId idOf(const TrackerDocument& document, std::string_view label)
{
    return rowOf(trackRows(document), label).id;
}

/// The command that creates a point mass or vector named `name`.
Command newTrack(const TrackerDocument& document, Family family, std::string name)
{
    auto created = motrack::model::createTrack(document, family, std::move(name));
    if (!created)
    {
        throw std::runtime_error("The document cannot create a track.");
    }
    return std::move(*created);
}

/// A document edited through commands, with the inverses that undo and redo them.
struct Session
{
    TrackerDocument document;
    std::vector<Command> undoStack{};
    std::vector<Command> redoStack{};

    void apply(const Command& command)
    {
        undoStack.push_back(commit(command, ApplyMode::New));
        redoStack.clear();
    }

    void undo()
    {
        redoStack.push_back(commit(undoStack.back(), ApplyMode::Undo));
        undoStack.pop_back();
    }

    void redo()
    {
        undoStack.push_back(commit(redoStack.back(), ApplyMode::Redo));
        redoStack.pop_back();
    }

  private:
    Command commit(const Command& command, ApplyMode mode)
    {
        auto prepared = motrack::model::prepare(document, command, {.mode = mode});
        if (!prepared)
        {
            throw std::runtime_error(prepared.error().message);
        }
        document = std::move(prepared->document);
        return std::move(prepared->inverse);
    }
};

TEST(TrackRows, ListsUserTracksThenToolsThenUnlistedTracksEachInFileOrder)
{
    const auto document = mixed();
    const auto rows = trackRows(document);
    EXPECT_EQ(
        labels(rows),
        (std::vector<std::string>{"A", "v", "cm", "model", "", "B", "axes", "tape", "angle", "circle", "points", "offset", "perspective"}));
    for (std::size_t index = 0; index < rows.size(); ++index)
    {
        // Six user tracks, six tools, and last the perspective track, which Tracker's Select menu never lists although
        // the file saves it before two of the tools.
        EXPECT_EQ(rows[index].group,
                  index < 6    ? TrackRowGroup::User
                  : index < 12 ? TrackRowGroup::Tool
                               : TrackRowGroup::Unlisted)
            << rows[index].label;
        EXPECT_FALSE(rows[index].danglingReference) << rows[index].label;
        EXPECT_EQ(document.object(rows[index].id)->className, rows[index].className);
    }

    const auto& mass = rowOf(rows, "A");
    EXPECT_EQ(mass.id, ObjectId{1});
    EXPECT_EQ(mass.family, Family::PointMass);
    EXPECT_EQ(mass.className, cls("PointMass"));
    EXPECT_EQ(mass.kind, TrackRowKind::Typed);
    const auto& vector = rowOf(rows, "v");
    EXPECT_EQ(vector.id, ObjectId{2});
    EXPECT_EQ(vector.family, Family::Vector);
    EXPECT_EQ(vector.kind, TrackRowKind::Typed);
    EXPECT_EQ(rowOf(rows, "B").id, ObjectId{3});

    // Every other class is preserved: an Unknown object with its exact class, and its label when the file saves one.
    for (const auto* label : {"cm", "model", "", "axes", "tape", "angle", "circle", "points", "offset", "perspective"})
    {
        const auto& row = rowOf(rows, label);
        EXPECT_EQ(row.family, Family::Unknown) << label;
        EXPECT_EQ(row.kind, TrackRowKind::Preserved) << label;
    }
    EXPECT_EQ(rowOf(rows, "").className, cls("LineProfile"));
    EXPECT_EQ(rowOf(rows, "tape").className, cls("TapeMeasure"));
}

TEST(TrackRows, GroupsClassesAsTrackersUserTracksDo)
{
    for (const auto* tool : {"CoordAxes", "TapeMeasure", "Protractor", "CircleFitter", "Calibration", "OffsetOrigin"})
    {
        EXPECT_EQ(motrack::model::trackRowGroup(cls(tool)), TrackRowGroup::Tool) << tool;
    }
    EXPECT_EQ(motrack::model::trackRowGroup(cls("PerspectiveTrack")), TrackRowGroup::Unlisted);
    EXPECT_EQ(motrack::model::trackRowGroup("PerspectiveTrack"), TrackRowGroup::User);
    for (const auto* user : {"PointMass",
                             "Vector",
                             "CenterOfMass",
                             "VectorSum",
                             "LineProfile",
                             "RGBRegion",
                             "AnalyticParticle",
                             "DynamicParticle",
                             "DynamicParticlePolar",
                             "DynamicSystem",
                             "ParticleDataTrack",
                             "FutureTrack"})
    {
        EXPECT_EQ(motrack::model::trackRowGroup(cls(user)), TrackRowGroup::User) << user;
    }
    // The table holds exact classes of Tracker's package only.
    EXPECT_EQ(motrack::model::trackRowGroup("CoordAxes"), TrackRowGroup::User);
    EXPECT_EQ(motrack::model::trackRowGroup("org.example.CoordAxes"), TrackRowGroup::User);
    EXPECT_EQ(motrack::model::trackRowGroup(cls("CoordAxes$Inner")), TrackRowGroup::User);
    EXPECT_EQ(motrack::model::trackRowGroup(""), TrackRowGroup::User);
}

TEST(TrackRows, CreatedTracksFollowTheFileInExportOrder)
{
    Session session{.document = import(track("Vector", "v") + track("CoordAxes", "axes") + track("PointMass", "A"))};
    const auto& document = session.document;
    // Created alternately: a vector, a point mass, a vector, a point mass.
    for (const auto& [family, name] : std::vector<std::pair<Family, std::string>>{
             {Family::Vector, "w1"}, {Family::PointMass, "P1"}, {Family::Vector, "w2"}, {Family::PointMass, "P2"}})
    {
        session.apply(newTrack(document, family, name));
    }
    // The file's tracks, then created point masses, then created vectors, each in ascending identity; the tool last.
    const auto rows = trackRows(document);
    EXPECT_EQ(labels(rows), (std::vector<std::string>{"v", "A", "P1", "P2", "w1", "w2", "axes"}));
    EXPECT_EQ(rowOf(rows, "P1").id, ObjectId{4});
    EXPECT_EQ(rowOf(rows, "P1").kind, TrackRowKind::Typed);
    EXPECT_EQ(rowOf(rows, "w2").family, Family::Vector);

    // Undoing the creations removes their rows, and redoing brings them back at the same places.
    session.undo();
    session.undo();
    EXPECT_EQ(labels(trackRows(document)), (std::vector<std::string>{"v", "A", "P1", "w1", "axes"}));
    session.redo();
    session.redo();
    EXPECT_EQ(trackRows(document), rows);
}

TEST(TrackRows, FollowRenamesRemovalsAndRestorations)
{
    Session session{.document = mixed()};
    const auto& document = session.document;
    const auto before = trackRows(document);
    const auto mass = idOf(document, "A");

    session.apply(SetField{.object = mass, .field = "name", .before = std::string("A"), .after = std::string("Ball")});
    auto rows = trackRows(document);
    EXPECT_EQ(rows.front().label, "Ball");
    EXPECT_EQ(rows.front().id, mass);

    // A removed track is no row, typed or preserved, and the others keep their order.
    session.apply(Remove{.object = idOf(document, "v")});
    session.apply(Remove{.object = idOf(document, "angle")});
    rows = trackRows(document);
    EXPECT_EQ(labels(rows),
              (std::vector<std::string>{"Ball", "cm", "model", "", "B", "axes", "tape", "circle", "points", "offset", "perspective"}));

    // Undo restores each at its place.
    session.undo();
    session.undo();
    session.undo();
    EXPECT_EQ(trackRows(document), before);
}

TEST(TrackRows, MarkOwnersWhoseTargetWasDeleted)
{
    Session session{.document = mixed()};
    const auto& document = session.document;
    const auto dangling = [&]
    {
        std::set<std::string> owners;
        for (const auto& row : trackRows(document))
        {
            if (row.danglingReference)
            {
                owners.insert(row.label);
            }
        }
        return owners;
    };
    // The center of mass also saves a member name that never resolved ("gone"): that is not a deleted target.
    EXPECT_TRUE(dangling().empty());

    // Deleting the point mass leaves the tape's attachment, the center of mass's member and the model's booster
    // bound to an object that is gone.
    session.apply(Remove{.object = idOf(document, "A")});
    EXPECT_EQ(dangling(), (std::set<std::string>{"cm", "model", "tape"}));
    // Deleting an owner removes its row with its references.
    session.apply(Remove{.object = idOf(document, "tape")});
    EXPECT_EQ(dangling(), (std::set<std::string>{"cm", "model"}));
    session.undo();
    EXPECT_EQ(dangling(), (std::set<std::string>{"cm", "model", "tape"}));
    // Restoring the target binds every reference again.
    session.undo();
    EXPECT_TRUE(dangling().empty());
}

TEST(TrackRows, ADocumentWithoutABaselineListsWhatItCreates)
{
    Session session{};
    const auto& document = session.document;
    EXPECT_TRUE(trackRows(document).empty());
    session.apply(newTrack(document, Family::Vector, "w"));
    session.apply(newTrack(document, Family::PointMass, "P"));
    const auto rows = trackRows(document);
    EXPECT_EQ(labels(rows), (std::vector<std::string>{"P", "w"}));
    for (const auto& row : rows)
    {
        EXPECT_EQ(row.kind, TrackRowKind::Typed);
        EXPECT_EQ(row.group, TrackRowGroup::User);
        EXPECT_FALSE(row.danglingReference);
    }
}

TEST(TrackRows, AWithheldTrackIsToldApartFromAnUnsupportedOne)
{
    auto parts = TrackerDocument().parts();
    const auto add = [&](std::string_view type, motrack::model::UnknownState state)
    {
        parts.objects.push_back(
            {.role = Role::Track, .className = cls(type), .value = std::make_shared<const motrack::model::TypedValue>(std::move(state))});
    };
    add("LineProfile", {.label = "profile"});
    add("PointMass", {.label = "ball", .withheld = true});
    add("Vector", {.withheld = true}); // Its name was lost too.
    const auto document = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(document.has_value()) << document.error().message;
    const auto rows = trackRows(*document);
    ASSERT_EQ(rows.size(), 3u);
    for (const auto& row : rows)
    {
        EXPECT_EQ(row.kind, TrackRowKind::Preserved);
        EXPECT_EQ(row.family, Family::Unknown);
        EXPECT_EQ(row.withheld, row.className != cls("LineProfile")) << row.className;
    }
    EXPECT_EQ(labels(rows), (std::vector<std::string>{"profile", "ball", ""}));
}

TEST(TrackRows, UnboundPreservedTracksComeLastInDocumentOrder)
{
    // A document without a usable baseline keeps a class-only placeholder for each track it cannot present.
    auto parts = TrackerDocument().parts();
    const auto placeholder = [](std::string_view type)
    {
        return motrack::model::ObjectSlot{.role = Role::Track,
                                          .className = cls(type),
                                          .value = std::make_shared<const motrack::model::TypedValue>(motrack::model::UnknownState{})};
    };
    parts.objects.push_back(placeholder("LineProfile"));
    parts.objects.push_back(placeholder("Protractor"));
    parts.objects.push_back(placeholder("CenterOfMass"));
    auto assembled = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(assembled.has_value()) << assembled.error().message;
    Session session{.document = std::move(*assembled)};
    const auto& document = session.document;
    session.apply(newTrack(document, Family::Vector, "w"));
    session.apply(newTrack(document, Family::PointMass, "P"));

    const auto rows = trackRows(document);
    std::vector<std::string> classes;
    classes.reserve(rows.size());
    for (const auto& row : rows)
    {
        classes.push_back(row.className.substr(TRACKER.size()));
    }
    EXPECT_EQ(classes, (std::vector<std::string>{"PointMass", "Vector", "LineProfile", "CenterOfMass", "Protractor"}));
    EXPECT_EQ(rows[2].kind, TrackRowKind::Preserved);
    EXPECT_EQ(rows[2].label, "");
    EXPECT_EQ(rows[4].group, TrackRowGroup::Tool);
}

/// Where Tracker 6.3.5's Select menu puts a class, written here independently of the table under test: the classes
/// `getUserTracks` leaves out are listed after the separator, except the perspective track, which the menu skips.
TrackRowGroup menuGroup(std::string_view className)
{
    static const std::set<std::string, std::less<>> tools{
        cls("CoordAxes"), cls("TapeMeasure"), cls("Protractor"), cls("CircleFitter"), cls("Calibration"), cls("OffsetOrigin")};
    if (className == cls("PerspectiveTrack"))
    {
        return TrackRowGroup::Unlisted;
    }
    return tools.contains(className) ? TrackRowGroup::Tool : TrackRowGroup::User;
}

TEST(TrackRows, EveryCorpusDocumentListsItsLiveTracksGroupedInExportOrder)
{
    std::size_t documents = 0;
    std::map<TrackRowKind, std::size_t> kinds;
    std::map<TrackRowGroup, std::size_t> groups;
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
        SCOPED_TRACE(corpus.label);
        ++documents;
        const auto rows = trackRows(*document);

        // One row per live element of `tracks`, with the object's own identity, class, family and label.
        std::set<ObjectId> listed;
        for (const auto& row : rows)
        {
            const auto* object = document->object(row.id);
            ASSERT_NE(object, nullptr);
            EXPECT_TRUE(listed.insert(row.id).second);
            EXPECT_EQ(object->role, Role::Track);
            EXPECT_EQ(object->state, ObjectState::Live);
            EXPECT_EQ(row.className, object->className);
            EXPECT_EQ(row.family, object->family());
            EXPECT_EQ(row.label, motrack::model::graphLabel(*object).value_or(std::string()));
            EXPECT_EQ(row.kind,
                      row.family == Family::PointMass || row.family == Family::Vector ? TrackRowKind::Typed : TrackRowKind::Preserved);
            EXPECT_EQ(row.group, menuGroup(row.className));
            EXPECT_FALSE(row.danglingReference); // Nothing has been deleted.
            ++kinds[row.kind];
            ++groups[row.group];
        }
        EXPECT_EQ(std::ranges::count_if(document->objects(),
                                        [](const motrack::model::ObjectSlot& object)
                                        { return object.role == Role::Track && object.state == ObjectState::Live; }),
                  std::ssize(rows));

        // User tracks, then tools, then unlisted tracks; each group in the order standard export writes the tracks.
        std::vector<ObjectId> expected;
        const auto exported = motrack::exportOrder(*document);
        for (const auto group : {TrackRowGroup::User, TrackRowGroup::Tool, TrackRowGroup::Unlisted})
        {
            std::ranges::copy_if(
                exported, std::back_inserter(expected), [&](ObjectId id) { return menuGroup(document->object(id)->className) == group; });
        }
        std::vector<ObjectId> actual;
        std::ranges::transform(rows, std::back_inserter(actual), &TrackRow::id);
        EXPECT_EQ(actual, expected);
    }
    EXPECT_GE(documents, 20u);
    EXPECT_GE(kinds[TrackRowKind::Typed], 20u);
    EXPECT_GE(kinds[TrackRowKind::Preserved], 20u);
    EXPECT_GE(groups[TrackRowGroup::User], 20u);
    EXPECT_GE(groups[TrackRowGroup::Tool], 20u);
    // No committed fixture saves a perspective track (the five projects of tests/corpus/README.md are library files, not
    // fixtures), so the synthetic file above is what covers the unlisted group.
}

} // namespace
