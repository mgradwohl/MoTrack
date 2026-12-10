#include "damaged_projects.hpp"
#include "lost_data_text.hpp"
#include "main_window.hpp"
#include "missing_data.hpp"
#include "protected_originals.hpp"
#include "workspace_context.hpp"
#include "workspace_document.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QAction>
#include <QCryptographicHash>
#include <QFile>
#include <QLabel>
#include <QMessageBox>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <gtest/gtest.h>

#include <vector>

namespace
{

using motrack::LostDataText;
using motrack::MissingData;
using motrack::MissingKind;

QString fixture(const char* name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/" + name;
}

/// A native project saved from a Tracker fixture.
QString savedProject(const QTemporaryDir& temporary, const QString& name)
{
    auto input = motrack::prepareWorkspaceInput(fixture("linked-images/linked-images.trk"));
    auto document = input.document->document;
    const auto path = temporary.filePath(name);
    motrack::rebaseWorkspaceMedia(document, input.mediaProjectPath, path);
    motrack::writeWorkspaceDocument(path, document);
    return path;
}

/// A native project that cannot be opened: its panel lost its mass unit.
QString refusedProject(const QTemporaryDir& temporary, const QString& name)
{
    const auto path = savedProject(temporary, name);
    motrack::test::removeStoredField(path, "panel", "mass_unit");
    return path;
}

QByteArray digest(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

template <typename Window> QMessageBox* waitForBox(const Window& window, const char* name)
{
    QMessageBox* box = nullptr;
    (void)QTest::qWaitFor(
        [&]
        {
            box = window.template findChild<QMessageBox*>(name);
            return box != nullptr && box->isVisible();
        });
    return box;
}

MissingData record(std::string className, std::string name, const std::vector<MissingKind>& kinds)
{
    MissingData data{.className = std::move(className), .name = std::move(name)};
    for (const auto kind : kinds)
        data.fields.push_back({.id = "field", .kind = kind, .foundNow = true});
    return data;
}

} // namespace

TEST(LostDataText, EachRecordSaysWhoseDataItWasAndWhatItLostOnce)
{
    auto named = record("org.opensourcephysics.cabrillo.tracker.PointMass", "ball %1", {MissingKind::Marks, MissingKind::Mass});
    auto unnamed = record("org.opensourcephysics.cabrillo.tracker.TrackerPanel", "", {MissingKind::Units, MissingKind::Units});
    auto removed = record("org.opensourcephysics.cabrillo.tracker.Vector", "", {MissingKind::WholeObject});
    removed.removed = true;
    auto removedNamed = record("org.opensourcephysics.cabrillo.tracker.Vector", "v", {MissingKind::WholeObject});
    removedNamed.removed = true;
    auto member = record("org.opensourcephysics.cabrillo.tracker.ClipControl", "", {MissingKind::ClipTiming});
    member.archiveMember = "one/one.trk";
    const std::vector missing{named, unnamed, removed, removedNamed, member};
    const auto lines = LostDataText::lines(missing);
    ASSERT_EQ(lines.size(), 5);
    // A saved name is shown exactly as written, even with a placeholder in it.
    EXPECT_EQ(lines[0], "Track “ball %1”: its marks and its mass");
    EXPECT_EQ(lines[1], "TrackerPanel: the units");
    EXPECT_EQ(lines[2], "A deleted Vector: all of its data");
    EXPECT_EQ(lines[3], "Deleted track “v”: all of its data");
    EXPECT_EQ(lines[4], "one/one.trk: ClipControl: the clip settings");
}

TEST(LostDataText, EveryKindHasItsOwnText)
{
    QStringList texts;
    for (auto kind = static_cast<int>(MissingKind::WholeObject); kind <= static_cast<int>(MissingKind::ReferenceFrame); ++kind)
    {
        const auto text = LostDataText::kind(static_cast<MissingKind>(kind));
        EXPECT_FALSE(text.isEmpty());
        EXPECT_FALSE(texts.contains(text)) << text.toStdString();
        texts.push_back(text);
    }
}

TEST(DamagedProject, AWorkspaceSaysWhatARefusedProjectLostAndLeavesItsFileAlone)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = refusedProject(temporary, "refused.motrack");
    const auto before = digest(path);
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy failed(window.context().get(), &motrack::WorkspaceContext::inputFailed);
    ASSERT_TRUE(window.openProject(path));
    ASSERT_TRUE(QTest::qWaitFor([&] { return failed.count() == 1; }));
    const auto missing = failed.front().at(2).value<std::vector<MissingData>>();
    ASSERT_EQ(missing.size(), 1U);
    EXPECT_EQ(missing.front().fields.front().kind, MissingKind::Units);
    EXPECT_EQ(window.statusBar()->currentMessage(), "Could not open: " + LostDataText::refusedOpen());
    auto* box = waitForBox(window, "workspaceLostDataRefusal");
    ASSERT_NE(box, nullptr);
    EXPECT_TRUE(box->text().startsWith("refused.motrack could not be opened.\n")) << box->text().toStdString();
    EXPECT_EQ(box->informativeText(), "TrackerPanel: the units");
    box->accept();
    EXPECT_EQ(window.context()->session().sources().size(), 0U);
    EXPECT_EQ(digest(path), before);

