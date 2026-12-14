#include "capture_dialog.hpp"
#include "capture_folder.hpp"
#include "recording_folder.hpp"
#include "recording_state.hpp"
#include "reduced_documents.hpp"
#include "replacement_calls.hpp"
#include "video_reader.hpp"
#include "workspace_window.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QMediaFormat>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QProgressDialog>
#include <QPushButton>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QVideoFrame>
#include <QVideoFrameFormat>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace
{

using State = motrack::CaptureDialog::State;

// Camera times (µs) with uneven intervals, and the frame times MoTrack must report for them: relative
// to the first frame, at the movie's 1/90000 s timescale. Never a nominal frame rate.
constexpr std::array<qint64, 5> CAMERA_TIMES{5'000'000, 5'033'333, 5'070'000, 5'099'000, 5'140'500};
constexpr std::array<double, 5> FRAME_TIMES{0.0, 3000.0 / 90000, 6300.0 / 90000, 8910.0 / 90000, 12645.0 / 90000};

/// A deterministic camera: devices, formats, permission and the frame-time field are fields; frames are
/// delivered on demand from another thread (Qt 6.8 uses the GUI thread; the sink must cope with either).
class FakeCamera final : public motrack::CameraSource
{
  public:
    QList<motrack::CameraDevice> cameras{
        {.id = "bench",
         .description = "Bench camera",
         .isDefault = true,
         .formats = {{.resolution = {32, 24}, .minimumFrameRate = 15, .maximumFrameRate = 60, .pixelFormat = "YUYV"},
                     {.resolution = {64, 48}, .minimumFrameRate = 30, .maximumFrameRate = 30, .pixelFormat = "NV12"},
                     {.resolution = {64, 48}, .minimumFrameRate = 30, .maximumFrameRate = 30, .pixelFormat = "NV12"}}},
        {.id = "spare",
         .description = "Spare camera",
         .isDefault = false,
         .formats = {{.resolution = {16, 12}, .minimumFrameRate = 0, .maximumFrameRate = 0, .pixelFormat = "MJPEG"}}}};
    motrack::CameraAccess permission = motrack::CameraAccess::Granted;
    motrack::CameraAccess answer = motrack::CameraAccess::Granted;
    motrack::FrameTimeField timeField = motrack::FrameTimeField::StartTime;
    QByteArray device;
    int format = -2;
    int starts = 0;
    int requests = 0;
    bool running = false;

    [[nodiscard]] QList<motrack::CameraDevice> devices() const override
    {
        return cameras;
    }
    [[nodiscard]] motrack::CameraAccess access() const override
    {
        return permission;
    }
    void requestAccess() override
    {
        ++requests;
        QTimer::singleShot(0,
                           this,
                           [this]
                           {
                               permission = answer;
                               Q_EMIT accessChanged();
                           });
    }
    void start(const QByteArray& id, int index, FrameSink frames) override
    {
        device = id;
        format = index;
        ++starts;
        m_Sink = std::move(frames);
        running = true;
        QTimer::singleShot(0,
                           this,
                           [this]
                           {
                               if (running)
                                   Q_EMIT started();
                           });
    }
    void stop() override
    {
        running = false;
        m_Sink = {};
    }
    [[nodiscard]] motrack::FrameTimeField frameTimeField() const override
    {
        return timeField;
    }
    void deliver(const QVideoFrame& frame) const
    {
        if (!m_Sink)
            return;
        std::thread([sink = m_Sink, frame] { sink(frame); }).join();
    }
    void deliver(QColor color, qint64 time, qint64 end = -1, QSize size = {64, 48}) const
    {
        QImage image(size, QImage::Format_RGB32);
        image.fill(color);
        QVideoFrame frame(image);
        frame.setStartTime(time);
        frame.setEndTime(end);
        deliver(frame);
    }

  private:
    FrameSink m_Sink;
};

QString fixture(const char* name)
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/" + name;
}

template <typename Widget> Widget* child(const QObject& owner, const char* name)
{
    auto* widget = owner.findChild<Widget*>(name);
    if (!widget)
        throw std::runtime_error(std::string("Missing ") + name);
    return widget;
}

bool waitForState(const motrack::CaptureDialog& dialog, State state)
{
    return QTest::qWaitFor([&] { return dialog.state() == state; });
}

QString statusText(const motrack::CaptureDialog& dialog)
{
    return child<QLabel>(dialog, "captureStatus")->text();
}

void record(motrack::CaptureDialog& dialog, const FakeCamera& camera, std::size_t frames = CAMERA_TIMES.size())
{
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_EQ(dialog.state(), State::Recording);
    for (std::size_t frame = 0; frame < frames; ++frame)
        camera.deliver(QColor::fromHsv(static_cast<int>(frame) * 60, 200, 200), CAMERA_TIMES.at(frame));
}

// Answers the close question with the given buttons in turn, as a user would, then Cancel; count() is
// the number of questions asked.
class DiscardAnswers
{
  public:
    explicit DiscardAnswers(std::vector<QMessageBox::StandardButton> answers) : m_Answers(std::move(answers))
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         [this]
                         {
                             auto* question = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
                             if (question && question->objectName() == "captureDiscardQuestion")
                             {
                                 const auto answer = m_Next < m_Answers.size() ? m_Answers[m_Next] : QMessageBox::Cancel;
                                 ++m_Next;
                                 question->button(answer)->click();
                             }
                         });
        m_Timer.start(1);
    }
    [[nodiscard]] std::size_t count() const
    {
        return m_Next;
    }

  private:
    QTimer m_Timer;
    std::vector<QMessageBox::StandardButton> m_Answers;
    std::size_t m_Next = 0;
};

/// The folders in which recordings wait. Never the user's own ones.
struct Waiting
{
    QTemporaryDir data;
    QTemporaryDir temporary;
    [[nodiscard]] motrack::RecordingBases bases() const
    {
        return {.data = data.path(), .temporary = temporary.path()};
    }
    /// The folders of recordings in MoTrack's own folder.
    [[nodiscard]] QStringList folders() const
    {
        return QDir(data.filePath("MoTrack/recordings")).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    }
};

// A workspace with a fake camera; every recording saves into captures, never the user's Movies folder.
struct Capture
{
    QTemporaryDir captures;
    Waiting waiting;
    std::unique_ptr<motrack::WorkspaceWindow> window = std::make_unique<motrack::WorkspaceWindow>();
    QPointer<FakeCamera> camera;
    QPointer<motrack::CaptureDialog> dialog;

    Capture()
    {
        window->setCameraSourceFactory(
            [this]
            {
                auto source = std::make_unique<FakeCamera>();
                camera = source.get();
                return source;
            });
        window->setRecordingBases(waiting.bases());
        window->show();
    }
    void open()
    {
        child<QAction>(*window, "workspaceCaptureCamera")->trigger();
        dialog = window->findChild<motrack::CaptureDialog*>();
        if (dialog)
            dialog->setCaptureFolders({captures.path()});
        if (!dialog || !waitForState(*dialog, State::Previewing))
            throw std::runtime_error("The capture window did not start previewing.");
    }
};

