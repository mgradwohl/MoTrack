#include "main_window.hpp"

#include "display_locale.hpp"
#include "inspector/field_presentation.hpp"
#include "inspector/inspector_panel.hpp"
#include "local_media_path.hpp"
#include "lost_data_text.hpp"
#include "measurements.hpp"
#include "model/calibration_view.hpp"
#include "model/codecs.hpp"
#include "model/commands.hpp"
#include "model/descriptors.hpp"
#include "model/families.hpp"
#include "model/track_rows.hpp"
#include "movie_worker.hpp"
#include "number_input.hpp"
#include "paired_save.hpp"
#include "position_plot.hpp"
#include "protected_originals.hpp"
#include "save_names.hpp"
#include "tracker_archive.hpp"
#include "tracker_writer.hpp"
#include "video_canvas.hpp"
#include "video_reader.hpp"
#include "workspace_document.hpp"

#include <QCheckBox>
#include <QCloseEvent>
#include <QCollator>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHash>
#include <QImageReader>
#include <QInputDialog>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLocale>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QStyle>
#include <QTableWidget>
#include <QThreadPool>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <cmath>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace motrack
{

namespace
{
/// QObject emits destroyed before deleting children. Retain shared services until that notification
/// has released any observers waiting on window teardown, then join only when the last owner goes away.
class WorkspaceServiceLease final : public QObject
{
  public:
    WorkspaceServiceLease(std::shared_ptr<WorkspaceServices> services, QObject* parent) : QObject(parent), m_Services(std::move(services))
    {}

  private:
    std::shared_ptr<WorkspaceServices> m_Services;
};

QString physicalSourcePath(const QString& path)
{
    const QFileInfo info(path);
    const auto physical = info.canonicalFilePath();
    return physical.isEmpty() ? info.absoluteFilePath() : physical;
}

bool isLinkedMediaDocument(const WorkspaceDocument& document)
{
    const auto& media = document.project.media();
    if (!document.project.baseline() || document.archivePayload || document.archiveMember || !document.archiveReference.empty() ||
        document.useDisplayOrientation || media.references.empty())
        return false;
    if (!document.movie)
        return document.movieFrameTimes.empty();
    return document.alignMovieToClip && !document.movieFrameTimes.empty() &&
           std::cmp_equal(media.sourceFrameCount.value_or(0), document.movieFrameTimes.size()) && media.references.size() == 1 &&
           QFileInfo(QString::fromStdString(media.references.front())).suffix().compare("mov", Qt::CaseInsensitive) == 0;
}

// Dialogs may lose their parent inside the nested event loop. Qt owns these heap children;
// guarded cleanup also finishes before the caller starts another dialog or a worker.
// Synchronous destroyed signals guard the GUI-thread borrows; the local context disconnects
// before either flag leaves scope. This avoids nested weak-control-block cleanup on the dead-parent path.
std::optional<QString>
chooseSaveFile(QWidget* parent, const QString& title, const QString& initial, const QString& filter, const QString& suffix)
{
    bool ownerAlive = true;
    bool dialogAlive = true;
    QObject lifetime;
    QObject::connect(parent, &QObject::destroyed, &lifetime, [&ownerAlive] { ownerAlive = false; });
    auto* dialog = new QFileDialog(parent, title, initial, filter);
    QObject::connect(dialog, &QObject::destroyed, &lifetime, [&dialogAlive] { dialogAlive = false; });
    dialog->setAcceptMode(QFileDialog::AcceptSave);
    dialog->setDefaultSuffix(suffix);
    const auto result = dialog->exec();
    std::optional<QString> path;
    if (ownerAlive && dialogAlive && result == QDialog::Accepted)
        path = dialog->selectedFiles().value(0);
    if (dialogAlive)
        delete dialog;
    return ownerAlive ? path : std::nullopt;
}

/// The names of those files in the record of an interrupted save that saving a pair to `destination` replaces. Without a
/// readable record, these are the files of that pair.
QStringList replacedNames(const QStringList& recorded, const QString& destination)
{
    const auto pair = pairedPaths(destination);
    const auto same = [](const QString& first, const QString& second)
    {
        if (sameLocalFile(first, second))
            return true;
        // No file system can compare files that the interrupted save has not written yet. On some drives, names that differ
        // only in case or in their Unicode form are one file. So this can ask once too often, but never too little.
        constexpr auto FORM = QString::NormalizationForm_C;
        return !QFileInfo::exists(first) && !QFileInfo::exists(second) &&
               first.normalized(FORM).compare(second.normalized(FORM), Qt::CaseInsensitive) == 0;
    };
    QStringList names;
    for (const auto& file : recorded.isEmpty() ? QStringList(pair.begin(), pair.end()) : recorded)
        if (std::ranges::any_of(pair, [&](const auto& own) { return same(file, own); }))
            names.append(QFileInfo(file).fileName());
    return names;
}

QMessageBox::StandardButton askSaveQuestion(QWidget* parent,
                                            const QString& title,
                                            const QString& text,
                                            QMessageBox::StandardButtons buttons,
                                            QMessageBox::StandardButton defaultButton,
                                            const QString& name = {},
                                            const std::vector<std::pair<QMessageBox::StandardButton, QString>>& labels = {})
{
    bool ownerAlive = true;
    bool dialogAlive = true;
    QObject lifetime;
    QObject::connect(parent, &QObject::destroyed, &lifetime, [&ownerAlive] { ownerAlive = false; });
    auto* dialog = new QMessageBox(QMessageBox::Question, title, text, buttons, parent);
    dialog->setTextFormat(Qt::PlainText);
    QObject::connect(dialog, &QObject::destroyed, &lifetime, [&dialogAlive] { dialogAlive = false; });
    dialog->setDefaultButton(defaultButton);
    dialog->setObjectName(name);
    for (const auto& [button, label] : labels)
        dialog->button(button)->setText(label);
    static_cast<void>(dialog->exec());
    const auto result = ownerAlive && dialogAlive ? dialog->standardButton(dialog->clickedButton()) : QMessageBox::Cancel;
    if (dialogAlive)
        delete dialog;
    return ownerAlive ? result : QMessageBox::Cancel;
}

/// The track list's view: narrow beside the video, and a right click opens the menu of its row without selecting it,
/// because that menu acts on its own row whatever is selected.
class TrackListView final : public QListView
{
  public:
    [[nodiscard]] QSize sizeHint() const override
    {
        return {160, 160};
    }

  protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::RightButton)
        {
            QListView::mousePressEvent(event);
        }
    }
};

/// The first numbered name that no track of the document has, whatever its kind: the check that the command makes, so
/// creating a track with it succeeds. `name` gives the name of a number. The numbers start after the family's tracks.
template <typename Name> std::string freeTrackName(const model::TrackerDocument& document, model::Family family, Name name)
{
    auto number =
        1 + std::ranges::count_if(
                document.objects(),
                [family](const model::ObjectSlot& object)
                { return object.role == model::Role::Track && object.state == model::ObjectState::Live && object.family() == family; });
    auto candidate = name(number).toStdString();
    while (model::trackLabelInUse(document, candidate))
    {
        candidate = name(++number).toStdString();
    }
    return candidate;
}

/// The mark or vector sample that a track holds at a frame; `std::monostate` when it holds none.
model::CommandValue frameValue(const model::ObjectSlot& track, int frame)
{
    return model::fieldValue(*track.value, "framedata", frame).value_or(model::CommandValue{});
}

/// The last element before a frame, or nothing.
template <typename T> std::optional<T> previousElement(const model::FrameSeries<T>& series, int frame)
{
    std::optional<T> previous;
    series.forEach(
        [&](std::int32_t at, const model::FrameElement<T>& element)
        {
            if (at < frame)
            {
                previous = element.value;
            }
        });
    return previous;
}

/// The edit that gives a track's frame the mark or sample `after` in place of `before`, with a point mass's key frames.
/// Stale when the frame no longer holds `before`.
std::expected<model::Command, model::CommandError> frameEdit(const model::TrackerDocument& document,
                                                             model::ObjectId track,
                                                             int frame,
                                                             const model::CommandValue& before,
                                                             const model::CommandValue& after)
{
    const auto* slot = document.object(track);
    if (slot == nullptr || slot->family() != model::Family::PointMass)
    {
        return model::SetField{.object = track, .field = "framedata", .frame = frame, .before = before, .after = after};
    }
    // `setMark` would start from whatever mark is there now.
    if (!model::sameValue(frameValue(*slot, frame), before))
    {
        return std::unexpected(model::CommandError{.code = model::CommandErrorCode::StaleValue});
    }
    const auto* mark = std::get_if<model::FrameElement<model::Mark>>(&after);
    return model::setMark(document, track, frame, mark != nullptr ? std::optional(mark->value) : std::nullopt);
}

/// Whether a command was refused because its document, object or value is no longer what it was made for. Trying it
/// again with another value cannot help.
bool isStale(model::CommandErrorCode code)
{
    return code == model::CommandErrorCode::UnknownObject || code == model::CommandErrorCode::StaleValue ||
           code == model::CommandErrorCode::ForeignDocument;
}
} // namespace

struct MainWindow::PreparedProject
{
    WorkspaceDocument document;
    std::shared_ptr<const TrackerArchive> archive;
    QString member;
    QString mediaProjectPath;
    std::optional<KnownTarget> opened; ///< The source before it was read (SaveState::reset).
    bool chooseArchiveTab = false;
    QString failure;                  ///< Set instead of a document when preparing it failed off the GUI thread.
    std::vector<MissingData> missing; ///< With `failure`: what a native project lost that it cannot be opened without.
};

namespace
{

/// The clip range a tool or dialog starts from: a change of it drops the tool's result.
struct ClipSpan
{
    std::int32_t firstFrame = 0;
    std::int32_t stepSize = 1;
    std::optional<std::int32_t> stepCount{};

    bool operator==(const ClipSpan&) const = default;
};

ClipSpan clipSpan(const model::TrackerDocument& document)
{
    const auto clip = model::clipTimeline(document);
    return {.firstFrame = clip.firstFrame, .stepSize = clip.stepSize, .stepCount = clip.stepCount};
}

std::optional<model::CoordinatesState> coordinatesOf(const model::TrackerDocument& document)
{
    const auto* coordinates = document.singleton(model::Role::Coordinates);
    const auto* state =
        coordinates != nullptr && coordinates->value ? std::get_if<model::CoordinatesState>(coordinates->value.get()) : nullptr;
    return state != nullptr ? std::optional(*state) : std::nullopt;
}

/// The states of the listed tracks of one family, in the order the track list shows them.
template <typename State> std::vector<const State*> listedStates(const model::TrackerDocument& document)
{
    std::vector<const State*> states;
    for (const auto& row : model::trackRows(document))
    {
        const auto* object = document.object(row.id);
        if (const auto* state = object != nullptr && object->value ? std::get_if<State>(object->value.get()) : nullptr)
        {
            states.push_back(state);
        }
    }
    return states;
}

} // namespace

