#include "archive_fixture.hpp"
#include "archive_group.hpp"
#include "damaged_projects.hpp"
#include "filesystem_path.hpp"
#include "inspector_input.hpp"
#include "local_media_path.hpp"
#include "main_window.hpp"
#include "native_version5.hpp"
#include "reduced_documents.hpp"
#include "save_dialogs.hpp"
#include "tracker_archive.hpp"
#include "tracker_tabset.hpp"
#include "workspace_document.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>

#include <filesystem>
#include <functional>
#include <ranges>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

using motrack::TabsetEntry;

QString fixture(const char* name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/" + name;
}

QString canonical(const QString& path)
{
    return QFileInfo(path).canonicalFilePath();
}

QTabWidget* tabs(motrack::WorkspaceWindow& window)
{
    return window.findChild<QTabWidget*>("experimentTabs");
}

std::vector<QString> tabLabels(motrack::WorkspaceWindow& window)
{
    std::vector<QString> labels;
    labels.reserve(static_cast<std::size_t>(tabs(window)->count()));
    for (int index = 0; index < tabs(window)->count(); ++index)
        labels.push_back(tabs(window)->tabText(index));
    return labels;
}

void writeTabset(const QString& path, const std::vector<TabsetEntry>& entries)
{
    ASSERT_TRUE(motrack::saveTrackerTabset(path, entries).has_value());
}

TabsetEntry absoluteEntry(const QString& path)
{
    const auto file = canonical(path).toStdString();
    return {.absolute = file, .relative = file};
}

/// The entry MoTrack itself writes for `path` in the tabset `set`, so that saving the set back keeps it wherever the
/// checkout and the temporary folder are.
TabsetEntry listedEntry(const QString& path, const QString& set)
{
    return motrack::tabsetEntry(canonical(path), canonical(QFileInfo(set).absolutePath()));
}