TEST(CameraCapture, SavesEachRecordingAutomaticallyAndOpensItWithCameraFrameTimes)
{
    Capture capture;
    capture.open();
    auto& dialog = *capture.dialog;
    // The captures folder does not exist yet; saving creates it.
    const auto folder = capture.captures.filePath(QString::fromUtf8("Movies 測定/MoTrack"));
    dialog.setCaptureFolders({folder});
    EXPECT_EQ(capture.window->captureFromCamera(), capture.dialog.data()); // One capture window at a time.
    EXPECT_EQ(capture.camera->device, "bench");
    EXPECT_EQ(capture.camera->format, -1);
    capture.camera->deliver(Qt::red, 0);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !dialog.previewImage().isNull(); }));
    EXPECT_EQ(dialog.previewImage().size(), QSize(64, 48));
    EXPECT_GT(qRed(dialog.previewImage().pixel(10, 10)), 200);

    QSignalSpy opened(capture.window->context().get(), &motrack::WorkspaceContext::inputOpened);
    record(dialog, *capture.camera);
    const auto clip = dialog.temporaryRecording();
    EXPECT_TRUE(QFileInfo(clip).absoluteDir().exists());
    EXPECT_FALSE(child<QComboBox>(dialog, "captureCamera")->isEnabled());
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QLabel>(dialog, "captureElapsed")->text().contains("Frames 5"); }));
    child<QPushButton>(dialog, "captureRecord")->click();
    // One step, as in Tracker: saved under a timestamped name and opened, with the window ready for more.
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    const auto saved = dialog.lastSavedRecording();
    EXPECT_EQ(QFileInfo(saved).absolutePath(), QDir(folder).absolutePath());
    EXPECT_TRUE(QRegularExpression(R"(^Capture \d{4}-\d{2}-\d{2} \d{2}-\d{2}-\d{2}\.mov$)").match(QFileInfo(saved).fileName()).hasMatch())
        << QFileInfo(saved).fileName().toStdString();
    EXPECT_EQ(QDir(folder).entryList(QDir::Files | QDir::Hidden), QStringList{QFileInfo(saved).fileName()}); // No part file.
    ASSERT_TRUE(dialog.recording());
    EXPECT_EQ(dialog.recording()->path, saved);
    EXPECT_EQ(dialog.recording()->frames, 5);
    EXPECT_EQ(dialog.recording()->dropped, 0);
    EXPECT_EQ(dialog.recording()->duration, std::chrono::microseconds{140'500});
    EXPECT_EQ(dialog.recording()->clock, motrack::CaptureClock::Camera);
    EXPECT_TRUE(capture.dialog);
    EXPECT_EQ(dialog.state(), State::Previewing);
    EXPECT_TRUE(statusText(dialog).contains("Recorded 5 frames"));
    EXPECT_TRUE(statusText(dialog).contains(QString("Saved as %1").arg(QDir::toNativeSeparators(saved))));
    EXPECT_FALSE(QFileInfo::exists(clip));
    EXPECT_FALSE(QFileInfo(clip).absoluteDir().exists());
    EXPECT_TRUE(capture.window->statusBar()->currentMessage().contains("Recording saved"));

    // The experiment's movie is the saved file, never the temporary one.
    const auto document = capture.window->currentDocument();
    ASSERT_TRUE(document);
    auto& session = capture.window->context()->session();
    const auto& experiment = session.document(*document);
    EXPECT_TRUE(experiment.movie);
    EXPECT_EQ(QFileInfo(session.sourcePath(session.sourceId(*document))).canonicalFilePath(), QFileInfo(saved).canonicalFilePath());
    EXPECT_EQ(motrack::test::reduced(experiment.project).clip.stepCount, 5);
    EXPECT_FALSE(motrack::test::reduced(experiment.project).clip.frameDurationMs); // Frame times come from the file, not a nominal rate.
    ASSERT_EQ(experiment.movieFrameTimes.size(), FRAME_TIMES.size());
    for (std::size_t frame = 0; frame < FRAME_TIMES.size(); ++frame)
        EXPECT_NEAR(experiment.movieFrameTimes.at(frame), FRAME_TIMES.at(frame), 1e-9) << frame;
    EXPECT_GT(std::abs((experiment.movieFrameTimes[2] - experiment.movieFrameTimes[1]) -
                       (experiment.movieFrameTimes[1] - experiment.movieFrameTimes[0])),
              1e-3);

    // A second take gets its own file, and a saved clip needs no question on closing.
    record(dialog, *capture.camera, 2);
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 2; }));
    EXPECT_NE(dialog.lastSavedRecording(), saved);
    EXPECT_EQ(QDir(folder).entryList(QDir::Files).size(), 2);
    DiscardAnswers answers({});
    dialog.reject();
    EXPECT_EQ(answers.count(), 0u);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !capture.dialog; }));
}

TEST(CameraCapture, AsksForALocationWhenChosenOrWhenTheCapturesFolderCannotBeCreated)
{
    QTemporaryDir temporary;
    Capture capture;
    capture.open();
    auto& dialog = *capture.dialog;
    QSignalSpy opened(capture.window->context().get(), &motrack::WorkspaceContext::inputOpened);
    const auto choose = [&](const QString& path)
    {
        auto* chooser = child<QFileDialog>(dialog, "captureSaveDialog");
        // Qt leaves a focused filename editor unchanged in selectFile().
        if (auto* focused = chooser->focusWidget())
            focused->clearFocus();
        chooser->selectFile(path);
        if (!QTest::qWaitFor([&] { return chooser->selectedFiles() == QStringList{path}; }, 1500))
            throw std::runtime_error("The Save dialog did not take the file name.");
        QMetaObject::invokeMethod(chooser, "accept");
    };

    // "Ask where to save each recording" offers the Save dialog (Save As) before the clip opens.
    child<QCheckBox>(dialog, "captureAskLocation")->setChecked(true);
    record(dialog, *capture.camera);
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(waitForState(dialog, State::Recorded));
    EXPECT_TRUE(child<QPushButton>(dialog, "captureSave")->isVisible());
    const auto chosen = temporary.filePath(QString::fromUtf8("lab clip 測定.mov"));
    choose(chosen);
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    EXPECT_EQ(dialog.lastSavedRecording(), QFileInfo(chosen).absoluteFilePath());
    EXPECT_TRUE(QFileInfo::exists(chosen));
    EXPECT_EQ(dialog.state(), State::Previewing);

    // A captures folder that cannot be created says so and falls back to asking for a location.
    child<QCheckBox>(dialog, "captureAskLocation")->setChecked(false);
    QFile blocker(temporary.filePath("not a folder"));
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    blocker.close();
    dialog.setCaptureFolders({temporary.filePath("not a folder/MoTrack")});
    record(dialog, *capture.camera);
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(waitForState(dialog, State::Recorded));
    EXPECT_TRUE(statusText(dialog).contains("Could not create the captures folder"));
    const auto clip = dialog.temporaryRecording();
    child<QFileDialog>(dialog, "captureSaveDialog")->reject();
    // A destination that cannot be written keeps the recording for another try.
    dialog.saveRecording(temporary.filePath("missing/clip.mov"));
    ASSERT_TRUE(QTest::qWaitFor([&] { return dialog.state() == State::Recorded && statusText(dialog).contains("Could not save"); }));
    EXPECT_TRUE(QFileInfo::exists(clip));
    EXPECT_EQ(opened.count(), 1);
    const auto second = temporary.filePath("second.mov");
    child<QPushButton>(dialog, "captureSave")->click();
    choose(second);
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 2; }));
    EXPECT_TRUE(QFileInfo::exists(second));
    EXPECT_FALSE(QFileInfo::exists(clip));
    EXPECT_EQ(capture.window->context()->session().sources().size(), 2u);
}

