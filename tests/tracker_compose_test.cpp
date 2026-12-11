// libarchive's Windows headers, which corpus_documents.hpp includes, would otherwise define min and max macros.
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "tracker_compose.hpp"

#include "compose_scenarios.hpp"
#include "corpus_documents.hpp"
#include "legacy_track_edits.hpp"
#include "legacy_view.hpp"
#include "model/commands.hpp"
#include "model/tracker_loaders.hpp"
#include "native_document.hpp"
#include "native_files.hpp"
#include "reduced_documents.hpp"
#include "track_edits.hpp"
#include "tracker_writer.hpp"
#include "workspace_document.hpp"
#include "workspace_storage.hpp"

#include <QFile>
#include <QString>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace
{

using motrack::LegacyProject;
using motrack::ProjectError;
using motrack::TrackerSource;
using motrack::detail::CompositionOutcome;
using motrack::detail::CompositionRefusal;

/// What the observer saw: every production composition of this test binary, compared with the descriptor composition.
struct Tally
{
    std::atomic<std::size_t> compared{0};
    std::atomic<std::size_t> exported{0};
    std::atomic<std::size_t> refused{0};
    std::mutex mutex;
    /// Refusals for which the two compositions give different reasons (the decision is the same).
    std::set<std::string> differentReasons;
};

Tally& tally()
{
    static Tally instance;
    return instance;
}

void record(const motrack::detail::CompositionComparison& comparison)
{
    auto& counts = tally();
    ++counts.compared;
    ++(std::holds_alternative<std::string>(comparison.legacy) ? counts.exported : counts.refused);
    if (!comparison.equivalent())
    {
        ADD_FAILURE() << "The descriptor composition differs from B1's: " << comparison.describe();
    }
    else if (!comparison.identical())
    {
        const std::scoped_lock lock(counts.mutex);
        counts.differentReasons.insert(comparison.describe());
    }
}

/// The required comparison on every writer test (B2.3's exit criterion, B2.4b's gate): each export is composed with the
/// descriptors, which production uses, and with B1's composition, and both must make the same decision, with the same
/// bytes where both export.
void compareWithDescriptors(const motrack::detail::CompositionComparison& comparison)
{
    record(comparison);
}

class CompositionComparison : public ::testing::Environment
{
  public:
    void SetUp() override
    {
        motrack::detail::setCompositionObserver(&compareWithDescriptors);
    }

    void TearDown() override
    {
        motrack::detail::setCompositionObserver(nullptr);
        auto& counts = tally();
        std::cout << "Comparison of the descriptor composition with B1's: " << counts.compared << " compositions, " << counts.exported
                  << " exported, " << counts.refused << " refused, " << counts.differentReasons.size() << " refusals with another reason\n";
        for (const auto& difference : counts.differentReasons)
        {
            std::cout << "  " << difference << '\n';
        }
    }
};

// GoogleTest owns registered environments.
[[maybe_unused]] const auto* const COMPARISON = ::testing::AddGlobalTestEnvironment(new CompositionComparison); // NOLINT

std::string readFixtureFile(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().toStdString() : std::string();
}

std::string readFixture(std::string_view name)
{
    return motrack::test::readCorpusFile(motrack::utf8Path(MOTRACK_FIXTURES) / std::string(name));
}

/// The outcome of B1's composition, without the observer.
CompositionOutcome legacyOutcome(const LegacyProject& project, const TrackerSource& source, const motrack::ExportMedia& media)
{
    return motrack::test::legacyComposition(project, source, media);
}

/// The descriptor composition of a typed document, or its refusal.
CompositionOutcome composed(const motrack::model::TrackerDocument& document, const motrack::ExportMedia& media = {})
{
    try
    {
        return motrack::composeTrackerExport(document, media);
    }
    catch (const ProjectError& error)
    {
        return CompositionRefusal{.message = error.what()};
    }
}

std::string refusal(const CompositionOutcome& outcome)
{
    const auto* refused = std::get_if<CompositionRefusal>(&outcome);
    return refused ? refused->message : std::string{};
}

TEST(TrackerCompose, EveryCorpusFileAndFixtureComposesAsB1ForEveryEdit)
{
    std::size_t documents = 0;
    std::size_t edited = 0;
    std::size_t exported = 0;
    std::size_t refused = 0;
    for (const auto& document : motrack::test::corpusDocuments())
    {
        SCOPED_TRACE(document.label);
        std::optional<motrack::ImportedTrackerProject> imported;
        try
        {
            imported = motrack::parseTrackerProject(document.bytes);
        }
        catch (const ProjectError&)
        {
            continue; // B1 refuses to import it; the legacy view parity test covers the refusal.
        }
        ++documents;
        for (const auto& [scenario, route, comparison] :
             motrack::test::compareScenarios(*imported, motrack::importTypedTracker(document.bytes)))
        {
            SCOPED_TRACE(scenario);
            record(comparison);
            ++edited;
            ++(std::holds_alternative<std::string>(comparison.legacy) ? exported : refused);
        }
    }
    // The comparison covers the corpus, not a vacuous subset: experiments, edits and both decisions.
    EXPECT_GT(documents, 50u) << documents;
    EXPECT_GT(edited, 500u) << edited;
    EXPECT_GT(exported, 200u) << exported;
    EXPECT_GT(refused, 200u) << refused;
    RecordProperty("documents", static_cast<int>(documents));
    RecordProperty("exported", static_cast<int>(exported));
    RecordProperty("refused", static_cast<int>(refused));
}

TEST(TrackerCompose, AnUneditedDocumentExportsItsBaselineBytes)
{
    const auto xml = readFixture("native/baseline.trk");
    EXPECT_EQ(composed(motrack::importTypedTracker(xml)), CompositionOutcome(xml));
    // A linked document exports through its media route; the media-free one refuses it, as B1 does.
    const auto linked = readFixture("point-mass.trk");
    const auto document = motrack::importTypedTracker(linked);
    EXPECT_EQ(refusal(composed(document)), "This Tracker export cannot preserve all edits or source associations.");
    const auto imported = motrack::parseTrackerProject(linked);
    EXPECT_EQ(legacyOutcome(imported.project, imported.source, {}), composed(document));
}

TEST(TrackerCompose, CreatedTracksUseTheirFamilysSaver)
{
    const auto xml = readFixture("native/baseline.trk");
    auto imported = motrack::parseTrackerProject(xml);
    motrack::test::LegacyTrackEdits edits;
    ASSERT_TRUE(edits.removeVector(imported.project, 0));
    ASSERT_TRUE(edits.createPointMass(imported.project, "created"));
    ASSERT_TRUE(edits.markPointMass(imported.project, 2, {.frame = 2, .x = 5.0, .y = 6.5}));
    ASSERT_TRUE(edits.createPointMass(imported.project, "empty"));
    const auto document = motrack::typedDocumentFromReduced(imported.project, imported.source);
    const auto output = composed(document);
    ASSERT_TRUE(std::holds_alternative<std::string>(output)) << refusal(output);
    const auto& text = std::get<std::string>(output);
    // PointMass's saver: mass, then TTrack's name and appearance, then framedata and keyFrames (O7); none without marks.
    // OSP's writer gives an object its property's indentation.
    EXPECT_NE(text.find("        <property name=\"item\" type=\"object\">\n"
                        "        <object class=\"org.opensourcephysics.cabrillo.tracker.PointMass\">\n"
                        "            <property name=\"mass\" type=\"double\">1.0</property>\n"
                        "            <property name=\"name\" type=\"string\">created</property>\n"
                        "            <property name=\"color\" type=\"object\">\n"
                        "            <object class=\"java.awt.Color\">\n"
                        "                <property name=\"red\" type=\"int\">255</property>\n"
                        "                <property name=\"green\" type=\"int\">0</property>\n"
                        "                <property name=\"blue\" type=\"int\">0</property>\n"
                        "                <property name=\"alpha\" type=\"int\">255</property>\n"
                        "            </object>\n"
                        "            </property>\n"
                        "            <property name=\"footprint\" type=\"string\">Footprint.Diamond</property>\n"
                        "            <property name=\"visible\" type=\"boolean\">true</property>\n"
                        "            <property name=\"trail\" type=\"boolean\">true</property>\n"
                        "            <property name=\"framedata\" type=\"array\" "
                        "class=\"[Lorg.opensourcephysics.cabrillo.tracker.PointMass$FrameData;\">\n"
                        "                <property name=\"[2]\" type=\"object\">\n"
                        "                <object class=\"org.opensourcephysics.cabrillo.tracker.PointMass$FrameData\">\n"
                        "                    <property name=\"x\" type=\"double\">5.0</property>\n"
                        "                    <property name=\"y\" type=\"double\">6.5</property>\n"
                        "                </object>\n"
                        "                </property>\n"
                        "            </property>\n"
                        "            <property name=\"keyFrames\" type=\"array\" class=\"[I\">\n"
                        "                <property name=\"array\" type=\"string\">{2}</property>\n"
                        "            </property>\n"
                        "        </object>\n"
                        "        </property>\n"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("<property name=\"name\" type=\"string\">empty</property>\n"
                        "            <property name=\"color\" type=\"object\">"),
              std::string::npos);
    EXPECT_EQ(text.find("vector v"), std::string::npos);
    // B1 composes the same bytes.
    EXPECT_EQ(legacyOutcome(imported.project, imported.source, {}), output);
}

TEST(TrackerCompose, TracksExportInB1sOrder)
{
    auto imported = motrack::parseTrackerProject(readFixture("native/baseline.trk"));
    motrack::test::LegacyTrackEdits edits;
    ASSERT_TRUE(edits.removeVector(imported.project, 0));
    ASSERT_TRUE(edits.createPointMass(imported.project, "first created"));
    ASSERT_TRUE(edits.createPointMass(imported.project, "second created"));
    const auto document = motrack::typedDocumentFromReduced(imported.project, imported.source);
    // Bound objects in baseline order (the Unknown axes included, the removed vector not), then created tracks by
    // identity. The track list has no other order: the legacy view lists each family's tracks as they are exported.
    std::vector<std::string> names;
    std::vector<motrack::TrackId> exportedMasses;
    for (const auto id : motrack::exportOrder(document))
    {
        const auto* object = document.object(id);
        ASSERT_NE(object, nullptr);
        if (object->family() == motrack::model::Family::PointMass)
            exportedMasses.push_back(id.value);
        if (const auto* mass = std::get_if<motrack::model::PointMassState>(object->value.get()))
            names.push_back(motrack::model::loadedName(mass->name));
        else
            names.push_back(std::get<motrack::model::UnknownState>(*object->value).label.value_or("?"));
    }
    EXPECT_EQ(names, (std::vector<std::string>{"mass A", "axes", "mass B", "first created", "second created"}));
    EXPECT_EQ(motrack::test::listedTracks(motrack::legacyProject(document)), exportedMasses);
    const auto output = composed(document);
    ASSERT_TRUE(std::holds_alternative<std::string>(output)) << refusal(output);
    EXPECT_EQ(legacyOutcome(imported.project, imported.source, {}), output);
    const auto reimported = motrack::importTypedTracker(std::get<std::string>(output));
    std::vector<std::string> exported;
    for (const auto& object : reimported.objects())
    {
        if (object.role == motrack::model::Role::Track)
            exported.push_back(object.family() == motrack::model::Family::PointMass
                                   ? motrack::model::loadedName(std::get<motrack::model::PointMassState>(*object.value).name)
                                   : std::get<motrack::model::UnknownState>(*object.value).label.value_or("?"));
    }
    EXPECT_EQ(exported, names);
}

TEST(TrackerCompose, RefusesDocumentsWithoutKnownAssociationsOrBaselines)
{
    auto imported = motrack::parseTrackerProject(readFixture("native/baseline.trk"));
    auto unbound = imported.source;
    unbound.bindings.reset();
    EXPECT_EQ(refusal(composed(motrack::typedDocumentFromReduced(imported.project, unbound))),
              "Tracker export requires original object associations.");
    EXPECT_EQ(refusal(composed(motrack::model::TrackerDocument{})), "Tracker export requires its original source.");
}

TEST(TrackerCompose, RefusesDifferencesNoDescriptorComposes)
{
    auto imported = motrack::parseTrackerProject(readFixture("native/baseline.trk"));
    // The description is typed but no command edits it, and B1 refuses it too.
    imported.project.description = "changed";
    const auto document = motrack::typedDocumentFromReduced(imported.project, imported.source);
    EXPECT_EQ(refusal(composed(document)), "This Tracker export cannot preserve all edits or source associations.");
    EXPECT_EQ(refusal(legacyOutcome(imported.project, imported.source, {})), refusal(composed(document)));
}

/// The native baseline with an Unknown center of mass whose members are saved by name.
std::string centerOfMass(std::string_view members)
{
    auto xml = readFixture("native/baseline.trk");
    const std::string anchor = "    </property>\n    <property name=\"selectedtrack\"";
    xml.insert(xml.find(anchor),
               "        <property name=\"item\" type=\"object\">\n"
               "            <object class=\"org.opensourcephysics.cabrillo.tracker.CenterOfMass\">\n"
               "                <property name=\"name\" type=\"string\">center</property>\n"
               "                <property name=\"masses\" type=\"collection\" class=\"java.util.ArrayList\">\n" +
                   std::string(members) +
                   "                </property>\n"
                   "            </object>\n"
                   "        </property>\n");
    return xml;
}

TEST(TrackerCompose, EveryReferenceMustRenderFaithfullyAfterAMembershipOrLabelChange)
{
    const auto member = [](std::string_view name)
    {
        return R"(                    <property name="item" type="string">)" + std::string(name) + "</property>\n";
    };
    // An unresolved saved name that a created track would capture rebinds on reload.
    auto imported = motrack::parseTrackerProject(centerOfMass(member("C")));
    motrack::test::LegacyTrackEdits edits;
    ASSERT_TRUE(edits.createPointMass(imported.project, "C"));
    auto document = motrack::typedDocumentFromReduced(imported.project, imported.source);
    try
    {
        motrack::detail::requireFaithfulReferences(document);
        ADD_FAILURE() << "A captured reference was accepted.";
    }
    catch (const ProjectError& error)
    {
        EXPECT_EQ(std::string(error.what()),
                  "Tracker export cannot keep the reference to 'C' in center-of-mass.masses of 'center': it would bind another track.");
    }
    // B1's unique-name schema guard refuses the same export, so the two compositions agree.
    EXPECT_FALSE(std::holds_alternative<std::string>(composed(document)));
    EXPECT_FALSE(std::holds_alternative<std::string>(legacyOutcome(imported.project, imported.source, {})));

    // A removed member leaves its reference dangling.
    imported = motrack::parseTrackerProject(centerOfMass(member("mass A") + member("mass B")));
    motrack::test::LegacyTrackEdits removal;
    ASSERT_TRUE(removal.removePointMass(imported.project, 1));
    document = motrack::typedDocumentFromReduced(imported.project, imported.source);
    EXPECT_THROW(motrack::detail::requireFaithfulReferences(document), ProjectError);

    // A renamed member renders its new name, which binds it again.
    imported = motrack::parseTrackerProject(centerOfMass(member("mass A") + member("mass B")));
    motrack::test::LegacyTrackEdits rename;
    ASSERT_TRUE(rename.renamePointMass(imported.project, 0, "mass A2"));
    document = motrack::typedDocumentFromReduced(imported.project, imported.source);
    EXPECT_NO_THROW(motrack::detail::requireFaithfulReferences(document));
    const auto output = composed(document);
    ASSERT_TRUE(std::holds_alternative<std::string>(output)) << refusal(output);
    EXPECT_NE(std::get<std::string>(output).find("<property name=\"item\" type=\"string\">mass A2</property>"), std::string::npos);
    EXPECT_EQ(legacyOutcome(imported.project, imported.source, {}), output);
}

TEST(TrackerCompose, UneditedUnresolvedReferencesAcrossBothIdentityRangesRenderFaithfully)
{
    // #350: an Unknown track (a countdown identity) before a point mass (counter identity 1) of the same name. The center
    // of mass's member is Unclassified and the tape's attachment Ambiguous, each with both as candidates in source order,
    // which the current index lists the other way round.
    const auto document =
        motrack::importTypedTracker("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                    "<object class=\"org.opensourcephysics.cabrillo.tracker.TrackerPanel\">\n"
                                    "    <property name=\"tracks\" type=\"collection\" class=\"java.util.ArrayList\">\n"
                                    "        <property name=\"item\" type=\"object\">\n"
                                    "            <object class=\"org.opensourcephysics.cabrillo.tracker.FutureTrack\">\n"
                                    "                <property name=\"name\" type=\"string\">dup</property>\n"
                                    "            </object>\n"
                                    "        </property>\n"
                                    "        <property name=\"item\" type=\"object\">\n"
                                    "            <object class=\"org.opensourcephysics.cabrillo.tracker.PointMass\">\n"
                                    "                <property name=\"name\" type=\"string\">dup</property>\n"
                                    "            </object>\n"
                                    "        </property>\n"
                                    "        <property name=\"item\" type=\"object\">\n"
                                    "            <object class=\"org.opensourcephysics.cabrillo.tracker.CenterOfMass\">\n"
                                    "                <property name=\"name\" type=\"string\">center</property>\n"
                                    "                <property name=\"masses\" type=\"collection\" class=\"java.util.ArrayList\">\n"
                                    "                    <property name=\"item\" type=\"string\">dup</property>\n"
                                    "                </property>\n"
                                    "            </object>\n"
                                    "        </property>\n"
                                    "        <property name=\"item\" type=\"object\">\n"
                                    "            <object class=\"org.opensourcephysics.cabrillo.tracker.TapeMeasure\">\n"
                                    "                <property name=\"name\" type=\"string\">tape</property>\n"
                                    "                <property name=\"attachments\" type=\"array\" class=\"[Ljava.lang.String;\">\n"
                                    "                    <property name=\"[0]\" type=\"string\">dup</property>\n"
                                    "                </property>\n"
                                    "            </object>\n"
                                    "        </property>\n"
                                    "    </property>\n"
                                    "</object>\n");
    const auto& graph = document.graph();
    std::vector<motrack::model::BindingOutcome> outcomes;
    for (const auto owner : graph.objects())
    {
        for (const auto facet : {motrack::model::Facet::Definition, motrack::model::Facet::Geometry, motrack::model::Facet::Data})
        {
            for (const auto& dependency : graph.dependencies({.object = owner, .facet = facet}))
            {
                outcomes.push_back(dependency.binding);
                ASSERT_EQ(dependency.candidates.size(), 2u);
                EXPECT_GT(dependency.candidates.front(), dependency.candidates.back()) << "Source order, not identity order.";
            }
        }
    }
    std::ranges::sort(outcomes);
    EXPECT_EQ(outcomes, (std::vector{motrack::model::BindingOutcome::Ambiguous, motrack::model::BindingOutcome::Unclassified}));
    EXPECT_NO_THROW(motrack::detail::requireFaithfulReferences(document));
}

/// The native baseline's typed document with mass A's state changed as a command could leave it.
motrack::model::TrackerDocument withMassA(const std::function<void(motrack::model::PointMassState&)>& change)
{
    auto parts = motrack::importTypedTracker(readFixture("native/baseline.trk")).parts();
    for (auto& object : parts.objects)
    {
        if (const auto* mass = std::get_if<motrack::model::PointMassState>(object.value.get());
            mass && motrack::model::loadedName(mass->name) == "mass A")
        {
            auto state = *mass;
            change(state);
            object.value = std::make_shared<const motrack::model::TypedValue>(std::move(state));
        }
    }
    auto document = motrack::model::TrackerDocument::assemble(std::move(parts));
    if (!document)
    {
        throw std::runtime_error(document.error().message);
    }
    return std::move(*document);
}

TEST(TrackerCompose, KeyFramesMustFollowTheMarksTheyChange)
{
    using motrack::model::FrameElement;
    using motrack::model::Mark;
    using motrack::model::PointMassState;
    // Mass A has manual key frames {0,1,3} for its marks at 0, 1 and 3. A new mark is a key frame; a moved one stays one.
    const auto added = [](PointMassState& state)
    {
        state.marks.set(5, FrameElement<Mark>{.value = {.x = 1.0, .y = 2.0}});
    };
    EXPECT_EQ(refusal(composed(withMassA(added))),
              "Tracker export cannot keep the key frames of 'mass A': a changed or new mark is not a key frame.");
    const auto keyed = composed(withMassA(
        [&](PointMassState& state)
        {
            added(state);
            state.keyFrames = std::vector<std::int32_t>{0, 1, 3, 5};
        }));
    ASSERT_TRUE(std::holds_alternative<std::string>(keyed)) << refusal(keyed);
    EXPECT_NE(std::get<std::string>(keyed).find("<property name=\"array\" type=\"string\">{0,1,3,5}</property>"), std::string::npos);
    const auto moved = composed(withMassA(
        [](PointMassState& state)
        {
            auto element = *state.marks.find(1);
            element.value.x += 4.0;
            state.marks.set(1, element);
        }));
    EXPECT_TRUE(std::holds_alternative<std::string>(moved)) << refusal(moved);
    // A removed mark leaves the key frames with it.
    EXPECT_EQ(refusal(composed(withMassA([](PointMassState& state) { state.marks.erase(1); }))),
              "Tracker export cannot keep the key frames of 'mass A': a removed mark is still a key frame.");
    const auto removed = composed(withMassA(
        [](PointMassState& state)
        {
            state.marks.erase(1);
            state.keyFrames = std::vector<std::int32_t>{0, 3};
        }));
    EXPECT_TRUE(std::holds_alternative<std::string>(removed)) << refusal(removed);
    // Without any key, Tracker would promote every automatic mark to a manual one; B1 refuses this too.
    EXPECT_EQ(refusal(composed(withMassA([](PointMassState& state) { state.keyFrames = std::vector<std::int32_t>{}; }))),
              "This Tracker export cannot preserve all edits or source associations.");
}

TEST(TrackerCompose, TheReimportCheckRefusesAnEditTheCompositionDoesNotCompose)
{
    // Key frames held unsorted and repeated are written as Tracker's sorted set, so the output rereads differently from
    // the state; only the reimport check sees it, since every byte outside the edit is kept.
    const auto document = withMassA([](motrack::model::PointMassState& state) { state.keyFrames = std::vector<std::int32_t>{3, 1, 0, 1}; });
    EXPECT_EQ(refusal(composed(document)),
              "This Tracker export cannot preserve all edits or source associations (its output rereads differently from the "
              "intended state).");
}

/// The comparisons one test collects in place of the binary's observer; each still counts in the tally.
std::vector<motrack::detail::CompositionComparison>& collected()
{
    static std::vector<motrack::detail::CompositionComparison> comparisons;
    return comparisons;
}

void collect(const motrack::detail::CompositionComparison& comparison)
{
    collected().push_back(comparison);
    record(comparison);
}

TEST(TrackerCompose, ProductionExportIsTheDescriptorCompositionAndB1OnlyItsComparison)
{
    // B2.4b: a document's export is the descriptor composition of its typed state. B1's composition runs only under an
    // observer, as the comparison, except to word the refusal of a document without known associations.
    auto imported = motrack::parseTrackerProject(readFixture("native/baseline.trk"));
    auto document = motrack::workspaceDocument(imported.project, imported.source);
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.setPointMassValue(document.project, 0, 7.5));
    ASSERT_TRUE(edits.createPointMass(document.project, "created"));
    QTemporaryDir temporary;
    const auto path = temporary.filePath("export.trk");
    const auto project = temporary.filePath("project.motrack");
    const auto installed = motrack::detail::compositionObserver();
    collected().clear();
    motrack::detail::setCompositionObserver(&collect);
    motrack::writeTrackerDocument(path, document, project);
    const auto observed = readFixtureFile(path);
    // Without an observer the export composes once, with the same bytes, and reports nothing.
    motrack::detail::setCompositionObserver(nullptr);
    motrack::writeTrackerDocument(path, document, project);
    const auto unobserved = readFixtureFile(path);
    // A document whose associations are not known is refused with B1's wording, by both routes.
    auto stale = motrack::workspaceDocument(imported.project, imported.source, {}, true);
    ASSERT_NE(stale.project.associations(), motrack::model::Associations::Known);
    std::string unobservedRefusal;
    try
    {
        motrack::writeTrackerDocument(path, stale, project);
    }
    catch (const ProjectError& error)
    {
        unobservedRefusal = error.what();
    }
    motrack::detail::setCompositionObserver(&collect);
    std::string observedRefusal;
    try
    {
        motrack::writeTrackerDocument(path, stale, project);
    }
    catch (const ProjectError& error)
    {
        observedRefusal = error.what();
    }
    motrack::detail::setCompositionObserver(installed);

    ASSERT_EQ(collected().size(), 2u);
    const auto& exported = collected()[0];
    EXPECT_TRUE(exported.identical()) << exported.describe();
    EXPECT_EQ(exported.descriptor, composed(document.project));
    ASSERT_TRUE(std::holds_alternative<std::string>(exported.descriptor));
    EXPECT_EQ(observed, std::get<std::string>(exported.descriptor));
    EXPECT_EQ(unobserved, observed);
    EXPECT_NE(observed, imported.source.xml);
    const auto& refused = collected()[1];
    EXPECT_TRUE(refused.identical()) << refused.describe();
    ASSERT_TRUE(std::holds_alternative<CompositionRefusal>(refused.legacy));
    EXPECT_EQ(observedRefusal, std::get<CompositionRefusal>(refused.legacy).message);
    EXPECT_EQ(unobservedRefusal, observedRefusal);
    EXPECT_FALSE(observedRefusal.empty());
    // The descriptor composition alone refuses such a document whatever it holds.
    EXPECT_EQ(refusal(composed(stale.project)), "Tracker export requires original object associations.");
    collected().clear();
}

namespace
{

using LiveEdit = std::function<bool(motrack::TrackEdits&, motrack::model::TrackerDocument&)>;

/// Edits that change one value and change it back through the façade, leaving what the document loads unchanged.
std::vector<std::pair<std::string, LiveEdit>> returningEdits()
{
    using motrack::TrackEdits;
    using Document = motrack::model::TrackerDocument;
    return {
        {"mass",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             return !view.pointMasses.empty() && edits.setPointMassValue(document, 0, view.pointMasses.front().mass + 1.0) &&
                    edits.setPointMassValue(document, 0, view.pointMasses.front().mass);
         }},
        {"mass unit",
         [](TrackEdits& edits, Document& document)
         {
             const auto unit = motrack::legacyProject(document).massUnit;
             return edits.setMassUnit(document, unit + "x") && edits.setMassUnit(document, unit);
         }},
        {"time unit",
         [](TrackEdits& edits, Document& document)
         {
             const auto unit = motrack::legacyProject(document).timeUnit;
             return edits.setTimeUnit(document, unit + "x") && edits.setTimeUnit(document, unit);
         }},
        {"length unit",
         [](TrackEdits& edits, Document& document)
         {
             // The scale changes with the label and stays changed: only the label returns.
             const auto unit = motrack::legacyProject(document).lengthUnit;
             motrack::CalibrationDistance distance{.frame = 0,
                                                   .imageDeltaX = 100.0,
                                                   .imageDeltaY = 0.0,
                                                   .knownLength = 2.0,
                                                   .defaultOriginX = 0.0,
                                                   .defaultOriginY = 0.0,
                                                   .unit = unit + "x"};
             if (!edits.calibrateDistance(document, distance))
             {
                 return false;
             }
             distance.knownLength = 1.0;
             distance.unit = unit;
             return edits.calibrateDistance(document, distance);
         }},
        {"clip range",
         [](TrackEdits& edits, Document& document)
         {
             const auto range = motrack::clipRange(motrack::legacyProject(document).clip);
             if (!range.stepCount || *range.stepCount < 2)
             {
                 return false;
             }
             const auto last = range.firstFrame + ((*range.stepCount - 1) * range.stepSize);
             return edits.setClipRange(document, range.firstFrame + 1, last, range.stepSize + 1) &&
                    edits.setClipRange(document, range.firstFrame, last, range.stepSize);
         }},
        {"clip timing",
         [](TrackEdits& edits, Document& document)
         {
             const auto timing = motrack::clipTiming(motrack::legacyProject(document).clip);
             return timing.frameDurationMs && edits.setClipTiming(document, *timing.frameDurationMs * 2.0, timing.startTimeMs + 8.0) &&
                    edits.setClipTiming(document, *timing.frameDurationMs, timing.startTimeMs);
         }},
        {"point mass name",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             return !view.pointMasses.empty() && edits.renamePointMass(document, 0, "renamed and back") &&
                    edits.renamePointMass(document, 0, view.pointMasses.front().name);
         }},
        {"vector name",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             return !view.vectors.empty() && edits.renameVector(document, 0, "renamed and back") &&
                    edits.renameVector(document, 0, view.vectors.front().name);
         }},
        {"moved mark",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             if (view.pointMasses.empty() || view.pointMasses.front().marks.empty())
             {
                 return false;
             }
             const auto mark = view.pointMasses.front().marks.front();
             auto moved = mark;
             moved.x += 1.0;
             return edits.markPointMass(document, 0, moved) && edits.markPointMass(document, 0, mark);
         }},
        {"added mark",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             if (view.pointMasses.empty() || view.pointMasses.front().marks.empty())
             {
                 return false;
             }
             const auto frame = view.pointMasses.front().marks.back().frame + 1;
             return edits.markPointMass(document, 0, {.frame = frame, .x = 3.0, .y = 4.0}) && edits.removeMark(document, 0, frame);
         }},
        {"moved vector sample",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             if (view.vectors.empty() || view.vectors.front().samples.empty())
             {
                 return false;
             }
             const auto sample = view.vectors.front().samples.front();
             auto moved = sample;
             moved.componentX += 20.0;
             return edits.markVector(document, 0, moved) && edits.markVector(document, 0, sample);
         }},
        {"added vector sample",
         [](TrackEdits& edits, Document& document)
         {
             const auto view = motrack::legacyProject(document);
             if (view.vectors.empty() || view.vectors.front().samples.empty())
             {
                 return false;
             }
             auto sample = view.vectors.front().samples.back();
             ++sample.frame;
             return edits.markVector(document, 0, sample) && edits.removeVectorSample(document, 0, sample.frame);
         }},
        {"calibration key",
         [](TrackEdits& edits, Document& document)
         {
             // Through the command, as B3's inspector will: the façade computes keys from distances and axes.
             const auto* coords = document.singleton(motrack::model::Role::Coordinates);
             if (coords == nullptr || coords->family() != motrack::model::Family::Coordinates)
             {
                 return false;
             }
             const auto& keys = std::get<motrack::model::CoordinatesState>(*coords->value).keys.entries();
             if (keys.empty())
             {
                 return false;
             }
             const auto frame = keys.begin()->first;
             const motrack::model::FrameElement<motrack::model::CoordKey> original{.value = keys.begin()->second.value};
             auto changed = original;
             changed.value.xOrigin += 1.0;
             changed.value.angle += 1.0;
             changed.value.xScale *= 2.0;
             static_cast<void>(edits);
             for (const auto& [from, to] : {std::pair(original, changed), std::pair(changed, original)})
             {
                 auto prepared = motrack::model::prepare(
                     document,
                     motrack::model::SetField{.object = coords->id, .field = "framedata", .frame = frame, .before = from, .after = to});
                 if (!prepared)
                 {
                     return false;
                 }
                 document = std::move(prepared->document);
                 coords = document.singleton(motrack::model::Role::Coordinates);
             }
             return true;
         }},
    };
}

