#include "workspace_sets.hpp"

#include "native_container.hpp"
#include "save_observation.hpp"

#include <QHash>
#include <QScopeGuard>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <string>
#include <tuple>
#include <utility>

namespace motrack
{
namespace
{

void require(bool valid)
{
    if (!valid)
    {
        throw ProjectError("Invalid operation on a project with several experiments.");
    }
}

} // namespace

// ---- Opening

OpenedSet WorkspaceSets::adopt(PreparedSet& incoming, WorkspaceActivation activation)
{
    require(!incoming.path.isEmpty() && !incoming.sources.empty() && !incoming.opened.empty());
    auto set = std::make_unique<Set>();
    set->id = QUuid::createUuid();
    set->saveId = incoming.saveId;
    set->state.reset(
        incoming.path, DocumentSourceKind::Project, {.protectedSource = incoming.original != nullptr}, incoming.opened.front());
    std::for_each(
        std::next(incoming.opened.begin()), incoming.opened.end(), [&](const KnownTarget& file) { set->state.addOpenedFile(file); });

    OpenedSet result{.set = set->id, .sources = {}};
    std::vector<std::unique_ptr<Source>> sources;
    std::vector<std::unique_ptr<Entry>> documents;
    for (const auto& prepared : incoming.sources)
    {
        require((prepared.document != nullptr) != (prepared.group != nullptr) && !prepared.experiments.empty());
        const auto members = prepared.group ? prepared.group->memberIds() : std::vector<QUuid>(1);
        require(members.size() == prepared.experiments.size());
        auto& source = *sources.emplace_back(std::make_unique<Source>());
        source.id = QUuid::createUuid();
        source.set = set->id;
        source.groupId = prepared.group ? prepared.group->groupId() : QUuid();
        source.mediaProjectPath = prepared.mediaProjectPath;
        auto& opened = result.sources.emplace_back(WorkspaceSession::OpenedSource{.source = source.id, .documents = {}});
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            auto& entry = *documents.emplace_back(std::make_unique<Entry>());
            entry.id = QUuid::createUuid();
            entry.source = &source;
            entry.member = members[i];
            entry.savedId = prepared.experiments[i].id;
            entry.stored = prepared.experiments[i].stored;
            opened.documents.push_back(entry.id);
        }
    }
    std::vector<QUuid> tabs;
    for (const auto& id : incoming.view.shown)
    {
        if (const auto found = std::ranges::find_if(documents, [&](const auto& entry) { return entry->savedId == id; });
            found != documents.end())
        {
            tabs.push_back((*found)->id);
            if (incoming.view.selected == id)
            {
                set->selected = (*found)->id;
            }
        }
    }
    if (tabs.empty())
    {
        tabs.push_back(documents.front()->id); // Otherwise the student would see nothing of the project.
    }
    if (set->selected.isNull())
    {
        set->selected = tabs.front();
    }

    // Everything that can fail, and then only moves. So nobody finds a half of the set.
    m_Session.m_Sources.reserve(m_Session.m_Sources.size() + sources.size());
    m_Session.m_Documents.reserve(m_Session.m_Documents.size() + documents.size());
    m_Session.m_Tabs.reserve(m_Session.m_Tabs.size() + tabs.size());
    m_Sets.reserve(m_Sets.size() + 1);
    m_Session.m_Files->opened(set->id, set->state.openedFiles(), set->state.saveCheckpoint(0).targets);
    for (const auto& file : incoming.unread)
    {
        m_Session.m_Files->openedForSession(file);
    }
    if (const auto& path = set->state.nativeSavePath(); !path.isEmpty())
    {
        m_Session.m_Files->savesTo(set->id, {path});
    }
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        sources[i]->standalone = std::move(incoming.sources[i].document);
        sources[i]->group = std::move(incoming.sources[i].group);
    }
    set->stopped = std::move(incoming.stopped);
    set->original = std::move(incoming.original);
    std::ranges::move(sources, std::back_inserter(m_Session.m_Sources));
    std::ranges::move(documents, std::back_inserter(m_Session.m_Documents));
    std::ranges::copy(tabs, std::back_inserter(m_Session.m_Tabs));
    m_Session.selectAdded(set->selected, activation);
    m_Sets.push_back(std::move(set));
    incoming.sources.clear();
    incoming.opening.clear(); // The session knows the files now.
    return result;
}