TEST(CameraCapture, ClosingAsksToKeepOrDiscardAnUnsavedRecording)
{
    {
        // Cancel asks first: carry on, or discard.
        Capture capture;
        capture.open();
        record(*capture.dialog, *capture.camera, 2);
        const auto folder = QFileInfo(capture.dialog->temporaryRecording()).absolutePath();
        ASSERT_TRUE(QDir(folder).exists());
        {
            DiscardAnswers answers({QMessageBox::Cancel});
            child<QPushButton>(*capture.dialog, "captureCancel")->click();
            EXPECT_EQ(answers.count(), 1u);
        }
        EXPECT_EQ(capture.dialog->state(), State::Recording);
        EXPECT_TRUE(QDir(folder).exists());
        {
            DiscardAnswers answers({QMessageBox::Discard});
            child<QPushButton>(*capture.dialog, "captureCancel")->click();
            EXPECT_EQ(answers.count(), 1u);
        }
        ASSERT_TRUE(QTest::qWaitFor([&] { return !capture.dialog; }));
        EXPECT_FALSE(QDir(folder).exists());
        EXPECT_FALSE(capture.camera);
        EXPECT_TRUE(capture.window->context()->session().sources().empty());
        EXPECT_TRUE(QDir(capture.captures.path()).entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    }
    {
        // Stop and keep: the clip is saved and opened, then the window closes.
        Capture capture;
        capture.open();
        QSignalSpy opened(capture.window->context().get(), &motrack::WorkspaceContext::inputOpened);
        record(*capture.dialog, *capture.camera, 3);
        {
            DiscardAnswers answers({QMessageBox::Save});
            child<QPushButton>(*capture.dialog, "captureCancel")->click();
            EXPECT_EQ(answers.count(), 1u);
        }
        ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1 && !capture.dialog; }));
        EXPECT_EQ(QDir(capture.captures.path()).entryList(QDir::Files).size(), 1);
    }
    {
        // Closing the workspace asks too; keeping the recording cancels the close and opens the clip.
        Capture capture;
        capture.open();
        QSignalSpy opened(capture.window->context().get(), &motrack::WorkspaceContext::inputOpened);
        record(*capture.dialog, *capture.camera, 3);
        {
            DiscardAnswers answers({QMessageBox::Cancel});
            EXPECT_FALSE(capture.window->close());
            EXPECT_EQ(answers.count(), 1u);
        }
        EXPECT_TRUE(capture.window->isVisible());
        EXPECT_EQ(capture.dialog->state(), State::Recording);
        {
            DiscardAnswers answers({QMessageBox::Save});
            EXPECT_FALSE(capture.window->close());
            EXPECT_EQ(answers.count(), 1u);
        }
        EXPECT_TRUE(capture.window->statusBar()->currentMessage().contains("recording is kept"));
        ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1 && !capture.dialog; }));
        EXPECT_EQ(capture.window->context()->session().sources().size(), 1u);
        DiscardAnswers answers({});
        EXPECT_TRUE(capture.window->close());
        EXPECT_EQ(answers.count(), 0u);
    }
    {
        // Discarding from the workspace close removes the clip.
        Capture capture;
        capture.open();
        record(*capture.dialog, *capture.camera, 3);
        const auto folder = QFileInfo(capture.dialog->temporaryRecording()).absolutePath();
        {
            DiscardAnswers answers({QMessageBox::Discard});
            EXPECT_TRUE(capture.window->close());
            EXPECT_EQ(answers.count(), 1u);
        }
        ASSERT_TRUE(QTest::qWaitFor([&] { return !capture.dialog; }));
        EXPECT_FALSE(QDir(folder).exists());
    }
    {
        // Destroying the workspace mid-recording is no choice of the student: the movie is finished and kept.
        Capture capture;
        capture.open();
        record(*capture.dialog, *capture.camera, 3);
        const auto folder = QFileInfo(capture.dialog->temporaryRecording()).absolutePath();
        capture.window.reset();
        EXPECT_FALSE(capture.dialog);
        EXPECT_EQ(capture.waiting.folders(), QStringList{QFileInfo(folder).fileName()});
        const std::atomic_bool cancelled{false};
        const auto index = motrack::buildMovieIndex(folder + "/capture.mov", motrack::VideoOrientation::Display, cancelled);
        EXPECT_EQ(index.frameTimes.size(), 3U);
    }
    {
        // Esc on a finished clip that waits for its location asks; discarding removes it.
        Capture capture;
        capture.open();
        child<QCheckBox>(*capture.dialog, "captureAskLocation")->setChecked(true);
        record(*capture.dialog, *capture.camera);
        child<QPushButton>(*capture.dialog, "captureRecord")->click();
        ASSERT_TRUE(waitForState(*capture.dialog, State::Recorded));
        child<QFileDialog>(*capture.dialog, "captureSaveDialog")->reject();
        const auto clip = capture.dialog->temporaryRecording();
        EXPECT_EQ(child<QPushButton>(*capture.dialog, "captureCancel")->text(), "Discard and close");
        const auto escape = [&]
        {
            QTest::keyPress(capture.dialog.data(), Qt::Key_Escape);
            if (capture.dialog)
                QTest::keyRelease(capture.dialog.data(), Qt::Key_Escape);
        };
        {
            DiscardAnswers answers({QMessageBox::Cancel});
            escape();
            EXPECT_EQ(answers.count(), 1u);
        }
        ASSERT_TRUE(capture.dialog);
        EXPECT_EQ(capture.dialog->state(), State::Recorded);
        EXPECT_TRUE(QFileInfo::exists(clip));
        {
            DiscardAnswers answers({QMessageBox::Discard});
            escape();
            EXPECT_EQ(answers.count(), 1u);
        }
        ASSERT_TRUE(QTest::qWaitFor([&] { return !capture.dialog; }));
        EXPECT_FALSE(QFileInfo::exists(clip));
        EXPECT_TRUE(capture.waiting.folders().isEmpty());
        EXPECT_TRUE(capture.window->context()->session().sources().empty());
    }
    {
        // Nothing to lose: closing while previewing does not ask.
        Capture capture;
        capture.open();
        DiscardAnswers answers({});
        capture.dialog->reject();
        EXPECT_EQ(answers.count(), 0u);
        ASSERT_TRUE(QTest::qWaitFor([&] { return !capture.dialog; }));
    }
}

/// Nobody can make a folder in this one. Some users still can, such as root.
class Unwritable
{
  public:
    explicit Unwritable(QString folder) : m_Folder(std::move(folder))
    {
#ifdef Q_OS_WIN
        // Deleting the folder itself stays allowed.
        if (QProcess::execute("icacls", {QDir::toNativeSeparators(m_Folder), "/deny", "*S-1-1-0:(AD)"}) != 0)
#else
        if (!QFile::setPermissions(m_Folder, QFileDevice::ReadOwner | QFileDevice::ExeOwner))
#endif
            throw std::runtime_error("Could not protect a test folder.");
    }
    ~Unwritable()
    {
#ifndef Q_OS_WIN
        QFile::setPermissions(m_Folder, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
#endif
    }
    Unwritable(const Unwritable&) = delete;
    Unwritable& operator=(const Unwritable&) = delete;
    Unwritable(Unwritable&&) = delete;
    Unwritable& operator=(Unwritable&&) = delete;

  private:
    QString m_Folder;
};

TEST(CameraCapture, UsesTheTemporaryFolderIfItsOwnCannotBeWritten)
{
    Capture capture;
    capture.open();
    const auto own = capture.waiting.data.filePath("MoTrack/recordings");
    ASSERT_TRUE(QFileInfo(own).isDir());
    const Unwritable locked(own);
    if (QDir(own).mkdir("probe"))
        GTEST_SKIP() << "This user can write everywhere.";
    auto* note = child<QLabel>(*capture.dialog, "capturePlaceNote");
    EXPECT_TRUE(note->isHidden());
    auto* button = child<QPushButton>(*capture.dialog, "captureRecord");
    button->click();
    EXPECT_EQ(capture.dialog->state(), State::Previewing); // The student reads the note first.
    EXPECT_FALSE(note->isHidden());
    record(*capture.dialog, *capture.camera, 3);
    EXPECT_FALSE(note->isHidden());
    EXPECT_TRUE(QDir::fromNativeSeparators(capture.dialog->temporaryRecording()).startsWith(capture.waiting.temporary.path() + '/'));
    QSignalSpy opened(capture.window->context().get(), &motrack::WorkspaceContext::inputOpened);
    button->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
}

TEST(CameraCapture, MacOsFrameTimesComeFromEndTimeAndADisconnectedCameraKeepsTheClip)
{
    // Qt 6.8 to 6.11's AVFoundation camera puts the previous frame's time in startTime and the frame's
    // own in endTime; reading startTime would shift every interval by one frame.
    QTemporaryDir captures;
    auto source = std::make_unique<FakeCamera>();
    auto* camera = source.get();
    camera->timeField = motrack::FrameTimeField::EndTime;
    const Waiting waiting;
    motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
    dialog.setCaptureFolders({captures.path()});
    ASSERT_TRUE(waitForState(dialog, State::Previewing));
    child<QPushButton>(dialog, "captureRecord")->click();
    for (std::size_t frame = 0; frame < CAMERA_TIMES.size(); ++frame)
        camera->deliver(Qt::red, CAMERA_TIMES.at(frame == 0 ? 0 : frame - 1), CAMERA_TIMES.at(frame));
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QLabel>(dialog, "captureElapsed")->text().contains("Frames 5"); }));
    // V4L2 reports an unplugged camera only by its disappearance from the device list.
    camera->cameras.removeFirst();
    Q_EMIT camera->devicesChanged();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !dialog.lastSavedRecording().isEmpty(); }));
    ASSERT_TRUE(dialog.recording());
    EXPECT_EQ(dialog.recording()->frames, 5);
    EXPECT_EQ(dialog.state(), State::Unavailable);
    EXPECT_TRUE(statusText(dialog).contains("camera stopped during the recording"));
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(dialog.lastSavedRecording(), motrack::VideoOrientation::Display, cancelled);
    ASSERT_EQ(index.frameTimes.size(), FRAME_TIMES.size());
    for (std::size_t frame = 0; frame < FRAME_TIMES.size(); ++frame)
        EXPECT_NEAR(index.frameTimes.at(frame), FRAME_TIMES.at(frame), 1e-9) << frame;
}

