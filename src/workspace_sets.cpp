#include "workspace_sets.hpp"

#include <algorithm>
#include <iterator>
#include <tuple>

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

bool WorkspaceSets::usesOperation(QUuid set) const
{
    return std::ranges::any_of(m_Session.m_Operations, [set](const auto& operation) { return operation.token.source == set; });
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
    ++set.membership;
    if (const auto active = m_Session.m_Active; active && m_Session.sourceId(*active) == sourceId)
    {
        set.selected = *active;
    }
    m_Session.updateSavePaths(source);
    return true;
}

bool WorkspaceSets::remove(QUuid sourceId, WorkspaceDiscard discard)
{
    const auto& source = m_Session.findSource(sourceId);
    require(!source.set.isNull());
    auto& set = find(source.set);
    // A save of the set has its own copy of everything, and the membership shows that it is out of date.
    if (std::ranges::any_of(m_Session.sourceDocuments(sourceId), [this](QUuid document) { return isShown(document); }) ||
        std::ranges::any_of(m_Session.m_Operations, [&](const auto& operation) { return operation.token.source == sourceId; }) ||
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
    return set.savedMembership != set.membership ||
           std::ranges::any_of(m_Session.m_Sources,
                               [id](const auto& source) { return source->set == id && WorkspaceSession::ownChanges(*source); });
}

SetChanges WorkspaceSets::changes(QUuid id) const
{
    const auto& set = find(id);
    SetChanges result{.documents = {},
                      .membership = set.savedMembership != set.membership,
                      .unconfirmed = false,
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
    if (std::ranges::any_of(entries(id), [this](const Entry* entry) { return isShown(entry->id); }) || usesOperation(id) ||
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

} // namespace motrack
