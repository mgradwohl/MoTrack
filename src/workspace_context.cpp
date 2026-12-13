#include "workspace_context.hpp"

#include "workspace_input.hpp"

#include <QFutureWatcher>
#include <QtConcurrentRun>

#include <exception>
#include <utility>

namespace motrack
{
namespace
{
constexpr qsizetype MAX_PENDING_INPUTS = 2;
} // namespace

WorkspaceContext::WorkspaceContext(std::shared_ptr<WorkspaceServices> services)
    : m_Services(services ? std::move(services) : std::make_shared<WorkspaceServices>()),
      m_Session([this](QUuid document) { Q_EMIT jobsCancellationQueued(document); })
{
    connect(this, &WorkspaceContext::sourceChangeQueued, this, &WorkspaceContext::sourceChanged, Qt::QueuedConnection);
    connect(this, &WorkspaceContext::jobsCancellationQueued, this, &WorkspaceContext::jobsCancelled, Qt::QueuedConnection);
}

WorkspaceContext::~WorkspaceContext()
{
    for (const auto& cancelled : m_Opening)
        cancelled->store(true);
}

std::optional<QUuid> WorkspaceContext::openProject(const QString& path, WorkspaceActivation activation)
{
    return beginOpen([path, files = m_Session.files()](const auto* cancelled) { return prepareWorkspaceInput(path, cancelled, files); },
                     activation);
}

std::optional<QUuid> WorkspaceContext::openMovie(const QString& path, WorkspaceActivation activation)
{
    return beginOpen([path](const auto* cancelled) { return prepareWorkspaceMovie(path, cancelled); }, activation);
}

std::optional<QUuid> WorkspaceContext::openImages(const QStringList& paths, double frameRate, WorkspaceActivation activation)
{
    return beginOpen([paths, frameRate](const auto* cancelled) { return prepareWorkspaceImages(paths, frameRate, cancelled); }, activation);
}

std::optional<QUuid> WorkspaceContext::openMediaFile(const QString& path, WorkspaceActivation activation)
{
    return beginOpen([path](const auto* cancelled) { return prepareWorkspaceMediaFile(path, cancelled); }, activation);
}

std::optional<QUuid> WorkspaceContext::beginOpen(std::function<PreparedWorkspaceInput(const std::atomic_bool*)> prepare,
                                                 WorkspaceActivation activation)
{
    if (!canOpen())
        return std::nullopt;
    const auto request = QUuid::createUuid();
    const auto cancelled = std::make_shared<std::atomic_bool>(false);
    const auto input = std::make_shared<PreparedWorkspaceInput>();
    const auto missing = std::make_shared<std::vector<MissingData>>(); // Written by the worker, read after it finished.
    auto* watcher = new QFutureWatcher<QString>(this);
    m_Opening.insert(request, cancelled);
    connect(watcher,
            &QFutureWatcher<QString>::finished,
            this,
            [this, watcher, request, cancelled, activation, input, missing]
            {
                auto diagnostic = watcher->result();
                watcher->deleteLater();
                m_Opening.remove(request);
                if (cancelled->load())
                {
                    input->opening.clear(); // Now, and not when the last copy of the input goes.
                    Q_EMIT inputCancelled(request);
                    return;
                }
                if (diagnostic.isEmpty() && input->tabset)
                {
                    // Notification is last; the observer may destroy this context.
                    const auto items = adoptWorkspaceTabset(m_Session, *input);
                    Q_EMIT tabsetOpened(request, input->mediaProjectPath, items);
                    return;
                }
                std::optional<WorkspaceSession::OpenedSource> opened;
                const auto unreadable = input->unreadableProjects;
                try
                {
                    if (diagnostic.isEmpty())
                        opened = adoptWorkspaceInput(m_Session, *input, activation);
                }
                catch (const std::exception& error)
                {
                    diagnostic = QString::fromUtf8(error.what());
                }
                input->opening.clear(); // A failed open protects nothing any more.
                // Notifications are last: observers may destroy this context or immediately open another source.
                if (opened)
                {
                    QList<QUuid> documents;
                    for (const auto id : opened->documents)
                        documents.push_back(id);
                    Q_EMIT inputOpened(request, opened->source, documents, unreadable);
                }
                else
                    Q_EMIT inputFailed(request, diagnostic, *missing);
            });
    try
    {
        watcher->setFuture(QtConcurrent::run(&m_Services->analysisPool(),
                                             [prepare = std::move(prepare), cancelled, input, missing]
                                             {
                                                 try
                                                 {
                                                     *input = prepare(cancelled.get());
                                                     return QString{};
                                                 }
                                                 catch (const MissingDataError& error)
                                                 {
                                                     *missing = error.missing();
                                                     return QString::fromUtf8(error.what());
                                                 }
                                                 catch (const std::exception& error)
                                                 {
                                                     return QString::fromUtf8(error.what());
                                                 }
                                             }));
    }
    catch (...)
    {
        cancelled->store(true);
        m_Opening.remove(request);
        delete watcher;
        throw;
    }
    return request;
}

bool WorkspaceContext::cancelOpen(QUuid request)
{
    const auto found = m_Opening.constFind(request);
    if (found == m_Opening.cend())
        return false;
    (*found)->store(true);
    return true;
}

bool WorkspaceContext::canOpen() const
{
    return m_Opening.size() < MAX_PENDING_INPUTS;
}

WorkspaceSession& WorkspaceContext::session()
{
    return m_Session;
}

const std::shared_ptr<WorkspaceServices>& WorkspaceContext::services() const
{
    return m_Services;
}

void WorkspaceContext::attachView(QUuid document)
{
    (void)m_Session.document(document);
    if (m_Views.contains(document))
        throw ProjectError("An editor already owns this document view.");
    m_Views.insert(document);
    m_Session.showDocument(document);
}

void WorkspaceContext::detachView(QUuid document)
{
    if (m_Views.remove(document))
    {
        m_Session.cancelJobs(document);
        m_Session.hideDocument(document);
        m_Services->clearFrames(document);
    }
}

void WorkspaceContext::notifySourceChanged(QUuid source, bool mediaBindings)
{
    // Deliver after the current editor operation returns; observers may close or create views.
    Q_EMIT sourceChangeQueued(source, mediaBindings);
}

} // namespace motrack