TEST(CameraCapture, ReportsStalledCamerasGapsAndEndsAClipWhenTheFrameSizeChanges)
{
    QTemporaryDir captures;
    auto source = std::make_unique<FakeCamera>();
    auto* camera = source.get();
    const Waiting waiting;
    motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
    dialog.setCaptureFolders({captures.path()});
    dialog.setStallWarningAfter(std::chrono::milliseconds(50));
    ASSERT_TRUE(waitForState(dialog, State::Previewing));
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return statusText(dialog).contains("No frames have arrived"); }, 5000));
    // A frame clears the warning. Intervals 10, 10, 10 and 40 ms: one exceeds 1.5 times the 10 ms median.
    for (const qint64 time : {0, 10'000, 20'000, 30'000, 70'000})
        camera->deliver(Qt::green, time);
    ASSERT_TRUE(QTest::qWaitFor([&] { return child<QLabel>(dialog, "captureElapsed")->text().contains("Frames 5"); }));
    EXPECT_FALSE(statusText(dialog).contains("No frames have arrived"));
    // A new frame size ends the clip at the last frame of the original size, instead of scaling it.
    camera->deliver(Qt::green, 80'000, -1, {32, 24});
    ASSERT_TRUE(QTest::qWaitFor([&] { return !dialog.lastSavedRecording().isEmpty(); }));
    ASSERT_TRUE(dialog.recording());
    EXPECT_TRUE(dialog.recording()->sizeChanged);
    EXPECT_EQ(dialog.recording()->frames, 5);
    EXPECT_EQ(dialog.recording()->gaps, 1);
    EXPECT_EQ(dialog.recording()->medianInterval, std::chrono::microseconds{10'000});
    EXPECT_EQ(dialog.recording()->longestInterval, std::chrono::microseconds{40'000});
    EXPECT_TRUE(statusText(dialog).contains("changed its frame size"));
    EXPECT_TRUE(statusText(dialog).contains("longer than 1.5 times the median"));

    using std::chrono::microseconds;
    EXPECT_EQ(motrack::captureIntervals({}).gaps, 0);
    EXPECT_EQ(motrack::captureIntervals({microseconds{5}}).median, microseconds{0});
    const auto even = motrack::captureIntervals({microseconds{0}, microseconds{10}, microseconds{30}, microseconds{45}});
    EXPECT_EQ(even.median, microseconds{15});
    EXPECT_EQ(even.longest, microseconds{20});
    EXPECT_EQ(even.gaps, 0); // 20 is not more than 1.5 × 15.
}

TEST(CameraCapture, QtsMediaBackendLoadsBesideMoTracksFFmpeg)
{
    // Loads Qt Multimedia's FFmpeg backend (and Qt's own FFmpeg libraries) without opening a camera, then
    // decodes with MoTrack's FFmpeg in the same process.
    EXPECT_FALSE(QMediaFormat().supportedFileFormats(QMediaFormat::Decode).isEmpty());
    const std::atomic_bool cancelled{false};
    const auto index = motrack::buildMovieIndex(fixture("vfr.mp4"), motrack::VideoOrientation::Display, cancelled);
    EXPECT_EQ(index.frameCount, 4);
    EXPECT_NEAR(index.frameTimes.back(), 0.328, 1e-12);
}
TEST(CameraCapture, FailedRecordingsChangeNothingAndALostCameraKeepsWhatWasRecorded)
{
    Capture capture;
    capture.open();
    auto& dialog = *capture.dialog;
    QSignalSpy opened(capture.window->context().get(), &motrack::WorkspaceContext::inputOpened);
    // Stopping before any frame arrives records nothing.
    child<QPushButton>(dialog, "captureRecord")->click();
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return dialog.state() == State::Previewing && statusText(dialog).contains("No frames"); }));
    EXPECT_TRUE(dialog.temporaryRecording().isEmpty());
    EXPECT_TRUE(capture.window->context()->session().sources().empty());
    EXPECT_TRUE(QDir(capture.captures.path()).entryList(QDir::Files).isEmpty());

    // A camera that stops mid-recording keeps the frames recorded so far, saved and opened as usual.
    record(dialog, *capture.camera, 2);
    const auto folder = QFileInfo(dialog.temporaryRecording()).absolutePath();
    Q_EMIT capture.camera->failed("unplugged");
    EXPECT_EQ(dialog.state(), State::Finishing);
    EXPECT_TRUE(statusText(dialog).contains("unplugged"));
    ASSERT_TRUE(QTest::qWaitFor([&] { return opened.count() == 1; }));
    ASSERT_TRUE(dialog.recording());
    EXPECT_EQ(dialog.recording()->frames, 2);
    EXPECT_EQ(dialog.state(), State::Unavailable);
    EXPECT_TRUE(statusText(dialog).contains("camera stopped during the recording"));
    EXPECT_FALSE(QDir(folder).exists());
    EXPECT_FALSE(child<QPushButton>(dialog, "captureRecord")->isEnabled());

    // Choosing the camera again restarts it.
    child<QComboBox>(dialog, "captureCamera")->setCurrentIndex(1);
    child<QComboBox>(dialog, "captureCamera")->setCurrentIndex(0);
    ASSERT_TRUE(waitForState(dialog, State::Previewing));
    Q_EMIT capture.camera->failed("busy");
    EXPECT_EQ(dialog.state(), State::Unavailable);
    EXPECT_EQ(opened.count(), 1);
}

TEST(CameraCapture, FramesWithoutCameraTimesAreTimedOnArrivalAndMixedClocksAreSkipped)
{
    QTemporaryDir captures;
    auto source = std::make_unique<FakeCamera>();
    auto* camera = source.get();
    const Waiting waiting;
    motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
    dialog.setCaptureFolders({captures.path()});
    ASSERT_TRUE(waitForState(dialog, State::Previewing));
    child<QPushButton>(dialog, "captureRecord")->click();
    for (int frame = 0; frame < 3; ++frame)
    {
        camera->deliver(Qt::blue, -1);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return !dialog.lastSavedRecording().isEmpty(); }));
    ASSERT_TRUE(dialog.recording());
    EXPECT_EQ(dialog.recording()->clock, motrack::CaptureClock::Arrival);
    EXPECT_EQ(dialog.recording()->frames, 3);
    EXPECT_GE(dialog.recording()->duration, std::chrono::microseconds{9'000});
    EXPECT_TRUE(statusText(dialog).contains("timed by when it reached MoTrack"));
    const auto first = dialog.lastSavedRecording();

    child<QPushButton>(dialog, "captureRecord")->click();
    camera->deliver(Qt::blue, 1'000);
    camera->deliver(Qt::blue, -1);    // No camera time: cannot be placed on the camera clock.
    camera->deliver(Qt::blue, 1'000); // Repeats the previous time.
    camera->deliver(Qt::blue, 41'000);
    child<QPushButton>(dialog, "captureRecord")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return dialog.lastSavedRecording() != first; }));
    ASSERT_TRUE(dialog.recording());
    EXPECT_EQ(dialog.recording()->clock, motrack::CaptureClock::Camera);
    EXPECT_EQ(dialog.recording()->frames, 2);
    EXPECT_EQ(dialog.recording()->dropped, 2);
    EXPECT_EQ(dialog.recording()->duration, std::chrono::microseconds{40'000});
    EXPECT_TRUE(statusText(dialog).contains("dropped"));
    EXPECT_TRUE(child<QLabel>(dialog, "captureElapsed")->text().contains("Dropped 2"));
}

TEST(CameraCapture, NamesAndFoldersOfAutomaticSaves)
{
    const QDateTime time(QDate(2026, 11, 22), QTime(21, 30, 5));
    EXPECT_EQ(motrack::captureFileName(time), "Capture 2026-11-22 21-30-05.mov");
    EXPECT_EQ(motrack::captureFileName(time, 3), "Capture 2026-11-22 21-30-05 (3).mov");

    // The first folder that exists or can be created.
    QTemporaryDir temporary;
    const QDir root(temporary.path());
    QFile blocker(root.filePath("blocker"));
    ASSERT_TRUE(blocker.open(QIODevice::WriteOnly));
    EXPECT_EQ(motrack::prepareCaptureFolder({root.filePath("blocker/MoTrack"), root.filePath("Videos/MoTrack")}),
              QDir(root.filePath("Videos/MoTrack")).absolutePath());
    EXPECT_TRUE(QFileInfo(root.filePath("Videos/MoTrack")).isDir());
    EXPECT_TRUE(motrack::prepareCaptureFolder({root.filePath("blocker/MoTrack")}).isEmpty());
    const auto defaults = motrack::defaultCaptureFolders();
    ASSERT_FALSE(defaults.isEmpty());
    EXPECT_TRUE(std::ranges::all_of(defaults, [](const QString& folder) { return folder.endsWith("/MoTrack"); }));
}

TEST(CameraCapture, ReportsMissingCamerasDeniedAccessAndUnreadableFormats)
{
    {
        auto source = std::make_unique<FakeCamera>();
        auto* camera = source.get();
        camera->cameras.clear();
        const Waiting waiting;
        motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
        EXPECT_EQ(dialog.state(), State::Unavailable);
        EXPECT_TRUE(statusText(dialog).contains("No camera"));
        EXPECT_FALSE(child<QPushButton>(dialog, "captureRecord")->isEnabled());
        EXPECT_FALSE(child<QComboBox>(dialog, "captureCamera")->isEnabled());
        camera->cameras = FakeCamera{}.cameras;
        Q_EMIT camera->devicesChanged(); // A camera is connected.
        ASSERT_TRUE(waitForState(dialog, State::Previewing));
        EXPECT_EQ(camera->device, "bench");
    }
    {
        auto source = std::make_unique<FakeCamera>();
        source->permission = motrack::CameraAccess::Denied;
        const Waiting waiting;
        motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
        EXPECT_EQ(dialog.state(), State::Unavailable);
        EXPECT_TRUE(statusText(dialog).contains("not allowed"));
    }
    for (const auto answer : {motrack::CameraAccess::Granted, motrack::CameraAccess::Denied, motrack::CameraAccess::Undetermined})
    {
        auto source = std::make_unique<FakeCamera>();
        auto* camera = source.get();
        camera->permission = motrack::CameraAccess::Undetermined;
        camera->answer = answer;
        const Waiting waiting;
        motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
        EXPECT_EQ(dialog.state(), State::WaitingForAccess);
        const auto expected = answer == motrack::CameraAccess::Granted ? State::Previewing : State::Unavailable;
        ASSERT_TRUE(waitForState(dialog, expected));
        EXPECT_EQ(camera->requests, 1);
        EXPECT_EQ(camera->starts, answer == motrack::CameraAccess::Granted ? 1 : 0);
    }
    {
        auto source = std::make_unique<FakeCamera>();
        auto* camera = source.get();
        const Waiting waiting;
        motrack::CaptureDialog dialog(std::move(source), nullptr, waiting.bases());
        ASSERT_TRUE(waitForState(dialog, State::Previewing));
        // Formats list largest first without duplicates; choosing one restarts the camera with it.
        auto* formats = child<QComboBox>(dialog, "captureFormat");
        ASSERT_EQ(formats->count(), 3);
        EXPECT_EQ(formats->itemText(1), QString::fromUtf8("64 × 48, 30 fps (NV12)"));
        EXPECT_EQ(formats->itemText(2), QString::fromUtf8("32 × 24, 15–60 fps (YUYV)"));
        formats->setCurrentIndex(2);
        ASSERT_TRUE(waitForState(dialog, State::Previewing));
        EXPECT_EQ(camera->format, 0);
        EXPECT_EQ(camera->starts, 2);
        // A pixel layout MoTrack cannot read is reported instead of silently recorded as nothing.
        camera->deliver(QVideoFrame(QVideoFrameFormat({8, 8}, QVideoFrameFormat::Format_AYUV)));
        ASSERT_TRUE(QTest::qWaitFor([&] { return statusText(dialog).contains("cannot read this camera format"); }));
        // A camera failure during preview leaves the camera choice available.
        Q_EMIT camera->failed("busy");
        EXPECT_EQ(dialog.state(), State::Unavailable);
        EXPECT_TRUE(child<QComboBox>(dialog, "captureCamera")->isEnabled());
        // A mode without a reported frame rate shows none.
        child<QComboBox>(dialog, "captureCamera")->setCurrentIndex(1);
        ASSERT_TRUE(waitForState(dialog, State::Previewing));
        EXPECT_EQ(camera->device, "spare");
        EXPECT_EQ(formats->itemText(1), QString::fromUtf8("16 × 12 (MJPEG)"));
    }
}

} // namespace

namespace
{

/// A window with its own camera, and recordings that an earlier one left behind.
class LeftoverQuestion : public ::testing::Test
{
  protected:
    void openWindow()
    {
        auto source = std::make_unique<FakeCamera>();
        m_Camera = source.get();
        m_Dialog = std::make_unique<motrack::CaptureDialog>(std::move(source), nullptr, bases(), m_Search);
        m_Dialog->setCaptureFolders({m_Captures.path()});
        m_Dialog->show();
    }
    [[nodiscard]] motrack::RecordingBases bases()
    {
        auto bases = m_Waiting.bases();
        bases.freeSpace = [this](const QString& folder)
        {
            return m_TemporarySpace >= 0 && folder.startsWith(m_Waiting.temporary.path()) ? m_TemporarySpace.load() : m_FreeSpace.load();
        };
        return bases;
    }
    /// A recording that nobody decided about.
    void leaveMovie()
    {
        openWindow();
        Q_EMIT m_Camera->started(); // Before any search can answer.
        record(*m_Dialog, *m_Camera);
        m_Dialog.reset();
    }
    void leaveFile(const QByteArray& bytes, const motrack::RecordingState& state)
    {
        const auto root = motrack::ownRecordingRoot(m_Waiting.data.path());
        ASSERT_TRUE(root);
        auto locked = motrack::LockedRecording::create(*root);
        ASSERT_TRUE(locked);
        motrack::CaptureFolder folder(std::move(*locked));
        ASSERT_TRUE(folder.writeState(state));
        QFile clip(folder.clipPath());
        ASSERT_TRUE(clip.open(QIODevice::WriteOnly));
        ASSERT_EQ(clip.write(bytes), bytes.size());
    }
    /// The question that is open now, or null.
    [[nodiscard]] QMessageBox* waitForQuestion(const char* name = "captureLeftoverQuestion")
    {
        QMessageBox* found = nullptr;
        (void)QTest::qWaitFor(
            [&]
            {
                for (auto* box : m_Dialog->findChildren<QMessageBox*>(name))
                    if (box->isVisible())
                        found = box;
                return found != nullptr;
            });
        return found;
    }
    void click(const char* question, const char* button)
    {
        auto* box = waitForQuestion(question);
        ASSERT_TRUE(box) << question;
        child<QPushButton>(*box, button)->click();
    }
    void click(const char* question, QMessageBox::StandardButton button)
    {
        auto* box = waitForQuestion(question);
        ASSERT_TRUE(box) << question;
        box->button(button)->click();
    }
    [[nodiscard]] bool waitUntilGone() const
    {
        return QTest::qWaitFor([this] { return m_Waiting.folders().isEmpty(); });
    }

    QTemporaryDir m_Captures;
    Waiting m_Waiting;
    motrack::LeftoverSearch m_Search;
    std::atomic<qint64> m_FreeSpace{-1};
    std::atomic<qint64> m_TemporarySpace{-1}; ///< Of the temporary folder, if it has another one.
    QPointer<FakeCamera> m_Camera;
    std::unique_ptr<motrack::CaptureDialog> m_Dialog;
};

} // namespace

TEST_F(LeftoverQuestion, LaterKeepsTheRecordingAndOnlyAConfirmedDiscardDeletesIt)
{
    leaveMovie();
    ASSERT_EQ(m_Waiting.folders().size(), 1);
    openWindow();
    {
        auto* question = waitForQuestion();
        ASSERT_TRUE(question);
        EXPECT_EQ(question->text(), "This recording may not have been saved.");
        EXPECT_TRUE(question->informativeText().contains("64 × 48"));
        EXPECT_TRUE(question->informativeText().contains("'Later' keeps the recording. MoTrack will ask about it again."));
        EXPECT_EQ(question->textFormat(), Qt::PlainText);
        QTest::keyClick(question, Qt::Key_Escape);
    }
    // "Later": the camera can be used at once, and nothing was deleted.
    ASSERT_TRUE(waitForState(*m_Dialog, State::Previewing));
    EXPECT_TRUE(child<QPushButton>(*m_Dialog, "captureRecord")->isEnabled());
    EXPECT_EQ(m_Waiting.folders().size(), 1);
    EXPECT_TRUE(m_Dialog->confirmClose()); // No other question.
    m_Dialog->closeConfirmed();
    m_Dialog.reset();
    EXPECT_EQ(m_Waiting.folders().size(), 1);

    openWindow();
    click("captureLeftoverQuestion", "captureLeftoverDiscard");
    auto* sure = waitForQuestion("captureLeftoverDiscardQuestion");
    ASSERT_TRUE(sure);
    EXPECT_EQ(sure->text(), "Discard this recording? This cannot be undone.");
    EXPECT_EQ(sure->defaultButton(), sure->button(QMessageBox::Cancel));
    sure->button(QMessageBox::Cancel)->click();
    click("captureLeftoverQuestion", "captureLeftoverDiscard");
    EXPECT_EQ(m_Waiting.folders().size(), 1);
    click("captureLeftoverDiscardQuestion", QMessageBox::Discard);
    EXPECT_TRUE(waitUntilGone());
}

TEST_F(LeftoverQuestion, SavesTheRecordingAndOpensIt)
{
    leaveMovie();
    openWindow();
    QSignalSpy saved(m_Dialog.get(), &motrack::CaptureDialog::recordingSaved);
    click("captureLeftoverQuestion", "captureLeftoverSave");
    ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));
    EXPECT_FALSE(child<QPushButton>(*m_Dialog, "captureDiscard")->isVisible());
    child<QFileDialog>(*m_Dialog, "captureSaveDialog")->reject(); // Asks again.
    ASSERT_TRUE(waitForQuestion());
    click("captureLeftoverQuestion", "captureLeftoverSave");
    ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));

    // A save that fails says why in the question, and keeps the recording.
    m_Dialog->saveRecording(m_Captures.filePath("missing/one.mov"));
    auto* question = waitForQuestion();
    ASSERT_TRUE(question);
    EXPECT_TRUE(question->text().contains("Could not save the recording"));
    EXPECT_TRUE(question->text().contains("MoTrack has not deleted it."));
    EXPECT_EQ(m_Waiting.folders().size(), 1);
    EXPECT_EQ(saved.count(), 0);

    child<QPushButton>(*question, "captureLeftoverSave")->click();
    ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));
    const auto path = m_Captures.filePath("one.mov");
    m_Dialog->saveRecording(path);
    ASSERT_TRUE(QTest::qWaitFor([&] { return saved.count() == 1; }));
    EXPECT_EQ(m_Dialog->lastSavedRecording(), QFileInfo(path).absoluteFilePath());
    EXPECT_TRUE(waitUntilGone());
    const std::atomic_bool cancelled{false};
    EXPECT_EQ(motrack::buildMovieIndex(path, motrack::VideoOrientation::Display, cancelled).frameTimes.size(), CAMERA_TIMES.size());
}

