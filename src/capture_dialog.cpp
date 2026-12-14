#include "capture_dialog.hpp"

#include "lost_data_text.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QProgressDialog>
#include <QPushButton>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

namespace motrack
{

/// The latest preview image, letterboxed into the widget.
class CapturePreview final : public QWidget
{
  public:
    explicit CapturePreview(QWidget* parent) : QWidget(parent)
    {
        setObjectName("capturePreview");
        setMinimumSize(320, 180);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setAttribute(Qt::WA_OpaquePaintEvent);
    }
    void setImage(QImage image)
    {
        m_Image = std::move(image);
        update();
    }
    [[nodiscard]] const QImage& image() const
    {
        return m_Image;
    }

  protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.fillRect(rect(), palette().color(QPalette::Shadow));
        if (m_Image.isNull())
            return;
        QRect target(QPoint{}, m_Image.size().scaled(size(), Qt::KeepAspectRatio));
        target.moveCenter(rect().center());
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.drawImage(target, m_Image);
    }

  private:
    QImage m_Image;
};

namespace
{

int countForPlural(qint64 count)
{
    return static_cast<int>(std::clamp<qint64>(count, 0, std::numeric_limits<int>::max()));
}

QString frameRate(double rate)
{
    return QLocale().toString(rate, 'g', 4);
}

QString formatLabel(const CameraFormat& format)
{
    auto label = QStringLiteral("%1 × %2").arg(format.resolution.width()).arg(format.resolution.height());
    // Some cameras report no frame rate for a mode; show none rather than "0 fps".
    if (format.maximumFrameRate > 0)
        label = CaptureDialog::tr("%1, %2").arg(
            label,
            std::abs(format.maximumFrameRate - format.minimumFrameRate) < 0.01
                ? CaptureDialog::tr("%1 fps").arg(frameRate(format.maximumFrameRate))
                : CaptureDialog::tr("%1–%2 fps").arg(frameRate(format.minimumFrameRate), frameRate(format.maximumFrameRate)));
    return format.pixelFormat.isEmpty() ? label : CaptureDialog::tr("%1 (%2)").arg(label, format.pixelFormat);
}

bool busy(CaptureDialog::State state)
{
    using enum CaptureDialog::State;
    return state == Recording || state == Finishing || state == Recorded || state == Saving;
}

/// Saves under the first free automatic name, without ever replacing a file.
QString automaticTarget(const QDir& folder, const QDateTime& time, int candidate)
{
    return folder.filePath(captureFileName(time, candidate));
}

} // namespace

