#pragma once

#include "document_session.hpp"
#include "image_sequence.hpp"
#include "inspector/field_editors.hpp"
#include "legacy_project.hpp"
#include "missing_data.hpp"
#include "model/calibration_view.hpp"
#include "template_tracker.hpp"
#include "track_edits.hpp"
#include "track_list_model.hpp"
#include "track_selection.hpp"
#include "tracker_archive.hpp"
#include "video_reader.hpp"
#include "workspace_context.hpp"
#include "workspace_services.hpp"

#include <QCoreApplication>
#include <QFutureWatcher>
#include <QHash>
#include <QMainWindow>
#include <QMessageBox>
#include <QPointF>
#include <QTimer>

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class QLabel;
class QAction;
class QCloseEvent;
class QCheckBox;
class QDockWidget;
class QComboBox;
class QListView;
class QPoint;
class QSlider;
class QTableWidget;
class QToolButton;
class QThreadPool;

namespace motrack
{

class VideoCanvas;
class PositionPlot;
class InspectorPanel;

class MainWindow final : public QMainWindow
{
    Q_DECLARE_TR_FUNCTIONS(MainWindow)

  public:
    explicit MainWindow(std::shared_ptr<WorkspaceServices> services = {});
    /// Bind a prepared retained record. Opening/replacing sources belongs to the workspace shell.
    MainWindow(std::shared_ptr<WorkspaceContext> workspace, QUuid document);
    ~MainWindow() override;
    bool loadProject(const QString& path);
    void openProject(const QString& path);
    void openMovie(const QString& path);
    bool openImageSequence(const QStringList& paths, double frameRate);
    bool saveMeasurements(const QString& path);
    /// `nameChosen`: the user has just chosen `path` in a file dialog (SaveExpectation::nameChosen).
    bool saveWorkspace(const QString& path, bool nameChosen = false);
    /// Normal Save action, including whole-source paired saving and recovery prompts in a workspace.
    bool saveCurrentWorkspace();
    /// Commits text typed in the inspector that shows no problem, before a command that reads the document.
    void commitTypedInput();
    bool saveTrackerProject(const QString& path, bool recoverPending = false, bool nameChosen = false);
    /// Save Tracker project… in a workspace: asks for a name and writes only the Tracker file (#469). The project stays as
    /// it is, with its unsaved changes. Asks again after a name that it cannot use. `again`: write this file, which the
    /// project wrote before, without asking for a name.
    bool exportTrackerFile(const QString& again = {});
    /// A Tracker file that exportTrackerFile wrote, and the revision of each experiment in it.
    struct ExportedTracker
    {
        QString path;
        QHash<QUuid, std::uint64_t> revisions;
    };
    /// `last`: the file that the project wrote last, if it is still there.
    void setTrackerExported(std::function<void(const ExportedTracker&)> exported, std::function<QString()> last);
    bool exportTrackerArchive(const QString& path);
    /// Shared services outlive every borrowing view; default construction creates one workspace owner.
    [[nodiscard]] WorkspaceServices& executionServices();

  protected:
    void closeEvent(QCloseEvent* event) override;

