#include "inspector/field_editors.hpp"
#include "inspector/field_presentation.hpp"
#include "inspector/inspector_panel.hpp"
#include "inspector_fixtures.hpp"
#include "model/commands.hpp"
#include "model/descriptors.hpp"
#include "model/families.hpp"
#include "model/track_rows.hpp"
#include "track_list_model.hpp"
#include "track_ui_bench.hpp"
#include "video_canvas.hpp"

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QDockWidget>
#include <QFile>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QPushButton>
#include <QScopeGuard>
#include <QSlider>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolBar>
#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

/// The inspector (docs/track-ui.md, "Descriptor-driven inspector") in an editor window.
namespace
{

using namespace motrack::test::ui;
using model::Family;
using motrack::FieldEditor;
using motrack::InspectorSection;

constexpr auto STALE = "The experiment changed in the meantime, so nothing was done.";
constexpr auto NAME_IN_USE = "Another track already has this name. Choose a different name.";

QString catalog()
{
    QFile file(QStringLiteral(MOTRACK_TS_DIRECTORY) + "/motrack_de.ts");
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

model::CommandValue valueOf(const Bench& bench, const QString& track, std::string_view field)
{
    const auto name = track.endsWith(" (vector)") ? track.chopped(9) : track;
    const auto* slot = bench.document().object(idOf(bench.document(), name.toStdString()));
    if (slot == nullptr || !slot->value)
    {
        throw std::runtime_error("The track has no typed value: " + name.toStdString());
    }
    auto value = model::fieldValue(*slot->value, field);
    if (!value)
    {
        throw std::runtime_error("The track has no field " + std::string(field));
    }
    return *std::move(value);
}

TEST(Inspector, EveryTypedFieldOfAPresentedFamilyIsPresentedAndEveryFamilyHasAFixture)
{
    for (const auto family : motrack::presentedFamilies())
    {
        SCOPED_TRACE(std::string(model::familyName(family)));
        const auto fixture = std::ranges::find(inspectorFixtures(), family, &InspectorFixture::family);
        ASSERT_NE(fixture, inspectorFixtures().end()) << "A presented family needs an InspectorFixture.";
        for (const auto& field : model::fieldDescriptors(family))
        {
            SCOPED_TRACE(std::string(field.id));
            const auto* entry = motrack::findPresentation(family, field.id);
            ASSERT_NE(entry, nullptr) << "A typed field needs a presentation entry, or a Hidden one.";
            const auto* semantics = model::fieldSemantics(family, field.id);
            ASSERT_NE(semantics, nullptr);
            if (entry->section == InspectorSection::Track)
            {
                // Every field the Track section shows is one a command edits, with an editor of a kind built so far.
                EXPECT_TRUE(field.commandEdits);
                EXPECT_TRUE(FieldEditor::edits(*semantics));
                EXPECT_TRUE(std::ranges::contains(fixture->samples, field.id, &FieldSamples::field)) << "The field needs samples.";
            }
            if (entry->section == InspectorSection::Frame)
            {
                for (const auto& component : semantics->components)
                {
                    EXPECT_NE(motrack::findComponentPresentation(family, field.id, component.id), nullptr) << component.id;
                }
            }
        }
    }
}

TEST(Inspector, EveryEditableFieldCommitsOnceUndoesAndRefusesWhatItsCommandWould)
{
    const auto english = catalog();
    ASSERT_FALSE(english.isEmpty());
    for (const auto& fixture : inspectorFixtures())
    {
        SCOPED_TRACE(std::string(model::familyName(fixture.family)));
        const QTemporaryDir folder;
        const Bench bench(fixture.write(folder));
        auto& window = *bench.window;
        activate(window);
        choose(window, fixture.track);
        auto track = fixture.track;
        for (const auto& sample : fixture.samples)
        {
            SCOPED_TRACE(std::string(sample.field));
            auto& field = input(window, fixture.family, sample.field);
            const auto* entry = motrack::findPresentation(fixture.family, sample.field);
            ASSERT_NE(entry, nullptr);
            EXPECT_TRUE(english.contains("<source>" + QString(entry->label).toHtmlEscaped() + "</source>")) << entry->label;
            const auto labels = window.findChildren<QLabel*>();
            EXPECT_TRUE(std::ranges::any_of(labels, [&](const QLabel* label) { return label->buddy() == &field; })) << "No buddy.";
            EXPECT_FALSE(field.accessibleName().isEmpty());

            // A value the field refuses: the problem, under the editor and for assistive technology, and no command.
            const auto revision = bench.edits().revision();
            const auto before = valueOf(bench, track, sample.field);
            typeInto(field, sample.invalid);
            EXPECT_TRUE(problemOf(window, fixture.family, sample.field).startsWith(sample.problem))
                << problemOf(window, fixture.family, sample.field).toStdString();
            EXPECT_EQ(field.accessibleDescription(), problemOf(window, fixture.family, sample.field));
            enter(field);
            EXPECT_EQ(bench.edits().revision(), revision);
            EXPECT_EQ(field.text(), sample.invalid);
            QTest::keyClick(&field, Qt::Key_Escape);
            EXPECT_TRUE(problemOf(window, fixture.family, sample.field).isEmpty());
            EXPECT_NE(field.text(), sample.invalid);

            // A valid value: one history entry, undone by the window's Undo.
            typeInto(field, sample.valid);
            EXPECT_TRUE(problemOf(window, fixture.family, sample.field).isEmpty());
            enter(field);
            ASSERT_TRUE(QTest::qWaitFor([&] { return bench.edits().revision() == revision + 1; }));
            if (sample.field == "name")
            {
                track = fixture.track.endsWith(" (vector)") ? sample.valid + " (vector)" : sample.valid;
            }
            EXPECT_EQ(valueOf(bench, track, sample.field), sample.written);
            EXPECT_EQ(field.text(), sample.valid);
            child<QAction>(window, "undoEdit").trigger();
            track = fixture.track;
            EXPECT_EQ(valueOf(bench, track, sample.field), before);
            EXPECT_FALSE(bench.edits().canUndo());
        }
    }
}

TEST(Inspector, FrameShowsTheElementAtTheDisplayedFrameReadOnly)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "frames.trk", {massTrack("A", {{1, {.x = 3.5, .y = 4}}}), vectorTrack("v")}, "A"));
    auto& window = *bench.window;
    auto& slider = child<QSlider>(window, "stepSlider");
    auto& x = input(window, Family::PointMass, "framedata.x");
    const auto& none = child<QLabel>(window, "inspector.point-mass.framedata.none");
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QGroupBox>(window, "inspectorFrame").title() == "Frame 0"; }));
    EXPECT_EQ(none.text(), "None at this frame");
    EXPECT_TRUE(x.text().isEmpty());
    slider.setValue(1);
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QGroupBox>(window, "inspectorFrame").title() == "Frame 1"; }));
    EXPECT_EQ(x.text(), "3.5");
    EXPECT_EQ(input(window, Family::PointMass, "framedata.y").text(), "4");
    EXPECT_TRUE(none.text().isEmpty());
    EXPECT_TRUE(x.isReadOnly());
    EXPECT_TRUE(x.accessibleName().contains("px"));
    QTest::keyClicks(&x, "9");
    EXPECT_EQ(x.text(), "3.5");

    choose(window, "v (vector)");
    slider.setValue(0);
    ASSERT_TRUE(QTest::qWaitFor([&] { return input(window, Family::Vector, "framedata.xtail").text() == "10"; }));
    EXPECT_EQ(input(window, Family::Vector, "framedata.ycomponent").text(), "6");
}