    // Any other failure has no list and no box of its own.
    ASSERT_TRUE(window.openProject(temporary.filePath("absent.motrack")));
    ASSERT_TRUE(QTest::qWaitFor([&] { return failed.count() == 2; }));
    EXPECT_TRUE(failed.back().at(2).value<std::vector<MissingData>>().empty());
    EXPECT_EQ(window.findChild<QMessageBox*>("workspaceLostDataRefusal"), nullptr);
}

TEST(DamagedProject, ARequestedBatchListsARefusedProjectWithItsOtherProblems)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = refusedProject(temporary, "refused.motrack");
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy finished(&window, &motrack::WorkspaceWindow::filesOpened);
    window.openFiles({.files = QStringList{path}, .remote = {}});
    ASSERT_TRUE(QTest::qWaitFor([&] { return finished.count() == 1; }));
    const auto problems = finished.front().at(0).toStringList();
    ASSERT_EQ(problems.size(), 1);
    EXPECT_TRUE(problems.front().contains(LostDataText::refusedOpen())) << problems.front().toStdString();
    EXPECT_TRUE(problems.front().endsWith("TrackerPanel: the units")) << problems.front().toStdString();
    EXPECT_EQ(window.findChild<QMessageBox*>("workspaceLostDataRefusal"), nullptr);

    // A file chosen in the menu reports alone.
    window.openChosenFile(path, motrack::LaunchFileKind::Project);
    auto* box = waitForBox(window, "workspaceLostDataRefusal");
    ASSERT_NE(box, nullptr);
    EXPECT_EQ(box->informativeText(), "TrackerPanel: the units");
    box->accept();
}

TEST(DamagedProject, AStandaloneWindowSaysWhatARefusedProjectLost)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = refusedProject(temporary, "refused.motrack");
    for (const bool background : {false, true})
    {
        SCOPED_TRACE(background ? "opened on a worker" : "loaded");
        motrack::MainWindow window;
        window.show();
        if (background)
            window.openProject(path);
        else
            EXPECT_FALSE(window.loadProject(path));
        auto* box = waitForBox(window, "lostDataRefusal");
        ASSERT_NE(box, nullptr);
        EXPECT_EQ(box->text(), LostDataText::refusedOpen());
        EXPECT_EQ(box->informativeText(), "TrackerPanel: the units");
        EXPECT_TRUE(window.statusBar()->currentMessage().endsWith(LostDataText::refusedOpen()));
        box->accept();
    }
}