UnreadableSourcesError::UnreadableSourcesError(std::vector<StoppedSource> sources)
    : ProjectError("These experiments could not be opened, and saving would lose them: " + experimentNames(sources) +
                   ". Open the project again, or save the other experiments under a new name."),
      m_Sources(std::move(sources))
{}

// ---- What a set is

const WorkspaceSets::Set& WorkspaceSets::find(QUuid id) const
{
    const auto found = std::ranges::find_if(m_Sets, [id](const auto& set) { return set->id == id; });
    require(found != m_Sets.end());
    return **found;
}

WorkspaceSets::Set& WorkspaceSets::find(QUuid id)
{
    return const_cast<Set&>(std::as_const(*this).find(id));
}

std::vector<const WorkspaceSets::Entry*> WorkspaceSets::entries(QUuid set) const
{
    std::vector<const Entry*> result;
    for (const auto& entry : m_Session.m_Documents)
    {
        if (entry->source->set == set)
        {
            result.push_back(entry.get());
        }
    }
    return result;
}

bool WorkspaceSets::isShown(QUuid document) const
{
    return std::ranges::contains(m_Session.m_Tabs, document);
}

void WorkspaceSets::selected(QUuid document)
{
    if (const auto set = m_Session.findDocument(document).source->set; !set.isNull())
    {
        find(set).selected = document;
    }
}

std::vector<QUuid> WorkspaceSets::sets() const
{
    std::vector<QUuid> result;
    std::ranges::transform(m_Sets, std::back_inserter(result), [](const auto& set) { return set->id; });
    return result;
}

std::optional<QUuid> WorkspaceSets::setOf(QUuid source) const
{
    const auto set = m_Session.findSource(source).set;
    return set.isNull() ? std::nullopt : std::optional(set);
}

std::vector<QUuid> WorkspaceSets::sources(QUuid set) const
{
    std::ignore = find(set);
    std::vector<QUuid> result;
    for (const auto& source : m_Session.m_Sources)
    {
        if (source->set == set)
        {
            result.push_back(source->id);
        }
    }
    return result;
}

const QString& WorkspaceSets::sourcePath(QUuid set) const
{
    return find(set).state.sourcePath();
}

const QString& WorkspaceSets::savePath(QUuid set) const
{
    return find(set).state.nativeSavePath();
}

QUuid WorkspaceSets::saveId(QUuid set) const
{
    return find(set).saveId;
}

const std::vector<StoppedSource>& WorkspaceSets::stopped(QUuid set) const
{
    return find(set).stopped;
}

// ---- Membership

bool WorkspaceSets::add(QUuid id, QUuid sourceId)
{
    auto& set = find(id);
    auto& source = m_Session.findSource(sourceId);
    const auto experiments = entries(id).size() + m_Session.sourceDocuments(sourceId).size();
    if (!source.set.isNull() || m_Session.hasPendingOperations(sourceId) || !m_Session.recoveryPath(sourceId).isEmpty() ||
        sources(id).size() >= static_cast<std::size_t>(MAX_ENVELOPE_SOURCES) ||
        experiments > static_cast<std::size_t>(MAX_ENVELOPE_EXPERIMENTS))
    {
        return false;
    }
    source.group ? source.group->joinSet(SetContent::LacksThis) : source.standalone->joinSet(SetContent::LacksThis);
    source.set = id;
    m_Session.updateSavePaths(source); // Only the set saves it now, so its former file belongs to nobody else.
    ++set.membership;
    if (const auto active = m_Session.m_Active; active && m_Session.sourceId(*active) == sourceId)
    {
        set.selected = *active;
    }
    return true;
}

