// The question of a window when a save would replace a file that somebody else changed (#255).

#include "inspector_input.hpp"
#include "main_window.hpp"
#include "workspace_context.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>

#include <functional>
#include <memory>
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

/// Answers the questions about changed files in order, then Cancel. Chooses `name` in a file dialog, and agrees to every
/// other question.
class Answers
{
  public:
    explicit Answers(QList<QMessageBox::StandardButton> answers, QString name = {}) : m_Answers(std::move(answers)), m_Name(std::move(name))
    {
        QObject::connect(&m_Timer, &QTimer::timeout, &m_Timer, [this] { answer(); });
        m_Timer.start(1);
    }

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
            files->selectFile(m_Name);
            EXPECT_TRUE(QTest::qWaitFor([&] { return files->selectedFiles() == QStringList{m_Name}; }, 1500));
            QMetaObject::invokeMethod(files, "accept");
            m_Timer.start(1);
            return;
        }
        auto* question = qobject_cast<QMessageBox*>(modal);
        if (question == nullptr)
            return;
        if (question->objectName() != "changedFileQuestion")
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
    QString m_Name;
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
    const Answers answers({});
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
    const Answers answers({QMessageBox::Yes});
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

TEST_F(SaveConflictQuestion, SaveAsKeepsTheOtherWork)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "native.motrack"));
    changeOutside(path("native.motrack"));
    const auto kept = bytes(path("native.motrack"));
    const Answers answers({QMessageBox::Save}, path("mine.motrack"));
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
    const Answers answers({QMessageBox::Yes});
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
    const Answers answers({});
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
        const Answers answers({QMessageBox::Retry});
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

TEST_F(SaveConflictQuestion, APairAsksAboutBothFilesOnce)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "lab.trk"));
    ASSERT_TRUE(window.saveTrackerProject(path("lab.trk"))) << window.statusBar()->currentMessage().toStdString();
    ASSERT_TRUE(motrack::test::editMass(window, 8));
    changeOutside(path("lab.trk"));
    changeOutside(path("lab.motrack"));
    const Answers answers({QMessageBox::Yes});
    // Save goes to both files as long as the window saves pairs.
    EXPECT_TRUE(window.saveCurrentWorkspace()) << window.statusBar()->currentMessage().toStdString();
    ASSERT_EQ(answers.texts.size(), 1);
    EXPECT_TRUE(answers.texts.front().contains("lab.trk was changed")) << answers.texts.front().toStdString();
    EXPECT_TRUE(answers.texts.front().contains("lab.motrack was changed")) << answers.texts.front().toStdString();
    EXPECT_TRUE(answers.texts.front().endsWith("Replacing them loses those changes.")) << answers.texts.front().toStdString();
    EXPECT_FALSE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, APairWithOneDeletedFileNamesTheOneThatLosesWork)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "lab.trk"));
    ASSERT_TRUE(window.saveTrackerProject(path("lab.trk"))) << window.statusBar()->currentMessage().toStdString();
    ASSERT_TRUE(motrack::test::editMass(window, 8));
    changeOutside(path("lab.trk"));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    const Answers answers({QMessageBox::Yes});
    EXPECT_TRUE(window.saveCurrentWorkspace()) << window.statusBar()->currentMessage().toStdString();
    EXPECT_EQ(answers.texts,
              QStringList{"lab.trk was changed by another window or program since you opened it. lab.motrack was deleted or moved since "
                          "you opened it. Replacing lab.trk loses those changes."});
    EXPECT_EQ(answers.standard, QMessageBox::Cancel);
    EXPECT_TRUE(QFile::exists(path("lab.motrack")));
}

TEST_F(SaveConflictQuestion, APairWithAnUnreadableFileReplacesNeither)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "lab.trk"));
    ASSERT_TRUE(window.saveTrackerProject(path("lab.trk"))) << window.statusBar()->currentMessage().toStdString();
    ASSERT_TRUE(motrack::test::editMass(window, 8));
    changeOutside(path("lab.trk"));
    const auto kept = bytes(path("lab.trk"));
    ASSERT_TRUE(QFile::remove(path("lab.motrack")));
    ASSERT_TRUE(QDir().mkdir(path("lab.motrack")));
    const Answers answers({QMessageBox::Retry});
    EXPECT_FALSE(window.saveCurrentWorkspace());
    ASSERT_EQ(answers.texts.size(), 2);
    EXPECT_EQ(answers.buttons.back(), (QStringList{"Try again", "Save as…", "Cancel"}));
    EXPECT_TRUE(answers.texts.back().endsWith("Save your work under another name.")) << answers.texts.back().toStdString();
    EXPECT_EQ(bytes(path("lab.trk")), kept);
    EXPECT_TRUE(window.isWindowModified());
}

TEST_F(SaveConflictQuestion, SaveAsOfAPairWritesANewPair)
{
    motrack::MainWindow window;
    ASSERT_NO_FATAL_FAILURE(open(window, "lab.trk"));
    ASSERT_TRUE(window.saveTrackerProject(path("lab.trk"))) << window.statusBar()->currentMessage().toStdString();
    ASSERT_TRUE(motrack::test::editMass(window, 8));
    changeOutside(path("lab.trk"));
    const auto kept = bytes(path("lab.trk"));
    const Answers answers({QMessageBox::Save}, path("mine.trk"));
    EXPECT_TRUE(window.saveCurrentWorkspace()) << window.statusBar()->currentMessage().toStdString();
    EXPECT_EQ(answers.texts.size(), 1);
    EXPECT_EQ(bytes(path("lab.trk")), kept);
    EXPECT_TRUE(QFile::exists(path("mine.trk")));
    EXPECT_TRUE(QFile::exists(path("mine.motrack")));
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
    const Answers answers({QMessageBox::Cancel, QMessageBox::Yes});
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
    const Answers answers({QMessageBox::Cancel, QMessageBox::Yes});
    EXPECT_FALSE(window.saveAll());
    EXPECT_TRUE(window.context()->session().isModified(window.context()->session().sources().front()));
    EXPECT_TRUE(window.saveAll());
    EXPECT_EQ(answers.texts, (QStringList{CHANGED, CHANGED}));
    EXPECT_FALSE(window.context()->session().isModified(window.context()->session().sources().front()));
}

} // namespace