/// Every variant of a source that `sourceVariants` builds where the file saves the property.
constexpr std::array OMITTED_PROPERTIES{std::string_view("mass"),
                                        std::string_view("mass_unit"),
                                        std::string_view("length_unit"),
                                        std::string_view("time_unit"),
                                        std::string_view("startframe"),
                                        std::string_view("stepsize"),
                                        std::string_view("stepcount"),
                                        std::string_view("starttime"),
                                        std::string_view("delta_t"),
                                        std::string_view("keyFrames")};
constexpr std::string_view CLAMPED_START = "start clamped by the frame shift";

/// Removes every property of this name, whether it spans one line or, like an array, several: up to the closing tag
/// with its own indentation. Unchanged when the file saves none.
std::string withoutProperty(std::string xml, std::string_view name)
{
    const auto property = R"(<property name=")" + std::string(name) + '"';
    for (auto found = xml.find(property); found != std::string::npos; found = xml.find(property))
    {
        const auto start = xml.rfind('\n', found) + 1;
        const auto line = xml.find('\n', found);
        auto end = line;
        const auto first = std::string_view(xml).substr(found, line - found);
        if (!first.contains("</property>") && !first.contains("/>")) // An empty array closes itself.
        {
            const auto close = '\n' + xml.substr(start, found - start) + "</property>";
            const auto closing = xml.find(close, found);
            if (closing == std::string::npos)
            {
                throw std::runtime_error("Unclosed property " + std::string(name));
            }
            end = xml.find('\n', closing + 1);
        }
        if (end == std::string::npos)
        {
            throw std::runtime_error("Unfinished property " + std::string(name));
        }
        xml.erase(start, end + 1 - start);
    }
    return xml;
}