/// Sets axes with the origin at (10, 20) pixels and x to the right, and 10 pixels along x to 2 cm, at frame 0.
void calibrate(const motrack::MainWindow& window)
{
    // VideoCanvas has no Q_OBJECT, so it is found as a widget.
    auto* video = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
    ASSERT_TRUE(video != nullptr);
    auto* axes = window.findChild<QAction*>("setCoordinateAxes");
    auto* stick = window.findChild<QAction*>("calibrationStick");
    ASSERT_TRUE(axes != nullptr && stick != nullptr);
    axes->trigger();
    ASSERT_TRUE(video->pick({10, 20}, false));
    ASSERT_TRUE(video->pick({20, 20}, false));
    stick->trigger();
    ASSERT_TRUE(video->pick({10, 20}, false));
    QTimer::singleShot(0,
                       &window,
                       []
                       {
                           if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                           {
                               dialog->findChild<QLineEdit*>("knownDistance")->setText("2");
                               dialog->findChild<QLineEdit*>("lengthUnit")->setText("cm");
                               dialog->accept();
                           }
                       });
    ASSERT_TRUE(video->pick({20, 20}, false));
}

TEST(Inspector, FrameShowsMarksAndVectorsInWorldUnitsOnceTheDocumentIsCalibrated)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "world.trk", {massTrack("A", {{1, {.x = 3.5, .y = 4}}}), vectorTrack("v")}, "A"));
    auto& window = *bench.window;
    auto& slider = child<QSlider>(window, "stepSlider");
    const auto world = [&](Family family, std::string_view field) -> QLineEdit&
    {
        return child<QLineEdit>(window, (editorName(family, field) + ".world").toUtf8().constData());
    };
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QGroupBox>(window, "inspectorFrame").title() == "Frame 0"; }));
    // Without a coordinate system there are only image pixels.
    EXPECT_TRUE(world(Family::PointMass, "framedata.x").isHidden());
    ASSERT_NO_FATAL_FAILURE(calibrate(window));
    slider.setValue(1);
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QGroupBox>(window, "inspectorFrame").title() == "Frame 1"; }));
    auto& x = world(Family::PointMass, "framedata.x");
    EXPECT_FALSE(x.isHidden());
    // (3.5, 4) px is 6.5 px left of the origin and 16 px above it: (-1.3, 3.2) cm, with y upwards.
    EXPECT_EQ(x.text(), "-1.3");
    EXPECT_EQ(world(Family::PointMass, "framedata.y").text(), "3.2");
    EXPECT_TRUE(x.isReadOnly());
    EXPECT_TRUE(x.accessibleName().contains("cm")) << x.accessibleName().toStdString();
    EXPECT_EQ(input(window, Family::PointMass, "framedata.x").text(), "3.5") << "the pixels stay";
    // The marks table converts with the same calibration, which the window keeps until the coordinate system changes.
    const auto& marks = child<QTableWidget>(window, "marksTable");
    const auto worldX = [&marks]
    {
        const auto* item = marks.rowCount() > 0 ? marks.item(0, 4) : nullptr;
        return item != nullptr ? item->text() : QString();
    };
    EXPECT_EQ(worldX(), "-1.3");

    // A vector's tail is a position and its components a displacement: (5, 6) px down and right is (1, -1.2) cm.
    choose(window, "v (vector)");
    slider.setValue(0);
    ASSERT_TRUE(QTest::qWaitFor([&] { return world(Family::Vector, "framedata.xtail").text() == "0"; }));
    EXPECT_EQ(world(Family::Vector, "framedata.ytail").text(), "1.6");
    EXPECT_EQ(world(Family::Vector, "framedata.xcomponent").text(), "1");
    EXPECT_EQ(world(Family::Vector, "framedata.ycomponent").text(), "-1.2");

    // Undoing the calibration takes the world rows away again.
    auto* undo = window.findChild<QAction*>("undoEdit");
    ASSERT_TRUE(undo != nullptr);
    undo->trigger();
    undo->trigger();
    ASSERT_TRUE(QTest::qWaitFor([&] { return world(Family::Vector, "framedata.xtail").isHidden(); }));
    EXPECT_TRUE(worldX().isEmpty()) << worldX().toStdString();
}

