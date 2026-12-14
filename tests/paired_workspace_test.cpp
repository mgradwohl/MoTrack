#include "image_sequence.hpp"
#include "inspector_input.hpp"
#include "main_window.hpp"
#include "paired_save.hpp"
#include "reduced_documents.hpp"
#include "tracker_archive.hpp"
#include "tracker_writer.hpp"
#include "video_canvas.hpp"
#include "workspace_document.hpp"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QLockFile>
#include <QMessageBox>
#include <QPushButton>
#include <QSemaphore>
#include <QSlider>
#include <QSpinBox>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QThreadPool>
#include <QTimer>
#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <utility>

namespace
{
QString fixture(const QString& name = "linked-images.trk")
{
    return QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-images/" + name;
}

QByteArray bytes(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        throw std::runtime_error("Could not read paired workspace output.");
    return file.readAll();
}

void put(const QString& path, const QByteArray& data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size())
        throw std::runtime_error("Could not write paired workspace fixture.");
}

using motrack::test::commitInspector;

bool editMass(motrack::MainWindow& window, double value)
{
    return motrack::test::editMass(window, value);
}

TEST(PairedWorkspace, SavesIndexedMovieEditsAfterSourceRemoval)
{
    QTemporaryDir temporary;
    const auto movieFixture = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-movie/";
    const auto inputDirectory = temporary.filePath("source");
    const auto mediaDirectory = temporary.filePath("media");
    ASSERT_TRUE(QDir().mkpath(inputDirectory));
    ASSERT_TRUE(QDir().mkpath(mediaDirectory));
    const auto source = inputDirectory + "/input.trk";
    auto xml = bytes(movieFixture + "linked-movie.trk");
    xml.replace(">constant-rate.avi<", ">../media/constant-rate.avi<");
    put(source, xml);
    ASSERT_TRUE(QFile::copy(movieFixture + "constant-rate.avi", mediaDirectory + "/constant-rate.avi"));
    const auto native = temporary.filePath("saved.motrack");
    {
        motrack::MainWindow window;
        ASSERT_TRUE(window.loadProject(source));
        auto* plot = window.findChild<QWidget*>("positionPlot");
        auto* canvas = window.findChild<QWidget*>("videoCanvas");
        auto* slider = window.findChild<QSlider*>("stepSlider");
        ASSERT_TRUE(plot && canvas && slider);
        ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
        ASSERT_TRUE(editMass(window, 7));
        auto* video = dynamic_cast<motrack::VideoCanvas*>(canvas);
        auto* axes = window.findChild<QAction*>("setCoordinateAxes");
        auto* calibrate = window.findChild<QAction*>("calibrationStick");
        auto* undo = window.findChild<QAction*>("undoEdit");
        auto* redo = window.findChild<QAction*>("redoEdit");
        ASSERT_TRUE(video && axes && calibrate && undo && redo);
        axes->trigger();
        ASSERT_TRUE(video->pick({10, 18}, false));
        ASSERT_TRUE(video->pick({10, 10}, false));
        calibrate->trigger();
        ASSERT_TRUE(video->pick({4, 12}, false));
        bool configured = false;
        QTimer::singleShot(0,
                           &window,
                           [&configured]
                           {
                               if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                               {
                                   auto* distance = dialog->findChild<QLineEdit*>("knownDistance");
                                   auto* unit = dialog->findChild<QLineEdit*>("lengthUnit");
                                   if (distance && unit)
                                   {
                                       distance->setText("2");
                                       unit->setText("cm");
                                       configured = true;
                                   }
                                   dialog->accept();
                               }
                           });
        ASSERT_TRUE(video->pick({12, 12}, false));
        ASSERT_TRUE(configured);
        EXPECT_TRUE(plot->accessibleName().contains("(cm)"));
        undo->trigger();
        EXPECT_TRUE(plot->accessibleName().contains("(m)"));
        redo->trigger();
        EXPECT_TRUE(plot->accessibleName().contains("(cm)"));
        ASSERT_TRUE(QFile::remove(source));
        ASSERT_TRUE(QDir().rmdir(inputDirectory));
        ASSERT_TRUE(window.saveWorkspace(native));
        EXPECT_FALSE(window.isWindowModified());
        const auto saved = motrack::readWorkspaceDocument(native);
        EXPECT_TRUE(saved.movie && saved.alignMovieToClip);
        EXPECT_EQ(saved.movieFrameTimes, (std::vector<double>{0.0, 0.125, 0.25, 0.375}));
        EXPECT_DOUBLE_EQ(motrack::test::reduced(saved.project).pointMasses.front().mass, 7);
        EXPECT_EQ(motrack::test::reduced(saved.project).lengthUnit, "cm");
        if (!motrack::test::reduced(saved.project).calibration)
            FAIL() << "The save lost the calibrated movie.";
        ASSERT_EQ(motrack::test::reduced(saved.project).calibration->keyframes.size(), 1);
        const auto key = motrack::test::reduced(saved.project).calibration->keyframes.front();
        EXPECT_DOUBLE_EQ(key.originX, 10);
        EXPECT_DOUBLE_EQ(key.originY, 18);
        EXPECT_DOUBLE_EQ(key.angleDegrees, 90);
        EXPECT_DOUBLE_EQ(key.scaleX, 4);
        EXPECT_DOUBLE_EQ(key.scaleY, 8);
        slider->setValue(2);
        ASSERT_TRUE(QTest::qWaitFor([canvas] { return canvas->accessibleName() == "Frame 2"; }));
    }
    const auto calibration = motrack::test::reduced(motrack::readWorkspaceDocument(native).project).calibration;
    motrack::MainWindow reopened;
    ASSERT_TRUE(reopened.loadProject(native));
    auto* canvas = reopened.findChild<QWidget*>("videoCanvas");
    ASSERT_NE(canvas, nullptr);
    ASSERT_TRUE(QTest::qWaitFor([canvas] { return canvas->accessibleName() == "Frame 0"; }));
    ASSERT_TRUE(editMass(reopened, 9));
    ASSERT_TRUE(reopened.saveWorkspace(native));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).pointMasses.front().mass, 9);
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).lengthUnit, "cm");
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).calibration, calibration);
}