bool WorkspaceSets::remove(QUuid sourceId, WorkspaceDiscard discard)
{
    const auto& source = m_Session.findSource(sourceId);
    require(!source.set.isNull());
    auto& set = find(source.set);
    // A save of the set has its own copy of everything, and the membership shows that it is out of date. A copy is different:
    // the user could remove the source because the copy has it, and the copy can still fail.
    if (std::ranges::any_of(m_Session.sourceDocuments(sourceId), [this](QUuid document) { return isShown(document); }) ||
        std::ranges::any_of(m_Session.m_Operations,
                            [&](const auto& operation)
                            { return operation.token.source == sourceId || std::ranges::contains(operation.copied, sourceId); }) ||
        sources(set.id).size() == 1 || (discard != WorkspaceDiscard::Confirmed && WorkspaceSession::ownChanges(source)))
    {
        return false;
    }
    ++set.membership;
    erase(sourceId);
    return true;
}

void WorkspaceSets::erase(QUuid source)
{
    for (const auto document : m_Session.sourceDocuments(source))
    {
        m_Session.cancelJobs(document);
    }
    std::erase_if(m_Session.m_Documents, [source](const auto& entry) { return entry->source->id == source; });
    std::erase_if(m_Session.m_Sources, [source](const auto& owner) { return owner->id == source; });
    m_Session.m_Files->closed(source);
}

// ---- Closing

bool WorkspaceSets::isModified(QUuid id) const
{
    const auto& set = find(id);
    return set.savedMembership != set.membership || set.doubt != 0 ||
           std::ranges::any_of(m_Session.m_Sources,
                               [id](const auto& source) { return source->set == id && WorkspaceSession::ownChanges(*source); });
}

SetChanges WorkspaceSets::changes(QUuid id) const
{
    const auto& set = find(id);
    SetChanges result{.documents = {},
                      .membership = set.savedMembership != set.membership,
                      .unconfirmed = set.doubt != 0,
                      .membershipRevision = set.membership,
                      .revisions = {}};
    for (const auto* const entry : entries(id))
    {
        const auto& group = entry->source->group;
        const auto& history = group ? group->history(entry->member) : entry->source->standalone->history;
        result.revisions.emplace_back(entry->id, history.revision());
        if (history.isModified())
        {
            result.documents.push_back(entry->id);
        }
        result.membership = result.membership || (group && group->hasUnsavedMembership());
    }
    return result;
}

bool WorkspaceSets::isLastView(QUuid document) const
{
    const auto set = m_Session.findDocument(document).source->set;
    return !set.isNull() && isShown(document) &&
           std::ranges::none_of(entries(set), [&](const Entry* entry) { return entry->id != document && isShown(entry->id); });
}

bool WorkspaceSets::release(QUuid id, const std::optional<SetChanges>& agreed)
{
    const auto all = sources(id);
    if (std::ranges::any_of(entries(id), [this](const Entry* entry) { return isShown(entry->id); }) ||
        std::ranges::any_of(all, [this](QUuid source) { return m_Session.hasPendingOperations(source); }))
    {
        return false;
    }
    if (const auto now = changes(id); now.any() && agreed != now)
    {
        return false;
    }
    for (const auto source : all)
    {
        erase(source);
    }
    std::erase_if(m_Sets, [id](const auto& set) { return set->id == id; });
    m_Session.m_Files->closed(id);
    return true;
}

// ---- Saving

namespace
{

/// The IDs of one file. Each one is used once there.
class FileIds
{
  public:
    void reserve(const QUuid& id)
    {
        m_Used.insert(id);
    }
    /// The same archive can be open twice, so a wished ID can be used already.
    QUuid take(QUuid wished)
    {
        while (wished.isNull() || m_Used.contains(wished))
        {
            wished = QUuid::createUuid();
        }
        m_Used.insert(wished);
        return wished;
    }

  private:
    QSet<QUuid> m_Used;
};

} // namespace

std::vector<const WorkspaceSets::Source*> WorkspaceSets::sourcesInTabOrder(std::vector<const Source*> sources) const
{
    QHash<const Source*, std::size_t> first;
    for (std::size_t i = 0; i < m_Session.m_Tabs.size(); ++i)
    {
        const auto* const source = m_Session.findDocument(m_Session.m_Tabs[i]).source;
        if (!first.contains(source))
        {
            first.insert(source, i);
        }
    }
    const auto place = [&](const Source* source)
    {
        return first.value(source, m_Session.m_Tabs.size()); // Those without a tab come last, in their old order.
    };
    std::ranges::stable_sort(sources, {}, place);
    return sources;
}

