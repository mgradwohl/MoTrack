#include "archive_fixture.hpp"
#include "inspector_input.hpp"
#include "main_window.hpp"
#include "reduced_documents.hpp"
#include "save_dialogs.hpp"
#include "track_identity.hpp"
#include "tracker_archive.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QSlider>
#include <QStatusBar>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QWindow>
#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <limits>
#include <stdexcept>

namespace
{

QString fixture(const char* name = "linked-images/linked-images.trk")
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/" + name;
}

QString nativeCopy(const QTemporaryDir& temporary, const QString& name)
{
    auto input = motrack::prepareWorkspaceInput(fixture());
    auto document = input.document->document;
    const auto path = temporary.filePath(name + ".motrack");
    motrack::rebaseWorkspaceMedia(document, input.mediaProjectPath, path);
    motrack::writeWorkspaceDocument(path, document);
    return path;
}

bool openProject(motrack::WorkspaceWindow& window, const QString& path)
{
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    return window.openProject(path).has_value() && QTest::qWaitFor([&] { return opened.count() == 1; });
}

QUuid currentDocument(const motrack::WorkspaceWindow& window)
{
    if (const auto document = window.currentDocument())
        return *document;
    throw std::runtime_error("Expected a selected experiment.");
}

QTabWidget* tabs(motrack::WorkspaceWindow& window)
{
    return window.findChild<QTabWidget*>("experimentTabs");
}

motrack::MainWindow* editor(motrack::WorkspaceWindow& window)
{
    return static_cast<motrack::MainWindow*>(tabs(window)->currentWidget());
}

bool editMass(motrack::WorkspaceWindow& window, double mass)
{
    auto* view = editor(window);
    return view != nullptr && motrack::test::editMass(*view, mass);
}

// Respond to real modal controls; keep a bounded fallback if an unexpected dialog is shown.
class CloseChoices
{
  public:
    explicit CloseChoices(std::vector<QMessageBox::StandardButton> choices) : m_Choices(std::move(choices))
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         [&]
                         {
                             auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                             if (dialog && dialog->objectName() == "changedFileQuestion")
                             {
                                 ++changedFiles;
                                 dialog->button(QMessageBox::Cancel)->click();
                             }
                             else if (dialog && dialog->objectName() == "workspaceCloseQuestion")
                             {
                                 const auto choice = m_Next < m_Choices.size() ? m_Choices[m_Next++] : QMessageBox::Cancel;
                                 dialog->button(choice)->click();
                             }
                         });
        m_Timer.start(1);
        m_Timeout.setSingleShot(true);
        QObject::connect(&m_Timeout,
                         &QTimer::timeout,
                         []
                         {
                             if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                                 dialog->reject();
                         });
        m_Timeout.start(3000);
    }
    [[nodiscard]] std::size_t count() const
    {
        return m_Next;
    }
    int changedFiles = 0; ///< Questions about a changed file. The answer is always Cancel.

  private:
    QTimer m_Timer;
    QTimer m_Timeout;
    std::vector<QMessageBox::StandardButton> m_Choices;
    std::size_t m_Next = 0;
};

TEST(WorkspaceShell, TabsKeepPlayheadsHistoriesMenusAndKeyboardEditsIndependent)
{
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "one")));
    const auto first = currentDocument(window);
    auto* firstView = editor(window);
    const auto original = motrack::test::reduced(window.context()->session().project(first)).pointMasses.front().mass;
    ASSERT_TRUE(editMass(window, 7));
    firstView->findChild<QSlider*>("stepSlider")->setValue(2);
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "two")));
    const auto second = currentDocument(window);
    auto* secondView = editor(window);
    ASSERT_NE(firstView, secondView);
    ASSERT_TRUE(editMass(window, 9));
    secondView->findChild<QSlider*>("stepSlider")->setValue(1);
    ASSERT_EQ(tabs(window)->count(), 2);
    tabs(window)->setCurrentIndex(0);
    EXPECT_EQ(window.currentDocument(), first);
    EXPECT_EQ(firstView->findChild<QSlider*>("stepSlider")->value(), 2);
    EXPECT_EQ(secondView->findChild<QSlider*>("stepSlider")->value(), 1);
    window.activateWindow();
    firstView->findChild<QSlider*>("stepSlider")->setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return window.isActiveWindow(); }));
    const auto sendShortcut = [firstView](QKeySequence::StandardKey standard)
    {
        const QKeySequence sequence(standard);
        auto* slider = firstView->findChild<QSlider*>("stepSlider");
        // Undo/Redo retain this window-owned slider across both events. Avoid QtTest keyClick's
        // QPointer destruction path, which Linux Clang misidentifies as a double free.
        for (int i = 0; i < sequence.count(); ++i)
        {
            QTest::keyPress(slider, sequence[i].key(), sequence[i].keyboardModifiers());
            QTest::keyRelease(slider, sequence[i].key(), sequence[i].keyboardModifiers());
        }
    };
    sendShortcut(QKeySequence::Undo);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(window.context()->session().project(first)).pointMasses.front().mass, original);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(window.context()->session().project(second)).pointMasses.front().mass, 9);
    sendShortcut(QKeySequence::Redo);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(window.context()->session().project(first)).pointMasses.front().mass, 7);
    tabs(window)->tabBar()->moveTab(0, 1);
    EXPECT_EQ(window.context()->session().tabs(), (std::vector<QUuid>{second, first}));
    EXPECT_EQ(window.currentDocument(), first);
    EXPECT_FALSE(firstView->findChild<QAction*>("openProject")->isVisible());
    EXPECT_TRUE(window.menuBar()->actions().contains(firstView->menuBar()->actions().front()));
    ASSERT_TRUE(window.saveAll());
    EXPECT_FALSE(window.context()->session().isModified(window.context()->session().sourceId(first)));
    EXPECT_FALSE(window.context()->session().isModified(window.context()->session().sourceId(second)));
    EXPECT_DOUBLE_EQ(
        motrack::test::reduced(motrack::readWorkspaceDocument(temporary.filePath("one.motrack")).project).pointMasses.front().mass, 7);
    EXPECT_DOUBLE_EQ(
        motrack::test::reduced(motrack::readWorkspaceDocument(temporary.filePath("two.motrack")).project).pointMasses.front().mass, 9);
}