TEST(Inspector, UndoAndRedoAreNamedAfterTheStepTheyTake)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "names.trk", {massTrack("A&B"), massTrack("C")}, "A&B"));
    auto& window = *bench.window;
    auto& undo = child<QAction>(window, "undoEdit");
    auto& redo = child<QAction>(window, "redoEdit");
    EXPECT_EQ(undo.text(), "&Undo");
    auto& mass = input(window, Family::PointMass, "mass");
    typeInto(mass, "3");
    enter(mass);
    EXPECT_EQ(undo.text(), "&Undo Mass of A&&B");
    EXPECT_EQ(redo.text(), "&Redo");
    undo.trigger();
    EXPECT_EQ(undo.text(), "&Undo");
    EXPECT_EQ(redo.text(), "&Redo Mass of A&&B");

    choose(window, "C");
    child<QAction>(window, "removePointMass").trigger();
    EXPECT_EQ(undo.text(), "&Undo Delete C");
    undo.trigger();
    EXPECT_EQ(redo.text(), "&Redo Delete C");
    child<QAction>(window, "newPointMass").trigger();
    const auto created = chosen(window);
    EXPECT_EQ(undo.text(), "&Undo New " + created);
    undo.trigger();
    EXPECT_EQ(redo.text(), "&Redo New " + created);

    // A mark is named after its field.
    choose(window, "C");
    ASSERT_TRUE(click(window, 8, 9));
    EXPECT_EQ(undo.text(), "&Undo Mark of C");
}