/// The source, and copies that do not save one optional property or whose start frame the frame shift clamps.
std::vector<std::pair<std::string, std::string>> sourceVariants(const std::string& xml)
{
    std::vector<std::pair<std::string, std::string>> variants{{"as saved", xml}};
    // Only Tracker's line layout, in which every property starts its own line; a synthetic reader file may have none.
    if (!xml.starts_with("<?xml") || !xml.contains("\n    <property name="))
    {
        return variants;
    }
    for (const auto name : OMITTED_PROPERTIES)
    {
        if (auto copy = withoutProperty(xml, name); copy != xml)
        {
            variants.emplace_back("without " + std::string(name), std::move(copy));
        }
    }
    const std::string_view start = R"(<property name="startframe" type="int">0</property>)";
    if (const auto found = xml.find(start); found != std::string::npos && !xml.contains("\"frameshift\""))
    {
        auto copy = xml;
        copy.replace(found,
                     start.size(),
                     "<property name=\"startframe\" type=\"int\">1</property>\n"
                     "<property name=\"frameshift\" type=\"int\">3</property>");
        variants.emplace_back(CLAMPED_START, std::move(copy));
    }
    return variants;
}

/// The source variants and the edits that write what they omit (or clamp). An explicit default is what such a return
/// leaves behind, so these must export, alone and with another edit.
const std::set<std::pair<std::string, std::string>>& returnsOfOmittedValues()
{
    static const std::set<std::pair<std::string, std::string>> pairs{{"without mass", "mass"},
                                                                     {"without mass_unit", "mass unit"},
                                                                     {"without time_unit", "time unit"},
                                                                     {"without length_unit", "length unit"},
                                                                     {"without startframe", "clip range"},
                                                                     {"without stepsize", "clip range"},
                                                                     {std::string(CLAMPED_START), "clip range"},
                                                                     {"without starttime", "clip timing"},
                                                                     {"without keyFrames", "moved mark"},
                                                                     {"without keyFrames", "added mark"}};
    return pairs;
}