TEST(WorkspaceShell, ArchiveTabsAreLazyAndHiddenEditsSaveOnceWithTheWholeSource)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("group.trz");
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), path));
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    ASSERT_EQ(tabs(window)->count(), 2);
    // Only the selected experiment has an editor; unopened members remain part of every save.
    EXPECT_EQ(window.findChildren<QSlider*>("stepSlider").size(), 1);
    const auto source = window.context()->session().sources().front();
    const auto documents = window.context()->session().sourceDocuments(source);
    ASSERT_TRUE(window.showDocument(documents[0]));
    ASSERT_TRUE(editMass(window, 7));
    ASSERT_TRUE(window.showDocument(documents[1]));
    ASSERT_TRUE(editMass(window, 9));
    ASSERT_TRUE(window.hideDocument(documents[0]));
    ASSERT_TRUE(window.hideDocument(documents[1]));
    EXPECT_EQ(tabs(window)->count(), 0);
    EXPECT_FALSE(window.currentDocument());
    EXPECT_TRUE(window.context()->session().isModified(source));
    const auto fileBytes = [&path]
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    const auto original = fileBytes();
    {
        const motrack::test::AcceptOfferedNames names;
        ASSERT_TRUE(window.saveAll());
        EXPECT_EQ(names.names, QStringList{"group.motrack"}); // Once for the whole source.
    }
    EXPECT_EQ(fileBytes(), original); // Save never changes the opened Tracker file (#469).
    EXPECT_TRUE(window.context()->session().tabs().empty());
    EXPECT_FALSE(window.context()->session().isModified(source));
    const auto saved = motrack::readArchiveGroup(temporary.filePath("group.motrack"));
    ASSERT_EQ(saved.members.size(), 2u);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.members[0].document.project).pointMasses.front().mass, 7);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.members[1].document.project).pointMasses.front().mass, 9);
    auto* menu = window.findChild<QMenu*>("workspaceExperimentsMenu");
    ASSERT_NE(menu, nullptr);
    Q_EMIT menu->aboutToShow();
    ASSERT_EQ(menu->actions().size(), 2);
    menu->actions().front()->trigger();
    EXPECT_EQ(window.currentDocument(), documents[0]);
    editor(window)->findChild<QAction*>("undoEdit")->trigger();
    EXPECT_TRUE(window.context()->session().isModified(source));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(window.context()->session().project(documents[1])).pointMasses.front().mass, 9);
    EXPECT_FALSE(window.hideDocument(documents[1]));
}

TEST(WorkspaceShell, ReportsStepsSavedWithoutAPosition)
{
    // Tracker shows no mark for these steps; MoTrack says how many it ignored (#229).
    QTemporaryDir temporary;
    QFile original(fixture());
    ASSERT_TRUE(original.open(QIODevice::ReadOnly));
    auto bytes = original.readAll();
    const QByteArray y(R"(<property name="y" type="double">16.0</property>)");
    ASSERT_TRUE(bytes.contains(y));
    bytes.replace(y, R"(<property name="y" type="double">NaN</property>)");
    ASSERT_TRUE(QDir(temporary.path()).mkdir("images"));
    for (int frame = 0; frame < 4; ++frame)
    {
        const auto image = QString("images/frame%1.png").arg(frame);
        ASSERT_TRUE(QFile::copy(fixture("linked-images/") + image, temporary.filePath(image)));
    }
    const auto path = temporary.filePath("nan-step.trk");
    QFile copy(path);
    ASSERT_TRUE(copy.open(QIODevice::WriteOnly) && copy.write(bytes) == bytes.size());
    copy.close();
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    const auto opened = window.statusBar()->currentMessage();
    EXPECT_TRUE(opened.contains("1 saved step(s) without a position were ignored.")) << opened.toStdString();
}

TEST(WorkspaceShell, ReportsSkippedArchiveMembersOnOpenAndTheirOmissionOnSave)
{
    QTemporaryDir temporary;
    const auto directory = fixture("linked-images");
    const auto image = [&](int frame)
    {
        QFile file(QString("%1/images/frame%2.png").arg(directory).arg(frame));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    QFile project(fixture());
    ASSERT_TRUE(project.open(QIODevice::ReadOnly));
    std::vector<motrack::test::ArchiveEntry> members{{.name = "experiment.trk", .bytes = project.readAll()},
                                                     {.name = "images/frame0.png", .bytes = image(0)},
                                                     {.name = "images/frame1.png", .bytes = image(1)},
                                                     {.name = "images/frame2.png", .bytes = image(2)},
                                                     {.name = "images/frame3.png", .bytes = image(3)},
                                                     {.name = "videos/a.mp4", .bytes = motrack::test::duplicateMovieBytes()},
                                                     {.name = "broken.trk", .bytes = "invalid xml"},
                                                     {.name = "also-broken.trk", .bytes = "invalid xml"}};
    for (auto& unsafe : motrack::test::unsafeTrackerExportMembers())
        members.push_back(std::move(unsafe));
    const auto path = temporary.filePath("library.trz");
    ASSERT_TRUE(motrack::test::writeArchive(path, members));
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    ASSERT_EQ(tabs(window)->count(), 1);
    const auto opened = window.statusBar()->currentMessage();
    EXPECT_TRUE(opened.contains("4 archive member(s) with unsafe names were not extracted")) << opened.toStdString();
    EXPECT_TRUE(opened.contains("omits 1 duplicate copy(ies)")) << opened.toStdString();
    EXPECT_TRUE(opened.contains("keep the other 3 unchanged; their names may show the author's folder or user names"))
        << opened.toStdString();
    // One name and a count, never the whole list; the Experiments menu keeps each failed project.
    EXPECT_TRUE(opened.contains("Could not read also-broken.trk and 1 other Tracker project(s)")) << opened.toStdString();
    auto* menu = window.findChild<QMenu*>("workspaceExperimentsMenu");
    ASSERT_NE(menu, nullptr);
    Q_EMIT menu->aboutToShow();
    QAction* failed = nullptr;
    for (auto* action : menu->actions())
        if (action->text().contains("broken.trk (could not be read)") && !action->text().contains("also-"))
            failed = action;
    ASSERT_NE(failed, nullptr);
    EXPECT_EQ(menu->actions().size(), 3);
    EXPECT_FALSE(failed->toolTip().isEmpty());
    failed->trigger();
    EXPECT_TRUE(window.statusBar()->currentMessage().startsWith("Could not read broken.trk: "))
        << window.statusBar()->currentMessage().toStdString();

    // Only a Tracker archive leaves members out, so Save Tracker project says so (#469).
    ASSERT_TRUE(editMass(window, 7));
    const motrack::test::AcceptOfferedNames names;
    editor(window)->findChild<QAction*>("saveTrackerProject")->trigger();
    EXPECT_EQ(names.names, QStringList{"library (2).trz"});
    const auto saved = editor(window)->statusBar()->currentMessage();
    EXPECT_TRUE(saved.contains("omits 1 duplicate member(s) with unsafe names")) << saved.toStdString();
    EXPECT_TRUE(saved.contains("keeps 3 unextracted member(s)")) << saved.toStdString();
    const auto archive = motrack::TrackerArchive::open(temporary.filePath("library (2).trz"));
    EXPECT_EQ(archive.skippedMembers(),
              (QStringList{"C:/Users/x/AppData/Local/Temp/tracker1/html/experiment_info.html", "html/Icon\r", "images/Icon\r"}));
    EXPECT_EQ(archive.projects(), (QStringList{"also-broken.trk", "broken.trk", "experiment.trk"}));
    EXPECT_DOUBLE_EQ(
        motrack::test::reduced(motrack::importTrackerDocument(archive.projectPath("experiment.trk")).project).pointMasses.front().mass, 7);
    EXPECT_TRUE(window.isWindowModified() || window.context()->session().isModified(window.context()->session().sources().front()));
    // Save All from a hidden experiment reports the result of its temporary editor in this window.
    ASSERT_TRUE(window.hideDocument(currentDocument(window)));
    ASSERT_TRUE(window.saveAll());
    EXPECT_EQ(names.names.back(), "library.motrack");
    EXPECT_EQ(window.statusBar()->currentMessage(), "Project saved.");
    // Closing the project removes its failed entries from the menu.
    ASSERT_TRUE(window.closeSource(window.context()->session().sources().front()));
    Q_EMIT menu->aboutToShow();
    EXPECT_TRUE(menu->actions().isEmpty());
}

/// A name that every file system allows.
constexpr auto WRITTEN = "a &lt;b&gt;  c";

/// What a tooltip with this text shows.
QString shownToolTip(const QString& text)
{
    if (!Qt::mightBeRichText(text))
        return text;
    QTextDocument document;
    document.setHtml(text);
    // Qt writes each space that it must keep as one that does not break.
    return document.toPlainText().replace(QChar::Nbsp, ' ');
}

/// Checks that every text of a message box is shown exactly as written, the list below the main text included.
void expectShownAsWritten(const QMessageBox& box, int texts)
{
    int shown = 0;
    for (const auto* label : box.findChildren<QLabel*>())
    {
        if (label->text().isEmpty())
            continue;
        EXPECT_EQ(label->textFormat(), Qt::PlainText) << label->text().toStdString();
        ++shown;
    }
    EXPECT_EQ(shown, texts);
}

/// Cancels the message box that opens while `run` runs, after checking that it shows its text exactly as written.
/// Returns the text.
QString cancelledQuestion(const std::function<void()>& run)
{
    QString text;
    QTimer timer;
    QObject::connect(&timer,
                     &QTimer::timeout,
                     &timer,
                     [&]
                     {
                         if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                         {
                             if (const auto* box = qobject_cast<QMessageBox*>(dialog))
                             {
                                 text = box->text();
                                 expectShownAsWritten(*box, 1);
                             }
                             dialog->reject();
                         }
                     });
    timer.start(1);
    run();
    return text;
}

TEST(WorkspaceShell, ShowsTextFromFilesExactlyAsWritten)
{
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, WRITTEN)));
    const auto source = window.context()->session().sources().front();
    const auto path = window.context()->session().sourcePath(source);
    ASSERT_TRUE(path.contains(WRITTEN));
    EXPECT_EQ(shownToolTip(tabs(window)->tabToolTip(0)), path);
    const auto* notice = editor(window)->findChild<QLabel*>("sourceNotice");
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(notice->textFormat(), Qt::PlainText);

    // The reason in the menu, as written by the reader of a project that could not be opened.
    auto* menu = window.findChild<QMenu*>("workspaceExperimentsMenu");
    ASSERT_NE(menu, nullptr);
    for (const auto* written : {"Plain reason.", "<b>bold</b> & &amp;", "two  spaces\n<i>and</i> a line", "&lt;"})
    {
        SCOPED_TRACE(written);
        const auto reason = QString::fromUtf8(written);
        Q_EMIT window.context()->inputOpened(QUuid::createUuid(), source, {}, {{.member = "broken.trk", .reason = reason}});
        Q_EMIT menu->aboutToShow();
        ASSERT_FALSE(menu->actions().isEmpty());
        EXPECT_EQ(shownToolTip(menu->actions().back()->toolTip()), reason);
    }

    // A tabset lists what it cannot include, here the only project.
    EXPECT_FALSE(window.saveTabset(temporary.filePath("tabs.trk")));
    auto* problems = window.findChild<QMessageBox*>("workspaceTabsetProblems");
    ASSERT_NE(problems, nullptr);
    EXPECT_TRUE(problems->informativeText().contains(WRITTEN)) << problems->informativeText().toStdString();
    expectShownAsWritten(*problems, 2);
    problems->accept();

    // So do files that cannot be opened.
    QSignalSpy opened(&window, &motrack::WorkspaceWindow::filesOpened);
    window.openFiles({.files = {temporary.filePath(QString("missing ") + WRITTEN + ".trk")}});
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    problems = window.findChild<QMessageBox*>("workspaceRequestedFileProblems");
    ASSERT_NE(problems, nullptr);
    EXPECT_TRUE(problems->informativeText().contains(WRITTEN)) << problems->informativeText().toStdString();
    expectShownAsWritten(*problems, 2);
    problems->accept();

    ASSERT_TRUE(editMass(window, 7));
    const auto question = cancelledQuestion([&] { EXPECT_FALSE(window.closeSource(source)); });
    EXPECT_TRUE(question.contains(WRITTEN)) << question.toStdString();
}