TEST(DamagedProject, AnOpenedProjectWithDamageSaysSoAndExplainsWhenAsked)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto lost = savedProject(temporary, "lost.motrack");
    motrack::test::removeStoredField(lost, "point-mass", "mass");
    const auto changed = savedProject(temporary, "changed.motrack");
    motrack::test::breakChecksum(changed);
    const auto whole = savedProject(temporary, "whole.motrack");

    motrack::MainWindow window;
    window.show();
    auto& notice = *window.findChild<QLabel*>("sourceNotice");
    auto& show = *window.findChild<QToolButton*>("showLostData");
    auto& saveTracker = *window.findChild<QAction*>("saveTrackerProject");
    auto& exportArchive = *window.findChild<QAction*>("exportTrackerArchive");
    const auto summary = [&]
    {
        show.click();
        auto* box = waitForBox(window, "lostDataSummary");
        if (box == nullptr)
            return QString{};
        EXPECT_EQ(box->text(), notice.text());
        const auto text = box->informativeText();
        box->accept();
        EXPECT_TRUE(QTest::qWaitFor([&] { return window.findChild<QMessageBox*>("lostDataSummary") == nullptr; }));
        return text;
    };

    ASSERT_TRUE(window.loadProject(lost));
    EXPECT_TRUE(notice.isVisible());
    EXPECT_EQ(notice.text(), "Some of this project's saved data was lost. Tracker export is unavailable.");
    EXPECT_TRUE(show.isVisible());
    EXPECT_FALSE(saveTracker.isEnabled());
    EXPECT_FALSE(exportArchive.isEnabled()); // Refused before its file dialog, as Save Tracker project is.
    auto text = summary();
    EXPECT_TRUE(text.startsWith("What was lost:\nTrack “image mass”: its mass")) << text.toStdString();
    EXPECT_TRUE(text.contains("1 track(s) with lost data are hidden")) << text.toStdString();
    EXPECT_TRUE(text.contains("Save asks for a new name.")) << text.toStdString(); // This open found the damage.
    EXPECT_TRUE(text.endsWith("MoTrack cannot restore lost data.")) << text.toStdString();
    EXPECT_FALSE(text.contains("checksum")) << text.toStdString();

    // A summary left open shows the project that is open now.
    show.click();
    auto* open = waitForBox(window, "lostDataSummary");
    ASSERT_NE(open, nullptr);
    ASSERT_TRUE(window.loadProject(changed));
    show.click();
    EXPECT_EQ(open->text(), notice.text());
    EXPECT_FALSE(open->informativeText().contains("What was lost")) << open->informativeText().toStdString();
    open->accept();
    EXPECT_TRUE(QTest::qWaitFor([&] { return window.findChild<QMessageBox*>("lostDataSummary") == nullptr; }));
    EXPECT_EQ(notice.text(), "This project's file was changed outside MoTrack, so its values may be wrong. Tracker export is unavailable.");
    text = summary();
    EXPECT_TRUE(text.startsWith("The file's checksum does not match its contents")) << text.toStdString();
    EXPECT_FALSE(text.contains("What was lost")) << text.toStdString();

    // Opening an undamaged project takes the notice and the button away.
    ASSERT_TRUE(window.loadProject(whole));
    EXPECT_TRUE(window.saveMeasurements(temporary.filePath("whole.csv")));
    EXPECT_EQ(window.statusBar()->currentMessage(), "Measurements exported.");
    EXPECT_FALSE(notice.isVisible());
    EXPECT_FALSE(show.isVisible());
    EXPECT_TRUE(saveTracker.isEnabled());
    EXPECT_TRUE(exportArchive.isEnabled());
}

TEST(DamagedProject, AWorkspaceTabShowsTheSameNotice)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto lost = savedProject(temporary, "lost.motrack");
    motrack::test::removeStoredField(lost, "point-mass", "mass");
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    ASSERT_TRUE(window.openProject(lost));
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    const auto buttons = window.findChildren<QToolButton*>("showLostData");
    ASSERT_EQ(buttons.size(), 1);
    EXPECT_TRUE(QTest::qWaitFor([&] { return buttons.front()->isVisible(); }));
    const auto* notice = window.findChild<QLabel*>("sourceNotice");
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(notice->text(), "Some of this project's saved data was lost. Tracker export is unavailable.");
}