/// Pairs that have nothing to return to, so the edit never applies: no façade edit returns to an unsaved step count,
/// and a saved clip control without `delta_t` loads no frame duration. They must stay unused.
const std::set<std::pair<std::string, std::string>>& inapplicableReturns()
{
    static const std::set<std::pair<std::string, std::string>> pairs{{"without stepcount", "clip range"},
                                                                     {"without delta_t", "clip timing"}};
    return pairs;
}

} // namespace

TEST(TrackerCompose, LiveDocumentsWhoseValuesReturnExportAsB1Does)
{
    // The scenarios above convert a reduced model, which drops a value that loads as the baseline's. A live document
    // keeps it, so production must compare what the values load as. These edit the typed document itself.
    std::map<std::string, std::size_t> exportedRuns;
    struct Sample
    {
        std::size_t compared = 0;
        std::size_t exported = 0;
    };
    constexpr std::size_t COMPARISONS_PER_CASE = 4;
    const bool everyRun = qEnvironmentVariableIsSet("MOTRACK_ALL_LIVE_EDITS");
    std::map<std::tuple<std::string, std::string, motrack::LinkedMedia, bool>, Sample> samples;
    std::map<motrack::LinkedMedia, std::size_t> exportedRoutes;
    std::map<std::string, std::size_t> exportedVariants;
    std::map<std::tuple<std::string, std::string, bool>, std::size_t> exportedCases;
    std::map<std::pair<std::string, std::string>, std::size_t> comparedCases;
    std::size_t differences = 0;
    std::size_t nativeDifferences = 0;
    std::size_t reopenedRuns = 0;
    std::map<motrack::LinkedMedia, std::size_t> reopenedRoutes;
    for (const auto& item : motrack::test::corpusDocuments())
    {
        for (const auto& [variant, xml] : sourceVariants(item.bytes))
        {
            std::optional<motrack::model::TrackerDocument> imported;
            try
            {
                imported = motrack::importTypedTracker(xml);
            }
            catch (const ProjectError&)
            {
                continue; // Not a project that MoTrack imports.
            }
            // The file's own route: linked media is refused on the media-free one, which would compare no bytes.
            const auto linked = motrack::test::composeMedia(*imported, motrack::legacyProject(*imported));
            const motrack::ExportMedia route{.kind = linked.kind, .frameTimes = linked.frameTimes};
            for (const auto& [name, edit] : returningEdits())
            {
                for (const bool alsoRenamesUnit : {false, true})
                {
                    // Every saved file runs. A modified copy runs only until its edit, variant and route have exported
                    // once or been compared a few times, because all of them take about 110 s on Windows. The second
                    // edit runs there too where the first one writes the value that the copy omits.
                    // MOTRACK_ALL_LIVE_EDITS runs them all.
                    auto& sampled = samples[{name, variant, route.kind, alsoRenamesUnit}];
                    if (!everyRun && variant != "as saved" &&
                        ((alsoRenamesUnit && !returnsOfOmittedValues().contains({variant, name})) || sampled.exported > 0 ||
                         sampled.compared >= COMPARISONS_PER_CASE))
                    {
                        continue;
                    }
                    auto live = *imported;
                    motrack::TrackEdits edits;
                    if (!edit(edits, live) || (alsoRenamesUnit && !edits.setMassUnit(live, "gram")))
                    {
                        continue;
                    }
                    ++sampled.compared;
                    ++comparedCases[{variant, name}];
                    const auto kept = live;
                    const auto source = motrack::trackerSourceView(live).value_or(TrackerSource{});
                    const auto view = motrack::legacyProject(live);
                    const motrack::detail::CompositionComparison comparison{.legacy = legacyOutcome(view, source, route),
                                                                            .descriptor = composed(live, route)};
                    if (!comparison.equivalent() && ++differences <= 20)
                    {
                        ADD_FAILURE() << item.label << ", " << variant << ", " << name << (alsoRenamesUnit ? " with an edit" : "") << ": "
                                      << comparison.describe();
                    }
                    EXPECT_EQ(live, kept) << "Exporting changed the document";
                    if (std::holds_alternative<std::string>(comparison.legacy))
                    {
                        ++exportedRuns[name];
                        ++sampled.exported;
                        ++exportedRoutes[route.kind];
                        ++exportedVariants[variant];
                        ++exportedCases[{variant, name, alsoRenamesUnit}];
                    }
                    // Version 7 stores the typed values, explicit defaults included: a save and reopen must keep both
                    // them and the export (O5, native route). The returned value alone is enough, and refusals write
                    // nothing, so the other runs are skipped to bound the file writes.
                    if (alsoRenamesUnit || !std::holds_alternative<std::string>(comparison.legacy))
                    {
                        continue;
                    }
                    motrack::WorkspaceDocument saved;
                    saved.project = live;
                    // The bytes a save stores, parsed as opening does, without a file for each case.
                    const auto bytes = motrack::test::sealedFile(motrack::detail::encodeNativeDocument(saved));
                    const auto contents = motrack::detail::parseNativeStorage({.json = bytes, .archive = {}});
                    const auto reopened = motrack::detail::decodeNativeDocument(contents.object, {}, contents.checksum);
                    ++reopenedRuns;
                    ++reopenedRoutes[route.kind];
                    if ((!motrack::detail::sameTypedState(reopened.project, live) ||
                         composed(reopened.project, route) != comparison.descriptor) &&
                        ++nativeDifferences <= 20)
                    {
                        ADD_FAILURE() << item.label << ", " << variant << ", " << name << (alsoRenamesUnit ? " with an edit" : "")
                                      << ": a version-7 save and reopen changed the document or its export";
                    }
                }
            }
        }
    }
    EXPECT_EQ(differences, 0u);
    EXPECT_EQ(nativeDifferences, 0u);
    EXPECT_GT(reopenedRuns, 500u);
    std::cout << "version-7 reopens compared: " << reopenedRuns << '\n';
    // A variant that is never built or never exported would compare no bytes without failing.
    std::vector<std::string> variants{"as saved", std::string(CLAMPED_START)};
    std::ranges::transform(
        OMITTED_PROPERTIES, std::back_inserter(variants), [](std::string_view name) { return "without " + std::string(name); });
    for (const auto& variant : variants)
    {
        EXPECT_GT(exportedVariants[variant], 0u) << "No export compared " << variant;
        std::cout << variant << ": " << exportedVariants[variant] << " exports compared\n";
    }
    const auto& writers = returnsOfOmittedValues();
    for (const auto& [variant, edit] : writers)
    {
        for (const bool second : {false, true})
        {
            const auto count = exportedCases[{variant, edit, second}];
            EXPECT_GT(count, 0u) << variant << ", " << edit << (second ? " with an edit" : "");
            std::cout << variant << ", " << edit << (second ? " with an edit" : "") << ": " << count << " exports compared\n";
        }
    }
    for (const auto& pair : inapplicableReturns())
    {
        EXPECT_EQ(comparedCases[pair], 0u) << pair.first << ", " << pair.second << " now applies: require its export instead";
    }
    for (const auto kind : {motrack::LinkedMedia::None, motrack::LinkedMedia::Images, motrack::LinkedMedia::Movie})
    {
        EXPECT_GT(reopenedRoutes[kind], 0u) << "No version-7 reopen compared for media route " << static_cast<int>(kind);
        EXPECT_GT(exportedRoutes[kind], 0u) << "No export compared for media route " << static_cast<int>(kind);
        std::cout << "media route " << static_cast<int>(kind) << ": " << exportedRoutes[kind] << " exports compared\n";
    }
    for (const auto& [name, edit] : returningEdits())
    {
        EXPECT_GT(exportedRuns[name], 0u) << name << " was never exported, so this test compares no bytes for it";
        std::cout << "returned " << name << ": " << exportedRuns[name] << " exports compared\n";
    }
}