TEST(WorkspaceShell, NamesWithAmpersandsAndUnsavedMarksAreShownAsWrittenWithoutShortcuts)
{
    // Qt reads '&' in tab and menu text as a shortcut mark, and "[*]" in a window title as the unsaved-changes mark
    // (#458). Windows file names cannot contain '*', so there the title is checked with '&' only.
#ifdef _WIN32
    const QString name = "Lab A & C&D";
#else
    const QString name = "Lab A & C&D [*]";
#endif
    const auto file = name + ".motrack";
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, name)));
    const auto escaped = QString(file).replace('&', "&&");

    EXPECT_EQ(tabs(window)->tabText(0), escaped);
    EXPECT_TRUE(QKeySequence::mnemonic(tabs(window)->tabText(0)).isEmpty());
    ASSERT_NE(window.windowHandle(), nullptr);
    EXPECT_EQ(window.windowHandle()->title(), file + QString::fromUtf8(" — MoTrack"));

    auto* menu = window.findChild<QMenu*>("workspaceExperimentsMenu");
    ASSERT_NE(menu, nullptr);
    const auto source = window.context()->session().sources().front();
    Q_EMIT window.context()->inputOpened(QUuid::createUuid(), source, {}, {{.member = "x&&y&z.trk", .reason = "Broken."}});
    Q_EMIT menu->aboutToShow();
    ASSERT_EQ(menu->actions().size(), 2);
    EXPECT_EQ(menu->actions().front()->text(), escaped);
    EXPECT_EQ(menu->actions().back()->text(), escaped + QString::fromUtf8(" — x&&&&y&&z.trk (could not be read)"));
    for (const auto* action : menu->actions())
        EXPECT_TRUE(QKeySequence::mnemonic(action->text()).isEmpty()) << action->text().toStdString();

    // An edit adds the unsaved mark after the name; the name itself stays as written.
    ASSERT_TRUE(editMass(window, 7));
    EXPECT_TRUE(QTest::qWaitFor([&] { return tabs(window)->tabText(0) == escaped + " *"; })) << tabs(window)->tabText(0).toStdString();
    EXPECT_TRUE(window.windowHandle()->title().startsWith(file)) << window.windowHandle()->title().toStdString();
}

TEST(WorkspaceShell, AQuestionOfAnEditorShowsItsTextExactlyAsWritten)
{
    QTemporaryDir temporary;
    motrack::MainWindow window;
    window.show();
    ASSERT_TRUE(window.loadProject(nativeCopy(temporary, WRITTEN)));
    auto* create = window.findChild<QAction*>("newPointMass");
    ASSERT_NE(create, nullptr);
    create->trigger();
    ASSERT_TRUE(window.isWindowModified());
    EXPECT_FALSE(cancelledQuestion([&] { EXPECT_FALSE(window.close()); }).isEmpty());
}