TEST(Inspector, UndoKeysGoToTheEditorOnlyWhileItHoldsText)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "keys.trk", {massTrack("A")}));
    auto& window = *bench.window;
    activate(window);
    auto& mass = input(window, Family::PointMass, "mass");
    typeInto(mass, "3");
    enter(mass);
    ASSERT_TRUE(bench.edits().canUndo());
    const auto shown = mass.text();

    // Typed text: Ctrl+Z undoes the typing, not the document.
    QTest::keyClicks(&mass, "7");
    QTest::keyClick(&mass, Qt::Key_Z, Qt::ControlModifier);
    EXPECT_EQ(mass.text(), shown);
    EXPECT_TRUE(bench.edits().canUndo());

    // Nothing typed: Ctrl+Z undoes the document's last edit.
    mass.setFocus();
    const auto* editor = mass.parentWidget() != nullptr ? qobject_cast<const FieldEditor*>(mass.parentWidget()) : nullptr;
    ASSERT_NE(editor, nullptr);
    ASSERT_FALSE(editor->holdsInput());
    QTest::keyClick(&mass, Qt::Key_Z, Qt::ControlModifier);
    EXPECT_FALSE(bench.edits().canUndo());
}

TEST(Inspector, TypedTextSurvivesARefreshAndAFocusOutCommitsToTheTrackItWasTypedFor)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "typed.trk", {massTrack("A"), massTrack("B")}, "A"));
    auto& window = *bench.window;
    activate(window);
    auto& name = input(window, Family::PointMass, "name");
    typeInto(name, "Ball");
    enter(name);
    auto& mass = input(window, Family::PointMass, "mass");
    typeInto(mass, "7");
    // Another edit refreshes the inspector and keeps the text that was not committed.
    child<QAction>(window, "undoEdit").trigger();
    EXPECT_EQ(chosen(window), "A");
    EXPECT_EQ(mass.text(), "7");

    // The focus leaves for the list, where another track is then selected: the mass goes to A.
    child<QListView>(window, "trackList").setFocus(Qt::MouseFocusReason);
    choose(window, "B");
    const auto massOf = [&](std::string_view track)
    {
        return std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), track))->value).mass;
    };
    EXPECT_EQ(massOf("A"), 7.0);
    EXPECT_NE(massOf("B"), 7.0);
}