MainWindow::MainWindow(std::shared_ptr<WorkspaceServices> services)
{
    if (!services)
        services = std::make_shared<WorkspaceServices>();
    m_Services = services.get();
    new WorkspaceServiceLease(std::move(services), this);
    m_SavePool = &m_Services->savePool();
    connect(m_Services,
            &WorkspaceServices::frameDecoded,
            this,
            [this](const MovieFrameResult& result)
            {
                if (result.request.token.document == m_FrameDocument && result.request.media == m_MediaGeneration &&
                    result.request.sequence == m_RequestGeneration)
                {
                    if (m_Workspace && !m_Workspace->session().finishJob(result.request.token))
                        return;
                    displayFrame({.number = result.request.frame, .image = result.image}, tr("This video frame could not be decoded."));
                }
            });
    setWindowTitle("MoTrack");
    resize(1000, 650);
    auto* open = new QAction(tr("&Open project…"), this);
    open->setObjectName("openProject");
    open->setShortcut(QKeySequence::Open);
    auto* fileMenu = menuBar()->addMenu(tr("&File"));
    fileMenu->addAction(open);
    auto* openMovieAction = fileMenu->addAction(tr("Open &video…"));
    openMovieAction->setObjectName("openMovie");
    auto* openImagesAction = fileMenu->addAction(tr("Open &images…"));
    openImagesAction->setObjectName("openImages");
    m_OpenActions = {open, openMovieAction, openImagesAction};
    m_Save = fileMenu->addAction(tr("&Save project"));
    m_Save->setObjectName("saveProject");
    m_Save->setShortcut(QKeySequence::Save);
    m_Save->setEnabled(false);
    m_SaveAs = fileMenu->addAction(tr("Save &as…"));
    m_SaveAs->setObjectName("saveWorkspace");
    m_SaveAs->setShortcut(QKeySequence::SaveAs);
    m_SaveAs->setEnabled(false);
    m_SaveTracker = fileMenu->addAction(tr("Save &Tracker project…"));
    m_SaveTracker->setObjectName("saveTrackerProject");
    m_SaveTracker->setToolTip(tr("Save a copy that Tracker can open. Your MoTrack project stays as it is."));
    m_SaveTracker->setEnabled(false);
    m_ExportArchive = fileMenu->addAction(tr("Export portable &archive…"));
    m_ExportArchive->setObjectName("exportTrackerArchive");
    m_ExportArchive->setToolTip(tr("Copy this experiment and its media into one portable Tracker archive."));
    m_ExportArchive->setEnabled(false);
    m_Export = new QAction(tr("&Export measurements…"), this);
    m_Export->setObjectName("exportMeasurements");
    m_Export->setEnabled(false);
    fileMenu->addAction(m_Export);
    m_ExportPlot = fileMenu->addAction(tr("Export &plot data…"));
    m_ExportPlot->setObjectName("exportPlotData");
    auto* editMenu = menuBar()->addMenu(tr("&Edit"));
    m_Undo = editMenu->addAction(tr("&Undo"));
    m_Undo->setObjectName("undoEdit");
    m_Undo->setShortcut(QKeySequence::Undo);
    m_Redo = editMenu->addAction(tr("&Redo"));
    m_Redo->setObjectName("redoEdit");
    m_Redo->setShortcut(QKeySequence::Redo);
    auto* viewMenu = menuBar()->addMenu(tr("&View"));
    m_ShowAxes = viewMenu->addAction(tr("Show coordinate &axes"));
    m_ShowAxes->setObjectName("showCoordinateAxes");
    m_ShowAxes->setCheckable(true);
    auto* zoomIn = viewMenu->addAction(tr("Zoom &in"));
    zoomIn->setObjectName("zoomVideoIn");
    zoomIn->setShortcut(QKeySequence::ZoomIn);
    auto* zoomOut = viewMenu->addAction(tr("Zoom &out"));
    zoomOut->setObjectName("zoomVideoOut");
    zoomOut->setShortcut(QKeySequence::ZoomOut);
    auto* resetZoom = viewMenu->addAction(tr("&Fit video to view"));
    resetZoom->setObjectName("resetVideoZoom");
    auto* tracksMenu = menuBar()->addMenu(tr("&Tracks"));
    m_NewPointMass = tracksMenu->addAction(tr("New &point mass"));
    m_NewPointMass->setObjectName("newPointMass");
    m_NewPointMass->setEnabled(false);
    m_NewVector = tracksMenu->addAction(tr("New &vector"));
    m_NewVector->setObjectName("newVector");
    m_NewVector->setEnabled(false);
    m_RenamePointMass = tracksMenu->addAction(tr("&Rename track…"));
    m_RenamePointMass->setObjectName("renamePointMass");
    m_SetPointMass = tracksMenu->addAction(tr("Set &mass…"));
    m_SetPointMass->setObjectName("setPointMassValue");
    m_RemovePointMass = tracksMenu->addAction(tr("&Delete track"));
    m_RemovePointMass->setObjectName("removePointMass");
    m_RemoveMark = tracksMenu->addAction(tr("Delete mark on this &frame"));
    m_RemoveMark->setObjectName("removeMark");
    m_AutoTracker = tracksMenu->addAction(tr("&AutoTracker"));
    m_AutoTracker->setObjectName("autoTracker");
    m_AutoTracker->setCheckable(true);
    m_AutoTracker->setEnabled(false);
    auto* repeat = tracksMenu->addAction(tr("Repeat previous mark"));
    repeat->setObjectName("repeatMark");
    repeat->setShortcuts({QKeySequence("Shift+Return"), QKeySequence("Shift+Enter")});
    auto* toolsMenu = menuBar()->addMenu(tr("T&ools"));
    m_MeasureDistance = toolsMenu->addAction(tr("Measure &distance"));
    m_MeasureDistance->setObjectName("measureDistance");
    m_MeasureDistance->setCheckable(true);
    m_MeasureDistance->setEnabled(false);
    m_MeasureAngle = toolsMenu->addAction(tr("Measure &angle"));
    m_MeasureAngle->setObjectName("measureAngle");
    m_MeasureAngle->setCheckable(true);
    m_MeasureAngle->setEnabled(false);
    auto* tools = addToolBar(tr("Project"));
    tools->addAction(open);
    m_ClipSettings = tools->addAction(tr("Clip Settings"));
    m_ClipSettings->setObjectName("clipSettings");
    m_ClipSettings->setEnabled(false);
    m_Calibrate = tools->addAction(tr("Calibration Stick"));
    m_Calibrate->setObjectName("calibrationStick");
    m_Calibrate->setCheckable(true);
    m_Calibrate->setEnabled(false);
    tools->addAction(m_NewPointMass);
    tools->addAction(m_NewVector);
    tools->addAction(m_AutoTracker);
    m_EditAxes = tools->addAction(tr("Set Axes"));
    m_EditAxes->setObjectName("setCoordinateAxes");
    m_EditAxes->setCheckable(true);
    m_EditAxes->setEnabled(false);
    m_Tracks = new TrackSelection(this);
    auto* trackPicker = new QComboBox;
    trackPicker->setObjectName("trackPicker");
    trackPicker->setAccessibleName(tr("Selected track"));
    trackPicker->setPlaceholderText(tr("No track selected"));
    m_Tracks->attach(*trackPicker);
    tools->addWidget(trackPicker);

    // The dock never floats: a floating list would stay visible beside another tab's experiment and act on this one.
    auto* trackDock = new QDockWidget(tr("Tracks"), this);
    trackDock->setObjectName("trackDock");
    trackDock->setFeatures(QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable);
    auto* trackPane = new QWidget;
    auto* trackLayout = new QVBoxLayout(trackPane);
    auto* newTrack = new QToolButton;
    newTrack->setObjectName("newTrack");
    newTrack->setText(tr("New"));
    newTrack->setPopupMode(QToolButton::InstantPopup);
    auto* newTrackMenu = new QMenu(newTrack);
    newTrackMenu->addActions({m_NewPointMass, m_NewVector});
    newTrack->setMenu(newTrackMenu);
    trackLayout->addWidget(newTrack);
    m_TrackList = new TrackListView;
    m_TrackList->setObjectName("trackList");
    m_TrackList->setAccessibleName(trackDock->windowTitle());
    m_TrackList->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_TrackList->setContextMenuPolicy(Qt::CustomContextMenu);
    m_Tracks->attach(*m_TrackList);
    trackLayout->addWidget(m_TrackList);
    trackDock->setWidget(trackPane);
    addDockWidget(Qt::LeftDockWidgetArea, trackDock);
    trackDock->toggleViewAction()->setObjectName("showTracks");
    viewMenu->addAction(trackDock->toggleViewAction());
    connect(m_TrackList, &QWidget::customContextMenuRequested, this, &MainWindow::showTrackMenu);
    // Only with the keyboard focus in the list, so that these keys keep their meaning everywhere else.
    const auto addListKey = [this](const char* name, const QList<QKeySequence>& keys, void (MainWindow::*run)(std::optional<TrackKey>))
    {
        auto* action = new QAction(m_TrackList);
        action->setObjectName(name);
        action->setShortcuts(keys);
        action->setShortcutContext(Qt::WidgetShortcut);
        m_TrackList->addAction(action);
        connect(action, &QAction::triggered, this, [this, run] { (this->*run)(m_Tracks->current()); });
    };
    addListKey("renameListedTrack", {QKeySequence(Qt::Key_F2)}, &MainWindow::renameTrack);
    addListKey("removeListedTrack", QKeySequence::keyBindings(QKeySequence::Delete), &MainWindow::removeTrack);

    // The inspector shows the selected track below the list. It does not float either, for the same reason.
    m_Inspector = new InspectorPanel(
        [this](const TrackKey& key, const model::SetField& command) { return commitField(key, command); },
        [](model::FieldRefusal refusal, const model::CommandValue& value)
        {
            const auto* name = std::get_if<std::string>(&value);
            return refusal == model::FieldRefusal::InvalidName && name != nullptr
                       ? trackNameRefusalText(*name)
                       : refusalText(model::CommandError{.code = model::CommandErrorCode::InvalidValue, .refusal = refusal});
        });
    m_InspectorDock = new QDockWidget(tr("Inspector"), this);
    m_InspectorDock->setObjectName("inspectorDock");
    m_InspectorDock->setFeatures(QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable);
    auto* inspectorScroll = new QScrollArea;
    inspectorScroll->setWidgetResizable(true);
    inspectorScroll->setWidget(m_Inspector);
    m_InspectorDock->setWidget(inspectorScroll);
    addDockWidget(Qt::LeftDockWidgetArea, m_InspectorDock);
    splitDockWidget(trackDock, m_InspectorDock, Qt::Vertical);
    m_InspectorDock->toggleViewAction()->setObjectName("showInspector");
    // Text typed in the inspector is committed before a command that reads the document. A shortcut, a toolbar button
    // and a click elsewhere commit it from the editor; macOS's menu bar chooses an item without an event that the editor
    // sees, so opening a menu commits it too, and these actions commit it first in any case: their slots run in the
    // order of connection, and their own handlers are connected below.
    for (const auto& action : menuBar()->actions())
    {
        if (auto* menu = action->menu())
        {
            connect(menu, &QMenu::aboutToShow, m_Inspector, &InspectorPanel::commitHeld);
        }
    }
    for (auto* action : {m_Save, m_SaveAs, m_SaveTracker, m_ExportArchive, m_Export, m_ExportPlot})
    {
        connect(action, &QAction::triggered, m_Inspector, &InspectorPanel::commitHeld);
    }
    viewMenu->addAction(m_InspectorDock->toggleViewAction());
    connect(m_Inspector,
            &InspectorPanel::problemChanged,
            this,
            [this](const QString& problem)
            {
                if (!problem.isEmpty())
                {
                    statusBar()->showMessage(problem);
                }
            });
    connect(m_Inspector,
            &InspectorPanel::selectRequested,
            this,
            [this](const TrackKey& key)
            {
                if (!m_Tracks->select(key))
                {
                    refreshEditViews();
                    statusBar()->showMessage(staleText());
                }
            });

    auto* workspace = new QSplitter;
    auto* videoPane = new QWidget;
    auto* layout = new QVBoxLayout(videoPane);
    m_Video = new VideoCanvas;
    connect(zoomIn, &QAction::triggered, m_Video, &VideoCanvas::zoomIn);
    connect(zoomOut, &QAction::triggered, m_Video, &VideoCanvas::zoomOut);
    connect(resetZoom, &QAction::triggered, m_Video, &VideoCanvas::resetZoom);
    m_Video->setObjectName("videoCanvas");
    m_Video->setMinimumSize(240, 160);
    m_Video->setToolTip(tr("Shift-click to mark a point mass. For a vector, Shift-click its tail, then its tip."));
    auto* cancelVector = new QAction(this);
    cancelVector->setShortcut(QKeySequence(Qt::Key_Escape));
    addAction(cancelVector);
    connect(cancelVector, &QAction::triggered, this, &MainWindow::cancelVectorMark);
    m_Video->pick = [this](QPointF position, bool shift)
    {
        if (m_MeasureDistance->isChecked() || m_MeasureAngle->isChecked())
        {
            pickMeasurementPoint(position);
            return true;
        }
        if (m_EditAxes->isChecked())
        {
            pickAxesPoint(position);
            return true;
        }
        if (m_Calibrate->isChecked())
        {
            pickCalibrationPoint(position);
            return true;
        }
        if (shift)
        {
            markAt(position);
            return true;
        }
        return false;
    };
    m_Video->display({}, {}, tr("Open a video or a Tracker project."));
    layout->addWidget(m_Video, 1);

    auto* controls = new QHBoxLayout;
    m_Previous = new QToolButton;
    m_Previous->setObjectName("previousFrame");
    m_Previous->setIcon(style()->standardIcon(QStyle::SP_MediaSkipBackward));
    m_Previous->setAccessibleName(tr("Previous frame"));
    m_Previous->setToolTip(m_Previous->accessibleName());
    m_Next = new QToolButton;
    m_Next->setObjectName("nextFrame");
    m_Next->setIcon(style()->standardIcon(QStyle::SP_MediaSkipForward));
    m_Next->setAccessibleName(tr("Next frame"));
    m_Next->setToolTip(m_Next->accessibleName());
    m_Play = new QToolButton;
    m_Play->setObjectName("playClip");
    m_PlayTimer.setSingleShot(true);
    m_AutoTrackTimer.setSingleShot(true);
    setPlaying(false);
    m_StepSlider = new QSlider(Qt::Horizontal);
    m_StepSlider->setObjectName("stepSlider");
    m_StepSlider->setTracking(false);
    m_StepSlider->setRange(0, 0);
    m_StepSlider->setAccessibleName(tr("Clip position"));
    m_FrameLabel = new QLabel;
    m_FrameLabel->setObjectName("frameLabel");
    controls->addWidget(m_Previous);
    controls->addWidget(m_Play);
    controls->addWidget(m_Next);
    controls->addWidget(m_StepSlider, 1);
    controls->addWidget(m_FrameLabel);
    layout->addLayout(controls);
    workspace->addWidget(videoPane);

    m_Marks = new QTableWidget(0, 6);
    m_Marks->setObjectName("marksTable");
    m_Marks->setHorizontalHeaderLabels({tr("Track"), tr("Frame"), tr("Image x (px)"), tr("Image y (px)"), tr("World x"), tr("World y")});
    m_Marks->setEditTriggers(QAbstractItemView::NoEditTriggers);
    auto* analysis = new QSplitter(Qt::Vertical);
    auto* plotPane = new QWidget;
    auto* plotLayout = new QVBoxLayout(plotPane);
    m_PlotQuantity = new QComboBox;
    m_PlotQuantity->setObjectName("plotQuantity");
    m_PlotQuantity->setAccessibleName(tr("Plot quantity"));
    m_PlotQuantity->addItem(tr("x position"), static_cast<int>(PlotQuantity::PositionX));
    m_PlotQuantity->addItem(tr("y position"), static_cast<int>(PlotQuantity::PositionY));
    m_PlotQuantity->addItem(tr("x velocity"), static_cast<int>(PlotQuantity::VelocityX));
    m_PlotQuantity->addItem(tr("y velocity"), static_cast<int>(PlotQuantity::VelocityY));
    m_PlotQuantity->addItem(tr("speed"), static_cast<int>(PlotQuantity::Speed));
    m_PlotQuantity->addItem(tr("x acceleration"), static_cast<int>(PlotQuantity::AccelerationX));
    m_PlotQuantity->addItem(tr("y acceleration"), static_cast<int>(PlotQuantity::AccelerationY));
    m_PlotQuantity->addItem(tr("x momentum"), static_cast<int>(PlotQuantity::MomentumX));
    m_PlotQuantity->addItem(tr("y momentum"), static_cast<int>(PlotQuantity::MomentumY));
    m_PlotQuantity->addItem(tr("kinetic energy"), static_cast<int>(PlotQuantity::KineticEnergy));
    m_FitLine = new QCheckBox(tr("Linear fit"));
    m_FitLine->setObjectName("linearFit");
    m_FitSummary = new QLabel;
    m_FitSummary->setObjectName("linearFitSummary");
    m_FitSummary->setWordWrap(true);
    m_FitSummary->hide();
    m_Plot = new PositionPlot;
    m_Plot->seekFrame = [this](int frame)
    {
        // The plotted frames are those of the track the plot was made for.
        if (!m_PlottedTrack || trackOf(*m_PlottedTrack) == nullptr)
        {
            statusBar()->showMessage(staleText());
            return;
        }
        const auto clip = model::clipTimeline(viewDocument().project);
        m_StepSlider->setValue((frame - clip.firstFrame) / clip.stepSize);
    };
    auto* plotControls = new QHBoxLayout;
    plotControls->addWidget(m_PlotQuantity, 1);
    plotControls->addWidget(m_FitLine);
    plotLayout->addLayout(plotControls);
    plotLayout->addWidget(m_FitSummary);
    plotLayout->addWidget(m_Plot, 1);
    analysis->addWidget(plotPane);
    analysis->addWidget(m_Marks);
    workspace->addWidget(analysis);
    workspace->setStretchFactor(0, 2);
    workspace->setStretchFactor(1, 1);
    setCentralWidget(workspace);
    m_SourceNotice = new QLabel;
    m_SourceNotice->setObjectName("sourceNotice");
    m_SourceNotice->setTextFormat(Qt::PlainText);
    m_SourceNotice->hide();
    statusBar()->addPermanentWidget(m_SourceNotice);
    m_MovieNotice = new QLabel;
    m_MovieNotice->setObjectName("movieCutNotice");
    m_MovieNotice->setTextFormat(Qt::PlainText);
    m_MovieNotice->hide();
    statusBar()->addPermanentWidget(m_MovieNotice);
    m_ShowLostData = new QToolButton;
    m_ShowLostData->setObjectName("showLostData");
    m_ShowLostData->setText(tr("Show lost data…"));
    m_ShowLostData->setAutoRaise(true);
    m_ShowLostData->hide();
    connect(m_ShowLostData, &QToolButton::clicked, this, &MainWindow::showLostData);
    statusBar()->addPermanentWidget(m_ShowLostData);
    statusBar()->showMessage(tr("Ready"));

    displayStep(0);
    refreshEditViews();
    connect(m_StepSlider, &QSlider::valueChanged, this, &MainWindow::displayStep);
    connect(m_Previous, &QToolButton::clicked, m_StepSlider, [this] { m_StepSlider->triggerAction(QSlider::SliderSingleStepSub); });
    connect(m_Next, &QToolButton::clicked, m_StepSlider, [this] { m_StepSlider->triggerAction(QSlider::SliderSingleStepAdd); });
    connect(&m_PlayTimer, &QTimer::timeout, m_Next, &QToolButton::click);
    connect(&m_AutoTrackTimer, &QTimer::timeout, m_Next, &QToolButton::click);
    connect(m_Play,
            &QToolButton::clicked,
            this,
            [this]
            {
                stopAutoTracking();
                cancelMeasurement();
                m_EditAxes->setChecked(false);
                setPlaying(!m_Playing);
                if (m_Playing && m_StepSlider->value() == m_StepSlider->maximum())
                {
                    m_StepSlider->setValue(0);
                }
                else if (m_Playing && !m_DisplayedFrame)
                {
                    displayStep(m_StepSlider->value());
                }
                else
                {
                    schedulePlayback();
                }
            });
    connect(open,
            &QAction::triggered,
            this,
            [this]
            {
                const auto path =
                    QFileDialog::getOpenFileName(this, tr("Open project"), {}, tr("MoTrack and Tracker projects (*.motrack *.trk *.trz)"));
                if (!path.isEmpty())
                {
                    openProject(path);
                }
            });
    connect(openMovieAction,
            &QAction::triggered,
            this,
            [this]
            {
                const auto path = QFileDialog::getOpenFileName(this, tr("Open video"));
                if (!path.isEmpty())
                {
                    openMovie(path);
                }
            });
    connect(openImagesAction,
            &QAction::triggered,
            this,
            [this]
            {
                QStringList patterns;
                const auto formats = QImageReader::supportedImageFormats();
                for (const auto& format : formats)
                {
                    patterns.append("*." + QString::fromLatin1(format));
                }
                auto paths = QFileDialog::getOpenFileNames(this, tr("Open image sequence"), {}, tr("Images (%1)").arg(patterns.join(' ')));
                if (paths.isEmpty())
                {
                    return;
                }
                const auto rate = askNumber(this, tr("Image sequence timing"), tr("Frames per second (0 if unknown)"), 0.0, 0.0, 1000.0);
                if (rate)
                {
                    QCollator collator;
                    collator.setNumericMode(true);
                    std::ranges::sort(paths,
                                      [&collator](const auto& left, const auto& right)
                                      {
                                          const auto order = collator.compare(left, right);
                                          return order < 0 || (order == 0 && left < right);
                                      });
                    openImageSequence(paths, *rate);
                }
            });
    connect(m_SaveAs, &QAction::triggered, this, &MainWindow::chooseWorkspacePath);
    connect(m_SaveTracker, &QAction::triggered, this, &MainWindow::chooseTrackerPath);
    connect(m_ExportArchive, &QAction::triggered, this, &MainWindow::chooseArchivePath);
    connect(m_Save, &QAction::triggered, this, &MainWindow::saveCurrentWorkspace);
    connect(m_Export,
            &QAction::triggered,
            this,
            [this]
            {
                const auto document = documentKey();
                const auto path = QFileDialog::getSaveFileName(this, tr("Export measurements"), {}, tr("CSV files (*.csv)"));
                if (path.isEmpty())
                {
                    return;
                }
                if (documentKey() != document)
                {
                    statusBar()->showMessage(staleText());
                    return;
                }
                saveMeasurements(path.endsWith(".csv", Qt::CaseInsensitive) ? path : path + ".csv");
            });
    connect(m_ExportPlot,
            &QAction::triggered,
            this,
            [this]
            {
                const auto plotted = m_PlottedTrack;
                const auto csv = m_Plot->csv();
                const auto path = QFileDialog::getSaveFileName(this, tr("Export plot data"), {}, tr("CSV files (*.csv)"));
                if (path.isEmpty())
                {
                    return;
                }
                if (!plotted || trackOf(*plotted) == nullptr)
                {
                    statusBar()->showMessage(staleText());
                    return;
                }
                saveCsv(path.endsWith(".csv", Qt::CaseInsensitive) ? path : path + ".csv", csv);
            });
    connect(m_NewPointMass,
            &QAction::triggered,
            this,
            [this]
            {
                stopAutoTracking();
                const auto name = freeTrackName(
                    liveProject(), model::Family::PointMass, [](std::ptrdiff_t number) { return tr("Point Mass %1").arg(number); });
                createTrack(model::Family::PointMass, name, tr("Shift-click the image to mark the selected point mass."));
            });
    connect(m_NewVector,
            &QAction::triggered,
            this,
            [this]
            {
                stopAutoTracking();
                setPlaying(false);
                cancelMeasurement();
                m_Calibrate->setChecked(false);
                m_EditAxes->setChecked(false);
                const auto name =
                    freeTrackName(liveProject(), model::Family::Vector, [](std::ptrdiff_t number) { return tr("Vector %1").arg(number); });
                createTrack(model::Family::Vector, name, tr("Shift-click the vector tail, then its tip. Escape cancels."));
            });
    connect(m_RenamePointMass, &QAction::triggered, this, [this] { renameTrack(m_Tracks->current()); });
    connect(m_SetPointMass, &QAction::triggered, this, [this] { setTrackMass(m_Tracks->current()); });
    connect(m_RemovePointMass, &QAction::triggered, this, [this] { removeTrack(m_Tracks->current()); });
    connect(m_RemoveMark, &QAction::triggered, this, &MainWindow::removeCurrentMark);
    connect(m_Undo, &QAction::triggered, this, [this] { undoOrRedo(false); });
    connect(m_Redo, &QAction::triggered, this, [this] { undoOrRedo(true); });
    connect(m_ClipSettings, &QAction::triggered, this, &MainWindow::editClipSettings);
    connect(repeat, &QAction::triggered, this, &MainWindow::repeatPreviousMark);
    connect(m_AutoTracker,
            &QAction::toggled,
            this,
            [this](bool active)
            {
                if (active)
                {
                    startAutoTracking();
                }
                else
                {
                    stopAutoTracking();
                }
            });
    connect(m_Calibrate,
            &QAction::toggled,
            this,
            [this](bool active)
            {
                cancelVectorMark();
                clearCalibrationPoint();
                if (active)
                {
                    stopAutoTracking();
                    setPlaying(false);
                    cancelMeasurement();
                    m_EditAxes->setChecked(false);
                    statusBar()->showMessage(tr("Click the first calibration endpoint."));
                }
                else
                {
                    statusBar()->clearMessage();
                }
            });
    connect(m_ShowAxes, &QAction::toggled, this, &MainWindow::refreshAxesOverlay);
    connect(m_EditAxes,
            &QAction::toggled,
            this,
            [this](bool active)
            {
                m_AxesOrigin.reset();
                m_Video->setCalibrationPoint(std::nullopt);
                if (active)
                {
                    stopAutoTracking();
                    setPlaying(false);
                    cancelMeasurement();
                    m_Calibrate->setChecked(false);
                    m_ShowAxes->setChecked(true);
                    statusBar()->showMessage(tr("Click the coordinate origin."));
                }
                else
                {
                    statusBar()->clearMessage();
                }
            });
    connect(m_MeasureDistance,
            &QAction::toggled,
            this,
            [this](bool active)
            {
                if (active)
                {
                    beginMeasurement(false);
                }
                else
                {
                    cancelMeasurement();
                    statusBar()->clearMessage();
                }
            });
    connect(m_MeasureAngle,
            &QAction::toggled,
            this,
            [this](bool active)
            {
                if (active)
                {
                    beginMeasurement(true);
                }
                else
                {
                    cancelMeasurement();
                    statusBar()->clearMessage();
                }
            });
    connect(m_Tracks,
            &TrackSelection::currentChanged,
            this,
            [this]
            {
                cancelVectorMark();
                stopAutoTracking();
                updatePointMassActions();
                updateInspector();
                refreshPlot();
            });
    connect(m_PlotQuantity, &QComboBox::currentIndexChanged, this, &MainWindow::refreshPlot);
    connect(m_FitLine,
            &QCheckBox::toggled,
            this,
            [this](bool visible)
            {
                m_Plot->setFitVisible(visible);
                m_FitSummary->setVisible(visible);
                if (visible)
                {
                    m_FitSummary->setText(m_Plot->fitSummary());
                }
            });
}