TEST(WorkspaceShell, CloseProjectCancelSaveAndDiscardIncludeHiddenMembers)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("group.trz");
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), path));
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    const auto source = window.context()->session().sources().front();
    const auto documents = window.context()->session().sourceDocuments(source);
    ASSERT_TRUE(window.showDocument(documents[0]));
    ASSERT_TRUE(editMass(window, 11));
    ASSERT_TRUE(window.hideDocument(documents[0]));
    {
        CloseChoices choices({QMessageBox::Cancel});
        EXPECT_FALSE(window.closeSource(source));
        EXPECT_EQ(choices.count(), 1u);
    }
    EXPECT_EQ(window.context()->session().sourceDocuments(source), documents);
    {
        CloseChoices choices({QMessageBox::Save});
        const motrack::test::AcceptOfferedNames names; // It has no .motrack file yet.
        EXPECT_TRUE(window.closeSource(source));
        EXPECT_EQ(choices.count(), 1u);
        EXPECT_EQ(names.names, QStringList{"group.motrack"});
    }
    EXPECT_TRUE(window.context()->session().sources().empty());
    EXPECT_EQ(tabs(window)->count(), 0);
    const auto saved = motrack::readArchiveGroup(temporary.filePath("group.motrack"));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.members[0].document.project).pointMasses.front().mass, 11);
    ASSERT_TRUE(openProject(window, temporary.filePath("group.motrack")));
    const auto again = window.context()->session().sources().front();
    ASSERT_TRUE(editMass(window, 19));
    {
        CloseChoices choices({QMessageBox::Discard});
        EXPECT_TRUE(window.closeSource(again));
    }
    EXPECT_EQ(motrack::test::reduced(motrack::readArchiveGroup(temporary.filePath("group.motrack")).members[0].document.project),
              motrack::test::reduced(saved.members[0].document.project));
}

TEST(WorkspaceShell, CancelingWholeWindowCloseKeepsPreviouslyApprovedSourcesAndHiddenRecords)
{
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "one")));
    const auto first = currentDocument(window);
    ASSERT_TRUE(editMass(window, 7));
    ASSERT_TRUE(window.hideDocument(first));
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "two")));
    ASSERT_TRUE(editMass(window, 9));
    const auto sources = window.context()->session().sources();
    {
        CloseChoices choices({QMessageBox::Discard, QMessageBox::Cancel});
        EXPECT_FALSE(window.close());
        EXPECT_EQ(choices.count(), 2u);
    }
    EXPECT_EQ(window.context()->session().sources(), sources);
    EXPECT_TRUE(window.context()->session().isModified(sources[0]));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(window.context()->session().project(first)).pointMasses.front().mass, 7);
    {
        CloseChoices choices({QMessageBox::Discard, QMessageBox::Save});
        EXPECT_TRUE(window.close());
        EXPECT_EQ(choices.count(), 2u);
    }
    EXPECT_TRUE(window.context()->session().sources().empty());
    EXPECT_DOUBLE_EQ(
        motrack::test::reduced(motrack::readWorkspaceDocument(temporary.filePath("two.motrack")).project).pointMasses.front().mass, 9);
}

TEST(WorkspaceShell, PendingSaveRefusesCloseAndSaveFailureRetainsEverySource)
{
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "one")));
    const auto document = currentDocument(window);
    auto& model = window.context()->session();
    const auto source = model.sourceId(document);
    auto pending = model.beginSave(document);
    if (!pending)
        FAIL() << "Expected a pending save slot.";
    EXPECT_FALSE(window.closeSource(source));
    EXPECT_FALSE(window.close());
    EXPECT_EQ(tabs(window)->count(), 1);
    (void)model.completeSave(*pending, {}, {});
    ASSERT_TRUE(editMass(window, 8));
    // A directory at the destination is a real failed save, without modifying permissions.
    ASSERT_TRUE(QFile::remove(temporary.filePath("one.motrack")));
    ASSERT_TRUE(QDir().mkdir(temporary.filePath("one.motrack")));
    {
        const CloseChoices choices({});
        EXPECT_FALSE(window.saveAll());
        EXPECT_EQ(choices.changedFiles, 1);
    }
    EXPECT_TRUE(model.isModified(source));
    EXPECT_EQ(tabs(window)->count(), 1);
    {
        CloseChoices choices({QMessageBox::Save});
        EXPECT_FALSE(window.closeSource(source));
        EXPECT_EQ(choices.changedFiles, 1);
    }
    EXPECT_EQ(model.sources().size(), 1u);
}

TEST(WorkspaceShell, RawImagesAndMoviesOpenWithoutBecomingSaveDestinations)
{
    QTemporaryDir temporary;
    const auto image = temporary.filePath(QString::fromUtf8("frame-測定.png"));
    QImage pixels(16, 12, QImage::Format_RGB32);
    pixels.fill(Qt::green);
    ASSERT_TRUE(pixels.save(image));
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    ASSERT_TRUE(window.openImages({image, image}, 25));
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    const auto images = currentDocument(window);
    auto& model = window.context()->session();
    EXPECT_EQ(motrack::test::reduced(model.project(images)).clip.frameDurationMs, 40);
    EXPECT_EQ(motrack::test::reduced(model.project(images)).clip.stepCount, 2);
    EXPECT_TRUE(model.nativeSavePath(model.sourceId(images)).isEmpty());
    EXPECT_TRUE(model.standardSavePath(model.sourceId(images)).isEmpty());
    ASSERT_TRUE(window.openMovie(fixture("linked-mov/constant-rate.mov")));
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 2; }));
    const auto movie = currentDocument(window);
    EXPECT_TRUE(model.document(movie).movie);
    EXPECT_TRUE(model.document(movie).useDisplayOrientation);
    EXPECT_FALSE(model.document(movie).alignMovieToClip);
    EXPECT_EQ(model.document(movie).movieFrameTimes, (std::vector<double>{0, .125, .25, .375}));
    EXPECT_TRUE(model.nativeSavePath(model.sourceId(movie)).isEmpty());
    EXPECT_EQ(motrack::test::reduced(model.project(images)).clip.frameDurationMs, 40);
    const std::atomic_bool cancelled{true};
    EXPECT_THROW((void)motrack::prepareWorkspaceMovie(fixture(), &cancelled), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceMovie("missing.mov"), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceMovie(fixture()), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceImages({}, 25), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceImages({image}, -1), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceImages({image}, std::numeric_limits<double>::infinity()), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceImages({image}, 25, &cancelled), motrack::ProjectError);
    EXPECT_THROW((void)motrack::prepareWorkspaceImages({image, "missing.png"}, 25), motrack::ProjectError);
    auto unknown = motrack::prepareWorkspaceImages({image}, 0);
    EXPECT_FALSE(motrack::test::reduced(unknown.document->document.project).clip.frameDurationMs);
}

TEST(WorkspaceShell, AMovieCutShortSaysSoInItsTab)
{
    // The application opens movies through the workspace, whose views adopt the index instead of building their own.
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    QFile whole(QString::fromUtf8(MOTRACK_FIXTURES) + "/media/h264-avi.avi");
    ASSERT_TRUE(whole.open(QIODevice::ReadOnly));
    const auto path = temporary.filePath("cut.avi");
    QFile cut(path);
    ASSERT_TRUE(cut.open(QIODevice::WriteOnly));
    ASSERT_EQ(cut.write(whole.read(7013)), 7013); // #415: keeps 6 frames and leaves out a damaged 7th.
    cut.close();

    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    ASSERT_TRUE(window.openMovie(path));
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    // Each view has its own status bar and note.
    const auto first = window.findChildren<QLabel*>("movieCutNotice");
    ASSERT_EQ(first.size(), 1);
    auto* notice = first.front();
    EXPECT_FALSE(notice->isHidden());
    EXPECT_EQ(
        notice->text(),
        QCoreApplication::translate("MainWindow", "This video seems to be cut short: MoTrack shows its %n complete frame(s).", nullptr, 6));
    EXPECT_EQ(window.context()->session().document(currentDocument(window)).movieFrameTimes.size(), 6U);

    // A whole movie's tab has no note, and the cut one keeps its own.
    ASSERT_TRUE(window.openMovie(fixture("linked-mov/constant-rate.mov")));
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 2; }));
    const auto notices = window.findChildren<QLabel*>("movieCutNotice");
    ASSERT_EQ(notices.size(), 2);
    const auto other = std::ranges::find_if(notices, [&](const QLabel* label) { return label != notice; });
    ASSERT_NE(other, notices.end());
    EXPECT_TRUE((*other)->isHidden());
    EXPECT_FALSE(notice->isHidden());
}