TEST(TrackerCompose, InsertedClipObjectsThatChangeNothingAreNotExported)
{
    namespace model = motrack::model;
    const auto baseline = readFixture("native/baseline.trk");
    const auto without = [&](std::string_view property)
    {
        auto xml = baseline;
        const auto start = xml.rfind('\n', xml.find(property)) + 1;
        const std::string_view close = "\n    </property>\n";
        return xml.erase(start, xml.find(close, start) + close.size() - start);
    };
    const auto expectUnchanged = [](const model::TrackerDocument& live, const std::string& xml)
    {
        const auto legacy = legacyOutcome(motrack::legacyProject(live), motrack::trackerSourceView(live).value_or(TrackerSource{}), {});
        EXPECT_EQ(legacy, CompositionOutcome(xml));
        EXPECT_EQ(composed(live), legacy);
    };

    // A clip control, inserted by a timing edit that is then edited back.
    const auto noControl = without("name=\"clipcontrol\"");
    auto timed = motrack::importTypedTracker(noControl);
    ASSERT_EQ(timed.singleton(model::Role::ClipControl), nullptr);
    const auto timing = motrack::clipTiming(motrack::legacyProject(timed).clip);
    ASSERT_TRUE(timing.frameDurationMs.has_value());
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.setClipTiming(timed, *timing.frameDurationMs * 2.0, timing.startTimeMs));
    ASSERT_TRUE(edits.setClipTiming(timed, *timing.frameDurationMs, timing.startTimeMs));
    const auto* control = timed.singleton(model::Role::ClipControl);
    ASSERT_NE(control, nullptr);
    ASSERT_FALSE(control->binding.has_value());
    expectUnchanged(timed, noControl);

    // A clip. No façade edit returns to an unsaved step count, so this inserts one that holds only the default start.
    const auto noClip = without("name=\"videoclip\"");
    const auto unclipped = motrack::importTypedTracker(noClip);
    ASSERT_EQ(unclipped.singleton(model::Role::Clip), nullptr);
    const auto insert = model::createSingleton(unclipped, model::Role::Clip, model::ClipState{.startFrame = 0});
    ASSERT_TRUE(insert.has_value());
    const auto clipped = model::prepare(unclipped, *insert);
    ASSERT_TRUE(clipped.has_value()) << clipped.error().message;
    expectUnchanged(clipped->document, noClip);

    // An inserted object that saves anything else is refused, never dropped. No command makes these today.
    const auto withField = [](const model::TrackerDocument& document, model::Role role, const auto& change)
    {
        auto parts = document.parts();
        for (auto& object : parts.objects)
        {
            if (object.role == role)
            {
                auto value = *object.value;
                change(value);
                object.value = std::make_shared<const model::TypedValue>(std::move(value));
            }
        }
        auto assembled = model::TrackerDocument::assemble(std::move(parts));
        EXPECT_TRUE(assembled.has_value());
        return assembled ? *assembled : document;
    };
    const auto looping = withField(
        timed, model::Role::ClipControl, [](model::TypedValue& value) { std::get<model::ClipControlState>(value).looping = true; });
    EXPECT_TRUE(std::holds_alternative<CompositionRefusal>(composed(looping)));
    const auto counted = withField(
        clipped->document, model::Role::Clip, [](model::TypedValue& value) { std::get<model::ClipState>(value).frameCount = 12; });
    EXPECT_TRUE(std::holds_alternative<CompositionRefusal>(composed(counted)));
}

