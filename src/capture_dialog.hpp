#pragma once

#include "camera_source.hpp"
#include "capture_folder.hpp"
#include "capture_pipeline.hpp"
#include "recording_folder.hpp"
#include "recording_save.hpp"

#include <QDateTime>
#include <QDialog>
#include <QElapsedTimer>
#include <QFuture>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <memory>
#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QPushButton;

namespace motrack
{

class CapturePreview;

/// Camera capture window: choose a camera and format, preview and record. When a recording stops, it is
/// saved automatically under a collision-free "Capture <date> <time>.mov" in the captures folder
/// (Movies/MoTrack, else Documents/MoTrack) and handed to the workspace, which opens it as a new
/// experiment through the normal movie path; the window stays open for the next take. "Ask where to save
/// each recording", or a captures folder that cannot be created, asks for a location instead. No network
/// listener is involved. The clip is recorded into a private temporary folder, and an experiment only ever
/// refers to the saved file. Closing asks first while a recording exists that is not saved yet (while
/// recording or finishing, or a finished clip waiting for its location); discarding, failing or
/// destroying the window removes the temporary folder after the movie file is closed. Lives on the GUI
/// thread; recording and saving run on workers.
class CaptureDialog final : public QDialog
{
    Q_OBJECT

  public:
    enum class State : std::uint8_t
    {
        Unavailable,
        WaitingForAccess,
        Starting,
        Previewing,
        Recording,
        Finishing,
        /// A finished recording waits for the user to choose where to save it.
        Recorded,
        Saving,
    };

    explicit CaptureDialog(std::unique_ptr<CameraSource> source,
                           QWidget* parent = nullptr,
                           RecordingBases bases = standardRecordingBases());
    /// Waits for a save or a removal in progress, then stops the camera and finishes a movie. It never deletes a recording, except
    /// after closeConfirmed() with a confirmed Discard.
    ~CaptureDialog() override;
    CaptureDialog(const CaptureDialog&) = delete;
    CaptureDialog& operator=(const CaptureDialog&) = delete;

    [[nodiscard]] State state() const;
    /// The current recording in MoTrack's own folder, or empty when there is none.
    [[nodiscard]] QString temporaryRecording() const;
    /// The latest finished recording; its path is the saved file once saving succeeded.
    [[nodiscard]] const std::optional<CaptureResult>& recording() const;
    /// The file the latest recording was saved as, or empty.
    [[nodiscard]] QString lastSavedRecording() const;
    [[nodiscard]] QImage previewImage() const;
    /// The folders automatic saving tries in order (defaultCaptureFolders() unless replaced).
    void setCaptureFolders(QStringList folders);
    /// Saves the finished recording at path, replacing it (as the Save dialog does after confirming);
    /// recordingSaved follows on success.
    void saveRecording(const QString& path);
    /// True while a recording exists that is not saved: recording, finishing, or waiting for a location.
    [[nodiscard]] bool hasUnsavedRecording() const;
    /// Before closing: true when the window may close now (nothing unsaved, or the user chose to discard
    /// it). Asks while a recording is unsaved; choosing to keep a recording in progress stops it, saves
    /// and opens it, then closes the window, and returns false like Cancel. Runs a modal question, so the
    /// caller must expect this window (or its own owner) to be gone afterwards.
    bool confirmClose();
    /// Closes without asking. It deletes an unsaved recording only if the answer to the last confirmClose() was Discard. Every other
    /// one is finished and kept in MoTrack's own folder. A save in progress finishes.
    void closeConfirmed();
    /// Esc, the title-bar close and Close: confirmClose(), then closeConfirmed(). While saving, the
    /// window closes once the clip is saved and opened.
    void reject() override;
    /// How long a recording may receive no frames before the window says so (5 s by default).
    void setStallWarningAfter(std::chrono::milliseconds limit);

  Q_SIGNALS:
    /// The recording is now saved at path; the workspace opens it. Frame times come from the file itself.
    void recordingSaved(const QString& path, const motrack::CaptureResult& result);

  protected:
    void resizeEvent(QResizeEvent* event) override;

  private:
    void refreshDevices();
    void refreshFormats();
    void checkAccess();
    void startCamera();
    void toggleRecording();
    void recordingFinished(const CaptureResult& result);
    void discardRecording();
    void chooseDestination();
    /// Saves into folder under a free automatic name, or at chosen (replacing it) when that is set.
    void startSaving(const QString& folder, const QString& chosen);
    struct Save
    {
        QString path;
        RecordingSaveReport report;
    };
    void finishSaving(const Save& save, const QString& folder);
    /// Why a save failed, and where the recording is now.
    [[nodiscard]] QString saveProblem(const Save& save) const;
    /// Where an unsaved recording waits.
    [[nodiscard]] QString waitingPlace() const;
    /// Deletes the recording after a confirmed Discard, away from this thread.
    void removeRecording();
    /// The folder for the next recording. Shows if it is not MoTrack's own one.
    [[nodiscard]] std::optional<RecordingRoot> findRoot();
    void showProgress(qint64 frames, qint64 dropped, qint64 duration);
    /// The camera failed or disappeared: a recording ends with the frames so far, otherwise capture stops.
    void cameraLost(const QString& message);
    void setState(State state, const QString& message = {});
    [[nodiscard]] QString summary(const CaptureResult& result) const;

    RecordingBases m_Bases;
    // Destroyed in reverse order: the camera stops delivering, the pipeline finishes the movie, then the folder is released.
    std::shared_ptr<CaptureFolder> m_Folder;
    RecordingPlace m_Place = RecordingPlace::Own;
    std::unique_ptr<CapturePipeline> m_Pipeline;
    std::unique_ptr<CameraSource> m_Source;
    std::optional<CaptureResult> m_Result;
    QString m_Summary;
    QString m_LastSaved;
    QStringList m_Folders = defaultCaptureFolders();
    QDateTime m_StoppedAt;
    QFuture<Save> m_Saving;
    QFuture<RemovalResult> m_Removing;
    QList<CameraDevice> m_Devices;
    QComboBox* m_Camera = nullptr;
    QComboBox* m_Format = nullptr;
    QCheckBox* m_AskLocation = nullptr;
    CapturePreview* m_Preview = nullptr;
    QLabel* m_Status = nullptr;
    QLabel* m_Elapsed = nullptr;
    QLabel* m_PlaceNote = nullptr;
    QPushButton* m_Record = nullptr;
    QPushButton* m_Save = nullptr;
    QPushButton* m_Discard = nullptr;
    QPushButton* m_Close = nullptr;
    QByteArray m_RecordingDevice;
    QTimer m_Stall;
    QElapsedTimer m_LastFrame;
    std::chrono::milliseconds m_StallLimit{5000};
    State m_State = State::Unavailable;
    bool m_CameraActive = false;
    bool m_Closed = false;
    bool m_CloseAfterSave = false;
    bool m_DiscardConfirmed = false; ///< The answer to the last confirmClose().
    bool m_Discarding = false;       ///< The window closes, and that answer counts.
    bool m_StallReported = false;
};

} // namespace motrack