MainWindow::~MainWindow()
{
    if (m_SaveCancelled)
        *m_SaveCancelled = true;
    cancelProjectOpen();
    cancelMovieOpen();
    ++m_RequestGeneration;
    m_Services->clearFrames(m_FrameDocument);
    if (m_Workspace)
        m_Workspace->detachView(m_WorkspaceDocument);
}

WorkspaceServices& MainWindow::executionServices()
{
    return *m_Services;
}

bool MainWindow::loadProject(const QString& path)
{
    if (m_Workspace)
        return false;
    cancelProjectOpen();
    try
    {
        return applyProject(path, prepareProject(path, nullptr), nullptr);
    }
    catch (const MissingDataError& error)
    {
        refuseLostData(error.missing());
        return false;
    }
    catch (const ProjectError& error)
    {
        statusBar()->showMessage(tr("Could not open this project: %1").arg(QString::fromUtf8(error.what())));
        return false;
    }
}

MainWindow::PreparedProject MainWindow::prepareProject(const QString& path, const std::atomic_bool* cancelled)
{
    PreparedProject prepared;
    prepared.mediaProjectPath = physicalSourcePath(path);
    if (path.endsWith(".motrack", Qt::CaseInsensitive))
    {
        prepared.opened = readSourceTarget(path, prepared.mediaProjectPath, cancelled);
        prepared.document = readWorkspaceDocument(path, cancelled);
        prepared.archive = prepared.document.archivePayload;
        if (prepared.document.archiveMember)
        {
            prepared.member = QString::fromStdString(*prepared.document.archiveMember);
        }
        if (!prepared.archive && !prepared.document.archiveReference.empty())
        {
            const auto source = resolveLocalMediaPath(path, prepared.document.archiveReference);
            prepared.archive = std::make_shared<TrackerArchive>(TrackerArchive::open(source, cancelled));
        }
    }
    else if (path.endsWith(".trz", Qt::CaseInsensitive))
    {
        prepared.archive = std::make_shared<TrackerArchive>(TrackerArchive::open(path, cancelled));
        const auto& archive = *prepared.archive;
        prepared.opened = sourceTarget(path, prepared.mediaProjectPath, archive.sourceContents());
        const auto& projects = archive.projects();
        prepared.chooseArchiveTab = projects.size() > 1;
        if (!prepared.chooseArchiveTab)
        {
            prepared.member = projects.front();
            prepared.document = importTrackerDocument(archive.projectPath(prepared.member));
        }
    }
    else
    {
        prepared.opened = readSourceTarget(path, prepared.mediaProjectPath, cancelled);
        prepared.document = importTrackerDocument(path);
    }
    if (!prepared.archive)
        retainWorkspaceMediaLocations(prepared.document, prepared.mediaProjectPath);
    return prepared;
}

void MainWindow::cancelProjectOpen()
{
    if (m_ProjectOpenCancelled)
    {
        *m_ProjectOpenCancelled = true;
        m_ProjectOpenCancelled.reset();
        m_ProjectOpenWatcher.reset();
    }
}

void MainWindow::openProject(const QString& path)
{
    if (m_Workspace)
        return;
    cancelProjectOpen();
    cancelMovieOpen();
    statusBar()->showMessage(tr("Reading project…"));
    m_ProjectOpenCancelled = std::make_shared<std::atomic_bool>(false);
    using Result = std::shared_ptr<PreparedProject>;
    m_ProjectOpenWatcher = std::make_unique<QFutureWatcher<Result>>();
    auto* watcher = m_ProjectOpenWatcher.get();
    const auto cancelled = m_ProjectOpenCancelled;
    connect(watcher,
            &QFutureWatcher<Result>::finished,
            this,
            [this, path, watcher, cancelled]
            {
                completeAfterSave(
                    [this, path, cancelled, result = watcher->result()]
                    {
                        if (*cancelled)
                        {
                            return;
                        }
                        try
                        {
                            if (!result)
                            {
                                throw ProjectError("Could not prepare project.");
                            }
                            if (!result->missing.empty())
                            {
                                refuseLostData(result->missing);
                                return;
                            }
                            if (!result->failure.isEmpty())
                            {
                                throw ProjectError(result->failure.toStdString());
                            }
                            applyProject(path, std::move(*result), cancelled.get());
                        }
                        catch (const ProjectError& error)
                        {
                            if (!*cancelled)
                            {
                                statusBar()->showMessage(tr("Could not open this project: %1").arg(QString::fromUtf8(error.what())));
                            }
                        }
                    });
            });
    watcher->setFuture(QtConcurrent::run(&m_Services->analysisPool(),
                                         [path, cancelled]() -> Result
                                         {
                                             try
                                             {
                                                 return std::make_shared<PreparedProject>(prepareProject(path, cancelled.get()));
                                             }
                                             catch (const MissingDataError& error)
                                             {
                                                 auto failed = std::make_shared<PreparedProject>();
                                                 failed->failure = QString::fromUtf8(error.what());
                                                 failed->missing = error.missing();
                                                 return failed;
                                             }
                                             catch (const ProjectError& error)
                                             {
                                                 auto failed = std::make_shared<PreparedProject>();
                                                 failed->failure = QString::fromUtf8(error.what());
                                                 return failed;
                                             }
                                         }));
}

bool MainWindow::trackerExportRefused() const
{
    // Damage (DamagedProjectExportError), or an undamaged member of a damaged archive, which shares its group's refusal.
    return !LostDataText::notice(viewDocument()).isEmpty();
}

void MainWindow::showLostData()
{
    if (!trackerExportRefused())
        return;
    auto* box = findChild<QMessageBox*>("lostDataSummary");
    if (box == nullptr)
    {
        // Not modal: the experiment stays usable while the summary is read.
        box = new QMessageBox(QMessageBox::Warning, tr("Lost data"), {}, QMessageBox::Ok, this);
        box->setTextFormat(Qt::PlainText);
        box->setObjectName("lostDataSummary");
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->setWindowModality(Qt::NonModal);
    }
    // An open summary may be about a project that this window showed before.
    box->setText(LostDataText::notice(viewDocument()));
    box->setInformativeText(LostDataText::summary(viewDocument(), viewNativeSavePath().isEmpty()).join("\n\n"));
    box->show();
    box->raise();
    box->activateWindow();
}

