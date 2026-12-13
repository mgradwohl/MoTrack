// Save Tracker project… in a workspace writes only the Tracker file, and never one that was opened (#469).

#include "inspector_input.hpp"
#include "main_window.hpp"
#include "reduced_documents.hpp"
#include "workspace_input.hpp"
#include "workspace_window.hpp"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QPointer>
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

/// Chooses `names` in the file dialogs, in order, and cancels the next one. Answers the questions with `answers`, then
/// with Cancel.
class Script
{
  public:
    explicit Script(QStringList names, QList<QMessageBox::StandardButton> answers = {})
        : m_Names(std::move(names)), m_Answers(std::move(answers))
    {
        QObject::connect(&m_Timer, &QTimer::timeout, &m_Timer, [this] { step(); });
        m_Timer.start(1);
    }

    QStringList offered;   ///< The name in each file dialog when it opened.
    QStringList questions; ///< Object name and text.
    std::function<void()> whileAsking;

  private:
    void step()
    {
        auto* modal = QApplication::activeModalWidget();
        if (auto* files = qobject_cast<QFileDialog*>(modal))
        {
            m_Timer.stop();
            offered.push_back(files->selectedFiles().isEmpty() ? QString{} : QFileInfo(files->selectedFiles().front()).fileName());
            if (m_Names.isEmpty())
                files->reject();
            else
            {
                const auto name = m_Names.takeFirst();
                files->setOption(QFileDialog::DontConfirmOverwrite);
                files->selectFile(name);
                EXPECT_TRUE(QTest::qWaitFor([&] { return files->selectedFiles() == QStringList{name}; }, 1500));
                QMetaObject::invokeMethod(files, "accept");
            }
            m_Timer.start(1);
        }
        else if (auto* question = qobject_cast<QMessageBox*>(modal))
        {
            questions.push_back(question->objectName() + ": " + question->text());
            const QPointer<QMessageBox> open(question);
            if (whileAsking)
                std::exchange(whileAsking, nullptr)();
            if (!open)
                return;
            auto* button = open->button(m_Answers.isEmpty() ? QMessageBox::Cancel : m_Answers.takeFirst());
            if (button)
                button->click();
            else
            {
                ADD_FAILURE() << "An unexpected question: " << open->text().toStdString();
                open->reject();
            }
        }
    }

    QStringList m_Names;
    QList<QMessageBox::StandardButton> m_Answers;
    QTimer m_Timer;
};

class TrackerOnlySaveCommand : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        const auto fixture = [](const QString& name)
        {
            return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
        };
        ASSERT_TRUE(m_Directory.isValid());
        ASSERT_TRUE(QDir(m_Directory.path()).mkdir("images"));
        for (const auto& name : QDir(fixture("images")).entryList(QDir::Files))
            ASSERT_TRUE(QFile::copy(fixture("images/" + name), path("images/" + name)));
        ASSERT_TRUE(QFile::copy(fixture("linked-images.trk"), path("lab.trk")));
        original = bytes(path("lab.trk"));
        window = std::make_unique<motrack::WorkspaceWindow>();
        window->show();
        ASSERT_TRUE(window->openProject(path("lab.trk")));
        ASSERT_TRUE(QTest::qWaitFor([&] { return editor() != nullptr; }));
        ASSERT_TRUE(motrack::test::editMass(*editor(), 5));
    }

    [[nodiscard]] QString path(const QString& name) const
    {
        return QDir(QFileInfo(m_Directory.path()).canonicalFilePath()).filePath(name);
    }
    [[nodiscard]] motrack::MainWindow* editor() const
    {
        return dynamic_cast<motrack::MainWindow*>(window->findChild<QTabWidget*>("experimentTabs")->currentWidget());
    }
    void save() const
    {
        editor()->findChild<QAction*>("saveTrackerProject")->trigger();
    }
    [[nodiscard]] std::string message() const
    {
        return editor()->statusBar()->currentMessage().toStdString();
    }
    [[nodiscard]] QStringList projects() const
    {
        return QDir(m_Directory.path()).entryList({"*.trk", "*.motrack"}, QDir::Files, QDir::Name);
    }
    [[nodiscard]] static double mass(const QString& tracker)
    {
        return motrack::test::reduced(motrack::importTrackerDocument(tracker).project).pointMasses.front().mass;
    }

    QByteArray original;
    std::unique_ptr<motrack::WorkspaceWindow> window;

  private:
    QTemporaryDir m_Directory;
};