TEST(TrackerCompose, AddingAndDeletingAMarkKeepsUnsavedKeyFramesUnsaved)
{
    // Tracker loads every mark of such a track as a key frame. The list must not be saved because a mark came and went.
    const auto xml = withoutProperty(readFixture("native/baseline.trk"), "keyFrames");
    ASSERT_FALSE(xml.contains("keyFrames"));
    auto live = motrack::importTypedTracker(xml);
    const auto view = motrack::legacyProject(live);
    ASSERT_FALSE(view.pointMasses.empty());
    ASSERT_FALSE(view.pointMasses.front().marks.empty());
    const auto state = [&live, id = motrack::model::ObjectId{view.pointMasses.front().id}]
    {
        return std::get<motrack::model::PointMassState>(*live.object(id)->value);
    };
    ASSERT_FALSE(state().keyFrames.has_value());
    const auto frame = view.pointMasses.front().marks.back().frame + 1;
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.markPointMass(live, 0, {.frame = frame, .x = 3.0, .y = 4.0}));
    EXPECT_TRUE(state().keyFrames.has_value());
    ASSERT_TRUE(edits.removeMark(live, 0, frame));
    EXPECT_FALSE(state().keyFrames.has_value());
    const auto legacy = legacyOutcome(motrack::legacyProject(live), motrack::trackerSourceView(live).value_or(TrackerSource{}), {});
    EXPECT_EQ(legacy, CompositionOutcome(xml));
    EXPECT_EQ(composed(live), legacy);
}

