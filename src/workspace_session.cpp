#include "workspace_session.hpp"

#include "media_export.hpp"
#include "model/commands.hpp"
#include "tracker_archive.hpp"
#include "workspace_sets.hpp"

#include <QDir>

#include <algorithm>
#include <cmath>
#include <utility>

namespace motrack
{
namespace
{

constexpr std::size_t MAX_PENDING_SAVES = 2;

void require(bool valid)
{
    if (!valid)
        throw ProjectError("Invalid workspace operation.");
}

void cancel(const std::shared_ptr<std::atomic_bool>& flag)
{
    if (flag)
        flag->store(true);
}

WorkspaceOperation newOperation(QUuid source)
{
    return {.source = source, .id = QUuid::createUuid(), .cancelled = std::make_shared<std::atomic_bool>(false)};
}

} // namespace

WorkspaceSession::WorkspaceSession(std::function<void(QUuid)> jobsCancelled)
    : m_JobsCancelled(std::move(jobsCancelled)), m_Sets(std::make_unique<WorkspaceSets>(*this))
{}

WorkspaceSession::~WorkspaceSession()
{
    for (const auto& entry : m_Documents)
        for (const auto& flag : entry->jobs)
            cancel(flag);
    for (const auto& operation : m_Operations)
        cancel(operation.token.cancelled);
}

WorkspaceSets& WorkspaceSession::sets() noexcept
{
    return *m_Sets;
}

const WorkspaceSets& WorkspaceSession::sets() const noexcept
{
    return *m_Sets;
}

std::shared_ptr<const StoredDocumentMedia> WorkspaceSession::storedMedia(QUuid document) const
{
    return findDocument(document).stored;
}

std::optional<MediaExportRequest> WorkspaceSession::mediaExport(QUuid document) const
{
    const auto& stored = findDocument(document).stored;
    if (!stored)
    {
        return std::nullopt;
    }
    MediaExportRequest request{
        .stored = stored, .document = document, .files = m_Files, .linked = {}, .cancelled = std::make_shared<std::atomic_bool>(false)};
    for (const auto& entry : m_Documents)
    {
        if (entry->stored)
        {
            continue;
        }
        const auto& content = this->document(entry->id);
        if (!content.archivePayload)
        {
            request.linked.push_back({.projectPath = entry->source->mediaProjectPath,
                                      .references = content.project.media().references,
                                      .locations = content.mediaLocations});
        }
    }
    return request;
}

void WorkspaceSession::reserveAddition(std::size_t count)
{
    m_Sources.reserve(m_Sources.size() + 1);
    m_Documents.reserve(m_Documents.size() + count);
    m_Tabs.reserve(m_Tabs.size() + count);
}

void WorkspaceSession::selectAdded(QUuid id, WorkspaceActivation activation)
{
    if (!m_Active || activation == WorkspaceActivation::SelectNew)
        m_Active = id;
}

WorkspaceSession::OpenedSource
WorkspaceSession::addDocument(std::unique_ptr<DocumentSession>& incoming, const QString& mediaProjectPath, WorkspaceActivation activation)
{
    require(incoming && !incoming->sourcePath().isEmpty() && !mediaProjectPath.isEmpty());
    auto source = std::make_unique<Source>();
    source->id = QUuid::createUuid();
    source->mediaProjectPath = mediaProjectPath;
    auto entry = std::make_unique<Entry>();
    entry->id = QUuid::createUuid();
    entry->source = source.get();
    OpenedSource result{.source = source->id, .documents = {entry->id}};
    reserveAddition(1);
    m_Files->opened(source->id, incoming->openedFiles(), incoming->saveCheckpoint().targets);
    source->standalone = std::move(incoming);
    updateSavePaths(*source);
    m_Sources.push_back(std::move(source));
    m_Documents.push_back(std::move(entry));
    m_Tabs.push_back(result.documents.front());
    selectAdded(result.documents.front(), activation);
    return result;
}

WorkspaceSession::OpenedSource WorkspaceSession::addGroup(std::unique_ptr<ArchiveGroupSession>& incoming, WorkspaceActivation activation)
{
    require(incoming && !incoming->memberIds().empty());
    auto source = std::make_unique<Source>();
    source->id = QUuid::createUuid();
    OpenedSource result{.source = source->id, .documents = {}};
    std::vector<std::unique_ptr<Entry>> entries;
    for (const auto member : incoming->memberIds())
    {
        auto entry = std::make_unique<Entry>();
        entry->id = QUuid::createUuid();
        entry->member = member;
        entry->source = source.get();
        result.documents.push_back(entry->id);
        entries.push_back(std::move(entry));
    }
    reserveAddition(entries.size());
    m_Files->opened(source->id, incoming->openedFiles(), incoming->m_SaveState.saveCheckpoint(0).targets);
    source->group = std::move(incoming);
    updateSavePaths(*source);
    m_Sources.push_back(std::move(source));
    for (auto& entry : entries)
    {
        m_Tabs.push_back(entry->id);
        m_Documents.push_back(std::move(entry));
    }
    selectAdded(result.documents.front(), activation);
    return result;
}

QUuid WorkspaceSession::appendMember(QUuid sourceId, std::unique_ptr<DocumentSession>& incoming, WorkspaceActivation activation)
{
    auto& source = findSource(sourceId);
    require(source.group != nullptr);
    auto entry = std::make_unique<Entry>();
    entry->id = QUuid::createUuid();
    entry->source = &source;
    reserveAddition(1);
    entry->member = source.group->append(incoming);
    if (!source.set.isNull())
        source.group->joinSet(SetContent::HasThis); // The new member could have made it a pair.
    const auto id = entry->id;
    m_Documents.push_back(std::move(entry));
    m_Tabs.push_back(id);
    selectAdded(id, activation);
    if (m_Active == id)
        m_Sets->selected(id);
    m_Files->opened(source.id, source.group->openedFiles(), source.group->m_SaveState.saveCheckpoint(0).targets);
    return id;
}

const WorkspaceSession::Entry& WorkspaceSession::findDocument(QUuid id) const
{
    const auto found = std::ranges::find_if(m_Documents, [id](const auto& entry) { return entry->id == id; });
    require(found != m_Documents.end());
    return **found;
}

WorkspaceSession::Entry& WorkspaceSession::findDocument(QUuid id)
{
    return const_cast<Entry&>(std::as_const(*this).findDocument(id));
}

const WorkspaceSession::Source& WorkspaceSession::findSource(QUuid id) const
{
    const auto found = std::ranges::find_if(m_Sources, [id](const auto& source) { return source->id == id; });
    require(found != m_Sources.end());
    return **found;
}

WorkspaceSession::Source& WorkspaceSession::findSource(QUuid id)
{
    return const_cast<Source&>(std::as_const(*this).findSource(id));
}

const WorkspaceDocument& WorkspaceSession::document(QUuid id) const
{
    const auto& entry = findDocument(id);
    return entry.source->group ? entry.source->group->document(entry.member) : entry.source->standalone->document;
}

model::TrackerDocument& WorkspaceSession::project(QUuid id)
{
    auto& entry = findDocument(id);
    return entry.source->group ? entry.source->group->project(entry.member) : entry.source->standalone->document.project;
}

std::shared_ptr<const LegacyProject> WorkspaceSession::legacyView(QUuid id) const
{
    const auto& entry = findDocument(id);
    return entry.source->group ? motrack::legacyView(*entry.source->group, entry.member) : motrack::legacyView(*entry.source->standalone);
}

TrackEdits& WorkspaceSession::history(QUuid id)
{
    auto& entry = findDocument(id);
    return entry.source->group ? entry.source->group->history(entry.member) : entry.source->standalone->history;
}

QUuid WorkspaceSession::sourceId(QUuid id) const
{
    return findDocument(id).source->id;
}

std::vector<QUuid> WorkspaceSession::sources() const
{
    std::vector<QUuid> result;
    result.reserve(m_Sources.size());
    for (const auto& source : m_Sources)
        result.push_back(source->id);
    return result;
}

std::vector<QUuid> WorkspaceSession::sourceDocuments(QUuid id) const
{
    (void)findSource(id);
    std::vector<QUuid> result;
    for (const auto& document : m_Documents)
        if (document->source->id == id)
            result.push_back(document->id);
    return result;
}

bool WorkspaceSession::hasPendingOperations(QUuid id) const
{
    const auto set = findSource(id).set;
    return std::ranges::any_of(m_Operations,
                               [&](const auto& operation)
                               {
                                   return operation.token.source == id || (!set.isNull() && operation.token.source == set) ||
                                          std::ranges::contains(operation.copied, id);
                               });
}

bool WorkspaceSession::isBusy() const noexcept
{
    return m_Operations.size() >= MAX_PENDING_SAVES;
}

bool WorkspaceSession::restoreSavedDocument(QUuid id)
{
    auto& entry = findDocument(id);
    if (std::ranges::find(m_Tabs, id) != m_Tabs.end() || hasPendingOperations(entry.source->id))
        return false;
    const bool restored =
        entry.source->group ? entry.source->group->restoreSavedMember(entry.member) : entry.source->standalone->restoreSavedProject();
    if (restored)
        cancelJobs(id);
    return restored;
}

bool WorkspaceSession::canRestoreSavedDocument(QUuid id) const
{
    const auto& entry = findDocument(id);
    return !hasPendingOperations(entry.source->id) && (entry.source->group ? entry.source->group->canRestoreSavedMember(entry.member)
                                                                           : entry.source->standalone->canRestoreSavedProject());
}

const QString& WorkspaceSession::sourcePath(QUuid id) const
{
    const auto& source = findSource(id);
    return source.group ? source.group->sourcePath() : source.standalone->sourcePath();
}

QString WorkspaceSession::mediaProjectPath(QUuid id) const
{
    const auto& entry = findDocument(id);
    if (entry.source->group)
        return QDir(document(id).archivePayload->root()).absoluteFilePath("archive.trk");
    return entry.source->mediaProjectPath;
}

DocumentSession::SaveCheckpoint WorkspaceSession::documentCheckpoint(QUuid id) const
{
    const auto& entry = findDocument(id);
    if (!entry.source->group)
        return entry.source->standalone->saveCheckpoint();
    auto checkpoint = entry.source->group->findMember(entry.member).session->saveCheckpoint();
    const auto source = entry.source->group->m_SaveState.saveCheckpoint(0);
    checkpoint.recoveryTransactions = source.recoveryTransactions;
    checkpoint.nativeInvalidation = source.nativeInvalidation;
    checkpoint.trackerInvalidation = source.trackerInvalidation;
    checkpoint.targets = source.targets;
    checkpoint.othersSave = source.othersSave;
    return checkpoint;
}

WorkspaceJobToken WorkspaceSession::beginMovieIndex(QUuid id)
{
    auto& entry = findDocument(id);
    auto& document =
        entry.source->group ? entry.source->group->findMember(entry.member).session->document : entry.source->standalone->document;
    require(document.project.media().references.size() == 1);
    auto token = beginJob(id, WorkspaceJob::MediaIndex);
    document.movie = true;
    return token;
}

bool WorkspaceSession::applyMovieIndex(const WorkspaceJobToken& token,
                                       std::vector<double> frameTimes,
                                       int frameCount,
                                       std::shared_ptr<const MovieTimeline> timeline,
                                       FrameTimeBase timeBase)
{
    if (token.kind != WorkspaceJob::MediaIndex || !accepts(token) || frameCount <= 0 || !std::cmp_equal(frameCount, frameTimes.size()) ||
        frameTimes.front() != 0.0 || !std::ranges::all_of(frameTimes, [](double time) { return std::isfinite(time); }) ||
        std::ranges::adjacent_find(frameTimes, [](double previous, double next) { return previous >= next; }) != frameTimes.end())
        return false;
    auto& entry = findDocument(token.document);
    auto& session = entry.source->group ? *entry.source->group->findMember(entry.member).session : *entry.source->standalone;
    auto& document = session.document;
    // The discovered extent is not an edit: a document operation that leaves the history and its save heads alone.
    // It is installed first, because building and installing it can fail to allocate; nothing has changed then. The
    // index fields after it are only moved or copied by value.
    if (const auto extent = indexedMediaExtent(document.project, frameCount))
        session.updateProject(model::adoptMediaExtent(document.project, extent));
    document.movie = true;
    document.movieTimeline = std::move(timeline);
    document.movieFrameTimes = std::move(frameTimes);
    document.movieTimeBase = timeBase;
    return true;
}

bool WorkspaceSession::isModified(QUuid id) const
{
    const auto& source = findSource(id);
    return source.set.isNull() ? ownChanges(source) : m_Sets->isModified(source.set);
}

bool WorkspaceSession::ownChanges(const Source& source)
{
    return source.group ? source.group->isModified() : source.standalone->isModified();
}

bool WorkspaceSession::requiresPairedSave(QUuid id) const
{
    const auto& source = findSource(id);
    return source.group ? source.group->requiresPairedSave() : source.standalone->requiresPairedSave();
}

const QString& WorkspaceSession::nativeSavePath(QUuid id) const
{
    const auto& source = findSource(id);
    if (!source.set.isNull())
        return m_Sets->savePath(source.set);
    return source.group ? source.group->nativeSavePath() : source.standalone->nativeSavePath();
}

const QString& WorkspaceSession::standardSavePath(QUuid id) const
{
    const auto& source = findSource(id);
    return source.group ? source.group->standardSavePath() : source.standalone->standardSavePath();
}

const QString& WorkspaceSession::recoveryPath(QUuid id) const
{
    const auto& source = findSource(id);
    return source.group ? source.group->recoveryPath() : source.standalone->recoveryPath();
}

const std::vector<QUuid>& WorkspaceSession::tabs() const noexcept
{
    return m_Tabs;
}

std::optional<QUuid> WorkspaceSession::activeDocument() const noexcept
{
    return m_Active;
}

void WorkspaceSession::showDocument(QUuid id)
{
    (void)findDocument(id);
    if (std::ranges::find(m_Tabs, id) == m_Tabs.end())
        m_Tabs.push_back(id);
    m_Active = id;
    m_Sets->selected(id);
}

void WorkspaceSession::hideDocument(QUuid id)
{
    (void)findDocument(id);
    const auto found = std::ranges::find(m_Tabs, id);
    if (found == m_Tabs.end())
        return;
    const auto position = static_cast<std::size_t>(found - m_Tabs.begin());
    m_Tabs.erase(found);
    if (m_Active != id)
        return;
    m_Active = m_Tabs.empty() ? std::nullopt : std::optional(m_Tabs[std::min(position, m_Tabs.size() - 1)]);
    if (m_Active)
        m_Sets->selected(*m_Active);
}

void WorkspaceSession::moveDocument(QUuid id, std::size_t position)
{
    const auto found = std::ranges::find(m_Tabs, id);
    require(found != m_Tabs.end() && position < m_Tabs.size());
    const auto from = static_cast<std::size_t>(found - m_Tabs.begin());
    if (from < position)
        std::rotate(found, found + 1, m_Tabs.begin() + static_cast<std::ptrdiff_t>(position + 1));
    else
        std::rotate(m_Tabs.begin() + static_cast<std::ptrdiff_t>(position), found, found + 1);
}

void WorkspaceSession::addOriginal(const QString& path)
{
    m_Files->openedForSession(UnreadFile{.place = QFileInfo(path).absoluteFilePath()});
}

void WorkspaceSession::addOriginal(const KnownTarget& file)
{
    m_Files->openedForSession(std::vector{file});
}

bool WorkspaceSession::releaseSource(QUuid id, WorkspaceDiscard discard)
{
    if (!findSource(id).set.isNull() || std::ranges::any_of(m_Tabs, [&](QUuid tab) { return sourceId(tab) == id; }) ||
        std::ranges::any_of(m_Operations, [id](const auto& op) { return op.token.source == id || std::ranges::contains(op.copied, id); }) ||
        (discard != WorkspaceDiscard::Confirmed && isModified(id)))
        return false;
    cancelSourceWork(id);
    std::erase_if(m_Documents, [id](const auto& entry) { return entry->source->id == id; });
    std::erase_if(m_Sources, [id](const auto& source) { return source->id == id; });
    m_Files->closed(id);
    return true;
}

WorkspaceJobToken WorkspaceSession::beginJob(QUuid id, WorkspaceJob kind)
{
    auto& entry = findDocument(id);
    const auto index = static_cast<std::size_t>(kind);
    require(index < entry.jobs.size());
    auto flag = std::make_shared<std::atomic_bool>(false);
    cancel(entry.jobs[index]);
    entry.jobs[index] = flag;
    return {.document = id, .kind = kind, .cancelled = std::move(flag)};
}

bool WorkspaceSession::accepts(const WorkspaceJobToken& token) const
{
    if (!token.cancelled || token.cancelled->load())
        return false;
    const auto found = std::ranges::find_if(m_Documents, [&](const auto& entry) { return entry->id == token.document; });
    const auto index = static_cast<std::size_t>(token.kind);
    return found != m_Documents.end() && index < (*found)->jobs.size() && (*found)->jobs[index] == token.cancelled;
}

bool WorkspaceSession::finishJob(const WorkspaceJobToken& token)
{
    if (!accepts(token))
        return false;
    cancel(token.cancelled);
    return true;
}

void WorkspaceSession::cancelJobs(QUuid id)
{
    for (const auto& flag : findDocument(id).jobs)
        cancel(flag);
    if (m_JobsCancelled)
        m_JobsCancelled(id);
}

void WorkspaceSession::stopActivity(QUuid id)
{
    const auto& jobs = findDocument(id).jobs;
    cancel(jobs[static_cast<std::size_t>(WorkspaceJob::AutoTrack)]);
    cancel(jobs[static_cast<std::size_t>(WorkspaceJob::Playback)]);
    if (m_JobsCancelled)
        m_JobsCancelled(id);
}

void WorkspaceSession::cancelSourceWork(QUuid id)
{
    const auto set = findSource(id).set;
    for (const auto& entry : m_Documents)
        if (entry->source->id == id)
            cancelJobs(entry->id);
    for (const auto& operation : m_Operations)
        if (operation.token.source == id || (!set.isNull() && operation.token.source == set) || std::ranges::contains(operation.copied, id))
            cancel(operation.token.cancelled);
}

std::variant<WorkspaceDocumentSnapshot, ArchiveGroupSession::SaveRequest> WorkspaceSession::snapshot(const Source& source)
{
    if (source.group)
        return source.group->prepareSave();
    return WorkspaceDocumentSnapshot{.document = source.standalone->document,
                                     .mediaProjectPath = source.mediaProjectPath,
                                     .checkpoint = source.standalone->saveCheckpoint()};
}

std::optional<WorkspaceTrackerRequest> WorkspaceSession::beginTrackerSave(QUuid id, TrackerSaveOptions options)
{
    const auto& source = *findDocument(id).source;
    // A Tracker file could only name this media, and nobody could find it there.
    if (std::ranges::any_of(m_Documents, [&](const auto& entry) { return entry->source == &source && entry->stored; }))
        throw ProjectError("The media of this experiment is inside the project file, so a Tracker file cannot use it.");
    if (isBusy())
        return std::nullopt;
    WorkspaceTrackerRequest result{
        .operation = newOperation(source.id), .snapshot = snapshot(source), .files = m_Files, .options = std::move(options)};
    m_Operations.push_back({.token = result.operation, .kind = OperationKind::TrackerFile});
    return result;
}

bool WorkspaceSession::completeTrackerSave(const WorkspaceTrackerRequest& request)
{
    if (!operationSource(request.operation, OperationKind::TrackerFile))
        return false;
    finishOperation(request.operation);
    return true;
}

void WorkspaceSession::updateSavePaths(const Source& source)
{
    QStringList paths = source.group ? QStringList{source.group->nativeSavePath(), source.group->standardSavePath()}
                                     : QStringList{source.standalone->nativeSavePath(), source.standalone->standardSavePath()};
    paths.removeAll(QString{});
    m_Files->savesTo(source.id, paths);
}

std::optional<WorkspaceSaveRequest> WorkspaceSession::beginSave(QUuid id, std::vector<TargetConflict> consent)
{
    const auto& source = *findDocument(id).source;
    require(source.set.isNull()); // It would write only this source over the file with all of them.
    if (isBusy())
        return std::nullopt;
    WorkspaceSaveRequest result{.operation = {}, .snapshot = snapshot(source), .consent = std::move(consent)};
    result.operation = newOperation(source.id);
    m_Operations.push_back({.token = result.operation, .kind = OperationKind::Save});
    return result;
}

std::optional<WorkspaceRecoveryRequest> WorkspaceSession::beginRecovery(QUuid id)
{
    const auto& source = *findDocument(id).source;
    if (isBusy() || recoveryPath(source.id).isEmpty())
        return std::nullopt;
    WorkspaceRecoveryRequest result{.operation = {}, .checkpoint = {}, .path = recoveryPath(source.id), .transaction = {}};
    if (source.group)
    {
        auto checkpoint = source.group->saveCheckpoint();
        result.transaction = checkpoint.group.recoveryTransactions.value(result.path);
        result.checkpoint = std::move(checkpoint);
    }
    else
    {
        auto checkpoint = source.standalone->saveCheckpoint();
        result.transaction = checkpoint.recoveryTransactions.value(result.path);
        result.checkpoint = std::move(checkpoint);
    }
    result.operation = newOperation(source.id);
    m_Operations.push_back({.token = result.operation, .kind = OperationKind::Recovery});
    return result;
}

WorkspaceSession::Source* WorkspaceSession::operationSource(const WorkspaceOperation& token, OperationKind kind)
{
    const auto found = std::ranges::find_if(
        m_Operations,
        [&](const auto& op)
        { return op.token.source == token.source && op.token.id == token.id && op.token.cancelled == token.cancelled && op.kind == kind; });
    return found == m_Operations.end() ? nullptr : &findSource(token.source);
}

void WorkspaceSession::finishOperation(const WorkspaceOperation& token)
{
    cancel(token.cancelled);
    std::erase_if(m_Operations, [&](const auto& op) { return op.token.id == token.id; });
}

SaveOutcome WorkspaceSession::completeSave(const WorkspaceSaveRequest& request, const QString& destination, const NativeSaveResult& result)
{
    auto* source = operationSource(request.operation, OperationKind::Save);
    if (!source)
        return SaveOutcome::Replaced;
    const auto outcome = source->group
                             ? source->group->completeSave(std::get<ArchiveGroupSession::SaveRequest>(request.snapshot).checkpoint,
                                                           destination,
                                                           result,
                                                           &std::get<ArchiveGroupSession::SaveRequest>(request.snapshot).snapshot)
                             : source->standalone->completeSave(std::get<WorkspaceDocumentSnapshot>(request.snapshot).checkpoint,
                                                                destination,
                                                                result,
                                                                &std::get<WorkspaceDocumentSnapshot>(request.snapshot).document.project);
    updateSavePaths(*source);
    finishOperation(request.operation);
    return outcome;
}

SaveOutcome WorkspaceSession::completePairedSave(const WorkspaceSaveRequest& request, const PairedSaveResult& result)
{
    auto* source = operationSource(request.operation, OperationKind::Save);
    if (!source)
        return SaveOutcome::Replaced;
    const auto outcome =
        source->group ? source->group->completePairedSave(std::get<ArchiveGroupSession::SaveRequest>(request.snapshot).checkpoint,
                                                          result,
                                                          &std::get<ArchiveGroupSession::SaveRequest>(request.snapshot).snapshot)
                      : source->standalone->completePairedSave(std::get<WorkspaceDocumentSnapshot>(request.snapshot).checkpoint,
                                                               result,
                                                               &std::get<WorkspaceDocumentSnapshot>(request.snapshot).document.project);
    updateSavePaths(*source);
    finishOperation(request.operation);
    return outcome;
}

SaveOutcome WorkspaceSession::completeRecovery(const WorkspaceRecoveryRequest& request, const PairedSaveResult& result)
{
    auto* source = operationSource(request.operation, OperationKind::Recovery);
    if (!source)
        return SaveOutcome::Replaced;
    const auto outcome =
        source->group
            ? source->group->completePairedRecovery(std::get<ArchiveGroupSession::SaveCheckpoint>(request.checkpoint), request.path, result)
            : source->standalone->completePairedRecovery(
                  std::get<DocumentSession::SaveCheckpoint>(request.checkpoint), request.path, result);
    updateSavePaths(*source);
    finishOperation(request.operation);
    return outcome;
}

namespace
{
SaveExpectation expectation(const WorkspaceSaveRequest& request, const std::shared_ptr<SaveTargets>& targets)
{
    return {.targets = targets, .consent = request.consent, .nameChosen = request.nameChosen};
}
} // namespace

NativeSaveResult writeWorkspaceNative(const WorkspaceSaveRequest& request, const QString& path, const PairedSaveObserver& observer)
{
    if (const auto* group = std::get_if<ArchiveGroupSession::SaveRequest>(&request.snapshot))
        return writeNativeArchiveGroup(
            path, group->snapshot, request.operation.cancelled.get(), observer, expectation(request, group->checkpoint.group.targets));
    const auto& snapshot = std::get<WorkspaceDocumentSnapshot>(request.snapshot);
    auto document = snapshot.document;
    refreshWorkspaceMediaLocations(document, snapshot.mediaProjectPath);
    rebaseWorkspaceMedia(document, snapshot.mediaProjectPath, path);
    return writeNativeDocument(
        path, document, request.operation.cancelled.get(), observer, expectation(request, snapshot.checkpoint.targets));
}

PairedSaveResult writeWorkspacePair(const WorkspaceSaveRequest& request, const QString& path, const PairedSaveObserver& observer)
{
    if (const auto* group = std::get_if<ArchiveGroupSession::SaveRequest>(&request.snapshot))
        return writePairedArchiveGroup(
            path, group->snapshot, request.operation.cancelled.get(), observer, expectation(request, group->checkpoint.group.targets));
    const auto& snapshot = std::get<WorkspaceDocumentSnapshot>(request.snapshot);
    return writePairedDocuments(path,
                                snapshot.document,
                                snapshot.mediaProjectPath,
                                request.operation.cancelled.get(),
                                observer,
                                expectation(request, snapshot.checkpoint.targets));
}

TrackerSaveResult writeWorkspaceTracker(const WorkspaceTrackerRequest& request, const QString& path, const PairedSaveObserver& observer)
{
    const auto* cancelled = request.operation.cancelled.get();
    if (const auto* group = std::get_if<ArchiveGroupSession::SaveRequest>(&request.snapshot))
        return writeTrackerFile(path, group->snapshot, *request.files, request.options, cancelled, observer);
    const auto& snapshot = std::get<WorkspaceDocumentSnapshot>(request.snapshot);
    return writeTrackerFile(path, snapshot.document, snapshot.mediaProjectPath, *request.files, request.options, cancelled, observer);
}

PairedSaveResult recoverWorkspacePair(const WorkspaceRecoveryRequest& request, const PairedSaveObserver& observer)
{
    const auto* group = std::get_if<ArchiveGroupSession::SaveCheckpoint>(&request.checkpoint);
    const auto& targets = group ? group->group.targets : std::get<DocumentSession::SaveCheckpoint>(request.checkpoint).targets;
    return recoverPairedDocuments(request.path,
                                  request.operation.cancelled.get(),
                                  observer,
                                  request.transaction,
                                  {.targets = targets, .standardPath = request.replacing});
}

} // namespace motrack