/// Answer the expected modal dialogs in order; any other or late dialog is rejected after a bound.
class DialogScript
{
  public:
    using Step = std::function<bool(QWidget*)>;
    explicit DialogScript(std::vector<Step> steps) : m_Steps(std::move(steps))
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         [this]
                         {
                             auto* dialog = QApplication::activeModalWidget();
                             if (dialog && m_Next < m_Steps.size() && m_Steps[m_Next](dialog))
                             {
                                 ++m_Next;
                                 m_Timeout.start(); // Bound each wait, not the whole script, on slow runners.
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
        m_Timeout.start(15000);
    }
    [[nodiscard]] std::size_t handled() const
    {
        return m_Next;
    }

  private:
    std::vector<Step> m_Steps;
    std::size_t m_Next = 0;
    QTimer m_Timer;
    QTimer m_Timeout;
};

DialogScript::Step answer(const char* name, QMessageBox::StandardButton button)
{
    return [name, button](QWidget* widget)
    {
        auto* box = qobject_cast<QMessageBox*>(widget);
        if (!box || box->objectName() != name)
            return false;
        box->button(button)->click();
        return true;
    };
}

DialogScript::Step chooseFile(QString path)
{
    return [path = std::move(path)](QWidget* widget)
    {
        auto* dialog = qobject_cast<QFileDialog*>(widget);
        if (!dialog)
            return false;
        dialog->selectFile(path);
        // QFileDialog::accept is protected; dispatch through the public QDialog slot.
        static_cast<QDialog*>(dialog)->accept();
        return true;
    };
}

bool editMass(motrack::WorkspaceWindow& window, double mass)
{
    auto* view = static_cast<motrack::MainWindow*>(tabs(window)->currentWidget());
    return view != nullptr && motrack::test::editMass(*view, mass);
}

/// Opening completes when every listed tab exists and no input remains pending.
bool openTabset(motrack::WorkspaceWindow& window, const QString& path, int expectedTabs)
{
    QSignalSpy finished(&window, &motrack::WorkspaceWindow::tabsetFinished);
    return window.openProject(path).has_value() && QTest::qWaitFor([&] { return finished.count() == 1; }, 20000) &&
           tabs(window)->count() == expectedTabs;
}

QMessageBox* problems(motrack::WorkspaceWindow& window)
{
    QMessageBox* box = nullptr;
    (void)QTest::qWaitFor([&] { return (box = window.findChild<QMessageBox*>("workspaceTabsetProblems")) != nullptr; });
    return box;
}

/// Dismiss a summary and wait until it is gone, so that the next one can be told apart from it.
void dismiss(motrack::WorkspaceWindow& window, QMessageBox* box)
{
    box->accept();
    ASSERT_TRUE(QTest::qWaitFor([&] { return window.findChild<QMessageBox*>("workspaceTabsetProblems") == nullptr; }));
}

QByteArray readBytes(const QString& path)
{
    QFile file(path);
    EXPECT_TRUE(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

TEST(WorkspaceTabset, PreparedTabsetsOwnNoSourceAndCannotBeAdopted)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto path = temporary.filePath("set.trk");
    writeTabset(path, {absoluteEntry(fixture("linked-images/linked-images.trk"))});
    auto input = motrack::prepareWorkspaceInput(path);
    ASSERT_TRUE(input.tabset.has_value());
    EXPECT_FALSE(input.document);
    EXPECT_FALSE(input.group);
    ASSERT_EQ(input.tabset->size(), 1U);
    EXPECT_EQ(input.tabset->front().file, canonical(fixture("linked-images/linked-images.trk")));
    motrack::WorkspaceSession session;
    EXPECT_THROW((void)motrack::adoptWorkspaceInput(session, input), motrack::ProjectError);
    EXPECT_TRUE(session.sources().empty());
    // An ordinary experiment is not mistaken for a tabset.
    EXPECT_FALSE(motrack::prepareWorkspaceInput(fixture("linked-images/linked-images.trk")).tabset);
}

TEST(WorkspaceTabset, OpensListedFilesInOrderAsIndependentSourcesAndSelectsTheFirstExperiment)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), temporary.filePath("group.trz")));
    const auto set = temporary.filePath("set.trk");
    writeTabset(set,
                {
                    absoluteEntry(fixture("linked-mov/constant-rate.mov")),
                    absoluteEntry(fixture("linked-images/linked-images.trk")),
                    {.absolute = std::nullopt, .relative = "group.trz"},
                });
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openTabset(window, set, 4));
    const auto labels = tabLabels(window);
    EXPECT_EQ(labels[0], "constant-rate.mov");
    EXPECT_EQ(labels[1], "linked-images.trk");
    EXPECT_TRUE(labels[2].startsWith("group.trz"));
    EXPECT_TRUE(labels[3].startsWith("group.trz"));
    auto& session = window.context()->session();
    ASSERT_EQ(session.sources().size(), 3U);
    // Like Tracker, the first experiment file is selected rather than the leading video.
    const auto selected = window.currentDocument();
    ASSERT_TRUE(selected);
    EXPECT_EQ(canonical(session.sourcePath(session.sourceId(*selected))).toStdString(),
              canonical(fixture("linked-images/linked-images.trk")).toStdString());
    EXPECT_EQ(window.findChild<QMessageBox*>("workspaceTabsetProblems"), nullptr);
    // Each source keeps its own history: editing one leaves the others clean.
    ASSERT_TRUE(editMass(window, 4));
    EXPECT_TRUE(session.isModified(session.sourceId(*selected)));
    for (const auto source : session.sources())
        if (source != session.sourceId(*selected))
            EXPECT_FALSE(session.isModified(source));
}

TEST(WorkspaceTabset, MissingFilesCanBeLocatedOrSkippedAndOtherProblemsAreReported)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto set = temporary.filePath("set.trk");
    const auto experiment = fixture("linked-images/linked-images.trk");
    writeTabset(set,
                {
                    {.absolute = "/nowhere/moved.trk", .relative = "moved.trk"},
                    listedEntry(experiment, set),
                    {.absolute = std::nullopt, .relative = "set.trk"},
                    {.absolute = std::nullopt, .relative = "gone.trk"},
                });
    motrack::WorkspaceWindow window;
    window.show();
    DialogScript script(
        {answer("workspaceTabsetMissing", QMessageBox::Yes), chooseFile(experiment), answer("workspaceTabsetMissing", QMessageBox::No)});
    ASSERT_TRUE(openTabset(window, set, 1));
    EXPECT_EQ(script.handled(), 3U);
    // The located file is also the next entry; each file opens once, unlike Tracker.
    EXPECT_EQ(window.context()->session().sources().size(), 1U);
    EXPECT_EQ(tabs(window)->count(), 1);
    auto* box = problems(window);
    ASSERT_NE(box, nullptr);
    const auto text = box->informativeText();
    EXPECT_TRUE(text.contains("set.trk")) << text.toStdString();
    EXPECT_TRUE(text.contains("gone.trk")) << text.toStdString();
    dismiss(window, box);
}

