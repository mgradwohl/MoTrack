// The questions of a window when a save would replace a file that somebody else changed (#255), or the file of another
// open project (#545).

#include "filesystem_path.hpp"
#include "inspector_input.hpp"
#include "main_window.hpp"
#include "protected_originals.hpp"
#include "reduced_documents.hpp"
#include "session_files.hpp"
#include "workspace_context.hpp"
#include "workspace_document.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <system_error>
#include <utility>

namespace
{

QByteArray bytes(const QString& path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

/// Changes a file as another program would: the project stays readable.
void changeOutside(const QString& path)
{
    QFile file(path);
    ASSERT_TRUE(file.open(QIODevice::Append));
    ASSERT_EQ(file.write("\n"), 1);
}

/// Answers the questions about changed files and about open projects in order, then Cancel. Chooses `name` in a file dialog, and agrees to
/// every other question.
class Answers
{
  public:
    explicit Answers(QList<QMessageBox::StandardButton> answers, QString chosen = {})
        : name(std::move(chosen)), m_Answers(std::move(answers))
    {
        QObject::connect(&m_Timer, &QTimer::timeout, &m_Timer, [this] { answer(); });
        m_Timer.start(1);
    }

    QString name; ///< For the next file dialog.
    QStringList texts;
    QList<QStringList> buttons;
    QMessageBox::StandardButton standard = QMessageBox::NoButton;
    /// Runs while the next question is open.
    std::function<void()> whileOpen;
    bool dismiss = false; ///< End the next question without a button.

  private:
    void answer()
    {
        auto* modal = QApplication::activeModalWidget();
        if (auto* files = qobject_cast<QFileDialog*>(modal))
        {
            m_Timer.stop();
            files->setOption(QFileDialog::DontConfirmOverwrite);
            files->selectFile(name);
            EXPECT_TRUE(QTest::qWaitFor([&] { return files->selectedFiles() == QStringList{name}; }, 1500));
            QMetaObject::invokeMethod(files, "accept");
            m_Timer.start(1);
            return;
        }
        auto* question = qobject_cast<QMessageBox*>(modal);
        if (question == nullptr)
            return;
        if (question->objectName() != "changedFileQuestion" && question->objectName() != "openProjectQuestion")
        {
            question->button(question->objectName() == "workspaceCloseQuestion" ? QMessageBox::Save : QMessageBox::Yes)->click();
            return;
        }
        texts.push_back(question->text());
        QStringList names;
        for (const auto button : {QMessageBox::Yes, QMessageBox::Retry, QMessageBox::Save, QMessageBox::Cancel})
            if (const auto* shown = question->button(button))
                names.push_back(shown->text().remove('&'));
        buttons.push_back(names);
        standard = question->standardButton(question->defaultButton());
        if (std::exchange(dismiss, false))
        {
            question->reject();
            return;
        }
        const QPointer<QMessageBox> open(question);
        if (whileOpen)
            std::exchange(whileOpen, nullptr)();
        if (open) // Not if its window is gone.
            question->button(m_Answers.isEmpty() ? QMessageBox::Cancel : m_Answers.takeFirst())->click();
    }

    QList<QMessageBox::StandardButton> m_Answers;
    QTimer m_Timer;
};

class SaveConflictQuestion : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ASSERT_TRUE(m_Folder.isValid());
        const QDir fixtures(QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images");
        ASSERT_TRUE(QDir(m_Folder.path()).mkdir("images"));
        for (const auto& name : QDir(fixtures.filePath("images")).entryList(QDir::Files))
            ASSERT_TRUE(QFile::copy(fixtures.filePath("images/" + name), path("images/" + name)));
        ASSERT_TRUE(QFile::copy(fixtures.filePath("linked-images.trk"), path("lab.trk")));
        motrack::MainWindow window;
        ASSERT_TRUE(window.loadProject(path("lab.trk")));
        ASSERT_TRUE(window.saveWorkspace(path("native.motrack")));
    }
    [[nodiscard]] QString path(const QString& name) const
    {
        return QDir(m_Folder.path()).absoluteFilePath(name);
    }
    /// A window that opened the project `name` and changed it.
    void open(motrack::MainWindow& window, const QString& name) const
    {
        ASSERT_TRUE(window.loadProject(path(name)));
        ASSERT_TRUE(motrack::test::editMass(window, 7));
    }

    QTemporaryDir m_Folder;
};

constexpr auto CHANGED = "native.motrack was changed by another window or program since you opened it. Replacing it loses those changes.";

TEST_F(SaveConflictQuestion, CancelIsTheDefaultAndWritesNothing)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    changeOutside(path("native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    Answers answers({});
    EXPECT_FALSE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts, QStringList{CHANGED});
    EXPECT_EQ(answers.buttons, (QList<QStringList>{{"Replace", "Save as…", "Cancel"}}));
    EXPECT_EQ(answers.standard, QMessageBox::Cancel);
    EXPECT_EQ(bytes(path("native.motrack")), kept);
    EXPECT_TRUE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, ReplaceWritesOnceAndTheNextSaveDoesNotAsk)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    changeOutside(path("native.motrack"));
    Answers answers({QMessageBox::Yes});
    EXPECT_TRUE(window.saveCurrentWorkspace());
    EXPECT_FALSE(window.isWindowModified());
    ASSERT_TRUE(motrack::test::editMass(window, 8));
    EXPECT_TRUE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts.size(), 1);
    // The consent was for one save.
    changeOutside(path("native.motrack"));
    ASSERT_TRUE(motrack::test::editMass(window, 9));
    EXPECT_FALSE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts.size(), 2);
}