  private:
    [[nodiscard]] const WorkspaceDocument& viewDocument() const;
    /// The live typed document, changed only through `viewHistory()`.
    [[nodiscard]] model::TrackerDocument& liveProject();
    [[nodiscard]] TrackEdits& viewHistory();
    /// The document and assignment that the editor shows now. A deferred action keeps the one it started on.
    [[nodiscard]] DocumentKey documentKey();
    /// The live track that a key names, borrowed until the document changes. Null when the key belongs to another
    /// document or assignment, whatever track has its identity there, or when the track is gone.
    [[nodiscard]] const model::ObjectSlot* trackOf(const TrackKey& key);
    /// What the selected track allows: nothing without one.
    [[nodiscard]] TrackActions selectedActions();
    /// The track that a key names when it allows `action`. Otherwise null, with the reason in the status bar: no track
    /// is selected, the track is gone or it cannot be edited.
    [[nodiscard]] const model::ObjectSlot* requireTrack(const std::optional<TrackKey>& key, bool TrackActions::* action);
    /// Why a command was refused, for the user. Never the command's own text, which is not translated.
    [[nodiscard]] static QString refusalText(const model::CommandError& error);
    /// Why a track may not be renamed to @p name, naming the rule it breaks (#401).
    [[nodiscard]] static QString trackNameRefusalText(std::string_view name);
    /// What the status bar says when an action's document, track or value has changed since the action started.
    [[nodiscard]] static QString staleText();
    [[nodiscard]] bool viewModified() const;
    [[nodiscard]] bool viewRequiresPairedSave() const;
    [[nodiscard]] QString viewSourcePath() const;
    [[nodiscard]] QString viewNativeSavePath() const;
    [[nodiscard]] QString viewStandardSavePath() const;
    [[nodiscard]] QString viewRecoveryPath() const;
    [[nodiscard]] DocumentSession::SaveCheckpoint viewCheckpoint() const;
    bool saveBoundWorkspace(const QString& path, bool paired, bool recoverPending, bool nameChosen);
    /// Finishes the interrupted save, before a save to `replacing` that the user agreed to.
    bool recoverBoundWorkspace(const QString& replacing);
    /// Paired-save success text, naming archive members the standard archive omitted.
    [[nodiscard]] QString trackerSavedMessage(const QString& saved) const;
    struct PreparedProject;
    [[nodiscard]] static PreparedProject prepareProject(const QString& path, const std::atomic_bool* cancelled);
    bool applyProject(const QString& path, PreparedProject prepared, const std::atomic_bool* cancelled);
    void cancelProjectOpen();
    /// Reports a project that lost data it cannot be opened without, and what it lost (MissingDataError).
    void refuseLostData(const std::vector<MissingData>& missing);
    /// Explains the open project's damage (LostDataText::summary), built when it is asked for.
    void showLostData();
    /// Whether every Tracker export of the open project is refused because of lost data (LostDataText::notice).
    [[nodiscard]] bool trackerExportRefused() const;
    /// Defer owned open results during a save. Each completion must recheck its cancellation flag.
    void completeAfterSave(std::function<void()> completion);
    void displayStep(int step);
    void displayMarks();
    void displayFrame(const ImageFrame& frame, const QString& failureMessage, bool advanceTracking = true);
    void requestMovieFrame(int frame);
    void scheduleMovieIndex(const QString& path, bool standalone);
    /// Shows or hides the note that the open movie's file seems cut short (MovieIndex::cut).
    void showMovieCut(const std::optional<MovieCut>& cut);
    void setPlaying(bool playing);
    void schedulePlayback();
    void startAutoTracking();
    void stopAutoTracking(const QString& message = {});
    void updateAutoTrackerAction();
    void autoTrackFrame(const ImageFrame& frame);
    void applyAutoTrackMatch(int frame, const std::optional<QPoint>& point);
    void activateProject(const QString& path);
    void refreshImageMediaLocations();
    void syncClipControls();
    void editClipSettings();
    void undoOrRedo(bool redo);
    void cancelMovieOpen();
    void releaseArchive();
    bool chooseWorkspacePath();
    bool chooseTrackerPath();
    bool chooseArchivePath();
    bool saveTrackerWithRecoveryPrompt(const QString& path, bool nameChosen = false);
    /// Runs `save`. When it was refused because a file is not as this session knows it, asks what to do, and repeats it
    /// with the user's consent or saves under another name. `paired`: what that other name is for.
    bool saveOrAsk(bool paired, const std::function<bool()>& save);
    /// Finishes the save of both files that keeps `path` from being saved, as MoTrack left it or an earlier version did. The
    /// project here stays as it is, and what comes into its files counts as a change by somebody else.
    bool finishInterruptedSave(const QString& path);
    /// Yes: replace these files, or write deleted ones again. Retry: check them again. Save: use another name.
    QMessageBox::StandardButton askAboutChangedFiles(const std::vector<TargetConflict>& refused);
    /// One attempt. `consent`: what the user agreed to replace. Nothing if the window or its project is gone.
    std::optional<TrackerSaveResult> writeBoundTracker(const QString& path, std::vector<TargetConflict> consent);
    void finishSaving();
    /// Why a save was refused that would have replaced files changed by somebody else (#255), and how to keep the work;
    /// empty without one. A pair must be saved as a pair again: a copy of its native file alone leaves it unsaved.
    [[nodiscard]] static QString changedTargets(const std::vector<TargetConflict>& conflicts, bool paired);
    /// Why the last save was refused, until `saveOrAsk` asks about it.
    std::vector<TargetConflict> m_RefusedTargets;
    std::function<void(const ExportedTracker&)> m_TrackerExported;
    std::function<QString()> m_LastExport;
    /// The file of the last save that was refused because an earlier, interrupted one has to be finished first.
    QString m_InterruptedSave;
    /// What the user agreed to replace. The next save uses it up.
    std::vector<TargetConflict> m_SaveConsent;
    /// `withheld`: tracks with lost data that the file leaves out, which only the window can report.
    bool saveCsv(const QString& path, const std::string& csv, int withheld = 0);
    /// Brings every view to the live document. After an undo or redo, `replayed` is what the step affected, so that a
    /// track it restored becomes the selected one.
    void refreshEditViews(std::span<const model::AffectedObject> replayed = {});
    void refreshPlot();
    /// Creates a track, selects it and shows `hint`, or says why it could not and changes nothing.
    void createTrack(model::Family family, const std::string& name, const QString& hint);
    void markAt(const QPointF& position);
    void cancelVectorMark();
    void markVectorAt(const TrackKey& key, const QPointF& position);
    /// Gives a track's frame the mark or sample `after`, or none, when it still holds `before`. False, with the reason in
    /// the status bar and nothing changed, when the edit is refused. True without an edit when it holds `after` already.
    bool writeFrame(const TrackKey& key, int frame, const model::CommandValue& before, const model::CommandValue& after);
    // Each takes its key by value: the menu that asks for it can be gone before it returns.
    /// Selects the track and puts the keyboard focus in the inspector's editor of `field`, when it allows `action`.
    void focusTrackField(std::optional<TrackKey> key, std::string_view field, bool TrackActions::* action);
    void renameTrack(std::optional<TrackKey> key);
    void setTrackMass(std::optional<TrackKey> key);
    void removeTrack(std::optional<TrackKey> key);
    /// Applies an inspector edit to the track that `key` names: the empty text, or why it was refused.
    [[nodiscard]] QString commitField(const TrackKey& key, const model::SetField& command);
    /// Shows the selected track and the displayed frame in the inspector.
    void updateInspector();
    /// The panel's unit labels.
    [[nodiscard]] UnitLabels unitLabels() const;
    /// Names Undo and Redo after the step each would take.
    void nameUndoActions();
    /// Opens the menu of the list's row at a position in the list. Its actions keep the key of that row's track.
    void showTrackMenu(const QPoint& position);
    void removeCurrentMark();
    void updatePointMassActions();
    void repeatPreviousMark();
    void pickCalibrationPoint(const QPointF& position);
    void pickAxesPoint(const QPointF& position);
    void refreshAxesOverlay();
    /// The document's calibration, built again only when its coordinate system changes: playback asks for it each frame.
    [[nodiscard]] const std::optional<model::CalibrationView>& calibration() const;
    void beginMeasurement(bool angle);
    void cancelMeasurement();
    void pickMeasurementPoint(const QPointF& point);
    void clearCalibrationPoint();
    [[nodiscard]] bool confirmDiscard();