TEST(PairedWorkspace, SavesImageAndMovieVectorAuthoringThroughDesktopHistory)
{
    for (const bool movie : {false, true})
    {
        SCOPED_TRACE(movie);
        QTemporaryDir temporary;
        const auto directory = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/vector-" + (movie ? "movie/" : "images/");
        const auto input = directory + (movie ? "linked-movie.trk" : "linked-images.trk");
        const auto native = temporary.filePath("saved.motrack");
        {
            motrack::MainWindow window;
            ASSERT_TRUE(window.loadProject(input));
            auto* canvas = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
            auto* create = window.findChild<QAction*>("newVector");
            auto* rename = window.findChild<QAction*>("renamePointMass");
            auto* remove = window.findChild<QAction*>("removePointMass");
            auto* undo = window.findChild<QAction*>("undoEdit");
            auto* redo = window.findChild<QAction*>("redoEdit");
            ASSERT_TRUE(canvas && create && rename && remove && undo && redo);
            ASSERT_TRUE(QTest::qWaitFor([canvas] { return canvas->accessibleName() == "Frame 0"; }));
            create->trigger();
            rename->trigger();
            ASSERT_TRUE(commitInspector(window, "inspector.vector.name", QString::fromUtf8("media vector β")));
            ASSERT_TRUE(canvas->pick({0, 0}, true));
            ASSERT_TRUE(canvas->pick({4, 4}, true));
            remove->trigger();
            undo->trigger();
            ASSERT_TRUE(window.saveWorkspace(native));
            const auto saved = motrack::test::reduced(motrack::readWorkspaceDocument(native).project);
            ASSERT_EQ(saved.vectors.size(), 4);
            EXPECT_EQ(saved.vectors.back().name, QString::fromUtf8("media vector β").toStdString());
            EXPECT_EQ(saved.vectors.back().samples,
                      (std::vector<motrack::VectorSample>{{.frame = 0, .tailX = 0, .tailY = 0, .componentX = 4, .componentY = 4}}));
            redo->trigger();
            ASSERT_TRUE(window.saveWorkspace(native));
            EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).vectors.size(), 3);
            undo->trigger();
            ASSERT_TRUE(window.saveWorkspace(native));
            EXPECT_FALSE(window.isWindowModified());
        }
        motrack::MainWindow reopened;
        ASSERT_TRUE(reopened.loadProject(native));
        ASSERT_TRUE(reopened.saveWorkspace(native));
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).vectors.size(), 4);
    }
}

TEST(PairedWorkspace, SavesMovieTrackCreationRenameAndDeletionThroughDesktopHistory)
{
    QTemporaryDir temporary;
    const auto directory = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/movie-tracks/";
    const auto input = temporary.filePath("input.trk");
    ASSERT_TRUE(QFile::copy(directory + "linked-movie.trk", input));
    ASSERT_TRUE(QFile::copy(directory + "constant-rate.mov", temporary.filePath("constant-rate.mov")));
    const auto native = temporary.filePath("saved.motrack");
    {
        motrack::MainWindow window;
        ASSERT_TRUE(window.loadProject(input));
        auto* plot = window.findChild<QWidget*>("positionPlot");
        auto* canvas = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
        auto* create = window.findChild<QAction*>("newPointMass");
        auto* rename = window.findChild<QAction*>("renamePointMass");
        auto* remove = window.findChild<QAction*>("removePointMass");
        auto* undo = window.findChild<QAction*>("undoEdit");
        auto* redo = window.findChild<QAction*>("redoEdit");
        ASSERT_TRUE(plot && canvas && create && rename && remove && undo && redo);
        ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
        create->trigger();
        rename->trigger();
        ASSERT_TRUE(commitInspector(window, "inspector.point-mass.name", QString::fromUtf8("new movie β")));
        ASSERT_TRUE(editMass(window, 4));
        ASSERT_TRUE(canvas->pick({8, 4}, true));
        remove->trigger();
        undo->trigger();
        ASSERT_TRUE(QFile::remove(input));
        ASSERT_TRUE(window.saveWorkspace(native));
        const auto saved = motrack::test::reduced(motrack::readWorkspaceDocument(native).project);
        ASSERT_EQ(saved.pointMasses.size(), 3);
        EXPECT_EQ(saved.pointMasses.back().name, QString::fromUtf8("new movie β").toStdString());
        EXPECT_EQ(saved.pointMasses.back().mass, 4);
        EXPECT_EQ(saved.pointMasses.back().marks, (std::vector<motrack::Mark>{{.frame = 0, .x = 8, .y = 4}}));
        redo->trigger();
        ASSERT_TRUE(window.saveWorkspace(native));
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).pointMasses.size(), 2);
        undo->trigger();
        ASSERT_TRUE(window.saveWorkspace(native));
        EXPECT_FALSE(window.isWindowModified());
    }
    motrack::MainWindow reopened;
    ASSERT_TRUE(reopened.loadProject(native));
    auto* plot = reopened.findChild<QWidget*>("positionPlot");
    ASSERT_NE(plot, nullptr);
    ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
    ASSERT_TRUE(reopened.saveWorkspace(native));
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).pointMasses.size(), 3);
    EXPECT_EQ(bytes(temporary.filePath("constant-rate.mov")), bytes(directory + "constant-rate.mov"));
}