TEST(Inspector, TypedTextIsCommittedBeforeAnActionThatLeavesTheFocusInTheEditor)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "elsewhere.trk", {massTrack("A")}, "A"));
    auto& window = *bench.window;
    activate(window);
    const auto massOf = [&](std::string_view track)
    {
        return std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), track))->value).mass;
    };

    // A shortcut: the line edit keeps the focus, and the action sees the committed value.
    auto& mass = input(window, Family::PointMass, "mass");
    typeInto(mass, "7");
    QTest::keyClick(&mass, Qt::Key_Plus, Qt::ControlModifier);
    EXPECT_EQ(massOf("A"), 7.0);

    // Text with a problem waits for the user.
    typeInto(mass, "0");
    ASSERT_FALSE(problemOf(window, Family::PointMass, "mass").isEmpty());
    QTest::keyClick(&mass, Qt::Key_Plus, Qt::ControlModifier);
    EXPECT_EQ(massOf("A"), 7.0);
    QTest::keyClick(&mass, Qt::Key_Escape);

    // A toolbar button takes no focus. The name goes to A, before the new track is selected.
    auto& name = input(window, Family::PointMass, "name");
    typeInto(name, "Ball");
    auto* create = window.findChild<QToolBar*>() != nullptr
                       ? window.findChild<QToolBar*>()->widgetForAction(&child<QAction>(window, "newPointMass"))
                       : nullptr;
    ASSERT_NE(create, nullptr);
    QTest::mouseClick(create, Qt::LeftButton);
    EXPECT_NO_THROW(idOf(bench.document(), "Ball"));
    EXPECT_NE(chosen(window), "Ball");
}

TEST(Inspector, TypedTextKeepsTheValueItStartedFromSoAChangeMeanwhileIsRefused)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "meanwhile.trk", {massTrack("A")}, "A"));
    auto& window = *bench.window;
    activate(window);
    const auto massOf = [&]
    {
        return std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), "A"))->value).mass;
    };
    const auto original = massOf();
    auto& mass = input(window, Family::PointMass, "mass");
    typeInto(mass, "3");
    enter(mass);
    ASSERT_EQ(massOf(), 3.0);

    // The mass changes while the user types, here by undoing that edit from the menu: the refresh keeps the text, and
    // the commit does not overwrite a value that the user never saw.
    typeInto(mass, "7");
    child<QAction>(window, "undoEdit").trigger();
    ASSERT_EQ(massOf(), original);
    EXPECT_EQ(mass.text(), "7");
    enter(mass);
    EXPECT_EQ(problemOf(window, Family::PointMass, "mass"), STALE);
    EXPECT_EQ(massOf(), original);

    // Typing again starts from the value shown now.
    QTest::keyClick(&mass, Qt::Key_Escape);
    typeInto(mass, "7");
    enter(mass);
    EXPECT_TRUE(problemOf(window, Family::PointMass, "mass").isEmpty());
    EXPECT_EQ(massOf(), 7.0);
}

TEST(Inspector, OpeningAMenuOrChoosingSaveCommitsTypedText)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "menu.trk", {massTrack("A")}, "A"));
    auto& window = *bench.window;
    activate(window);
    const auto massOf = [&]
    {
        return std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), "A"))->value).mass;
    };
    auto& mass = input(window, Family::PointMass, "mass");

    // macOS's menu bar sends the editor no event: opening the menu commits the text.
    typeInto(mass, "7");
    auto* edit = window.menuBar()->actions().at(1)->menu();
    ASSERT_NE(edit, nullptr);
    Q_EMIT edit->aboutToShow();
    EXPECT_EQ(massOf(), 7.0);

    // So does an action that reads the document, before its own handler: here its file dialog, which the test closes.
    typeInto(mass, "8");
    bool asked = false;
    QTimer::singleShot(0,
                       &window,
                       [&]
                       {
                           if (auto* dialog = QApplication::activeModalWidget())
                           {
                               asked = true;
                               EXPECT_EQ(massOf(), 8.0);
                               dialog->close();
                           }
                       });
    child<QAction>(window, "saveWorkspace").trigger();
    EXPECT_TRUE(asked);
    EXPECT_EQ(massOf(), 8.0);
}