SetSnapshot WorkspaceSets::capture(const std::vector<const Source*>& sources,
                                   const std::optional<QUuid>& selected,
                                   const std::function<QUuid(QUuid wished)>& fileId)
{
    SetSnapshot result;
    QHash<QUuid, QUuid> ids;
    for (const auto* const source : sourcesInTabOrder(sources))
    {
        auto& captured = result.sources.emplace_back(
            SetSourceSnapshot{.source = source->id, .groupId = {}, .snapshot = WorkspaceSession::snapshot(*source), .experiments = {}});
        QHash<QUuid, const Entry*> members;
        for (const auto& entry : m_Session.m_Documents)
        {
            if (entry->source == source)
            {
                members.insert(entry->member, entry.get());
            }
        }
        const auto add = [&](QUuid member)
        {
            const auto& entry = *members.value(member);
            const auto id = fileId(entry.savedId.isNull() ? member : entry.savedId);
            ids.insert(entry.id, id);
            captured.experiments.push_back({.document = entry.id, .id = id, .stored = entry.stored});
        };
        if (const auto* const group = std::get_if<ArchiveGroupSession::SaveRequest>(&captured.snapshot))
        {
            captured.groupId = fileId(source->groupId.isNull() ? group->snapshot.id : source->groupId);
            for (const auto& member : group->snapshot.members)
            {
                add(member.id);
            }
        }
        else
        {
            add({});
        }
    }
    for (const auto tab : m_Session.m_Tabs)
    {
        if (const auto id = ids.constFind(tab); id != ids.cend())
        {
            result.view.shown.push_back(*id);
        }
    }
    if (!result.view.shown.empty())
    {
        const bool shown = selected && isShown(*selected) && ids.contains(*selected);
        result.view.selected = shown ? ids.value(*selected) : result.view.shown.front();
    }
    return result;
}

void WorkspaceSets::giveFileIds(QUuid set)
{
    FileIds ids;
    const auto all = entries(set);
    for (const auto* const entry : all)
    {
        ids.reserve(entry->savedId);
        ids.reserve(entry->source->groupId);
    }
    for (const auto& entry : m_Session.m_Documents)
    {
        if (entry->source->set != set)
        {
            continue;
        }
        if (entry->savedId.isNull())
        {
            entry->savedId = ids.take(entry->member);
        }
        if (entry->source->group && entry->source->groupId.isNull())
        {
            entry->source->groupId = ids.take(entry->source->group->groupId());
        }
    }
}

std::vector<StoppedSource> WorkspaceSets::blockingSave(QUuid set) const
{
    const auto& stopped = find(set).stopped;
    const bool unreadable =
        std::ranges::any_of(stopped, [](const StoppedSource& source) { return source.problem.kind == SourceProblem::Kind::Unreadable; });
    return unreadable ? stopped : std::vector<StoppedSource>{};
}

std::optional<SetSaveRequest> WorkspaceSets::beginSave(QUuid id, SetSaveOptions options)
{
    const auto& set = find(id);
    auto leftOut = blockingSave(id);
    if (!leftOut.empty() && !std::ranges::is_permutation(leftOut, options.leaveOut, {}, &StoppedSource::id))
    {
        throw UnreadableSourcesError(std::move(leftOut));
    }
    if (m_Session.isBusy())
    {
        return std::nullopt;
    }
    giveFileIds(id);
    std::vector<const Source*> all;
    for (const auto& source : m_Session.m_Sources)
    {
        if (source->set == id)
        {
            all.push_back(source.get());
        }
    }
    const auto active = m_Session.m_Active;
    const bool own = active && m_Session.findDocument(*active).source->set == id;
    SetSaveRequest result{.operation = {.source = id, .id = QUuid::createUuid(), .cancelled = std::make_shared<std::atomic_bool>(false)},
                          .content = capture(all, own ? *active : set.selected, [](QUuid saved) { return saved; }),
                          .checkpoint = set.state.saveCheckpoint(set.membership),
                          .consent = std::move(options.consent),
                          .nameChosen = options.nameChosen,
                          .leftOut = std::move(leftOut),
                          .opened = set.state.openedFiles().front(),
                          .files = m_Session.m_Files,
                          .claim = std::make_shared<SaveClaim>(m_Session.m_Files, id),
                          .session = m_Alive};
    m_Session.m_Operations.push_back({.token = result.operation, .kind = WorkspaceSession::OperationKind::Set});
    return result;
}