TEST(DamagedProject, SavesNeverReplaceTheProtectedOriginalAndTrackerExportIsRefused)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto lost = savedProject(temporary, "lost.motrack");
    motrack::test::removeStoredField(lost, "point-mass", "mass");
    const auto copy = temporary.filePath("copy.motrack");
    ASSERT_TRUE(QFile::copy(lost, copy));
    const auto original = digest(lost);
    motrack::MainWindow window;
    window.show();
    ASSERT_TRUE(window.loadProject(lost));
    const auto status = [&]
    {
        return window.statusBar()->currentMessage();
    };

    EXPECT_FALSE(window.saveWorkspace(lost));
    EXPECT_EQ(status(), LostDataText::refusedDestination(motrack::DestinationCheck::Protected, lost));
    EXPECT_TRUE(status().startsWith("lost.motrack was not saved: it is the file of an open project")) << status().toStdString();
    EXPECT_FALSE(window.saveWorkspace(copy));
    EXPECT_EQ(status(), LostDataText::refusedDestination(motrack::DestinationCheck::SameContents, copy));
    EXPECT_EQ(digest(lost), original);
    EXPECT_EQ(digest(copy), original);

    const auto tracker = temporary.filePath("export.trk");
    EXPECT_FALSE(window.saveTrackerProject(tracker));
    EXPECT_EQ(status(), LostDataText::damagedExport());
    EXPECT_FALSE(QFile::exists(tracker));
    const auto archive = temporary.filePath("export.trz");
    EXPECT_FALSE(window.exportTrackerArchive(archive));
    EXPECT_EQ(status(), LostDataText::damagedExport());
    EXPECT_FALSE(QFile::exists(archive));

    // Measurements are not written over the original either, and a CSV file says nothing about hidden tracks, so the
    // window does.
    EXPECT_FALSE(window.saveMeasurements(lost));
    EXPECT_EQ(status(), LostDataText::refusedDestination(motrack::DestinationCheck::Protected, lost));
    const auto csv = temporary.filePath("marks.csv");
    EXPECT_TRUE(window.saveMeasurements(csv));
    EXPECT_EQ(status(), "Measurements exported. 1 track(s) with lost data were not included.");
    EXPECT_TRUE(QFile::exists(csv));

    // A new name keeps what is left, and the loss stays listed.
    const auto kept = temporary.filePath("kept.motrack");
    EXPECT_TRUE(window.saveWorkspace(kept));
    // Save now writes there, so the summary no longer says that it asks for a name; the original stays protected.
    window.findChild<QToolButton*>("showLostData")->click();
    auto* box = waitForBox(window, "lostDataSummary");
    ASSERT_NE(box, nullptr);
    EXPECT_TRUE(box->informativeText().contains("MoTrack keeps the original file, lost.motrack, unchanged"))
        << box->informativeText().toStdString();
    EXPECT_FALSE(box->informativeText().contains("Save asks for a new name.")) << box->informativeText().toStdString();
    box->accept();
    EXPECT_FALSE(motrack::readWorkspaceDocument(kept).missingData.empty());
    EXPECT_EQ(digest(lost), original);
}

TEST(LostDataText, EveryDestinationRefusalNamesTheFileAndAnotherWay)
{
    using motrack::DestinationCheck;
    QStringList texts;
    for (const auto reason :
         {DestinationCheck::Reading, DestinationCheck::Unknown, DestinationCheck::SameContents, DestinationCheck::Protected})
    {
        const auto text = LostDataText::refusedDestination(reason, "C:/folder/a %1.motrack");
        EXPECT_TRUE(text.startsWith("a %1.motrack was not saved: ")) << text.toStdString();
        EXPECT_FALSE(texts.contains(text));
        texts.push_back(text);
    }
    motrack::PairedSaveResult result;
    EXPECT_TRUE(LostDataText::pairedRefusal(result).isEmpty());
    result.refusal = DestinationCheck::Unknown;
    result.refusedPath = "b.motrack";
    EXPECT_EQ(LostDataText::pairedRefusal(result), LostDataText::refusedDestination(DestinationCheck::Unknown, "b.motrack"));
    result.damaged = true;
    EXPECT_EQ(LostDataText::pairedRefusal(result), LostDataText::damagedExport());
}

TEST(LostDataText, AnUndamagedMemberOfADamagedArchiveSaysThatItsFileIsKept)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("group.motrack");
    {
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write("kept"), 4);
    }
    motrack::WorkspaceDocument member;
    EXPECT_TRUE(LostDataText::notice(member).isEmpty());
    // Every member of a group shares the protection that one damaged member gives the file (archive_group.cpp).
    member.protectedOriginal = motrack::protectOriginal(path);
    ASSERT_FALSE(motrack::hasDamage(member));
    EXPECT_EQ(LostDataText::notice(member),
              "Another experiment in this project's original file lost data, so MoTrack keeps that file unchanged. Tracker export "
              "is unavailable.");
    EXPECT_FALSE(LostDataText::summary(member, false).front().contains("Save asks"));
    const auto summary = LostDataText::summary(member, true);
    ASSERT_EQ(summary.size(), 2);
    EXPECT_TRUE(summary.front().endsWith("Save asks for a new name.")) << summary.front().toStdString();
}
