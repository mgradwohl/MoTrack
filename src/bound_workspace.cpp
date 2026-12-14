#include "lost_data_text.hpp"
#include "main_window.hpp"
#include "session_files.hpp"

#include <QAction>
#include <QDialog>
#include <QEventLoop>
#include <QFileInfo>
#include <QLabel>
#include <QPushButton>
#include <QStatusBar>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include <algorithm>
#include <exception>
#include <optional>
#include <shared_mutex>
#include <utility>

namespace motrack
{
namespace
{

QDialog* saveProgress(QWidget* parent, const QString& title, const QString& message, const std::shared_ptr<std::atomic_bool>& cancelled)
{
    auto* progress = new QDialog(parent);
    progress->setObjectName("saveProgress");
    progress->setWindowTitle(title);
    progress->setWindowModality(Qt::WindowModal);
    auto* layout = new QVBoxLayout(progress);
    auto* label = new QLabel(message, progress);
    auto* cancel = new QPushButton(QCoreApplication::translate("MainWindow", "Cancel"), progress);
    cancel->setObjectName("cancelSave");
    layout->addWidget(label);
    layout->addWidget(cancel);
    const auto stop = [progress, label, cancel, cancelled]
    {
        *cancelled = true;
        label->setText(QCoreApplication::translate("MainWindow", "Canceling save…"));
        cancel->setEnabled(false);
        progress->show();
    };
    QObject::connect(cancel, &QPushButton::clicked, progress, stop);
    QObject::connect(progress, &QDialog::rejected, progress, stop);
    progress->show();
    return progress;
}

} // namespace

MainWindow::MainWindow(std::shared_ptr<WorkspaceContext> workspace, QUuid document)
    : MainWindow(workspace ? workspace->services() : std::shared_ptr<WorkspaceServices>{})
{
    if (!workspace)
        throw ProjectError("A retained view requires a workspace.");
    workspace->attachView(document);
    m_Workspace = std::move(workspace);
    m_WorkspaceDocument = document;
    m_FrameDocument = document;
    for (auto* action : m_OpenActions)
        action->setEnabled(false);
    connect(m_Workspace.get(),
            &WorkspaceContext::sourceChanged,
            this,
            [this](QUuid source, bool mediaBindings)
            {
                if (source == m_Workspace->session().sourceId(m_WorkspaceDocument))
                {
                    setWindowModified(viewModified());
                    if (mediaBindings)
                        refreshImageMediaLocations();
                }
            });
    connect(m_Workspace.get(),
            &WorkspaceContext::jobsCancelled,
            this,
            [this](QUuid cancelledDocument)
            {
                if (cancelledDocument != m_WorkspaceDocument)
                    return;
                // Run identities survive frame/match waits. A delayed notice must not stop a newer run.
                if (m_TrackingJob && m_TrackingJob->cancelled->load())
                    stopAutoTracking();
                if (m_PlaybackJob && m_PlaybackJob->cancelled->load())
                    setPlaying(false);
            });
    m_MediaProjectPath = m_Workspace->session().mediaProjectPath(document);
    const auto& current = viewDocument();
    const auto clip = model::clipTimeline(current.project);
    const auto& references = current.project.media().references;
    m_Sequence = current.movie ? std::nullopt : ImageSequence::open(m_MediaProjectPath, clip, references, current.mediaLocations);
    if (!m_Sequence && references.size() == 1 && clip.stepCount.value_or(0) > 0)
    {
        const auto path = workspaceMediaPath(current, m_MediaProjectPath, references.front());
        if (QFileInfo(path).isFile())
            m_MoviePath = path;
    }
    if (current.movieTimeline &&
        matchesMovieTimeline(
            *current.movieTimeline, m_MoviePath, current.useDisplayOrientation ? VideoOrientation::Display : VideoOrientation::Encoded))
        m_MovieTimeline = current.movieTimeline;
    activateProject(viewSourcePath());
    if (!m_MoviePath.isEmpty() && !m_MovieTimeline)
        scheduleMovieIndex(m_MoviePath, false);
}

const WorkspaceDocument& MainWindow::viewDocument() const
{
    return m_Workspace ? m_Workspace->session().document(m_WorkspaceDocument) : m_Session.document;
}

model::TrackerDocument& MainWindow::liveProject()
{
    return m_Workspace ? m_Workspace->session().project(m_WorkspaceDocument) : m_Session.document.project;
}

TrackEdits& MainWindow::viewHistory()
{
    return m_Workspace ? m_Workspace->session().history(m_WorkspaceDocument) : m_Session.history;
}

bool MainWindow::viewModified() const
{
    return m_Workspace ? m_Workspace->session().isModified(m_Workspace->session().sourceId(m_WorkspaceDocument)) : m_Session.isModified();
}

QString MainWindow::viewSourcePath() const
{
    return m_Workspace ? m_Workspace->session().sourcePath(m_Workspace->session().sourceId(m_WorkspaceDocument)) : m_Session.sourcePath();
}

QString MainWindow::viewNativeSavePath() const
{
    return m_Workspace ? m_Workspace->session().nativeSavePath(m_Workspace->session().sourceId(m_WorkspaceDocument))
                       : m_Session.nativeSavePath();
}

DocumentSession::SaveCheckpoint MainWindow::viewCheckpoint() const
{
    return m_Workspace ? m_Workspace->session().documentCheckpoint(m_WorkspaceDocument) : m_Session.saveCheckpoint();
}

bool MainWindow::saveBoundWorkspace(const QString& path, bool nameChosen)
{
    if (m_Saving)
        return false;
    if (viewSourcePath().isEmpty() || !path.endsWith(QStringLiteral(".motrack"), Qt::CaseInsensitive))
    {
        statusBar()->showMessage(tr("Choose a project filename ending in .motrack."));
        return false;
    }
    const auto workspace = m_Workspace;
    auto pending = workspace->session().beginSave(m_WorkspaceDocument, std::exchange(m_SaveConsent, {}));
    if (!pending)
    {
        statusBar()->showMessage(tr("The workspace already has two pending saves. Wait for one to finish."));
        return false;
    }
    pending->nameChosen = nameChosen;
    const auto request = std::make_shared<WorkspaceSaveRequest>(std::move(*pending));
    m_SaveCancelled = request->operation.cancelled;
    m_Saving = true;
    bool alive = true;
    QEventLoop loop;
    connect(this, &QObject::destroyed, &loop, [&alive] { alive = false; });
    auto* progress = saveProgress(this, tr("Saving project…"), tr("Saving project…"), m_SaveCancelled);
    struct Result
    {
        NativeSaveResult native;
        std::optional<SaveDestinationConflict> conflict;
        std::optional<DestinationCheck> refusal;
        std::optional<FileUser> openIn; ///< Another project uses this file.
    };
    QFutureWatcher<Result> watcher;
    connect(&watcher, &QFutureWatcher<Result>::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(m_SavePool,
                                        [request, path, workspaceFiles = workspace->session().files()]
                                        {
                                            Result result;
                                            try
                                            {
                                                std::shared_lock<std::shared_mutex> replacing;
                                                if (request->nameChosen)
                                                {
                                                    replacing = workspaceFiles->replacing(); // Nobody begins to open it now.
                                                    result.openIn = workspaceFiles->otherUser(path, request->operation.source);
                                                }
                                                if (!result.openIn)
                                                    result.native = writeWorkspaceNative(*request, path);
                                            }
                                            catch (const SaveDestinationError& error)
                                            {
                                                result.conflict = error.conflict();
                                            }
                                            catch (const ProtectedDestinationError& error)
                                            {
                                                result.refusal = error.reason();
                                            }
                                            catch (const std::exception&) // Also a canceled save.
                                            {
                                                return result;
                                            }
                                            return result;
                                        }));
    loop.exec();
    const auto result = watcher.result();
    const bool cancelled = request->operation.cancelled->load();
    const auto outcome = workspace->session().completeSave(*request, path, result.native);
    workspace->notifySourceChanged(request->operation.source, true);
    if (!alive)
        return false;
    delete progress;
    finishSaving();
    setWindowModified(viewModified());
    if (outcome == SaveOutcome::Failed || outcome == SaveOutcome::Replaced || outcome == SaveOutcome::Superseded)
    {
        m_RefusedTargets = result.native.conflicts;
        m_OpenElsewhere = result.openIn && !cancelled ? openElsewhere(*result.openIn, path) : QString{};
        statusBar()->showMessage(
            !m_OpenElsewhere.isEmpty()         ? m_OpenElsewhere
            : result.refusal                   ? LostDataText::refusedDestination(*result.refusal, path)
            : !result.native.conflicts.empty() ? changedTargets(result.native.conflicts)
            : result.conflict == SaveDestinationConflict::PendingRecovery
                ? tr("An earlier save of %1 was interrupted. Save your work under another name.").arg(QFileInfo(path).fileName())
            : result.conflict == SaveDestinationConflict::Busy
                ? tr("Another save is using this destination. Wait for it to finish and retry, or save a copy elsewhere.")
            : cancelled ? tr("Save canceled. Existing files were kept.")
                        : tr("Could not save this project."));
        return false;
    }
    setWindowTitle(tr("%1[*] — MoTrack").arg(QFileInfo(path).fileName()));
    if (outcome == SaveOutcome::Stale)
    {
        statusBar()->showMessage(tr("Project changed while saving. Save again to keep the latest edits."));
        return false;
    }
    statusBar()->showMessage(tr("Project saved."));
    return true;
}

QString MainWindow::openElsewhere(const FileUser& user, const QString& path) const
{
    const auto chosen = QFileInfo(path).fileName();
    if (!user.source)
        return tr("%1 is just being opened. Saving over it would replace its saved work. Save your work under another name.").arg(chosen);
    const auto& session = m_Workspace->session();
    const bool known = std::ranges::contains(session.sources(), *user.source);
    // An import that was never saved has no name of its own here.
    const auto saved = known ? QFileInfo(session.nativeSavePath(*user.source)).fileName() : QString{};
    const auto name = saved.isEmpty() ? chosen : saved;
    const auto isShown = [tabs = session.tabs()](QUuid document)
    {
        return std::ranges::contains(tabs, document);
    };
    if (known && std::ranges::none_of(session.sourceDocuments(*user.source), isShown))
        return tr("%1 is still open, but its tab is hidden. Saving over it would replace its saved work. Save your work under "
                  "another name.")
            .arg(name);
    return tr("%1 is open in another tab. Saving over it would replace its saved work. Save your work under another name.").arg(name);
}

} // namespace motrack