bool WorkspaceSets::isPending(const WorkspaceOperation& operation, WorkspaceSession::OperationKind kind) const
{
    return std::ranges::any_of(m_Session.m_Operations,
                               [&](const auto& pending)
                               {
                                   return pending.kind == kind && pending.token.id == operation.id &&
                                          pending.token.source == operation.source && pending.token.cancelled == operation.cancelled;
                               });
}

SaveOutcome WorkspaceSets::completeSave(const SetSaveRequest& request, const QString& destination, const NativeSaveReport& report)
{
    if (report.file)
    {
        m_Written.push_back(report.file->contents().saveId);
    }
    const auto ending = qScopeGuard([&] { request.claim->release(); }); // After `savesTo`, so the file always has a user.
    if (!isPending(request.operation, WorkspaceSession::OperationKind::Set))
    {
        return SaveOutcome::Replaced;
    }
    auto& set = find(request.operation.source); // It cannot be released while its save is pending.
    const auto outcome = applySave(set, request, destination, report);
    const auto& path = set.state.nativeSavePath();
    m_Session.m_Files->savesTo(set.id, path.isEmpty() ? QStringList{} : QStringList{path});
    m_Session.finishOperation(request.operation);
    return outcome;
}

SaveOutcome WorkspaceSets::applySave(Set& set, const SetSaveRequest& request, const QString& destination, const NativeSaveReport& report)
{
    using enum NativeSaveOutcome;
    const auto* const file = report.file ? &*report.file : nullptr;
    if (file && report.observation != 0 && report.observation < set.saved)
    {
        return SaveOutcome::Superseded;
    }
    if (!file || report.observation == 0 || (report.outcome != Saved && report.outcome != SavedNotConfirmed))
    {
        if (file || report.outcome == Unclear)
        {
            // Maybe the file is not what anybody thinks. Saves that were written before this moment do not change that. If the
            // set still has sources that only its old file has, this was another file. Then the set is as it was, but an
            // earlier save to that file can still complete.
            (blockingSave(set.id).empty() ? set.doubt : set.newFileDoubt) = nextSaveObservation();
        }
        if (file)
        {
            switchMedia(request, *file, report.path, true); // The old file is gone. A copy elsewhere is better than this one.
        }
        return SaveOutcome::Failed;
    }

    const auto update =
        set.state.completeSave(request.checkpoint, set.membership, destination, {.saved = true, .observation = report.observation});
    set.savedMembership = update.native == SaveChange::Saved ? std::optional(set.membership) : std::nullopt;
    set.saved = report.observation;
    set.saveId = file->contents().saveId;
    // The new file does not have them, so they are no part of the set any more. The user agreed to that.
    std::erase_if(set.stopped, [&](const auto& source) { return std::ranges::contains(request.leftOut, source.id, &StoppedSource::id); });
    if (report.original)
    {
        m_OnlyCopies.push_back(report.original);
    }
    switchMedia(request, *file, report.path, false);
    if (std::ranges::any_of(set.damaged, [&](const auto& known) { return known.place == report.path && known.saveId == set.saveId; }))
    {
        saveElsewhere(set); // The damage of the new file was found before this.
    }
    QHash<QUuid, const WrittenExperiment*> written;
    for (const auto& experiment : file->experiments())
    {
        written.insert(experiment.id, &experiment);
    }
    for (const auto& captured : request.content.sources)
    {
        const auto found = std::ranges::find(m_Session.m_Sources, captured.source, [](const auto& source) { return source->id; });
        if (found == m_Session.m_Sources.end())
        {
            continue; // It was removed meanwhile.
        }
        NativeSaveResult result{.saved = true, .observation = report.observation};
        if (const auto* const group = std::get_if<ArchiveGroupSession::SaveRequest>(&captured.snapshot))
        {
            std::ignore = (*found)->group->completeSave(group->checkpoint, destination, result, &group->snapshot);
            continue;
        }
        const auto& document = std::get<WorkspaceDocumentSnapshot>(captured.snapshot);
        const auto& experiment = captured.experiments.front();
        const auto stored = m_Session.findDocument(experiment.document).stored;
        result.mediaLocations = stored ? stored->locations() : written.value(experiment.id)->mediaLocations;
        std::ignore = (*found)->standalone->completeSave(document.checkpoint, destination, result, &document.document.project);
    }
    if (report.outcome == SavedNotConfirmed)
    {
        set.doubt = report.observation; // Not more than two saves are pending, so no third one can lie between two doubts.
    }
    else if (report.observation > set.doubt)
    {
        set.doubt = 0;
    }
    if (set.newFileDoubt > report.observation)
    {
        set.doubt = set.newFileDoubt;
    }
    set.newFileDoubt = 0;
    return isModified(set.id) ? SaveOutcome::Stale : SaveOutcome::Saved;
}