TEST(Inspector, AMassThatTrackerLoadsDifferentlyShowsTheLoadedValueAndWhatTheFileSaves)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "negative.trk", {track("PointMass", "A", {osp::doubleProperty("mass", -2)})}, "A"));
    auto& window = *bench.window;
    activate(window);
    auto& mass = input(window, Family::PointMass, "mass");
    // Tracker's PointMass.setMass takes the absolute value, which momentum and energy use.
    EXPECT_EQ(mass.text(), "2");
    auto& saved = child<QLabel>(window, "inspector.point-mass.mass.default");
    EXPECT_TRUE(saved.isVisibleTo(&window));
    EXPECT_EQ(saved.text(), "(the file saves -2)");

    // Showing it creates no edit, nor does taking it as it is.
    const auto revision = bench.edits().revision();
    typeInto(mass, "2");
    enter(mass);
    EXPECT_EQ(bench.edits().revision(), revision);

    // A mass that the file saves as Tracker loads it has no note.
    typeInto(mass, "4");
    enter(mass);
    EXPECT_EQ(mass.text(), "4");
    EXPECT_FALSE(saved.isVisibleTo(&window));
}

TEST(Inspector, ARefusedCommitKeepsTheTextAndSaysWhy)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "refused.trk", {massTrack("A"), vectorTrack("B")}, "A"));
    auto& window = *bench.window;
    activate(window);
    auto& name = input(window, Family::PointMass, "name");
    const auto before = bench.snapshot();

    // A name in use anywhere in the document, the vector's included.
    typeInto(name, "B");
    EXPECT_TRUE(problemOf(window, Family::PointMass, "name").isEmpty()) << "Only the command knows the other names.";
    enter(name);
    EXPECT_EQ(problemOf(window, Family::PointMass, "name"), NAME_IN_USE);
    EXPECT_EQ(status(window), NAME_IN_USE);
    EXPECT_EQ(name.text(), "B");
    EXPECT_EQ(bench.document(), before);

    // The document changed elsewhere, so the value the editor started from no longer holds.
    QTest::keyClick(&name, Qt::Key_Escape);
    bench.elsewhere(
        model::SetField{.object = idOf(bench.document(), "A"), .field = "name", .before = std::string("A"), .after = std::string("Z")});
    typeInto(name, "Q");
    enter(name);
    EXPECT_EQ(problemOf(window, Family::PointMass, "name"), STALE);
    EXPECT_EQ(model::graphLabel(*bench.document().object(idOf(bench.document(), "Z"))), "Z");

    // Its own name again, or with spaces around it, is no edit and no problem.
    QTest::keyClick(&name, Qt::Key_Escape);
    const auto revision = bench.edits().revision();
    typeInto(name, " Z ");
    enter(name);
    EXPECT_EQ(bench.edits().revision(), revision);
    EXPECT_TRUE(problemOf(window, Family::PointMass, "name").isEmpty());
    EXPECT_EQ(name.text(), "Z");
}

TEST(Inspector, AFieldTheFileDoesNotSaveShowsTrackersDefaultAndCreatesNoEdit)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "default.trk", {massTrack("A")}));
    auto& window = *bench.window;
    auto& mass = input(window, Family::PointMass, "mass");
    EXPECT_EQ(mass.text(), "1");
    EXPECT_TRUE(child<QLabel>(window, "inspector.point-mass.mass.default").isVisibleTo(&window));
    typeInto(mass, "1.0");
    enter(mass);
    EXPECT_FALSE(bench.edits().canUndo());
    EXPECT_EQ(mass.text(), "1");
    typeInto(mass, "2 kg");
    enter(mass);
    EXPECT_TRUE(bench.edits().canUndo()) << "Its own unit after the number is accepted.";
    EXPECT_FALSE(child<QLabel>(window, "inspector.point-mass.mass.default").isVisibleTo(&window));
}