TEST(WorkspaceTabset, LocatedTabsetsOpenInPlaceAndLaterTabsetsStillOpen)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto nested = temporary.filePath("moved/inner.trk");
    ASSERT_TRUE(QDir().mkpath(temporary.filePath("moved")));
    writeTabset(nested,
                {absoluteEntry(fixture("linked-images/linked-images.trk")),
                 {.absolute = std::nullopt, .relative = "gone.trk"},
                 absoluteEntry(fixture("linked-mov/constant-rate.mov"))});
    const auto set = temporary.filePath("set.trk");
    writeTabset(set, {{.absolute = std::nullopt, .relative = "inner.trk"}, absoluteEntry(fixture("linked-mov/constant-rate.mov"))});
    motrack::WorkspaceWindow window;
    window.show();
    {
        DialogScript script({answer("workspaceTabsetMissing", QMessageBox::Yes), chooseFile(nested)});
        ASSERT_TRUE(openTabset(window, set, 2));
        EXPECT_EQ(script.handled(), 2U);
    }
    // The located tabset's experiment opens where that tabset was listed, before the following movie.
    const auto labels = tabLabels(window);
    EXPECT_EQ(labels[0], "linked-images.trk");
    EXPECT_EQ(labels[1], "constant-rate.mov");
    auto* box = problems(window);
    ASSERT_NE(box, nullptr);
    EXPECT_TRUE(box->informativeText().contains("gone.trk"));
    box->accept();
    // A file the parent already opened is not opened again by a located tabset.
    EXPECT_EQ(window.context()->session().sources().size(), 2U);
    // A later tabset is not blocked by the located one.
    const auto later = temporary.filePath("later.trk");
    writeTabset(later, {absoluteEntry(fixture("linked-images/secondary-images.trk"))});
    ASSERT_TRUE(openTabset(window, later, 3));
}

TEST(WorkspaceTabset, TabsetsArrivingTogetherOpenOneAfterAnother)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto first = temporary.filePath("first.trk");
    const auto second = temporary.filePath("second.trk");
    writeTabset(first, {{.absolute = std::nullopt, .relative = "missing.trk"}, absoluteEntry(fixture("linked-images/linked-images.trk"))});
    writeTabset(second, {absoluteEntry(fixture("linked-images/secondary-images.trk"))});
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy finished(&window, &motrack::WorkspaceWindow::tabsetFinished);
    QSignalSpy expanded(window.context().get(), &motrack::WorkspaceContext::tabsetOpened);
    // Open the second tabset from inside the first one's prompt and keep the prompt up until the context has
    // delivered both expansions, so the second always arrives during the first one's nested event loop.
    bool secondRequested = false;
    DialogScript script({[&](QWidget* widget)
                         {
                             auto* box = qobject_cast<QMessageBox*>(widget);
                             if (!box || box->objectName() != "workspaceTabsetMissing")
                                 return false;
                             if (!std::exchange(secondRequested, true))
                                 EXPECT_TRUE(window.openProject(second));
                             if (expanded.count() < 2)
                                 return false;
                             box->button(QMessageBox::No)->click();
                             return true;
                         }});
    ASSERT_TRUE(window.openProject(first));
    ASSERT_TRUE(QTest::qWaitFor([&] { return finished.count() == 2; }, 20000));
    EXPECT_EQ(finished.at(0).at(0).toString(), canonical(first));
    EXPECT_EQ(finished.at(1).at(0).toString(), canonical(second));
    EXPECT_EQ(tabLabels(window), (std::vector<QString>{"linked-images.trk", "secondary-images.trk"}));
}