TEST(TrackerCompose, AReturnedZeroKeepsItsSavedSign)
{
    // B1 sees no change between the two zeros, so the saved one stays whichever zero the value returns to.
    const std::string_view positive = R"(<property name="starttime" type="double">0.0<)";
    const std::string_view negative = R"(<property name="starttime" type="double">-0.0<)";
    for (const auto* const file : {"native/baseline.trk", "independent-vectors.trk", "keyed-calibration.trk"})
    {
        const auto fixture =
            std::ranges::find_if(motrack::test::corpusDocuments(), [&](const auto& item) { return item.label.ends_with(file); });
        ASSERT_NE(fixture, motrack::test::corpusDocuments().end()) << file;
        for (const bool savedNegative : {false, true})
        {
            SCOPED_TRACE(std::string(file) + (savedNegative ? " saves -0.0" : " saves 0.0"));
            auto xml = fixture->bytes;
            const auto found = xml.find(positive);
            ASSERT_NE(found, std::string::npos);
            if (savedNegative)
            {
                xml.replace(found, positive.size(), negative);
            }
            auto live = motrack::importTypedTracker(xml);
            const auto timing = motrack::clipTiming(motrack::legacyProject(live).clip);
            ASSERT_TRUE(timing.frameDurationMs.has_value());
            motrack::TrackEdits edits;
            ASSERT_TRUE(edits.setClipTiming(live, *timing.frameDurationMs, 8.0));
            ASSERT_TRUE(edits.setClipTiming(live, *timing.frameDurationMs, savedNegative ? 0.0 : -0.0));
            EXPECT_EQ(composed(live), CompositionOutcome(xml));
        }
    }
}