TEST_F(SaveConflictQuestion, AChangeWhileTheQuestionIsOpenIsAskedAboutAgain)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    changeOutside(path("native.motrack"));
    Answers answers({QMessageBox::Yes});
    answers.whileOpen = [this]
    {
        changeOutside(path("native.motrack"));
    };
    EXPECT_FALSE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts, (QStringList{CHANGED, CHANGED}));
    EXPECT_TRUE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, AnAnswerDoesNotCountForAProjectOpenedWhileTheQuestionWasOpen)
{
    ASSERT_TRUE(QFile::copy(path("native.motrack"), path("other.motrack")));
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    changeOutside(path("native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    const auto other = bytes(path("other.motrack"));
    Answers answers({QMessageBox::Yes});
    answers.whileOpen = [&]
    {
        ASSERT_NO_FATAL_FAILURE(open(window, "other.motrack"));
    };
    EXPECT_FALSE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts, QStringList{CHANGED});
    EXPECT_EQ(bytes(path("native.motrack")), kept);
    EXPECT_EQ(bytes(path("other.motrack")), other);
    EXPECT_TRUE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, SaveAsKeepsTheOtherWork)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    changeOutside(path("native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    Answers answers({QMessageBox::Save}, path("mine.motrack"));
    EXPECT_TRUE(window.saveCurrentWorkspace());
    EXPECT_FALSE(window.isWindowModified());
    EXPECT_EQ(bytes(path("native.motrack")), kept);
    EXPECT_TRUE(QFile::exists(path("mine.motrack")));
}

TEST_F(SaveConflictQuestion, ADeletedFileCanBeSavedAgain)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    ASSERT_TRUE(QFile::remove(path("native.motrack")));
    Answers answers({QMessageBox::Yes});
    EXPECT_TRUE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts, QStringList{"native.motrack was deleted or moved since you opened it. Save it there again?"});
    EXPECT_EQ(answers.buttons, (QList<QStringList>{{"Save", "Save as…", "Cancel"}}));
    EXPECT_EQ(answers.standard, QMessageBox::Yes);
    EXPECT_TRUE(QFile::exists(path("native.motrack")));
}