TEST_F(LeftoverQuestion, AnEarlierDiscardNeverDeletesALeftover)
{
    leaveMovie();
    openWindow();
    Q_EMIT m_Camera->started(); // The recording starts before the search can ask.
    record(*m_Dialog, *m_Camera, 2);
    {
        DiscardAnswers answers({QMessageBox::Discard});
        EXPECT_TRUE(m_Dialog->confirmClose());
    }
    // But then something else stopped the close, and the new recording was saved.
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    click("captureLeftoverQuestion", "captureLeftoverSave");
    EXPECT_FALSE(m_Dialog->lastSavedRecording().isEmpty());
    ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));
    EXPECT_FALSE(m_Dialog->hasUnsavedRecording());
    m_Dialog->closeConfirmed(); // As the workspace closes it when there is nothing to ask.
    m_Dialog.reset();
    EXPECT_EQ(m_Waiting.folders().size(), 1);
}

TEST_F(LeftoverQuestion, ShowsSeveralOneAfterAnotherWithWhatIsKnown)
{
    const auto target = m_Captures.filePath("<b>one</b>.mov");
    leaveFile("no movie", {.phase = motrack::RecordingPhase::Finished});
    leaveFile("", {.phase = motrack::RecordingPhase::Saving, .target = target});
    openWindow();
    QSignalSpy saved(m_Dialog.get(), &motrack::CaptureDialog::recordingSaved);
    int data = 0;
    int unconfirmed = 0;
    for (const auto* title : {"Recording found (1 of 2)", "Recording found (2 of 2)"})
    {
        auto* question = waitForQuestion();
        ASSERT_TRUE(question);
#ifdef Q_OS_MACOS
        EXPECT_TRUE(question->informativeText().startsWith(title)); // A message box has no title there.
#else
        EXPECT_EQ(question->windowTitle(), title);
#endif
        if (question->text().startsWith("MoTrack could not open this recording."))
        {
            ++data;
            child<QPushButton>(*question, "captureLeftoverSave")->click();
            ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));
            m_Dialog->saveRecording(m_Captures.filePath("data.mov"));
            ASSERT_TRUE(QTest::qWaitFor([&] { return !m_Dialog->lastSavedRecording().isEmpty(); }));
        }
        else
        {
            ++unconfirmed;
            EXPECT_EQ(question->text(),
                      "MoTrack could not confirm that this recording was saved. It was being saved as: " +
                          QDir::toNativeSeparators(target));
            EXPECT_FALSE(question->findChild<QPushButton*>("captureLeftoverSave"));
            child<QPushButton>(*question, "captureLeftoverSeen")->click();
        }
    }
    EXPECT_EQ(data, 1);
    EXPECT_EQ(unconfirmed, 1);
    EXPECT_TRUE(waitUntilGone());
    EXPECT_TRUE(QFileInfo::exists(m_Captures.filePath("data.mov")));
    EXPECT_EQ(saved.count(), 0); // It is no movie, so it does not open.
}