CaptureDialog::CaptureDialog(std::unique_ptr<CameraSource> source, QWidget* parent, RecordingBases bases, LeftoverSearch search)
    : QDialog(parent), m_Bases(std::move(bases)), m_Pipeline(std::make_unique<CapturePipeline>()), m_Source(std::move(source))
{
    setObjectName("captureDialog");
    setWindowTitle(tr("Capture from camera"));
    resize(720, 600);
    auto* layout = new QVBoxLayout(this);
    auto* form = new QFormLayout;
    m_Camera = new QComboBox(this);
    m_Camera->setObjectName("captureCamera");
    m_Format = new QComboBox(this);
    m_Format->setObjectName("captureFormat");
    form->addRow(tr("&Camera:"), m_Camera);
    form->addRow(tr("&Format:"), m_Format);
    layout->addLayout(form);
    m_Preview = new CapturePreview(this);
    layout->addWidget(m_Preview, 1);
    m_Elapsed = new QLabel(this);
    m_Elapsed->setObjectName("captureElapsed");
    layout->addWidget(m_Elapsed);
    m_Status = new QLabel(this);
    m_Status->setObjectName("captureStatus");
    m_Status->setWordWrap(true);
    m_Status->setTextFormat(Qt::PlainText); // A file name can look like HTML.
    layout->addWidget(m_Status);
    m_PlaceNote = new QLabel(tr("MoTrack cannot use its recordings folder. Unsaved recordings will wait in the system's temporary folder, "
                                "which can be cleared at any time."),
                             this);
    m_PlaceNote->setObjectName("capturePlaceNote");
    m_PlaceNote->setWordWrap(true);
    m_PlaceNote->hide();
    layout->addWidget(m_PlaceNote);
    m_SpaceNote = new QLabel(this);
    m_SpaceNote->setObjectName("captureSpaceNote");
    m_SpaceNote->setWordWrap(true);
    m_SpaceNote->hide();
    layout->addWidget(m_SpaceNote);
    m_UncheckedNote = new QLabel(this);
    m_UncheckedNote->setObjectName("captureUncheckedNote");
    m_UncheckedNote->setWordWrap(true);
    m_UncheckedNote->setTextFormat(Qt::PlainText); // A folder name can look like HTML.
    m_UncheckedNote->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    m_UncheckedNote->hide();
    layout->addWidget(m_UncheckedNote);
    m_AskLocation = new QCheckBox(tr("&Ask where to save each recording"), this);
    m_AskLocation->setObjectName("captureAskLocation");
    m_AskLocation->setToolTip(tr("Otherwise each recording is saved in the MoTrack captures folder and opens at once."));
    layout->addWidget(m_AskLocation);
    auto* buttons = new QHBoxLayout;
    m_Record = new QPushButton(tr("&Record"), this);
    m_Record->setObjectName("captureRecord");
    m_Save = new QPushButton(tr("&Save as…"), this);
    m_Save->setObjectName("captureSave");
    m_Save->setToolTip(tr("Choose where to save the clip; it then opens as a new experiment."));
    m_Discard = new QPushButton(tr("&Discard recording"), this);
    m_Discard->setObjectName("captureDiscard");
    m_Close = new QPushButton(tr("Close"), this);
    m_Close->setObjectName("captureCancel");
    buttons->addWidget(m_Record);
    buttons->addWidget(m_Save);
    buttons->addWidget(m_Discard);
    buttons->addStretch(1);
    buttons->addWidget(m_Close);
    layout->addLayout(buttons);

    connect(m_Record, &QPushButton::clicked, this, &CaptureDialog::toggleRecording);
    connect(m_Save, &QPushButton::clicked, this, &CaptureDialog::chooseDestination);
    connect(m_Discard, &QPushButton::clicked, this, &CaptureDialog::discardRecording);
    connect(m_Close, &QPushButton::clicked, this, &CaptureDialog::reject);
    connect(m_Camera,
            &QComboBox::currentIndexChanged,
            this,
            [this]
            {
                refreshFormats();
                checkAccess();
            });
    connect(m_Format, &QComboBox::currentIndexChanged, this, &CaptureDialog::checkAccess);

    connect(m_Pipeline.get(),
            &CapturePipeline::previewReady,
            this,
            [this](const QImage& image)
            {
                m_Preview->setImage(image);
                m_Pipeline->acknowledgePreview();
            });
    connect(m_Pipeline.get(), &CapturePipeline::progress, this, &CaptureDialog::showProgress);
    connect(m_Pipeline.get(), &CapturePipeline::recordingFinished, this, &CaptureDialog::recordingFinished);
    connect(m_Pipeline.get(),
            &CapturePipeline::recordingFailed,
            this,
            [this](const QString& message)
            {
                if (m_Folder)
                    m_Failed.emplace_back(std::exchange(m_Folder, {}), m_Place); // It is offered at once, unless it is empty.
                m_Result.reset();
                m_CloseAfterSave = false;
                setState(m_CameraActive ? State::Previewing : State::Unavailable, tr("The recording failed: %1").arg(message));
                searchLeftovers(); // What was written so far may still be of use.
            });
    connect(m_Pipeline.get(), &CapturePipeline::recordingCancelled, this, [this] { m_Folder.reset(); });
    connect(m_Pipeline.get(),
            &CapturePipeline::frameRejected,
            this,
            [this](const QString& message)
            { m_Status->setText(tr("MoTrack cannot read this camera format (%1). Choose another format.").arg(message)); });

    connect(m_Source.get(), &CameraSource::devicesChanged, this, &CaptureDialog::refreshDevices);
    connect(m_Source.get(), &CameraSource::accessChanged, this, &CaptureDialog::checkAccess);
    connect(m_Source.get(),
            &CameraSource::started,
            this,
            [this]
            {
                m_CameraActive = true;
                if (m_State == State::Starting)
                    setState(State::Previewing);
                else if (m_State == State::Unavailable)
                    setState(State::Previewing, m_Status->text()); // It was asked to start before a leftover was saved.
            });
    connect(m_Source.get(),
            &CameraSource::failed,
            this,
            [this](const QString& message)
            {
                cameraLost(tr("The camera could not be used: %1").arg(message) + QLatin1Char('\n') +
                           tr("Another application may be using it, or camera access may be turned off in the system privacy settings."));
            });
    m_Stall.setInterval(1000);
    connect(&m_Stall,
            &QTimer::timeout,
            this,
            [this]
            {
                if (m_State != State::Recording)
                    m_Stall.stop();
                else if (!m_StallReported && m_LastFrame.hasExpired(m_StallLimit.count()))
                {
                    m_StallReported = true;
                    m_Status->setText(tr("No frames have arrived from the camera for %1 s. Check the camera, or stop the recording.")
                                          .arg(m_StallLimit.count() / 1000));
                }
            });
    m_Search = std::move(search);
    m_Search.freeSpace = m_Bases.freeSpace;
    m_Pipeline->setFreeSpace(m_Bases.freeSpace);
    static_cast<void>(findRoot());
    setState(State::Unavailable);
    connect(&m_Searching,
            &QFutureWatcher<Leftovers>::finished,
            this,
            [this]
            {
                if (m_Closed)
                    return; // They are released and found again the next time.
                const auto found = m_Searching.result();
                showUnchecked(found->unchecked);
                for (auto& leftover : found->leftovers)
                    if (!m_Later.contains(leftover.folder->clipPath()))
                        m_Leftovers.push_back(std::move(leftover));
                found->leftovers.clear(); // Their locks are released.
                m_LeftoverCount = static_cast<qsizetype>(m_Leftovers.size()) + (m_Leftover ? 1 : 0);
                offerLeftovers();
                if (std::exchange(m_SearchAgain, false))
                    searchLeftovers();
            });
    refreshDevices();
    searchLeftovers();
}

CaptureDialog::~CaptureDialog()
{
    *m_Cancelled = true;
    m_Searching.waitForFinished();
    // It keeps the recording, so it always completes.
    m_Saving.waitForFinished();
    m_Removing.waitForFinished();
    m_Source->stop();
    m_Pipeline.reset(); // Finishes a movie, also if nobody hears of it any more.
    if (m_Discarding && m_Folder)
        static_cast<void>(m_Folder->remove({.phase = RecordingPhase::Discarded})); // It was finished just before.
}

CaptureDialog::State CaptureDialog::state() const
{
    return m_State;
}

QString CaptureDialog::temporaryRecording() const
{
    return m_Folder ? m_Folder->clipPath() : QString{};
}

const std::optional<CaptureResult>& CaptureDialog::recording() const
{
    return m_Result;
}

QImage CaptureDialog::previewImage() const
{
    return m_Preview->image();
}

void CaptureDialog::refreshDevices()
{
    const auto previous = m_Camera->currentData().toByteArray();
    m_Devices = m_Source->devices();
    // V4L2 stops delivering an unplugged camera without an error; its disappearance is the signal.
    if (m_State == State::Recording &&
        std::ranges::none_of(m_Devices, [this](const CameraDevice& device) { return device.id == m_RecordingDevice; }))
    {
        m_Source->stop();
        cameraLost(tr("The camera was disconnected."));
    }
    {
        const QSignalBlocker block(m_Camera);
        m_Camera->clear();
        int selected = -1;
        for (int index = 0; index < m_Devices.size(); ++index)
        {
            const auto& device = m_Devices.at(index);
            m_Camera->addItem(device.description, device.id);
            if (device.id == previous || (selected < 0 && previous.isEmpty() && device.isDefault))
                selected = index;
        }
        m_Camera->setCurrentIndex(selected >= 0 ? selected : (m_Devices.isEmpty() ? -1 : 0));
    }
    const bool unchanged = !previous.isEmpty() && m_Camera->currentData().toByteArray() == previous;
    if (unchanged && (m_CameraActive || busy(m_State)))
        return;
    refreshFormats();
    checkAccess();
}