TEST(WorkspaceTabset, FailedFilesAreReportedWhileTheOthersOpen)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto broken = temporary.filePath("broken.trk");
    QFile file(broken);
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_GT(file.write("not Tracker XML"), 0);
    file.close();
    const auto set = temporary.filePath("set.trk");
    writeTabset(set, {listedEntry(broken, set), listedEntry(fixture("linked-images/linked-images.trk"), set)});
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openTabset(window, set, 1));
    auto* box = problems(window);
    ASSERT_NE(box, nullptr);
    // The listed file's line is B1's import diagnostic, as a single-project window reports it.
    EXPECT_TRUE(box->informativeText().contains("broken.trk: Invalid Tracker XML: No OSP root object"))
        << box->informativeText().toStdString();
    dismiss(window, box);
}

TEST(WorkspaceTabset, CancelingAnOpenStopsTheRemainingFiles)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto set = temporary.filePath("set.trk");
    writeTabset(set,
                {absoluteEntry(fixture("linked-images/linked-images.trk")), absoluteEntry(fixture("linked-images/secondary-images.trk"))});
    auto context = std::make_shared<motrack::WorkspaceContext>();
    motrack::WorkspaceWindow window(context);
    window.show();
    QSignalSpy finished(&window, &motrack::WorkspaceWindow::tabsetFinished);
    QSignalSpy expanded(context.get(), &motrack::WorkspaceContext::tabsetOpened);
    // Hold both analysis workers after the expansion so the first listed open stays pending, then cancel it.
    QSemaphore entered;
    QSemaphore release;
    auto& pool = context->services()->analysisPool();
    const auto cleanup = qScopeGuard(
        [&]
        {
            release.release(2);
            (void)pool.waitForDone(5000);
        });
    ASSERT_TRUE(window.openProject(set));
    ASSERT_TRUE(QTest::qWaitFor([&] { return expanded.count() == 1; }));
    for (int i = 0; i < 2; ++i)
        pool.start(
            [&]
            {
                entered.release();
                (void)release.tryAcquire(1, 5000);
            });
    ASSERT_TRUE(entered.tryAcquire(2, 2000));
    auto* pending = window.findChild<QListWidget*>("pendingWorkspaceInputs");
    ASSERT_TRUE(QTest::qWaitFor([&] { return pending->count() == 1; }));
    ASSERT_TRUE(context->cancelOpen(pending->item(0)->data(Qt::UserRole).toUuid()));
    release.release(2);
    ASSERT_TRUE(QTest::qWaitFor([&] { return finished.count() == 1; }));
    EXPECT_TRUE(context->session().sources().empty());
    auto* box = problems(window);
    ASSERT_NE(box, nullptr);
    EXPECT_TRUE(box->informativeText().contains("remaining"));
    box->accept();
}

TEST(WorkspaceTabset, DestroyingTheWindowDuringALocatePromptIsSafe)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto set = temporary.filePath("set.trk");
    writeTabset(set, {{.absolute = std::nullopt, .relative = "missing.trk"}, absoluteEntry(fixture("linked-images/linked-images.trk"))});
    auto context = std::make_shared<motrack::WorkspaceContext>();
    auto window = std::make_unique<motrack::WorkspaceWindow>(context);
    window->show();
    DialogScript script({[&](QWidget* widget)
                         {
                             if (!qobject_cast<QMessageBox*>(widget) || widget->objectName() != "workspaceTabsetMissing")
                                 return false;
                             window.reset();
                             return true;
                         }});
    ASSERT_TRUE(window->openProject(set));
    ASSERT_TRUE(QTest::qWaitFor([&] { return !window; }));
    // Every open that could have started has finished and delivered its result.
    ASSERT_TRUE(context->services()->analysisPool().waitForDone(10000));
    QCoreApplication::processEvents();
    // The remaining file never opens once its owner is gone.
    EXPECT_TRUE(context->session().sources().empty());
}