TEST_F(SaveConflictQuestion, AFileThatCannotBeReadIsNeverReplaced)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    ASSERT_TRUE(QFile::remove(path("native.motrack")));
    ASSERT_TRUE(QDir().mkdir(path("native.motrack")));
    Answers answers({});
    EXPECT_FALSE(window.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts,
              QStringList{
                  "MoTrack cannot read native.motrack, so it cannot check whether it has newer work. Save your work under another name."});
    EXPECT_EQ(answers.buttons, (QList<QStringList>{{"Try again", "Save as…", "Cancel"}}));
    EXPECT_EQ(answers.standard, QMessageBox::Cancel);
    EXPECT_TRUE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, AFileThatCouldNotBeCheckedWhenItWasOpenedOffersNoOtherTry)
{
    const auto file = path("native.motrack");
    const auto context = std::make_shared<motrack::WorkspaceContext>();
    auto input = motrack::prepareWorkspaceInput(file);
    // As if another program had locked the file just when its state was taken.
    input.document->replace(motrack::readWorkspaceDocument(file),
                            file,
                            motrack::DocumentSourceKind::Project,
                            motrack::KnownTarget{.path = file, .place = file});
    (void)motrack::adoptWorkspaceInput(context->session(), input);
    motrack::WorkspaceWindow window(context);
    window.show();
    auto* view = dynamic_cast<motrack::MainWindow*>(window.findChild<QTabWidget*>("experimentTabs")->currentWidget());
    ASSERT_NE(view, nullptr);
    ASSERT_TRUE(motrack::test::editMass(*view, 7));
    const auto kept = bytes(file);
    Answers answers({});
    EXPECT_FALSE(window.saveAll());
    EXPECT_EQ(answers.texts,
              QStringList{"MoTrack could not check native.motrack when it was opened, so it does not know whether it has newer work. "
                          "Save your work under another name."});
    EXPECT_EQ(answers.buttons, (QList<QStringList>{{"Save as…", "Cancel"}}));
    EXPECT_EQ(answers.standard, QMessageBox::Cancel);
    // A question that ends without a button is not an answer either, and must not come back.
    answers.dismiss = true;
    EXPECT_FALSE(window.saveAll());
    EXPECT_EQ(answers.texts.size(), 2);
    EXPECT_EQ(bytes(file), kept);
}