void CaptureDialog::refreshFormats()
{
    const QSignalBlocker block(m_Format);
    m_Format->clear();
    m_Format->addItem(tr("Camera default"), -1);
    const auto camera = m_Camera->currentIndex();
    if (camera < 0)
        return;
    const auto& formats = m_Devices.at(camera).formats;
    // A plain loop: Clang with libstdc++ 14 rejects views::iota | ranges::to (its forward_like).
    std::vector<int> order;
    order.reserve(static_cast<std::size_t>(formats.size()));
    for (int index = 0; index < formats.size(); ++index)
        order.push_back(index);
    // Largest frames first, then the fastest frame rate.
    std::ranges::stable_sort(order,
                             [&formats](int left, int right)
                             {
                                 const auto& a = formats.at(left);
                                 const auto& b = formats.at(right);
                                 const auto areaA = std::int64_t{a.resolution.width()} * a.resolution.height();
                                 const auto areaB = std::int64_t{b.resolution.width()} * b.resolution.height();
                                 return areaA != areaB ? areaA > areaB : a.maximumFrameRate > b.maximumFrameRate;
                             });
    const CameraFormat* previous = nullptr;
    for (const auto index : order)
    {
        const auto& format = formats.at(index);
        if (previous && *previous == format)
            continue;
        m_Format->addItem(formatLabel(format), index);
        previous = &format;
    }
}

void CaptureDialog::checkAccess()
{
    if (busy(m_State))
        return;
    if (m_Devices.isEmpty())
    {
        m_Source->stop();
        m_CameraActive = false;
        m_Preview->setImage({});
        setState(State::Unavailable, tr("No camera was found. Connect a camera; it appears here when the system reports it."));
        return;
    }
    const auto denied = tr("MoTrack is not allowed to use the camera. Allow camera access for MoTrack in the system privacy settings, "
                           "then open this window again.");
    switch (m_Source->access())
    {
    case CameraAccess::Granted:
        startCamera();
        break;
    case CameraAccess::Undetermined:
        if (m_State == State::WaitingForAccess)
        {
            setState(State::Unavailable, denied); // The request was answered without a decision.
            break;
        }
        setState(State::WaitingForAccess, tr("Waiting for permission to use the camera…"));
        m_Source->requestAccess();
        break;
    case CameraAccess::Denied:
        setState(State::Unavailable, denied);
        break;
    }
}

void CaptureDialog::startCamera()
{
    if (busy(m_State) || m_Camera->currentIndex() < 0)
        return;
    m_CameraActive = false;
    m_Preview->setImage({});
    setState(State::Starting, tr("Starting the camera…"));
    m_Source->start(m_Camera->currentData().toByteArray(), m_Format->currentData().toInt(), m_Pipeline->frameSink());
}

void CaptureDialog::toggleRecording()
{
    if (m_State == State::Recording)
    {
        m_Pipeline->stopRecording();
        setState(State::Finishing, tr("Finishing the recording…"));
        return;
    }
    if (m_State != State::Previewing || m_Question || m_Leftover || m_Comparing)
        return;
    if (m_Pipeline->isRecording())
    {
        m_Status->setText(tr("The previous recording is still closing. Try again in a moment."));
        return;
    }
    const bool noteWasShown = !m_PlaceNote->isHidden();
    std::shared_ptr<CaptureFolder> folder;
    auto root = findRoot();
    const auto isFull = [&]
    {
        return m_FreeSpace >= 0 && m_FreeSpace < LEAST_SPACE_TO_START;
    };
    const auto sayFull = [&]
    {
        m_Status->setText(tr("MoTrack cannot record, because the drive is almost full (%1 left). Make some space on the drive with this "
                             "folder and try again: %2")
                              .arg(QLocale().formattedDataSize(m_FreeSpace), QDir::toNativeSeparators(root->folder.path())));
    };
    const auto make = [&]
    {
        if (auto made = root ? LockedRecording::create(*root) : std::unexpected(FolderProblem::Failed))
            folder = std::make_shared<CaptureFolder>(std::move(*made));
    };
    if (root && root->place == RecordingPlace::Own)
    {
        const bool full = isFull();
        if (!full)
            make();
        if (!folder)
        {
            // It passed the check, but perhaps MoTrack cannot write to it. On a full drive, only another one with space helps.
            auto temporary =
                full && canMakeFolders(*root) ? std::unexpected(FolderProblem::Failed) : temporaryRecordingRoot(m_Bases.temporary);
            const auto free = temporary && m_Bases.freeSpace ? m_Bases.freeSpace(temporary->folder.path()) : -1;
            if (full && (!temporary || (free >= 0 && free < LEAST_SPACE_TO_START)))
            {
                sayFull();
                return;
            }
            root = temporary ? std::optional(std::move(*temporary)) : std::nullopt;
            showRoot(root ? &*root : nullptr);
        }
    }
    if (root && root->place == RecordingPlace::Temporary)
    {
        if (!noteWasShown)
        {
            // The place has changed. The student reads the note first, and clicks again.
            m_Status->clear(); // It can be about the other place.
            return;
        }
        if (isFull())
        {
            sayFull();
            return;
        }
        make();
    }
    if (!root || !folder)
    {
        m_Status->setText(tr("MoTrack cannot record, because it cannot use its recordings folder or the system's temporary folder."));
        return;
    }
    m_Folder = std::move(folder);
    m_Place = root->place;
    m_DiscardConfirmed = false;
    m_Result.reset();
    m_RecordingDevice = m_Camera->currentData().toByteArray();
    (void)m_Pipeline->startRecording(m_Folder, m_Source->frameTimeField());
    setState(State::Recording);
    showProgress(0, 0, 0);
    m_LastFrame.start();
    m_StallReported = false;
    m_Stall.start();
}

void CaptureDialog::recordingFinished(const CaptureResult& result)
{
    if (m_Closed)
    {
        if (m_Discarding)
            removeRecording(); // Finished just as the window closed.
        return;
    }
    m_Result = result;
    m_StoppedAt = QDateTime::currentDateTime();
    m_Summary = summary(result);
    if (result.sizeChanged)
        m_Summary +=
            QLatin1Char('\n') + tr("The camera changed its frame size, so the recording ended at the last frame of the original size.");
    else if (result.driveFull)
        m_Summary +=
            QLatin1Char('\n') + tr("The recording ended because the drive was almost full. It contains every frame recorded up to then.");
    else if (!m_CameraActive)
        m_Summary += QLatin1Char('\n') + tr("The camera stopped during the recording; the clip ends at its last frame.");
    if (m_AskLocation->isChecked() && !m_CloseAfterSave)
    {
        setState(State::Recorded, m_Summary + QLatin1Char('\n') + tr("Choose where to save the clip; it then opens as a new experiment."));
        chooseDestination();
        return;
    }
    const auto folder = prepareCaptureFolder(m_Folders);
    if (folder.isEmpty())
    {
        m_CloseAfterSave = false;
        setState(State::Recorded,
                 m_Summary + QLatin1Char('\n') +
                     tr("Could not create the captures folder %1. Choose where to save the clip.")
                         .arg(QDir::toNativeSeparators(m_Folders.value(0))));
        chooseDestination();
        return;
    }
    startSaving(folder, {});
}