TEST_F(LeftoverQuestion, TheDiscardButtonAsksFirst)
{
    openWindow();
    Q_EMIT m_Camera->started();
    child<QCheckBox>(*m_Dialog, "captureAskLocation")->setChecked(true);
    record(*m_Dialog, *m_Camera);
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));
    child<QFileDialog>(*m_Dialog, "captureSaveDialog")->reject();
    child<QPushButton>(*m_Dialog, "captureDiscard")->click();
    click("captureDiscardRecordingQuestion", QMessageBox::Cancel);
    EXPECT_EQ(m_Dialog->state(), State::Recorded);
    EXPECT_TRUE(QFileInfo::exists(m_Dialog->temporaryRecording()));
    child<QPushButton>(*m_Dialog, "captureDiscard")->click();
    click("captureDiscardRecordingQuestion", QMessageBox::Discard);
    EXPECT_TRUE(waitUntilGone());
    EXPECT_EQ(m_Dialog->state(), State::Previewing);
}

TEST_F(LeftoverQuestion, DestroyingTheWindowDuringASearchOrASaveLosesNothing)
{
    leaveMovie();
    openWindow(); // The search runs.
    m_Dialog.reset();
    EXPECT_EQ(m_Waiting.folders().size(), 1);

    openWindow();
    click("captureLeftoverQuestion", "captureLeftoverSave");
    ASSERT_TRUE(waitForState(*m_Dialog, State::Recorded));
    const auto path = m_Captures.filePath("one.mov");
    m_Dialog->saveRecording(path);
    m_Dialog.reset(); // The save is finished first.
    EXPECT_TRUE(QFileInfo::exists(path));
    EXPECT_TRUE(m_Waiting.folders().isEmpty());
}