TEST(WorkspaceTabset, NativeMembersWithResetTrackerLinksOpenWithTheirNotice)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    auto input = motrack::prepareWorkspaceInput(fixture("linked-images/linked-images.trk"));
    auto document = input.document->document;
    const auto native = temporary.filePath("stale.motrack");
    motrack::rebaseWorkspaceMedia(document, input.mediaProjectPath, native);
    motrack::test::writeVersion5Document(native, document);
    // Associations that no longer name the source's track objects, as a native file saved before B1 can hold. B1 drops
    // them on open, keeps the measurements and refuses Tracker export.
    {
        auto root = QJsonDocument::fromJson(readBytes(native)).object();
        auto source = root.value("trackerSource").toObject();
        source.insert("bindings", QJsonArray{});
        root.insert("trackerSource", source);
        QFile file(native);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_GT(file.write(QJsonDocument(root).toJson()), 0);
    }
    ASSERT_TRUE(motrack::trackerBindingsReset(motrack::readWorkspaceDocument(native)));
    const auto set = temporary.filePath("set.trk");
    writeTabset(set, {absoluteEntry(native), absoluteEntry(fixture("linked-images/secondary-images.trk"))});
    motrack::WorkspaceWindow window;
    window.show();
    ASSERT_TRUE(openTabset(window, set, 2));
    auto* box = problems(window);
    ASSERT_NE(box, nullptr);
    EXPECT_TRUE(box->text().contains("cannot be saved as Tracker files")) << box->text().toStdString();
    EXPECT_TRUE(box->informativeText().contains("stale.motrack: Tracker export unavailable")) << box->informativeText().toStdString();
    dismiss(window, box);
    // The selected first experiment's view shows B1's persistent note too.
    const auto* view = tabs(window)->currentWidget();
    ASSERT_NE(view, nullptr);
    const auto* notice = view->findChild<QLabel*>("sourceNotice");
    ASSERT_NE(notice, nullptr);
    EXPECT_FALSE(notice->isHidden());
}

/// The archive member a document is, if any.
QString memberOf(const motrack::WorkspaceSession& session, QUuid document)
{
    const auto& member = session.document(document).archiveMember;
    return member ? QString::fromStdString(*member) : QString{};
}