TEST(PairedWorkspace, SavesMovingMovieCalibrationAtOriginalFramesWithUndoRedo)
{
    QTemporaryDir temporary;
    const auto directory = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/keyed-movie-0/";
    const auto source = temporary.filePath("input.trk");
    const auto native = temporary.filePath("saved.motrack");
    ASSERT_TRUE(QFile::copy(directory + "linked-movie.trk", source));
    ASSERT_TRUE(QFile::copy(directory + "constant-rate.mov", temporary.filePath("constant-rate.mov")));
    {
        motrack::MainWindow window;
        ASSERT_TRUE(window.loadProject(source));
        auto* plot = window.findChild<QWidget*>("positionPlot");
        auto* video = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
        auto* slider = window.findChild<QSlider*>("stepSlider");
        auto* axes = window.findChild<QAction*>("setCoordinateAxes");
        auto* distance = window.findChild<QAction*>("calibrationStick");
        auto* undo = window.findChild<QAction*>("undoEdit");
        auto* redo = window.findChild<QAction*>("redoEdit");
        ASSERT_TRUE(plot && video && slider && axes && distance && undo && redo);
        ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
        slider->setValue(2);
        ASSERT_TRUE(QTest::qWaitFor([video] { return video->accessibleName() == "Frame 2"; }));
        distance->trigger();
        ASSERT_TRUE(video->pick({4, 12}, false));
        bool configured = false;
        QTimer::singleShot(0,
                           &window,
                           [&configured]
                           {
                               if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                               {
                                   auto* length = dialog->findChild<QLineEdit*>("knownDistance");
                                   auto* unit = dialog->findChild<QLineEdit*>("lengthUnit");
                                   if (length && unit)
                                   {
                                       length->setText("1");
                                       unit->setText("cm");
                                       configured = true;
                                   }
                                   dialog->accept();
                               }
                           });
        ASSERT_TRUE(video->pick({12, 12}, false));
        ASSERT_TRUE(configured);
        axes->trigger();
        ASSERT_TRUE(video->pick({12, 16}, false));
        ASSERT_TRUE(video->pick({20, 16}, false));
        slider->setValue(1);
        ASSERT_TRUE(QTest::qWaitFor([video] { return video->accessibleName() == "Frame 1"; }));
        axes->trigger();
        ASSERT_TRUE(video->pick({6, 14}, false));
        ASSERT_TRUE(video->pick({6, 22}, false));
        EXPECT_TRUE(plot->accessibleName().contains("(cm)"));
        ASSERT_TRUE(QFile::remove(source));
        undo->trigger();
        ASSERT_TRUE(window.saveWorkspace(native));
        const auto undone = motrack::readWorkspaceDocument(native);
        if (!motrack::test::reduced(undone.project).calibration)
            FAIL() << "Undo save lost movie calibration.";
        EXPECT_EQ(motrack::test::reduced(undone.project).calibration->keyframes.size(), 2);
        ASSERT_TRUE(redo->isEnabled());
        redo->trigger();
        ASSERT_TRUE(window.saveWorkspace(native));
    }
    const auto saved = motrack::readWorkspaceDocument(native);
    EXPECT_EQ(motrack::test::reduced(saved.project).lengthUnit, "cm");
    if (!motrack::test::reduced(saved.project).calibration)
        FAIL() << "Moving movie calibration was not saved.";
    EXPECT_FALSE(motrack::test::reduced(saved.project).calibration->fixedOrigin);
    EXPECT_FALSE(motrack::test::reduced(saved.project).calibration->fixedAngle);
    EXPECT_FALSE(motrack::test::reduced(saved.project).calibration->fixedScale);
    const auto keys = motrack::test::reduced(saved.project).calibration->keyframes;
    ASSERT_EQ(keys.size(), 3);
    EXPECT_EQ(keys[0].frame, 0);
    EXPECT_EQ(keys[1].frame, 1);
    EXPECT_DOUBLE_EQ(keys[1].originX, 6);
    EXPECT_DOUBLE_EQ(keys[1].originY, 14);
    EXPECT_DOUBLE_EQ(keys[1].angleDegrees, -90);
    EXPECT_DOUBLE_EQ(keys[1].scaleX, 2);
    EXPECT_DOUBLE_EQ(keys[1].scaleY, 4);
    EXPECT_EQ(keys[2].frame, 2);
    EXPECT_DOUBLE_EQ(keys[2].originX, 12);
    EXPECT_DOUBLE_EQ(keys[2].originY, 16);
    EXPECT_DOUBLE_EQ(keys[2].angleDegrees, 0);
    EXPECT_DOUBLE_EQ(keys[2].scaleX, 8);
    EXPECT_DOUBLE_EQ(keys[2].scaleY, 16);
    motrack::MainWindow reopened;
    ASSERT_TRUE(reopened.loadProject(native));
    auto* plot = reopened.findChild<QWidget*>("positionPlot");
    ASSERT_TRUE(plot);
    ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
    ASSERT_TRUE(reopened.saveWorkspace(native));
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).calibration,
              motrack::test::reduced(saved.project).calibration);
}

TEST(PairedWorkspace, SavesMovingVectorAxesThroughDesktopHistoryAndNativeReopen)
{
    for (const bool movie : {false, true})
    {
        SCOPED_TRACE(movie);
        QTemporaryDir temporary;
        const auto kind = movie ? "movie" : "images";
        const auto directory = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/keyed-vector-" + kind + "-0/";
        const auto input = temporary.filePath("input.trk");
        ASSERT_TRUE(QFile::copy(directory + "linked-" + kind + ".trk", input));
        if (movie)
            ASSERT_TRUE(QFile::copy(directory + "constant-rate.mov", temporary.filePath("constant-rate.mov")));
        else
        {
            ASSERT_TRUE(QDir().mkdir(temporary.filePath("images")));
            for (int frame = 0; frame < 4; ++frame)
            {
                const auto image = QString("images/frame%1.png").arg(frame);
                ASSERT_TRUE(QFile::copy(directory + image, temporary.filePath(image)));
            }
        }
        const auto native = temporary.filePath("saved.motrack");
        const auto vectors = motrack::test::reduced(motrack::importTrackerDocument(input).project).vectors;
        {
            motrack::MainWindow window;
            ASSERT_TRUE(window.loadProject(input));
            auto* video = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
            auto* slider = window.findChild<QSlider*>("stepSlider");
            auto* axes = window.findChild<QAction*>("setCoordinateAxes");
            auto* undo = window.findChild<QAction*>("undoEdit");
            auto* redo = window.findChild<QAction*>("redoEdit");
            ASSERT_TRUE(video && slider && axes && undo && redo);
            slider->setValue(2);
            ASSERT_TRUE(QTest::qWaitFor([video] { return video->accessibleName() == "Frame 2"; }));
            axes->trigger();
            ASSERT_TRUE(video->pick({12, 16}, false));
            ASSERT_TRUE(video->pick({20, 16}, false));
            slider->setValue(1);
            ASSERT_TRUE(QTest::qWaitFor([video] { return video->accessibleName() == "Frame 1"; }));
            axes->trigger();
            ASSERT_TRUE(video->pick({6, 14}, false));
            ASSERT_TRUE(video->pick({6, 22}, false));
            ASSERT_TRUE(QFile::remove(input));
            undo->trigger();
            ASSERT_TRUE(window.saveWorkspace(native));
            const auto undone = motrack::readWorkspaceDocument(native);
            if (!motrack::test::reduced(undone.project).calibration)
                FAIL() << "Undo save lost vector calibration.";
            EXPECT_EQ(motrack::test::reduced(undone.project).calibration->keyframes.size(), 2);
            ASSERT_TRUE(redo->isEnabled());
            redo->trigger();
            ASSERT_TRUE(window.saveWorkspace(native));
            EXPECT_FALSE(window.isWindowModified());
        }
        const auto saved = motrack::readWorkspaceDocument(native);
        if (!motrack::test::reduced(saved.project).calibration)
            FAIL() << "Moving vector calibration was not saved.";
        ASSERT_EQ(motrack::test::reduced(saved.project).calibration->keyframes.size(), 3);
        const auto keys = motrack::test::reduced(saved.project).calibration->keyframes;
        EXPECT_EQ(keys[1].frame, 1);
        EXPECT_DOUBLE_EQ(keys[1].originX, 6);
        EXPECT_DOUBLE_EQ(keys[1].originY, 14);
        EXPECT_DOUBLE_EQ(keys[1].angleDegrees, -90);
        EXPECT_EQ(keys[2].frame, 2);
        EXPECT_DOUBLE_EQ(keys[2].originX, 12);
        EXPECT_DOUBLE_EQ(keys[2].originY, 16);
        EXPECT_DOUBLE_EQ(keys[2].angleDegrees, 0);
        EXPECT_EQ(motrack::test::reduced(saved.project).vectors, vectors);
        motrack::MainWindow reopened;
        ASSERT_TRUE(reopened.loadProject(native));
        ASSERT_TRUE(reopened.saveWorkspace(native));
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).vectors, vectors);
    }
}