TEST(Inspector, AGermanUserTypesADecimalComma)
{
    const auto previous = QLocale();
    QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
    const auto restore = qScopeGuard([&] { QLocale::setDefault(previous); });
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "komma.trk", {massTrack("A")}));
    auto& window = *bench.window;
    auto& mass = input(window, Family::PointMass, "mass");
    typeInto(mass, "2,5");
    enter(mass);
    EXPECT_EQ(std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), "A"))->value).mass, 2.5);
    EXPECT_EQ(mass.text(), "2,5");
}

TEST(Inspector, RenameAndSetMassSelectTheTrackAndFocusItsEditor)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "focus.trk", {massTrack("A"), massTrack("B"), vectorTrack("v")}, "A"));
    auto& window = *bench.window;
    activate(window);
    child<QDockWidget>(window, "inspectorDock").hide();
    child<QAction>(window, "setPointMassValue").trigger();
    EXPECT_TRUE(child<QDockWidget>(window, "inspectorDock").isVisible());
    EXPECT_EQ(QApplication::focusWidget(), &input(window, Family::PointMass, "mass"));
    child<QAction>(window, "renamePointMass").trigger();
    EXPECT_EQ(QApplication::focusWidget(), &input(window, Family::PointMass, "name"));
    EXPECT_EQ(input(window, Family::PointMass, "name").selectedText(), "A");

    // A row's menu selects its row's track first.
    auto& menu = rowMenu(window, "B");
    EXPECT_EQ(menu.findChild<QAction*>("setRowMass")->text(), "Set &mass…");
    menu.findChild<QAction*>("setRowMass")->trigger();
    close(menu);
    EXPECT_EQ(chosen(window), "B");
    EXPECT_EQ(QApplication::focusWidget(), &input(window, Family::PointMass, "mass"));
    auto& vectorMenu = rowMenu(window, "v (vector)");
    EXPECT_EQ(vectorMenu.findChild<QAction*>("setRowMass"), nullptr);
    vectorMenu.findChild<QAction*>("renameRowTrack")->trigger();
    close(vectorMenu);
    EXPECT_EQ(QApplication::focusWidget(), &input(window, Family::Vector, "name"));
}

TEST(Inspector, APreservedTrackShowsItsClassNameAndReferences)
{
    const QTemporaryDir folder;
    std::vector<osp::PropertyValue> members;
    members.push_back(osp::stringProperty("item", "A"));
    members.push_back(osp::stringProperty("item", "B&C"));
    members.push_back(osp::stringProperty("item", "Z")); // No track has this name.
    std::vector<osp::PropertyValue> masses;
    masses.push_back(osp::collectionProperty("masses", "java.util.ArrayList", std::move(members)));
    const Bench bench(
        writeExperiment(folder, "preserved.trk", {massTrack("A"), massTrack("B&C"), track("CenterOfMass", "cm", std::move(masses))}));
    auto& window = *bench.window;
    choose(window, "cm");
    EXPECT_EQ(child<QLabel>(window, "inspectorTitle").text(), "cm");
    // Qt shows a widget added to a visible layout when the events posted for it are processed.
    EXPECT_TRUE(QTest::qWaitFor([&] { return child<QLabel>(window, "inspectorPreserved").isVisibleTo(&window); }));
    EXPECT_EQ(child<QLineEdit>(window, "inspectorClass").text(), "CenterOfMass");
    EXPECT_TRUE(child<QLineEdit>(window, "inspectorClass").isReadOnly());
    EXPECT_EQ(child<QLineEdit>(window, "inspectorName").text(), "cm");
    EXPECT_EQ(window.findChild<QLineEdit*>("inspector.point-mass.name"), nullptr);
    const auto a = QStringLiteral("inspectorReference.%1").arg(idOf(bench.document(), "A").value);
    ASSERT_NE(window.findChild<QPushButton*>(a), nullptr);
    EXPECT_EQ(window.findChild<QPushButton*>(a)->text(), "A");
    // A name is no mnemonic.
    const auto bc = QStringLiteral("inspectorReference.%1").arg(idOf(bench.document(), "B&C").value).toUtf8();
    EXPECT_EQ(child<QPushButton>(window, bc.constData()).text(), "B&&C");
    EXPECT_EQ(child<QPushButton>(window, bc.constData()).accessibleName(), "B&C");
    // A target that the file never resolved is written back as it was: it keeps no file from being saved.
    const auto unresolved = window.findChildren<QLineEdit*>();
    const auto z = std::ranges::find_if(unresolved, [](const QLineEdit* line) { return line->text() == "Z (not found)"; });
    ASSERT_NE(z, unresolved.end());
    EXPECT_TRUE((*z)->toolTip().isEmpty()) << (*z)->toolTip().toStdString();

    // A deleted target is marked and cannot be chosen; the other one selects its track.
    choose(window, "A");
    child<QAction>(window, "removePointMass").trigger();
    choose(window, "cm");
    EXPECT_EQ(window.findChild<QPushButton*>(a), nullptr);
    const auto lines = window.findChildren<QLineEdit*>();
    const auto deleted = std::ranges::find_if(lines, [](const QLineEdit* line) { return line->text() == "A (deleted)"; });
    ASSERT_NE(deleted, lines.end());
    EXPECT_TRUE((*deleted)->toolTip().isEmpty()) << (*deleted)->toolTip().toStdString();
    child<QPushButton>(window, bc.constData()).click();
    EXPECT_EQ(chosen(window), "B&C");

    // While the preserved track stays selected, its references follow the document.
    child<QAction>(window, "undoEdit").trigger(); // Restores and selects A.
    choose(window, "cm");
    ASSERT_NE(window.findChild<QPushButton*>(a), nullptr);
    child<QAction>(window, "redoEdit").trigger(); // Deletes A again and keeps the selection.
    EXPECT_EQ(chosen(window), "cm");
    EXPECT_EQ(window.findChild<QPushButton*>(a), nullptr);
    const auto again = window.findChildren<QLineEdit*>();
    EXPECT_TRUE(std::ranges::any_of(again, [](const QLineEdit* line) { return line->text() == "A (deleted)"; }));
}