TEST(WorkspaceTabset, AnArchiveMemberEntryOpensThatExperimentAlone)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto archive = temporary.filePath("group.trz");
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), archive));
    ASSERT_TRUE(QFile::setPermissions(archive, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
    const auto set = temporary.filePath("set.trk");
    // As the published tabset spells it: the absolute path from the author's computer, and the member after the archive.
    const TabsetEntry member{.absolute = "G:/author/group.trz!/second.trk", .relative = "group.trz!/second.trk"};
    writeTabset(set, {member, listedEntry(fixture("linked-images/linked-images.trk"), set)});
    const auto original = readBytes(archive);
    {
        motrack::WorkspaceWindow window;
        window.show();
        // Only the listed member shows, as in Tracker; the archive's other experiment stays open but hidden.
        ASSERT_TRUE(openTabset(window, set, 2));
        EXPECT_EQ(tabLabels(window), (std::vector<QString>{"group.trz \u2014 second.trk", "linked-images.trk"}));
        EXPECT_EQ(window.findChild<QMessageBox*>("workspaceTabsetProblems"), nullptr);
        auto& session = window.context()->session();
        ASSERT_EQ(session.sources().size(), 2U);
        const auto group = session.sources().front();
        const auto documents = session.sourceDocuments(group);
        ASSERT_EQ(documents.size(), 2U);
        EXPECT_EQ(std::ranges::count_if(documents, [&](QUuid document) { return std::ranges::contains(session.tabs(), document); }), 1);
        // The member is the first listed experiment, so it is selected.
        const auto selected = window.currentDocument();
        ASSERT_TRUE(selected);
        EXPECT_EQ(memberOf(session, *selected), "second.trk");

        // The member stays editable. Its edit is saved in a .motrack file, with the whole archive.
        ASSERT_TRUE(editMass(window, 17));
        ASSERT_TRUE(session.isModified(group));
        const motrack::test::AcceptOfferedNames names;
        ASSERT_TRUE(window.saveAll());
        EXPECT_EQ(names.names, QStringList{"group.motrack"});
        EXPECT_FALSE(session.isModified(group));
        EXPECT_EQ(readBytes(archive), original);
        const auto saved = motrack::readArchiveGroup(temporary.filePath("group.motrack"));
        ASSERT_EQ(saved.members.size(), 2U);
        const auto edited = std::ranges::find(saved.members, "second.trk", &motrack::ArchiveGroupMember::member);
        ASSERT_NE(edited, saved.members.end());
        EXPECT_DOUBLE_EQ(motrack::test::reduced(edited->document.project).pointMasses.front().mass, 17);
    }
}

// The maintainer's decision of 2026-12-13 (#469): a tabset opens what it lists, and then one message names the files
// with a .motrack next to them.
TEST(WorkspaceTabset, OneNoteNamesTheFilesWithAMoTrackProjectNextToThem)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto copied = [&](const QString& name)
    {
        EXPECT_TRUE(QFile::copy(QString::fromUtf8(MOTRACK_FIXTURES) + "/point-mass.trk", temporary.filePath(name)));
        return TabsetEntry{.absolute = std::nullopt, .relative = name.toStdString()};
    };
    const auto touch = [&](const QString& name)
    {
        QFile file(temporary.filePath(name));
        EXPECT_TRUE(file.open(QIODevice::WriteOnly));
    };
    const auto set = temporary.filePath("set.trk");
    writeTabset(set, {copied("one.trk"), copied("two.trk"), copied("three.trk")});
    touch("one.motrack");
    touch("three.motrack");
    {
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openTabset(window, set, 3));
        EXPECT_EQ(tabLabels(window), (std::vector<QString>{"one.trk", "two.trk", "three.trk"}));
        EXPECT_EQ(window.findChild<QMessageBox*>("companionQuestion"), nullptr);
        auto* box = problems(window);
        ASSERT_NE(box, nullptr);
        EXPECT_TRUE(box->text().startsWith("set.trk is open.")) << box->text().toStdString();
        EXPECT_EQ(box->informativeText(),
                  "one.trk: one.motrack is next to it and may have newer work.\n"
                  "three.trk: three.motrack is next to it and may have newer work.");
        dismiss(window, box);
    }
    // Equal names are told apart by their folders. A problem keeps its own heading.
    for (const QString folder : {"a", "b"})
    {
        ASSERT_TRUE(QDir(temporary.path()).mkdir(folder));
        ASSERT_TRUE(QFile::copy(temporary.filePath("one.trk"), temporary.filePath(folder + "/lab.trk")));
    }
    touch("b/lab.motrack");
    touch("broken.trk");
    const auto same = temporary.filePath("same.trk");
    writeTabset(same,
                {{.absolute = std::nullopt, .relative = "a/lab.trk"},
                 {.absolute = std::nullopt, .relative = "b/lab.trk"},
                 {.absolute = std::nullopt, .relative = "broken.trk"}});
    {
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(openTabset(window, same, 2));
        auto* box = problems(window);
        ASSERT_NE(box, nullptr);
        EXPECT_EQ(box->text(), "Some files listed in same.trk were not opened.");
        const auto lines = box->informativeText().split('\n');
        ASSERT_EQ(lines.size(), 3) << box->informativeText().toStdString();
        EXPECT_TRUE(lines[0].startsWith("broken.trk: ")) << lines[0].toStdString();
        EXPECT_TRUE(lines[1].startsWith("same.trk is open.")) << lines[1].toStdString();
        EXPECT_TRUE(lines[2].contains(QDir::toNativeSeparators("/b/lab.trk: "))) << lines[2].toStdString();
        dismiss(window, box);
    }
    // Nothing is said about a project that is open already.
    {
        motrack::MainWindow editor;
        ASSERT_TRUE(editor.loadProject(temporary.filePath("two.trk")));
        ASSERT_TRUE(editor.saveWorkspace(temporary.filePath("two.motrack"), true));
        motrack::WorkspaceWindow window;
        window.show();
        ASSERT_TRUE(window.openProject(temporary.filePath("two.motrack")).has_value());
        ASSERT_TRUE(QTest::qWaitFor([&] { return tabs(window)->count() == 1; }, 20000));
        ASSERT_TRUE(openTabset(window, set, 4));
        auto* box = problems(window);
        ASSERT_NE(box, nullptr);
        EXPECT_EQ(box->informativeText(),
                  "one.trk: one.motrack is next to it and may have newer work.\n"
                  "three.trk: three.motrack is next to it and may have newer work.");
        dismiss(window, box);
        ASSERT_TRUE(QFile::remove(temporary.filePath("two.motrack")));
    }
    motrack::WorkspaceWindow unattended;
    unattended.setCompanionQuestion(false);
    unattended.show();
    ASSERT_TRUE(openTabset(unattended, set, 3));
    EXPECT_EQ(unattended.findChild<QMessageBox*>("workspaceTabsetProblems"), nullptr);
}