void CaptureDialog::discardRecording()
{
    if (m_State != State::Recorded || m_Leftover || m_Question)
        return;
    auto* question =
        ask("captureDiscardRecordingQuestion", tr("Discard the recording?"), tr("Discard this recording? This cannot be undone."));
    auto* discard = question->addButton(QMessageBox::Discard);
    question->setDefaultButton(question->addButton(QMessageBox::Cancel));
    question->setEscapeButton(QMessageBox::Cancel);
    connect(question,
            &QMessageBox::finished,
            this,
            [this, question, discard]
            {
                m_Question.clear();
                if (question->clickedButton() != discard || m_State != State::Recorded)
                    return;
                m_Result.reset();
                removeRecording();
                backToCamera({});
            });
    question->open();
}

void CaptureDialog::backToCamera(const QString& message)
{
    if (m_CameraActive)
        setState(State::Previewing, message);
    else
    {
        setState(State::Unavailable, message);
        if (message.isEmpty())
            checkAccess();
    }
    offerLeftovers();
}

void CaptureDialog::chooseDestination()
{
    if (m_State != State::Recorded)
        return;
    const auto folder = prepareCaptureFolder(m_Folders);
    const QDir initial(folder.isEmpty() ? QDir::homePath() : folder);
    auto* chooser =
        new QFileDialog(this, tr("Save recording"), initial.filePath(captureFileName(m_StoppedAt)), tr("QuickTime movies (*.mov)"));
    chooser->setObjectName("captureSaveDialog");
    chooser->setAcceptMode(QFileDialog::AcceptSave);
    chooser->setDefaultSuffix(QStringLiteral("mov"));
    chooser->setAttribute(Qt::WA_DeleteOnClose);
    connect(chooser, &QFileDialog::fileSelected, this, &CaptureDialog::saveRecording);
    if (m_Leftover)
        connect(chooser,
                &QFileDialog::rejected,
                this,
                [this]
                {
                    m_Folder.reset();
                    m_Result.reset();
                    backToCamera({});
                    askAboutLeftover();
                });
    chooser->open();
}

void CaptureDialog::saveRecording(const QString& path)
{
    if (m_State == State::Recorded && m_Result && !path.isEmpty())
        startSaving({}, path);
}

void CaptureDialog::startSaving(const QString& folder, const QString& chosen)
{
    if (!m_Result || !m_Folder)
        return;
    setState(State::Saving,
             folder.isEmpty() ? tr("Saving the recording…") : tr("Saving the recording in %1…").arg(QDir::toNativeSeparators(folder)));
    auto* watcher = new QFutureWatcher<Save>(this);
    connect(watcher,
            &QFutureWatcher<Save>::finished,
            this,
            [this, watcher, folder]
            {
                const auto save = watcher->result();
                watcher->deleteLater();
                finishSaving(save, folder);
            });
    // Where this recording waits, and MoTrack's own folder, if there is one. The names of the others say what they are.
    QStringList roots{QFileInfo(QFileInfo(m_Folder->clipPath()).absolutePath()).absolutePath()};
    if (const auto own = QFileInfo(m_Bases.data + QStringLiteral("/MoTrack/recordings")).canonicalFilePath(); !own.isEmpty())
        roots << own;
    // A save is never cancelled: it holds the user's recording. Destruction waits for it.
    m_Saving = QtConcurrent::run(
        [recording = m_Folder, calls = m_Calls, way = m_Way, roots, folder, chosen, time = m_StoppedAt]
        {
            auto known = recording->readState().value_or(RecordingState{.phase = RecordingPhase::Finished});
            if (known.phase != RecordingPhase::Kept)
                known.phase = RecordingPhase::Finished;
            const auto saving = calls ? std::make_shared<RecordingSave>(*recording, known, roots, *calls)
                                      : std::make_shared<RecordingSave>(*recording, known, roots);
            if (folder.isEmpty()) // The Save dialog already confirmed replacing an existing file.
                return Save{.path = chosen, .report = saving->saveAs(chosen, true, way), .saving = saving};
            constexpr int MAX_CANDIDATES = 1000;
            Save save{.path = {}, .report = {}, .saving = saving};
            for (int candidate = 1; candidate <= MAX_CANDIDATES; ++candidate)
            {
                save.path = automaticTarget(QDir(folder), time, candidate);
                save.report = saving->saveAs(save.path, false, way);
                if (save.report.result != RecordingSaveResult::TargetExists)
                    break;
            }
            return save;
        });
    watcher->setFuture(m_Saving);
}

void CaptureDialog::finishSaving(const Save& save, const QString& folder)
{
    using enum RecordingSaveResult;
    const bool saved = save.report.result == Saved || save.report.result == SavedAndKept || save.report.result == SavedNoCopy;
    if (m_Closed)
    {
        // Nothing opens any more. After a failed save, the recording is kept and offered later.
        if (saved)
            m_LastSaved = save.path;
        m_Folder.reset();
        return;
    }
    if (!saved && !save.report.hasClip)
    {
        // Its folder still says where it was being saved.
        m_CloseAfterSave = false;
        m_Result.reset();
        m_Folder.reset();
        m_Leftover.reset();
        setState(m_CameraActive ? State::Previewing : State::Unavailable, saveProblem(save));
        offerLeftovers();
        return;
    }
    if (!saved || !m_Result)
    {
        m_CloseAfterSave = false;
        if (m_Leftover)
        {
            m_Folder.reset();
            m_Result.reset();
            setState(m_CameraActive ? State::Previewing : State::Unavailable);
            askAboutLeftover(saveProblem(save));
            return;
        }
        if (folder.isEmpty())
        {
            setState(State::Recorded, saveProblem(save));
            return;
        }
        // The automatic location failed: ask for one instead.
        setState(State::Recorded, m_Summary + QLatin1Char('\n') + saveProblem(save) + QLatin1Char(' ') + tr("Choose where to save it."));
        chooseDestination();
        return;
    }
    auto& result = *m_Result;
    result.path = QFileInfo(save.path).absoluteFilePath();
    m_LastSaved = result.path;
    if (save.report.result == SavedNoCopy)
        removeRecording(); // It has no recording any more.
    else if (save.report.result == SavedAndKept)
    {
        m_CopyFolder = m_Folder;
        m_CopySave = save.saving;
    }
    m_Folder.reset();
    const auto leftover = std::exchange(m_Leftover, std::nullopt);
    const auto clip = result;
    const QPointer self(this);
    if (!leftover || leftover->kind == LeftoverKind::Movie)
        Q_EMIT recordingSaved(clip.path, clip);
    if (!self)
        return;
    if (m_CloseAfterSave)
    {
        closeConfirmed();
        return;
    }
    setState(
        m_CameraActive ? State::Previewing : State::Unavailable,
        (m_Summary.isEmpty() ? QString{} : m_Summary + QLatin1Char('\n')) + tr("Saved as %1.").arg(QDir::toNativeSeparators(clip.path)) +
            (save.report.result == Saved ? QString{} : QLatin1Char(' ') + tr("This drive could not confirm that the file is stored.")));
    if (m_CopySave)
        askAboutCopy(clip.path);
    else
        offerLeftovers();
}