TEST(WorkspaceShell, OpenControlsBoundAndCancelOnlyTheirOwnRequestWhileFailuresKeepEdits)
{
    QTemporaryDir temporary;
    auto context = std::make_shared<motrack::WorkspaceContext>();
    motrack::WorkspaceWindow window(context);
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "one")));
    const auto original = currentDocument(window);
    ASSERT_TRUE(editMass(window, 8));
    QSemaphore entered;
    QSemaphore release;
    auto& pool = context->services()->analysisPool();
    const auto cleanup = qScopeGuard(
        [&]
        {
            release.release(2);
            (void)pool.waitForDone(5000);
        });
    for (int i = 0; i < 2; ++i)
        pool.start(
            [&]
            {
                entered.release();
                (void)release.tryAcquire(1, 5000);
            });
    ASSERT_TRUE(entered.tryAcquire(2, 2000));
    QSignalSpy opened(context.get(), &motrack::WorkspaceContext::inputOpened);
    QSignalSpy cancelled(context.get(), &motrack::WorkspaceContext::inputCancelled);
    QSignalSpy failed(context.get(), &motrack::WorkspaceContext::inputFailed);
    ASSERT_TRUE(window.openProject(nativeCopy(temporary, "two")));
    ASSERT_TRUE(window.openProject(nativeCopy(temporary, "three")));
    EXPECT_FALSE(window.openProject(fixture()));
    auto* pending = window.findChild<QListWidget*>("pendingWorkspaceInputs");
    ASSERT_EQ(pending->count(), 2);
    pending->setCurrentRow(0);
    window.findChild<QPushButton*>("cancelWorkspaceOpen")->click();
    release.release(2);
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1 && cancelled.count() == 1; }));
    EXPECT_EQ(tabs(window)->count(), 2);
    EXPECT_EQ(pending->count(), 0);
    ASSERT_TRUE(window.openProject("missing.trk"));
    ASSERT_TRUE(QTest::qWaitFor([&] { return failed.count() == 1; }));
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Could not open"));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(context->session().project(original)).pointMasses.front().mass, 8);
    EXPECT_TRUE(context->session().history(original).canUndo());
}

TEST(WorkspaceShell, DestructionDuringCloseQuestionAndSaveKeepsOwnedRecordsUsable)
{
    QTemporaryDir temporary;
    auto context = std::make_shared<motrack::WorkspaceContext>();
    auto window = std::make_unique<motrack::WorkspaceWindow>(context);
    window->show();
    ASSERT_TRUE(openProject(*window, nativeCopy(temporary, "one")));
    const auto document = currentDocument(*window);
    const auto source = context->session().sourceId(document);
    ASSERT_TRUE(editMass(*window, 8));
    QTimer::singleShot(0, window.get(), [&] { window.reset(); });
    EXPECT_FALSE(window->closeSource(source));
    EXPECT_FALSE(window);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(context->session().project(document)).pointMasses.front().mass, 8);
    context->session().showDocument(document);
    window = std::make_unique<motrack::WorkspaceWindow>(context);
    QSemaphore entered;
    QSemaphore release;
    auto& pool = context->services()->savePool();
    const auto cleanup = qScopeGuard(
        [&]
        {
            release.release();
            (void)pool.waitForDone(5000);
        });
    pool.start(
        [&]
        {
            entered.release();
            (void)release.tryAcquire(1, 5000);
        });
    ASSERT_TRUE(entered.tryAcquire(1, 2000));
    QObject::connect(window.get(), &QObject::destroyed, [&] { release.release(); });
    QTimer::singleShot(0, window.get(), [&] { window.reset(); });
    EXPECT_FALSE(window->saveAll());
    EXPECT_FALSE(window);
    EXPECT_TRUE(context->session().isModified(source));
    EXPECT_FALSE(context->session().hasPendingOperations(source));
    EXPECT_TRUE(context->session().tabs().empty());
}

TEST(WorkspaceShell, SwitchingReorderingAndClosingAnotherTabDoNotStopAutoTracker)
{
    QTemporaryDir temporary;
    motrack::WorkspaceDocument document;
    motrack::test::changeProject(document,
                                 [&](motrack::LegacyProject& project)
                                 {
                                     project.pointMasses.push_back({.name = "Ball",
                                                                    .marks = {{.frame = 0, .x = 22, .y = 22}},
                                                                    .id = motrack::allocateTrackId(project)});
                                 });
    motrack::test::changeProject(document,
                                 [&](motrack::LegacyProject& project)
                                 {
                                     project.clip.frameDurationMs = 50;
                                     project.lengthUnit = "cm";
                                 });
    for (int frame = 0; frame < 3; ++frame)
    {
        const auto name = QString("frame%1.png").arg(frame);
        motrack::test::changeProject(document,
                                     [&](motrack::LegacyProject& project) { project.clip.mediaReferences.push_back(name.toStdString()); });
        QImage image(64, 48, QImage::Format_Grayscale8);
        image.fill(30);
        for (int y = -5; y <= 5; ++y)
            for (int x = -5; x <= 5; ++x)
                image.scanLine(22 + y)[22 + frame * 6 + x] =
                    static_cast<uchar>(((x + 5) * 71 + (y + 5) * 103 + (x * y + 25) * 19) % 190 + 30);
        ASSERT_TRUE(image.save(temporary.filePath(name)));
    }
    const auto path = temporary.filePath("tracking.motrack");
    motrack::writeWorkspaceDocument(path, document);
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    const auto tracking = currentDocument(window);
    auto* first = editor(window);
    ASSERT_TRUE(openProject(window, fixture("linked-mov/linked-movie.trk")));
    const auto other = currentDocument(window);
    auto& model = window.context()->session();
    const auto otherSource = model.sourceId(other);
    ASSERT_EQ(model.document(other).movieFrameTimes, (std::vector<double>{0, .125, .25, .375}));
    tabs(window)->setCurrentIndex(0);
    EXPECT_EQ(currentDocument(window), tracking);
    auto* action = first->findChild<QAction*>("autoTracker");
    auto* slider = first->findChild<QSlider*>("stepSlider");
    auto* marks = first->findChild<QTableWidget*>("marksTable");
    ASSERT_TRUE(action && slider && marks);
    QSemaphore entered;
    QSemaphore release;
    std::atomic_bool timedOut{false};
    auto& pool = window.context()->services()->analysisPool();
    const auto cleanup = qScopeGuard(
        [&]
        {
            release.release(2);
            (void)pool.waitForDone(5000);
        });
    for (int i = 0; i < 2; ++i)
        pool.start(
            [&]
            {
                entered.release();
                if (!release.tryAcquire(1, 5000))
                    timedOut = true;
            });
    ASSERT_TRUE(entered.tryAcquire(2, 2000));
    action->trigger();
    slider->setValue(1);
    ASSERT_TRUE(action->isChecked());
    tabs(window)->setCurrentIndex(1);
    EXPECT_EQ(currentDocument(window), other);
    tabs(window)->tabBar()->moveTab(1, 0);
    EXPECT_TRUE(action->isChecked());
    ASSERT_TRUE(window.closeSource(otherSource));
    EXPECT_FALSE(timedOut.load());
    EXPECT_TRUE(action->isChecked());
    release.release(2);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !action->isChecked() && marks->rowCount() == 3; }));
    EXPECT_EQ(marks->item(1, 2)->text(), "28");
    EXPECT_EQ(marks->item(2, 2)->text(), "34");
    EXPECT_EQ(currentDocument(window), tracking);
    EXPECT_EQ(motrack::test::reduced(model.project(tracking)).lengthUnit, "cm");
    EXPECT_EQ(motrack::test::reduced(model.project(tracking)).clip.frameDurationMs, 50);
    ASSERT_TRUE(window.saveAll());
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(path).project).pointMasses.front().marks.size(), 3u);
    first->findChild<QAction*>("undoEdit")->trigger();
    EXPECT_EQ(marks->rowCount(), 2);
    first->findChild<QAction*>("undoEdit")->trigger();
    ASSERT_EQ(marks->rowCount(), 1);
    slider->setValue(0);
    for (int i = 0; i < 2; ++i)
        pool.start(
            [&]
            {
                entered.release();
                (void)release.tryAcquire(1, 5000);
            });
    ASSERT_TRUE(entered.tryAcquire(2, 2000));
    action->trigger();
    slider->setValue(1);
    ASSERT_TRUE(action->isChecked());
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    ASSERT_TRUE(window.openProject(nativeCopy(temporary, "replacement")));
    {
        CloseChoices choices({QMessageBox::Discard});
        ASSERT_TRUE(window.closeSource(model.sourceId(tracking)));
    }
    release.release(2);
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    ASSERT_TRUE(pool.waitForDone(5000));
    QApplication::processEvents();
    EXPECT_EQ(model.sources().size(), 1u);
    const auto replacement = currentDocument(window);
    EXPECT_NE(replacement, tracking);
    EXPECT_FALSE(model.history(replacement).canUndo());
    EXPECT_FALSE(model.isModified(model.sourceId(replacement)));
    EXPECT_FALSE(editor(window)->findChild<QAction*>("autoTracker")->isChecked());
}