TEST(PairedWorkspace, SavesArchivedMovieClipsAfterOriginalRemoval)
{
    QTemporaryDir temporary;
    const auto fixturePath = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-mov/archived-movie.trz";
    const auto source = temporary.filePath("original.trz");
    const auto native = temporary.filePath("saved.motrack");
    ASSERT_TRUE(QFile::copy(fixturePath, source));
    motrack::MainWindow window;
    auto openArchive = [&](const QString& path)
    {
        bool selected = false;
        QTimer watchdog;
        watchdog.setSingleShot(true);
        QObject::connect(&watchdog,
                         &QTimer::timeout,
                         &window,
                         []
                         {
                             if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                                 dialog->reject();
                         });
        watchdog.start(2000);
        QTimer::singleShot(0,
                           &watchdog,
                           [&selected]
                           {
                               if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget()))
                               {
                                   dialog->setTextValue("experiment.trk");
                                   selected = true;
                                   dialog->accept();
                               }
                           });
        const bool opened = window.loadProject(path);
        return opened && selected;
    };
    ASSERT_TRUE(openArchive(source));
    auto* plot = window.findChild<QWidget*>("positionPlot");
    auto* canvas = window.findChild<QWidget*>("videoCanvas");
    auto* slider = window.findChild<QSlider*>("stepSlider");
    auto* settings = window.findChild<QAction*>("clipSettings");
    auto* save = window.findChild<QAction*>("saveProject");
    auto* undo = window.findChild<QAction*>("undoEdit");
    auto* redo = window.findChild<QAction*>("redoEdit");
    ASSERT_TRUE(plot && canvas && slider && settings && save && undo && redo);
    ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
    ASSERT_TRUE(editMass(window, 7));
    bool accepted = false;
    QTimer::singleShot(0,
                       &window,
                       [&accepted]
                       {
                           if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                           {
                               auto* first = dialog->findChild<QSpinBox*>("clipStart");
                               auto* stride = dialog->findChild<QSpinBox*>("clipStride");
                               if (!first || !stride)
                               {
                                   dialog->reject();
                                   return;
                               }
                               first->setValue(1);
                               stride->setValue(2);
                               accepted = true;
                               dialog->accept();
                           }
                       });
    settings->trigger();
    ASSERT_TRUE(accepted);
    ASSERT_TRUE(window.saveWorkspace(native));
    EXPECT_FALSE(window.isWindowModified());
    ASSERT_TRUE(QFile::remove(source));
    undo->trigger();
    save->trigger();
    EXPECT_FALSE(window.isWindowModified());
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).clip.firstFrame, 0);
    redo->trigger();
    save->trigger();
    EXPECT_FALSE(window.isWindowModified());
    const auto saved = motrack::readWorkspaceDocument(native);
    EXPECT_TRUE(saved.movie && saved.alignMovieToClip);
    EXPECT_EQ(saved.movieFrameTimes, (std::vector<double>{0.0, 0.125, 0.25, 0.375}));
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.firstFrame, 1);
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.stepSize, 2);
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.stepCount, 2);
    ASSERT_TRUE(saved.archivePayload);
    EXPECT_EQ(bytes(saved.archivePayload->sourcePath()), bytes(fixturePath));
    ASSERT_TRUE(window.loadProject(native));
    ASSERT_TRUE(editMass(window, 9));
    ASSERT_TRUE(window.saveWorkspace(native));
    ASSERT_TRUE(window.loadProject(native));
    ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
    slider->setValue(1);
    ASSERT_TRUE(QTest::qWaitFor([canvas] { return canvas->accessibleName() == "Frame 3"; }));
    const auto reopened = motrack::readWorkspaceDocument(native);
    const auto project = motrack::test::reduced(reopened.project);
    EXPECT_DOUBLE_EQ(project.pointMasses.at(0).mass, 9);
    EXPECT_EQ(project.clip.firstFrame, 1);
    EXPECT_EQ(project.clip.stepSize, 2);
    EXPECT_EQ(project.clip.stepCount, 2);
    ASSERT_TRUE(reopened.archivePayload);
    EXPECT_EQ(bytes(reopened.archivePayload->sourcePath()), bytes(fixturePath));
}

TEST(PairedWorkspace, ReopenedSingleFrameMovieCanExpandToTheCompleteIndexedSource)
{
    QTemporaryDir temporary;
    const auto source = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-movie/linked-movie.trk";
    const auto native = temporary.filePath("single.motrack");
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(source));
    auto* plot = window.findChild<QWidget*>("positionPlot");
    auto* canvas = window.findChild<QWidget*>("videoCanvas");
    auto* slider = window.findChild<QSlider*>("stepSlider");
    auto* settings = window.findChild<QAction*>("clipSettings");
    ASSERT_TRUE(plot && canvas && slider && settings);
    for (const bool expand : {false, true})
    {
        SCOPED_TRACE(expand);
        ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
        EXPECT_FALSE(window.isWindowModified());
        int maximum = -1;
        bool accepted = false;
        QTimer::singleShot(0,
                           &window,
                           [&]
                           {
                               if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                               {
                                   auto* first = dialog->findChild<QSpinBox*>("clipStart");
                                   auto* last = dialog->findChild<QSpinBox*>("clipEnd");
                                   auto* stride = dialog->findChild<QSpinBox*>("clipStride");
                                   if (!first || !last || !stride)
                                   {
                                       dialog->reject();
                                       return;
                                   }
                                   maximum = last->maximum();
                                   first->setValue(expand ? 0 : 2);
                                   last->setValue(expand ? 3 : 2);
                                   stride->setValue(1);
                                   accepted = true;
                                   dialog->accept();
                               }
                           });
        settings->trigger();
        ASSERT_TRUE(accepted);
        ASSERT_EQ(maximum, 3);
        ASSERT_TRUE(window.saveWorkspace(native));
        const auto saved = motrack::readWorkspaceDocument(native);
        EXPECT_EQ(motrack::test::reduced(saved.project).clip.sourceFrameCount, 4);
        EXPECT_EQ(motrack::test::reduced(saved.project).clip.firstFrame, expand ? 0 : 2);
        EXPECT_EQ(motrack::test::reduced(saved.project).clip.stepCount, expand ? 4 : 1);
        EXPECT_EQ(motrack::test::reduced(saved.project).pointMasses,
                  motrack::test::reduced(motrack::importTrackerDocument(source).project).pointMasses);
        if (!expand)
            ASSERT_TRUE(window.loadProject(native));
    }
    slider->setValue(3);
    ASSERT_TRUE(QTest::qWaitFor([canvas] { return canvas->accessibleName() == "Frame 3"; }));
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).clip.stepCount, 4);
}