void CaptureDialog::searchLeftovers()
{
    if (m_Closed)
        return;
    if (m_Searching.isRunning())
    {
        m_SearchAgain = true;
        return;
    }
    m_Searching.setFuture(QtConcurrent::run(
        [bases = m_Bases, cancelled = m_Cancelled, search = m_Search, failed = std::exchange(m_Failed, {})]() mutable
        {
            search.now = QDateTime::currentDateTimeUtc();
            const auto roots = existingRecordingRoots(bases);
            auto found = std::make_shared<Found>();
            for (auto& [folder, place] : failed)
                if (auto leftover = examineFailedRecording(std::move(folder), place, roots, *cancelled, search))
                    found->leftovers.push_back(std::move(*leftover));
            std::ranges::move(findRecordingLeftovers(roots, *cancelled, search, &found->unchecked), std::back_inserter(found->leftovers));
            return found;
        }));
}

void CaptureDialog::showUnchecked(const UncheckedRecordings& unchecked)
{
    const auto count = static_cast<int>(unchecked.folders.size());
    m_UncheckedNote->setVisible(count > 0);
    if (count == 0)
        return;
    QStringList places = unchecked.folders;
    if (count > 1)
    {
        for (auto& place : places)
            place = QFileInfo(place).path();
        places.removeDuplicates();
    }
    for (auto& place : places)
        place = QDir::toNativeSeparators(place);
    const auto text = unchecked.driveFull
                          ? tr("MoTrack cannot check %n earlier recording(s), because the drive is full. Nothing was changed. "
                               "Make some space and open this window again. Folder: %1",
                               nullptr,
                               count)
                          : tr("MoTrack cannot check %n earlier recording(s) now. Nothing was changed. It tries again each time "
                               "this window opens. Folder: %1",
                               nullptr,
                               count);
    m_UncheckedNote->setText(text.arg(places.join(QStringLiteral(", "))));
}

void CaptureDialog::offerLeftovers()
{
    if (m_Closed || busy(m_State) || m_Question || m_Leftover || m_CopySave || m_Comparing || m_AskingToClose || m_Leftovers.empty())
        return;
    m_Leftover = std::move(m_Leftovers.front());
    m_Leftovers.pop_front();
    askAboutLeftover();
}

void CaptureDialog::releaseLeftover()
{
    if (m_Leftover)
        m_Later.insert(m_Leftover->folder->clipPath());
    m_Leftover.reset();
    offerLeftovers();
}

QMessageBox* CaptureDialog::ask(const char* name, const QString& title, const QString& text)
{
    auto* question = new QMessageBox(QMessageBox::Question, title, text, QMessageBox::NoButton, this);
    question->setObjectName(name);
    question->setTextFormat(Qt::PlainText); // A file name can look like HTML.
    question->setAttribute(Qt::WA_DeleteOnClose);
    m_Question = question;
    return question;
}

QString CaptureDialog::leftoverText(const RecordingLeftover& leftover) const
{
    const auto place =
        leftover.state.target.isEmpty() ? QString{} : tr("It was being saved as: %1").arg(QDir::toNativeSeparators(leftover.state.target));
    switch (leftover.kind)
    {
    case LeftoverKind::Movie:
        return tr("This recording may not have been saved.") + (place.isEmpty() ? QString{} : QLatin1Char(' ') + place);
    case LeftoverKind::OnlyData:
        return tr("MoTrack could not open this recording. You can save it as it is, but it will not open as an experiment.") +
               (place.isEmpty() ? QString{} : QLatin1Char(' ') + place);
    case LeftoverKind::NotConfirmed:
        break;
    }
    return place.isEmpty() ? tr("MoTrack could not confirm that a recording was saved. Its details could not be read.")
                           : tr("MoTrack could not confirm that this recording was saved.") + QLatin1Char(' ') + place;
}

QString CaptureDialog::leftoverDetails(const RecordingLeftover& leftover) const
{
    const QLocale locale;
    const auto& state = leftover.state;
    QStringList details;
    const QFileInfo clip(leftover.folder->clipPath());
    const auto ended = state.ended ? QDateTime::fromMSecsSinceEpoch(*state.ended) : clip.lastModified();
    if (ended.isValid())
        details << locale.toString(ended.toLocalTime(), QLocale::ShortFormat);
    if (state.durationUs)
        details << tr("%1 s").arg(locale.toString(static_cast<double>(*state.durationUs) / 1e6, 'f', 1));
    if (state.width && state.height)
        details << QStringLiteral("%1 × %2").arg(*state.width).arg(*state.height);
    if (clip.size() > 0)
        details << locale.formattedDataSize(clip.size());
    return details.join(QStringLiteral(" · "));
}