void MainWindow::refuseLostData(const std::vector<MissingData>& missing)
{
    statusBar()->showMessage(tr("Could not open this project: %1").arg(LostDataText::refusedOpen()));
    const auto lines = LostDataText::limited(LostDataText::lines(missing));
    // Window-modal without a nested event loop, like the other reports of a failed open.
    auto* box = new QMessageBox(QMessageBox::Warning, tr("Open project"), LostDataText::refusedOpen(), QMessageBox::Ok, this);
    box->setTextFormat(Qt::PlainText);
    box->setObjectName("lostDataRefusal");
    box->setInformativeText(lines.join('\n'));
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

void MainWindow::completeAfterSave(std::function<void()> completion)
{
    if (m_Saving)
    {
        m_AfterSave.push_back(std::move(completion));
    }
    else
    {
        completion();
    }
}

bool MainWindow::applyProject(const QString& path, PreparedProject prepared, const std::atomic_bool* cancelled)
{
    auto& document = prepared.document;
    if (prepared.chooseArchiveTab && prepared.archive)
    {
        const auto& archive = *prepared.archive;
        prepared.member = QInputDialog::getItem(this, tr("Open Tracker archive"), tr("Choose a Tracker tab"), archive.projects(), 0, false);
        if (prepared.member.isEmpty())
        {
            if (!cancelled || !*cancelled)
            {
                statusBar()->clearMessage();
            }
            return false;
        }
        document = importTrackerDocument(archive.projectPath(prepared.member));
    }
    if (cancelled)
    {
        if (*cancelled)
        {
            return false;
        }
        bool ownerAlive = true;
        QObject lifetime;
        connect(this, &QObject::destroyed, &lifetime, [&ownerAlive] { ownerAlive = false; });
        const auto discard = confirmDiscard();
        if (!ownerAlive)
            return false;
        if (!discard)
        {
            statusBar()->clearMessage();
            return false;
        }
        if (*cancelled)
        {
            return false;
        }
    }

    cancelMovieOpen();
    releaseArchive();
    m_MediaProjectPath = prepared.mediaProjectPath;
    document.archivePayload = std::move(prepared.archive);
    document.archiveMember = prepared.member.isEmpty() ? std::nullopt : std::optional(prepared.member.toStdString());
    if (document.archivePayload)
    {
        document.archiveReference.clear();
        // Native media paths were already resolved relative to the archive root when imported.
        document.archivePayload->resolveMedia(document.project,
                                              path.endsWith(".motrack", Qt::CaseInsensitive) ? QString{} : prepared.member);
        m_MediaProjectPath = QDir(document.archivePayload->root()).absoluteFilePath("archive.trk");
    }
    document.alignMovieToClip = document.alignMovieToClip || !path.endsWith(".motrack", Qt::CaseInsensitive);
    m_Session.replace(std::move(document), path, DocumentSourceKind::Project, std::move(prepared.opened));
    m_Sequence = m_Session.document.movie ? std::nullopt
                                          : ImageSequence::open(m_MediaProjectPath,
                                                                model::clipTimeline(m_Session.document.project),
                                                                m_Session.document.project.media().references,
                                                                m_Session.document.mediaLocations);
    m_MoviePath.clear();
    m_MoviePresentationTimes.clear();
    const auto clip = model::clipTimeline(m_Session.document.project);
    const auto& mediaReferences = m_Session.document.project.media().references;
    const auto steps = clip.stepCount.value_or(0);
    if (!m_Sequence && mediaReferences.size() == 1 && steps > 0)
    {
        const auto movie = workspaceMediaPath(m_Session.document, m_MediaProjectPath, mediaReferences.front());
        if (QFileInfo(movie).isFile())
        {
            m_MoviePath = movie;
            const auto last = static_cast<std::int64_t>(clip.firstFrame) + static_cast<std::int64_t>(steps - 1) * clip.stepSize;
            if (!clip.sourceFrameCount && last < std::numeric_limits<int>::max())
            {
                // A provisional bound until the movie is indexed: an update outside history, not an edit.
                m_Session.updateProject(model::adoptMediaExtent(m_Session.document.project, static_cast<int>(last + 1)));
            }
        }
    }
    m_Session.document.movie = !m_MoviePath.isEmpty();
    activateProject(path);
    statusBar()->showMessage(
        tr("Opened %1 marks. Unsupported tracks: %2.").arg(m_Marks->rowCount()).arg(viewDocument().project.unknownTrackClasses().size()));
    if (!m_MoviePath.isEmpty())
    {
        scheduleMovieIndex(m_MoviePath, false);
    }
    return true;
}

void MainWindow::releaseArchive()
{
    if (m_Session.document.archivePayload)
    {
        ++m_RequestGeneration;
        // Worker requests/decoders retain the payload until their handles close, without blocking other views.
        m_Services->clearFrames(m_FrameDocument);
        m_Session.document.archivePayload.reset();
        m_Session.document.archiveMember.reset();
    }
}

void MainWindow::cancelMovieOpen()
{
    if (m_MovieOpenCancelled)
    {
        *m_MovieOpenCancelled = true;
        m_MovieOpenCancelled.reset();
        m_MovieOpenWatcher.reset();
    }
}

bool MainWindow::openImageSequence(const QStringList& paths, double frameRate)
{
    if (m_Workspace)
        return false;
    const auto duration = frameRate > 0.0 ? 1000.0 / frameRate : 0.0;
    if (paths.isEmpty() || !std::in_range<int>(paths.size()) || !std::isfinite(frameRate) || frameRate < 0.0 || !std::isfinite(duration))
    {
        statusBar()->showMessage(tr("Could not open this image sequence."));
        return false;
    }
    LegacyProject project;
    const auto count = static_cast<int>(paths.size());
    project.clip.stepCount = count;
    project.clip.sourceFrameCount = count;
    if (duration > 0.0)
    {
        project.clip.frameDurationMs = duration;
    }
    const auto path = physicalSourcePath(paths.front());
    const QDir mediaDirectory(localProjectDirectory(path));
    for (const auto& imagePath : paths)
    {
        const auto physical = QFileInfo(imagePath).canonicalFilePath();
        project.clip.mediaReferences.push_back(
            mediaDirectory.relativeFilePath(physical.isEmpty() ? QFileInfo(imagePath).absoluteFilePath() : physical).toStdString());
    }
    auto sequence = ImageSequence::open(path, project.clip);
    const auto first = sequence ? sequence->readStep(0) : std::nullopt;
    if (!first || first->image.isNull())
    {
        statusBar()->showMessage(tr("Could not open this image sequence."));
        return false;
    }
    cancelProjectOpen();
    cancelMovieOpen();
    if (!confirmDiscard())
    {
        return false;
    }
    releaseArchive();
    m_MediaProjectPath = path;
    m_Session.replace(workspaceDocument(project), path, DocumentSourceKind::Media);
    retainWorkspaceMediaLocations(m_Session.document, path);
    m_Sequence = std::move(sequence);
    m_MoviePath.clear();
    m_MoviePresentationTimes.clear();
    activateProject(path);
    statusBar()->showMessage(tr("Opened %1 images.").arg(count));
    return true;
}

void MainWindow::openMovie(const QString& path)
{
    if (m_Workspace)
        return;
    cancelProjectOpen();
    statusBar()->showMessage(tr("Reading video frames…"));
    scheduleMovieIndex(physicalSourcePath(path), true);
}

void MainWindow::showMovieCut(const std::optional<MovieCut>& cut)
{
    if (!cut)
    {
        m_MovieNotice->clear();
        m_MovieNotice->setToolTip({});
        m_MovieNotice->hide();
        return;
    }
    const auto text = tr("This video seems to be cut short: MoTrack shows its %n complete frame(s).", nullptr, cut->framesKept);
    QString why;
    switch (cut->reason)
    {
    case MovieCutReason::FileEndsEarly:
        why = tr("The file ends inside its last frame or before the end that its format promises. A copy or download may have "
                 "been interrupted, or the recording stopped early.");
        break;
    case MovieCutReason::LastFrameDamaged:
        why = tr("Its last frame could not be decoded completely. The file may end early, or that frame is damaged.");
        break;
    case MovieCutReason::FrameMissing:
        why = tr("A frame before its last one is missing. The file may end early, or that frame was lost.");
        break;
    }
    if (cut->framesDropped > 0)
    {
        why += '\n' + tr("%n frame(s) at the end were left out.", nullptr, cut->framesDropped);
    }
    m_MovieNotice->setText(text);
    m_MovieNotice->setToolTip(why);
    m_MovieNotice->setAccessibleName(text);
    m_MovieNotice->setAccessibleDescription(why);
    m_MovieNotice->show();
}

void MainWindow::scheduleMovieIndex(const QString& path, bool standalone)
{
    cancelMovieOpen();
    if (m_Workspace)
    {
        m_IndexJob = m_Workspace->session().beginMovieIndex(m_WorkspaceDocument);
        m_MovieOpenCancelled = m_IndexJob->cancelled;
    }
    else
        m_MovieOpenCancelled = std::make_shared<std::atomic_bool>(false);
    m_MovieOpenWatcher = std::make_unique<QFutureWatcher<MovieIndex>>();
    auto* watcher = m_MovieOpenWatcher.get();
    connect(
        watcher,
        &QFutureWatcher<MovieIndex>::finished,
        this,
        [this, path, standalone, watcher, cancelled = m_MovieOpenCancelled]
        {
            completeAfterSave(
                [this, path, standalone, cancelled, index = watcher->result()]() mutable
                {
                    if (*cancelled)
                    {
                        return;
                    }
                    const auto cut = index.cut;
                    if (!standalone)
                    {
                        if (!m_Workspace)
                            m_MoviePresentationTimes = std::move(index.presentationTimes);
                        if (m_Workspace && m_IndexJob)
                        {
                            const auto timeline = retainMovieTimeline(
                                path, viewDocument().useDisplayOrientation ? VideoOrientation::Display : VideoOrientation::Encoded, index);
                            if (m_Workspace->session().applyMovieIndex(
                                    *m_IndexJob, std::move(index.frameTimes), index.frameCount, timeline, index.timeBase))
                                m_MovieTimeline = timeline;
                            (void)m_Workspace->session().finishJob(*m_IndexJob);
                            m_IndexJob.reset();
                        }
                        else if (!index.frameTimes.empty())
                        {
                            m_Session.document.movieFrameTimes = std::move(index.frameTimes);
                            m_Session.document.movieTimeBase = index.timeBase;
                            // Extend the provisional bound only if the movie contains the saved
                            // clip. Retain known bounds for earlier ranges and their undo history.
                            if (const auto extent = indexedMediaExtent(m_Session.document.project, index.frameCount))
                                m_Session.updateProject(model::adoptMediaExtent(m_Session.document.project, extent));
                        }
                        m_ExportArchive->setEnabled(isLinkedMediaDocument(viewDocument()) && !trackerExportRefused());
                        refreshPlot();
                        showMovieCut(index.frameCount > 0 ? cut : std::nullopt);
                        return;
                    }
                    if (index.frameCount == 0)
                    {
                        statusBar()->showMessage(tr("Could not open this video."));
                        return;
                    }
                    bool ownerAlive = true;
                    QObject lifetime;
                    connect(this, &QObject::destroyed, &lifetime, [&ownerAlive] { ownerAlive = false; });
                    const auto discard = confirmDiscard();
                    if (!ownerAlive)
                        return;
                    if (!discard || *cancelled)
                    {
                        statusBar()->clearMessage();
                        return;
                    }
                    releaseArchive();
                    m_MediaProjectPath = path;
                    LegacyProject project;
                    project.clip.stepCount = index.frameCount;
                    project.clip.sourceFrameCount = index.frameCount;
                    project.clip.mediaReferences.push_back(
                        QDir(localProjectDirectory(path)).relativeFilePath(QFileInfo(path).canonicalFilePath()).toStdString());
                    m_Session.replace(workspaceDocument(project), path, DocumentSourceKind::Media);
                    retainWorkspaceMediaLocations(m_Session.document, path);
                    m_Sequence.reset();
                    m_MoviePath = path;
                    m_Session.document.movie = true;
                    m_Session.document.useDisplayOrientation = true;
                    m_Session.document.alignMovieToClip = false;
                    m_MoviePresentationTimes = std::move(index.presentationTimes);
                    m_Session.document.movieFrameTimes = std::move(index.frameTimes);
                    m_Session.document.movieTimeBase = index.timeBase;
                    activateProject(path);
                    showMovieCut(cut);
                    statusBar()->showMessage(tr("Opened video with %1 frames.").arg(index.frameCount));
                });
        });
    const auto orientation = standalone || viewDocument().useDisplayOrientation ? VideoOrientation::Display : VideoOrientation::Encoded;
    watcher->setFuture(QtConcurrent::run(
        &m_Services->analysisPool(),
        [path, orientation, cancelled = m_MovieOpenCancelled, archive = standalone ? nullptr : viewDocument().archivePayload]
        {
            // Keep extracted media available until the indexer closes its input.
            static_cast<void>(archive);
            return buildMovieIndex(path, orientation, *cancelled);
        }));
}

void MainWindow::activateProject(const QString& path)
{
    // A view of a workspace document adopts its movie's index, cut included; any other window shows the note when its
    // own index is done.
    showMovieCut(m_MovieTimeline && m_MovieTimeline->frameCount > 0 ? m_MovieTimeline->cut : std::nullopt);
    stopAutoTracking();
    cancelMeasurement();
    setPlaying(false);
    m_Video->resetZoom();
    ++m_RequestGeneration;
    m_Services->clearFrames(m_FrameDocument);
    m_MediaGeneration = QUuid::createUuid();
    m_DisplayedFrame.reset();
    m_Calibrate->setChecked(false);
    m_Calibrate->setEnabled(false);
    m_EditAxes->setChecked(false);
    m_EditAxes->setEnabled(false);
    m_MeasureDistance->setEnabled(false);
    m_MeasureAngle->setEnabled(false);
    refreshAxesOverlay();
    m_NewPointMass->setEnabled(true);
    m_NewVector->setEnabled(true);
    m_SaveAs->setEnabled(true);
    m_Save->setEnabled(true);
    // A Tracker file of a project with damage could be incomplete or wrong (DamagedProjectExportError). An undamaged
    // member of a damaged archive shares its protection and its group's refusal.
    const bool damaged = trackerExportRefused();
    m_SaveTracker->setEnabled(viewDocument().project.baseline() != nullptr && !damaged);
    const auto& sourceRefusal = viewDocument().trackerSourceRefusal;
    const bool bindingsReset = trackerBindingsReset(viewDocument());
    const bool readingOutdated = viewDocument().trackerReadingOutdated;
    const bool readingMigrated = viewDocument().trackerReadingMigrated;
    m_SourceNotice->setText(
        !sourceRefusal.empty()
            ? tr("Tracker export unavailable: this MoTrack cannot read the copy of the original Tracker file kept in this project "
                 "(%1) Its saved measurements are shown unchanged.")
                  .arg(QString::fromStdString(sourceRefusal))
        : readingOutdated
            ? tr("Tracker export unavailable: an earlier MoTrack read the Tracker file's frame shift, calibration keys, frame "
                 "data or mass unit differently, and the measurements it saved could not be updated safely. Measurements "
                 "are unchanged.")
        : bindingsReset   ? tr("Tracker export unavailable: the links to this project's Tracker tracks could not be restored. Measurements "
                               "are unchanged.")
        : readingMigrated ? tr("Measurements an earlier MoTrack saved were updated to Tracker's frame shift, calibration keys, frame data "
                               "and mass unit. Save the project to keep them.")
                          : QString{});
    m_SourceNotice->setVisible(!sourceRefusal.empty() || bindingsReset || readingOutdated || readingMigrated);
    if (damaged)
    {
        // Damage replaces the other notes: each of them is about Tracker export, which damage rules out.
        m_SourceNotice->setText(LostDataText::notice(viewDocument()));
        m_SourceNotice->show();
    }
    m_ShowLostData->setVisible(damaged);
    m_ExportArchive->setEnabled(isLinkedMediaDocument(viewDocument()) && !trackerExportRefused());
    refreshEditViews();
    syncClipControls();
    setWindowTitle(tr("%1[*] — MoTrack").arg(QFileInfo(path).fileName()));
}

void MainWindow::refreshImageMediaLocations()
{
    if (!viewDocument().movie)
    {
        // Keep a known image reader if a temporarily missing, unusually named image cannot
        // be identified. A later successful save also retries when no reader was available.
        auto sequence = ImageSequence::open(m_MediaProjectPath,
                                            model::clipTimeline(viewDocument().project),
                                            viewDocument().project.media().references,
                                            viewDocument().mediaLocations);
        if (sequence)
            m_Sequence = std::move(sequence);
        if (m_Sequence)
        {
            const auto step = m_StepSlider->value();
            const auto count = m_Sequence->stepCount();
            {
                const QSignalBlocker blocker(m_StepSlider);
                m_StepSlider->setRange(0, std::max(0, count - 1));
                m_StepSlider->setValue(step);
            }
            m_ClipSettings->setEnabled(count > 0);
            m_Play->setEnabled(m_StepSlider->maximum() > 0);
            m_StepSlider->setEnabled(m_StepSlider->maximum() > 0);
            m_Previous->setEnabled(m_StepSlider->value() > 0);
            m_Next->setEnabled(m_StepSlider->value() < m_StepSlider->maximum());
            // This is a redraw of the same step, not navigation. Keep pending matches/timers
            // and do not enqueue a second AutoTracker match for a frame already being processed.
            if (const auto frame = m_Sequence->readStep(m_StepSlider->value()))
                displayFrame(*frame, tr("This image frame could not be opened."), false);
        }
    }
}

void MainWindow::syncClipControls()
{
    setPlaying(false);
    if (m_Sequence)
    {
        m_Sequence = ImageSequence::open(m_MediaProjectPath,
                                         model::clipTimeline(viewDocument().project),
                                         viewDocument().project.media().references,
                                         viewDocument().mediaLocations);
    }
    const int stepCount = m_Sequence ? m_Sequence->stepCount()
                                     : (m_MoviePath.isEmpty() ? 0 : model::clipTimeline(viewDocument().project).stepCount.value_or(0));
    m_ClipSettings->setEnabled(stepCount > 0);
    {
        const QSignalBlocker blocker(m_StepSlider);
        m_StepSlider->setRange(0, std::max(0, stepCount - 1));
        m_StepSlider->setValue(0);
    }
    if (stepCount == 0)
    {
        m_Video->display({}, {}, tr("No supported local video or image sequence is attached to this project."));
    }
    displayStep(0);
}

void MainWindow::undoOrRedo(bool redo)
{
    cancelVectorMark();
    stopAutoTracking();
    const auto before = clipSpan(viewDocument().project);
    const auto affected = viewHistory().documentHistory().affectedObjects(redo ? model::HistoryStep::Redo : model::HistoryStep::Undo);
    // The names the list shows for the tracks that the step changes in one way; none for what it does not list.
    const auto names = [&](model::ObjectChange change)
    {
        QStringList shown;
        for (const auto& item : affected)
        {
            const auto row = m_Tracks->tracks().rowOf({.document = documentKey(), .track = item.object});
            if (item.change == change && row >= 0)
            {
                shown.push_back(m_Tracks->tracks().index(row).data().toString());
            }
        }
        return shown;
    };
    const auto removed = names(model::ObjectChange::Removed); // The step takes their rows away.
    const bool changed = redo ? viewHistory().redo(liveProject()) : viewHistory().undo(liveProject());
    if (!changed)
    {
        // Something changed the document outside this history, so the step's starting point is gone.
        refreshEditViews();
        statusBar()->showMessage(staleText());
        return;
    }
    if (before != clipSpan(viewDocument().project))
    {
        syncClipControls();
    }
    refreshEditViews(affected);
    // A restored track is selected now, so only the others are named.
    if (const auto edited = names(model::ObjectChange::Edited); !edited.isEmpty())
    {
        const auto list = QLocale().createSeparatedList(edited);
        statusBar()->showMessage(redo ? tr("Redo changed %1.").arg(list) : tr("Undo changed %1.").arg(list));
    }
    else if (!removed.isEmpty())
    {
        const auto list = QLocale().createSeparatedList(removed);
        statusBar()->showMessage(redo ? tr("Redo removed %1.").arg(list) : tr("Undo removed %1.").arg(list));
    }
}

void MainWindow::editClipSettings()
{
    stopAutoTracking();
    setPlaying(false);
    const auto request = m_RequestGeneration.load();
    const auto document = documentKey();
    const auto clip = model::clipTimeline(viewDocument().project);
    const auto before = clipSpan(viewDocument().project);
    const auto last = static_cast<std::int64_t>(clip.firstFrame) + static_cast<std::int64_t>(m_StepSlider->maximum()) * clip.stepSize;
    const auto safeLast = static_cast<int>(std::min<std::int64_t>(last, std::numeric_limits<int>::max()));
    const auto sourceLast =
        m_Sequence ? static_cast<int>(viewDocument().project.media().references.size()) - 1 : clip.sourceFrameCount.value_or(0) - 1;
    const auto maxFrame = std::max(safeLast, sourceLast);
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Clip Settings"));
    auto* layout = new QFormLayout(&dialog);
    auto* first = new QSpinBox;
    auto* end = new QSpinBox;
    auto* stride = new QSpinBox;
    first->setObjectName("clipStart");
    end->setObjectName("clipEnd");
    stride->setObjectName("clipStride");
    first->setRange(0, safeLast);
    first->setValue(clip.firstFrame);
    end->setRange(clip.firstFrame, maxFrame);
    end->setValue(safeLast);
    stride->setRange(1, std::max({1, maxFrame, clip.stepSize}));
    stride->setValue(clip.stepSize);
    layout->addRow(tr("&Start frame"), first);
    layout->addRow(tr("&End frame"), end);
    layout->addRow(tr("Step si&ze"), stride);
    connect(first, &QSpinBox::valueChanged, end, &QSpinBox::setMinimum);
    connect(end, &QSpinBox::valueChanged, first, &QSpinBox::setMaximum);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted)
    {
        return;
    }
    if (documentKey() != document || clipSpan(viewDocument().project) != before || request != m_RequestGeneration)
    {
        refreshEditViews();
        statusBar()->showMessage(staleText());
        return;
    }
    // `setClipRange` also returns false for the range the clip already has, which is no refusal.
    const auto steps = 1 + (static_cast<std::int64_t>(end->value()) - first->value()) / stride->value();
    if (first->value() == before.firstFrame && stride->value() == before.stepSize && before.stepCount == steps)
    {
        return;
    }
    if (!viewHistory().setClipRange(liveProject(), first->value(), end->value(), stride->value()))
    {
        statusBar()->showMessage(tr("This edit could not be made."));
        return;
    }
    syncClipControls();
    refreshEditViews();
}

bool MainWindow::confirmDiscard()
{
    if (m_Saving)
    {
        return false;
    }
    if (!viewModified())
    {
        return true;
    }
    const auto choice = askSaveQuestion(this,
                                        tr("Save tracking edits?"),
                                        tr("Save your project to keep your tracking edits."),
                                        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
                                        QMessageBox::Save);
    return choice == QMessageBox::Discard || (choice == QMessageBox::Save && saveCurrentWorkspace());
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (m_Workspace)
    {
        // A bound editor closes only its view. The shell owns source-level save/discard decisions.
        stopAutoTracking();
        setPlaying(false);
        m_Workspace->session().hideDocument(m_WorkspaceDocument);
        event->accept();
        return;
    }
    if (confirmDiscard())
    {
        cancelProjectOpen();
        cancelMovieOpen();
        event->accept();
    }
    else
    {
        event->ignore();
    }
}

DocumentKey MainWindow::documentKey()
{
    const auto& history = viewHistory().documentHistory();
    return {.runtime = history.runtimeIdentity(), .assignments = history.assignmentCount()};
}

const model::ObjectSlot* MainWindow::trackOf(const TrackKey& key)
{
    if (key.document != documentKey())
    {
        return nullptr;
    }
    const auto* track = liveProject().object(key.track);
    return track != nullptr && track->role == model::Role::Track && track->state == model::ObjectState::Live ? track : nullptr;
}

TrackActions MainWindow::selectedActions()
{
    const auto key = m_Tracks->current();
    const auto* track = key ? trackOf(*key) : nullptr;
    return track != nullptr ? trackActions(track->family()) : TrackActions{};
}

const model::ObjectSlot* MainWindow::requireTrack(const std::optional<TrackKey>& key, bool TrackActions::* action)
{
    const auto* track = key ? trackOf(*key) : nullptr;
    if (track != nullptr && trackActions(track->family()).*action)
    {
        return track;
    }
    if (key && track == nullptr)
    {
        refreshEditViews(); // The list still shows a track that is gone.
    }
    statusBar()->showMessage(!key               ? tr("Select a track first.")
                             : track == nullptr ? staleText()
                                                : TrackListModel::readOnlyReason(isWithheld(*track)));
    return nullptr;
}

QString MainWindow::staleText()
{
    return tr("The experiment changed in the meantime, so nothing was done.");
}

QString MainWindow::trackNameRefusalText(std::string_view name)
{
    switch (model::trackerTrackNameProblem(name).value_or(model::TrackNameProblem::NotUtf8))
    {
    case model::TrackNameProblem::Separator:
        return tr("A track name cannot contain a comma or semicolon, because Tracker files separate track names with them.");
    case model::TrackNameProblem::CdataEnd:
        return tr("A track name cannot contain “]]>”, because Tracker files would end the name there.");
    case model::TrackNameProblem::Null:
        return tr("A track name cannot be “null”, because Tracker files read it as no name.");
    case model::TrackNameProblem::TooLong:
        return tr("A track name can have at most 4096 characters.");
    case model::TrackNameProblem::InvisibleCharacter:
        return tr("A track name cannot contain invisible characters, such as tabs or line breaks.");
    case model::TrackNameProblem::Empty:
        return tr("Enter a track name.");
    case model::TrackNameProblem::SurroundingSpace: // The dialog trims what is typed.
    case model::TrackNameProblem::NotUtf8:
        break;
    }
    return tr("Tracker files cannot store this name. It must not be “null”, have more than 4096 characters, or contain "
              "commas, semicolons, “]]>” or invisible characters.");
}

QString MainWindow::refusalText(const model::CommandError& error)
{
    if (isStale(error.code))
    {
        return staleText();
    }
    if (error.code == model::CommandErrorCode::NameInUse)
    {
        return tr("Another track already has this name. Choose a different name.");
    }
    if (error.code == model::CommandErrorCode::Withheld)
    {
        return tr("Some of this track's data was lost, so it cannot be changed, renamed or deleted.");
    }
    if (error.code == model::CommandErrorCode::InvalidValue && error.refusal)
    {
        // Only a track's name is text here, and only a mass has a minimum.
        switch (*error.refusal)
        {
        case model::FieldRefusal::EmptyText:
            return tr("Enter a track name.");
        case model::FieldRefusal::InvalidName:
            return tr("Tracker files cannot store this name. It must not be “null”, have more than 4096 characters, or contain "
                      "commas, semicolons, “]]>” or invisible characters.");
        case model::FieldRefusal::BelowMinimum:
            return tr("Enter a mass of at least %1.").arg(editableNumber(model::MINIMUM_POINT_MASS));
        default:
            break;
        }
    }
    return tr("This edit could not be made.");
}

void MainWindow::refreshEditViews(std::span<const model::AffectedObject> replayed)
{
    if (m_Workspace)
        m_Workspace->notifySourceChanged(m_Workspace->session().sourceId(m_WorkspaceDocument));
    const bool canCreate = !viewSourcePath().isEmpty() && viewDocument().project.hasCounterCapacity();
    m_NewPointMass->setEnabled(canCreate);
    m_NewVector->setEnabled(canCreate);
    cancelVectorMark();
    m_Tracks->refreshAfterReplay(
        viewDocument().project, viewHistory().stamp(), viewHistory().documentHistory().assignmentCount(), replayed);
    updateInspector();
    m_Undo->setEnabled(viewHistory().canUndo());
    m_Redo->setEnabled(viewHistory().canRedo());
    nameUndoActions();
    setWindowModified(viewModified());
    displayMarks();
    refreshPlot();
    m_Export->setEnabled(m_Marks->rowCount() > 0);
    if (m_DisplayedFrame && !m_DisplayedFrame->image.isNull())
    {
        displayFrame(*m_DisplayedFrame, {});
    }
    updateAutoTrackerAction();
    updatePointMassActions();
}