TEST(WorkspaceTabset, ArchiveMemberEntriesShareOneEditableArchive)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto archive = temporary.filePath("group.trz");
    ASSERT_TRUE(QFile::copy(fixture("linked-images/multitab-images.trz"), archive));
    const auto set = temporary.filePath("set.trk");
    // The same member twice, the whole archive after one of its members, and a member after the whole archive.
    writeTabset(set,
                {{.absolute = std::nullopt, .relative = "group.trz!/second.trk"},
                 listedEntry(fixture("linked-images/linked-images.trk"), set),
                 {.absolute = std::nullopt, .relative = "group.trz!/second.trk"},
                 {.absolute = std::nullopt, .relative = "group.trz"},
                 {.absolute = std::nullopt, .relative = "group.trz!/experiment.trk"}});
    motrack::WorkspaceWindow window;
    window.show();
    // The archive opens once; the whole archive listed later shows its other experiment there.
    ASSERT_TRUE(openTabset(window, set, 3));
    EXPECT_EQ(tabLabels(window),
              (std::vector<QString>{"group.trz \u2014 second.trk", "linked-images.trk", "group.trz \u2014 experiment.trk"}));
    auto& session = window.context()->session();
    ASSERT_EQ(session.sources().size(), 2U);
    EXPECT_EQ(window.findChild<QMessageBox*>("workspaceTabsetProblems"), nullptr);

    // A set naming a member of the open archive reuses it, and shows that member when it is hidden.
    const auto members = session.sourceDocuments(session.sources().front());
    const auto experiment = std::ranges::find_if(members, [&](QUuid document) { return memberOf(session, document) == "experiment.trk"; });
    ASSERT_NE(experiment, members.end());
    ASSERT_TRUE(window.hideDocument(*experiment));
    ASSERT_EQ(tabs(window)->count(), 2);
    const auto other = temporary.filePath("other.trk");
    writeTabset(other, {{.absolute = std::nullopt, .relative = "group.trz!/experiment.trk"}});
    ASSERT_TRUE(openTabset(window, other, 3));
    EXPECT_EQ(session.sources().size(), 2U);
    EXPECT_EQ(window.currentDocument(), *experiment);
}

TEST(WorkspaceTabset, MissingOrUnreadableArchiveMembersAreReported)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    QFile panel(QString::fromUtf8(MOTRACK_FIXTURES) + "/point-mass.trk");
    ASSERT_TRUE(panel.open(QIODevice::ReadOnly));
    const auto archive = temporary.filePath("lab.trz");
    ASSERT_TRUE(motrack::test::writeArchive(
        archive,
        {{.name = "ok.trk", .bytes = panel.readAll()},
         {.name = "broken.trk",
          .bytes = "<?xml version=\"1.0\"?>\n<object class=\"org.opensourcephysics.cabrillo.tracker.TrackerPanel\">\n"}}));
    const auto set = temporary.filePath("set.trk");
    writeTabset(set,
                {{.absolute = std::nullopt, .relative = "lab.trz!/gone.trk"},
                 {.absolute = "/nowhere/moved.trz!/ok.trk", .relative = "moved.trz!/ok.trk"},
                 {.absolute = std::nullopt, .relative = "lab.trz!/broken.trk"},
                 listedEntry(fixture("linked-images/linked-images.trk"), set)});
    motrack::WorkspaceWindow window;
    window.show();
    {
        // Like Tracker, a missing archive or member offers to locate it; neither is located here.
        DialogScript script({answer("workspaceTabsetMissing", QMessageBox::No), answer("workspaceTabsetMissing", QMessageBox::No)});
        ASSERT_TRUE(openTabset(window, set, 1));
        EXPECT_EQ(script.handled(), 2U);
    }
    auto* box = problems(window);
    ASSERT_NE(box, nullptr);
    const auto text = box->informativeText();
    EXPECT_TRUE(text.contains("lab.trz!/gone.trk: not found.")) << text.toStdString();
    EXPECT_TRUE(text.contains("moved.trz!/ok.trk: not found.")) << text.toStdString();
    // The listed member could not be read: its archive opens, with no experiment shown.
    EXPECT_TRUE(text.contains("lab.trz \u2014 broken.trk: could not be read")) << text.toStdString();
    dismiss(window, box);
    auto& session = window.context()->session();
    ASSERT_EQ(session.sources().size(), 2U);
    EXPECT_EQ(tabLabels(window), (std::vector<QString>{"linked-images.trk"}));
}

} // namespace