TEST(PairedWorkspace, ShorterLinkedMovieKeepsSavedClipAndMeasurementsReadable)
{
    QTemporaryDir temporary;
    const auto movieFixture = QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-movie/";
    const auto source = temporary.filePath("longer-clip.trk");
    const auto native = temporary.filePath("retained.motrack");
    // The recorded clip spans five frames, but the available replacement movie has only four.
    auto xml = bytes(movieFixture + "linked-movie.trk");
    xml.replace(R"(name="stepcount" type="int">4<)", R"(name="stepcount" type="int">5<)");
    xml.replace(R"(name="[2]" type="object")", R"(name="[4]" type="object")");
    put(source, xml);
    ASSERT_TRUE(QFile::copy(movieFixture + "constant-rate.avi", temporary.filePath("constant-rate.avi")));
    const auto original = motrack::test::reduced(motrack::importTrackerDocument(source).project);
    ASSERT_EQ(original.clip.stepCount, 5);
    ASSERT_EQ(original.pointMasses.at(0).marks.back().frame, 4);
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(source));
    auto* plot = window.findChild<QWidget*>("positionPlot");
    auto* slider = window.findChild<QSlider*>("stepSlider");
    ASSERT_TRUE(plot && slider);
    ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
    EXPECT_FALSE(window.isWindowModified());
    ASSERT_TRUE(window.saveWorkspace(native));
    const auto saved = motrack::readWorkspaceDocument(native);
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.sourceFrameCount, 5);
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.firstFrame, 0);
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.stepSize, 1);
    EXPECT_EQ(motrack::test::reduced(saved.project).clip.stepCount, 5);
    EXPECT_EQ(motrack::test::reduced(saved.project).pointMasses, motrack::test::reduced(original).pointMasses);
    EXPECT_EQ(saved.movieFrameTimes, (std::vector<double>{0.0, 0.125, 0.25, 0.375}));
    ASSERT_TRUE(window.loadProject(native));
    EXPECT_EQ(slider->maximum(), 4);
    EXPECT_FALSE(window.isWindowModified());
    auto trimmed = saved;
    motrack::test::changeProject(trimmed, [&](motrack::LegacyProject& project) { project.clip.stepCount = 3; });
    trimmed.movieFrameTimes.clear();
    const auto trimmedPath = temporary.filePath("trimmed.motrack");
    motrack::writeWorkspaceDocument(trimmedPath, trimmed);
    ASSERT_TRUE(window.loadProject(trimmedPath));
    ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
    ASSERT_TRUE(window.saveWorkspace(trimmedPath));
    const auto retrimmed = motrack::readWorkspaceDocument(trimmedPath);
    EXPECT_EQ(motrack::test::reduced(retrimmed.project).clip.sourceFrameCount, 5);
    EXPECT_EQ(motrack::test::reduced(retrimmed.project).pointMasses, motrack::test::reduced(original).pointMasses);
}

TEST(PairedWorkspace, SavesEditedLinkedAndArchivedProjectsAndOrdinarySaveUsesTheSameFile)
{
    for (const bool archive : {false, true})
    {
        SCOPED_TRACE(archive);
        QTemporaryDir temporary;
        motrack::MainWindow window;
        EXPECT_FALSE(window.saveWorkspace(temporary.filePath("empty.motrack")));
        ASSERT_TRUE(window.loadProject(fixture(archive ? "archived-images.trz" : "linked-images.trk")));
        ASSERT_TRUE(editMass(window, 5));
        const auto nativePath = temporary.filePath("saved.motrack");
        ASSERT_TRUE(window.saveWorkspace(nativePath));
        EXPECT_FALSE(window.isWindowModified());
        const auto native = motrack::readWorkspaceDocument(nativePath);
        EXPECT_DOUBLE_EQ(motrack::test::reduced(native.project).pointMasses.at(0).mass, 5);
        if (archive)
        {
            ASSERT_TRUE(native.archivePayload);
            EXPECT_EQ(bytes(native.archivePayload->sourcePath()), bytes(fixture("archived-images.trz")));
        }
        else
        {
            const auto sequence = motrack::ImageSequence::open(nativePath, motrack::test::reduced(native.project).clip);
            if (!sequence)
                FAIL() << "The saved project lost its image sequence.";
            const auto frame = sequence->readStep(0);
            if (!frame)
                FAIL() << "The saved project lost its first frame.";
            EXPECT_EQ(frame->image, QImage(fixture("images/frame0.png")));
        }
        ASSERT_TRUE(editMass(window, 7));
        auto* save = window.findChild<QAction*>("saveProject");
        ASSERT_NE(save, nullptr);
        save->trigger();
        EXPECT_FALSE(window.isWindowModified());
        EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(nativePath).project).pointMasses.at(0).mass, 7);
        ASSERT_TRUE(window.loadProject(nativePath));
        auto* canvas = window.findChild<QWidget*>("videoCanvas");
        ASSERT_NE(canvas, nullptr);
        EXPECT_EQ(canvas->accessibleName(), "Frame 0");
    }
}

TEST(PairedWorkspace, SavesMediaClipSettingsAndReopensTheSameSourceFramesThroughUndoRedo)
{
    for (const bool movie : {false, true})
    {
        SCOPED_TRACE(movie);
        const auto source = movie ? QString::fromUtf8(MOTRACK_FIXTURES) + "/../corpus/fixtures/linked-movie/linked-movie.trk" : fixture();
        QTemporaryDir temporary;
        motrack::MainWindow window;
        ASSERT_TRUE(window.loadProject(source));
        if (movie)
        {
            auto* plot = window.findChild<QWidget*>("positionPlot");
            ASSERT_NE(plot, nullptr);
            ASSERT_TRUE(QTest::qWaitFor([plot] { return plot->accessibleName().endsWith("Time (s)"); }));
        }
        auto* settings = window.findChild<QAction*>("clipSettings");
        auto* undo = window.findChild<QAction*>("undoEdit");
        auto* redo = window.findChild<QAction*>("redoEdit");
        auto* save = window.findChild<QAction*>("saveProject");
        auto* slider = window.findChild<QSlider*>("stepSlider");
        ASSERT_TRUE(settings && undo && redo && save && slider);
        ASSERT_TRUE(settings->isEnabled());
        bool accepted = false;
        QTimer::singleShot(0,
                           &window,
                           [&accepted]
                           {
                               if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                               {
                                   auto* first = dialog->findChild<QSpinBox*>("clipStart");
                                   auto* stride = dialog->findChild<QSpinBox*>("clipStride");
                                   if (!first || !stride)
                                   {
                                       dialog->reject();
                                       return;
                                   }
                                   first->setValue(1);
                                   stride->setValue(2);
                                   accepted = true;
                                   dialog->accept();
                               }
                           });
        settings->trigger();
        ASSERT_TRUE(accepted);
        ASSERT_TRUE(window.isWindowModified());
        EXPECT_EQ(slider->maximum(), 1);
        const auto native = temporary.filePath("clip.motrack");
        ASSERT_TRUE(window.saveWorkspace(native));
        EXPECT_FALSE(window.isWindowModified());
        const auto trimmed = motrack::test::reduced(motrack::readWorkspaceDocument(native).project);
        EXPECT_EQ(trimmed.clip.firstFrame, 1);
        EXPECT_EQ(trimmed.clip.stepSize, 2);
        EXPECT_EQ(trimmed.clip.stepCount, 2);
        EXPECT_EQ(trimmed.pointMasses, motrack::test::reduced(motrack::importTrackerDocument(source).project).pointMasses);
        undo->trigger();
        EXPECT_TRUE(window.isWindowModified());
        save->trigger();
        EXPECT_FALSE(window.isWindowModified());
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).clip.firstFrame, 0);
        redo->trigger();
        save->trigger();
        EXPECT_FALSE(window.isWindowModified());
        EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project), trimmed);
        ASSERT_TRUE(window.loadProject(native));
        EXPECT_EQ(slider->maximum(), 1);
        const auto reopened = motrack::readWorkspaceDocument(native);
        if (movie)
        {
            EXPECT_EQ(reopened.movieFrameTimes, (std::vector<double>{0.0, 0.125, 0.25, 0.375}));
            auto* canvas = window.findChild<QWidget*>("videoCanvas");
            ASSERT_NE(canvas, nullptr);
            for (int step = 0; step < 2; ++step)
            {
                slider->setValue(step);
                ASSERT_TRUE(
                    QTest::qWaitFor([canvas, step] { return canvas->accessibleName() == "Frame " + QString::number(1 + step * 2); }));
            }
        }
        else
        {
            const auto sequence = motrack::ImageSequence::open(native, motrack::test::reduced(reopened.project).clip);
            if (!sequence)
                FAIL() << "The saved clip lost its image sequence.";
            const auto& savedSequence = sequence.value();
            for (int step = 0; step < 2; ++step)
            {
                const auto frame = savedSequence.readStep(step);
                if (!frame)
                    FAIL() << "The saved clip lost a source frame.";
                EXPECT_EQ(frame->image, QImage(fixture("images/frame" + QString::number(1 + step * 2) + ".png")));
            }
        }
    }
}