TEST(WorkspaceShell, OpenDialogsMayBeCancelledOrTheirOwnerDestroyed)
{
    for (const auto* name : {"workspaceOpenProject", "workspaceOpenMovie", "workspaceOpenImages"})
    {
        SCOPED_TRACE(name);
        auto window = std::make_unique<motrack::WorkspaceWindow>();
        window->show();
        QTimer::singleShot(0,
                           window.get(),
                           []
                           {
                               if (auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget()))
                                   dialog->reject();
                           });
        window->findChild<QAction*>(name)->trigger();
        EXPECT_EQ(tabs(*window)->count(), 0);
        QTimer::singleShot(0, window.get(), [&] { window.reset(); });
        window->findChild<QAction*>(name)->trigger();
        EXPECT_FALSE(window);
    }
}

TEST(WorkspaceShell, ClosingWorkspaceCancelsPendingInputsAndCompletionCanDestroyTheWindow)
{
    auto context = std::make_shared<motrack::WorkspaceContext>();
    auto window = std::make_unique<motrack::WorkspaceWindow>(context);
    window->show();
    QSemaphore entered;
    QSemaphore release;
    auto& pool = context->services()->analysisPool();
    const auto cleanup = qScopeGuard(
        [&]
        {
            release.release(2);
            (void)pool.waitForDone(5000);
        });
    for (int i = 0; i < 2; ++i)
        pool.start(
            [&]
            {
                entered.release();
                (void)release.tryAcquire(1, 5000);
            });
    ASSERT_TRUE(entered.tryAcquire(2, 2000));
    QSignalSpy cancelled(context.get(), &motrack::WorkspaceContext::inputCancelled);
    ASSERT_TRUE(window->openProject(fixture()));
    EXPECT_TRUE(window->close());
    release.release(2);
    ASSERT_TRUE(QTest::qWaitFor([&] { return cancelled.count() == 1; }));
    EXPECT_TRUE(context->session().sources().empty());
    QObject::connect(context.get(), &motrack::WorkspaceContext::inputOpened, context.get(), [&] { window.reset(); });
    ASSERT_TRUE(window->openProject(fixture()));
    ASSERT_TRUE(QTest::qWaitFor([&] { return !window; }));
    ASSERT_EQ(context->session().sources().size(), 1u);
    EXPECT_TRUE(context->session().tabs().empty());
}

TEST(WorkspaceShell, DestroyedArchiveWindowHidesUnopenedTabsAndPreservesEveryMember)
{
    auto context = std::make_shared<motrack::WorkspaceContext>();
    auto window = std::make_unique<motrack::WorkspaceWindow>(context);
    ASSERT_TRUE(openProject(*window, fixture("linked-images/multitab-images.trz")));
    const auto source = context->session().sources().front();
    const auto documents = context->session().sourceDocuments(source);
    ASSERT_EQ(tabs(*window)->count(), 2);
    EXPECT_EQ(window->findChildren<QSlider*>("stepSlider").size(), 1);
    window.reset();
    EXPECT_TRUE(context->session().tabs().empty());
    EXPECT_EQ(context->session().sourceDocuments(source), documents);
}

TEST(WorkspaceShell, LaterClosePromptCannotDiscardAnEarlierSourcesNewerEdits)
{
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "one")));
    const auto first = currentDocument(window);
    ASSERT_TRUE(editMass(window, 7));
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "two")));
    ASSERT_TRUE(editMass(window, 9));
    const auto sources = window.context()->session().sources();
    QTimer responses;
    QObject::connect(&responses,
                     &QTimer::timeout,
                     &window,
                     [&]
                     {
                         if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                         {
                             if (dialog->text().contains("two.motrack"))
                                 EXPECT_TRUE(window.context()->session().history(first).setPointMassValue(
                                     window.context()->session().project(first), 0, 12));
                             dialog->button(QMessageBox::Discard)->click();
                         }
                     });
    responses.start(1);
    EXPECT_FALSE(window.close());
    EXPECT_EQ(window.context()->session().sources(), sources);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(window.context()->session().project(first)).pointMasses.front().mass, 12);
}

TEST(WorkspaceShell, SaveAllSavesATrackerFileAndTheMoTrackFileWithItsNameSeparately)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("group.trz");
    const auto native = temporary.filePath("group.motrack");
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), path));
    motrack::writeArchiveGroup(native, motrack::prepareWorkspaceInput(path).group->prepareSave().snapshot);
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, native));
    ASSERT_TRUE(editMass(window, 7));
    window.setCompanionQuestion(false);
    ASSERT_TRUE(openProject(window, path));
    ASSERT_TRUE(editMass(window, 9));
    const motrack::test::AcceptOfferedNames names;
    ASSERT_TRUE(window.saveAll()) << window.statusBar()->currentMessage().toStdString();
    EXPECT_EQ(names.names, QStringList{"group (2).motrack"});
    const auto mass = [](const QString& file)
    {
        return motrack::test::reduced(motrack::readArchiveGroup(file).members.front().document.project).pointMasses.front().mass;
    };
    EXPECT_DOUBLE_EQ(mass(native), 7);
    EXPECT_DOUBLE_EQ(mass(temporary.filePath("group (2).motrack")), 9);
    // The tab has the name of the file that its project is saved in.
    EXPECT_TRUE(tabs(window)->tabText(tabs(window)->currentIndex()).contains("group (2).motrack"));
}

