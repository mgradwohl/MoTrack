#include "track_list_model.hpp"

#include "model/families.hpp"

#include <QGuiApplication>
#include <QIconEngine>
#include <QLineF>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QPixmap>
#include <QPointF>
#include <QPolygonF>
#include <QRectF>
#include <QStringList>
#include <QTextDocument>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>
#include <variant>

namespace motrack
{
namespace
{

enum class TrackShape : std::uint8_t
{
    PointMass,
    Vector,
    Preserved,
};

TrackShape shapeOf(model::Family family)
{
    switch (family)
    {
    case model::Family::PointMass:
        return TrackShape::PointMass;
    case model::Family::Vector:
        return TrackShape::Vector;
    case model::Family::Panel:
    case model::Family::Clip:
    case model::Family::Video:
    case model::Family::ClipControl:
    case model::Family::Coordinates:
    case model::Family::Unknown:
        break;
    }
    return TrackShape::Preserved;
}

/// Draws a family as a shape in the palette's current text color, so that color never carries the meaning and both
/// light and dark styles work: a disc, an arrow, or the outline of a box for a preserved track.
class TrackIconEngine final : public QIconEngine
{
  public:
    explicit TrackIconEngine(TrackShape shape) : m_Shape(shape)
    {}

    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State /*state*/) override
    {
        const auto palette = QGuiApplication::palette();
        const auto color = palette.color(mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active,
                                         mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::Text);
        const auto side = std::min(rect.width(), rect.height());
        const auto center = QRectF(rect).center();
        const auto reach = side * 0.32;
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(QPen(color, std::max(1.0, side / 10.0)));
        painter->setBrush(Qt::NoBrush);
        switch (m_Shape)
        {
        case TrackShape::PointMass:
            painter->setBrush(color);
            painter->drawEllipse(center, reach * 0.75, reach * 0.75);
            break;
        case TrackShape::Vector:
        {
            const auto tip = center + QPointF(reach, -reach);
            painter->drawLine(QLineF(center + QPointF(-reach, reach), tip));
            painter->setBrush(color);
            painter->drawPolygon(QPolygonF{tip, tip + QPointF(-reach, 0.0), tip + QPointF(0.0, reach)});
            break;
        }
        case TrackShape::Preserved:
            painter->drawRect(QRectF(center.x() - reach, center.y() - reach, 2.0 * reach, 2.0 * reach));
            break;
        }
        painter->restore();
    }

    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        // The base class paints on a pixmap it never clears.
        QPixmap result(size);
        result.fill(Qt::transparent);
        QPainter painter(&result);
        paint(&painter, QRect(QPoint(), size), mode, state);
        return result;
    }

    [[nodiscard]] QIconEngine* clone() const override
    {
        return new TrackIconEngine(m_Shape); // Owned by the QIcon that asks for the copy.
    }

  private:
    TrackShape m_Shape;
};

bool lists(std::span<const model::TrackRow> rows, model::ObjectId id)
{
    return std::ranges::contains(rows, id, &model::TrackRow::id);
}

} // namespace

TrackActions trackActions(model::Family family) noexcept
{
    switch (family)
    {
    case model::Family::PointMass:
        return {.edit = true, .mark = true, .mass = true, .autoTrack = true, .plot = true};
    case model::Family::Vector:
        return {.edit = true, .mark = true, .mass = false, .autoTrack = false, .plot = false};
    case model::Family::Panel:
    case model::Family::Clip:
    case model::Family::Video:
    case model::Family::ClipControl:
    case model::Family::Coordinates:
    case model::Family::Unknown:
        break;
    }
    return {};
}

bool isWithheld(const model::ObjectSlot& track) noexcept
{
    const auto* unknown = std::get_if<model::UnknownState>(track.value.get());
    return unknown != nullptr && unknown->withheld;
}

std::string_view shortClassName(std::string_view className) noexcept
{
    const auto package = className.rfind('.');
    return package == std::string_view::npos ? className : className.substr(package + 1);
}

std::vector<model::TrackRow> listedTrackRows(const model::TrackerDocument& document)
{
    auto rows = model::trackRows(document);
    std::erase_if(rows, [](const model::TrackRow& row) { return row.group == model::TrackRowGroup::Unlisted; });
    return rows;
}

TrackListModel::TrackListModel(QObject* parent)
    // Each QIcon owns its engine.
    : QAbstractListModel(parent), m_Icons{QIcon(new TrackIconEngine(TrackShape::PointMass)),
                                          QIcon(new TrackIconEngine(TrackShape::Vector)),
                                          QIcon(new TrackIconEngine(TrackShape::Preserved))}
{}

int TrackListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_Rows.size());
}

QVariant TrackListModel::data(const QModelIndex& index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid | CheckIndexOption::ParentIsInvalid))
    {
        return {};
    }
    const auto& row = m_Rows[static_cast<std::size_t>(index.row())];
    switch (role)
    {
    case Qt::DisplayRole:
        return text(row);
    case Qt::DecorationRole:
        return m_Icons.at(static_cast<std::size_t>(shapeOf(row.family)));
    case Qt::ToolTipRole:
        return Qt::convertFromPlainText(description(row), Qt::WhiteSpaceNormal);
    case Qt::AccessibleDescriptionRole:
        return description(row);
    case Qt::AccessibleTextRole:
        return accessibleText(row);
    case ObjectIdRole:
        return QVariant::fromValue<quint64>(row.id.value);
    case FamilyRole:
        return static_cast<int>(row.family);
    case KindRole:
        return static_cast<int>(row.kind);
    default:
        return {};
    }
}