    WorkspaceServices* m_Services; // Borrowed from a parent-owned lease, released after QObject::destroyed.
    std::array<QAction*, 3> m_OpenActions{};
    VideoCanvas* m_Video;
    QLabel* m_FrameLabel;
    QSlider* m_StepSlider;
    QToolButton* m_Previous;
    QToolButton* m_Next;
    QToolButton* m_Play;
    QTimer m_PlayTimer;
    bool m_Playing = false;
    QTableWidget* m_Marks;
    QAction* m_Export;
    QAction* m_ExportPlot;
    QAction* m_SaveAs;
    QAction* m_Save;
    QAction* m_SaveTracker;
    QAction* m_ExportArchive;
    QAction* m_NewPointMass;
    QAction* m_NewVector;
    QAction* m_RenamePointMass;
    QAction* m_SetPointMass;
    QAction* m_RemovePointMass;
    QAction* m_RemoveMark;
    QAction* m_Undo;
    QAction* m_Redo;
    QAction* m_Calibrate;
    QAction* m_ClipSettings;
    QAction* m_AutoTracker;
    QAction* m_ShowAxes;
    QAction* m_EditAxes;
    QAction* m_MeasureDistance;
    QAction* m_MeasureAngle;
    TrackSelection* m_Tracks; ///< The rows and the selected track, shown by the list and the toolbar's track box.
    QListView* m_TrackList;
    InspectorPanel* m_Inspector;
    QDockWidget* m_InspectorDock;
    QComboBox* m_PlotQuantity;
    QCheckBox* m_FitLine;
    QLabel* m_FitSummary;
    QToolButton* m_ShowLostData = nullptr;
    QLabel* m_SourceNotice; ///< Persistent note about the open document's Tracker source.
    QLabel* m_MovieNotice;  ///< Persistent note that the open movie's file seems cut short (#415).
    PositionPlot* m_Plot;
    DocumentSession m_Session;
    std::shared_ptr<WorkspaceContext> m_Workspace;
    QUuid m_WorkspaceDocument;
    std::optional<WorkspaceJobToken> m_IndexJob;
    std::optional<WorkspaceJobToken> m_TrackingJob;
    std::optional<WorkspaceJobToken> m_PlaybackJob;
    std::optional<ImageSequence> m_Sequence;
    std::optional<ImageFrame> m_DisplayedFrame;
    /// `calibration()`'s view and the coordinate system it was built from. Typed values are immutable and shared, so
    /// holding the one it was built from keeps its address from being reused and identifies it.
    mutable std::shared_ptr<const model::TypedValue> m_CalibrationSource;
    mutable std::optional<model::CalibrationView> m_Calibration;
    mutable bool m_CalibrationBuilt = false;
    /// What a calibration or axes tool starts from and its result replaces. The result is dropped unless all of it is
    /// still so, and while another frame is requested.
    struct CalibrationStart
    {
        DocumentKey document;
        std::optional<model::CoordinatesState> coordinates;
        std::string lengthUnit;
        quint64 request = 0;