TEST(PairedWorkspace, SavesLongNamesThroughDesktopActions)
{
    for (const auto& stem : {QString(240, 'a'), QString::fromUtf8("é").repeated(120)})
    {
        SCOPED_TRACE(stem.toStdString());
        QTemporaryDir temporary;
        motrack::MainWindow window;
        ASSERT_TRUE(window.loadProject(fixture()));
        ASSERT_TRUE(editMass(window, 5));
        const auto native = temporary.filePath(stem + ".motrack");
        ASSERT_TRUE(window.saveWorkspace(native));
        EXPECT_FALSE(window.isWindowModified());
        ASSERT_TRUE(editMass(window, 7));
        auto* save = window.findChild<QAction*>("saveProject");
        ASSERT_NE(save, nullptr);
        save->trigger();
        EXPECT_FALSE(window.isWindowModified());
        EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(native).project).pointMasses.at(0).mass, 7);
        ASSERT_TRUE(window.loadProject(native));
        auto* canvas = window.findChild<QWidget*>("videoCanvas");
        ASSERT_NE(canvas, nullptr);
        EXPECT_EQ(canvas->accessibleName(), "Frame 0");
    }
}

TEST(PairedWorkspace, NativeCopiesCannotOverwritePendingPairedOutputs)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.trk");
    auto earlier = motrack::importTrackerDocument(fixture());
    ASSERT_EQ(motrack::writePairedDocuments(target, earlier, fixture()).status, motrack::PairedSaveStatus::Saved);
    motrack::TrackEdits edits;
    ASSERT_TRUE(edits.setPointMassValue(earlier.project, 0, 5));
    std::atomic_bool cancelled{false};
    const auto partial =
        motrack::writePairedDocuments(target,
                                      earlier,
                                      fixture(),
                                      &cancelled,
                                      [&cancelled](auto state) { cancelled = state == motrack::PairedSaveProgress::StandardSaved; });
    ASSERT_EQ(partial.status, motrack::PairedSaveStatus::RecoveryRequired);
    const auto standardBytes = bytes(target);
    const auto nativeBytes = bytes(partial.nativePath);
    const auto journalBytes = bytes(partial.recoveryPath);
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(fixture()));
    ASSERT_TRUE(editMass(window, 7));
    EXPECT_FALSE(window.saveWorkspace(partial.nativePath));
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Save your work under another name"));
    EXPECT_TRUE(window.isWindowModified());
    EXPECT_EQ(bytes(target), standardBytes);
    EXPECT_EQ(bytes(partial.nativePath), nativeBytes);
    EXPECT_EQ(bytes(partial.recoveryPath), journalBytes);
#ifndef Q_OS_WIN
    const auto alias = temporary.filePath("alias.motrack");
    ASSERT_TRUE(QFile::link(partial.nativePath, alias));
    EXPECT_FALSE(window.saveWorkspace(alias));
    EXPECT_EQ(bytes(partial.nativePath), nativeBytes);
#endif
    const auto copy = temporary.filePath("copy.motrack");
    ASSERT_TRUE(window.saveWorkspace(copy));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(copy).project).pointMasses.at(0).mass, 7);
    EXPECT_EQ(bytes(target), standardBytes);
    EXPECT_EQ(bytes(partial.nativePath), nativeBytes);
    EXPECT_EQ(bytes(partial.recoveryPath), journalBytes);
}

TEST(PairedWorkspace, NativeCopiesRespectAnActiveSiblingSaveLock)
{
    QTemporaryDir temporary;
    const auto target = temporary.filePath("saved.motrack");
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(fixture()));
    ASSERT_TRUE(window.saveWorkspace(target));
    const auto original = bytes(target);
    ASSERT_TRUE(editMass(window, 7));
    QLockFile lock(temporary.filePath(".saved.motrack-save.lock"));
    lock.setStaleLockTime(0);
    ASSERT_TRUE(lock.tryLock(0));
    EXPECT_FALSE(window.saveWorkspace(target));
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Wait for it to finish and retry"));
    EXPECT_EQ(bytes(target), original);
    EXPECT_TRUE(window.isWindowModified());
    ASSERT_TRUE(window.saveWorkspace(temporary.filePath("copy.motrack")));
    lock.unlock();
    ASSERT_TRUE(window.saveWorkspace(target));
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(target).project).pointMasses.at(0).mass, 7);
}