QString TrackListModel::readOnlyReason(bool withheld)
{
    // Never say that lost data can be recovered: only the protected original or a Tracker file may still hold it.
    return withheld ? tr("Some of this track's data was lost, so it is hidden. Its remaining data stays in the file.")
                    : tr("MoTrack does not edit this kind of track yet.");
}

QString TrackListModel::text(const model::TrackRow& row)
{
    if (row.withheld)
    {
        // The label is the saved name, and empty when that was lost too.
        return row.label.empty() ? tr("Track with lost data") : tr("%1 (data lost)").arg(QString::fromStdString(row.label));
    }
    if (row.label.empty())
    {
        const auto name = shortClassName(row.className);
        return tr("%1 (no name)").arg(QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())));
    }
    const auto label = QString::fromStdString(row.label);
    // The toolbar's track box has always marked vectors this way; the translations are MainWindow's.
    return row.family == model::Family::Vector ? QCoreApplication::translate("MainWindow", "%1 (vector)").arg(label) : label;
}

QString TrackListModel::accessibleText(const model::TrackRow& row)
{
    const auto name = shortClassName(row.className);
    const auto className = QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
    if (row.label.empty() || row.withheld)
    {
        return text(row);
    }
    const auto family = row.family == model::Family::PointMass ? tr("Point mass")
                        : row.family == model::Family::Vector  ? tr("Vector")
                                                               : className;
    // Both texts are arguments of one call, so a label that holds "%1" is not replaced again.
    return tr("%1: %2").arg(family, QString::fromStdString(row.label));
}

QString TrackListModel::description(const model::TrackRow& row)
{
    const auto name = shortClassName(row.className);
    QStringList lines{tr("Tracker class: %1").arg(QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())))};
    if (row.kind == model::TrackRowKind::Preserved)
    {
        lines.push_back(readOnlyReason(row.withheld));
    }
    if (row.danglingReference)
    {
        lines.push_back(tr("It refers to a deleted track. Tracker files cannot be saved until that track is restored."));
    }
    return lines.join('\n');
}

bool TrackListModel::refresh(const model::TrackerDocument& document, DocumentStamp stamp, std::uint64_t assignments)
{
    const DocumentKey key{.runtime = stamp.runtime, .assignments = assignments};
    if (key == m_Document && stamp == m_Stamp)
    {
        return false;
    }
    auto rows = listedTrackRows(document);
    if (key != m_Document)
    {
        beginResetModel();
        m_Rows = std::move(rows);
        m_Document = key;
        m_Stamp = stamp;
        endResetModel();
        return true;
    }
    const bool changed = rows != m_Rows;
    if (changed)
    {
        update(std::move(rows));
    }
    m_Stamp = stamp;
    return changed;
}

void TrackListModel::update(std::vector<model::TrackRow> rows)
{
    // Each signal leaves the model in a state its views can read: removals from the end, so the rows before them keep
    // their numbers, then each row in order is kept, moved up or inserted, and last the changed contents.
    for (auto end = m_Rows.size(); end > 0;)
    {
        if (lists(rows, m_Rows[end - 1].id))
        {
            --end;
            continue;
        }
        auto first = end - 1;
        while (first > 0 && !lists(rows, m_Rows[first - 1].id))
        {
            --first;
        }
        beginRemoveRows({}, static_cast<int>(first), static_cast<int>(end) - 1);
        m_Rows.erase(m_Rows.begin() + static_cast<std::ptrdiff_t>(first), m_Rows.begin() + static_cast<std::ptrdiff_t>(end));
        endRemoveRows();
        end = first;
    }
    for (std::size_t place = 0; place < rows.size(); ++place)
    {
        const auto target = m_Rows.begin() + static_cast<std::ptrdiff_t>(place);
        const auto found = std::ranges::find(target, m_Rows.end(), rows[place].id, &model::TrackRow::id);
        const auto row = static_cast<int>(place);
        if (found == m_Rows.end())
        {
            beginInsertRows({}, row, row);
            m_Rows.insert(target, rows[place]);
            endInsertRows();
        }
        else if (found != target)
        {
            const auto from = static_cast<int>(found - m_Rows.begin());
            beginMoveRows({}, from, from, {}, row);
            std::rotate(target, found, std::next(found));
            endMoveRows();
        }
    }
    for (std::size_t place = 0; place < rows.size(); ++place)
    {
        if (m_Rows[place] != rows[place])
        {
            m_Rows[place] = std::move(rows[place]);
            const auto changed = index(static_cast<int>(place));
            Q_EMIT dataChanged(changed, changed);
        }
    }
}

DocumentKey TrackListModel::document() const noexcept
{
    return m_Document;
}

std::span<const model::TrackRow> TrackListModel::rows() const noexcept
{
    return m_Rows;
}

std::optional<TrackKey> TrackListModel::keyAt(int row) const
{
    if (row < 0 || row >= rowCount())
    {
        return std::nullopt;
    }
    return TrackKey{.document = m_Document, .track = m_Rows[static_cast<std::size_t>(row)].id};
}

int TrackListModel::rowOf(const TrackKey& key) const
{
    if (key.document != m_Document)
    {
        return -1;
    }
    const auto found = std::ranges::find(m_Rows, key.track, &model::TrackRow::id);
    return found == m_Rows.end() ? -1 : static_cast<int>(found - m_Rows.begin());
}

} // namespace motrack