void MainWindow::refreshPlot()
{
    m_PlottedTrack = selectedActions().plot ? m_Tracks->current() : std::nullopt;
    const bool available = m_PlottedTrack || !m_Tracks->current();
    m_PlotQuantity->setEnabled(available);
    m_FitLine->setEnabled(available);
    const auto quantity = static_cast<PlotQuantity>(m_PlotQuantity->currentData().toInt());
    const auto& document = viewDocument().project;
    // Tracker stretches a movie's times by its saved frame duration (#483): start time + scale * (t - t[first]).
    const auto timing = moviePlotTiming(model::savedMovieFrameDuration(document),
                                        model::clipTimeline(document),
                                        viewDocument().movieFrameTimes,
                                        viewDocument().alignMovieToClip);
    auto series = m_PlottedTrack ? measurementPlot(document,
                                                   m_PlottedTrack->track,
                                                   quantity,
                                                   viewDocument().movieFrameTimes,
                                                   timing.offsetSeconds,
                                                   viewDocument().movieTimeBase,
                                                   timing.scale)
                                 : PlotSeries{};
    const auto timeUnit = QString::fromStdString(series.timeUnit);
    const auto horizontal = series.timed ? tr("Time (%1)").arg(timeUnit) : tr("Frame");
    const auto units = unitLabels();
    auto unit = series.calibrated ? units.length : tr("px");
    if (!unit.isEmpty())
    {
        switch (quantity)
        {
        case PlotQuantity::VelocityX:
        case PlotQuantity::VelocityY:
        case PlotQuantity::Speed:
            unit = tr("%1/%2").arg(unit, timeUnit);
            break;
        case PlotQuantity::AccelerationX:
        case PlotQuantity::AccelerationY:
            unit = tr("%1/%2²").arg(unit, timeUnit);
            break;
        case PlotQuantity::MomentumX:
        case PlotQuantity::MomentumY:
            unit = units.mass.isEmpty() ? QString{} : tr("%1·%2/%3").arg(units.mass, unit, timeUnit);
            break;
        case PlotQuantity::KineticEnergy:
            unit = units.mass.isEmpty() ? QString{} : tr("%1·%2²/%3²").arg(units.mass, unit, timeUnit);
            break;
        default:
            break;
        }
    }
    const auto label = m_PlotQuantity->currentText();
    const auto vertical = unit.isEmpty() ? label : tr("%1 (%2)").arg(label, unit);
    m_ExportPlot->setEnabled(!series.samples.empty());
    m_Plot->setSeries(std::move(series), horizontal, vertical);
    if (m_FitLine->isChecked())
    {
        m_FitSummary->setText(m_Plot->fitSummary());
    }
}

void MainWindow::markAt(const QPointF& position)
{
    if (!m_DisplayedFrame || m_DisplayedFrame->image.isNull())
    {
        return;
    }
    const auto frame = m_DisplayedFrame->number;
    const auto key = m_Tracks->current();
    const auto* track = requireTrack(key, &TrackActions::mark);
    if (track == nullptr || !key)
    {
        return;
    }
    if (track->family() == model::Family::Vector)
    {
        markVectorAt(*key, position);
        return;
    }
    const auto before = frameValue(*track, frame);
    stopAutoTracking();
    setPlaying(false);
    if (writeFrame(*key, frame, before, model::FrameElement<model::Mark>{.value = {.x = position.x(), .y = position.y()}}))
    {
        m_StepSlider->triggerAction(QSlider::SliderSingleStepAdd);
    }
}

bool MainWindow::writeFrame(const TrackKey& key, int frame, const model::CommandValue& before, const model::CommandValue& after)
{
    std::expected<void, model::CommandError> written = std::unexpected(model::CommandError{.code = model::CommandErrorCode::UnknownObject});
    if (const auto* track = trackOf(key))
    {
        if (model::sameValue(before, after) && model::sameValue(frameValue(*track, frame), after))
        {
            return true; // Marking the same place again is no edit, but it still goes on to the next step.
        }
        const auto command = frameEdit(liveProject(), key.track, frame, before, after);
        written = command ? viewHistory().apply(liveProject(), *command) : std::unexpected(command.error());
    }
    refreshEditViews();
    if (!written)
    {
        statusBar()->showMessage(refusalText(written.error()));
    }
    return written.has_value();
}

void MainWindow::createTrack(model::Family family, const std::string& name, const QString& hint)
{
    const auto insert = model::createTrack(liveProject(), family, name);
    if (!insert)
    {
        statusBar()->showMessage(tr("This experiment cannot hold any more tracks."));
        return;
    }
    const auto created = viewHistory().apply(liveProject(), *insert);
    refreshEditViews();
    if (!created)
    {
        statusBar()->showMessage(refusalText(created.error()));
        return;
    }
    static_cast<void>(m_Tracks->select({.document = documentKey(), .track = insert->object.id}));
    statusBar()->showMessage(hint);
}

void MainWindow::cancelVectorMark()
{
    if (m_VectorTail)
    {
        m_VectorTail.reset();
        m_Video->setCalibrationPoint(std::nullopt);
        statusBar()->clearMessage();
    }
}

void MainWindow::markVectorAt(const TrackKey& key, const QPointF& position)
{
    const auto* track = trackOf(key);
    if (track == nullptr || !m_DisplayedFrame)
    {
        return;
    }
    const auto frame = m_DisplayedFrame->number;
    stopAutoTracking();
    setPlaying(false);
    if (!m_VectorTail)
    {
        m_VectorTail = VectorTail{.track = key, .frame = frame, .before = frameValue(*track, frame), .position = position};
        m_Video->setCalibrationPoint(position);
        statusBar()->showMessage(tr("Shift-click the vector tip. Escape cancels."));
        return;
    }
    const auto tail = *m_VectorTail;
    cancelVectorMark(); // Before the edit, whose message stays.
    if (tail.track != key || tail.frame != frame)
    {
        statusBar()->showMessage(staleText());
        return;
    }
    const model::VectorSample sample{.xTail = tail.position.x(),
                                     .yTail = tail.position.y(),
                                     .xComponent = position.x() - tail.position.x(),
                                     .yComponent = position.y() - tail.position.y()};
    if (writeFrame(key, frame, tail.before, model::FrameElement<model::VectorSample>{.value = sample}))
    {
        m_StepSlider->triggerAction(QSlider::SliderSingleStepAdd);
    }
}

void MainWindow::focusTrackField(std::optional<TrackKey> key, std::string_view field, bool TrackActions::* action)
{
    if (requireTrack(key, action) == nullptr || !key)
    {
        return;
    }
    if (m_Tracks->current() != key && !m_Tracks->select(*key))
    {
        statusBar()->showMessage(staleText());
        return;
    }
    m_InspectorDock->show();
    m_InspectorDock->raise();
    m_Inspector->focusField(field);
}

void MainWindow::renameTrack(std::optional<TrackKey> key)
{
    focusTrackField(key, "name", &TrackActions::edit);
}

void MainWindow::removeTrack(std::optional<TrackKey> key)
{
    if (requireTrack(key, &TrackActions::edit) == nullptr || !key)
    {
        return;
    }
    stopAutoTracking();
    setPlaying(false);
    const auto removed = viewHistory().apply(liveProject(), model::Remove{.object = key->track});
    refreshEditViews();
    if (!removed)
    {
        statusBar()->showMessage(refusalText(removed.error()));
    }
}

void MainWindow::setTrackMass(std::optional<TrackKey> key)
{
    focusTrackField(key, "mass", &TrackActions::mass);
}

QString MainWindow::commitField(const TrackKey& key, const model::SetField& command)
{
    // The status bar says why, also when the track and its editor are gone by then.
    const auto refuse = [this](const QString& problem)
    {
        statusBar()->showMessage(problem);
        return problem;
    };
    if (trackOf(key) == nullptr)
    {
        refreshEditViews();
        return refuse(staleText());
    }
    stopAutoTracking();
    setPlaying(false);
    const auto applied = viewHistory().apply(liveProject(), command);
    refreshEditViews();
    if (applied)
    {
        return {};
    }
    const auto* name = std::get_if<std::string>(&command.after);
    return refuse(applied.error().refusal == model::FieldRefusal::InvalidName && name != nullptr ? trackNameRefusalText(*name)
                                                                                                 : refusalText(applied.error()));
}

void MainWindow::updateInspector()
{
    const auto key = m_Tracks->current();
    const auto* track = key ? trackOf(*key) : nullptr;
    const auto row = key ? m_Tracks->tracks().rowOf(*key) : -1;
    const auto title = row >= 0 ? m_Tracks->tracks().index(row).data().toString() : QString();
    m_Inspector->showTrack(track != nullptr ? &viewDocument().project : nullptr, key, track, title, unitLabels());
    m_Inspector->showFrame(m_DisplayedFrame ? std::optional<std::int32_t>(m_DisplayedFrame->number) : std::nullopt);
}

UnitLabels MainWindow::unitLabels() const
{
    const auto labels = model::unitLabels(viewDocument().project);
    return {.length = QString::fromStdString(labels.length),
            .mass = QString::fromStdString(labels.mass),
            .time = QString::fromStdString(labels.time)};
}

void MainWindow::nameUndoActions()
{
    const auto& document = viewDocument().project;
    // A name from a file can hold "&", which a menu would take for a mnemonic.
    const auto label = [](const model::ObjectSlot& object)
    {
        return QString::fromStdString(model::graphLabel(object).value_or(std::string())).replace('&', QStringLiteral("&&"));
    };
    const auto name = [&](model::HistoryStep step) -> QString
    {
        const auto* command = viewHistory().documentHistory().stepCommand(step);
        // A batch is named after its first member that has a name: a mark, not the key frame that records it.
        if (const auto* batch = command != nullptr ? std::get_if<model::Batch>(command) : nullptr)
        {
            const auto named = std::ranges::find_if(batch->commands,
                                                    [&](const model::Command& member)
                                                    {
                                                        const auto* set = std::get_if<model::SetField>(&member);
                                                        const auto* object = set != nullptr ? document.object(set->object) : nullptr;
                                                        const auto* entry =
                                                            object != nullptr ? findPresentation(object->family(), set->field) : nullptr;
                                                        return entry != nullptr && entry->label != nullptr;
                                                    });
            command = named != batch->commands.end() ? &*named : nullptr;
        }
        const bool undo = step == model::HistoryStep::Undo;
        if (const auto* set = command != nullptr ? std::get_if<model::SetField>(command) : nullptr)
        {
            const auto* object = document.object(set->object);
            const auto* entry = object != nullptr ? findPresentation(object->family(), set->field) : nullptr;
            return entry != nullptr && entry->label != nullptr
                       ? tr("%1 of %2").arg(plainLabel(fieldLabel(*entry)).replace('&', QStringLiteral("&&")), label(*object))
                       : QString();
        }
        // Undoing a creation removes the track, and so does redoing a deletion; the other two insert it.
        if (const auto* removed = command != nullptr ? std::get_if<model::Remove>(command) : nullptr)
        {
            const auto* object = document.object(removed->object);
            if (object != nullptr && object->role == model::Role::Track)
            {
                return undo ? tr("New %1").arg(label(*object)) : tr("Delete %1").arg(label(*object));
            }
        }
        else if (const auto* inserted = command != nullptr ? std::get_if<model::Insert>(command) : nullptr;
                 inserted != nullptr && inserted->object.role == model::Role::Track)
        {
            return undo ? tr("Delete %1").arg(label(inserted->object)) : tr("New %1").arg(label(inserted->object));
        }
        return {};
    };
    const auto undo = name(model::HistoryStep::Undo);
    const auto redo = name(model::HistoryStep::Redo);
    m_Undo->setText(undo.isEmpty() ? tr("&Undo") : tr("&Undo %1").arg(undo));
    m_Redo->setText(redo.isEmpty() ? tr("&Redo") : tr("&Redo %1").arg(redo));
}

void MainWindow::showTrackMenu(const QPoint& position)
{
    const auto key = m_Tracks->tracks().keyAt(m_TrackList->indexAt(position).row());
    if (!key)
    {
        return;
    }
    const auto* track = trackOf(*key);
    if (track == nullptr)
    {
        refreshEditViews();
        statusBar()->showMessage(staleText());
        return;
    }
    const auto actions = trackActions(track->family());
    auto* menu = new QMenu(this);
    menu->setObjectName("trackRowMenu");
    menu->setAttribute(Qt::WA_DeleteOnClose);
    if (!actions.edit)
    {
        menu->addAction(TrackListModel::readOnlyReason(isWithheld(*track)))->setEnabled(false);
    }
    const auto add = [&](const char* name, const QString& text, bool enabled, void (MainWindow::*run)(std::optional<TrackKey>))
    {
        auto* action = menu->addAction(text);
        action->setObjectName(name);
        action->setEnabled(enabled);
        // The row's track when the menu opened, whatever is selected or listed there when an item is chosen.
        connect(action, &QAction::triggered, this, [this, key, run] { (this->*run)(key); });
    };
    // The track's fields, from their presentation: each item selects the track and focuses its editor.
    for (const auto& entry : fieldPresentations())
    {
        if (entry.family != track->family() || entry.menuText == nullptr)
        {
            continue;
        }
        auto* item = menu->addAction(QCoreApplication::translate("MainWindow", entry.menuText));
        item->setObjectName(entry.menuObject);
        item->setEnabled(actions.edit);
        connect(item, &QAction::triggered, this, [this, key, field = entry.field] { focusTrackField(key, field, &TrackActions::edit); });
    }
    add("removeRowTrack", tr("&Delete track"), actions.edit, &MainWindow::removeTrack);
    menu->popup(m_TrackList->viewport()->mapToGlobal(position));
}

void MainWindow::removeCurrentMark()
{
    const auto displayed = m_DisplayedFrame;
    if (!displayed)
    {
        return;
    }
    const auto key = m_Tracks->current();
    const auto* track = requireTrack(key, &TrackActions::mark);
    if (track == nullptr || !key)
    {
        return;
    }
    const auto before = frameValue(*track, displayed->number);
    if (std::holds_alternative<std::monostate>(before))
    {
        return;
    }
    stopAutoTracking();
    setPlaying(false);
    static_cast<void>(writeFrame(*key, displayed->number, before, {})); // It reports a refusal itself.
}

void MainWindow::updatePointMassActions()
{
    const auto key = m_Tracks->current();
    const auto* track = key ? trackOf(*key) : nullptr;
    const auto actions = selectedActions();
    m_RenamePointMass->setEnabled(actions.edit);
    m_SetPointMass->setEnabled(actions.mass);
    m_RemovePointMass->setEnabled(actions.edit);
    m_RemoveMark->setEnabled(track != nullptr && actions.mark && m_DisplayedFrame &&
                             !std::holds_alternative<std::monostate>(frameValue(*track, m_DisplayedFrame->number)));
}

void MainWindow::repeatPreviousMark()
{
    const auto displayed = m_DisplayedFrame;
    if (!displayed)
    {
        return;
    }
    const auto key = m_Tracks->current();
    const auto* track = requireTrack(key, &TrackActions::mark);
    if (track == nullptr || !key)
    {
        return;
    }
    if (const auto* vector = std::get_if<model::VectorState>(track->value.get()))
    {
        const auto previous = previousElement(vector->samples, displayed->number);
        if (previous && !displayed->image.isNull())
        {
            const auto before = frameValue(*track, displayed->number);
            stopAutoTracking();
            setPlaying(false);
            if (writeFrame(*key, displayed->number, before, model::FrameElement<model::VectorSample>{.value = *previous}))
            {
                m_StepSlider->triggerAction(QSlider::SliderSingleStepAdd);
            }
        }
        return;
    }
    const auto* mass = std::get_if<model::PointMassState>(track->value.get());
    if (const auto previous = mass != nullptr ? previousElement(mass->marks, displayed->number) : std::nullopt)
    {
        markAt({previous->x, previous->y});
    }
}

void MainWindow::clearCalibrationPoint()
{
    m_CalibrationFirst.reset();
    m_Video->setCalibrationPoint(std::nullopt);
}

const std::optional<model::CalibrationView>& MainWindow::calibration() const
{
    const auto* coordinates = viewDocument().project.singleton(model::Role::Coordinates);
    auto source = coordinates != nullptr ? coordinates->value : nullptr;
    if (!m_CalibrationBuilt || source != m_CalibrationSource)
    {
        m_Calibration = model::calibrationView(viewDocument().project);
        m_CalibrationSource = std::move(source);
        m_CalibrationBuilt = true;
    }
    return m_Calibration;
}

void MainWindow::refreshAxesOverlay()
{
    if (!m_ShowAxes->isChecked() || !m_DisplayedFrame || m_DisplayedFrame->image.isNull())
    {
        m_Video->setAxes(std::nullopt);
        return;
    }
    const auto& frame = *m_DisplayedFrame;
    if (const auto& calibration = this->calibration())
    {
        m_Video->setAxes(calibration->at(frame.number));
        return;
    }
    m_Video->setAxes(model::CalibrationTransform{.frame = frame.number,
                                                 .originX = frame.image.width() / 2.0,
                                                 .originY = frame.image.height() / 2.0,
                                                 .angleDegrees = 0.0,
                                                 .scaleX = 1.0,
                                                 .scaleY = 1.0});
}

void MainWindow::pickAxesPoint(const QPointF& position)
{
    if (!m_DisplayedFrame)
    {
        return;
    }
    if (!m_AxesOrigin)
    {
        m_AxesOrigin = PickedPoint{.position = position, .start = calibrationStart()};
        m_Video->setCalibrationPoint(position);
        statusBar()->showMessage(tr("Click a point along the positive x axis."));
        return;
    }
    const auto currentFrame = m_DisplayedFrame->number;
    const auto origin = m_AxesOrigin->position;
    if (m_AxesOrigin->start != calibrationStart())
    {
        m_EditAxes->setChecked(false); // Forgets the origin.
        statusBar()->showMessage(staleText());
        return;
    }
    if (!viewHistory().setCoordinateAxes(
            liveProject(),
            {.frame = currentFrame, .originX = origin.x(), .originY = origin.y(), .positiveX = position.x(), .positiveY = position.y()}))
    {
        statusBar()->showMessage(tr("Choose a different point for the positive x axis."));
        return;
    }
    m_EditAxes->setChecked(false);
    refreshEditViews();
    statusBar()->showMessage(tr("Coordinate axes updated."));
}

MainWindow::CalibrationStart MainWindow::calibrationStart()
{
    return {.document = documentKey(),
            .coordinates = coordinatesOf(viewDocument().project),
            .lengthUnit = model::unitLabels(viewDocument().project).length,
            .request = m_RequestGeneration.load()};
}

void MainWindow::beginMeasurement(bool angle)
{
    cancelMeasurement();
    auto* action = angle ? m_MeasureAngle : m_MeasureDistance;
    const QSignalBlocker blocker(action);
    action->setChecked(true);
    stopAutoTracking();
    setPlaying(false);
    m_Calibrate->setChecked(false);
    m_EditAxes->setChecked(false);
    statusBar()->showMessage(angle ? tr("Click the vertex of the angle.") : tr("Click the first distance point."));
}