void CaptureDialog::askAboutLeftover(const QString& problem)
{
    if (!m_Leftover)
        return;
    const auto& leftover = *m_Leftover;
    const bool hasRecording = leftover.kind != LeftoverKind::NotConfirmed;
    const auto number = m_LeftoverCount - static_cast<qsizetype>(m_Leftovers.size());
    const auto title = tr("Recording found (%1 of %2)").arg(number).arg(m_LeftoverCount);
#ifdef Q_OS_MACOS
    const auto details = title + QLatin1Char('\n') + leftoverDetails(leftover); // A message box shows no title there.
#else
    const auto details = leftoverDetails(leftover);
#endif
    auto later = tr("'Later' keeps the recording. MoTrack will ask about it again.");
    if (leftover.place == RecordingPlace::Temporary)
        later += QLatin1Char(' ') + tr("It is still in the system's temporary folder, which can be cleared at any time.");
    auto* question =
        ask("captureLeftoverQuestion", title, (problem.isEmpty() ? QString{} : problem + QStringLiteral("\n\n")) + leftoverText(leftover));
    question->setInformativeText(hasRecording ? details + QStringLiteral("\n\n") + later : details);
    auto* laterButton = question->addButton(tr("&Later"), QMessageBox::RejectRole);
    laterButton->setObjectName("captureLeftoverLater");
    question->setEscapeButton(laterButton);
    QPushButton* save = nullptr;
    QPushButton* discard = nullptr;
    QPushButton* seen = nullptr;
    if (hasRecording)
    {
        save = question->addButton(tr("&Save…"), QMessageBox::AcceptRole);
        save->setObjectName("captureLeftoverSave");
        question->setDefaultButton(save);
        discard = question->addButton(tr("&Discard…"), QMessageBox::DestructiveRole);
        discard->setObjectName("captureLeftoverDiscard");
    }
    else
    {
        seen = question->addButton(QMessageBox::Ok);
        seen->setObjectName("captureLeftoverSeen");
        question->setDefaultButton(laterButton);
    }
    connect(question,
            &QMessageBox::finished,
            this,
            [this, question, save, discard, seen]
            {
                const auto* clicked = question->clickedButton();
                m_Question.clear();
                if (clicked && clicked == save)
                    saveLeftover();
                else if (clicked && clicked == discard)
                    askToDiscardLeftover();
                else
                {
                    if (clicked && clicked == seen && m_Leftover) // There is no recording. Only the note about it goes.
                    {
                        m_Folder = m_Leftover->folder;
                        removeRecording();
                    }
                    releaseLeftover();
                }
            });
    question->open();
}

void CaptureDialog::askToDiscardLeftover()
{
    auto* question =
        ask("captureLeftoverDiscardQuestion", tr("Discard the recording?"), tr("Discard this recording? This cannot be undone."));
    auto* discard = question->addButton(QMessageBox::Discard);
    question->setDefaultButton(question->addButton(QMessageBox::Cancel));
    question->setEscapeButton(QMessageBox::Cancel);
    connect(question,
            &QMessageBox::finished,
            this,
            [this, question, discard]
            {
                const bool confirmed = question->clickedButton() == discard;
                m_Question.clear();
                if (!confirmed || !m_Leftover)
                {
                    askAboutLeftover();
                    return;
                }
                m_Folder = m_Leftover->folder;
                removeRecording();
                releaseLeftover();
            });
    question->open();
}

void CaptureDialog::saveLeftover()
{
    if (!m_Leftover || busy(m_State))
        return;
    const auto& state = m_Leftover->state;
    m_Folder = m_Leftover->folder;
    m_Place = m_Leftover->place;
    m_StoppedAt = state.ended ? QDateTime::fromMSecsSinceEpoch(*state.ended) : QFileInfo(m_Folder->clipPath()).lastModified();
    m_Summary.clear();
    m_Result = CaptureResult{.path = m_Folder->clipPath(),
                             .frames = state.frames.value_or(0),
                             .duration = std::chrono::microseconds(state.durationUs.value_or(0))};
    setState(State::Recorded, tr("Choose where to save the recording."));
    chooseDestination();
}

void CaptureDialog::askAboutCopy(const QString& path)
{
    if (m_Closed)
        return;
    auto* question = ask("captureCopyQuestion",
                         tr("Keep MoTrack's copy?"),
                         tr("Saved as %1. This drive could not confirm that the file is stored. MoTrack has kept its own copy. Check that "
                            "you can open the saved file before you delete MoTrack's copy.")
                             .arg(QDir::toNativeSeparators(path)));
    auto* keep = question->addButton(tr("&Keep MoTrack's copy"), QMessageBox::RejectRole);
    auto* remove = question->addButton(tr("&Delete MoTrack's copy…"), QMessageBox::DestructiveRole);
    remove->setObjectName("captureCopyDelete");
    question->setDefaultButton(keep);
    question->setEscapeButton(keep);
    connect(question,
            &QMessageBox::finished,
            this,
            [this, question, remove]
            {
                const bool wanted = question->clickedButton() == remove;
                m_Question.clear();
                if (wanted)
                    confirmDeletingCopy();
                else
                {
                    m_CopySave.reset();
                    m_CopyFolder.reset();
                    offerLeftovers();
                }
            });
    question->open();
}

void CaptureDialog::confirmDeletingCopy()
{
    auto* question = ask(
        "captureCopyDeleteQuestion", tr("Delete MoTrack's copy?"), tr("Delete MoTrack's copy of this recording? This cannot be undone."));
    auto* remove = question->addButton(tr("&Delete"), QMessageBox::DestructiveRole);
    remove->setObjectName("captureCopyDeleteConfirm");
    question->setDefaultButton(question->addButton(QMessageBox::Cancel));
    question->setEscapeButton(QMessageBox::Cancel);
    connect(question,
            &QMessageBox::finished,
            this,
            [this, question, remove]
            {
                const bool confirmed = question->clickedButton() == remove;
                m_Question.clear();
                if (confirmed)
                    deleteCopy();
                else
                {
                    m_CopySave.reset();
                    m_CopyFolder.reset();
                    offerLeftovers();
                }
            });
    question->open();
}