void WorkspaceSets::switchMedia(const SetSaveRequest& request, const CheckedNativeFile& file, const QString& path, bool onlyFromThere)
{
    QHash<QUuid, const WrittenExperiment*> written;
    for (const auto& experiment : file.experiments())
    {
        written.insert(experiment.id, &experiment);
    }
    for (const auto& source : request.content.sources)
    {
        for (const auto& experiment : source.experiments)
        {
            const auto found = std::ranges::find(m_Session.m_Documents, experiment.document, [](const auto& entry) { return entry->id; });
            const auto* const saved = written.value(experiment.id);
            // A save that was begun before another one was complete is still the newer file, so its older pointer says nothing.
            if (found == m_Session.m_Documents.end() || !(*found)->stored || !saved || !saved->stored ||
                (onlyFromThere && (*found)->stored->projectFile != path))
            {
                continue;
            }
            auto next = std::make_shared<StoredDocumentMedia>();
            next->projectFile = path;
            next->saveId = file.contents().saveId;
            next->references.reserve(saved->stored->size());
            for (const auto& reference : *saved->stored)
            {
                next->references.push_back(
                    {.index = reference.media,
                     .media = {.record = file.media().at(static_cast<std::size_t>(reference.media)), .name = reference.name}});
            }
            (*found)->stored = std::move(next);
        }
    }
}

// ---- Damage

void DamagedFile::protect(std::shared_ptr<const ProtectedOriginal> original)
{
    const std::scoped_lock lock(m_Mutex);
    m_Original = std::move(original);
}

void WorkspaceSets::saveElsewhere(Set& set)
{
    set.state.saveNowhere();
    m_Session.m_Files->savesTo(set.id, {});
}

std::optional<ProtectionRequest> WorkspaceSets::mediaDamaged(const StoredMediaDamage& damage)
{
    std::shared_ptr<DamagedFile> file;
    std::optional<NativeContents> contents;
    // Nobody here knows this version yet, because its save is not complete or another program wrote it. After its save, the
    // sets say whether it still counts. The reader can have opened it for a version before that.
    const bool isNew = damage.newContents && !std::ranges::contains(m_Written, damage.saveId);
    for (const auto& owned : m_Sets)
    {
        auto& set = *owned;
        if (std::ranges::any_of(set.damaged,
                                [&](const auto& known) { return known.place == damage.projectFile && known.saveId == damage.saveId; }))
        {
            continue;
        }
        bool current = false;  // The set reads its media from this version.
        bool replaced = false; // It reads from this place, but a save has put another version there.
        for (const auto* const entry : entries(set.id))
        {
            if (entry->stored && entry->stored->projectFile == damage.projectFile)
            {
                (entry->stored->saveId == damage.saveId || isNew ? current : replaced) = true;
            }
        }
        const auto targets = set.state.saveCheckpoint(0).targets->files(model::SaveTarget::Native);
        const auto isDamaged = [&](const KnownTarget& target)
        {
            return target.place == damage.projectFile && target.state.native && target.state.native->saveId == damage.saveId;
        };
        const auto& opened = set.state.openedFiles();
        const auto openedFile = std::ranges::find_if(opened, isDamaged);
        const auto target = std::ranges::find_if(targets, isDamaged);
        if (!current && (replaced || (openedFile == opened.end() && target == targets.end())))
        {
            continue;
        }
        if (!contents)
        {
            contents = target != targets.end()      ? target->state.native
                       : openedFile != opened.end() ? openedFile->state.native
                                                    : damage.newContents;
        }
        // Maybe none of its sources has media from there any more, but the next save would still replace the file.
        if (current || set.saveId == damage.saveId)
        {
            saveElsewhere(set);
            if (set.original && set.original->physicalPath == damage.projectFile)
            {
                continue; // That was known when the project was opened.
            }
        }
        if (!file)
        {
            file = std::make_shared<DamagedFile>();
        }
        set.damaged.push_back({.place = damage.projectFile, .saveId = damage.saveId, .file = file});
    }
    return file && contents ? std::optional(ProtectionRequest{.damage = damage, .contents = *std::move(contents), .file = file})
                            : std::nullopt;
}

