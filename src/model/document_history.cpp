#include "model/document_history.hpp"

#include <algorithm>
#include <atomic>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <variant>

namespace motrack::model
{
namespace
{

std::uint64_t nextRuntimeIdentity() noexcept
{
    static std::atomic<std::uint64_t> counter{0};
    return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::size_t index(SaveTarget target) noexcept
{
    return static_cast<std::size_t>(target);
}

} // namespace

DocumentHistory::DocumentHistory() : m_RuntimeIdentity(nextRuntimeIdentity())
{}

std::uint64_t DocumentHistory::runtimeIdentity() const noexcept
{
    return m_RuntimeIdentity;
}

std::uint64_t DocumentHistory::revision() const noexcept
{
    return m_Revision;
}

std::uint64_t DocumentHistory::documentRevision() const noexcept
{
    return m_DocumentRevision;
}

std::uint64_t DocumentHistory::assignmentCount() const noexcept
{
    return m_AssignmentCount;
}

bool DocumentHistory::canUndo() const noexcept
{
    return m_Head != 0;
}

bool DocumentHistory::canRedo() const noexcept
{
    return m_Head < m_Entries.size();
}

const Command* DocumentHistory::stepCommand(HistoryStep step) const noexcept
{
    const bool undo = step == HistoryStep::Undo;
    if (undo ? !canUndo() : !canRedo())
    {
        return nullptr;
    }
    const auto& entry = m_Entries[undo ? m_Head - 1 : m_Head];
    return entry.unchanged ? nullptr : &entry.next;
}

std::vector<AffectedObject> DocumentHistory::affectedObjects(HistoryStep step) const
{
    const bool undo = step == HistoryStep::Undo;
    if (undo ? !canUndo() : !canRedo())
    {
        return {};
    }
    std::vector<AffectedObject> affected;
    struct Touched
    {
        std::size_t place;
        bool liveBefore;
    };
    std::unordered_map<ObjectId, Touched> touched;
    // Members in the order they apply, without recursion however deeply batches are nested.
    std::vector<const Command*> pending{&m_Entries[undo ? m_Head - 1 : m_Head].next};
    while (!pending.empty())
    {
        const auto* command = pending.back();
        pending.pop_back();
        if (const auto* batch = std::get_if<Batch>(command))
        {
            for (const auto& member : std::views::reverse(batch->commands))
            {
                pending.push_back(&member);
            }
            continue;
        }
        const auto* insert = std::get_if<Insert>(command);
        const auto* remove = std::get_if<Remove>(command);
        const auto id = insert != nullptr ? insert->object.id : remove != nullptr ? remove->object : std::get<SetField>(*command).object;
        // Only an insertion addresses an object that is not live, so the first command tells whether it was.
        const auto [found, added] = touched.try_emplace(id, Touched{.place = affected.size(), .liveBefore = insert == nullptr});
        if (added)
        {
            affected.push_back({.object = id});
        }
        affected[found->second.place].change = remove != nullptr          ? ObjectChange::Removed
                                               : found->second.liveBefore ? ObjectChange::Edited
                                                                          : ObjectChange::Restored;
    }
    return affected;
}

void DocumentHistory::reserveEntry()
{
    if (m_Entries.capacity() < m_Head + 1)
    {
        m_Entries.reserve(m_Head + std::max<std::size_t>(1, m_Head / 2));
    }
}

void DocumentHistory::record(Entry entry) noexcept
{
    // Destruction of the discarded redo entries and a push into reserved capacity, neither of which throws.
    for (auto& saved : m_SavedHeads)
    {
        if (saved > m_Head)
        {
            saved.reset(); // A saved state on the discarded redo branch can no longer be reached.
        }
    }
    m_Entries.erase(m_Entries.begin() + static_cast<std::ptrdiff_t>(m_Head), m_Entries.end());
    m_Entries.push_back(std::move(entry));
    ++m_Head;
    ++m_Revision;
    ++m_DocumentRevision;
}

std::size_t DocumentHistory::storedValues() const noexcept
{
    std::size_t total = 0;
    for (const auto& entry : m_Entries)
    {
        total += model::storedValues(entry.next);
    }
    return total;
}

std::expected<void, CommandError> DocumentHistory::apply(TrackerDocument& live, const Command& command)
{
    if (!bind(live))
    {
        return foreign();
    }
    // Reserve the history slot first, so that recording the entry after the document changes cannot fail.
    reserveEntry();
    auto prepared = prepare(live, command, {.mode = ApplyMode::New});
    if (!prepared)
    {
        return std::unexpected(std::move(prepared.error()));
    }
    const bool allocates = prepared->document.nextObjectId() != live.nextObjectId();
    Entry entry{.next = std::move(prepared->inverse), .timelineBefore = clipTimeline(live)};
    // Commit: a swap and the recording, neither of which throws.
    live.swap(prepared->document);
    record(std::move(entry));
    if (allocates)
    {
        // Undo removes the object, but the advanced identity counter must still be saved. The countdown low-water mark,
        // which native version 7 stores, deliberately does not do the same: an insertion from the countdown that is
        // undone leaves the document as saved, and the identity it held is one nothing in a saved file refers to, so a
        // later session may hand it out again. Within a session the mark never rises, and a save stores it as it is.
        m_SavedHeads.fill(std::nullopt);
    }
    return {};
}

std::expected<void, CommandError> DocumentHistory::recordUnchanged(TrackerDocument& live)
{
    if (!bind(live))
    {
        return foreign();
    }
    reserveEntry();
    Entry entry{.next = Batch{}, .timelineBefore = clipTimeline(live), .unchanged = true};
    record(std::move(entry));
    return {};
}

std::expected<void, CommandError> DocumentHistory::undo(TrackerDocument& live)
{
    if (!bind(live))
    {
        return foreign();
    }
    if (!canUndo())
    {
        return std::unexpected(CommandError{.code = CommandErrorCode::NothingToUndo, .message = "Nothing to undo."});
    }
    auto& entry = m_Entries[m_Head - 1];
    if (entry.unchanged)
    {
        --m_Head;
        ++m_Revision;
        ++m_DocumentRevision;
        return {};
    }
    auto prepared = prepare(live, entry.next, {.mode = ApplyMode::Undo, .restoresTimeline = entry.timelineBefore});
    if (!prepared)
    {
        return std::unexpected(std::move(prepared.error()));
    }
    live.swap(prepared->document);
    entry.next = std::move(prepared->inverse);
    --m_Head;
    ++m_Revision;
    ++m_DocumentRevision;
    return {};
}

std::expected<void, CommandError> DocumentHistory::redo(TrackerDocument& live)
{
    if (!bind(live))
    {
        return foreign();
    }
    if (!canRedo())
    {
        return std::unexpected(CommandError{.code = CommandErrorCode::NothingToUndo, .message = "Nothing to redo."});
    }
    auto& entry = m_Entries[m_Head];
    if (entry.unchanged)
    {
        ++m_Head;
        ++m_Revision;
        ++m_DocumentRevision;
        return {};
    }
    auto prepared = prepare(live, entry.next, {.mode = ApplyMode::Redo});
    if (!prepared)
    {
        return std::unexpected(std::move(prepared.error()));
    }
    live.swap(prepared->document);
    entry.next = std::move(prepared->inverse);
    ++m_Head;
    ++m_Revision;
    ++m_DocumentRevision;
    return {};
}

void DocumentHistory::install(TrackerDocument& live, TrackerDocument value)
{
    if (!bind(live))
    {
        throw std::logic_error("A document history belongs to one live document.");
    }
    auto installed = installedValue(std::move(value), live);
    live.swap(installed);
}

bool DocumentHistory::bind(const TrackerDocument& live) noexcept
{
    if (m_Live == nullptr)
    {
        m_Live = &live;
    }
    return m_Live == &live;
}

std::unexpected<CommandError> DocumentHistory::foreign()
{
    return std::unexpected(
        CommandError{.code = CommandErrorCode::ForeignDocument, .message = "A document history belongs to one live document."});
}

void DocumentHistory::assign(TrackerDocument& live, TrackerDocument incoming)
{
    install(live, std::move(incoming));
    clear();
    ++m_AssignmentCount;
}

void DocumentHistory::replace(TrackerDocument& live, TrackerDocument incoming)
{
    if (!bind(live))
    {
        throw std::logic_error("A document history belongs to one live document.");
    }
    auto installed = replacementValue(std::move(incoming), live);
    live.swap(installed);
    clear();
    ++m_AssignmentCount;
}

void DocumentHistory::update(TrackerDocument& live, TrackerDocument next)
{
    install(live, std::move(next));
    ++m_DocumentRevision;
}

void DocumentHistory::clear() noexcept
{
    m_Entries.clear();
    m_Head = 0;
    m_SavedHeads.fill(0);
    ++m_Revision;
    ++m_DocumentRevision;
}

void DocumentHistory::markSaved(SaveTarget target) noexcept
{
    m_SavedHeads[index(target)] = m_Head;
}

void DocumentHistory::invalidateSaved(SaveTarget target) noexcept
{
    m_SavedHeads[index(target)].reset();
}

bool DocumentHistory::isModified(SaveTarget target) const noexcept
{
    return m_SavedHeads[index(target)] != m_Head;
}

} // namespace motrack::model
