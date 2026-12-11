#pragma once

#include "missing_data.hpp"
#include "tracker_tabset.hpp"
#include "workspace_input.hpp"
#include "workspace_services.hpp"
#include "workspace_session.hpp"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QStringList>

#include <functional>
#include <vector>

namespace motrack
{

/// Owner-thread bridge for retained records and their editing views. Records outlive views;
/// destruction cancels registry work before the shared execution owner can drain its pools.
class WorkspaceContext final : public QObject
{
    Q_OBJECT

  public:
    explicit WorkspaceContext(std::shared_ptr<WorkspaceServices> services = {});
    ~WorkspaceContext() override;
    /// Prepare at most two independent project inputs on shared workers. Busy returns no request ID.
    /// Cancellation retains the slot until its worker completes; other input/jobs remain unaffected.
    [[nodiscard]] std::optional<QUuid> openProject(const QString& path, WorkspaceActivation activation = WorkspaceActivation::SelectNew);
    [[nodiscard]] std::optional<QUuid> openMovie(const QString& path, WorkspaceActivation activation = WorkspaceActivation::SelectNew);
    [[nodiscard]] std::optional<QUuid>
    openImages(const QStringList& paths, double frameRate, WorkspaceActivation activation = WorkspaceActivation::SelectNew);
    /// A single media file whose image/movie route is chosen on the worker (see prepareWorkspaceMediaFile).
    [[nodiscard]] std::optional<QUuid> openMediaFile(const QString& path, WorkspaceActivation activation = WorkspaceActivation::SelectNew);
    [[nodiscard]] bool cancelOpen(QUuid request);
    /// Whether another input can start now without exceeding the two-input bound.
    [[nodiscard]] bool canOpen() const;
    [[nodiscard]] WorkspaceSession& session();
    [[nodiscard]] const std::shared_ptr<WorkspaceServices>& services() const;
    /// One experiment editor per record. Additional plot/table views use that editor's model.
    void attachView(QUuid document);
    void detachView(QUuid document);
    void notifySourceChanged(QUuid source, bool mediaBindings = false);

  Q_SIGNALS:
    void sourceChanged(QUuid source, bool mediaBindings);
    void jobsCancelled(QUuid document);
    /// unreadableProjects lists archive members that opened no experiment (PreparedWorkspaceInput).
    void inputOpened(QUuid request, QUuid source, QList<QUuid> documents, QList<motrack::UnreadableProject> unreadableProjects);
    /// A Tracker tabset owns no source; observers open its resolved items in order.
    void tabsetOpened(QUuid request, QString tabset, const std::vector<motrack::TabsetItem>& items);
    /// `missing` lists what a native project lost that it cannot be opened without (MissingDataError); it is empty for
    /// every other failure, whose diagnostic is then the only explanation.
    void inputFailed(QUuid request, QString diagnostic, const std::vector<motrack::MissingData>& missing);
    void inputCancelled(QUuid request);

  private:
    [[nodiscard]] std::optional<QUuid> beginOpen(std::function<PreparedWorkspaceInput(const std::atomic_bool*)> prepare,
                                                 WorkspaceActivation activation);
    Q_SIGNAL void sourceChangeQueued(QUuid source, bool mediaBindings);
    Q_SIGNAL void jobsCancellationQueued(QUuid document);
    std::shared_ptr<WorkspaceServices> m_Services;
    WorkspaceSession m_Session;
    QSet<QUuid> m_Views;
    QHash<QUuid, std::shared_ptr<std::atomic_bool>> m_Opening;
};

} // namespace motrack