void MainWindow::cancelMeasurement()
{
    cancelVectorMark();
    if (m_MeasureDistance->isChecked() || m_MeasureAngle->isChecked() || !m_MeasurementPoints.isEmpty())
    {
        const QSignalBlocker distance(m_MeasureDistance);
        const QSignalBlocker angle(m_MeasureAngle);
        m_MeasureDistance->setChecked(false);
        m_MeasureAngle->setChecked(false);
        m_MeasurementPoints.clear();
        m_Video->setMeasurementPolyline({});
        statusBar()->clearMessage();
    }
}

void MainWindow::pickMeasurementPoint(const QPointF& point)
{
    const auto& document = viewDocument().project;
    if (!m_DisplayedFrame)
    {
        return;
    }
    const auto frame = m_DisplayedFrame->number;
    const bool angle = m_MeasureAngle->isChecked();
    if (!m_MeasurementPoints.isEmpty() && point == m_MeasurementPoints.front())
    {
        statusBar()->showMessage(tr("Choose a different measurement point."));
        return;
    }
    m_MeasurementPoints.append(point);
    auto polyline = m_MeasurementPoints;
    if (angle && polyline.size() > 1)
    {
        polyline.swapItemsAt(0, 1);
    }
    m_Video->setMeasurementPolyline(std::move(polyline));
    const qsizetype required = angle ? 3 : 2;
    if (m_MeasurementPoints.size() < required)
    {
        statusBar()->showMessage(angle ? tr("Click a point on the next side of the angle.") : tr("Click the second distance point."));
        return;
    }

    std::array<model::WorldPoint, 3> pixels{};
    std::array<model::WorldPoint, 3> world{};
    const auto& calibration = this->calibration();
    bool calibrated = calibration.has_value();
    for (qsizetype index = 0; index < required; ++index)
    {
        const auto coordinate = m_MeasurementPoints.at(index);
        const auto slot = static_cast<std::size_t>(index);
        pixels.at(slot) = {.x = coordinate.x(), .y = coordinate.y()};
        if (calibration)
        {
            const auto converted = calibration->world(frame, coordinate.x(), coordinate.y());
            if (converted)
            {
                world.at(slot) = *converted;
            }
            else
            {
                calibrated = false;
            }
        }
    }
    const auto& coordinates = calibrated ? world : pixels;
    const auto result = angle ? interiorAngleDegrees(coordinates.at(0), coordinates.at(1), coordinates.at(2))
                              : pointDistance(coordinates.at(0), coordinates.at(1));
    auto* action = angle ? m_MeasureAngle : m_MeasureDistance;
    const QSignalBlocker blocker(action);
    action->setChecked(false);
    if (!result)
    {
        statusBar()->showMessage(tr("Could not measure these points."));
        return;
    }
    const auto value = QLocale().toString(*result, 'g', 6);
    const auto unit = calibrated ? QString::fromStdString(model::unitLabels(document).length) : tr("px");
    statusBar()->showMessage(angle ? tr("Angle %1°").arg(value) : tr("Distance %1 %2").arg(value, unit).trimmed());
}