TEST(TrackerCompose, UnobservedProductionExportIsNotB1s)
{
    // B1's reduced model holds no key frames, so it exports a key-frame edit as the unchanged source. Only the
    // descriptor composition sees the edit: this fails if production composes with B1 again, although their exports of
    // every edit B1 knows are equal.
    auto imported = motrack::parseTrackerProject(readFixture("native/baseline.trk"));
    auto document = motrack::workspaceDocument(imported.project, imported.source);
    const motrack::model::ObjectId track{imported.project.pointMasses.front().id};
    const auto* object = document.project.object(track);
    ASSERT_NE(object, nullptr);
    const auto keys = motrack::model::loadedKeyFrames(std::get<motrack::model::PointMassState>(*object->value));
    ASSERT_FALSE(keys.empty());
    const auto prepared = motrack::model::prepare(
        document.project,
        motrack::model::SetField{.object = track, .field = "keyFrames", .frame = *keys.begin(), .before = true, .after = false});
    ASSERT_TRUE(prepared.has_value()) << prepared.error().message;
    document.project = prepared->document;

    const auto legacy =
        legacyOutcome(motrack::legacyProject(document.project), motrack::trackerSourceView(document.project).value_or(TrackerSource{}), {});
    ASSERT_TRUE(std::holds_alternative<std::string>(legacy));
    ASSERT_EQ(std::get<std::string>(legacy), imported.source.xml);

    const QTemporaryDir temporary;
    const auto path = temporary.filePath("export.trk");
    const auto installed = motrack::detail::compositionObserver();
    motrack::detail::setCompositionObserver(nullptr);
    CompositionOutcome written;
    try
    {
        motrack::writeTrackerDocument(path, document, temporary.filePath("project.motrack"));
        written = readFixtureFile(path);
    }
    catch (const ProjectError& error)
    {
        written = CompositionRefusal{.message = error.what()};
    }
    motrack::detail::setCompositionObserver(installed);
    EXPECT_EQ(written, composed(document.project));
    EXPECT_NE(written, legacy);
}

TEST(TrackerCompose, AMediaFreeFrameCountIsRefusedAsB1Does)
{
    const auto document = motrack::model::adoptMediaExtent(motrack::importTypedTracker(readFixture("native/baseline.trk")), 1000);
    const auto legacy = legacyOutcome(motrack::legacyProject(document), motrack::trackerSourceView(document).value_or(TrackerSource{}), {});
    EXPECT_TRUE(std::holds_alternative<CompositionRefusal>(legacy));
    EXPECT_TRUE(std::holds_alternative<CompositionRefusal>(composed(document)));
}

TEST(TrackerCompose, ComparisonsDescribeEachDifference)
{
    using motrack::detail::CompositionComparison;
    const CompositionComparison same{.legacy = std::string("abc"), .descriptor = std::string("abc")};
    EXPECT_TRUE(same.identical());
    EXPECT_EQ(same.describe(), "both export the same 3 bytes");
    const CompositionComparison bytes{.legacy = std::string("abc"), .descriptor = std::string("abd")};
    EXPECT_TRUE(bytes.sameDecision());
    EXPECT_FALSE(bytes.equivalent());
    EXPECT_EQ(bytes.describe(), "the exports differ from byte 2 (B1 3 bytes, descriptors 3)");
    const CompositionComparison refused{.legacy = std::string("abc"), .descriptor = CompositionRefusal{.message = "no"}};
    EXPECT_FALSE(refused.sameDecision());
    EXPECT_EQ(refused.describe(), "B1 exports, the descriptors refuse: no");
    const CompositionComparison accepted{.legacy = CompositionRefusal{.message = "no"}, .descriptor = std::string("abc")};
    EXPECT_EQ(accepted.describe(), "B1 refuses (no), the descriptors export");
    const CompositionComparison reasons{.legacy = CompositionRefusal{.message = "a"}, .descriptor = CompositionRefusal{.message = "b"}};
    EXPECT_TRUE(reasons.equivalent());
    EXPECT_FALSE(reasons.identical());
    EXPECT_EQ(reasons.describe(), "both refuse, B1: a Descriptors: b");
    const CompositionComparison agreed{.legacy = CompositionRefusal{.message = "a"}, .descriptor = CompositionRefusal{.message = "a"}};
    EXPECT_EQ(agreed.describe(), "both refuse: a");
}

} // namespace