TEST(PairedWorkspace, AppliesPreparedOpensAfterSavingAndRejectsCanceledResults)
{
    for (const bool movie : {false, true})
    {
        for (const bool cancel : {false, true})
        {
            for (const bool failSave : {false, true})
            {
                SCOPED_TRACE(::testing::Message() << "movie=" << movie << " cancel=" << cancel << " failSave=" << failSave);
                QTemporaryDir temporary;
                QSemaphore entered;
                QSemaphore release;
                motrack::MainWindow window;
                ASSERT_TRUE(window.loadProject(fixture()));
                auto* pool = &window.executionServices().savePool();
                ASSERT_NE(pool, nullptr);
                pool->start(
                    [&]
                    {
                        entered.release();
                        static_cast<void>(release.tryAcquire(1, 5000));
                    });
                ASSERT_TRUE(entered.tryAcquire(1, 5000));
                const auto input = movie ? "vfr.mp4" : "image-sequence.trk";
                bool processed = false;
                QTimer::singleShot(0,
                                   &window,
                                   [&]
                                   {
                                       const auto path = QString::fromUtf8(MOTRACK_FIXTURES) + '/' + input;
                                       if (movie)
                                           window.openMovie(path);
                                       else
                                           window.openProject(path);
                                       EXPECT_TRUE(window.executionServices().analysisPool().waitForDone(5000));
                                       QCoreApplication::sendPostedEvents();
                                       EXPECT_TRUE(window.windowTitle().contains("linked-images.trk"));
                                       if (cancel)
                                       {
                                           window.openProject(temporary.filePath("missing.trk"));
                                           EXPECT_TRUE(window.executionServices().analysisPool().waitForDone(5000));
                                           QCoreApplication::sendPostedEvents();
                                       }
                                       processed = true;
                                       release.release();
                                   });
                const auto target = temporary.filePath(failSave ? "missing/saved.motrack" : "saved.motrack");
                EXPECT_EQ(window.saveWorkspace(target), !failSave);
                EXPECT_TRUE(processed);
                if (cancel)
                {
                    ASSERT_TRUE(
                        QTest::qWaitFor([&] { return window.statusBar()->currentMessage().startsWith("Could not open this project: "); }));
                    EXPECT_TRUE(window.windowTitle().contains(failSave ? "linked-images.trk" : "saved.motrack"));
                }
                else
                {
                    ASSERT_TRUE(QTest::qWaitFor([&] { return window.windowTitle().contains(input); }));
                }
                if (!failSave)
                {
                    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(target).project).pointMasses.at(0).mass, 2);
                }
            }
        }
    }
}

TEST(PairedWorkspace, DoesNotApplySaveCompletionToAReplacementDocument)
{
    QTemporaryDir temporary;
    QSemaphore entered;
    QSemaphore release;
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(fixture()));
    auto* pool = &window.executionServices().savePool();
    ASSERT_NE(pool, nullptr);
    pool->start(
        [&]
        {
            entered.release();
            static_cast<void>(release.tryAcquire(1, 5000));
        });
    ASSERT_TRUE(entered.tryAcquire(1, 5000));
    QTimer::singleShot(0,
                       &window,
                       [&]
                       {
                           EXPECT_TRUE(window.loadProject(fixture()));
                           release.release();
                       });
    const auto target = temporary.filePath("old.motrack");
    EXPECT_FALSE(window.saveWorkspace(target));
    EXPECT_TRUE(window.windowTitle().contains("linked-images.trk"));
    EXPECT_FALSE(window.isWindowModified());
    EXPECT_DOUBLE_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(target).project).pointMasses.at(0).mass, 2);
}

TEST(PairedWorkspace, EditsMadeWhileSavingStayUnsaved)
{
    QTemporaryDir temporary;
    QSemaphore entered;
    QSemaphore release;
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(fixture()));
    auto* pool = &window.executionServices().savePool();
    auto* create = window.findChild<QAction*>("newPointMass");
    ASSERT_TRUE(pool && create);
    pool->start(
        [&]
        {
            entered.release();
            static_cast<void>(release.tryAcquire(1, 5000));
        });
    ASSERT_TRUE(entered.tryAcquire(1, 5000));
    QTimer::singleShot(0,
                       &window,
                       [&]
                       {
                           create->trigger();
                           release.release();
                       });
    const auto target = temporary.filePath("saved.motrack");
    EXPECT_FALSE(window.saveWorkspace(target));
    EXPECT_TRUE(window.isWindowModified());
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(target).project).pointMasses.size(), 1u);
    ASSERT_TRUE(window.saveWorkspace(target));
    EXPECT_EQ(motrack::test::reduced(motrack::readWorkspaceDocument(target).project).pointMasses.size(), 2u);
    EXPECT_FALSE(window.isWindowModified());
}

TEST(PairedWorkspace, SavesOnlyUnderAMoTrackNameInAnExistingFolder)
{
    QTemporaryDir temporary;
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(fixture()));
    ASSERT_TRUE(editMass(window, 5));
    const auto tracker = temporary.filePath("saved.trk");
    put(tracker, "previous standard");
    EXPECT_FALSE(window.saveWorkspace(tracker, true));
    EXPECT_FALSE(window.saveWorkspace(temporary.filePath("saved.trz"), true));
    EXPECT_FALSE(window.saveWorkspace(temporary.filePath("missing/saved.motrack"), true));
    EXPECT_TRUE(window.isWindowModified());
    EXPECT_EQ(bytes(tracker), "previous standard");
    EXPECT_FALSE(QFileInfo::exists(temporary.filePath("saved.trz")));
}

TEST(PairedWorkspace, PendingOpensInvalidateTheNativeSaveChooser)
{
    QTemporaryDir temporary;
    const auto replacement = temporary.filePath("replacement.trk");
    ASSERT_TRUE(QFile::copy(fixture(), replacement));
    const auto target = temporary.filePath("saved.motrack");
    put(target, "keep existing destination");
    motrack::MainWindow window;
    window.show();
    ASSERT_TRUE(window.loadProject(fixture()));
    auto* action = window.findChild<QAction*>("saveWorkspace");
    ASSERT_NE(action, nullptr);
    QTimer poll;
    QTimer watchdog;
    bool replaced = false;
    QObject::connect(&poll,
                     &QTimer::timeout,
                     &window,
                     [&]
                     {
                         auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
                         if (!dialog)
                             return;
                         poll.stop();
                         window.openProject(replacement);
                         ASSERT_TRUE(window.executionServices().analysisPool().waitForDone(5000));
                         QCoreApplication::sendPostedEvents();
                         replaced = window.windowTitle().contains("replacement.trk");
                         ASSERT_TRUE(replaced);
                         dialog->setOption(QFileDialog::DontConfirmOverwrite);
                         if (auto* focused = dialog->focusWidget())
                             focused->clearFocus();
                         dialog->selectFile(target);
                         ASSERT_TRUE(QTest::qWaitFor([dialog, &target] { return dialog->selectedFiles() == QStringList{target}; }, 1500));
                         QMetaObject::invokeMethod(dialog, "accept");
                     });
    QObject::connect(&watchdog,
                     &QTimer::timeout,
                     &window,
                     []
                     {
                         if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                             dialog->reject();
                     });
    poll.start(10);
    watchdog.start(7000);
    action->trigger();
    EXPECT_TRUE(replaced);
    EXPECT_EQ(bytes(target), "keep existing destination");
}

