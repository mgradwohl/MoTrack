#pragma once

#include "legacy_view.hpp"
#include "model/object_id.hpp"
#include "model/track_rows.hpp"
#include "model/tracker_document.hpp"

#include <QAbstractListModel>
#include <QCoreApplication>
#include <QIcon>
#include <QString>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

/// The track list's rows and the keys that name a track outside one event handler (docs/track-ui.md, "Track list and
/// selection"). GUI thread only.
namespace motrack
{

/// Which value of which live document an identity belongs to: the owner's runtime identity and how often a value has
/// been assigned to it (a replacement or Revert, never a command or an update outside history). Another document, or a
/// replacement whose identities start at 1 again, has another key, so an `ObjectId` is never looked up in it.
struct DocumentKey
{
    std::uint64_t runtime = 0;
    std::uint64_t assignments = 0;

    bool operator==(const DocumentKey&) const = default;
};

/// What every deferred action keeps instead of a row index or a bare `ObjectId`.
struct TrackKey
{
    DocumentKey document{};
    model::ObjectId track{};

    bool operator==(const TrackKey&) const = default;
};

/// What an editor can do with a track beyond selecting it, which it can with every listed one (docs/track-ui.md,
/// "Groups and kinds").
struct TrackActions
{
    bool edit = false; ///< Rename and delete it.
    bool mark = false; ///< Mark it with Shift-click, repeat its previous mark and delete its mark on the displayed frame.
    bool mass = false;
    bool autoTrack = false;
    bool plot = false;

    bool operator==(const TrackActions&) const = default;
};

/// The enablement table: what each family allows. Nothing for a preserved track or tool. A slice that types another
/// family adds its line here.
[[nodiscard]] TrackActions trackActions(model::Family family) noexcept;
/// Whether a track is withheld because part of its data was lost (`model::UnknownState::withheld`). It has no actions.
[[nodiscard]] bool isWithheld(const model::ObjectSlot& track) noexcept;

/// The rows the track list shows: `model::trackRows` without the unlisted ones. Tracker's Select menu never lists a
/// perspective track either.
[[nodiscard]] std::vector<model::TrackRow> listedTrackRows(const model::TrackerDocument& document);

/// The listed rows of one live document. An edit arrives as removals, insertions, moves and `dataChanged`, so views keep
/// their place and assistive technology does not read the list again; only another document or assignment resets it.
class TrackListModel final : public QAbstractListModel
{
    Q_DECLARE_TR_FUNCTIONS(TrackListModel)

  public:
    enum Role : std::uint16_t
    {
        ObjectIdRole = Qt::UserRole + 1, ///< quint64: the `ObjectId` value. Only `keyAt` names a track with its document.
        FamilyRole,                      ///< int: `model::Family`.
        KindRole,                        ///< int: `model::TrackRowKind`.
    };

    explicit TrackListModel(QObject* parent = nullptr);

    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    /// Also the icon of the row's family, an accessible text that names the family or class, and a tooltip (and
    /// accessible description) with the class and why the row is read-only or blocks export. Text from a file is shown
    /// exactly as written: only the tooltip is formatted text, with the description escaped, and the others are plain.
    [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;

    /// Shows `document`, the live document of the owner with this stamp and assignment count. Does nothing when neither
    /// has changed. Whether any row changed, a reset included; an edit of marks, for example, changes none.
    bool refresh(const model::TrackerDocument& document, DocumentStamp stamp, std::uint64_t assignments);

    /// The document the rows belong to; zero before the first `refresh`.
    [[nodiscard]] DocumentKey document() const noexcept;
    [[nodiscard]] std::span<const model::TrackRow> rows() const noexcept;
    /// The track a row shows now; nothing for a row that does not exist. A row index is only valid within the event
    /// handler that read it.
    [[nodiscard]] std::optional<TrackKey> keyAt(int row) const;
    /// The row that shows a track now, or -1; always -1 for a key of another document or assignment.
    [[nodiscard]] int rowOf(const TrackKey& key) const;

    /// What the list and the status bar say about a track that no command edits; a withheld track has its own reason.
    [[nodiscard]] static QString readOnlyReason(bool withheld = false);

  private:
    [[nodiscard]] static QString text(const model::TrackRow& row);
    [[nodiscard]] static QString accessibleText(const model::TrackRow& row);
    /// The class, then each reason that applies, one per line.
    [[nodiscard]] static QString description(const model::TrackRow& row);
    void update(std::vector<model::TrackRow> rows);

    std::vector<model::TrackRow> m_Rows;
    DocumentKey m_Document;
    DocumentStamp m_Stamp;
    std::array<QIcon, 3> m_Icons;
};

/// A Tracker class without its package ("PointMass"), as the list names classes.
[[nodiscard]] std::string_view shortClassName(std::string_view className) noexcept;

} // namespace motrack