TEST_F(SaveConflictQuestion, TryAgainChecksTheFileAgain)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    ASSERT_TRUE(QFile::rename(path("native.motrack"), path("away.motrack")));
    ASSERT_TRUE(QDir().mkdir(path("native.motrack")));
    {
        // Still not readable: the same question, and nothing is agreed to.
        Answers answers({QMessageBox::Retry});
        EXPECT_FALSE(window.saveCurrentWorkspace());
        EXPECT_EQ(answers.texts.size(), 2);
    }
    Answers answers({QMessageBox::Retry});
    answers.whileOpen = [&]
    {
        ASSERT_TRUE(QDir().rmdir(path("native.motrack")));
        ASSERT_TRUE(QFile::rename(path("away.motrack"), path("native.motrack")));
    };
    EXPECT_TRUE(window.saveCurrentWorkspace()) << window.statusBar()->currentMessage().toStdString();
    EXPECT_EQ(answers.texts.size(), 1) << "it is the file that the window knows";
    EXPECT_NE(bytes(path("native.motrack")), kept);
    EXPECT_FALSE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, AWindowThatIsGoneDuringTheQuestionWritesNothing)
{
    auto window = std::make_unique<motrack::MainWindow>();
    ASSERT_NO_FATAL_FAILURE(open(*window, "native.motrack"));
    changeOutside(path("native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    Answers answers({});
    answers.whileOpen = [&window]
    {
        window.reset();
    };
    EXPECT_FALSE(window->saveCurrentWorkspace());
    EXPECT_EQ(window, nullptr);
    EXPECT_EQ(answers.texts.size(), 1);
    EXPECT_EQ(bytes(path("native.motrack")), kept);
}

TEST_F(SaveConflictQuestion, ClosingAsksForAHiddenProjectToo)
{
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    ASSERT_TRUE(window.openProject(path("native.motrack")).has_value());
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    auto& session = window.context()->session();
    const auto source = session.sources().front();
    auto* view = dynamic_cast<motrack::MainWindow*>(window.findChild<QTabWidget*>("experimentTabs")->currentWidget());
    ASSERT_NE(view, nullptr);
    ASSERT_TRUE(motrack::test::editMass(*view, 7));
    ASSERT_TRUE(window.hideDocument(session.sourceDocuments(source).front()));
    changeOutside(path("native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    Answers answers({QMessageBox::Cancel, QMessageBox::Yes});
    EXPECT_FALSE(window.closeSource(source));
    EXPECT_EQ(bytes(path("native.motrack")), kept);
    EXPECT_TRUE(session.isModified(source));
    EXPECT_TRUE(window.closeSource(source));
    EXPECT_EQ(answers.texts, (QStringList{CHANGED, CHANGED}));
    EXPECT_NE(bytes(path("native.motrack")), kept);
}

TEST_F(SaveConflictQuestion, AWorkspaceTabAsksToo)
{
    motrack::WorkspaceWindow window;
    window.show();
    QSignalSpy opened(window.context().get(), &motrack::WorkspaceContext::inputOpened);
    ASSERT_TRUE(window.openProject(path("native.motrack")).has_value());
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    auto* view = dynamic_cast<motrack::MainWindow*>(window.findChild<QTabWidget*>("experimentTabs")->currentWidget());
    ASSERT_NE(view, nullptr);
    ASSERT_TRUE(motrack::test::editMass(*view, 7));
    changeOutside(path("native.motrack"));
    Answers answers({QMessageBox::Cancel, QMessageBox::Yes});
    EXPECT_FALSE(window.saveAll());
    EXPECT_TRUE(window.context()->session().isModified(window.context()->session().sources().front()));
    EXPECT_TRUE(window.saveAll());
    EXPECT_EQ(answers.texts, (QStringList{CHANGED, CHANGED}));
    EXPECT_FALSE(window.context()->session().isModified(window.context()->session().sources().front()));
}

/// Two saved projects in one window: `native.motrack` is in the selected tab, and `other.motrack` in another one.
class SaveOverOpenProject : public SaveConflictQuestion
{
  protected:
    void SetUp() override
    {
        ASSERT_NO_FATAL_FAILURE(SaveConflictQuestion::SetUp());
        ASSERT_TRUE(QDir().mkdir(path("second")));
        {
            motrack::MainWindow window;
            ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
            ASSERT_TRUE(window.saveWorkspace(path("other.motrack")));
        }
        m_Other = adopt("other.motrack");
        const auto own = adopt("native.motrack");
        m_Window = std::make_unique<motrack::WorkspaceWindow>(m_Context);
        m_Window->show();
        m_Context->session().showDocument(own.documents.front());
        ASSERT_TRUE(QTest::qWaitFor([this] { return view() != nullptr; }));
        m_Kept = bytes(path("other.motrack"));
    }
    motrack::WorkspaceSession::OpenedSource adopt(const QString& name)
    {
        auto input = motrack::prepareWorkspaceInput(path(name));
        return motrack::adoptWorkspaceInput(m_Context->session(), input);
    }
    [[nodiscard]] motrack::MainWindow* view() const
    {
        return dynamic_cast<motrack::MainWindow*>(m_Window->findChild<QTabWidget*>("experimentTabs")->currentWidget());
    }
    /// Save as… in the selected tab, as a student does it.
    void saveAs() const
    {
        view()->findChild<QAction*>("saveWorkspace")->trigger();
    }
    /// Where the project of the selected tab saves to now.
    [[nodiscard]] QString target() const
    {
        const auto& session = m_Context->session();
        return QFileInfo(session.nativeSavePath(session.sourceId(session.activeDocument().value_or(QUuid{})))).fileName();
    }

    std::shared_ptr<motrack::WorkspaceContext> m_Context = std::make_shared<motrack::WorkspaceContext>();
    motrack::WorkspaceSession::OpenedSource m_Other;
    std::unique_ptr<motrack::WorkspaceWindow> m_Window;
    QByteArray m_Kept;
};

constexpr auto IN_TAB =
    "other.motrack is open in another tab. Saving over it would replace its saved work. Save your work under another name.";

TEST_F(SaveOverOpenProject, NothingIsWrittenAndTheProjectIsNamed)
{
    Answers answers({QMessageBox::Cancel}, path("other.motrack"));
    saveAs();
    EXPECT_EQ(answers.texts, QStringList{IN_TAB});
    EXPECT_EQ(answers.buttons, (QList<QStringList>{{"Save as…", "Cancel"}}));
    EXPECT_EQ(answers.standard, QMessageBox::Save);
    EXPECT_EQ(bytes(path("other.motrack")), m_Kept);
    EXPECT_EQ(target(), "native.motrack");
}

TEST_F(SaveOverOpenProject, AnotherNameCanBeChosenAtOnce)
{
    Answers answers({QMessageBox::Save}, path("other.motrack"));
    answers.whileOpen = [&]
    {
        answers.name = path("mine.motrack");
    };
    saveAs();
    EXPECT_EQ(answers.texts, QStringList{IN_TAB});
    EXPECT_EQ(bytes(path("other.motrack")), m_Kept);
    EXPECT_TRUE(QFile::exists(path("mine.motrack")));
    EXPECT_EQ(target(), "mine.motrack");
}

TEST_F(SaveOverOpenProject, AHiddenExperimentCountsToo)
{
    ASSERT_TRUE(m_Window->hideDocument(m_Other.documents.front()));
    Answers answers({}, path("other.motrack"));
    saveAs();
    EXPECT_EQ(answers.texts,
              QStringList{"other.motrack is still open, but its tab is hidden. Saving over it would replace its saved work. Save your "
                          "work under another name."});
    EXPECT_EQ(bytes(path("other.motrack")), m_Kept);
}

TEST_F(SaveOverOpenProject, AGroupCountsAsOpenWhileOneOfItsTabsIsShown)
{
    const QString archive = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/multitab-images.trz";
    auto input = motrack::prepareWorkspaceInput(archive);
    const auto group = motrack::adoptWorkspaceInput(m_Context->session(), input);
    ASSERT_EQ(group.documents.size(), 2u);
    const auto file = path("group.motrack");
    {
        motrack::MainWindow editor(m_Context, group.documents.front());
        ASSERT_TRUE(editor.saveWorkspace(file));
    }
    const auto kept = bytes(file);
    m_Context->session().showDocument(group.documents.back());
    EXPECT_FALSE(view()->saveWorkspace(file, true));
    EXPECT_TRUE(view()->statusBar()->currentMessage().startsWith("group.motrack is open in another tab."))
        << view()->statusBar()->currentMessage().toStdString();
    for (const auto document : group.documents)
        m_Context->session().hideDocument(document);
    EXPECT_FALSE(view()->saveWorkspace(file, true));
    EXPECT_TRUE(view()->statusBar()->currentMessage().startsWith("group.motrack is still open, but its tab is hidden."))
        << view()->statusBar()->currentMessage().toStdString();
    EXPECT_EQ(bytes(file), kept);
}

TEST_F(SaveOverOpenProject, AProjectThatIsJustBeingOpenedCountsToo)
{
    ASSERT_TRUE(view()->saveWorkspace(path("third.motrack"), true));
    const auto kept = bytes(path("native.motrack")); // No open project saves to it any more.
    {
        const motrack::OpeningFile opening(m_Context->session().files(), path("native.motrack"));
        EXPECT_FALSE(view()->saveWorkspace(path("native.motrack"), true));
        EXPECT_EQ(view()->statusBar()->currentMessage(),
                  "native.motrack is just being opened. Saving over it would replace its saved work. Save your work under another name.");
        EXPECT_EQ(bytes(path("native.motrack")), kept);
    }
    EXPECT_TRUE(view()->saveWorkspace(path("native.motrack"), true));
}

/// Runs once on the save thread, when the writer looks at the file before it replaces it.
std::function<void()> beforeReplacement;

TEST_F(SaveOverOpenProject, NobodyBeginsToOpenTheFileWhileItIsReplaced)
{
    const auto file = path("new.motrack");
    ASSERT_TRUE(QFile::copy(path("native.motrack"), file));
    std::future<void> opened;
    auto waited = std::future_status::ready;
    beforeReplacement = [&]
    {
        opened = std::async(std::launch::async, [&] { const motrack::OpeningFile opening(m_Context->session().files(), file); });
        waited = opened.wait_for(std::chrono::milliseconds(50));
    };
    const auto cleanup = qScopeGuard(
        []
        {
            motrack::detail::setProtectionObserver(nullptr);
            beforeReplacement = nullptr;
        });
    motrack::detail::setProtectionObserver(
        [](motrack::detail::ProtectionStep step, const QString& checked)
        {
            if (step == motrack::detail::ProtectionStep::Checking && QFileInfo(checked).fileName() == "new.motrack" && beforeReplacement)
                std::exchange(beforeReplacement, nullptr)();
        });
    EXPECT_TRUE(view()->saveWorkspace(file, true));
    ASSERT_TRUE(opened.valid());
    EXPECT_EQ(waited, std::future_status::timeout);
    opened.get(); // It only had to wait.
}

TEST_F(SaveOverOpenProject, TheFirstSaveOfAnImportAsksToo)
{
    const auto import = adopt("lab.trk");
    m_Context->session().showDocument(import.documents.front());
    motrack::MainWindow editor(m_Context, import.documents.front());
    Answers answers({QMessageBox::Cancel}, path("other.motrack"));
    EXPECT_FALSE(editor.saveCurrentWorkspace());
    EXPECT_EQ(answers.texts, QStringList{IN_TAB});
    EXPECT_EQ(bytes(path("other.motrack")), m_Kept);
}

TEST_F(SaveOverOpenProject, AProjectThatIsOpenTwiceStillSavesToItsOwnFile)
{
    (void)adopt("native.motrack");
    EXPECT_TRUE(view()->saveWorkspace(path("native.motrack"), true)) << view()->statusBar()->currentMessage().toStdString();
}

TEST_F(SaveOverOpenProject, AnotherSpellingOfTheNameIsTheSameFile)
{
    ASSERT_TRUE(view()->saveWorkspace(path("native.motrack"), true)); // Its own file, although the name was chosen.
    EXPECT_FALSE(view()->saveWorkspace(path("second/../other.motrack"), true));
    EXPECT_EQ(view()->statusBar()->currentMessage(), IN_TAB);
    if (QFileInfo::exists(path("OTHER.motrack"))) // On this drive, upper and lower case are the same.
    {
        EXPECT_FALSE(view()->saveWorkspace(path("OTHER.motrack"), true));
        EXPECT_EQ(view()->statusBar()->currentMessage(), IN_TAB);
    }
    EXPECT_EQ(bytes(path("other.motrack")), m_Kept);
}

TEST_F(SaveOverOpenProject, ALinkToItIsTheSameFile)
{
    std::error_code error;
    std::filesystem::create_symlink(
        motrack::toFilesystemPath(path("other.motrack")), motrack::toFilesystemPath(path("link.motrack")), error);
    if (error)
        GTEST_SKIP() << "This system does not allow links: " << error.message();
    EXPECT_FALSE(view()->saveWorkspace(path("link.motrack"), true));
    EXPECT_EQ(view()->statusBar()->currentMessage(), IN_TAB);
    EXPECT_EQ(bytes(path("other.motrack")), m_Kept);
}

TEST_F(SaveOverOpenProject, ItsOwnFileAndAFileThatNoProjectSavesToAnyMoreAreNotAskedAbout)
{
    Answers answers({}, path("native.motrack"));
    ASSERT_TRUE(motrack::test::editMass(*view(), 8));
    saveAs();
    EXPECT_FALSE(view()->isWindowModified());
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(path("native.motrack")).project).pointMasses.front().mass, 8);
    // Now this project saves to another file, so the other one may have the old name.
    answers.name = path("moved.motrack");
    saveAs();
    ASSERT_EQ(target(), "moved.motrack");
    auto* tabs = m_Window->findChild<QTabWidget*>("experimentTabs");
    tabs->setCurrentIndex(1 - tabs->currentIndex());
    ASSERT_EQ(target(), "other.motrack");
    answers.name = path("native.motrack");
    saveAs();
    EXPECT_EQ(target(), "native.motrack");
    EXPECT_EQ(answers.texts, QStringList{});
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(path("native.motrack")).project).pointMasses.front().mass, 7);
}

} // namespace