TEST(WorkspaceShell, SaveAllRefusesTwoModifiedSourcesThatShareAFile)
{
    QTemporaryDir temporary;
    const auto path = nativeCopy(temporary, "same");
    const auto original = motrack::test::reduced(motrack::readWorkspaceDocument(path).project);
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    const auto first = currentDocument(window);
    ASSERT_TRUE(editMass(window, 7));
    ASSERT_TRUE(openProject(window, path));
    const auto second = currentDocument(window);
    ASSERT_TRUE(editMass(window, 9));
    EXPECT_FALSE(window.saveAll());
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(path).project), original);
    auto& model = window.context()->session();
    EXPECT_TRUE(model.isModified(model.sourceId(first)));
    EXPECT_TRUE(model.isModified(model.sourceId(second)));
    {
        CloseChoices choices({QMessageBox::Save});
        EXPECT_FALSE(window.closeSource(model.sourceId(first)));
    }
    EXPECT_EQ(model.sources().size(), 2u);
    ASSERT_TRUE(editor(window)->saveWorkspace(temporary.filePath("separate.motrack")));
    ASSERT_TRUE(window.saveAll());
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(path).project).pointMasses.front().mass, 7);
    EXPECT_DOUBLE_EQ(
        motrack::test::reduced(motrack::readWorkspaceDocument(temporary.filePath("separate.motrack")).project).pointMasses.front().mass, 9);
}

TEST(WorkspaceShell, SaveAllProtectsAStandardSourcesCompanionFromAnotherEditedNativeSource)
{
    QTemporaryDir temporary;
    const auto path = temporary.filePath("group.trz");
    const auto native = temporary.filePath("group.motrack");
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), path));
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    const auto first = currentDocument(window);
    ASSERT_TRUE(editMass(window, 7));
    {
        const motrack::test::AcceptOfferedNames names;
        ASSERT_TRUE(window.saveAll());
    }
    ASSERT_TRUE(openProject(window, native));
    const auto second = currentDocument(window);
    ASSERT_TRUE(editMass(window, 9));
    ASSERT_TRUE(window.showDocument(first));
    ASSERT_TRUE(editMass(window, 11));
    EXPECT_FALSE(window.saveAll());
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Two modified projects share"));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readArchiveGroup(native).members.front().document.project).pointMasses.front().mass,
                     7);
    ASSERT_TRUE(window.showDocument(second));
    ASSERT_TRUE(editor(window)->saveWorkspace(temporary.filePath("separate.motrack")));
    ASSERT_TRUE(window.saveAll());
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readArchiveGroup(native).members.front().document.project).pointMasses.front().mass,
                     11);
    EXPECT_DOUBLE_EQ(
        motrack::test::reduced(motrack::readArchiveGroup(temporary.filePath("separate.motrack")).members.front().document.project)
            .pointMasses.front()
            .mass,
        9);
}

TEST(WorkspaceShell, FirstOrdinarySaveProtectsExistingCompanionsAcrossAllSaveEntryPoints)
{
    for (const bool archive : {false, true})
    {
        SCOPED_TRACE(archive);
        QTemporaryDir temporary;
        const auto standard = temporary.filePath(archive ? "experiment.trz" : "experiment.trk");
        const auto native = temporary.filePath("experiment.motrack");
        const auto input = archive ? fixture("linked-images/multitab-images.trz") : fixture();
        ASSERT_TRUE(QFile::copy(input, standard));
        if (!archive)
        {
            ASSERT_TRUE(QDir().mkdir(temporary.filePath("images")));
            for (int i = 0; i < 4; ++i)
            {
                const auto name = QString("images/frame%1.png").arg(i);
                ASSERT_TRUE(QFile::copy(QFileInfo(input).dir().filePath(name), temporary.filePath(name)));
            }
        }
        auto independent = motrack::prepareWorkspaceInput(standard);
        if (independent.group)
        {
            const auto id = independent.group->memberIds().front();
            ASSERT_TRUE(independent.group->history(id).setPointMassValue(independent.group->project(id), 0, 17));
            motrack::writeArchiveGroup(native, independent.group->prepareSave().snapshot);
        }
        else
        {
            ASSERT_TRUE(independent.document->history.setPointMassValue(independent.document->document.project, 0, 17));
            motrack::writeWorkspaceDocument(native, independent.document->document);
        }
        const auto bytes = [](const QString& path)
        {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const auto originalStandard = bytes(standard);
        const auto originalNative = bytes(native);
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openProject(window, standard));
        ASSERT_TRUE(editMass(window, 7));
        const motrack::test::AcceptOfferedNames names;
        ASSERT_TRUE(window.saveAll());
        // The other work keeps its file, and the opened file stays too: Save offers a free name (#407, #469).
        EXPECT_EQ(names.names, QStringList{"experiment (2).motrack"});
        ASSERT_TRUE(editMass(window, 9));
        ASSERT_TRUE(window.saveAll());
        EXPECT_EQ(names.names.size(), 1); // Later saves go to the same file without a question.
        EXPECT_EQ(bytes(standard), originalStandard);
        EXPECT_EQ(bytes(native), originalNative);
        const auto own = temporary.filePath("experiment (2).motrack");
        const auto saved = archive ? motrack::readArchiveGroup(own).members.front().document : motrack::readWorkspaceDocument(own);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.project).pointMasses.front().mass, 9);
    }
}

TEST(WorkspaceShell, AbortedProjectAndWindowCloseAllowPendingMovieFramesToComplete)
{
    for (const bool entireWindow : {false, true})
    {
        SCOPED_TRACE(entireWindow);
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openProject(window, fixture("linked-mov/linked-movie.trk")));
        auto* canvas = editor(window)->findChild<QWidget*>("videoCanvas");
        ASSERT_TRUE(QTest::qWaitFor([&] { return canvas->accessibleName() == "Frame 0"; }));
        ASSERT_TRUE(editMass(window, 9));
        auto* slider = editor(window)->findChild<QSlider*>("stepSlider");
        slider->setValue(1); // No event-loop turn before the close request.
        {
            CloseChoices choices({QMessageBox::Cancel});
            EXPECT_FALSE(entireWindow ? window.close() : window.closeSource(window.context()->session().sourceId(currentDocument(window))));
        }
        EXPECT_TRUE(QTest::qWaitFor([&] { return canvas->accessibleName() == "Frame 1"; }));
        EXPECT_TRUE(editor(window)->findChild<QAction*>("calibrationStick")->isEnabled());
        EXPECT_TRUE(window.context()->session().isModified(window.context()->session().sourceId(currentDocument(window))));
    }
}

bool answerRevert(motrack::WorkspaceWindow& window,
                  QUuid document,
                  QMessageBox::StandardButton answer,
                  const std::function<void()>& duringQuestion = {})
{
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog,
                     &QTimer::timeout,
                     &window,
                     []
                     {
                         if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                             dialog->reject();
                     });
    watchdog.start(2000);
    QTimer response;
    QObject::connect(&response,
                     &QTimer::timeout,
                     &window,
                     [&]
                     {
                         if (auto* dialog = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                             dialog && dialog->objectName() == "workspaceRevertQuestion")
                         {
                             response.stop();
                             if (duringQuestion)
                                 duringQuestion();
                             dialog->button(answer)->click();
                         }
                     });
    response.start(1);
    return window.revertDocument(document);
}