        bool operator==(const CalibrationStart&) const = default;
    };
    [[nodiscard]] CalibrationStart calibrationStart();
    /// The first point of such a tool, in image pixels.
    struct PickedPoint
    {
        QPointF position;
        CalibrationStart start;
    };
    std::optional<PickedPoint> m_CalibrationFirst;
    std::optional<PickedPoint> m_AxesOrigin;
    /// The tail of a vector whose tip is still to come: its track, the frame, what the frame held, and the position.
    struct VectorTail
    {
        TrackKey track;
        int frame = 0;
        model::CommandValue before;
        QPointF position;
    };
    std::optional<VectorTail> m_VectorTail;
    QList<QPointF> m_MeasurementPoints;
    std::optional<TrackKey> m_PlottedTrack;
    struct AutoTrackSession
    {
        TemplateTracker pattern;
        TrackKey track;
        int lastFrame;
        QPoint predicted;
    };
    std::optional<AutoTrackSession> m_AutoTrack;
    QTimer m_AutoTrackTimer;
    QFutureWatcher<std::optional<QPoint>>* m_AutoTrackMatch = nullptr;
    QString m_MoviePath;
    QString m_MediaProjectPath;
    QThreadPool* m_SavePool;
    bool m_Saving = false;
    std::shared_ptr<std::atomic_bool> m_SaveCancelled;
    std::vector<std::function<void()>> m_AfterSave;
    std::vector<std::chrono::nanoseconds> m_MoviePresentationTimes;
    std::shared_ptr<const MovieTimeline> m_MovieTimeline;
    std::shared_ptr<std::atomic_bool> m_MovieOpenCancelled;
    std::unique_ptr<QFutureWatcher<MovieIndex>> m_MovieOpenWatcher;
    std::shared_ptr<std::atomic_bool> m_ProjectOpenCancelled;
    std::unique_ptr<QFutureWatcher<std::shared_ptr<PreparedProject>>> m_ProjectOpenWatcher;
    QUuid m_FrameDocument = QUuid::createUuid();
    QUuid m_MediaGeneration = QUuid::createUuid();
    std::atomic<quint64> m_RequestGeneration = 0;
};

} // namespace motrack