TEST(Inspector, AWithheldTrackSaysThatItLostData)
{
    auto parts = importXml(trackerXml({massTrack("A")}, std::nullopt)).parts();
    parts.associations = model::Associations::Stale; // A withheld track lives only in a document without associations.
    for (auto& object : parts.objects)
    {
        object.binding.reset();
    }
    parts.objects.push_back({.role = model::Role::Track,
                             .className = "org.opensourcephysics.cabrillo.tracker.PointMass",
                             .value = std::make_shared<const model::TypedValue>(model::UnknownState{.label = "lost", .withheld = true})});
    const auto document = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(document.has_value()) << document.error().message;
    const auto rows = model::trackRows(*document);
    const auto lost = std::ranges::find(rows, true, &model::TrackRow::withheld);
    ASSERT_NE(lost, rows.end());
    motrack::InspectorPanel panel([](const motrack::TrackKey&, const model::SetField&) { return QString(); },
                                  [](model::FieldRefusal, const model::CommandValue&) { return QString(); });
    panel.showTrack(&*document, motrack::TrackKey{.track = lost->id}, document->object(lost->id), "lost", {});
    EXPECT_EQ(child<QLabel>(panel, "inspectorPreserved").text(), motrack::TrackListModel::readOnlyReason(true));
    EXPECT_EQ(child<QLineEdit>(panel, "inspectorClass").toolTip(), motrack::TrackListModel::readOnlyReason(true));
}

TEST(Inspector, NoTrackSelectedShowsWhatToDo)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "none.trk", {massTrack("A")}));
    auto& window = *bench.window;
    child<QAction>(window, "removePointMass").trigger();
    EXPECT_TRUE(child<QLabel>(window, "inspectorEmpty").isVisibleTo(&window));
    EXPECT_TRUE(child<QLabel>(window, "inspectorTitle").text().isEmpty());
    EXPECT_FALSE(child<QGroupBox>(window, "inspectorTrack").isVisibleTo(&window));
    EXPECT_EQ(window.findChild<QLineEdit*>("inspector.point-mass.name"), nullptr);
}

} // namespace