TEST_F(TrackerOnlySaveCommand, WritesACopyAndLeavesTheProjectAsItIs)
{
    auto& session = window->context()->session();
    const auto source = session.sources().front();
    Script script({path("lab (2).trk"), path("lab (2).trk")});
    save();
    EXPECT_EQ(script.offered, QStringList{"lab (2).trk"}); // A free name, because lab.trk was opened.
    EXPECT_EQ(message(), "lab (2).trk saved for Tracker. Your MoTrack project is not changed.");
    EXPECT_DOUBLE_EQ(mass(path("lab (2).trk")), 5);
    EXPECT_EQ(projects(), (QStringList{"lab (2).trk", "lab.trk"}));
    EXPECT_TRUE(session.isModified(source));
    EXPECT_TRUE(session.nativeSavePath(source).isEmpty());
    EXPECT_TRUE(editor()->isWindowModified());

    // The session wrote that file, so it can write it again.
    ASSERT_TRUE(motrack::test::editMass(*editor(), 6));
    save();
    EXPECT_DOUBLE_EQ(mass(path("lab (2).trk")), 6);
    EXPECT_TRUE(script.questions.isEmpty()) << script.questions.join('\n').toStdString();
    EXPECT_EQ(bytes(path("lab.trk")), original);
}

TEST_F(TrackerOnlySaveCommand, RefusesTheOpenedFileAndAsksForAnotherName)
{
    {
        Script script({path("lab.trk"), path("copy.trk")}, {QMessageBox::Save});
        save();
        ASSERT_EQ(script.questions.size(), 1);
        EXPECT_EQ(script.questions.front().toStdString(),
                  "trackerNameQuestion: lab.trk was opened in MoTrack, and MoTrack never changes a Tracker file that you open. Save the "
                  "Tracker file under another name.");
        EXPECT_DOUBLE_EQ(mass(path("copy.trk")), 5);
    }
    {
        Script script({path("lab.trk")}); // Cancel ends it.
        save();
        EXPECT_EQ(script.questions.size(), 1);
        EXPECT_EQ(script.offered.size(), 1);
    }
    EXPECT_EQ(projects(), (QStringList{"copy.trk", "lab.trk"}));
    EXPECT_EQ(bytes(path("lab.trk")), original);
}

TEST_F(TrackerOnlySaveCommand, AsksBeforeItReplacesAFileThatSomebodyElseChanged)
{
    const auto copy = path("copy.trk");
    {
        Script script({copy});
        save();
    }
    const auto change = [&]
    {
        QFile file(copy);
        ASSERT_TRUE(file.open(QIODevice::Append) && file.write("\n") == 1);
    };
    change();
    const auto theirs = bytes(copy);
    ASSERT_TRUE(motrack::test::editMass(*editor(), 6));
    {
        Script script({copy});
        save();
        ASSERT_EQ(script.questions.size(), 1);
        EXPECT_TRUE(script.questions.front().startsWith("changedFileQuestion: copy.trk was changed by another"))
            << script.questions.front().toStdString();
        EXPECT_EQ(bytes(copy), theirs);
    }
    {
        Script script({copy, path("mine.trk")}, {QMessageBox::Save}); // Save as…
        save();
        EXPECT_EQ(script.offered.size(), 2);
        EXPECT_DOUBLE_EQ(mass(path("mine.trk")), 6);
        EXPECT_EQ(bytes(copy), theirs);
    }
    {
        // Replace is only for what the question was about.
        Script script({copy}, {QMessageBox::Yes, QMessageBox::Yes});
        script.whileAsking = change;
        save();
        EXPECT_EQ(script.questions.size(), 2);
        EXPECT_DOUBLE_EQ(mass(copy), 6);
    }
}

TEST_F(TrackerOnlySaveCommand, TellsAboutAMoTrackFileWithTheSameName)
{
    {
        QFile other(path("other.motrack"));
        ASSERT_TRUE(other.open(QIODevice::WriteOnly) && other.write("another project") > 0);
    }
    Script script({path("other.trk")});
    save();
    EXPECT_EQ(message(),
              "other.trk saved for Tracker. other.motrack is next to it, so MoTrack asks which one to open when you open other.trk.");
    EXPECT_EQ(bytes(path("other.motrack")), "another project");
}

TEST_F(TrackerOnlySaveCommand, SurvivesAWindowThatIsClosedWhileItAsks)
{
    Script script({path("lab.trk")}, {QMessageBox::Save});
    script.whileAsking = [&]
    {
        window.reset();
    };
    const QPointer<motrack::MainWindow> view(editor());
    EXPECT_FALSE(view->exportTrackerFile());
    EXPECT_FALSE(view);
    EXPECT_EQ(bytes(path("lab.trk")), original);
    EXPECT_EQ(projects(), QStringList{"lab.trk"});
}

} // namespace