TEST_F(LeftoverQuestion, TellsTheStudentAboutARecordingThatCannotBeChecked)
{
    leaveMovie();
    ASSERT_EQ(m_Waiting.folders().size(), 1);
    const auto folder = m_Waiting.data.filePath("MoTrack/recordings/" + m_Waiting.folders().front());
    ASSERT_TRUE(QDir().mkdir(folder + ".lock")); // No lock file can be written, as on a full drive.
    openWindow();
    auto* note = child<QLabel>(*m_Dialog, "captureUncheckedNote");
    ASSERT_TRUE(QTest::qWaitFor([&] { return !note->isHidden(); }));
    EXPECT_TRUE(note->text().contains("It tries again each time"));
    EXPECT_TRUE(note->text().contains(m_Waiting.folders().front()));
    Q_EMIT m_Camera->started(); // Recording is still possible.
    EXPECT_TRUE(child<QPushButton>(*m_Dialog, "captureRecord")->isEnabled());
    m_Dialog.reset();

    ASSERT_TRUE(QDir().rmdir(folder + ".lock"));
    m_FreeSpace = 0; // Then, more space helps. It leaves no new lock file behind.
    openWindow();
    note = child<QLabel>(*m_Dialog, "captureUncheckedNote");
    ASSERT_TRUE(QTest::qWaitFor([&] { return !note->isHidden(); }));
    EXPECT_TRUE(note->text().contains("because the drive is full"));
    EXPECT_FALSE(QFileInfo::exists(folder + ".lock"));
    m_Dialog.reset();

    m_FreeSpace = -1;
    openWindow();
    EXPECT_TRUE(waitForQuestion());
    EXPECT_TRUE(child<QLabel>(*m_Dialog, "captureUncheckedNote")->isHidden());
}

TEST_F(LeftoverQuestion, TellsTheStudentAboutLittleSpace)
{
    m_FreeSpace = qint64{5} << 30;
    openWindow();
    Q_EMIT m_Camera->started();
    auto* note = child<QLabel>(*m_Dialog, "captureSpaceNote");
    EXPECT_TRUE(note->isHidden());
    m_FreeSpace = motrack::LEAST_SPACE_TO_START - 1; // Too little.
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    EXPECT_EQ(m_Dialog->state(), State::Previewing);
    EXPECT_TRUE(statusText(*m_Dialog).contains("cannot record, because the drive is almost full"));
    EXPECT_TRUE(statusText(*m_Dialog).contains(QDir::toNativeSeparators("MoTrack/recordings"))) << statusText(*m_Dialog).toStdString();
    EXPECT_TRUE(note->text().contains("before you record"));
    EXPECT_TRUE(m_Waiting.folders().isEmpty());

    m_FreeSpace = motrack::LEAST_SPACE_TO_START; // Very little, but enough to start.
    record(*m_Dialog, *m_Camera, 2);
    EXPECT_FALSE(note->isHidden());
    EXPECT_TRUE(note->text().contains("only make a short recording"));
    m_FreeSpace = 0;
    QTest::qWait(1'100);
    m_Camera->deliver(Qt::red, 6'000'000);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !m_Dialog->lastSavedRecording().isEmpty(); }));
    EXPECT_TRUE(statusText(*m_Dialog).contains("ended because the drive was almost full"));
    const auto& recording = m_Dialog->recording();
    ASSERT_TRUE(recording);
    EXPECT_EQ(recording->frames, 3);
}

TEST_F(LeftoverQuestion, ChecksTheSpaceOfTheFolderThatItUses)
{
    m_FreeSpace = motrack::LEAST_SPACE_TO_START - 1;
    openWindow();
    Q_EMIT m_Camera->started();
    auto* button = child<QPushButton>(*m_Dialog, "captureRecord");
    button->click();
    EXPECT_TRUE(statusText(*m_Dialog).contains("almost full"));
    m_FreeSpace = qint64{5} << 30;
    m_TemporarySpace = motrack::LEAST_SPACE_TO_START - 1;
    const auto own = m_Waiting.data.filePath("MoTrack/recordings");
    const Unwritable locked(own);
    if (QDir(own).mkdir("probe"))
        GTEST_SKIP() << "This user can write everywhere.";
    button->click();
    EXPECT_FALSE(child<QLabel>(*m_Dialog, "capturePlaceNote")->isHidden());
    EXPECT_TRUE(child<QLabel>(*m_Dialog, "captureSpaceNote")->text().contains("before you record"));
    EXPECT_FALSE(statusText(*m_Dialog).contains("almost full")); // That was about the other folder.
    button->click();
    EXPECT_EQ(m_Dialog->state(), State::Previewing);
    EXPECT_TRUE(statusText(*m_Dialog).contains(QDir::toNativeSeparators(m_Waiting.temporary.path())))
        << statusText(*m_Dialog).toStdString();
    // The own folder is also full. The temporary one is still used if it has space, and only then.
    m_FreeSpace = motrack::LEAST_SPACE_TO_START - 1;
    button->click();
    EXPECT_EQ(m_Dialog->state(), State::Previewing);
    EXPECT_TRUE(statusText(*m_Dialog).contains(QDir::toNativeSeparators("MoTrack/recordings"))) << statusText(*m_Dialog).toStdString();
    m_TemporarySpace = qint64{5} << 30;
    button->click();
    EXPECT_EQ(m_Dialog->state(), State::Previewing);
    EXPECT_FALSE(child<QLabel>(*m_Dialog, "capturePlaceNote")->isHidden());
    EXPECT_TRUE(child<QLabel>(*m_Dialog, "captureSpaceNote")->isHidden());
    record(*m_Dialog, *m_Camera, 2);
}