void CaptureDialog::deleteCopy()
{
    auto* progress = new QProgressDialog(tr("Comparing the saved file with MoTrack's copy…"), tr("Cancel"), 0, 100, this);
    progress->setObjectName("captureCopyProgress");
    progress->setWindowModality(Qt::WindowModal);
    m_Comparing = true;
    const auto stop = std::make_shared<std::atomic_bool>(false);
    const auto percent = std::make_shared<std::atomic_int>(0);
    connect(progress, &QProgressDialog::canceled, this, [stop] { *stop = true; });
    auto* timer = new QTimer(progress);
    connect(progress, &QProgressDialog::canceled, timer, &QTimer::stop); // Otherwise, its next value would show it again.
    connect(timer, &QTimer::timeout, progress, [progress, percent] { progress->setValue(std::min(percent->load(), 99)); });
    timer->start(100);
    auto* watcher = new QFutureWatcher<RemovalResult>(this);
    connect(watcher,
            &QFutureWatcher<RemovalResult>::finished,
            this,
            [this, watcher, progress, timer]
            {
                const bool kept = watcher->result() == RemovalResult::Kept;
                watcher->deleteLater();
                m_Comparing = false;
                timer->stop();
                progress->hide();
                progress->deleteLater(); // Its setValue() handles events, so it can be running right now.
                if (kept && !busy(m_State))
                    m_Status->setText(tr("MoTrack could not remove this recording. It may be offered again later."));
                offerLeftovers();
            });
    const auto size = std::max<qint64>(QFileInfo(m_CopyFolder->clipPath()).size(), 1);
    const auto removing = QtConcurrent::run(
        [folder = std::exchange(m_CopyFolder, {}), saving = std::exchange(m_CopySave, {}), stop, percent, size, closed = m_Cancelled]
        {
            return saving->deleteCopy(
                [&](qint64 compared)
                {
                    *percent = static_cast<int>(compared * 100 / size);
                    return !*stop && !*closed;
                });
        });
    m_Removing.addFuture(removing);
    watcher->setFuture(removing);
}

QString CaptureDialog::waitingPlace() const
{
    return m_Place == RecordingPlace::Own ? tr("It is still in MoTrack's recordings folder.")
                                          : tr("It is still in the system's temporary folder, which can be cleared at any time.");
}

QString CaptureDialog::saveProblem(const Save& save) const
{
    const auto& report = save.report;
    const auto native = QDir::toNativeSeparators(save.path);
    switch (report.result)
    {
    case RecordingSaveResult::NotConfirmed:
        return tr("MoTrack could not confirm that this recording was saved. It was being saved as: %1").arg(native) +
               (report.hasClip ? QLatin1Char(' ') + waitingPlace() : QString{});
    case RecordingSaveResult::InCaptureFolder:
        return tr("MoTrack cannot save a recording in its own recordings folders. Choose another folder.");
    case RecordingSaveResult::CannotCheck:
        if (QFileInfo(save.path).dir().exists())
            return tr("MoTrack could not check this folder. Choose another one. The recording has not been deleted.");
        break;
    default:
        break;
    }
    auto reason = report.cause;
    if (report.result == RecordingSaveResult::Protected)
        reason = LostDataText::refusedDestination(report.check, save.path);
    else if (report.result == RecordingSaveResult::CannotCheck)
        reason = tr("The folder %1 does not exist.").arg(QDir::toNativeSeparators(QFileInfo(save.path).absolutePath()));
    else if (report.result == RecordingSaveResult::TargetExists)
        reason = tr("Could not find a free file name in %1.").arg(QDir::toNativeSeparators(QFileInfo(save.path).absolutePath()));
    else if (reason.isEmpty())
        reason = native;
    return tr("Could not save the recording: %1").arg(reason) + QLatin1Char('\n') +
           (report.hasClip ? tr("MoTrack has not deleted it.") + QLatin1Char(' ') + waitingPlace() : QString{});
}

void CaptureDialog::removeRecording()
{
    if (!m_Folder)
        return;
    auto removing =
        QtConcurrent::run([folder = std::exchange(m_Folder, {})] { return folder->remove({.phase = RecordingPhase::Discarded}); });
    m_Removing.addFuture(removing);
    removing.then(this,
                  [this](RemovalResult result)
                  {
                      if (result == RemovalResult::Kept && !busy(m_State))
                          m_Status->setText(tr("MoTrack could not remove this recording. It may be offered again later."));
                  });
}

std::optional<RecordingRoot> CaptureDialog::findRoot()
{
    auto root = recordingRoot(m_Bases);
    showRoot(root ? &*root : nullptr);
    return root ? std::optional(std::move(*root)) : std::nullopt;
}

void CaptureDialog::showRoot(const RecordingRoot* root)
{
    m_PlaceNote->setVisible(root && root->place == RecordingPlace::Temporary);
    m_FreeSpace = root && m_Bases.freeSpace ? m_Bases.freeSpace(root->folder.path()) : -1;
    constexpr qint64 LITTLE = qint64{1} << 30;
    m_SpaceNote->setVisible(m_FreeSpace >= 0 && m_FreeSpace < LITTLE);
    const auto note =
        m_FreeSpace < LEAST_SPACE_TO_START
            ? tr("The drive where MoTrack records is almost full (%1 left). Make some space before you record.")
        : m_FreeSpace < VERY_LITTLE_SPACE
            ? tr("There is very little space left on the drive where MoTrack records (%1). You can only make a short recording.")
            : tr("There is little space left on the drive where MoTrack records (%1). A long recording may end early.");
    m_SpaceNote->setText(note.arg(QLocale().formattedDataSize(std::max<qint64>(m_FreeSpace, 0))));
}

bool CaptureDialog::hasUnsavedRecording() const
{
    // Closing keeps a leftover, so there is nothing to ask.
    return m_State == State::Recording || m_State == State::Finishing || (m_State == State::Recorded && !m_Leftover);
}

