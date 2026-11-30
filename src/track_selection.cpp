#include "track_selection.hpp"

#include "model/descriptors.hpp"
#include "model/families.hpp"

#include <QAbstractItemView>
#include <QComboBox>
#include <QItemSelectionModel>
#include <QScopedValueRollback>

#include <algorithm>
#include <utility>
#include <variant>

namespace motrack
{
namespace
{

/// The saved name of the track the file selects, or none.
std::optional<std::string> savedSelection(const model::TrackerDocument& document)
{
    const auto* slot = document.singleton(model::Role::Panel);
    const auto* panel = slot != nullptr ? std::get_if<model::PanelState>(slot->value.get()) : nullptr;
    return panel != nullptr && panel->selectedTrack ? std::optional(*panel->selectedTrack) : std::nullopt;
}

/// The name the baseline saves for a track; none for a created one or in a document without associations.
std::optional<std::string> originalName(const model::TrackerDocument& document, model::ObjectId id)
{
    const auto* slot = document.object(id);
    return slot != nullptr && slot->binding && document.baseline() ? model::savedLabel(*document.baseline(), *slot->binding) : std::nullopt;
}

} // namespace

std::optional<model::ObjectId> initialTrack(const model::TrackerDocument& document, std::span<const model::TrackRow> rows)
{
    if (const auto saved = savedSelection(document))
    {
        const auto named = std::ranges::find_if(rows, [&](const model::TrackRow& row) { return originalName(document, row.id) == saved; });
        if (named != rows.end())
        {
            return named->id;
        }
    }
    const auto editable = std::ranges::find_if(
        rows, [](const model::TrackRow& row) { return row.group == model::TrackRowGroup::User && row.kind == model::TrackRowKind::Typed; });
    return editable != rows.end() ? std::optional(editable->id) : std::nullopt;
}

TrackSelection::TrackSelection(QObject* parent) : QObject(parent)
{}

const TrackListModel& TrackSelection::tracks() const noexcept
{
    return m_Tracks;
}

std::optional<TrackKey> TrackSelection::current() const noexcept
{
    return m_Current;
}

bool TrackSelection::follow(const model::TrackerDocument& document, DocumentStamp stamp, std::uint64_t assignments)
{
    const auto before = m_Tracks.document();
    bool changed = false;
    {
        const QScopedValueRollback following(m_Following, true);
        changed = m_Tracks.refresh(document, stamp, assignments);
    }
    if (m_Tracks.document() != before)
    {
        const auto initial = initialTrack(document, m_Tracks.rows());
        m_Current = initial ? std::optional(TrackKey{.document = m_Tracks.document(), .track = *initial}) : std::nullopt;
    }
    else if (m_Current && m_Tracks.rowOf(*m_Current) < 0)
    {
        m_Current.reset();
    }
    return changed;
}

void TrackSelection::refresh(const model::TrackerDocument& document, DocumentStamp stamp, std::uint64_t assignments)
{
    refreshAfterReplay(document, stamp, assignments, {});
}

void TrackSelection::refreshAfterReplay(const model::TrackerDocument& document,
                                        DocumentStamp stamp,
                                        std::uint64_t assignments,
                                        std::span<const model::AffectedObject> replayed)
{
    const auto previous = m_Current;
    const auto replayedDocument = m_Tracks.document();
    const bool changed = follow(document, stamp, assignments);
    if (m_Tracks.document() == replayedDocument)
    {
        const auto restored =
            std::ranges::find_if(m_Tracks.rows(),
                                 [&](const model::TrackRow& row)
                                 {
                                     const model::AffectedObject wanted{.object = row.id, .change = model::ObjectChange::Restored};
                                     return std::ranges::contains(replayed, wanted);
                                 });
        if (restored != m_Tracks.rows().end())
        {
            m_Current = TrackKey{.document = m_Tracks.document(), .track = restored->id};
        }
    }
    if (changed || m_Current != previous)
    {
        show(); // This scrolls the list to the selected row, so an edit that changes no row leaves the list where it is.
    }
    if (m_Current != previous)
    {
        Q_EMIT currentChanged();
    }
}

bool TrackSelection::select(const TrackKey& key)
{
    const auto row = m_Tracks.rowOf(key);
    if (row < 0)
    {
        return false;
    }
    choose(row);
    return true;
}

void TrackSelection::clear()
{
    choose(-1);
}

void TrackSelection::choose(int row)
{
    const auto previous = std::exchange(m_Current, m_Tracks.keyAt(row));
    show();
    if (m_Current != previous)
    {
        Q_EMIT currentChanged();
    }
}

void TrackSelection::show()
{
    const QScopedValueRollback following(m_Following, true);
    Q_EMIT rowShown(m_Current ? m_Tracks.rowOf(*m_Current) : -1);
}

void TrackSelection::attach(QAbstractItemView& list)
{
    {
        const QScopedValueRollback following(m_Following, true);
        list.setModel(&m_Tracks);
        list.setSelectionMode(QAbstractItemView::SingleSelection);
    }
    connect(list.selectionModel(),
            &QItemSelectionModel::selectionChanged,
            &m_Views,
            [this, &list]
            {
                // The selected row, not the current one: the view gives an unselected row the current item when it
                // takes the keyboard focus.
                if (!m_Following)
                {
                    const auto selected = list.selectionModel()->selectedIndexes();
                    choose(selected.isEmpty() ? -1 : selected.front().row());
                }
            });
    connect(this,
            &TrackSelection::rowShown,
            &list,
            [this, &list](int row)
            {
                const auto index = m_Tracks.index(row);
                if (index.isValid())
                {
                    list.selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect);
                    list.scrollTo(index);
                }
                else
                {
                    list.selectionModel()->clear();
                }
            });
    show();
}

void TrackSelection::attach(QComboBox& box)
{
    {
        const QScopedValueRollback following(m_Following, true);
        box.setModel(&m_Tracks);
    }
    connect(&box,
            &QComboBox::currentIndexChanged,
            &m_Views,
            [this](int row)
            {
                if (!m_Following)
                {
                    choose(row);
                }
            });
    connect(this, &TrackSelection::rowShown, &box, [&box](int row) { box.setCurrentIndex(row); });
    show();
}

} // namespace motrack