void MainWindow::pickCalibrationPoint(const QPointF& position)
{
    if (!m_DisplayedFrame)
    {
        return;
    }
    if (!m_CalibrationFirst)
    {
        m_CalibrationFirst = PickedPoint{.position = position, .start = calibrationStart()};
        m_Video->setCalibrationPoint(position);
        statusBar()->showMessage(tr("Click the second calibration endpoint."));
        return;
    }
    const auto frame = m_DisplayedFrame->number;
    const auto imageSize = m_DisplayedFrame->image.size();
    const auto delta = position - m_CalibrationFirst->position;
    const auto start = m_CalibrationFirst->start;
    if (start != calibrationStart())
    {
        m_Calibrate->setChecked(false); // Forgets the first endpoint.
        statusBar()->showMessage(staleText());
        return;
    }
    if (delta.isNull())
    {
        statusBar()->showMessage(tr("Choose a different calibration endpoint."));
        return;
    }

    QDialog dialog(this);
    dialog.setObjectName("calibrationDialog");
    dialog.setWindowTitle(tr("Calibration Stick"));
    auto* layout = new QFormLayout(&dialog);
    // A text field, not a QDoubleSpinBox, so a classic "2.5" pasted with comma-decimal formats is not read as 25.
    auto* length = new QLineEdit(editableNumber(1.0));
    length->setObjectName("knownDistance");
    const auto lengthUnit = model::unitLabels(viewDocument().project).length;
    auto* unit = new QLineEdit(lengthUnit.empty() ? QStringLiteral("m") : QString::fromStdString(lengthUnit));
    unit->setObjectName("lengthUnit");
    auto* hint = new QLabel;
    hint->setObjectName("knownDistanceHint");
    layout->addRow(tr("Known distance"), length);
    layout->addRow(hint);
    layout->addRow(tr("Length unit"), unit);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    requireNumber(*length, 0.000001, 1'000'000'000.0, *buttons, *hint);
    length->selectAll();
    const bool accepted = dialog.exec() == QDialog::Accepted;
    m_Calibrate->setChecked(false);
    if (!accepted)
    {
        return;
    }
    if (start != calibrationStart())
    {
        refreshEditViews();
        statusBar()->showMessage(staleText());
        return;
    }

    const auto knownLength = parseUserNumber(length->text(), length->locale());
    if (knownLength && viewHistory().calibrateDistance(liveProject(),
                                                       {.frame = frame,
                                                        .imageDeltaX = delta.x(),
                                                        .imageDeltaY = delta.y(),
                                                        .knownLength = *knownLength,
                                                        .defaultOriginX = imageSize.width() / 2.0,
                                                        .defaultOriginY = imageSize.height() / 2.0,
                                                        .unit = unit->text().trimmed().toStdString()}))
    {
        refreshEditViews();
        statusBar()->showMessage(tr("Calibration updated."));
    }
    else
    {
        statusBar()->showMessage(tr("Could not apply this calibration."));
    }
}

bool MainWindow::chooseWorkspacePath()
{
    if (m_Saving)
        return false;
    const auto checkpoint = viewCheckpoint();
    // Beside the opened file, which itself is never changed (#469).
    const auto current = viewNativeSavePath();
    const auto initial = current.isEmpty() ? suggestedSavePath(viewSourcePath(), "motrack") : current;
    const auto path = chooseSaveFile(this, tr("Save MoTrack project"), initial, tr("MoTrack projects (*.motrack)"), "motrack");
    if (!path || checkpoint.identity != viewCheckpoint().identity)
        return false;
    return saveOrAsk(false, [this, path = *path] { return saveWorkspace(path, true); });
}

void MainWindow::commitTypedInput()
{
    m_Inspector->commitHeld();
}

bool MainWindow::saveCurrentWorkspace()
{
    // Only in an editor without a workspace, after its Save Tracker project… or an interrupted save of both files.
    if (viewRequiresPairedSave())
        return saveTrackerWithRecoveryPrompt(viewStandardSavePath());
    return viewNativeSavePath().isEmpty() ? chooseWorkspacePath()
                                          : saveOrAsk(false, [this] { return saveWorkspace(viewNativeSavePath()); });
}

QMessageBox::StandardButton MainWindow::askAboutChangedFiles(const std::vector<TargetConflict>& refused)
{
    const auto has = [&refused](TargetChange change)
    {
        return std::ranges::contains(refused, change, &TargetConflict::change);
    };
    const auto unreadable = [](const TargetConflict& conflict)
    {
        return conflict.found.kind == TargetState::Kind::Unchecked;
    };
    QStringList text;
    QStringList changed;
    for (const auto& conflict : refused)
    {
        const auto name = QFileInfo(conflict.path).fileName();
        if (conflict.change == TargetChange::Changed)
            changed.push_back(name);
        text.push_back(conflict.change == TargetChange::Changed
                           ? tr("%1 was changed by another window or program since you opened it.").arg(name)
                       : conflict.change == TargetChange::Deleted ? tr("%1 was deleted or moved since you opened it.").arg(name)
                       : unreadable(conflict)
                           ? tr("MoTrack cannot read %1, so it cannot check whether it has newer work.").arg(name)
                           : tr("MoTrack could not check %1 when it was opened, so it does not know whether it has newer work.").arg(name));
    }
    // Nobody can say what would be lost in a file that cannot be read, so that one is never replaced.
    const bool replaceable = !has(TargetChange::Unchecked);
    // A file that could not be read when it was opened stays unknown, so another try cannot help.
    const bool retry = !replaceable && std::ranges::all_of(refused,
                                                           [&unreadable](const auto& conflict)
                                                           { return conflict.change != TargetChange::Unchecked || unreadable(conflict); });
    const bool loses = has(TargetChange::Changed);
    if (!replaceable)
        text.push_back(tr("Save your work under another name."));
    else if (loses)
        text.push_back(refused.size() == 1   ? tr("Replacing it loses those changes.")
                       : changed.size() == 1 ? tr("Replacing %1 loses those changes.").arg(changed.front())
                                             : tr("Replacing them loses those changes."));
    else
        text.push_back(tr("Save it there again?"));
    std::vector<std::pair<QMessageBox::StandardButton, QString>> labels{{QMessageBox::Save, tr("Save as…")}};
    const auto again = replaceable ? QMessageBox::Yes : retry ? QMessageBox::Retry : QMessageBox::NoButton;
    if (again != QMessageBox::NoButton)
        labels.emplace_back(again, retry ? tr("Try again") : loses ? tr("Replace") : tr("Save"));
    return askSaveQuestion(this,
                           tr("Project changed elsewhere"),
                           text.join(' '),
                           QMessageBox::Save | QMessageBox::Cancel | again,
                           replaceable && !loses ? again : QMessageBox::Cancel, // Nothing is lost where no file is.
                           "changedFileQuestion",
                           labels);
}

bool MainWindow::saveOrAsk(bool paired, const std::function<bool()>& save)
{
    const QPointer<MainWindow> window(this); // A save and a question both run an event loop, which can close the window.
    for (;;)
    {
        m_RefusedTargets.clear();
        m_InterruptedSave.clear();
        const bool saved = save();
        if (!window)
            return false;
        m_SaveConsent.clear(); // Also when the save ended before it used it: it was for that one only.
        if (saved)
            return true;
        if (!m_InterruptedSave.isEmpty())
        {
            const auto interrupted = std::exchange(m_InterruptedSave, {});
            const auto identity = viewCheckpoint().identity;
            const auto choice =
                askSaveQuestion(this,
                                tr("Finish interrupted save?"),
                                tr("An earlier save of %1 was interrupted. Finish it first? That writes %1 and the Tracker file with the "
                                   "same name. If it brings back other work, MoTrack asks before your present work replaces it.")
                                    .arg(QFileInfo(interrupted).fileName()),
                                QMessageBox::Yes | QMessageBox::Save | QMessageBox::Cancel,
                                QMessageBox::Yes,
                                "interruptedSaveQuestion",
                                {{QMessageBox::Yes, tr("Finish it")}, {QMessageBox::Save, tr("Save as…")}});
            if (!window || identity != viewCheckpoint().identity)
                return false;
            if (choice == QMessageBox::Save)
                return chooseWorkspacePath();
            if (choice != QMessageBox::Yes || !finishInterruptedSave(interrupted) || !window || identity != viewCheckpoint().identity)
                return false;
            continue; // What came back is a change to ask about (#255).
        }
        if (m_RefusedTargets.empty())
            return false;
        const auto refused = std::exchange(m_RefusedTargets, {});
        const auto checkpoint = viewCheckpoint();
        const auto choice = askAboutChangedFiles(refused);
        if (!window || checkpoint.identity != viewCheckpoint().identity)
            return false;
        if (choice == QMessageBox::Save)
            return paired ? chooseTrackerPath() : chooseWorkspacePath();
        if (choice != QMessageBox::Yes && choice != QMessageBox::Retry)
            return false;
        if (choice == QMessageBox::Yes)
            m_SaveConsent = refused;
    }
}

bool MainWindow::finishInterruptedSave(const QString& path)
{
    const QPointer<MainWindow> window(this);
    m_Saving = true;
    m_SaveCancelled = std::make_shared<std::atomic_bool>(false);
    statusBar()->showMessage(tr("Saving project…"));
    QEventLoop loop;
    QFutureWatcher<PairedSaveResult> watcher;
    connect(&watcher, &QFutureWatcher<PairedSaveResult>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(m_SavePool,
                                        [path, cancelled = m_SaveCancelled, targets = viewCheckpoint().targets]
                                        {
                                            PairedSaveResult result;
                                            try
                                            {
                                                // A file that the session does not know is replaced without a question, because a file
                                                // dialog has asked about it. That was before this puts other work there.
                                                const auto physical = physicalLocalFilePath(path);
                                                const auto before = readSourceTarget(path, physical, cancelled.get());
                                                if (targets && targets->known(SaveTarget::Native, path, before.place).empty())
                                                    targets->add(SaveTarget::Native, before);
                                                const auto record = interruptedSaveRecord(path);
                                                if (record.isEmpty()) // Another window has finished it.
                                                    result.status = PairedSaveStatus::RecoveryNotNeeded;
                                                else
                                                    result = recoverPairedDocuments(record, cancelled.get());
                                            }
                                            catch (const std::exception& error)
                                            {
                                                result.status = PairedSaveStatus::Failed;
                                                result.diagnostic = QString::fromUtf8(error.what());
                                            }
                                            return result;
                                        }));
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    const auto result = watcher.result();
    if (!window)
        return false;
    finishSaving();
    if (result.status == PairedSaveStatus::Saved || result.status == PairedSaveStatus::RecoveryNotNeeded)
        return true;
    statusBar()->showMessage(tr("Could not finish the interrupted save: %1").arg(result.diagnostic) + ' ' +
                             tr("Save your work under another name."));
    return false;
}

bool MainWindow::saveWorkspace(const QString& path, bool nameChosen)
{
    if (m_Workspace)
        return saveBoundWorkspace(path, false, false, nameChosen);
    if (m_Saving)
    {
        return false;
    }
    if (viewSourcePath().isEmpty() || !path.endsWith(".motrack", Qt::CaseInsensitive))
    {
        statusBar()->showMessage(tr("Choose a project filename ending in .motrack."));
        return false;
    }
    auto document = viewDocument();
    auto consent = std::exchange(m_SaveConsent, {});
    // Keep the synchronous result used by Save-before-close, but let the GUI paint and process worker
    // completions. User input is deferred while the owned snapshot is validated and serialized off-thread.
    const auto checkpoint = viewCheckpoint();
    bool alive = true;
    QEventLoop loop;
    connect(this, &QObject::destroyed, &loop, [&alive] { alive = false; });
    m_Saving = true;
    m_SaveCancelled = std::make_shared<std::atomic_bool>(false);
    const auto cancelled = m_SaveCancelled;
    statusBar()->showMessage(tr("Saving project…"));
    struct SaveResult
    {
        NativeSaveResult save = {};
        std::optional<SaveDestinationConflict> conflict = std::nullopt;
        std::optional<DestinationCheck> refusal = std::nullopt;
    };
    QFutureWatcher<SaveResult> watcher;
    connect(&watcher, &QFutureWatcher<SaveResult>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(
        m_SavePool,
        [path,
         cancelled,
         nameChosen,
         consent = std::move(consent),
         targets = checkpoint.targets,
         sourcePath = m_MediaProjectPath,
         document = std::move(document)]() mutable -> SaveResult
        {
            try
            {
                if (*cancelled)
                    return {};
                refreshWorkspaceMediaLocations(document, sourcePath);
                rebaseWorkspaceMedia(document, sourcePath, path);
                return {.save = writeNativeDocument(
                            path, document, cancelled.get(), {}, {.targets = targets, .consent = consent, .nameChosen = nameChosen})};
            }
            catch (const SaveDestinationError& error)
            {
                return {.conflict = error.conflict()};
            }
            catch (const ProtectedDestinationError& error)
            {
                return {.refusal = error.reason()};
            }
            catch (const std::exception&) // Also a check cancelled with the save, which refuses nothing.
            {
                return {};
            }
        }));
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    if (!alive)
    {
        return false;
    }
    finishSaving();
    const auto result = watcher.result();
    const auto outcome = m_Session.completeSave(checkpoint, path, result.save);
    if (outcome == SaveOutcome::Replaced)
    {
        return false;
    }
    if (outcome == SaveOutcome::Failed)
    {
        m_RefusedTargets = result.save.conflicts;
        m_InterruptedSave = result.conflict == SaveDestinationConflict::PendingRecovery ? path : QString{};
        statusBar()->showMessage(
            result.refusal                   ? LostDataText::refusedDestination(*result.refusal, path)
            : !result.save.conflicts.empty() ? changedTargets(result.save.conflicts, false)
            : result.conflict == SaveDestinationConflict::PendingRecovery
                ? tr("An earlier save of %1 was interrupted. Save your work under another name, or use Save to finish that one first.")
                      .arg(QFileInfo(path).fileName())
            : result.conflict == SaveDestinationConflict::Busy
                ? tr("Another save is using this destination. Wait for it to finish and retry, or save a copy elsewhere.")
                : tr("Could not save this project."));
        return false;
    }
    if (outcome == SaveOutcome::Superseded)
    {
        setWindowModified(viewModified());
        return false;
    }
    // The snapshot may have resolved media restored through a temporary alias since opening.
    // Keep those physical locations for subsequent saves and clip edits after that alias is removed.
    refreshImageMediaLocations();
    setWindowTitle(tr("%1[*] — MoTrack").arg(QFileInfo(path).fileName()));
    if (outcome == SaveOutcome::Stale)
    {
        setWindowModified(true);
        statusBar()->showMessage(tr("Project changed while saving. Save again to keep the latest edits."));
        return false;
    }
    setWindowModified(viewModified());
    statusBar()->showMessage(viewModified() ? tr("MoTrack copy saved. Save the Tracker project to keep both files current.")
                                            : tr("Project saved."));
    return true;
}

QString MainWindow::changedTargets(const std::vector<TargetConflict>& conflicts, bool paired)
{
    if (conflicts.empty())
        return {};
    QStringList text;
    for (const auto& conflict : conflicts)
    {
        const auto name = QFileInfo(conflict.path).fileName();
        switch (conflict.change)
        {
        case TargetChange::Changed:
            text.push_back(tr("%1 has changed since it was opened or last saved here.").arg(name));
            break;
        case TargetChange::Deleted:
            text.push_back(tr("%1 was deleted or moved since it was opened or last saved here.").arg(name));
            break;
        case TargetChange::Unchecked:
            text.push_back(tr("MoTrack could not check whether %1 has changed since it was opened or last saved here.").arg(name));
            break;
        }
    }
    text.push_back(paired ? tr("This save replaced no file. To keep your work, use Save Tracker project… with another name.")
                          : tr("This save replaced no file. To keep your work, save it under another name."));
    return text.join(' ');
}

void MainWindow::finishSaving()
{
    m_SaveCancelled.reset();
    m_Saving = false;
    for (auto& completion : std::exchange(m_AfterSave, {}))
    {
        // Finish save bookkeeping and its caller (including close) before applying prepared opens.
        // Another save may start first, so check the guard again when the queued callback runs.
        QTimer::singleShot(0, this, [this, completion = std::move(completion)]() mutable { completeAfterSave(std::move(completion)); });
    }
}

bool MainWindow::chooseTrackerPath()
{
    if (m_Saving)
        return false;
    if (trackerExportRefused())
    {
        statusBar()->showMessage(LostDataText::damagedExport()); // Before the file dialog: nothing would be written.
        return false;
    }
    if (m_Workspace)
        return exportTrackerFile();
    const auto checkpoint = viewCheckpoint();
    const bool archive = static_cast<bool>(viewDocument().archivePayload);
    const auto suffix = archive ? QStringLiteral("trz") : QStringLiteral("trk");
    const auto path =
        chooseSaveFile(this,
                       tr("Save Tracker project and MoTrack companion"),
                       // Tracker never writes into a .zip and exports archives as .trz (#224).
                       viewStandardSavePath().isEmpty() && isTrackerZipPath(viewSourcePath()) ? suggestedSavePath(viewSourcePath(), suffix)
                                                                                              : viewStandardSavePath(),
                       archive ? tr("Tracker archives (*.trz)") : tr("Tracker projects (*.trk)"),
                       suffix);
    if (!path || checkpoint.identity != viewCheckpoint().identity)
        return false;
    return saveTrackerWithRecoveryPrompt(*path, true);
}

void MainWindow::setTrackerExported(std::function<void(const ExportedTracker&)> exported)
{
    m_TrackerExported = std::move(exported);
}

bool MainWindow::exportTrackerFile(const QString& again)
{
    if (!m_Workspace || m_Saving)
        return false;
    if (trackerExportRefused())
    {
        statusBar()->showMessage(LostDataText::damagedExport());
        return false;
    }
    const QPointer<MainWindow> window(this); // Each dialog and each save runs an event loop, which can close the window.
    const auto identity = viewCheckpoint().identity;
    const auto gone = [&window, &identity]
    {
        return !window || window->viewCheckpoint().identity != identity;
    };
    const bool archive = static_cast<bool>(viewDocument().archivePayload);
    const auto suffix = archive ? QStringLiteral("trz") : QStringLiteral("trk");
    for (bool first = true;; first = false)
    {
        // An opened file is never replaced, so a free name is offered.
        const auto path = first && !again.isEmpty()
                              ? std::optional(again)
                              : chooseSaveFile(this,
                                               tr("Save Tracker project"),
                                               suggestedSavePath(viewSourcePath(), suffix),
                                               archive ? tr("Tracker archives (*.trz)") : tr("Tracker projects (*.trk)"),
                                               suffix);
        if (!path || gone())
            return false;
        // Taken before the write, so an edit during it counts as a change that the file does not have.
        const auto revisions = [this]
        {
            QHash<QUuid, std::uint64_t> all;
            auto& session = m_Workspace->session();
            for (const auto document : session.sourceDocuments(session.sourceId(m_WorkspaceDocument)))
                all.insert(document, session.history(document).revision());
            return all;
        };
        std::vector<TargetConflict> consent;
        auto written = revisions();
        auto result = writeBoundTracker(*path, {});
        bool otherName = false;
        while (result && result->status == TrackerSaveStatus::Conflict)
        {
            const auto choice = askAboutChangedFiles(result->conflicts);
            if (gone())
                return false;
            otherName = choice == QMessageBox::Save;
            if (choice != QMessageBox::Yes && choice != QMessageBox::Retry)
                break;
            consent = choice == QMessageBox::Yes ? result->conflicts : std::vector<TargetConflict>{};
            written = revisions();
            result = writeBoundTracker(*path, consent);
        }
        if (otherName)
            continue;
        if (!result || gone())
            return false;
        const auto name = QFileInfo(*path).fileName();
        QString refusal;
        switch (result->status)
        {
        case TrackerSaveStatus::Saved:
            if (m_TrackerExported)
                m_TrackerExported({.path = result->path, .revisions = written});
            statusBar()->showMessage(
                trackerSavedMessage(result->nativeBeside.isEmpty()
                                        ? tr("%1 saved for Tracker. Your MoTrack project is not changed.").arg(name)
                                        : tr("%1 saved for Tracker. %2 is next to it, so MoTrack asks which one to open when you open %1.")
                                              .arg(name, QFileInfo(result->nativeBeside).fileName())));
            return true;
        case TrackerSaveStatus::Conflict: // The user cancelled the question.
        case TrackerSaveStatus::Cancelled:
            statusBar()->showMessage(tr("Save canceled. Existing files were kept."));
            return false;
        case TrackerSaveStatus::Damaged:
            statusBar()->showMessage(LostDataText::damagedExport());
            return false;
        case TrackerSaveStatus::Busy:
            statusBar()->showMessage(
                tr("Another save is using this destination. Wait for it to finish and retry, or save a copy elsewhere."));
            return false;
        case TrackerSaveStatus::Failed:
            statusBar()->showMessage(tr("Could not save the Tracker project: %1").arg(result->diagnostic));
            return false;
        case TrackerSaveStatus::Original:
            refusal = tr("%1 was opened in MoTrack, and MoTrack never changes a Tracker file that you open.").arg(name);
            break;
        case TrackerSaveStatus::PossiblyOriginal:
            refusal = tr("MoTrack cannot check whether %1 is a file that you opened, so it does not replace it.").arg(name);
            break;
        case TrackerSaveStatus::SessionFile:
            refusal = tr("An open project is saved in %1.").arg(name);
            break;
        case TrackerSaveStatus::PendingRecovery:
            refusal = tr("%1 belongs to a save that was interrupted and is not finished.").arg(name);
            break;
        case TrackerSaveStatus::Protected:
            refusal = LostDataText::refusedDestination(result->refusal.value_or(DestinationCheck::Protected), *path);
            break;
        }
        const auto again = askSaveQuestion(this,
                                           tr("Choose another name"),
                                           refusal + ' ' + tr("Save the Tracker file under another name."),
                                           QMessageBox::Save | QMessageBox::Cancel,
                                           QMessageBox::Save,
                                           "trackerNameQuestion",
                                           {{QMessageBox::Save, tr("Save as…")}});
        if (again != QMessageBox::Save || gone())
            return false;
    }
}

bool MainWindow::saveTrackerWithRecoveryPrompt(const QString& path, bool nameChosen)
{
    if (m_Saving)
        return false;
    if (trackerExportRefused())
    {
        // Before any question about the files: none of them would be written.
        statusBar()->showMessage(LostDataText::damagedExport());
        return false;
    }
    // Ordinary Save passes a session member; the dialog's event loop can replace that session.
    const auto destination = path; // NOLINT(performance-unnecessary-copy-initialization)
    const auto checkpoint = viewCheckpoint();
    const QFileInfo target(destination);
    const auto companion = target.absoluteDir().filePath(target.completeBaseName() + ".motrack");
    if (QFileInfo::exists(companion) && companion != viewNativeSavePath() &&
        askSaveQuestion(this,
                        tr("Replace MoTrack companion?"),
                        tr("This also replaces the existing MoTrack file:\n%1").arg(companion),
                        QMessageBox::Yes | QMessageBox::Cancel,
                        QMessageBox::Cancel) != QMessageBox::Yes)
        return false;
    if (checkpoint.identity != viewCheckpoint().identity)
        return false;
    const bool recovery = !viewRecoveryPath().isEmpty();
    if (recovery)
    {
        // Saving over somebody else's work needs a question that says so. With another name, both are kept.
        const auto replaced = checkpoint.othersSave ? replacedNames(*checkpoint.othersSave, destination) : QStringList{};
        const auto text = replaced.isEmpty()
                              ? tr("Recover the saved files, then save your current edits to both project files?")
                              : tr("Another window or an earlier session left an interrupted save of %1. Finishing it restores that "
                                   "work, and saving then replaces it with your current edits. To keep both, cancel and use Save "
                                   "as… with another name.")
                                    .arg(QLocale().createSeparatedList(replaced));
        if (askSaveQuestion(this,
                            tr("Finish interrupted save?"),
                            text,
                            QMessageBox::Yes | QMessageBox::Cancel,
                            replaced.isEmpty() ? QMessageBox::Yes : QMessageBox::Cancel) != QMessageBox::Yes)
            return false;
    }
    const auto current = viewCheckpoint();
    if (checkpoint.identity != current.identity || checkpoint.recoveryTransactions != current.recoveryTransactions)
        return false;
    // A repeated save must not finish another interrupted save, which nobody asked about.
    return saveOrAsk(true,
                     [this, destination, recovery, nameChosen, agreed = current.recoveryTransactions]
                     {
                         const bool sameSave = viewCheckpoint().recoveryTransactions == agreed;
                         return saveTrackerProject(destination, recovery && sameSave, nameChosen);
                     });
}

bool MainWindow::saveTrackerProject(const QString& path, bool recoverPending, bool nameChosen)
{
    if (m_Workspace)
        return saveBoundWorkspace(path, true, recoverPending, nameChosen);
    if (m_Saving)
        return false;
    const auto suffix = viewDocument().archivePayload ? QStringLiteral(".trz") : QStringLiteral(".trk");
    if (viewSourcePath().isEmpty() || !viewDocument().project.baseline() || !path.endsWith(suffix, Qt::CaseInsensitive))
    {
        statusBar()->showMessage(tr("Choose a %1 filename for an imported Tracker project.").arg(suffix));
        return false;
    }
    const auto pending = viewRecoveryPath();
    if (!pending.isEmpty() && !recoverPending)
    {
        statusBar()->showMessage(tr("Finish the interrupted save before saving this project again."));
        return false;
    }
    struct WorkResult
    {
        std::optional<PairedSaveResult> recovery;
        std::optional<PairedSaveResult> saved;
    };
    auto checkpoint = viewCheckpoint();
    auto consent = std::exchange(m_SaveConsent, {});
    m_SaveCancelled = std::make_shared<std::atomic_bool>(false);
    const auto cancelled = m_SaveCancelled;
    bool alive = true;
    QEventLoop loop;
    connect(this, &QObject::destroyed, &loop, [&alive] { alive = false; });
    m_Saving = true;
    auto* progress = new QDialog(this);
    progress->setObjectName("pairedSaveProgress");
    progress->setWindowTitle(tr("Saving project files"));
    progress->setWindowModality(Qt::WindowModal);
    auto* layout = new QVBoxLayout(progress);
    auto* label = new QLabel(tr("Saving the Tracker file and MoTrack companion…"), progress);
    auto* cancel = new QPushButton(tr("Cancel"), progress);
    cancel->setObjectName("cancelPairedSave");
    layout->addWidget(label);
    layout->addWidget(cancel);
    const auto cancelSave = [progress, cancelled, label, cancel]
    {
        *cancelled = true;
        label->setText(tr("Canceling save…"));
        cancel->setEnabled(false);
        progress->show();
    };
    // The dialog owns both connections; its parent owns the dialog. No callback outlives its widgets.
    connect(cancel, &QPushButton::clicked, progress, cancelSave);
    connect(progress, &QDialog::rejected, progress, cancelSave);
    progress->show();
    QFutureWatcher<WorkResult> watcher;
    connect(&watcher, &QFutureWatcher<WorkResult>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(
        m_SavePool,
        [path,
         pending,
         cancelled,
         nameChosen,
         consent = std::move(consent),
         expectedTransaction = checkpoint.recoveryTransactions.value(pending),
         targets = checkpoint.targets,
         sourcePath = m_MediaProjectPath,
         document = viewDocument()]
        {
            WorkResult result;
            if (!pending.isEmpty())
            {
                result.recovery =
                    recoverPairedDocuments(pending, cancelled.get(), {}, expectedTransaction, {.targets = targets, .standardPath = path});
                if (result.recovery->status != PairedSaveStatus::Saved && result.recovery->status != PairedSaveStatus::RecoveryNotNeeded)
                    return result;
            }
            result.saved = writePairedDocuments(
                path, document, sourcePath, cancelled.get(), {}, {.targets = targets, .consent = consent, .nameChosen = nameChosen});
            return result;
        }));
    // The modal progress window permits cancellation while ordinary document input stays blocked.
    // Programmatic edits and prepared opens still obey revision checks and the save completion queue.
    loop.exec();
    if (!alive)
        return false;
    delete progress;
    finishSaving();
    const auto result = watcher.result();
    if (result.recovery)
    {
        const auto beforeRecovery = viewCheckpoint();
        const auto outcome = m_Session.completePairedRecovery(checkpoint, pending, *result.recovery);
        if (outcome == SaveOutcome::Replaced)
            return false;
        if (outcome != SaveOutcome::Recovered)
        {
            setWindowModified(viewModified());
            statusBar()->showMessage(tr("Could not finish the interrupted save: %1").arg(result.recovery->diagnostic));
            return false;
        }
        // This one serialized worker saved its snapshot after recovery. Carry only this recovery's
        // invalidation forward; preserve its original edit revision and any earlier invalidations.
        const auto afterRecovery = viewCheckpoint();
        checkpoint.nativeInvalidation += afterRecovery.nativeInvalidation - beforeRecovery.nativeInvalidation;
        checkpoint.trackerInvalidation += afterRecovery.trackerInvalidation - beforeRecovery.trackerInvalidation;
    }
    if (!result.saved)
        return false;
    const auto& saved = *result.saved;
    const auto outcome = m_Session.completePairedSave(checkpoint, saved);
    if (outcome == SaveOutcome::Replaced)
        return false;
    refreshImageMediaLocations();
    setWindowModified(viewModified());
    if (outcome == SaveOutcome::Partial)
    {
        statusBar()->showMessage(saved.standardCurrent && saved.nativeCurrent ? tr("Both files were saved. Recovery cleanup remains.")
                                 : saved.standardCurrent ? tr("Tracker file saved. The MoTrack companion needs recovery.")
                                                         : tr("An interrupted save needs recovery before continuing."));
        return false;
    }
    if (outcome == SaveOutcome::Failed)
    {
        m_RefusedTargets = saved.conflicts;
        const auto refusal = LostDataText::pairedRefusal(saved);
        statusBar()->showMessage(saved.status == PairedSaveStatus::Cancelled
                                     ? (result.recovery && result.recovery->status == PairedSaveStatus::Saved
                                            ? tr("Interrupted save recovered. Saving the current edits was canceled.")
                                            : tr("Save canceled. Existing files were kept."))
                                 : !refusal.isEmpty()       ? refusal
                                 : !saved.conflicts.empty() ? changedTargets(saved.conflicts, true)
                                                            : tr("Could not save the Tracker project: %1").arg(saved.diagnostic));
        return false;
    }
    setWindowTitle(tr("%1[*] — MoTrack").arg(QFileInfo(saved.standardPath).fileName()));
    if (outcome == SaveOutcome::Stale)
    {
        statusBar()->showMessage(tr("Project changed while saving. Save again to keep the latest edits."));
        return false;
    }
    statusBar()->showMessage(trackerSavedMessage(tr("Tracker project and MoTrack companion saved.")));
    return true;
}

bool MainWindow::chooseArchivePath()
{
    if (m_Saving)
        return false;
    if (trackerExportRefused())
    {
        statusBar()->showMessage(LostDataText::damagedExport()); // Before the file dialog: nothing would be written.
        return false;
    }
    const auto checkpoint = viewCheckpoint();
    const auto path = chooseSaveFile(this, tr("Export portable archive"), {}, tr("Tracker archives (*.trz)"), "trz");
    if (!path || checkpoint.identity != viewCheckpoint().identity)
        return false;
    return exportTrackerArchive(*path);
}

bool MainWindow::exportTrackerArchive(const QString& path)
{
    if (m_Saving)
        return false;
    if (!isLinkedMediaDocument(viewDocument()) || !path.endsWith(".trz", Qt::CaseInsensitive))
    {
        statusBar()->showMessage(tr("Choose a .trz filename for an imported image or indexed MOV project."));
        return false;
    }
    struct ExportResult
    {
        bool saved = false;
        QString diagnostic;
        std::optional<SaveDestinationConflict> conflict = std::nullopt;
        std::optional<DestinationCheck> refusal = std::nullopt; ///< Translated on the GUI thread.
        bool damaged = false;
    };
    const auto workspace = m_Workspace;
    auto request = workspace ? workspace->session().beginSave(m_WorkspaceDocument) : std::optional<WorkspaceSaveRequest>{};
    if (workspace && !request)
    {
        statusBar()->showMessage(tr("The workspace already has two pending saves. Wait for one to finish."));
        return false;
    }
    WorkspaceDocument document;
    if (request)
        document = std::move(std::get<WorkspaceDocumentSnapshot>(request->snapshot).document);
    else
        document = viewDocument();
    const auto checkpoint = viewCheckpoint();
    m_SaveCancelled = request ? request->operation.cancelled : std::make_shared<std::atomic_bool>(false);
    const auto cancelled = m_SaveCancelled;
    bool alive = true;
    QEventLoop loop;
    connect(this, &QObject::destroyed, &loop, [&alive] { alive = false; });
    m_Saving = true;
    auto* progress = new QDialog(this);
    progress->setObjectName("imageArchiveProgress");
    progress->setWindowTitle(tr("Exporting portable archive"));
    progress->setWindowModality(Qt::WindowModal);
    auto* layout = new QVBoxLayout(progress);
    auto* label = new QLabel(tr("Copying the experiment and its media…"), progress);
    auto* cancel = new QPushButton(tr("Cancel"), progress);
    cancel->setObjectName("cancelImageArchiveExport");
    layout->addWidget(label);
    layout->addWidget(cancel);
    const auto cancelExport = [progress, cancelled, label, cancel]
    {
        *cancelled = true;
        label->setText(tr("Canceling export…"));
        cancel->setEnabled(false);
        progress->show();
    };
    connect(cancel, &QPushButton::clicked, progress, cancelExport);
    connect(progress, &QDialog::rejected, progress, cancelExport);
    progress->show();
    QFutureWatcher<ExportResult> watcher;
    connect(&watcher, &QFutureWatcher<ExportResult>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(m_SavePool,
                                        [path, cancelled, source = m_MediaProjectPath, document = std::move(document)]
                                        {
                                            try
                                            {
                                                if (document.movie)
                                                    writeTrackerMoviePackageCopy(path, document, source, cancelled.get());
                                                else
                                                    writeTrackerImagePackageCopy(path, document, source, cancelled.get());
                                                return ExportResult{.saved = true, .diagnostic = {}};
                                            }
                                            catch (const SaveDestinationError& error)
                                            {
                                                return ExportResult{.diagnostic = {}, .conflict = error.conflict()};
                                            }
                                            catch (const ProtectedDestinationError& error)
                                            {
                                                return ExportResult{.diagnostic = {}, .refusal = error.reason()};
                                            }
                                            catch (const DamagedProjectExportError&)
                                            {
                                                return ExportResult{.diagnostic = {}, .damaged = true};
                                            }
                                            catch (const std::exception& error)
                                            {
                                                return ExportResult{.saved = false, .diagnostic = QString::fromUtf8(error.what())};
                                            }
                                        }));
    loop.exec();
    const bool wasCancelled = cancelled->load();
    if (workspace && request)
        (void)workspace->session().completeSave(*request, {}, {}); // A copy never advances source save checkpoints.
    if (!alive)
        return false;
    delete progress;
    finishSaving();
    const auto current = viewCheckpoint();
    if (checkpoint.identity != current.identity)
        return false;
    const auto result = watcher.result();
    if (!result.saved)
    {
        statusBar()->showMessage(
            wasCancelled     ? tr("Export canceled. Existing files were kept.")
            : result.damaged ? LostDataText::damagedExport()
            : result.refusal ? LostDataText::refusedDestination(*result.refusal, path)
            : result.conflict == SaveDestinationConflict::PendingRecovery
                ? tr("%1 belongs to a save that was interrupted and is not finished.").arg(QFileInfo(path).fileName()) + ' ' +
                      tr("Save the Tracker file under another name.")
            : result.conflict == SaveDestinationConflict::Busy
                ? tr("Another save is using this destination. Wait for it to finish and retry, or save a copy elsewhere.")
                : tr("Could not export the Tracker archive: %1").arg(result.diagnostic));
        return false;
    }
    // Export is a separate copy: it never advances save checkpoints, changes the title or adopts a path.
    statusBar()->showMessage(checkpoint.revision == current.revision ? tr("Portable Tracker archive exported.")
                                                                     : tr("Archive exported. The project changed during export."));
    return true;
}

bool MainWindow::saveMeasurements(const QString& path)
{
    // A withheld track has no measurements to export (UnknownState::withheld); the file cannot say so, so the window does.
    const auto rows = model::trackRows(viewDocument().project);
    return saveCsv(
        path, measurementsCsv(viewDocument().project), static_cast<int>(std::ranges::count_if(rows, &model::TrackRow::withheld)));
}

bool MainWindow::saveCsv(const QString& path, const std::string& csv, int withheld)
{
    // Like the other saves, so that an open that finishes meanwhile waits (completeAfterSave).
    if (m_Saving)
        return false;
    m_Saving = true;
    struct Result
    {
        bool saved = false;
        std::optional<DestinationCheck> refusal = std::nullopt;
    };
    // On the save worker: checking a destination can read a whole file (checkDestination).
    bool alive = true;
    QEventLoop loop;
    connect(this, &QObject::destroyed, &loop, [&alive] { alive = false; });
    QFutureWatcher<Result> watcher;
    connect(&watcher, &QFutureWatcher<Result>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(m_SavePool,
                                        [path, csv]() -> Result
                                        {
                                            try
                                            {
                                                // Refuse before writing anything, then hold the permit while replacing.
                                                requireUnprotectedDestination(path);
                                                QSaveFile file(path);
                                                const auto size = static_cast<qint64>(csv.size());
                                                if (!file.open(QIODevice::WriteOnly) || file.write(csv.data(), size) != size)
                                                    return {};
                                                const ReplacementPermit permit(path);
                                                return {.saved = file.commit()};
                                            }
                                            catch (const ProtectedDestinationError& error)
                                            {
                                                return {.refusal = error.reason()};
                                            }
                                            catch (const std::exception&)
                                            {
                                                return {};
                                            }
                                        }));
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    if (!alive)
        return false;
    finishSaving();
    const auto result = watcher.result();
    if (!result.saved)
    {
        statusBar()->showMessage(result.refusal ? LostDataText::refusedDestination(*result.refusal, path)
                                                : tr("Could not save the measurements."));
        return false;
    }
    if (withheld > 0)
        statusBar()->showMessage(tr("Measurements exported. %n track(s) with lost data were not included.", nullptr, withheld));
    else
        statusBar()->showMessage(tr("Measurements exported."));
    return true;
}

void MainWindow::displayMarks()
{
    const auto& document = viewDocument().project;
    const auto& calibration = this->calibration();
    const auto locale = dataDisplayLocale();
    m_Marks->setRowCount(0);
    for (const auto* track : listedStates<model::PointMassState>(document))
    {
        const auto name = QString::fromStdString(model::loadedName(track->name));
        track->marks.forEach(
            [&](std::int32_t frame, const model::FrameElement<model::Mark>& mark)
            {
                const auto row = m_Marks->rowCount();
                m_Marks->insertRow(row);
                m_Marks->setItem(row, 0, new QTableWidgetItem(name));
                m_Marks->setItem(row, 1, new QTableWidgetItem(locale.toString(frame)));
                m_Marks->setItem(row, 2, new QTableWidgetItem(locale.toString(mark.value.x, 'g', 12)));
                m_Marks->setItem(row, 3, new QTableWidgetItem(locale.toString(mark.value.y, 'g', 12)));
                if (const auto world = calibration ? calibration->world(frame, mark.value.x, mark.value.y) : std::nullopt)
                {
                    m_Marks->setItem(row, 4, new QTableWidgetItem(locale.toString(world->x, 'g', 12)));
                    m_Marks->setItem(row, 5, new QTableWidgetItem(locale.toString(world->y, 'g', 12)));
                }
            });
    }
}

void MainWindow::displayStep(int step)
{
    cancelVectorMark();
    if (m_AutoTrackMatch)
    {
        stopAutoTracking();
    }
    m_PlayTimer.stop();
    m_AutoTrackTimer.stop();
    m_Play->setEnabled(m_StepSlider->maximum() > 0);
    m_StepSlider->setEnabled(m_StepSlider->maximum() > 0);
    m_Previous->setEnabled(step > 0);
    m_Next->setEnabled(step < m_StepSlider->maximum());
    if (const auto frame = m_Sequence ? m_Sequence->readStep(step) : std::nullopt)
    {
        displayFrame(*frame, tr("This image frame could not be opened."));
    }
    else if (!m_MoviePath.isEmpty())
    {
        const auto clip = model::clipTimeline(viewDocument().project);
        const auto number = clip.firstFrame + static_cast<std::int64_t>(step) * clip.stepSize;
        if (std::in_range<int>(number))
        {
            requestMovieFrame(static_cast<int>(number));
        }
        else
        {
            setPlaying(false);
            stopAutoTracking(tr("AutoTracker stopped because this frame could not be opened."));
            m_FrameLabel->clear();
            m_Video->display({}, {}, tr("This video frame could not be decoded."));
        }
    }
    else
    {
        m_FrameLabel->clear();
        m_Plot->selectFrame(std::nullopt);
    }
}

void MainWindow::displayFrame(const ImageFrame& frame, const QString& failureMessage, bool advanceTracking)
{
    if (!m_DisplayedFrame || m_DisplayedFrame->number != frame.number)
    {
        cancelMeasurement();
        m_Calibrate->setChecked(false);
        m_EditAxes->setChecked(false);
    }
    m_DisplayedFrame = frame;
    m_Inspector->showFrame(frame.number);
    m_Calibrate->setEnabled(!frame.image.isNull());
    m_EditAxes->setEnabled(!frame.image.isNull());
    m_MeasureDistance->setEnabled(!frame.image.isNull());
    m_MeasureAngle->setEnabled(!frame.image.isNull());
    refreshAxesOverlay();
    m_Plot->selectFrame(frame.number);
    const auto label = tr("Frame %1").arg(dataDisplayLocale().toString(frame.number));
    m_FrameLabel->setText(label);
    QList<QPointF> points;
    const auto& document = viewDocument().project;
    for (const auto* track : listedStates<model::PointMassState>(document))
    {
        if (const auto* mark = track->marks.find(frame.number))
        {
            points.emplaceBack(mark->value.x, mark->value.y);
        }
    }
    QList<QLineF> vectors;
    for (const auto* track : listedStates<model::VectorState>(document))
    {
        if (const auto* sample = track->samples.find(frame.number))
        {
            const auto& vector = sample->value;
            vectors.emplaceBack(vector.xTail, vector.yTail, vector.xTail + vector.xComponent, vector.yTail + vector.yComponent);
        }
    }
    m_Video->display(frame.image, std::move(points), frame.image.isNull() ? failureMessage : label, std::move(vectors));
    if (m_Playing && (frame.image.isNull() || m_StepSlider->value() == m_StepSlider->maximum()))
    {
        setPlaying(false);
    }
    schedulePlayback();
    updateAutoTrackerAction();
    updatePointMassActions();
    if (advanceTracking)
        autoTrackFrame(frame);
}

void MainWindow::setPlaying(bool playing)
{
    if (m_Workspace)
    {
        if (m_PlaybackJob)
            (void)m_Workspace->session().finishJob(*m_PlaybackJob);
        m_PlaybackJob =
            playing ? std::optional(m_Workspace->session().beginJob(m_WorkspaceDocument, WorkspaceJob::Playback)) : std::nullopt;
    }
    m_Playing = playing;
    m_PlayTimer.stop();
    m_Play->setIcon(style()->standardIcon(playing ? QStyle::SP_MediaPause : QStyle::SP_MediaPlay));
    m_Play->setAccessibleName(playing ? tr("Pause") : tr("Play"));
    m_Play->setToolTip(m_Play->accessibleName());
}

void MainWindow::updateAutoTrackerAction()
{
    m_AutoTracker->setEnabled(m_AutoTrack.has_value() ||
                              (selectedActions().autoTrack && m_DisplayedFrame && !m_DisplayedFrame->image.isNull() &&
                               m_StepSlider->value() < m_StepSlider->maximum()));
}

void MainWindow::startAutoTracking()
{
    const auto key = m_Tracks->current();
    const auto* track = requireTrack(key, &TrackActions::autoTrack);
    const auto* mass = track != nullptr ? std::get_if<model::PointMassState>(track->value.get()) : nullptr;
    if (mass == nullptr || !key || !m_DisplayedFrame || m_StepSlider->value() >= m_StepSlider->maximum())
    {
        stopAutoTracking();
        return;
    }
    const auto& frame = *m_DisplayedFrame;
    const auto* found = mass->marks.find(frame.number);
    const auto mark = found != nullptr ? std::optional(found->value) : std::nullopt;
    if (!mark || mark->x < 0.0 || mark->x >= frame.image.width() || mark->y < 0.0 || mark->y >= frame.image.height())
    {
        stopAutoTracking(tr("Mark a point mass on this frame to start AutoTracker."));
        return;
    }
    const auto center = QPointF(mark->x, mark->y).toPoint();
    const auto pattern = TemplateTracker::fromImage(frame.image, center);
    if (!pattern)
    {
        stopAutoTracking(tr("Choose a textured point away from the edge of the image."));
        return;
    }
    m_AutoTrack = AutoTrackSession{.pattern = *pattern, .track = *key, .lastFrame = frame.number, .predicted = center};
    if (m_Workspace)
        m_TrackingJob = m_Workspace->session().beginJob(m_WorkspaceDocument, WorkspaceJob::AutoTrack);
    cancelMeasurement();
    setPlaying(false);
    m_Calibrate->setChecked(false);
    m_EditAxes->setChecked(false);
    statusBar()->showMessage(tr("AutoTracker is following the selected point mass."));
    m_AutoTrackTimer.start(0);
}

void MainWindow::stopAutoTracking(const QString& message)
{
    if (m_Workspace && m_TrackingJob)
        (void)m_Workspace->session().finishJob(*m_TrackingJob);
    m_TrackingJob.reset();
    m_AutoTrackTimer.stop();
    if (auto* pending = std::exchange(m_AutoTrackMatch, nullptr))
    {
        pending->deleteLater();
    }
    m_AutoTrack.reset();
    const QSignalBlocker blocker(m_AutoTracker);
    m_AutoTracker->setChecked(false);
    updateAutoTrackerAction();
    if (!message.isEmpty())
    {
        statusBar()->showMessage(message);
    }
}

void MainWindow::autoTrackFrame(const ImageFrame& frame)
{
    if (!m_AutoTrack || m_AutoTrack->lastFrame == frame.number)
    {
        return;
    }
    auto& session = *m_AutoTrack;
    if (frame.image.isNull() || frame.number - session.lastFrame != model::clipTimeline(viewDocument().project).stepSize)
    {
        stopAutoTracking(tr("AutoTracker stopped because the next clip frame was unavailable."));
        return;
    }
    const auto* track = trackOf(session.track);
    if (track == nullptr)
    {
        stopAutoTracking(tr("AutoTracker stopped because its track is no longer in this experiment."));
        return;
    }
    if (!std::holds_alternative<std::monostate>(frameValue(*track, frame.number)))
    {
        stopAutoTracking(tr("AutoTracker stopped at an existing mark."));
        return;
    }
    auto* match = new QFutureWatcher<std::optional<QPoint>>(this);
    m_AutoTrackMatch = match;
    connect(match,
            &QFutureWatcher<std::optional<QPoint>>::finished,
            this,
            [this, match, number = frame.number]
            {
                if (m_AutoTrackMatch == match)
                {
                    m_AutoTrackMatch = nullptr;
                    match->deleteLater();
                    if (m_Workspace && (!m_TrackingJob || !m_Workspace->session().accepts(*m_TrackingJob)))
                    {
                        stopAutoTracking();
                        return;
                    }
                    applyAutoTrackMatch(number, match->result());
                }
            });
    match->setFuture(QtConcurrent::run(&m_Services->analysisPool(),
                                       [pattern = session.pattern, image = frame.image, predicted = session.predicted]
                                       { return pattern.find(image, predicted); }));
}

void MainWindow::applyAutoTrackMatch(int frame, const std::optional<QPoint>& point)
{
    if (!m_AutoTrack)
    {
        return;
    }
    if (!point)
    {
        stopAutoTracking(tr("AutoTracker could not find a reliable match. Mark this frame to continue."));
        return;
    }
    // The match belongs to the run's own track and to a frame that had no mark, whatever happened while it was found.
    const auto key = m_AutoTrack->track;
    const bool live = trackOf(key) != nullptr;
    const model::FrameElement<model::Mark> mark{.value = {.x = static_cast<double>(point->x()), .y = static_cast<double>(point->y())}};
    const auto command = live ? frameEdit(liveProject(), key.track, frame, {}, mark)
                              : std::unexpected(model::CommandError{.code = model::CommandErrorCode::UnknownObject});
    const auto marked = command ? viewHistory().apply(liveProject(), *command) : std::unexpected(command.error());
    if (!marked)
    {
        stopAutoTracking();
        refreshEditViews();
        statusBar()->showMessage(!live ? tr("AutoTracker stopped because its track is no longer in this experiment.")
                                 : marked.error().code == model::CommandErrorCode::StaleValue
                                     ? tr("AutoTracker stopped at an existing mark.")
                                     : refusalText(marked.error()));
        return;
    }
    if (m_AutoTrack)
    {
        m_AutoTrack->lastFrame = frame;
        m_AutoTrack->predicted = *point;
    }
    refreshEditViews();
    if (!m_AutoTrack)
    {
        return; // The refresh selected another track, which stops the run.
    }
    if (m_StepSlider->value() == m_StepSlider->maximum())
    {
        stopAutoTracking(tr("AutoTracker reached the end of the clip."));
    }
    else
    {
        m_AutoTrackTimer.start(0);
    }
}

void MainWindow::schedulePlayback()
{
    if (!m_Playing || !m_DisplayedFrame || m_DisplayedFrame->image.isNull() || m_StepSlider->value() >= m_StepSlider->maximum())
    {
        return;
    }
    const auto frame = static_cast<std::size_t>(m_DisplayedFrame->number);
    const auto clip = model::clipTimeline(viewDocument().project);
    const auto next = frame + static_cast<std::size_t>(clip.stepSize);
    const auto delayMs = next < viewDocument().movieFrameTimes.size()
                             ? 1000.0 * (viewDocument().movieFrameTimes.at(next) - viewDocument().movieFrameTimes.at(frame))
                             : clip.frameDurationMs.value_or(40.0) * clip.stepSize;
    m_PlayTimer.start(static_cast<int>(std::lround(std::clamp(delayMs, 1.0, 60'000.0))));
}

void MainWindow::requestMovieFrame(int frame)
{
    const auto generation = ++m_RequestGeneration;
    cancelMeasurement();
    m_DisplayedFrame.reset();
    updateAutoTrackerAction();
    updatePointMassActions();
    m_Calibrate->setChecked(false);
    m_Calibrate->setEnabled(false);
    m_EditAxes->setChecked(false);
    m_EditAxes->setEnabled(false);
    m_MeasureDistance->setEnabled(false);
    m_MeasureAngle->setEnabled(false);
    m_Plot->selectFrame(frame);
    m_FrameLabel->setText(tr("Frame %1").arg(dataDisplayLocale().toString(frame)));
    if (!m_Playing)
    {
        m_Video->display({}, {}, tr("Decoding frame…"));
    }
    const auto& presentationTimes = m_MovieTimeline ? m_MovieTimeline->presentationTimes : m_MoviePresentationTimes;
    const bool hasTimestamp = frame >= 0 && std::cmp_less(frame, presentationTimes.size());
    MovieFrameRequest request{.token = {},
                              .media = m_MediaGeneration,
                              .path = m_MoviePath,
                              .frame = frame,
                              .sequence = generation,
                              .orientation = viewDocument().useDisplayOrientation ? VideoOrientation::Display : VideoOrientation::Encoded,
                              .timestamp =
                                  hasTimestamp ? std::optional{presentationTimes.at(static_cast<std::size_t>(frame))} : std::nullopt,
                              .archive = viewDocument().archivePayload};
    request.token = m_Workspace ? m_Workspace->session().beginJob(m_WorkspaceDocument, WorkspaceJob::Frame)
                                : WorkspaceJobToken{.document = m_FrameDocument,
                                                    .kind = WorkspaceJob::Frame,
                                                    .cancelled = std::make_shared<std::atomic_bool>(false)};
    m_Services->requestFrame(request);
}

} // namespace motrack