TEST_F(LeftoverQuestion, LaterCountsForTheWholeWindow)
{
    leaveMovie();
    std::atomic_int searches{0};
    m_Search.content = [&](const QString& path, const std::atomic_bool& cancelled)
    {
        ++searches;
        return motrack::clipContent(path, cancelled);
    };
    openWindow();
    click("captureLeftoverQuestion", "captureLeftoverLater");
    ASSERT_TRUE(waitForState(*m_Dialog, State::Previewing));
    // A recording that fails starts another search.
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return searches == 2; }));
    QTest::qWait(300);
    EXPECT_FALSE(m_Dialog->findChild<QMessageBox*>("captureLeftoverQuestion"));
    EXPECT_EQ(m_Waiting.folders().size(), 1);
}

TEST_F(LeftoverQuestion, DestroyingTheWindowDuringAComparisonKeepsTheCopy)
{
    motrack::test::HookedCalls calls;
    std::atomic_bool compare{false};
    std::atomic_bool waiting{false};
    std::atomic_bool go{false};
    calls.answer = [&](const motrack::test::CallEvent& event)
    {
        using motrack::detail::CallAnswer;
        return event.call == motrack::test::Call::Sync && event.path.startsWith(m_Captures.path())
                   ? std::optional(CallAnswer{.result = motrack::detail::CallResult::NotSupported, .error = 1, .cause = {}})
                   : std::nullopt;
    };
    calls.before = [&](const motrack::test::CallEvent& event)
    {
        if (event.call != motrack::test::Call::OpenOwn || !compare.exchange(false))
            return;
        waiting = true;
        while (!go)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    openWindow();
    m_Dialog->setSaving(calls, motrack::RecordingSave::Way::Copy);
    Q_EMIT m_Camera->started();
    record(*m_Dialog, *m_Camera);
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    click("captureCopyQuestion", "captureCopyDelete");
    compare = true;
    click("captureCopyDeleteQuestion", "captureCopyDeleteConfirm");
    ASSERT_TRUE(QTest::qWaitFor([&] { return waiting.load(); }));
    m_Dialog->closeConfirmed(); // Stops the comparison.
    go = true;
    m_Dialog.reset();
    EXPECT_EQ(m_Waiting.folders().size(), 1);
}

TEST_F(LeftoverQuestion, ALongComparisonCanBeCancelledAndKeepsTheCopy)
{
    motrack::test::HookedCalls calls;
    std::atomic_bool waiting{false};
    std::atomic_bool go{false};
    std::atomic_bool compare{false};
    calls.answer = [&](const motrack::test::CallEvent& event)
    {
        using motrack::detail::CallAnswer;
        return event.call == motrack::test::Call::Sync && event.path.startsWith(m_Captures.path())
                   ? std::optional(CallAnswer{.result = motrack::detail::CallResult::NotSupported, .error = 1, .cause = {}})
                   : std::nullopt;
    };
    calls.before = [&](const motrack::test::CallEvent& event)
    {
        if (event.call != motrack::test::Call::OpenOwn || !compare.exchange(false))
            return;
        waiting = true;
        while (!go)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    leaveMovie(); // It must not be offered during the comparison.
    std::atomic_bool searchOn{false};
    std::atomic_bool searched{false};
    m_Search.content = [&](const QString& path, const std::atomic_bool& cancelled)
    {
        while (!searchOn && !cancelled)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        searched = true;
        return motrack::clipContent(path, cancelled);
    };
    openWindow();
    m_Dialog->setSaving(calls, motrack::RecordingSave::Way::Copy);
    Q_EMIT m_Camera->started();
    record(*m_Dialog, *m_Camera);
    child<QPushButton>(*m_Dialog, "captureRecord")->click();
    click("captureCopyQuestion", "captureCopyDelete");
    compare = true;
    click("captureCopyDeleteQuestion", "captureCopyDeleteConfirm");
    ASSERT_TRUE(QTest::qWaitFor([&] { return waiting.load(); }));
    auto* progress = child<QProgressDialog>(*m_Dialog, "captureCopyProgress");
    EXPECT_TRUE(QTest::qWaitFor([&] { return progress->isVisible(); }, 10'000));
    searchOn = true; // The search ends while the files are compared.
    ASSERT_TRUE(QTest::qWaitFor([&] { return searched.load(); }));
    QTest::qWait(400);
    EXPECT_FALSE(m_Dialog->findChild<QMessageBox*>("captureLeftoverQuestion"));
    progress->findChild<QPushButton*>()->click(); // Cancel.
    QTest::qWait(250);
    EXPECT_FALSE(progress->isVisible()); // It does not come back while the drive is slow.
    go = true;
    EXPECT_TRUE(waitForQuestion());
    EXPECT_TRUE(statusText(*m_Dialog).contains("could not remove this recording"));
    EXPECT_EQ(m_Waiting.folders().size(), 2);
}

TEST_F(LeftoverQuestion, KeepsItsCopyUntilTheStudentConfirmsTwice)
{
    motrack::test::HookedCalls calls;
    calls.answer = [this](const motrack::test::CallEvent& event)
    {
        using motrack::detail::CallAnswer;
        return event.call == motrack::test::Call::Sync && event.path.startsWith(m_Captures.path())
                   ? std::optional(CallAnswer{.result = motrack::detail::CallResult::NotSupported, .error = 1, .cause = {}})
                   : std::nullopt;
    };
    const auto saveOne = [&]
    {
        openWindow();
        m_Dialog->setSaving(calls, motrack::RecordingSave::Way::Copy);
        Q_EMIT m_Camera->started();
        record(*m_Dialog, *m_Camera);
        child<QPushButton>(*m_Dialog, "captureRecord")->click();
    };
    saveOne();
    auto* question = waitForQuestion("captureCopyQuestion");
    ASSERT_TRUE(question);
    EXPECT_TRUE(question->text().contains("MoTrack has kept its own copy."));
    question->defaultButton()->click();
    EXPECT_EQ(m_Waiting.folders().size(), 1);

    // Deleting needs a second answer, and Cancel keeps the copy.
    m_Dialog.reset();
    ASSERT_TRUE(QDir(m_Waiting.data.filePath("MoTrack")).removeRecursively());
    saveOne();
    click("captureCopyQuestion", "captureCopyDelete");
    click("captureCopyDeleteQuestion", QMessageBox::Cancel);
    EXPECT_FALSE(m_Dialog->findChild<QProgressDialog*>("captureCopyProgress")); // Nothing was started.
    EXPECT_EQ(m_Waiting.folders().size(), 1);

    m_Dialog.reset();
    ASSERT_TRUE(QDir(m_Waiting.data.filePath("MoTrack")).removeRecursively());
    saveOne();
    click("captureCopyQuestion", "captureCopyDelete");
    click("captureCopyDeleteQuestion", "captureCopyDeleteConfirm");
    EXPECT_TRUE(waitUntilGone());
    EXPECT_TRUE(QFileInfo::exists(m_Dialog->lastSavedRecording()));
}