bool CaptureDialog::confirmClose()
{
    m_DiscardConfirmed = false;
    if (m_State == State::Saving)
    {
        // The clip is being saved; close once it is saved and opened.
        m_CloseAfterSave = true;
        return false;
    }
    if (!hasUnsavedRecording())
        return true;
    // An experiment can rarely be repeated; never discard a recording without asking.
    const bool inProgress = m_State == State::Recording || m_State == State::Finishing;
    const QPointer self(this);
    bool questionAlive = true;
    QObject lifetime;
    auto* question = new QMessageBox(QMessageBox::Question,
                                     inProgress ? tr("Keep the recording?") : tr("Discard the recording?"),
                                     inProgress ? tr("A recording is in progress. Stop it and keep the clip, or discard it?")
                                                : tr("The recording has not been saved. Discard it?"),
                                     inProgress ? QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel
                                                : QMessageBox::Discard | QMessageBox::Cancel,
                                     this);
    question->setObjectName("captureDiscardQuestion");
    if (inProgress)
    {
        question->button(QMessageBox::Save)->setText(tr("Stop and &keep"));
        question->setDefaultButton(QMessageBox::Save);
    }
    else
        question->setDefaultButton(QMessageBox::Cancel);
    connect(question, &QObject::destroyed, &lifetime, [&questionAlive] { questionAlive = false; });
    m_AskingToClose = true;
    (void)question->exec();
    if (self)
        m_AskingToClose = false;
    const auto choice = self && questionAlive ? question->standardButton(question->clickedButton()) : QMessageBox::Cancel;
    if (questionAlive)
        delete question;
    if (!self)
        return false;
    if (choice != QMessageBox::Save)
    {
        m_DiscardConfirmed = choice == QMessageBox::Discard;
        if (!m_DiscardConfirmed)
            offerLeftovers(); // Unless it still records.
        return m_DiscardConfirmed;
    }
    // Keep: saved automatically (whatever the Ask setting) and opened, then the window closes. The
    // recording may have moved on while the question was open.
    switch (m_State)
    {
    case State::Recording:
        m_CloseAfterSave = true;
        m_Pipeline->stopRecording();
        setState(State::Finishing, tr("Finishing the recording; the window closes once it is saved…"));
        return false;
    case State::Finishing:
    case State::Saving:
        m_CloseAfterSave = true;
        return false;
    case State::Recorded:
        return false; // Saving automatically failed; the clip waits for a location.
    default:
        return true; // Already saved.
    }
}

void CaptureDialog::setStallWarningAfter(std::chrono::milliseconds limit)
{
    m_StallLimit = limit;
}

void CaptureDialog::setCaptureFolders(QStringList folders)
{
    m_Folders = std::move(folders);
}

QString CaptureDialog::lastSavedRecording() const
{
    return m_LastSaved;
}

void CaptureDialog::reject()
{
    if (confirmClose())
        closeConfirmed();
}

void CaptureDialog::setSaving(detail::ReplacementCalls& calls, RecordingSave::Way way)
{
    m_Calls = &calls;
    m_Way = way;
}

void CaptureDialog::closeConfirmed()
{
    m_Closed = true;
    *m_Cancelled = true;
    // An earlier answer must never count for a leftover. Nobody was asked about that one.
    m_Discarding = m_DiscardConfirmed && hasUnsavedRecording();
    m_Stall.stop();
    if (m_Discarding)
        m_Pipeline->cancelRecording(); // The worker deletes it.
    else
        m_Pipeline->stopRecording(); // It began after the question. It is finished and kept.
    m_Source->stop();
    m_CameraActive = false;
    if (m_Discarding && m_State == State::Recorded)
    {
        m_Result.reset();
        removeRecording();
    }
    QDialog::reject();
}

void CaptureDialog::resizeEvent(QResizeEvent* event)
{
    QDialog::resizeEvent(event);
    m_Pipeline->setPreviewBound((m_Preview->size() * m_Preview->devicePixelRatioF()).expandedTo({160, 90}));
}

void CaptureDialog::cameraLost(const QString& message)
{
    m_CameraActive = false;
    if (m_State == State::Recording)
    {
        // Keep the frames recorded so far; the clip can still be saved or discarded.
        m_Pipeline->stopRecording();
        setState(State::Finishing, message);
        return;
    }
    if (busy(m_State))
    {
        m_Status->setText(message); // A finished or finishing recording is unaffected.
        return;
    }
    setState(State::Unavailable, message);
}

void CaptureDialog::showProgress(qint64 frames, qint64 dropped, qint64 duration)
{
    m_LastFrame.start();
    if (m_StallReported && m_State == State::Recording)
    {
        m_StallReported = false;
        m_Status->clear();
    }
    const auto seconds = static_cast<double>(duration) / 1e6;
    const auto minutes = static_cast<int>(seconds / 60);
    const auto clock =
        QStringLiteral("%1:%2").arg(minutes).arg(QLocale().toString(seconds - minutes * 60.0, 'f', 1).rightJustified(4, u'0'));
    auto text = tr("Time %1 · Frames %n", nullptr, countForPlural(frames)).arg(clock);
    if (dropped > 0)
        text += QStringLiteral(" · ") + tr("Dropped %n", nullptr, countForPlural(dropped));
    m_Elapsed->setText(text);
}

QString CaptureDialog::summary(const CaptureResult& result) const
{
    const QLocale locale;
    const auto seconds = static_cast<double>(result.duration.count()) / 1e6;
    QStringList text;
    if (result.frames > 1 && seconds > 0)
        text << tr("Recorded %n frames in %1 s, an average of %2 frames per second.", nullptr, countForPlural(result.frames))
                    .arg(locale.toString(seconds, 'f', 2), locale.toString(static_cast<double>(result.frames - 1) / seconds, 'f', 2));
    else
        text << tr("Recorded a single frame.");
    if (result.dropped > 0)
        text << tr("Camera frames dropped because they could not be recorded in time: %n. The clip keeps the real times of the "
                   "frames it contains.",
                   nullptr,
                   countForPlural(result.dropped));
    if (result.gaps > 0)
        text << tr("Frame intervals longer than 1.5 times the median (%1 ms): %n, the longest %2 ms. The camera or its driver may "
                   "have skipped frames there.",
                   nullptr,
                   countForPlural(result.gaps))
                    .arg(locale.toString(static_cast<double>(result.medianInterval.count()) / 1000, 'f', 1),
                         locale.toString(static_cast<double>(result.longestInterval.count()) / 1000, 'f', 1));
    if (result.clock == CaptureClock::Arrival)
        text << tr("The camera supplied no frame times, so each frame is timed by when it reached MoTrack.");
    return text.join(QLatin1Char(' '));
}

void CaptureDialog::setState(State state, const QString& message)
{
    m_State = state;
    m_Status->setText(message);
    const bool idle = !busy(state);
    m_Camera->setEnabled(idle && !m_Devices.isEmpty());
    m_Format->setEnabled(idle && m_Camera->currentIndex() >= 0);
    m_Record->setEnabled(state == State::Previewing || state == State::Recording);
    m_Record->setText(state == State::Recording ? tr("&Stop") : tr("&Record"));
    const bool recorded = state == State::Recorded && !m_Leftover;
    m_Save->setVisible(recorded);
    m_Discard->setVisible(recorded);
    m_Close->setText(recorded ? tr("Discard and close") : tr("Close"));
    // The elapsed line keeps the last recording's time and counts until the next one starts.
}

} // namespace motrack
