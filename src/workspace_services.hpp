#pragma once

#include "movie_worker.hpp"
#include "workspace_sets.hpp"

#include <QFutureWatcher>
#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <QThreadPool>

namespace motrack
{

/// GUI-thread owned execution services shared by all views in one workspace. Destroy after views
/// cancel their jobs. Workers own snapshots; no worker calls into a view during shutdown.
class WorkspaceServices final : public QObject
{
    Q_OBJECT

  public:
    /// Without a worker, the services make their own. Its reader can be replaced, for example in a test.
    explicit WorkspaceServices(std::shared_ptr<MovieWorker> worker = {});
    ~WorkspaceServices() override;
    /// One active decode plus one replaceable pending request per document, in fair document order.
    /// Replacing one document's request never cancels another's request.
    void requestFrame(const MovieFrameRequest& request);
    /// Cancel and asynchronously release this document's decoder/cache; source ownership survives until then.
    void clearFrames(QUuid document);
    /// Protects a damaged project file on the save worker. Pass on what `WorkspaceSets::mediaDamaged` returns, also nothing.
    void protect(std::optional<ProtectionRequest> request);
    /// Borrowed pools; production callers must not change their limits. Analysis has two workers,
    /// saving one. Callers retain per-document cancellation/revision checks and bound submitted snapshots.
    [[nodiscard]] QThreadPool& analysisPool();
    [[nodiscard]] QThreadPool& savePool();
    /// One worker for the file-system checks of requested files, so a blocked share never holds an input slot.
    [[nodiscard]] QThreadPool& requestPool();

  Q_SIGNALS:
    /// Only for the newest request of a document.
    void frameDecoded(const motrack::MovieFrameResult& result);
    /// A request found this damage, also one that was cancelled meanwhile and has no other answer. It comes before
    /// `frameDecoded`. Pass it on to `WorkspaceSets::mediaDamaged`.
    void damageFound(const motrack::StoredMediaDamage& damage);
    /// After `protect`, also if a save has changed the project since then.
    void damagedFileProtected(const motrack::StoredMediaDamage& damage, motrack::ProtectionAnswer answer);

  private:
    void dispatchFrame();
    QThreadPool m_FramePool;
    QThreadPool m_AnalysisPool;
    QThreadPool m_SavePool;
    QThreadPool m_RequestPool;
    std::shared_ptr<MovieWorker> m_MovieWorker;
    QFutureWatcher<MovieFrameResult> m_FrameWatcher;
    bool m_FrameBusy = false;
    std::optional<MovieFrameRequest> m_ActiveFrame;
    QHash<QUuid, MovieFrameRequest> m_PendingFrames;
    QList<QUuid> m_FrameOrder;
    QSet<QUuid> m_ClearFrames;
    QSet<QUuid> m_FrameDocuments;
    bool m_HadFrames = false;
    std::shared_ptr<std::atomic_bool> m_Ending = std::make_shared<std::atomic_bool>(false);
};

} // namespace motrack
