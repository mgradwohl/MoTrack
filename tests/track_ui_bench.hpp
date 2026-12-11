#pragma once

// Builds small Tracker experiments and opens them in an editor window, for the window tests of the track list and the
// inspector (tests/track_ui_test.cpp, tests/inspector_test.cpp).

#include "main_window.hpp"
#include "model/commands.hpp"
#include "model/track_rows.hpp"
#include "model/tracker_document.hpp"
#include "osp/render.hpp"
#include "osp/source.hpp"
#include "osp/value.hpp"
#include "video_canvas.hpp"
#include "workspace_context.hpp"
#include "workspace_input.hpp"

#include <QAbstractItemModel>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QFile>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace motrack::test::ui
{

namespace model = motrack::model;
namespace osp = motrack::osp;
using model::ObjectId;
using model::TrackerDocument;

inline std::string cls(std::string_view name)
{
    return "org.opensourcephysics.cabrillo.tracker." + std::string(name);
}

/// An element of `tracks` of a Tracker class, with a saved name unless `name` is absent.
inline osp::PropertyValue
track(std::string_view className, std::optional<std::string_view> name, std::vector<osp::PropertyValue> fields = {})
{
    osp::ObjectValue object{.className = cls(className)};
    if (name)
    {
        object.properties.push_back(osp::stringProperty("name", *name));
    }
    for (auto& field : fields)
    {
        object.properties.push_back(std::move(field));
    }
    return osp::objectProperty("item", std::move(object));
}

/// A Tracker file with these tracks, the name of the selected one, a clip and a mass unit, when given.
inline std::string trackerXml(std::vector<osp::PropertyValue> tracks,
                              std::optional<std::string_view> selected,
                              const std::optional<osp::ObjectValue>& clip = std::nullopt,
                              std::optional<std::string_view> massUnit = std::nullopt)
{
    osp::ObjectValue panel{.className = cls("TrackerPanel")};
    if (massUnit)
    {
        panel.properties.push_back(osp::stringProperty("mass_unit", *massUnit));
    }
    if (selected)
    {
        panel.properties.push_back(osp::stringProperty("selectedtrack", *selected));
    }
    if (clip)
    {
        panel.properties.push_back(osp::objectProperty("videoclip", *clip));
    }
    panel.properties.push_back(osp::collectionProperty("tracks", "java.util.ArrayList", std::move(tracks)));
    auto xml = osp::write(panel);
    if (!xml)
    {
        throw std::runtime_error(xml.error().message);
    }
    return *std::move(xml);
}

inline TrackerDocument importXml(std::string xml)
{
    auto source = osp::parse(std::move(xml));
    if (!source)
    {
        throw std::runtime_error(source.error().message);
    }
    auto document = TrackerDocument::importBaseline(*std::move(source));
    if (!document)
    {
        throw std::runtime_error(document.error().message);
    }
    return *std::move(document);
}

inline ObjectId idOf(const TrackerDocument& document, std::string_view label)
{
    for (const auto& row : model::trackRows(document))
    {
        if (row.label == label)
        {
            return row.id;
        }
    }
    throw std::runtime_error("No track is called " + std::string(label));
}

inline QStringList shown(const QAbstractItemModel& rows)
{
    QStringList result;
    for (int row = 0; row < rows.rowCount(); ++row)
    {
        result.push_back(rows.index(row, 0).data().toString());
    }
    return result;
}

inline osp::PropertyValue frameData(std::string_view frameClass, const std::map<int, std::vector<osp::PropertyValue>>& frames)
{
    std::vector<std::optional<osp::PropertyValue>> elements(frames.empty() ? 0 : static_cast<std::size_t>(frames.rbegin()->first) + 1);
    for (const auto& [frame, fields] : frames)
    {
        elements.at(static_cast<std::size_t>(frame)) =
            osp::objectProperty({}, osp::ObjectValue{.className = cls(frameClass), .properties = fields});
    }
    return osp::arrayProperty("framedata", "[L" + cls(frameClass) + ";", elements);
}

inline osp::PropertyValue massTrack(std::string_view name, const std::map<int, model::Mark>& marks = {})
{
    std::vector<osp::PropertyValue> fields;
    if (!marks.empty())
    {
        std::map<int, std::vector<osp::PropertyValue>> frames;
        for (const auto& [frame, mark] : marks)
        {
            frames[frame] = {osp::doubleProperty("x", mark.x), osp::doubleProperty("y", mark.y)};
        }
        fields.push_back(frameData("PointMass$FrameData", frames));
    }
    return track("PointMass", name, std::move(fields));
}

/// A vector with one sample, at frame 0.
inline osp::PropertyValue vectorTrack(std::string_view name)
{
    return track("Vector",
                 name,
                 {frameData("Vector$FrameData",
                            {{0,
                              {osp::doubleProperty("xtail", 10),
                               osp::doubleProperty("ytail", 12),
                               osp::doubleProperty("xcomponent", 5),
                               osp::doubleProperty("ycomponent", 6)}}})});
}

/// Writes an experiment of three frames, in which a textured patch moves 6 pixels to the right, from (22, 22).
inline QString writeExperiment(const QTemporaryDir& folder,
                               const QString& name,
                               std::vector<osp::PropertyValue> tracks,
                               std::optional<std::string_view> selectedTrack = std::nullopt,
                               std::optional<std::string_view> massUnit = std::nullopt)
{
    std::vector<std::optional<osp::PropertyValue>> paths;
    paths.reserve(3);
    for (int frame = 0; frame < 3; ++frame)
    {
        const auto image = QString("frame%1.png").arg(frame);
        QImage pixels(64, 48, QImage::Format_Grayscale8);
        pixels.fill(30);
        for (int y = -5; y <= 5; ++y)
        {
            for (int x = -5; x <= 5; ++x)
            {
                pixels.scanLine(22 + y)[22 + frame * 6 + x] =
                    static_cast<uchar>(((x + 5) * 71 + (y + 5) * 103 + (x * y + 25) * 19) % 190 + 30);
            }
        }
        if (!pixels.save(folder.filePath(image)))
        {
            throw std::runtime_error("Could not write a frame.");
        }
        paths.emplace_back(osp::stringProperty({}, image.toStdString()));
    }
    const osp::ObjectValue video{
        .className = "org.opensourcephysics.media.core.ImageVideo",
        .properties = {osp::doubleProperty("delta_t", 50), osp::arrayProperty("paths", "[Ljava.lang.String;", paths)}};
    const osp::ObjectValue clip{.className = "org.opensourcephysics.media.core.VideoClip",
                                .properties = {osp::intProperty("startframe", 0),
                                               osp::intProperty("stepsize", 1),
                                               osp::intProperty("stepcount", 3),
                                               osp::objectProperty("video", video)}};
    QFile file(folder.filePath(name));
    const auto xml = QByteArray::fromStdString(trackerXml(std::move(tracks), selectedTrack, clip, massUnit));
    if (!file.open(QIODevice::WriteOnly) || file.write(xml) != xml.size())
    {
        throw std::runtime_error("Could not write the experiment.");
    }
    return file.fileName();
}

template <typename T> T& child(const QWidget& window, const char* name)
{
    auto* found = window.findChild<T*>(name);
    if (found == nullptr)
    {
        throw std::runtime_error(std::string("The window has no ") + name);
    }
    return *found;
}

inline bool click(motrack::MainWindow& window, double x, double y, bool shift = true)
{
    auto* canvas = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
    return canvas != nullptr && canvas->pick({x, y}, shift);
}

inline QString status(const motrack::MainWindow& window)
{
    return window.statusBar()->currentMessage();
}

inline QString chosen(const motrack::MainWindow& window)
{
    return child<QComboBox>(window, "trackPicker").currentText();
}

inline void choose(const motrack::MainWindow& window, const QString& name)
{
    auto& box = child<QComboBox>(window, "trackPicker");
    box.setCurrentIndex(box.findText(name));
    ASSERT_EQ(box.currentText(), name);
}

inline QStringList listed(const motrack::MainWindow& window)
{
    return shown(*child<QListView>(window, "trackList").model());
}

/// Right-clicks a listed row, which opens its menu unless its track is gone.
inline void rightClick(const motrack::MainWindow& window, const QString& name)
{
    auto& list = child<QListView>(window, "trackList");
    const auto row = static_cast<int>(shown(*list.model()).indexOf(name));
    const auto place = list.visualRect(list.model()->index(row, 0)).center();
    QContextMenuEvent event(QContextMenuEvent::Mouse, place, list.viewport()->mapToGlobal(place));
    QApplication::sendEvent(list.viewport(), &event);
}

inline QMenu& rowMenu(const motrack::MainWindow& window, const QString& name)
{
    rightClick(window, name);
    return child<QMenu>(window, "trackRowMenu");
}

inline void close(QMenu& menu)
{
    menu.close();
    QCoreApplication::sendPostedEvents(&menu, QEvent::DeferredDelete);
}

inline std::optional<model::Mark> markOf(const TrackerDocument& document, ObjectId id, int frame)
{
    const auto* object = document.object(id);
    const auto* mass = object != nullptr ? std::get_if<model::PointMassState>(object->value.get()) : nullptr;
    const auto* found = mass != nullptr ? mass->marks.find(frame) : nullptr;
    return found != nullptr ? std::optional(found->value) : std::nullopt;
}

/// One experiment of a workspace: its editor, and the live document and history that the editor shows and edits.
struct Bench
{
    explicit Bench(const QString& path, std::shared_ptr<motrack::WorkspaceContext> shared = {})
        : workspace(shared ? std::move(shared) : std::make_shared<motrack::WorkspaceContext>())
    {
        auto input = motrack::prepareWorkspaceInput(path);
        id = motrack::adoptWorkspaceInput(workspace->session(), input).documents.front();
        open();
    }

    /// Creates the editor, again after it was hidden.
    void open()
    {
        window.reset();
        window = std::make_unique<motrack::MainWindow>(workspace, id);
        window->show();
    }

    [[nodiscard]] TrackerDocument& document() const
    {
        return workspace->session().project(id);
    }

    /// A copy of the live document, to compare it with later. A reference would compare the document with itself.
    [[nodiscard]] TrackerDocument snapshot() const
    {
        return document();
    }

    [[nodiscard]] motrack::TrackEdits& edits() const
    {
        return workspace->session().history(id);
    }

    /// Applies a command as something other than this editor would, so the editor does not know of it yet.
    void elsewhere(const model::Command& command) const
    {
        const auto applied = edits().apply(document(), command);
        ASSERT_TRUE(applied) << applied.error().message;
    }

    std::shared_ptr<motrack::WorkspaceContext> workspace;
    QUuid id;
    std::unique_ptr<motrack::MainWindow> window;
};

// The inspector's editors, by family and field.

inline QString editorName(model::Family family, std::string_view field)
{
    return QStringLiteral("inspector.%1.%2").arg(QString::fromUtf8(model::familyName(family)), QString::fromUtf8(field));
}

inline QLineEdit& input(const motrack::MainWindow& window, model::Family family, std::string_view field)
{
    return child<QLineEdit>(window, editorName(family, field).toUtf8().constData());
}

/// The problem shown under an editor, or nothing.
inline QString problemOf(const motrack::MainWindow& window, model::Family family, std::string_view field)
{
    const auto& label = child<QLabel>(window, (editorName(family, field) + ".problem").toUtf8().constData());
    return label.isVisible() ? label.text() : QString();
}

inline void activate(motrack::MainWindow& window)
{
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window));
}

/// Puts `text` in place of what the field holds, as the user would, without committing it.
inline void typeInto(QLineEdit& field, const QString& text)
{
    field.setFocus(Qt::OtherFocusReason);
    field.selectAll();
    // As pasted: a tab typed would move the focus, and a long name is slow to type.
    field.insert(text);
}

inline void enter(QLineEdit& field)
{
    QTest::keyClick(&field, Qt::Key_Return);
}

} // namespace motrack::test::ui