TEST(WorkspaceShell, RevertRestoresOneSavedExperimentAndKeepsOtherEditsTabOrderAndHiddenRecords)
{
    for (const bool archive : {false, true})
    {
        SCOPED_TRACE(archive);
        QTemporaryDir temporary;
        const auto path = archive ? temporary.filePath("group.trz") : nativeCopy(temporary, "first");
        if (archive)
            ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), path));
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openProject(window, path));
        auto& session = window.context()->session();
        const auto first = currentDocument(window);
        const auto source = session.sourceId(first);
        if (!archive)
            ASSERT_TRUE(openProject(window, nativeCopy(temporary, "other")));
        const auto other = archive ? session.sourceDocuments(source).back() : currentDocument(window);
        ASSERT_TRUE(window.showDocument(first));
        ASSERT_TRUE(editMass(window, 7));
        ASSERT_TRUE(window.showDocument(other));
        ASSERT_TRUE(editMass(window, 13));
        {
            const motrack::test::AcceptOfferedNames names; // Only the archive has no .motrack file yet.
            ASSERT_TRUE(window.saveAll());
            EXPECT_EQ(names.names.size(), archive ? 1 : 0);
        }
        ASSERT_TRUE(editMass(window, 17));
        ASSERT_TRUE(window.showDocument(first));
        ASSERT_TRUE(editMass(window, 9));
        const auto order = session.tabs();
        const auto identity = session.documentCheckpoint(first).identity;
        auto* original = editor(window);
        auto* slider = original->findChild<QSlider*>("stepSlider");
        slider->setValue(1);
        EXPECT_FALSE(answerRevert(window, first, QMessageBox::Cancel));
        EXPECT_EQ(editor(window), original);
        EXPECT_EQ(slider->value(), 1);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(session.project(first)).pointMasses.front().mass, 9);
        auto* revert = window.findChild<QAction*>("revertExperiment");
        ASSERT_TRUE(revert && revert->isEnabled());
        EXPECT_TRUE(window.menuBar()->actions().front()->menu()->actions().contains(revert));
        ASSERT_TRUE(answerRevert(window, first, QMessageBox::Discard));
        EXPECT_EQ(session.tabs(), order);
        EXPECT_EQ(currentDocument(window), first);
        EXPECT_EQ(session.documentCheckpoint(first).identity, identity);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(session.project(first)).pointMasses.front().mass, 7);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(session.project(other)).pointMasses.front().mass, 17);
        EXPECT_FALSE(session.history(first).canUndo());
        EXPECT_TRUE(session.history(other).canUndo());
        EXPECT_EQ(session.isModified(source), archive);
        ASSERT_TRUE(window.hideDocument(first));
        ASSERT_TRUE(session.history(first).setPointMassValue(session.project(first), 0, 19));
        ASSERT_TRUE(answerRevert(window, first, QMessageBox::Discard));
        EXPECT_EQ(tabs(window)->count(), 1);
        EXPECT_EQ(currentDocument(window), other);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(session.project(first)).pointMasses.front().mass, 7);
        ASSERT_TRUE(window.saveAll());
        if (archive)
        {
            const auto saved = motrack::readArchiveGroup(temporary.filePath("group.motrack"));
            EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.members.front().document.project).pointMasses.front().mass, 7);
            EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.members.back().document.project).pointMasses.front().mass, 17);
        }
        else
        {
            EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(path).project).pointMasses.front().mass, 7);
            EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(temporary.filePath("other.motrack")).project)
                                 .pointMasses.front()
                                 .mass,
                             17);
        }
    }
}

TEST(WorkspaceShell, RevertRefusesPendingWritesAndChangesArrivingDuringConfirmation)
{
    QTemporaryDir temporary;
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, nativeCopy(temporary, "original")));
    const auto id = currentDocument(window);
    auto& session = window.context()->session();
    ASSERT_TRUE(editMass(window, 7));
    auto* original = editor(window);
    auto pending = session.beginSave(id);
    if (!pending)
        FAIL() << "Expected a pending save.";
    EXPECT_FALSE(window.revertDocument(id));
    EXPECT_EQ(editor(window), original);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Cannot revert"));
    EXPECT_EQ(session.completeSave(*pending, temporary.filePath("unused.motrack"), {}), motrack::SaveOutcome::Failed);
    EXPECT_FALSE(answerRevert(
        window, id, QMessageBox::Discard, [&] { EXPECT_TRUE(session.history(id).setPointMassValue(session.project(id), 0, 9)); }));
    EXPECT_EQ(editor(window), original);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(session.project(id)).pointMasses.front().mass, 9);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("changed during confirmation"));
    EXPECT_FALSE(answerRevert(window, id, QMessageBox::Discard, [&] { pending = session.beginSave(id); }));
    if (!pending)
        FAIL() << "Expected a save started during confirmation.";
    EXPECT_EQ(editor(window), original);
    EXPECT_EQ(session.completeSave(*pending, temporary.filePath("unused.motrack"), {}), motrack::SaveOutcome::Failed);
    EXPECT_TRUE(session.history(id).canUndo());
}

TEST(WorkspaceShell, DestructionDuringRevertQuestionPreservesRetainedEdits)
{
    QTemporaryDir temporary;
    auto window = std::make_unique<motrack::WorkspaceWindow>();
    window->show();
    ASSERT_TRUE(openProject(*window, nativeCopy(temporary, "original")));
    const auto id = currentDocument(*window);
    const auto context = window->context();
    ASSERT_TRUE(editMass(*window, 7));
    QTimer::singleShot(0, context.get(), [&] { window.reset(); });
    EXPECT_FALSE(window->revertDocument(id));
    EXPECT_FALSE(window);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(context->session().project(id)).pointMasses.front().mass, 7);
    EXPECT_TRUE(context->session().isModified(context->session().sourceId(id)));
    EXPECT_TRUE(context->session().tabs().empty());
}

TEST(WorkspaceShell, RevertKeepsMovieExtentDiscoveredAfterOpeningAnOlderNativeFile)
{
    QTemporaryDir temporary;
    auto input = motrack::prepareWorkspaceMovie(QString::fromUtf8(MOTRACK_FIXTURES) + "/vfr.mp4");
    auto snapshot = input.document->document;
    motrack::test::changeProject(snapshot,
                                 [&](motrack::LegacyProject& project)
                                 {
                                     project.clip.sourceFrameCount = 1;
                                     project.clip.stepCount = 1;
                                 });
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.createPointMass(snapshot.project, "mass"));
    const auto path = temporary.filePath("older.motrack");
    motrack::rebaseWorkspaceMedia(snapshot, input.mediaProjectPath, path);
    motrack::writeWorkspaceDocument(path, snapshot);
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openProject(window, path));
    const auto id = currentDocument(window);
    auto& session = window.context()->session();
    ASSERT_TRUE(QTest::qWaitFor([&] { return motrack::test::reduced(session.project(id)).clip.sourceFrameCount == 4; }));
    const auto timeline = session.document(id).movieTimeline;
    ASSERT_TRUE(timeline);
    ASSERT_TRUE(editMass(window, 7));
    ASSERT_TRUE(answerRevert(window, id, QMessageBox::Discard));
    EXPECT_EQ(motrack::test::reduced(session.project(id)).clip.stepCount, 1);
    EXPECT_EQ(motrack::test::reduced(session.project(id)).clip.sourceFrameCount, 4);
    EXPECT_EQ(session.document(id).movieTimeline, timeline);
    EXPECT_FALSE(session.isModified(session.sourceId(id)));
    EXPECT_TRUE(session.history(id).setClipRange(session.project(id), 0, 3, 1));
}

} // namespace