TEST(PairedWorkspace, DestroyingTheWindowDuringSaveCancelsAndReleasesTheWorker)
{
    for (const bool throughMenu : {false, true})
    {
        SCOPED_TRACE(throughMenu);
        QTemporaryDir temporary;
        const auto target = temporary.filePath("saved.motrack");
        put(target, "previous destination");
        QSemaphore entered;
        QSemaphore release;
        auto window = std::make_unique<motrack::MainWindow>();
        ASSERT_TRUE(window->loadProject(fixture()));
        // MainWindow sets cancellation before QObject emits destroyed, then its child service lease can join.
        QObject::connect(window.get(), &QObject::destroyed, [&release] { release.release(); });
        auto* pool = &window->executionServices().savePool();
        ASSERT_NE(pool, nullptr);
        pool->start(
            [&]
            {
                entered.release();
                static_cast<void>(release.tryAcquire(1, 5000));
            });
        ASSERT_TRUE(entered.tryAcquire(1, 5000));
        QTimer poll;
        QTimer watchdog;
        bool choseFile = false;
        QObject::connect(
            &poll,
            &QTimer::timeout,
            [&]
            {
                if (throughMenu && !choseFile)
                {
                    if (auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget()))
                    {
                        choseFile = true;
                        dialog->setOption(QFileDialog::DontConfirmOverwrite, true);
                        // Qt leaves a focused filename editor unchanged in selectFile().
                        if (auto* focused = dialog->focusWidget())
                            focused->clearFocus();
                        dialog->selectFile(target);
                        ASSERT_TRUE(QTest::qWaitFor([dialog, &target] { return dialog->selectedFiles() == QStringList{target}; }, 1500))
                            << dialog->selectedFiles().join(", ").toStdString();
                        QMetaObject::invokeMethod(dialog, "accept");
                    }
                    return;
                }
                if (window && window->statusBar()->currentMessage() == "Saving project…")
                {
                    poll.stop();
                    window.reset();
                }
            });
        QObject::connect(&watchdog,
                         &QTimer::timeout,
                         [&]
                         {
                             release.release();
                             if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                                 dialog->reject();
                         });
        poll.start(10);
        watchdog.start(3000);
        if (throughMenu)
        {
            auto* action = window->findChild<QAction*>("saveWorkspace");
            ASSERT_NE(action, nullptr);
            action->trigger();
            EXPECT_TRUE(choseFile);
        }
        else
            EXPECT_FALSE(window->saveWorkspace(target));
        EXPECT_EQ(window, nullptr);
        EXPECT_EQ(bytes(target), "previous destination");
    }
}

TEST(PairedWorkspace, WindowDestructionDuringSaveDialogsLeavesNoDanglingWidgets)
{
    // The chooser, and discard prompts from close/open.
    for (const int phase : {0, 4, 5, 6, 7})
    {
        SCOPED_TRACE(phase);
        QTemporaryDir temporary;
        const auto saved = temporary.filePath("saved.motrack");
        const auto replacement = temporary.filePath("replacement.trk");
        ASSERT_TRUE(QFile::copy(fixture(), replacement));
        auto window = std::make_unique<motrack::MainWindow>();
        ASSERT_TRUE(window->loadProject(fixture()));
        if (phase >= 4)
            ASSERT_TRUE(editMass(*window, 5));
        QTimer poll;
        QTimer watchdog;
        bool destroyed = false;
        QObject::connect(&poll,
                         &QTimer::timeout,
                         [&]
                         {
                             if (qobject_cast<QFileDialog*>(QApplication::activeModalWidget()))
                             {
                                 if (phase > 0)
                                     return;
                             }
                             else if (!qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                                 return;
                             poll.stop();
                             destroyed = true;
                             window.reset();
                         });
        watchdog.setSingleShot(true);
        QObject::connect(&watchdog,
                         &QTimer::timeout,
                         []
                         {
                             if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget()))
                                 dialog->reject();
                         });
        poll.start(10);
        watchdog.start(4000);
        if (phase == 0)
        {
            window->findChild<QAction*>("saveWorkspace")->trigger();
        }
        else if (phase == 4)
            static_cast<void>(window->close());
        else if (phase == 5)
            window->openProject(replacement);
        else if (phase == 6)
            window->openMovie(QString::fromUtf8(MOTRACK_FIXTURES) + "/vfr.mp4");
        else
            EXPECT_FALSE(window->openImageSequence({fixture("images/frame0.png")}, 25));
        ASSERT_TRUE(QTest::qWaitFor([&] { return !window; }, 4500));
        EXPECT_TRUE(destroyed);
        EXPECT_FALSE(QFileInfo::exists(saved));
    }
}

#ifndef Q_OS_WIN
TEST(PairedWorkspace, RetainsRestoredMediaBindingsAfterSaveAndSourceRemoval)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(QDir(temporary.path()).mkpath("import"));
    ASSERT_TRUE(QDir(temporary.path()).mkpath("media"));
    ASSERT_TRUE(QDir(temporary.path()).mkpath("exports"));
    const auto input = temporary.filePath("import/input.trk");
    put(input, bytes(fixture()));
    motrack::MainWindow window;
    ASSERT_TRUE(window.loadProject(input));
    const auto media = temporary.filePath("media");
    const auto alias = temporary.filePath("import/images");
    ASSERT_TRUE(QFile::link(media, alias));
    for (int frame = 0; frame < 4; ++frame)
    {
        const auto name = "frame" + QString::number(frame) + ".png";
        ASSERT_TRUE(QFile::copy(fixture("images/" + name), media + '/' + name));
    }
    ASSERT_TRUE(window.saveWorkspace(temporary.filePath("exports/first.motrack")));
    ASSERT_TRUE(QFile::remove(input));
    ASSERT_TRUE(QFile::remove(alias));
    ASSERT_TRUE(QDir(temporary.path()).rmdir("import"));
    auto* slider = window.findChild<QSlider*>("stepSlider");
    auto* canvas = window.findChild<QWidget*>("videoCanvas");
    ASSERT_TRUE(slider && canvas);
    slider->setValue(2);
    EXPECT_EQ(canvas->accessibleName(), "Frame 2");
    slider->setValue(0);
    EXPECT_EQ(canvas->accessibleName(), "Frame 0");
    ASSERT_TRUE(editMass(window, 7));
    const auto output = temporary.filePath("exports/second.motrack");
    ASSERT_TRUE(window.saveWorkspace(output));
    EXPECT_FALSE(window.isWindowModified());
    const auto native = motrack::readWorkspaceDocument(output);
    EXPECT_DOUBLE_EQ(motrack::test::reduced(native.project).pointMasses.at(0).mass, 7);
    for (int frame = 0; frame < 4; ++frame)
    {
        const auto name = "frame" + QString::number(frame) + ".png";
        EXPECT_EQ(motrack::test::reduced(native.project).clip.mediaReferences.at(frame), ("../media/" + name).toStdString());
    }
}
#endif

} // namespace
