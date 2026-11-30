#pragma once

#include "legacy_view.hpp"
#include "model/document_history.hpp"
#include "model/object_id.hpp"
#include "model/track_rows.hpp"
#include "model/tracker_document.hpp"
#include "track_list_model.hpp"

#include <QObject>

#include <cstdint>
#include <optional>
#include <span>

class QAbstractItemView;
class QComboBox;

namespace motrack
{

/// The track an editor selects when it opens a document or a new value is assigned to it: the first listed row whose
/// original saved name is the saved `selectedtrack`, as `TrackerPanel.getTrack(name)` returns the first match; else the
/// first typed user track; else none. The original name is the one the baseline saves, whatever the track is called
/// now, because `selectedtrack` keeps its original text too. `rows` are the document's listed rows.
[[nodiscard]] std::optional<model::ObjectId> initialTrack(const model::TrackerDocument& document, std::span<const model::TrackRow> rows);

/// The one selected track of an editor, by identity, with the rows it is chosen from (docs/track-ui.md, "Selection").
/// It is view state: never a command, not in the history or the modified state, and not saved. The track list and the
/// toolbar's track box both show it and are never asked for it: Qt moves a view's current row to a neighbor when the
/// current row goes away, and following that would silently select another track. GUI thread only.
class TrackSelection final : public QObject
{
    Q_OBJECT

  public:
    explicit TrackSelection(QObject* parent = nullptr);

    [[nodiscard]] const TrackListModel& tracks() const noexcept;
    /// The selected track with the document it belongs to, or none. The owner's document may have changed since the last
    /// refresh, so an action checks the whole key against the live document before it reads or edits anything.
    [[nodiscard]] std::optional<TrackKey> current() const noexcept;

    /// Follows the owner's document to this stamp and assignment count. A new document or assignment applies the Open
    /// rule (`initialTrack`). Otherwise the selection stays, whatever was edited, created or renamed, and nothing is
    /// selected once the selected track is gone.
    void refresh(const model::TrackerDocument& document, DocumentStamp stamp, std::uint64_t assignments);
    /// `refresh` after an undo or redo that addressed `replayed` (`DocumentHistory::affectedObjects`, taken before the
    /// step): a listed track that it restored becomes the selected one, the first in list order when there are several.
    /// Any other undo or redo is an ordinary `refresh`.
    void refreshAfterReplay(const model::TrackerDocument& document,
                            DocumentStamp stamp,
                            std::uint64_t assignments,
                            std::span<const model::AffectedObject> replayed);
    /// Selects a listed track, such as one just created. False, with the selection unchanged, for a key of another
    /// document or assignment or a track that is not listed.
    bool select(const TrackKey& key);
    void clear();

    /// Shows the rows and the selection in a view, and selects what the user chooses there. The view must be destroyed
    /// before this object or share its parent, and its model must stay the one this sets. Moving the keyboard focus or
    /// the current item without selecting it changes nothing; clearing the selection there selects nothing.
    void attach(QAbstractItemView& list);
    void attach(QComboBox& box);

  Q_SIGNALS:
    /// The selected track is another one, or none. Sent after the rows, the selection and the attached views agree.
    void currentChanged();

  private:
    /// The attached views show this row (-1 for none).
    Q_SIGNAL void rowShown(int row);
    /// Brings the rows and the selection to the document, without showing them. Whether any row changed.
    [[nodiscard]] bool follow(const model::TrackerDocument& document, DocumentStamp stamp, std::uint64_t assignments);
    void choose(int row);
    void show();

    /// Set while this object changes the rows or a view, when nothing a view reports is the user's choice. Declared
    /// before the model, because the model's destruction makes the views report changes.
    bool m_Following = false;
    TrackListModel m_Tracks;
    std::optional<TrackKey> m_Current;
    /// The context of the connections from the views, declared last so that they end before anything else goes away.
    QObject m_Views;
};

} // namespace motrack