ProtectionAnswer protectDamagedFile(const ProtectionRequest& request, const std::atomic_bool* cancelled)
{
    const auto file = request.file.lock();
    if (!file)
    {
        return ProtectionAnswer::Closed;
    }
    const auto& place = request.damage.projectFile;
    try
    {
        // If the file itself is damaged, nobody can compare it. The reader has found that nobody has replaced it.
        file->protect(request.damage.media ? protectNativeFile(place, request.contents, cancelled)
                                           : protectKnownFile(place, request.contents));
    }
    catch (const ContainerReadError&)
    {
        return ProtectionAnswer::Changed;
    }
    catch (const DestinationCheckCancelled&)
    {
        return ProtectionAnswer::Closed;
    }
    catch (const ProjectError&)
    {
        file->protect(protectKnownFile(place, request.contents));
    }
    return ProtectionAnswer::Protected;
}

// ---- Copies

std::vector<StoppedSource> WorkspaceSets::missingForCopy() const
{
    std::vector<StoppedSource> result;
    for (const auto& set : m_Sets)
    {
        std::ranges::copy(set->stopped, std::back_inserter(result));
    }
    return result;
}

std::optional<SetCopyRequest>
WorkspaceSets::beginCopy(std::vector<const Source*> sources, const std::optional<QUuid>& selected, SetSaveOptions options)
{
    if (m_Session.isBusy())
    {
        return std::nullopt;
    }
    FileIds ids;
    const auto id = QUuid::createUuid(); // No source has it, so the result can complete nothing.
    SetCopyRequest result{.operation = {.source = id, .id = id, .cancelled = std::make_shared<std::atomic_bool>(false)},
                          .content = capture(sources, selected, [&](QUuid wished) { return ids.take(wished); }),
                          .files = m_Session.m_Files,
                          .consent = std::move(options.consent),
                          .nameChosen = options.nameChosen,
                          .session = m_Alive};
    std::vector<QUuid> copied;
    std::ranges::transform(sources, std::back_inserter(copied), &Source::id);
    m_Session.m_Operations.push_back(
        {.token = result.operation, .kind = WorkspaceSession::OperationKind::SetCopy, .copied = std::move(copied)});
    return result;
}

std::optional<SetCopyRequest> WorkspaceSets::beginCopy(SetSaveOptions options)
{
    require(!m_Session.m_Sources.empty());
    if (const auto missing = missingForCopy(); !missing.empty())
    {
        throw ProjectError("These experiments could not be opened, so a copy would miss them: " + experimentNames(missing) + ".");
    }
    std::vector<const Source*> all;
    std::ranges::transform(m_Session.m_Sources, std::back_inserter(all), [](const auto& source) { return source.get(); });
    return beginCopy(std::move(all), m_Session.m_Active, std::move(options));
}

std::optional<SetCopyRequest> WorkspaceSets::beginCopy(QUuid document, SetSaveOptions options)
{
    return beginCopy(std::vector<const Source*>{m_Session.findDocument(document).source}, document, std::move(options));
}

bool WorkspaceSets::completeCopy(const SetCopyRequest& request)
{
    if (!isPending(request.operation, WorkspaceSession::OperationKind::SetCopy))
    {
        return false;
    }
    m_Session.finishOperation(request.operation);
    return true;
}

} // namespace motrack
