#include "legacy_view.hpp"
#include "main_window.hpp"
#include "model/codecs.hpp"
#include "model/command_checks.hpp"
#include "model/commands.hpp"
#include "model/document_history.hpp"
#include "model/families.hpp"
#include "model/object_id.hpp"
#include "model/track_rows.hpp"
#include "model/tracker_document.hpp"
#include "osp/render.hpp"
#include "osp/source.hpp"
#include "osp/value.hpp"
#include "position_plot.hpp"
#include "track_list_model.hpp"
#include "track_selection.hpp"
#include "video_canvas.hpp"
#include "workspace_context.hpp"
#include "workspace_input.hpp"

#include <QAbstractItemModelTester>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDir>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QIcon>
#include <QImage>
#include <QInputDialog>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QLoggingCategory>
#include <QMenu>
#include <QPointer>
#include <QScopeGuard>
#include <QScrollBar>
#include <QSemaphore>
#include <QSignalSpy>
#include <QSlider>
#include <QSpinBox>
#include <QStatusBar>
#include <QStringList>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QThreadPool>
#include <QTimer>
#include <QToolButton>
#include <QTranslator>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// The track list and its selection (docs/track-ui.md, "Track list and selection").
namespace
{

namespace model = motrack::model;
namespace osp = motrack::osp;
using model::Family;
using model::HistoryStep;
using model::ObjectId;
using model::SetField;
using model::TrackerDocument;
using model::TrackRowKind;
using motrack::DocumentKey;
using motrack::DocumentStamp;
using motrack::TrackKey;
using motrack::TrackListModel;
using motrack::TrackSelection;
using motrack::test::required;

std::string cls(std::string_view name)
{
    return "org.opensourcephysics.cabrillo.tracker." + std::string(name);
}

/// An element of `tracks` of a Tracker class, with a saved name unless `name` is absent.
osp::PropertyValue track(std::string_view className, std::optional<std::string_view> name, std::vector<osp::PropertyValue> fields = {})
{
    osp::ObjectValue object{.className = cls(className)};
    if (name)
    {
        object.properties.push_back(osp::stringProperty("name", *name));
    }
    for (auto& field : fields)
    {
        object.properties.push_back(std::move(field));
    }
    return osp::objectProperty("item", std::move(object));
}

/// A Tracker file with these tracks, the name of the selected one, a clip and a mass unit, when given.
std::string trackerXml(std::vector<osp::PropertyValue> tracks,
                       std::optional<std::string_view> selected,
                       const std::optional<osp::ObjectValue>& clip = std::nullopt,
                       std::optional<std::string_view> massUnit = std::nullopt)
{
    osp::ObjectValue panel{.className = cls("TrackerPanel")};
    if (massUnit)
    {
        panel.properties.push_back(osp::stringProperty("mass_unit", *massUnit));
    }
    if (selected)
    {
        panel.properties.push_back(osp::stringProperty("selectedtrack", *selected));
    }
    if (clip)
    {
        panel.properties.push_back(osp::objectProperty("videoclip", *clip));
    }
    panel.properties.push_back(osp::collectionProperty("tracks", "java.util.ArrayList", std::move(tracks)));
    auto xml = osp::write(panel);
    if (!xml)
    {
        throw std::runtime_error(xml.error().message);
    }
    return *std::move(xml);
}

TrackerDocument importXml(std::string xml)
{
    auto source = osp::parse(std::move(xml));
    if (!source)
    {
        throw std::runtime_error(source.error().message);
    }
    auto document = TrackerDocument::importBaseline(*std::move(source));
    if (!document)
    {
        throw std::runtime_error(document.error().message);
    }
    return *std::move(document);
}

TrackerDocument import(std::vector<osp::PropertyValue> tracks, std::optional<std::string_view> selected = std::nullopt)
{
    return importXml(trackerXml(std::move(tracks), selected));
}

/// What a tooltip or label with this formatted text shows.
QString shownText(const QString& formatted)
{
    EXPECT_TRUE(Qt::mightBeRichText(formatted)) << formatted.toStdString();
    QTextDocument document;
    document.setHtml(formatted);
    return document.toPlainText();
}

/// A live document and its history, with what their owner tells the list: the stamp and the assignment count.
struct Owner
{
    explicit Owner(const TrackerDocument& value = {})
    {
        history.replace(document, value);
    }

    [[nodiscard]] DocumentStamp stamp() const
    {
        return {.runtime = history.runtimeIdentity(), .revision = history.documentRevision()};
    }

    [[nodiscard]] TrackKey key(ObjectId id) const
    {
        return {.document = {.runtime = history.runtimeIdentity(), .assignments = history.assignmentCount()}, .track = id};
    }

    void apply(const model::Command& command)
    {
        if (const auto applied = history.apply(document, command); !applied)
        {
            throw std::runtime_error(applied.error().message);
        }
    }

    ObjectId create(Family family, std::string name)
    {
        const auto created = model::createTrack(document, family, std::move(name));
        if (!created)
        {
            throw std::runtime_error("The document cannot create a track.");
        }
        apply(*created);
        return created->object.id;
    }

    void rename(ObjectId id, std::string name)
    {
        apply(SetField{.object = id,
                       .field = "name",
                       .before = required(model::fieldValue(*document.object(id)->value, "name")),
                       .after = std::move(name)});
    }

    void refresh(TrackListModel& rows) const
    {
        rows.refresh(document, stamp(), history.assignmentCount());
    }

    void refresh(TrackSelection& selection) const
    {
        selection.refresh(document, stamp(), history.assignmentCount());
    }

    /// Undoes or redoes one entry as the editor does.
    void replay(TrackSelection& selection, HistoryStep step)
    {
        const auto affected = history.affectedObjects(step);
        const auto result = step == HistoryStep::Undo ? history.undo(document) : history.redo(document);
        if (!result)
        {
            throw std::runtime_error(result.error().message);
        }
        selection.refreshAfterReplay(document, stamp(), history.assignmentCount(), affected);
    }

    TrackerDocument document;
    model::DocumentHistory history;
};

ObjectId idOf(const TrackerDocument& document, std::string_view label)
{
    for (const auto& row : model::trackRows(document))
    {
        if (row.label == label)
        {
            return row.id;
        }
    }
    throw std::runtime_error("No track is called " + std::string(label));
}

QStringList shown(const QAbstractItemModel& rows)
{
    QStringList result;
    for (int row = 0; row < rows.rowCount(); ++row)
    {
        result.push_back(rows.index(row, 0).data().toString());
    }
    return result;
}

std::optional<ObjectId> selected(const TrackSelection& selection)
{
    const auto current = selection.current();
    return current ? std::optional(current->track) : std::nullopt;
}

/// What `QAbstractItemModelTester` reports while this lives. It warns instead of aborting, so that a broken model fails
/// its test and no other.
class ModelReports
{
  public:
    ModelReports()
    {
        failures().clear();
        previous() = qInstallMessageHandler(
            [](QtMsgType type, const QMessageLogContext& context, const QString& message)
            {
                if (QString::fromUtf8(context.category) == "qt.modeltest")
                {
                    failures().push_back(message);
                }
                else if (previous() != nullptr)
                {
                    previous()(type, context, message);
                }
            });
    }

    ~ModelReports()
    {
        qInstallMessageHandler(previous());
    }

    ModelReports(const ModelReports&) = delete;
    ModelReports& operator=(const ModelReports&) = delete;
    ModelReports(ModelReports&&) = delete;
    ModelReports& operator=(ModelReports&&) = delete;

    static QStringList& failures()
    {
        static QStringList list;
        return list;
    }

  private:
    static QtMessageHandler& previous()
    {
        static QtMessageHandler handler = nullptr;
        return handler;
    }
};

/// Counts the signals of one model.
struct Signals
{
    explicit Signals(const QAbstractItemModel& rows)
        : reset(&rows, &QAbstractItemModel::modelReset), inserted(&rows, &QAbstractItemModel::rowsInserted),
          removed(&rows, &QAbstractItemModel::rowsRemoved), moved(&rows, &QAbstractItemModel::rowsMoved),
          changed(&rows, &QAbstractItemModel::dataChanged)
    {}

    /// Resets, insertions, removals, moves and changes since the last call.
    std::vector<qsizetype> take()
    {
        std::vector<qsizetype> counts;
        for (auto* spy : {&reset, &inserted, &removed, &moved, &changed})
        {
            counts.push_back(spy->count());
            spy->clear();
        }
        return counts;
    }

    QSignalSpy reset;
    QSignalSpy inserted;
    QSignalSpy removed;
    QSignalSpy moved;
    QSignalSpy changed;
};

using Counts = std::vector<qsizetype>;

/// Tracks in a file order that mixes user tracks, tools and the perspective track that Tracker never lists.
TrackerDocument mixed(std::optional<std::string_view> selected = std::nullopt)
{
    std::vector<osp::PropertyValue> tracks;
    tracks.push_back(track("CoordAxes", "axes"));
    tracks.push_back(track("PointMass", "A"));
    tracks.push_back(track("TapeMeasure", std::nullopt));
    tracks.push_back(track("Vector", "v"));
    std::vector<osp::PropertyValue> members;
    members.push_back(osp::stringProperty("item", "A"));
    std::vector<osp::PropertyValue> masses;
    masses.push_back(osp::collectionProperty("masses", "java.util.ArrayList", std::move(members)));
    tracks.push_back(track("CenterOfMass", "cm", std::move(masses)));
    tracks.push_back(track("PerspectiveTrack", "perspective"));
    tracks.push_back(track("PointMass", "B"));
    return import(std::move(tracks), selected);
}

TEST(TrackUi, TheListShowsWhatTrackersSelectMenuShowsWithItsRoles)
{
    const Owner owner(mixed());
    TrackListModel rows;
    EXPECT_EQ(rows.rowCount(), 0);
    EXPECT_EQ(rows.document(), DocumentKey{});
    EXPECT_FALSE(rows.keyAt(0));
    owner.refresh(rows);

    // User tracks, then tools, each in file order; never the perspective track, which still exists in the document.
    EXPECT_EQ(shown(rows), (QStringList{"A", "v (vector)", "cm", "B", "axes", "TapeMeasure (no name)"}));
    EXPECT_EQ(model::trackRows(owner.document).size(), 7u);
    EXPECT_EQ(motrack::listedTrackRows(owner.document).size(), 6u);

    const auto role = [&](int row, int which)
    {
        return rows.index(row).data(which);
    };
    EXPECT_EQ(role(0, Qt::AccessibleTextRole).toString(), "Point mass: A");
    EXPECT_EQ(role(1, Qt::AccessibleTextRole).toString(), "Vector: v");
    EXPECT_EQ(role(2, Qt::AccessibleTextRole).toString(), "CenterOfMass: cm");
    EXPECT_EQ(role(5, Qt::AccessibleTextRole).toString(), "TapeMeasure (no name)");
    EXPECT_EQ(role(0, Qt::AccessibleDescriptionRole).toString(), "Tracker class: PointMass");
    EXPECT_EQ(role(2, Qt::AccessibleDescriptionRole).toString(), "Tracker class: CenterOfMass\n" + TrackListModel::readOnlyReason());
    EXPECT_EQ(TrackListModel::readOnlyReason(), "MoTrack does not edit this kind of track yet.");
    for (int row = 0; row < rows.rowCount(); ++row)
    {
        SCOPED_TRACE(row);
        const auto& listed = rows.rows()[static_cast<std::size_t>(row)];
        EXPECT_EQ(shownText(role(row, Qt::ToolTipRole).toString()), role(row, Qt::AccessibleDescriptionRole).toString());
        EXPECT_EQ(role(row, TrackListModel::ObjectIdRole).value<quint64>(), listed.id.value);
        EXPECT_EQ(role(row, TrackListModel::FamilyRole).toInt(), static_cast<int>(listed.family));
        EXPECT_EQ(role(row, TrackListModel::KindRole).toInt(), static_cast<int>(listed.kind));
        EXPECT_EQ(rows.keyAt(row), owner.key(listed.id));
        EXPECT_EQ(rows.rowOf(owner.key(listed.id)), row);
    }
    EXPECT_EQ(role(0, TrackListModel::KindRole).toInt(), static_cast<int>(TrackRowKind::Typed));
    EXPECT_EQ(role(4, TrackListModel::KindRole).toInt(), static_cast<int>(TrackRowKind::Preserved));
    EXPECT_FALSE(rows.keyAt(-1));
    EXPECT_FALSE(rows.keyAt(rows.rowCount()));
    EXPECT_EQ(rows.rowOf(owner.key(idOf(owner.document, "perspective"))), -1);
    EXPECT_FALSE(rows.data({}, Qt::DisplayRole).isValid());

    // A family is a shape, not a color, so the three icons differ without one.
    const auto icon = [&](int row)
    {
        return role(row, Qt::DecorationRole).value<QIcon>().pixmap(16, 16).toImage();
    };
    EXPECT_FALSE(icon(0).isNull());
    EXPECT_NE(icon(0).convertToFormat(QImage::Format_Alpha8), icon(1).convertToFormat(QImage::Format_Alpha8));
    EXPECT_NE(icon(0).convertToFormat(QImage::Format_Alpha8), icon(2).convertToFormat(QImage::Format_Alpha8));
    EXPECT_NE(icon(1).convertToFormat(QImage::Format_Alpha8), icon(2).convertToFormat(QImage::Format_Alpha8));
    EXPECT_EQ(icon(2), icon(4));
}

TEST(TrackUi, AFamilyAllowsWhatTheEnablementTableSays)
{
    using motrack::TrackActions;
    EXPECT_EQ(motrack::trackActions(Family::PointMass),
              (TrackActions{.edit = true, .mark = true, .mass = true, .autoTrack = true, .plot = true}));
    EXPECT_EQ(motrack::trackActions(Family::Vector),
              (TrackActions{.edit = true, .mark = true, .mass = false, .autoTrack = false, .plot = false}));
    // Every row that commands cannot edit, and every family that is never a track, allows nothing.
    for (const auto family : {Family::Panel, Family::Clip, Family::Video, Family::ClipControl, Family::Coordinates, Family::Unknown})
    {
        EXPECT_EQ(motrack::trackActions(family), TrackActions{}) << model::familyName(family);
    }
    for (const auto& row : motrack::listedTrackRows(mixed()))
    {
        EXPECT_EQ(motrack::trackActions(row.family) == TrackActions{}, row.kind == TrackRowKind::Preserved) << row.label;
    }
}

TEST(TrackUi, ARowSaysThatADeletedTargetBlocksExport)
{
    Owner owner(mixed());
    TrackListModel rows;
    owner.refresh(rows);
    const auto center = rows.rowOf(owner.key(idOf(owner.document, "cm")));
    const auto before = shownText(rows.index(center).data(Qt::ToolTipRole).toString());
    Signals changes(rows);

    owner.apply(model::Remove{.object = idOf(owner.document, "A")});
    owner.refresh(rows);
    // The deleted track's row goes, and the row that refers to it changes.
    EXPECT_EQ(changes.take(), (Counts{0, 0, 1, 0, 1}));
    EXPECT_EQ(shownText(rows.index(center - 1).data(Qt::ToolTipRole).toString()),
              before + "\nIt refers to a deleted track. Tracker files cannot be saved until that track is restored.");
    ASSERT_TRUE(owner.history.undo(owner.document));
    owner.refresh(rows);
    EXPECT_EQ(shownText(rows.index(center).data(Qt::ToolTipRole).toString()), before);
}

TEST(TrackUi, AWithheldTrackSaysThatItLostDataAndOffersNoEdit)
{
    auto parts = mixed().parts();
    parts.associations = model::Associations::Stale; // A withheld track lives only in a document without associations.
    for (auto& object : parts.objects)
        object.binding.reset();
    const auto withheld = [&](std::optional<std::string> label)
    {
        parts.objects.push_back(
            {.role = model::Role::Track,
             .className = "org.opensourcephysics.cabrillo.tracker.PointMass",
             .value = std::make_shared<const model::TypedValue>(model::UnknownState{.label = std::move(label), .withheld = true})});
    };
    withheld("lost");
    withheld(std::nullopt);
    auto document = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(document.has_value()) << document.error().message;
    Owner owner(*document);
    TrackListModel rows;
    owner.refresh(rows);
    // Withheld tracks are user tracks, listed after the others and before the tools.
    const auto listed = shown(rows);
    const auto named = listed.indexOf("lost (data lost)");
    ASSERT_GE(named, 0) << listed.join(", ").toStdString();
    ASSERT_EQ(listed.value(named + 1), "Track with lost data");
    const auto reason = TrackListModel::readOnlyReason(true);
    EXPECT_NE(reason, TrackListModel::readOnlyReason());
    for (const auto row : {named, named + 1})
    {
        const auto index = rows.index(static_cast<int>(row));
        EXPECT_EQ(index.data(Qt::AccessibleTextRole).toString(), index.data(Qt::DisplayRole).toString());
        EXPECT_EQ(shownText(index.data(Qt::ToolTipRole).toString()), "Tracker class: PointMass\n" + reason);
        const auto* track = owner.document.object(ObjectId{index.data(TrackListModel::ObjectIdRole).value<quint64>()});
        ASSERT_NE(track, nullptr);
        EXPECT_TRUE(motrack::isWithheld(*track));
        EXPECT_FALSE(motrack::trackActions(track->family()).edit);
    }
    EXPECT_FALSE(motrack::isWithheld(*owner.document.object(idOf(owner.document, "cm"))));
}

/// Text that plain text, formatted text and `QString::arg` would each show differently.
constexpr auto WRITTEN = "<b>&lt;%1";

TEST(TrackUi, TextFromAFileIsShownExactlyAsWritten)
{
    // The writer refuses this class name, but a file can hold it.
    auto xml = QByteArray::fromStdString(
        trackerXml({track("Class", WRITTEN), track("Class", std::nullopt), track("PointMass", WRITTEN)}, std::nullopt));
    xml.replace(QByteArray::fromStdString(cls("Class")), QByteArray::fromStdString(cls(WRITTEN)));
    const Owner owner(importXml(xml.toStdString()));
    TrackListModel rows;
    owner.refresh(rows);
    ASSERT_EQ(rows.rowCount(), 3);
    EXPECT_EQ(rows.rows()[0].className, cls(WRITTEN));
    EXPECT_EQ(rows.rows()[0].label, WRITTEN);

    const QString written = WRITTEN;
    const auto classLine = "Tracker class: " + written + '\n' + TrackListModel::readOnlyReason();
    struct Texts
    {
        QString row;
        QString accessible;
        QString description;
    };
    const std::vector<Texts> expected{
        {.row = written, .accessible = written + ": " + written, .description = classLine},
        {.row = written + " (no name)", .accessible = written + " (no name)", .description = classLine},
        {.row = written, .accessible = "Point mass: " + written, .description = "Tracker class: PointMass"},
    };
    for (int row = 0; row < rows.rowCount(); ++row)
    {
        SCOPED_TRACE(row);
        const auto& texts = expected.at(static_cast<std::size_t>(row));
        const auto index = rows.index(row);
        EXPECT_EQ(index.data(Qt::DisplayRole).toString(), texts.row);
        EXPECT_EQ(index.data(Qt::AccessibleTextRole).toString(), texts.accessible);
        EXPECT_EQ(index.data(Qt::AccessibleDescriptionRole).toString(), texts.description);
        EXPECT_EQ(shownText(index.data(Qt::ToolTipRole).toString()), texts.description);
    }
}

TEST(TrackUi, ANameIsShownAsItIsEvenWithPlaceholders)
{
    Owner owner;
    owner.create(Family::Vector, "%2 and %1");
    TrackListModel rows;
    owner.refresh(rows);
    EXPECT_EQ(shown(rows), (QStringList{"%2 and %1 (vector)"}));
    EXPECT_EQ(rows.index(0).data(Qt::AccessibleTextRole).toString(), "Vector: %2 and %1");
}

TEST(TrackUi, EditsArriveAsRowChangesAndOnlyAnotherDocumentOrAssignmentResetsTheList)
{
    Owner owner(mixed());
    TrackListModel rows;
    Signals changes(rows);
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{1, 0, 0, 0, 0}));

    // An unchanged stamp sends nothing.
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{0, 0, 0, 0, 0}));

    // Creation follows the export order: the file's tracks, point masses, then vectors, and the tools last.
    owner.create(Family::Vector, "w");
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{0, 1, 0, 0, 0}));
    const auto mass = owner.create(Family::PointMass, "P");
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{0, 1, 0, 0, 0}));
    const QStringList created{"A", "v (vector)", "cm", "B", "P", "w (vector)", "axes", "TapeMeasure (no name)"};
    EXPECT_EQ(shown(rows), created);

    owner.rename(mass, "Cart");
    owner.refresh(rows);
    ASSERT_EQ(changes.changed.count(), 1);
    EXPECT_EQ(changes.changed.front().at(0).toModelIndex(), rows.index(4));
    EXPECT_EQ(changes.changed.front().at(1).toModelIndex(), rows.index(4));
    EXPECT_EQ(changes.take(), (Counts{0, 0, 0, 0, 1}));
    EXPECT_EQ(rows.index(4).data().toString(), "Cart");

    // A mark or an update outside history changes no row; several edits between two refreshes arrive together.
    const auto mark = model::setMark(owner.document, mass, 3, model::Mark{.x = 1, .y = 2});
    ASSERT_TRUE(mark);
    owner.apply(*mark);
    owner.history.update(owner.document, model::adoptMediaExtent(owner.document, 50));
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{0, 0, 0, 0, 0}));
    owner.apply(model::Remove{.object = idOf(owner.document, "v")});
    owner.apply(model::Remove{.object = mass});
    owner.create(Family::PointMass, "Q");
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{0, 1, 2, 0, 0}));
    EXPECT_EQ(shown(rows), (QStringList{"A", "cm", "B", "Q", "w (vector)", "axes", "TapeMeasure (no name)"}));

    // Undo and redo are ordinary edits.
    while (owner.history.canUndo())
    {
        ASSERT_TRUE(owner.history.undo(owner.document));
    }
    owner.refresh(rows);
    EXPECT_EQ(changes.take().front(), 0);
    EXPECT_EQ(shown(rows), (QStringList{"A", "v (vector)", "cm", "B", "axes", "TapeMeasure (no name)"}));

    // Revert keeps the runtime identity, and the assignment resets the list even though every row is the same.
    const auto key = rows.document();
    owner.history.assign(owner.document, mixed());
    owner.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{1, 0, 0, 0, 0}));
    EXPECT_EQ(rows.document().runtime, key.runtime);
    EXPECT_EQ(rows.document().assignments, key.assignments + 1);

    // Another owner's document resets it too, whatever its revision and assignment count.
    const Owner other(mixed());
    other.refresh(rows);
    EXPECT_EQ(changes.take(), (Counts{1, 0, 0, 0, 0}));
    EXPECT_EQ(rows.document().runtime, other.history.runtimeIdentity());
}

TEST(TrackUi, RowsThatChangePlacesMoveInsteadOfResetting)
{
    // No command reorders rows today. The rows of two documents with the same identities in another order stand for a
    // slice that does.
    Owner first;
    first.create(Family::PointMass, "one");
    first.create(Family::Vector, "two");
    first.create(Family::PointMass, "three");
    Owner second;
    second.create(Family::Vector, "one");
    second.create(Family::PointMass, "two");
    second.create(Family::PointMass, "three");
    TrackListModel rows;
    const ModelReports reports;
    const QAbstractItemModelTester tester(&rows, QAbstractItemModelTester::FailureReportingMode::Warning);
    auto stamp = first.stamp();
    rows.refresh(first.document, stamp, 1);
    ASSERT_EQ(shown(rows), (QStringList{"one", "three", "two (vector)"}));
    const QPersistentModelIndex three(rows.index(1));
    Signals changes(rows);

    ++stamp.revision;
    rows.refresh(second.document, stamp, 1);
    EXPECT_EQ(shown(rows), (QStringList{"two", "three", "one (vector)"}));
    const auto counts = changes.take();
    EXPECT_EQ(counts.at(0) + counts.at(1) + counts.at(2), 0);
    EXPECT_GT(counts.at(3), 0);
    EXPECT_EQ(three.data().toString(), "three");
    EXPECT_TRUE(ModelReports::failures().isEmpty()) << ModelReports::failures().join('\n').toStdString();
}

/// Reports a row it does not have, for a check that the model tester's reports reach the tests.
class BrokenModel final : public QAbstractListModel
{
  public:
    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override
    {
        return parent.isValid() ? 0 : m_Rows;
    }

    [[nodiscard]] QVariant data(const QModelIndex& /*index*/, int /*role*/) const override
    {
        return {};
    }

    void insertWithoutRows()
    {
        beginInsertRows({}, 0, 0);
        endInsertRows();
    }

  private:
    int m_Rows = 1;
};

TEST(TrackUi, RandomEditsKeepTheModelTheSelectionAndBothViewsConsistent)
{
    const ModelReports reports;
    {
        BrokenModel broken;
        const QAbstractItemModelTester tester(&broken, QAbstractItemModelTester::FailureReportingMode::Warning);
        broken.insertWithoutRows();
        ASSERT_FALSE(ModelReports::failures().isEmpty()) << "The tester's reports do not reach this test.";
        ModelReports::failures().clear();
    }

    for (std::uint32_t seed = 1; seed <= 4; ++seed)
    {
        SCOPED_TRACE(seed);
        std::mt19937 random(seed);
        const auto pick = [&](std::size_t count)
        {
            return random() % count; // A distribution would give each standard library other steps for a seed.
        };
        Owner owner(mixed());
        TrackSelection selection;
        QListView list;
        QComboBox box;
        selection.attach(list);
        selection.attach(box);
        ASSERT_EQ(list.model(), &selection.tracks());
        ASSERT_EQ(box.model(), &selection.tracks());
        const QAbstractItemModelTester tester(list.model(), QAbstractItemModelTester::FailureReportingMode::Warning);
        owner.refresh(selection);
        Signals changes(selection.tracks());
        int names = 0;
        for (int step = 0; step < 120; ++step)
        {
            SCOPED_TRACE(step);
            const auto typed = [&]() -> std::optional<ObjectId>
            {
                std::vector<ObjectId> ids;
                for (const auto& row : model::trackRows(owner.document))
                {
                    if (row.kind == TrackRowKind::Typed)
                    {
                        ids.push_back(row.id);
                    }
                }
                return ids.empty() ? std::nullopt : std::optional(ids[pick(ids.size())]);
            }();
            // What the rules give: the selected track stays unless it goes away or a step restores another.
            auto expected = selected(selection);
            switch (pick(7))
            {
            case 0:
            {
                const auto created = owner.create(pick(2) == 0 ? Family::PointMass : Family::Vector, "n" + std::to_string(++names));
                owner.refresh(selection);
                EXPECT_EQ(selected(selection), expected) << "Only its creator selects a new track.";
                EXPECT_TRUE(selection.select(owner.key(created)));
                expected = created;
                break;
            }
            case 1:
                if (typed)
                {
                    owner.rename(*typed, "n" + std::to_string(++names));
                    owner.refresh(selection);
                }
                break;
            case 2:
                if (typed)
                {
                    owner.apply(model::Remove{.object = *typed});
                    owner.refresh(selection);
                    expected = expected == typed ? std::nullopt : expected;
                }
                break;
            case 3:
            case 4:
            {
                const auto way = pick(2) == 0 ? HistoryStep::Undo : HistoryStep::Redo;
                if (way == HistoryStep::Undo ? owner.history.canUndo() : owner.history.canRedo())
                {
                    const auto affected = owner.history.affectedObjects(way);
                    ASSERT_EQ(affected.size(), 1u);
                    owner.replay(selection, way);
                    if (affected.front().change == model::ObjectChange::Restored)
                    {
                        expected = affected.front().object;
                    }
                    else if (affected.front().change == model::ObjectChange::Removed && expected == affected.front().object)
                    {
                        expected = std::nullopt;
                    }
                }
                break;
            }
            case 5:
                list.setCurrentIndex(list.model()->index(static_cast<int>(pick(selection.tracks().rows().size())), 0));
                expected = selection.tracks().rows()[static_cast<std::size_t>(list.currentIndex().row())].id;
                break;
            default:
                box.setCurrentIndex(static_cast<int>(pick(selection.tracks().rows().size())));
                expected = selection.tracks().rows()[static_cast<std::size_t>(box.currentIndex())].id;
                break;
            }
            ASSERT_EQ(selected(selection), expected);
            EXPECT_TRUE(std::ranges::equal(selection.tracks().rows(), motrack::listedTrackRows(owner.document)));
            const auto row = selection.current() ? selection.tracks().rowOf(*selection.current()) : -1;
            EXPECT_EQ(row >= 0, selection.current().has_value());
            EXPECT_EQ(box.currentIndex(), row);
            const auto chosen = list.selectionModel()->selectedIndexes();
            EXPECT_EQ(chosen.isEmpty() ? -1 : chosen.front().row(), row);
            EXPECT_LE(chosen.size(), 1);
        }
        EXPECT_EQ(changes.take().front(), 0);
    }
    EXPECT_TRUE(ModelReports::failures().isEmpty()) << ModelReports::failures().join('\n').toStdString();
}

TEST(TrackUi, OpeningSelectsTheFirstRowWhoseOriginalNameIsSavedElseTheFirstTypedUserTrack)
{
    const auto opened = [](const TrackerDocument& document) -> std::optional<std::string>
    {
        const Owner owner(document);
        TrackSelection selection;
        owner.refresh(selection);
        const auto current = selection.current();
        if (!current)
        {
            return std::nullopt;
        }
        EXPECT_EQ(current->document, owner.key({}).document);
        const auto& row = selection.tracks().rows()[static_cast<std::size_t>(selection.tracks().rowOf(*current))];
        return row.className.substr(row.className.rfind('.') + 1) + ":" + row.label;
    };
    const auto tracks = [](const std::vector<std::pair<const char*, const char*>>& saved)
    {
        std::vector<osp::PropertyValue> items;
        items.reserve(saved.size());
        for (const auto& [className, name] : saved)
        {
            items.push_back(track(className, name));
        }
        return items;
    };

    EXPECT_EQ(opened(mixed("B")), "PointMass:B");
    EXPECT_EQ(opened(mixed("v")), "Vector:v");
    // A preserved track or tool can be the selected one.
    EXPECT_EQ(opened(mixed("cm")), "CenterOfMass:cm");
    EXPECT_EQ(opened(mixed("axes")), "CoordAxes:axes");
    // Without a saved name, or with one that no listed row has, the perspective track's included: the first typed user
    // track. Names are compared exactly.
    EXPECT_EQ(opened(mixed()), "PointMass:A");
    EXPECT_EQ(opened(mixed("gone")), "PointMass:A");
    EXPECT_EQ(opened(mixed("perspective")), "PointMass:A");
    EXPECT_EQ(opened(mixed("b")), "PointMass:A");
    EXPECT_EQ(opened(mixed(" B")), "PointMass:A");
    EXPECT_EQ(opened(mixed("")), "PointMass:A");
    EXPECT_EQ(opened(import(tracks({{"CenterOfMass", "cm"}, {"Vector", "v"}, {"PointMass", "A"}}))), "Vector:v");
    // Two tracks with the saved name: the first in list order, which puts a user track before a tool saved earlier.
    EXPECT_EQ(opened(import(tracks({{"PointMass", "x"}, {"Vector", "same"}, {"PointMass", "same"}}), "same")), "Vector:same");
    EXPECT_EQ(opened(import(tracks({{"CoordAxes", "same"}, {"PointMass", "x"}, {"PointMass", "same"}}), "same")), "PointMass:same");
    // Nothing typed, or nothing at all: none.
    EXPECT_EQ(opened(import(tracks({{"CenterOfMass", "cm"}, {"CoordAxes", "axes"}}))), std::nullopt);
    EXPECT_EQ(opened(TrackerDocument()), std::nullopt);

    // `selectedtrack` keeps its original text, so it still means the track that was saved under that name, whatever
    // either track is called now; one that only took the name since is not it.
    Owner owner(mixed("B"));
    const auto mass = idOf(owner.document, "B");
    owner.rename(mass, "renamed");
    owner.rename(idOf(owner.document, "A"), "B");
    owner.create(Family::Vector, "last");
    EXPECT_EQ(opened(owner.document), "PointMass:renamed");
    // Once that track is deleted no row has the name, and a created track never had an original one.
    owner.apply(model::Remove{.object = mass});
    EXPECT_EQ(opened(owner.document), "PointMass:B");
}

/// A selection with both views, as an editor has them.
struct Editor
{
    explicit Editor(const TrackerDocument& document) : owner(document)
    {
        selection.attach(list);
        selection.attach(box);
        owner.refresh(selection);
        QObject::connect(&selection, &TrackSelection::currentChanged, &list, [this] { seen.push_back(selected(selection)); });
    }

    /// The label of the selected track, after checking that both views show it and nothing else.
    std::optional<std::string> label()
    {
        const auto current = selection.current();
        const auto row = current ? selection.tracks().rowOf(*current) : -1;
        EXPECT_EQ(box.currentIndex(), row);
        const auto chosen = list.selectionModel()->selectedIndexes();
        EXPECT_EQ(chosen.isEmpty() ? -1 : chosen.front().row(), row);
        if (row < 0)
        {
            EXPECT_FALSE(current);
            EXPECT_FALSE(list.currentIndex().isValid());
            EXPECT_TRUE(box.currentText().isEmpty());
            return std::nullopt;
        }
        return selection.tracks().rows()[static_cast<std::size_t>(row)].label;
    }

    void choose(std::string_view name)
    {
        EXPECT_TRUE(selection.select(owner.key(idOf(owner.document, name))));
        EXPECT_EQ(label(), name);
        seen.clear();
    }

    Owner owner;
    TrackSelection selection;
    QListView list;
    QComboBox box;
    /// The selected track at each `currentChanged`.
    std::vector<std::optional<ObjectId>> seen;
};

TrackerDocument threeMasses()
{
    std::vector<osp::PropertyValue> tracks;
    for (const auto* name : {"A", "B", "C"})
    {
        tracks.push_back(track("PointMass", name));
    }
    return import(std::move(tracks));
}

TEST(TrackUi, DeletingTheSelectedTrackLeavesNothingSelectedInEitherView)
{
    // The first, middle, last and only row: Qt would move each view to a neighbor.
    for (const auto* name : {"A", "B", "C"})
    {
        SCOPED_TRACE(name);
        Editor editor(threeMasses());
        editor.choose(name);
        editor.owner.apply(model::Remove{.object = idOf(editor.owner.document, name)});
        editor.owner.refresh(editor.selection);
        EXPECT_EQ(editor.label(), std::nullopt);
        EXPECT_EQ(editor.seen, (std::vector<std::optional<ObjectId>>{std::nullopt})) << "Never a neighbor on the way.";
    }
    Editor editor(import({}));
    const auto only = editor.owner.create(Family::PointMass, "only");
    editor.owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), std::nullopt) << "The first row of an empty list is not chosen by itself.";
    editor.choose("only");
    editor.owner.apply(model::Remove{.object = only});
    editor.owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), std::nullopt);
}

TEST(TrackUi, EditsToOtherTracksAndRenamesKeepTheSelection)
{
    Editor editor(threeMasses());
    auto& owner = editor.owner;
    editor.choose("C");
    const auto third = idOf(owner.document, "C");
    // Deleting A moves C up a row, which an index would follow to the wrong track.
    owner.apply(model::Remove{.object = idOf(owner.document, "A")});
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "C");
    owner.rename(third, "Cart");
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "Cart");
    EXPECT_EQ(editor.box.currentText(), "Cart");
    owner.apply(SetField{.object = third, .field = "mass", .before = osp::DecodeError::Missing, .after = 2.0});
    owner.refresh(editor.selection);
    owner.history.update(owner.document, model::adoptMediaExtent(owner.document, 9));
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "Cart");
    EXPECT_TRUE(editor.seen.empty()) << "The selected track never changed.";

    // Creating selects the new track, because its creator selects it.
    const auto created = owner.create(Family::Vector, "w");
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "Cart");
    EXPECT_TRUE(editor.selection.select(owner.key(created)));
    EXPECT_EQ(editor.label(), "w");
    EXPECT_EQ(editor.seen, (std::vector<std::optional<ObjectId>>{created}));
}

TEST(TrackUi, UndoAndRedoSelectOnlyTheTrackTheyRestore)
{
    Editor editor(threeMasses());
    auto& owner = editor.owner;
    const auto first = idOf(owner.document, "A");
    editor.choose("C");
    owner.apply(model::Remove{.object = first});
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "C");

    // Undoing the deletion of A selects A; redoing it removes the selected track, so nothing is selected.
    owner.replay(editor.selection, HistoryStep::Undo);
    EXPECT_EQ(editor.label(), "A");
    EXPECT_EQ(selected(editor.selection), first);
    owner.replay(editor.selection, HistoryStep::Redo);
    EXPECT_EQ(editor.label(), std::nullopt);
    EXPECT_EQ(editor.seen, (std::vector<std::optional<ObjectId>>{first, std::nullopt}));
    owner.replay(editor.selection, HistoryStep::Undo);
    EXPECT_EQ(editor.label(), "A");

    // Any other undo or redo keeps the selection: renaming B while C is selected.
    editor.choose("C");
    owner.rename(idOf(owner.document, "B"), "Ball");
    owner.refresh(editor.selection);
    owner.replay(editor.selection, HistoryStep::Undo);
    EXPECT_EQ(editor.label(), "C");
    owner.replay(editor.selection, HistoryStep::Redo);
    EXPECT_EQ(editor.label(), "C");
    EXPECT_TRUE(editor.seen.empty());

    // Undoing a creation while another track is selected keeps that one; redoing it selects the created track, and
    // undoing it then leaves nothing selected.
    const auto created = owner.create(Family::Vector, "w");
    owner.refresh(editor.selection);
    owner.replay(editor.selection, HistoryStep::Undo);
    EXPECT_EQ(editor.label(), "C");
    owner.replay(editor.selection, HistoryStep::Redo);
    EXPECT_EQ(selected(editor.selection), created);
    EXPECT_EQ(editor.label(), "w");
    owner.replay(editor.selection, HistoryStep::Undo);
    EXPECT_EQ(editor.label(), std::nullopt);

    // A step that restores several tracks selects the first in list order, whatever order it restores them in.
    for (const bool reversed : {false, true})
    {
        SCOPED_TRACE(reversed);
        Editor several(threeMasses());
        several.choose("B");
        const auto a = idOf(several.owner.document, "A");
        const auto c = idOf(several.owner.document, "C");
        several.owner.apply(
            model::Batch{.commands = {model::Remove{.object = reversed ? c : a}, model::Remove{.object = reversed ? a : c}}});
        several.owner.refresh(several.selection);
        EXPECT_EQ(several.label(), "B");
        several.owner.replay(several.selection, HistoryStep::Undo);
        EXPECT_EQ(several.label(), "A");
    }

    // A restored track that the list leaves out, and a singleton, select nothing new.
    Editor hidden(mixed());
    hidden.choose("B");
    hidden.owner.apply(model::Remove{.object = idOf(hidden.owner.document, "perspective")});
    hidden.owner.refresh(hidden.selection);
    hidden.owner.replay(hidden.selection, HistoryStep::Undo);
    EXPECT_EQ(hidden.label(), "B");
    const auto coordinates =
        model::createSingleton(hidden.owner.document, model::Role::Coordinates, model::CoordinatesState{.fixedOrigin = true});
    ASSERT_TRUE(coordinates);
    hidden.owner.apply(*coordinates);
    hidden.owner.replay(hidden.selection, HistoryStep::Undo);
    hidden.owner.replay(hidden.selection, HistoryStep::Redo);
    EXPECT_EQ(hidden.label(), "B");
    EXPECT_TRUE(hidden.seen.empty());
}

TEST(TrackUi, NoIdentityIsLookedUpInAnotherDocumentOrAssignment)
{
    Editor editor(threeMasses());
    auto& owner = editor.owner;
    editor.choose("C");
    const auto stale = required(editor.selection.current());

    // A replacement in the same owner: identities start at 1 again, and 3 is another track there.
    std::vector<osp::PropertyValue> tracks;
    for (const auto* name : {"first", "second", "third"})
    {
        tracks.push_back(track("PointMass", name));
    }
    const auto replacement = import(std::move(tracks), "second");
    ASSERT_EQ(idOf(replacement, "third"), stale.track);
    owner.history.replace(owner.document, replacement);
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "second") << "The Open rule applies, never the old identity.";
    EXPECT_EQ(editor.selection.tracks().rowOf(stale), -1);
    EXPECT_FALSE(editor.selection.select(stale));
    EXPECT_EQ(editor.label(), "second");

    // Revert is an assignment too, even to an equal document.
    editor.choose("third");
    const auto beforeRevert = required(editor.selection.current());
    owner.history.assign(owner.document, replacement);
    owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), "second");
    EXPECT_FALSE(editor.selection.select(beforeRevert));
    EXPECT_TRUE(editor.selection.select(owner.key(beforeRevert.track)));
    EXPECT_EQ(editor.label(), "third");

    // What a step restored in the replaced document is not looked up in the new one.
    owner.apply(model::Remove{.object = idOf(owner.document, "first")});
    owner.refresh(editor.selection);
    const auto affected = owner.history.affectedObjects(HistoryStep::Undo);
    ASSERT_EQ(affected, (std::vector<model::AffectedObject>{{.object = ObjectId{1}, .change = model::ObjectChange::Restored}}));
    owner.history.replace(owner.document, replacement);
    editor.selection.refreshAfterReplay(owner.document, owner.stamp(), owner.history.assignmentCount(), affected);
    EXPECT_EQ(editor.label(), "second");

    // Two editors share identities and nothing else.
    Editor other(replacement);
    EXPECT_FALSE(other.selection.select(required(editor.selection.current())));
    other.choose("first");
    EXPECT_EQ(editor.label(), "second");
    EXPECT_FALSE(editor.selection.select(required(other.selection.current())));
    // A selection can be cleared, and a key that is not a track selects nothing.
    other.selection.clear();
    EXPECT_EQ(other.label(), std::nullopt);
    EXPECT_FALSE(other.selection.select(other.owner.key(ObjectId{})));
    EXPECT_FALSE(other.selection.select(other.owner.key(other.owner.document.singleton(model::Role::Panel)->id)));
    EXPECT_EQ(other.label(), std::nullopt);
}

TEST(TrackUi, EitherViewSelectsForBothAndFocusAloneSelectsNothing)
{
    Editor editor(threeMasses());
    editor.list.show();
    editor.list.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&editor.list));
    EXPECT_EQ(editor.label(), "A");

    // The keyboard in the list, a click in the list, and the toolbar box.
    editor.list.setFocus();
    QTest::keyClick(&editor.list, Qt::Key_Down);
    EXPECT_EQ(editor.label(), "B");
    QTest::mouseClick(editor.list.viewport(), Qt::LeftButton, {}, editor.list.visualRect(editor.selection.tracks().index(2)).center());
    EXPECT_EQ(editor.label(), "C");
    editor.box.setCurrentIndex(0);
    EXPECT_EQ(editor.label(), "A");
    const auto a = idOf(editor.owner.document, "A");
    EXPECT_EQ(editor.seen, (std::vector<std::optional<ObjectId>>{idOf(editor.owner.document, "B"), idOf(editor.owner.document, "C"), a}));

    // After the selected track is deleted, taking the keyboard focus selects nothing until the user moves in the list.
    editor.owner.apply(model::Remove{.object = a});
    editor.owner.refresh(editor.selection);
    EXPECT_EQ(editor.label(), std::nullopt);
    editor.seen.clear();
    editor.list.clearFocus();
    editor.list.setFocus(Qt::TabFocusReason);
    ASSERT_TRUE(QTest::qWaitFor([&] { return editor.list.hasFocus(); }));
    EXPECT_FALSE(editor.selection.current());
    EXPECT_TRUE(editor.list.selectionModel()->selectedIndexes().isEmpty());
    EXPECT_EQ(editor.box.currentIndex(), -1);
    EXPECT_TRUE(editor.seen.empty());
    // A list without a current row starts at its first one, whichever key moves in it.
    QTest::keyClick(&editor.list, Qt::Key_End);
    EXPECT_EQ(editor.label(), "B");
    QTest::keyClick(&editor.list, Qt::Key_End);
    EXPECT_EQ(editor.label(), "C");

    // Ctrl+click on the selected row deselects it, for the box too.
    QTest::mouseClick(
        editor.list.viewport(), Qt::LeftButton, Qt::ControlModifier, editor.list.visualRect(editor.selection.tracks().index(1)).center());
    EXPECT_FALSE(editor.selection.current());
    EXPECT_EQ(editor.box.currentIndex(), -1);
    editor.list.hide();

    // An experiment that opens with nothing selected: the focus gives its list a current row, which is not a choice.
    std::vector<osp::PropertyValue> tracks;
    tracks.push_back(track("CenterOfMass", "cm"));
    tracks.push_back(track("CoordAxes", "axes"));
    Editor preserved(import(std::move(tracks)));
    EXPECT_EQ(preserved.label(), std::nullopt);
    preserved.list.show();
    preserved.list.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&preserved.list));
    preserved.list.clearFocus();
    preserved.list.setFocus(Qt::TabFocusReason);
    ASSERT_TRUE(QTest::qWaitFor([&] { return preserved.list.currentIndex().isValid(); })) << "Qt no longer gives it one.";
    EXPECT_FALSE(preserved.selection.current());
    EXPECT_TRUE(preserved.list.selectionModel()->selectedIndexes().isEmpty());
    EXPECT_EQ(preserved.box.currentIndex(), -1);
    EXPECT_TRUE(preserved.seen.empty());
}

TEST(TrackUi, TheListKeepsItsPlaceUntilARowOrTheSelectionChanges)
{
    std::vector<osp::PropertyValue> tracks;
    tracks.reserve(40);
    for (int number = 0; number < 40; ++number)
    {
        tracks.push_back(track("PointMass", "mass " + std::to_string(number)));
    }
    Editor editor(import(std::move(tracks)));
    auto& list = editor.list;
    list.resize(160, 120);
    list.show();
    ASSERT_TRUE(QTest::qWaitForWindowExposed(&list));
    const auto row = [&](int number)
    {
        return list.viewport()->rect().intersects(list.visualRect(list.model()->index(number, 0)));
    };
    const auto first = idOf(editor.owner.document, "mass 0");
    EXPECT_EQ(editor.label(), "mass 0");
    EXPECT_TRUE(row(0));
    list.scrollToBottom();
    ASSERT_FALSE(row(0));
    const auto place = list.verticalScrollBar()->value();

    // Marks, as in a tracking run, and a mass change no row, so the list stays where the user scrolled it.
    for (int frame = 0; frame < 3; ++frame)
    {
        editor.owner.apply(model::setMark(editor.owner.document, first, frame, model::Mark{.x = 1, .y = 2}).value());
        editor.owner.refresh(editor.selection);
        EXPECT_EQ(list.verticalScrollBar()->value(), place);
        EXPECT_TRUE(row(39));
        EXPECT_FALSE(row(0));
    }
    editor.owner.apply(SetField{.object = first, .field = "mass", .before = osp::DecodeError::Missing, .after = 2.0});
    editor.owner.refresh(editor.selection);
    EXPECT_EQ(list.verticalScrollBar()->value(), place) << "A mass edit scrolled the list.";
    EXPECT_FALSE(row(0));
    // A rename brings the selected row back into view.
    editor.owner.rename(idOf(editor.owner.document, "mass 20"), "other");
    editor.owner.refresh(editor.selection);
    EXPECT_TRUE(row(0));
    editor.choose("mass 39");
    EXPECT_TRUE(row(39));
}

TEST(TrackUi, ASelectionAndItsViewsCanBeDestroyedInEitherOrder)
{
    const Owner owner(threeMasses());
    // A view first: the other view still follows.
    TrackSelection selection;
    auto list = std::make_unique<QListView>();
    QComboBox box;
    selection.attach(*list);
    selection.attach(box);
    owner.refresh(selection);
    list.reset();
    EXPECT_TRUE(selection.select(owner.key(idOf(owner.document, "C"))));
    EXPECT_EQ(box.currentText(), "C");

    // The selection first: what the views then report reaches nothing.
    auto gone = std::make_unique<TrackSelection>();
    QListView otherList;
    QComboBox otherBox;
    gone->attach(otherList);
    gone->attach(otherBox);
    owner.refresh(*gone);
    EXPECT_EQ(otherBox.currentText(), "A");
    int changes = 0;
    QObject::connect(gone.get(), &TrackSelection::currentChanged, &otherList, [&] { ++changes; });
    gone.reset();
    EXPECT_EQ(changes, 0);
    EXPECT_EQ(otherBox.count(), 0);
}

// The editor window: the same rules through its own actions, keys, clicks, dialogs and workers.

constexpr auto NAME_IN_USE = "Another track already has this name. Choose a different name.";
constexpr auto STALE = "The experiment changed in the meantime, so nothing was done.";
constexpr auto SELECT_FIRST = "Select a track first.";

osp::PropertyValue frameData(std::string_view frameClass, const std::map<int, std::vector<osp::PropertyValue>>& frames)
{
    std::vector<std::optional<osp::PropertyValue>> elements(frames.empty() ? 0 : static_cast<std::size_t>(frames.rbegin()->first) + 1);
    for (const auto& [frame, fields] : frames)
    {
        elements.at(static_cast<std::size_t>(frame)) =
            osp::objectProperty({}, osp::ObjectValue{.className = cls(frameClass), .properties = fields});
    }
    return osp::arrayProperty("framedata", "[L" + cls(frameClass) + ";", elements);
}

osp::PropertyValue massTrack(std::string_view name, const std::map<int, model::Mark>& marks = {})
{
    std::vector<osp::PropertyValue> fields;
    if (!marks.empty())
    {
        std::map<int, std::vector<osp::PropertyValue>> frames;
        for (const auto& [frame, mark] : marks)
        {
            frames[frame] = {osp::doubleProperty("x", mark.x), osp::doubleProperty("y", mark.y)};
        }
        fields.push_back(frameData("PointMass$FrameData", frames));
    }
    return track("PointMass", name, std::move(fields));
}

/// A vector with one sample, at frame 0.
osp::PropertyValue vectorTrack(std::string_view name)
{
    return track("Vector",
                 name,
                 {frameData("Vector$FrameData",
                            {{0,
                              {osp::doubleProperty("xtail", 10),
                               osp::doubleProperty("ytail", 12),
                               osp::doubleProperty("xcomponent", 5),
                               osp::doubleProperty("ycomponent", 6)}}})});
}

/// Writes an experiment of three frames, in which a textured patch moves 6 pixels to the right, from (22, 22).
QString writeExperiment(const QTemporaryDir& folder,
                        const QString& name,
                        std::vector<osp::PropertyValue> tracks,
                        std::optional<std::string_view> selectedTrack = std::nullopt,
                        std::optional<std::string_view> massUnit = std::nullopt)
{
    std::vector<std::optional<osp::PropertyValue>> paths;
    paths.reserve(3);
    for (int frame = 0; frame < 3; ++frame)
    {
        const auto image = QString("frame%1.png").arg(frame);
        QImage pixels(64, 48, QImage::Format_Grayscale8);
        pixels.fill(30);
        for (int y = -5; y <= 5; ++y)
        {
            for (int x = -5; x <= 5; ++x)
            {
                pixels.scanLine(22 + y)[22 + frame * 6 + x] =
                    static_cast<uchar>(((x + 5) * 71 + (y + 5) * 103 + (x * y + 25) * 19) % 190 + 30);
            }
        }
        if (!pixels.save(folder.filePath(image)))
        {
            throw std::runtime_error("Could not write a frame.");
        }
        paths.emplace_back(osp::stringProperty({}, image.toStdString()));
    }
    const osp::ObjectValue video{
        .className = "org.opensourcephysics.media.core.ImageVideo",
        .properties = {osp::doubleProperty("delta_t", 50), osp::arrayProperty("paths", "[Ljava.lang.String;", paths)}};
    const osp::ObjectValue clip{.className = "org.opensourcephysics.media.core.VideoClip",
                                .properties = {osp::intProperty("startframe", 0),
                                               osp::intProperty("stepsize", 1),
                                               osp::intProperty("stepcount", 3),
                                               osp::objectProperty("video", video)}};
    QFile file(folder.filePath(name));
    const auto xml = QByteArray::fromStdString(trackerXml(std::move(tracks), selectedTrack, clip, massUnit));
    if (!file.open(QIODevice::WriteOnly) || file.write(xml) != xml.size())
    {
        throw std::runtime_error("Could not write the experiment.");
    }
    return file.fileName();
}

template <typename T> T& child(const motrack::MainWindow& window, const char* name)
{
    auto* found = window.findChild<T*>(name);
    if (found == nullptr)
    {
        throw std::runtime_error(std::string("The window has no ") + name);
    }
    return *found;
}

bool click(motrack::MainWindow& window, double x, double y, bool shift = true)
{
    auto* canvas = dynamic_cast<motrack::VideoCanvas*>(window.findChild<QWidget*>("videoCanvas"));
    return canvas != nullptr && canvas->pick({x, y}, shift);
}

QString status(const motrack::MainWindow& window)
{
    return window.statusBar()->currentMessage();
}

QString chosen(const motrack::MainWindow& window)
{
    return child<QComboBox>(window, "trackPicker").currentText();
}

void choose(const motrack::MainWindow& window, const QString& name)
{
    auto& box = child<QComboBox>(window, "trackPicker");
    box.setCurrentIndex(box.findText(name));
    ASSERT_EQ(box.currentText(), name);
}

QStringList listed(const motrack::MainWindow& window)
{
    return shown(*child<QListView>(window, "trackList").model());
}

/// Right-clicks a listed row, which opens its menu unless its track is gone.
void rightClick(const motrack::MainWindow& window, const QString& name)
{
    auto& list = child<QListView>(window, "trackList");
    const auto row = static_cast<int>(shown(*list.model()).indexOf(name));
    const auto place = list.visualRect(list.model()->index(row, 0)).center();
    QContextMenuEvent event(QContextMenuEvent::Mouse, place, list.viewport()->mapToGlobal(place));
    QApplication::sendEvent(list.viewport(), &event);
}

QMenu& rowMenu(const motrack::MainWindow& window, const QString& name)
{
    rightClick(window, name);
    return child<QMenu>(window, "trackRowMenu");
}

void close(QMenu& menu)
{
    menu.close();
    QCoreApplication::sendPostedEvents(&menu, QEvent::DeferredDelete);
}

std::optional<model::Mark> markOf(const TrackerDocument& document, ObjectId id, int frame)
{
    const auto* object = document.object(id);
    const auto* mass = object != nullptr ? std::get_if<model::PointMassState>(object->value.get()) : nullptr;
    const auto* found = mass != nullptr ? mass->marks.find(frame) : nullptr;
    return found != nullptr ? std::optional(found->value) : std::nullopt;
}

/// One experiment of a workspace: its editor, and the live document and history that the editor shows and edits.
struct Bench
{
    explicit Bench(const QString& path, std::shared_ptr<motrack::WorkspaceContext> shared = {})
        : workspace(shared ? std::move(shared) : std::make_shared<motrack::WorkspaceContext>())
    {
        auto input = motrack::prepareWorkspaceInput(path);
        id = motrack::adoptWorkspaceInput(workspace->session(), input).documents.front();
        open();
    }

    /// Creates the editor, again after it was hidden.
    void open()
    {
        window.reset();
        window = std::make_unique<motrack::MainWindow>(workspace, id);
        window->show();
    }

    [[nodiscard]] TrackerDocument& document() const
    {
        return workspace->session().project(id);
    }

    /// A copy of the live document, to compare it with later. A reference would compare the document with itself.
    [[nodiscard]] TrackerDocument snapshot() const
    {
        return document();
    }

    [[nodiscard]] motrack::TrackEdits& edits() const
    {
        return workspace->session().history(id);
    }

    /// Applies a command as something other than this editor would, so the editor does not know of it yet.
    void elsewhere(const model::Command& command) const
    {
        const auto applied = edits().apply(document(), command);
        ASSERT_TRUE(applied) << applied.error().message;
    }

    std::shared_ptr<motrack::WorkspaceContext> workspace;
    QUuid id;
    std::unique_ptr<motrack::MainWindow> window;
};

/// Answers the modal dialogs that open while it lives, one after another. A dialog without an answer, or one that its
/// answer leaves open for five seconds, fails the test and is rejected, so that nothing hangs.
class DialogAnswers
{
  public:
    using Answer = std::function<void(QDialog&)>;

    explicit DialogAnswers(std::vector<Answer> answers) : m_Answers(std::move(answers))
    {
        QObject::connect(&m_Timer, &QTimer::timeout, &m_Timer, [this] { answer(); });
        m_Timer.start(1);
    }

    [[nodiscard]] std::size_t given() const
    {
        return m_Given;
    }

  private:
    void answer()
    {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (dialog == nullptr)
        {
            return;
        }
        if (!dialog->property("answered").toBool())
        {
            dialog->setProperty("answered", true);
            m_Open.start();
            if (m_Given < m_Answers.size())
            {
                m_Answers[m_Given++](*dialog);
                return;
            }
            ADD_FAILURE() << "A dialog opened that the test does not answer.";
        }
        else if (m_Open.elapsed() < 5000)
        {
            return;
        }
        else
        {
            ADD_FAILURE() << "A dialog stayed open.";
        }
        dialog->reject();
    }

    std::vector<Answer> m_Answers;
    std::size_t m_Given = 0;
    QElapsedTimer m_Open;
    QTimer m_Timer;
};

QInputDialog& nameDialog(QDialog& dialog)
{
    auto* input = qobject_cast<QInputDialog*>(&dialog);
    if (input == nullptr)
    {
        throw std::runtime_error("This is not the rename dialog.");
    }
    return *input;
}

/// Types a name into the rename dialog and accepts it, after `before`.
DialogAnswers::Answer typeName(const QString& name, const std::function<void()>& before = {})
{
    return [name, before](QDialog& dialog)
    {
        if (before)
        {
            before();
        }
        nameDialog(dialog).setTextValue(name);
        dialog.accept();
    };
}

/// Types a mass into its dialog and accepts it, after `before`.
DialogAnswers::Answer typeMass(const QString& mass, const std::function<void()>& before = {})
{
    return [mass, before](QDialog& dialog)
    {
        if (before)
        {
            before();
        }
        auto* field = dialog.findChild<QLineEdit*>("numberInput");
        if (field != nullptr)
        {
            field->setText(mass);
        }
        EXPECT_NE(field, nullptr);
        dialog.accept();
    };
}

TEST(TrackUi, TheWindowOffersWhatATrackAllowsAndSaysWhyItRefusesTheRest)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder,
                                      "kinds.trk",
                                      {massTrack("A", {{0, {.x = 22, .y = 22}}}),
                                       vectorTrack("v"),
                                       track("CenterOfMass", "cm"),
                                       track("CoordAxes", "axes"),
                                       track("TapeMeasure", "tape")}));
    auto& window = *bench.window;
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window));
    auto& list = child<QListView>(window, "trackList");
    const auto enabled = [&](const char* name)
    {
        return child<QAction>(window, name).isEnabled();
    };
    // Each way to edit the selected track. With a track or none that does not allow it, each gives the same reason and
    // changes nothing.
    const auto expectRefused = [&](const QString& reason)
    {
        const auto before = bench.snapshot();
        const auto revision = bench.edits().revision();
        list.setFocus();
        ASSERT_TRUE(QTest::qWaitFor([&] { return list.hasFocus(); }));
        const std::vector<std::pair<const char*, std::function<void()>>> ways{
            {"Shift-click", [&] { EXPECT_TRUE(click(window, 5, 5)); }},
            {"Repeat previous mark", [&] { child<QAction>(window, "repeatMark").trigger(); }},
            {"F2", [&] { QTest::keyClick(&list, Qt::Key_F2); }},
            {"Delete", [&] { QTest::keyClick(&list, Qt::Key_Delete); }},
        };
        const DialogAnswers none(std::vector<DialogAnswers::Answer>{}); // A dialog here would be a failure.
        for (const auto& [name, run] : ways)
        {
            window.statusBar()->clearMessage();
            run();
            EXPECT_EQ(status(window), reason) << name;
        }
        EXPECT_EQ(bench.document(), before);
        EXPECT_EQ(bench.edits().revision(), revision);
    };
    for (const auto& [name, family] : std::vector<std::pair<QString, Family>>{{"A", Family::PointMass},
                                                                              {"v (vector)", Family::Vector},
                                                                              {"cm", Family::Unknown},
                                                                              {"axes", Family::Unknown},
                                                                              {"tape", Family::Unknown}})
    {
        SCOPED_TRACE(name.toStdString());
        choose(window, name);
        const auto actions = motrack::trackActions(family);
        EXPECT_EQ(enabled("renamePointMass"), actions.edit);
        EXPECT_EQ(enabled("removePointMass"), actions.edit);
        EXPECT_EQ(enabled("removeMark"), actions.mark) << "Both typed tracks hold something on this frame.";
        EXPECT_EQ(enabled("setPointMassValue"), actions.mass);
        EXPECT_EQ(enabled("autoTracker"), actions.autoTrack);
        EXPECT_EQ(enabled("exportPlotData"), actions.plot) << "Without data the plot says that it has none.";
        EXPECT_EQ(child<QComboBox>(window, "plotQuantity").isEnabled(), actions.plot);
        EXPECT_EQ(child<QCheckBox>(window, "linearFit").isEnabled(), actions.plot);

        auto& menu = rowMenu(window, name);
        EXPECT_EQ(menu.findChild<QAction*>("renameRowTrack")->isEnabled(), actions.edit);
        EXPECT_EQ(menu.findChild<QAction*>("removeRowTrack")->isEnabled(), actions.edit);
        EXPECT_EQ(menu.findChild<QAction*>("setRowMass") != nullptr, actions.mass);
        EXPECT_EQ(menu.actions().front()->text() == TrackListModel::readOnlyReason(), !actions.edit);
        close(menu);
        if (!actions.edit)
        {
            expectRefused(TrackListModel::readOnlyReason());
        }
    }

    child<QComboBox>(window, "trackPicker").setCurrentIndex(-1);
    for (const auto* name : {"renamePointMass", "removePointMass", "removeMark", "setPointMassValue", "autoTracker", "exportPlotData"})
    {
        EXPECT_FALSE(enabled(name)) << name;
    }
    expectRefused(SELECT_FIRST);
}

TEST(TrackUi, AfterDeletingTheSelectedTrackNoClickMarksItsNeighbour)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "three.trk", {massTrack("A"), massTrack("B", {{0, {.x = 5, .y = 6}}}), massTrack("C")}));
    auto& window = *bench.window;
    window.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&window));
    auto& list = child<QListView>(window, "trackList");
    const auto b = idOf(bench.document(), "B");
    choose(window, "B");
    list.setFocus();
    ASSERT_TRUE(QTest::qWaitFor([&] { return list.hasFocus(); }));
    QTest::keyClick(&list, Qt::Key_Delete);
    EXPECT_EQ(listed(window), (QStringList{"A", "C"}));
    EXPECT_TRUE(chosen(window).isEmpty());
    EXPECT_EQ(child<QComboBox>(window, "trackPicker").placeholderText(), "No track selected");

    const auto deleted = bench.snapshot();
    EXPECT_TRUE(click(window, 10, 11));
    EXPECT_EQ(status(window), SELECT_FIRST);
    child<QAction>(window, "repeatMark").trigger();
    QTest::keyClick(&list, Qt::Key_Delete);
    EXPECT_EQ(bench.document(), deleted) << "Nothing marked or deleted a neighbour.";

    // Undo restores and selects the deleted track, and a click marks it alone.
    child<QAction>(window, "undoEdit").trigger();
    EXPECT_EQ(chosen(window), "B");
    EXPECT_TRUE(click(window, 10, 11));
    EXPECT_EQ(markOf(bench.document(), b, 0), (model::Mark{.x = 10, .y = 11}));
    EXPECT_EQ(markOf(bench.document(), idOf(bench.document(), "A"), 0), std::nullopt);
    EXPECT_EQ(markOf(bench.document(), idOf(bench.document(), "C"), 0), std::nullopt);
}

struct NewTrack
{
    const char* action;
    const char* name; ///< The English pattern of its names, without the number.
    Family family;
    const char* suffix; ///< What the list adds to the name.
    const char* hint;
};

const std::vector<NewTrack>& newTracks()
{
    static const std::vector<NewTrack> list{
        {.action = "newPointMass",
         .name = "Point Mass ",
         .family = Family::PointMass,
         .suffix = "",
         .hint = "Shift-click the image to mark the selected point mass."},
        {.action = "newVector",
         .name = "Vector ",
         .family = Family::Vector,
         .suffix = " (vector)",
         .hint = "Shift-click the vector tail, then its tip. Escape cancels."},
    };
    return list;
}

TEST(TrackUi, NewTakesTheNextNameThatNoKindOfTrackHas)
{
    for (const auto& created : newTracks())
    {
        // The other editable kind, a preserved track, a tool and the track that the list leaves out.
        for (const auto* blocker :
             {created.family == Family::PointMass ? "Vector" : "PointMass", "CenterOfMass", "TapeMeasure", "PerspectiveTrack"})
        {
            SCOPED_TRACE(std::string(created.action) + " with a " + blocker);
            const QTemporaryDir folder;
            // One track of the action's own kind, so its first choice is number 2, which the other track has already.
            const auto first = std::string(created.name) + "2";
            const Bench bench(writeExperiment(
                folder, "names.trk", {created.family == Family::PointMass ? massTrack("own") : vectorTrack("own"), track(blocker, first)}));
            auto& window = *bench.window;
            ASSERT_TRUE(model::trackLabelInUse(bench.document(), first));
            const auto before = bench.snapshot();
            child<QAction>(window, created.action).trigger();

            const auto name = std::string(created.name) + "3";
            EXPECT_EQ(chosen(window), QString::fromStdString(name) + created.suffix);
            EXPECT_EQ(bench.document().object(idOf(bench.document(), name))->family(), created.family);
            EXPECT_EQ(bench.document().objects().size(), before.objects().size() + 1);
            EXPECT_EQ(status(window), created.hint);
            // One step, and a second track takes the number after it.
            child<QAction>(window, created.action).trigger();
            EXPECT_EQ(chosen(window), QString(created.name) + "4" + created.suffix);
            child<QAction>(window, "undoEdit").trigger();
            child<QAction>(window, "undoEdit").trigger();
            EXPECT_FALSE(child<QAction>(window, "undoEdit").isEnabled());
            EXPECT_EQ(motrack::listedTrackRows(bench.document()), motrack::listedTrackRows(before));
        }
    }
}

/// Runs a callback when the interface asks for the translation of one text, and translates nothing.
class TextWatcher final : public QTranslator
{
  public:
    TextWatcher(QString text, std::function<void()> run) : m_Text(std::move(text)), m_Run(std::move(run))
    {
        QCoreApplication::installTranslator(this);
    }

    ~TextWatcher() override
    {
        QCoreApplication::removeTranslator(this);
    }

    TextWatcher(const TextWatcher&) = delete;
    TextWatcher& operator=(const TextWatcher&) = delete;
    TextWatcher(TextWatcher&&) = delete;
    TextWatcher& operator=(TextWatcher&&) = delete;

    [[nodiscard]] bool isEmpty() const override
    {
        return false;
    }

    QString translate(const char* /*context*/, const char* source, const char* /*disambiguation*/, int /*n*/) const override
    {
        if (m_Run && m_Text == QString::fromUtf8(source))
        {
            std::exchange(m_Run, {})();
        }
        return {};
    }

    [[nodiscard]] bool ran() const
    {
        return !m_Run;
    }

  private:
    QString m_Text;
    mutable std::function<void()> m_Run;
};

TEST(TrackUi, NewSaysThatItsNameWasTakenMeanwhileAndChangesNothing)
{
    for (const auto& created : newTracks())
    {
        SCOPED_TRACE(created.action);
        const QTemporaryDir folder;
        const Bench bench(writeExperiment(folder, "taken.trk", {massTrack("A"), vectorTrack("v")}, "A"));
        auto& window = *bench.window;
        const auto name = std::string(created.name) + "2";
        std::optional<TrackerDocument> taken;
        std::uint64_t revision = 0;
        {
            // The action asks for its hint after it has chosen the name and before it creates the track. Just then, the
            // other track takes that name.
            const TextWatcher watcher(
                created.hint,
                [&]
                {
                    ASSERT_FALSE(model::trackLabelInUse(bench.document(), name));
                    const auto* other = created.family == Family::PointMass ? "v" : "A";
                    bench.elsewhere(
                        SetField{.object = idOf(bench.document(), other), .field = "name", .before = std::string(other), .after = name});
                    taken = bench.document();
                    revision = bench.edits().revision();
                });
            child<QAction>(window, created.action).trigger();
            EXPECT_TRUE(watcher.ran());
        }
        ASSERT_TRUE(taken);
        EXPECT_EQ(status(window), NAME_IN_USE);
        EXPECT_EQ(bench.document(), taken);
        EXPECT_EQ(bench.edits().revision(), revision);
        EXPECT_EQ(listed(window).size(), 2);

        // The next attempt chooses again.
        child<QAction>(window, created.action).trigger();
        EXPECT_EQ(chosen(window), QString(created.name) + "3" + created.suffix);
        EXPECT_EQ(status(window), created.hint);
    }
}

TEST(TrackUi, NewSaysWhenTheExperimentCannotHoldAnotherTrack)
{
    for (const auto* action : {"newPointMass", "newVector"})
    {
        SCOPED_TRACE(action);
        const QTemporaryDir folder;
        const Bench bench(writeExperiment(folder, "full.trk", {massTrack("A")}));
        auto parts = bench.document().parts();
        parts.nextObjectId = parts.countdownLowWater;
        auto full = TrackerDocument::assemble(std::move(parts));
        ASSERT_TRUE(full);
        // The last identity was used elsewhere, so the window still offers the action.
        bench.edits().update(bench.document(), *std::move(full));
        ASSERT_FALSE(bench.document().hasCounterCapacity());
        const auto before = bench.snapshot();
        auto& create = child<QAction>(*bench.window, action);
        ASSERT_TRUE(create.isEnabled());
        create.trigger();
        EXPECT_EQ(status(*bench.window), "This experiment cannot hold any more tracks.");
        EXPECT_EQ(bench.document(), before);
        EXPECT_FALSE(bench.edits().canUndo());
    }
}

TEST(TrackUi, TheNamesOfNewTracksAreValidAndDifferInEveryLanguage)
{
    const QDir catalogs(QString::fromUtf8(MOTRACK_TRANSLATIONS));
    int loaded = 0;
    for (const auto& file : catalogs.entryList({"motrack_*.qm"}))
    {
        SCOPED_TRACE(file.toStdString());
        QTranslator translator;
        ASSERT_TRUE(translator.load(catalogs.filePath(file)));
        ASSERT_TRUE(QCoreApplication::installTranslator(&translator));
        const auto remove = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
        for (const auto* pattern : {"Point Mass %1", "Vector %1"})
        {
            const auto one = motrack::MainWindow::tr(pattern).arg(1).toStdString();
            const auto two = motrack::MainWindow::tr(pattern).arg(2).toStdString();
            EXPECT_TRUE(model::isTrackerTrackName(one)) << one;
            EXPECT_TRUE(model::isTrackerTrackName(two)) << two;
            EXPECT_NE(one, two) << "New would never find a free name.";
        }
        ++loaded;
    }
    EXPECT_GE(loaded, 31);
}

TEST(TrackUi, ARefusedRenameKeepsTheTypedNameAndSaysWhy)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder,
                                      "rename.trk",
                                      {massTrack("A"),
                                       massTrack("B"),
                                       vectorTrack("v"),
                                       track("CenterOfMass", "cm"),
                                       track("TapeMeasure", "tape"),
                                       track("PerspectiveTrack", "perspective")},
                                      "A"));
    auto& window = *bench.window;
    const auto before = bench.snapshot();
    const std::vector<std::pair<QString, QString>> refused{
        {"B", NAME_IN_USE},
        {"v", NAME_IN_USE},
        {"cm", NAME_IN_USE},
        {"tape", NAME_IN_USE},
        {"perspective", NAME_IN_USE},
        {"  ", "Enter a track name."},
        {"Ball, red", "A track name cannot contain a comma or semicolon, because Tracker files separate track names with them."},
        {"a;b", "A track name cannot contain a comma or semicolon, because Tracker files separate track names with them."},
        // The dialog trims what is typed, and the reason describes the trimmed name.
        {" a,b ", "A track name cannot contain a comma or semicolon, because Tracker files separate track names with them."},
        {"a]]>b", QString::fromUtf8("A track name cannot contain “]]>”, because Tracker files would end the name there.")},
        {"null", QString::fromUtf8("A track name cannot be “null”, because Tracker files read it as no name.")},
        {QString(4097, 'n'), "A track name can have at most 4096 characters."},
        {"a\tb", "A track name cannot contain invisible characters, such as tabs or line breaks."},
    };
    for (const auto& [name, reason] : refused)
    {
        SCOPED_TRACE(name.toStdString());
        // The dialog opens again with the refused name and the reason. This time it is cancelled.
        const DialogAnswers answers({typeName(name),
                                     [&](QDialog& dialog)
                                     {
                                         EXPECT_EQ(nameDialog(dialog).textValue(), name);
                                         EXPECT_TRUE(nameDialog(dialog).labelText().startsWith(reason))
                                             << nameDialog(dialog).labelText().toStdString();
                                         EXPECT_EQ(bench.document(), before);
                                         dialog.reject();
                                     }});
        child<QAction>(window, "renamePointMass").trigger();
        EXPECT_EQ(answers.given(), 2u);
        EXPECT_EQ(bench.document(), before);
        EXPECT_FALSE(bench.edits().canUndo());
        EXPECT_EQ(chosen(window), "A");
    }

    // Corrected in the same dialog, the rename is one step. Its own name again is no edit, and no refusal.
    const DialogAnswers answers({typeName("B"), typeName("Ball"), typeName("Ball")});
    child<QAction>(window, "renamePointMass").trigger();
    EXPECT_EQ(chosen(window), "Ball");
    EXPECT_EQ(answers.given(), 2u);
    const auto revision = bench.edits().revision();
    child<QAction>(window, "renamePointMass").trigger();
    EXPECT_EQ(answers.given(), 3u);
    EXPECT_EQ(bench.edits().revision(), revision);
    child<QAction>(window, "undoEdit").trigger();
    EXPECT_FALSE(bench.edits().canUndo());
    EXPECT_EQ(chosen(window), "A");
}

TEST(TrackUi, AcceptingAnUnchangedNameWithSpacesAtItsEndsIsNoEdit)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "spaces.trk", {massTrack("Ball "), massTrack(" Cart")}));
    auto& window = *bench.window;
    const auto before = bench.snapshot();
    for (const QString name : {"Ball ", " Cart"})
    {
        SCOPED_TRACE(name.toStdString());
        const auto id = idOf(bench.document(), name.toStdString());
        ASSERT_EQ(model::graphLabel(*bench.document().object(id)), name.toStdString()); // No command can make such a name.
        choose(window, name);
        const DialogAnswers answers({[&](QDialog& dialog)
                                     {
                                         EXPECT_EQ(nameDialog(dialog).textValue(), name);
                                         dialog.accept();
                                     }});
        child<QAction>(window, "renamePointMass").trigger();
        EXPECT_EQ(answers.given(), 1u);
        EXPECT_EQ(bench.document(), before);
        EXPECT_FALSE(bench.edits().canUndo());
        EXPECT_FALSE(window.isWindowModified());
    }

    // Typing the name without its space is still a rename, in one step.
    choose(window, "Ball ");
    const DialogAnswers answers({typeName("Ball")});
    child<QAction>(window, "renamePointMass").trigger();
    EXPECT_EQ(answers.given(), 1u);
    EXPECT_EQ(chosen(window), "Ball");
    child<QAction>(window, "undoEdit").trigger();
    EXPECT_EQ(chosen(window), "Ball ");
    EXPECT_FALSE(bench.edits().canUndo());
}

TEST(TrackUi, ClipSettingsSayWhyTheyWereNotChangedAndNothingWhenAcceptedUnchanged)
{
    const auto run = [](Bench& bench, const std::function<void(QDialog&)>& change)
    {
        bench.window->statusBar()->clearMessage();
        const DialogAnswers answers({[&](QDialog& dialog)
                                     {
                                         change(dialog);
                                         dialog.accept();
                                     }});
        child<QAction>(*bench.window, "clipSettings").trigger();
        EXPECT_EQ(answers.given(), 1u);
    };
    {
        const QTemporaryDir folder;
        Bench bench(writeExperiment(folder, "clip.trk", {massTrack("A")}));
        const auto before = bench.snapshot();
        run(bench, [](QDialog&) {});
        EXPECT_EQ(status(*bench.window), QString());
        EXPECT_EQ(bench.document(), before);
        EXPECT_FALSE(bench.edits().canUndo());

        run(bench, [](QDialog& dialog) { dialog.findChild<QSpinBox*>("clipEnd")->setValue(1); });
        EXPECT_EQ(status(*bench.window), QString());
        EXPECT_TRUE(bench.edits().canUndo());
        EXPECT_EQ(child<QSlider>(*bench.window, "stepSlider").maximum(), 1);

        // The source turns out to have two frames while the dialog still offers the third.
        std::optional<TrackerDocument> shorter;
        const auto revision = bench.edits().revision();
        run(bench,
            [&](QDialog& dialog)
            {
                bench.edits().update(bench.document(), model::adoptMediaExtent(bench.document(), 2));
                shorter = bench.document();
                auto* end = dialog.findChild<QSpinBox*>("clipEnd");
                end->setValue(2);
                EXPECT_EQ(end->value(), 2);
            });
        EXPECT_EQ(status(*bench.window), "This edit could not be made.");
        EXPECT_EQ(bench.document(), shorter);
        EXPECT_EQ(bench.edits().revision(), revision);
    }

    // Another movie frame is requested while the dialog is open. The movie's index is complete, so it changes nothing.
    Bench bench(QString::fromUtf8(MOTRACK_FIXTURES) + "/movie.trk");
    const auto& canvas = child<QWidget>(*bench.window, "videoCanvas");
    ASSERT_TRUE(QTest::qWaitFor(
        [&] { return canvas.accessibleName() == "Frame 1" && !bench.workspace->session().document(bench.id).movieFrameTimes.empty(); }));
    const auto before = bench.snapshot();
    run(bench,
        [&](QDialog& dialog)
        {
            child<QSlider>(*bench.window, "stepSlider").setValue(1);
            auto* stride = dialog.findChild<QSpinBox*>("clipStride");
            stride->setValue(1);
            EXPECT_EQ(stride->value(), 1);
        });
    EXPECT_EQ(status(*bench.window), STALE);
    EXPECT_EQ(bench.document(), before);
    EXPECT_FALSE(bench.edits().canUndo());
}

TEST(TrackUi, ARefusedMassKeepsTheTypedMassAndSaysWhy)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "mass.trk", {massTrack("A")}));
    auto& window = *bench.window;
    const auto before = bench.snapshot();
    const DialogAnswers answers({typeMass("1e-40"),
                                 [&](QDialog& dialog)
                                 {
                                     QStringList texts;
                                     for (const auto* label : dialog.findChildren<QLabel*>())
                                     {
                                         texts.push_back(label->text());
                                     }
                                     EXPECT_TRUE(texts.join('\n').contains("Enter a mass of at least 1")) << texts.join('\n').toStdString();
                                     auto* field = dialog.findChild<QLineEdit*>("numberInput");
                                     ASSERT_NE(field, nullptr);
                                     EXPECT_DOUBLE_EQ(field->text().toDouble(), 1e-40);
                                     EXPECT_EQ(bench.document(), before);
                                     field->setText("2.5");
                                     dialog.accept();
                                 }});
    child<QAction>(window, "setPointMassValue").trigger();
    EXPECT_EQ(answers.given(), 2u);
    EXPECT_EQ(std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), "A"))->value).mass, 2.5);
    child<QAction>(window, "undoEdit").trigger();
    EXPECT_FALSE(bench.edits().canUndo());
}

TEST(TrackUi, TheMassDialogShowsAUnitFromAFileExactlyAsWritten)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "unit.trk", {massTrack("A")}, std::nullopt, WRITTEN));
    ASSERT_EQ(bench.workspace->session().legacyView(bench.id)->massUnit, WRITTEN);
    const auto label = [](const QDialog& dialog)
    {
        const auto* form = qobject_cast<QFormLayout*>(dialog.layout());
        auto* field = dialog.findChild<QLineEdit*>("numberInput");
        const auto* found = form != nullptr ? qobject_cast<QLabel*>(form->labelForField(field)) : nullptr;
        return found != nullptr ? shownText(found->text()) : QString();
    };
    const auto unit = QString("Mass (") + WRITTEN + ')';
    const DialogAnswers answers({[&](QDialog& dialog)
                                 {
                                     EXPECT_EQ(label(dialog), unit);
                                     typeMass("1e-40")(dialog);
                                 },
                                 [&](QDialog& dialog)
                                 {
                                     const auto lines = label(dialog).split('\n');
                                     EXPECT_TRUE(lines.front().startsWith("Enter a mass of at least 1"));
                                     EXPECT_EQ(lines.back(), unit);
                                     dialog.reject();
                                 }});
    child<QAction>(*bench.window, "setPointMassValue").trigger();
    EXPECT_EQ(answers.given(), 2u);
}

TEST(TrackUi, AnythingStartedBeforeAChangeElsewhereIsDroppedWithAMessage)
{
    const motrack::CalibrationDistance distance{
        .frame = 0, .imageDeltaX = 10, .imageDeltaY = 0, .knownLength = 5, .defaultOriginX = 0, .defaultOriginY = 0, .unit = "cm"};
    struct Case
    {
        const char* name;
        std::function<void(Bench&)> elsewhere;                                   ///< The change made meanwhile.
        std::function<void(Bench&, const std::function<void()>& meanwhile)> run; ///< The action, around that change.
    };
    const auto nameOfA = [](Bench& bench)
    {
        bench.elsewhere(
            SetField{.object = idOf(bench.document(), "A"), .field = "name", .before = std::string("A"), .after = std::string("other")});
    };
    const auto massOfA = [](Bench& bench)
    {
        const auto a = idOf(bench.document(), "A");
        bench.elsewhere(SetField{.object = a, .field = "mass", .before = osp::DecodeError::Missing, .after = 9.0});
    };
    const auto removeA = [](Bench& bench)
    {
        bench.elsewhere(model::Remove{.object = idOf(bench.document(), "A")});
    };
    const auto sampleOfV = [](Bench& bench)
    {
        const auto v = idOf(bench.document(), "v");
        bench.elsewhere(SetField{.object = v,
                                 .field = "framedata",
                                 .frame = 0,
                                 .before = required(model::fieldValue(*bench.document().object(v)->value, "framedata", 0)),
                                 .after = {}});
    };
    const auto calibrate = [&](Bench& bench)
    {
        ASSERT_TRUE(bench.edits().calibrateDistance(bench.document(), distance));
    };
    const auto clip = [](Bench& bench)
    {
        ASSERT_TRUE(bench.edits().setClipRange(bench.document(), 0, 1, 1));
    };
    const auto rename = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        choose(*bench.window, "A");
        const DialogAnswers answers({typeName("typed", meanwhile)});
        child<QAction>(*bench.window, "renamePointMass").trigger();
        EXPECT_EQ(answers.given(), 1u);
    };
    const auto mass = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        choose(*bench.window, "A");
        const DialogAnswers answers({typeMass("7", meanwhile)});
        child<QAction>(*bench.window, "setPointMassValue").trigger();
        EXPECT_EQ(answers.given(), 1u);
    };
    const auto vector = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        choose(*bench.window, "v (vector)");
        EXPECT_TRUE(click(*bench.window, 1, 2));
        meanwhile();
        EXPECT_TRUE(click(*bench.window, 3, 4));
    };
    const auto stick = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        child<QAction>(*bench.window, "calibrationStick").trigger();
        EXPECT_TRUE(click(*bench.window, 1, 2, false));
        const DialogAnswers answers({[&](QDialog& dialog)
                                     {
                                         meanwhile();
                                         dialog.accept();
                                     }});
        EXPECT_TRUE(click(*bench.window, 30, 2, false));
        EXPECT_EQ(answers.given(), 1u);
        EXPECT_FALSE(child<QAction>(*bench.window, "calibrationStick").isChecked());
    };
    const auto stickPoints = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        child<QAction>(*bench.window, "calibrationStick").trigger();
        EXPECT_TRUE(click(*bench.window, 1, 2, false));
        meanwhile();
        const DialogAnswers none(std::vector<DialogAnswers::Answer>{}); // A dialog here would be a failure.
        EXPECT_TRUE(click(*bench.window, 30, 2, false));
        EXPECT_FALSE(child<QAction>(*bench.window, "calibrationStick").isChecked());
    };
    const auto axes = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        child<QAction>(*bench.window, "setCoordinateAxes").trigger();
        EXPECT_TRUE(click(*bench.window, 1, 2, false));
        meanwhile();
        EXPECT_TRUE(click(*bench.window, 30, 2, false));
        EXPECT_FALSE(child<QAction>(*bench.window, "setCoordinateAxes").isChecked());
    };
    const auto settings = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        const DialogAnswers answers({[&](QDialog& dialog)
                                     {
                                         meanwhile();
                                         auto* stride = dialog.findChild<QSpinBox*>("clipStride");
                                         ASSERT_NE(stride, nullptr);
                                         stride->setValue(2);
                                         dialog.accept();
                                     }});
        child<QAction>(*bench.window, "clipSettings").trigger();
        EXPECT_EQ(answers.given(), 1u);
    };
    const auto menu = [](const char* item)
    {
        return [item](Bench& bench, const std::function<void()>& meanwhile)
        {
            auto& opened = rowMenu(*bench.window, "A");
            meanwhile();
            opened.findChild<QAction*>(item)->trigger();
            close(opened);
        };
    };
    const auto openMenu = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        meanwhile();
        rightClick(*bench.window, "A"); // The list still shows the row.
        EXPECT_EQ(bench.window->findChild<QMenu*>("trackRowMenu"), nullptr);
        EXPECT_EQ(listed(*bench.window), (QStringList{"B", "v (vector)"}));
    };
    const auto plotClick = [](Bench& bench, const std::function<void()>& meanwhile)
    {
        choose(*bench.window, "A");
        auto* plot = dynamic_cast<motrack::PositionPlot*>(bench.window->findChild<QWidget*>("positionPlot"));
        ASSERT_NE(plot, nullptr);
        const auto& slider = child<QSlider>(*bench.window, "stepSlider");
        plot->seekFrame(1); // What a click on a sample calls.
        EXPECT_EQ(slider.value(), 1);
        meanwhile();
        plot->seekFrame(0);
        EXPECT_EQ(slider.value(), 1);
    };
    const auto reassign = [](Bench& bench)
    {
        bench.edits().assign(bench.document(), bench.snapshot());
    };
    const auto exportCsv = [](const char* action)
    {
        return [action](Bench& bench, const std::function<void()>& meanwhile)
        {
            choose(*bench.window, "A");
            const QTemporaryDir output;
            const auto path = output.filePath("data.csv");
            const DialogAnswers answers({[&](QDialog& dialog)
                                         {
                                             meanwhile();
                                             auto* file = qobject_cast<QFileDialog*>(&dialog);
                                             ASSERT_NE(file, nullptr);
                                             file->selectFile(path);
                                             dialog.accept();
                                         }});
            auto& exporting = child<QAction>(*bench.window, action);
            EXPECT_TRUE(exporting.isEnabled());
            exporting.trigger();
            EXPECT_EQ(answers.given(), 1u);
            EXPECT_FALSE(QFile::exists(path));
        };
    };
    const std::vector<Case> cases{
        {.name = "row menu opened, removed", .elsewhere = removeA, .run = openMenu},
        {.name = "plot click, removed", .elsewhere = removeA, .run = plotClick},
        {.name = "plot export, removed", .elsewhere = removeA, .run = exportCsv("exportPlotData")},
        {.name = "measurement export, reassigned", .elsewhere = reassign, .run = exportCsv("exportMeasurements")},
        {.name = "rename, renamed", .elsewhere = nameOfA, .run = rename},
        {.name = "rename, removed", .elsewhere = removeA, .run = rename},
        {.name = "mass, changed", .elsewhere = massOfA, .run = mass},
        {.name = "mass, removed", .elsewhere = removeA, .run = mass},
        {.name = "vector tip, sample changed", .elsewhere = sampleOfV, .run = vector},
        {.name = "calibration dialog, calibrated", .elsewhere = calibrate, .run = stick},
        {.name = "calibration endpoints, calibrated", .elsewhere = calibrate, .run = stickPoints},
        {.name = "axes, calibrated", .elsewhere = calibrate, .run = axes},
        {.name = "clip settings, changed", .elsewhere = clip, .run = settings},
        {.name = "row menu rename, removed", .elsewhere = removeA, .run = menu("renameRowTrack")},
        {.name = "row menu delete, removed", .elsewhere = removeA, .run = menu("removeRowTrack")},
        {.name = "row menu mass, removed", .elsewhere = removeA, .run = menu("setRowMass")},
    };
    for (const auto& item : cases)
    {
        SCOPED_TRACE(item.name);
        const QTemporaryDir folder;
        Bench bench(
            writeExperiment(folder,
                            "elsewhere.trk",
                            {massTrack("A", {{0, {.x = 22, .y = 22}}, {1, {.x = 28, .y = 22}}}), massTrack("B"), vectorTrack("v")}));
        std::optional<TrackerDocument> changed;
        std::uint64_t revision = 0;
        item.run(bench,
                 [&]
                 {
                     item.elsewhere(bench);
                     changed = bench.document();
                     revision = bench.edits().revision();
                 });
        ASSERT_TRUE(changed) << "The change elsewhere was never made.";
        EXPECT_EQ(status(*bench.window), STALE);
        EXPECT_EQ(bench.document(), changed);
        EXPECT_EQ(bench.edits().revision(), revision);
    }
}

TEST(TrackUi, AnythingStartedBeforeAReplacementLeavesTheNewDocumentAlone)
{
    const QTemporaryDir folder;
    // The same identities, 1 to 3, with the same values, name other tracks in the second experiment.
    const auto first = writeExperiment(folder, "first.trk", {massTrack("A"), massTrack("B"), vectorTrack("v")}, "A");
    const auto second = writeExperiment(folder, "second.trk", {massTrack("one"), massTrack("two"), vectorTrack("three")}, "two");
    struct Case
    {
        const char* name;
        bool message; ///< Some tools end when another document opens, before anything can be dropped.
        std::function<void(motrack::MainWindow&, const std::function<void()>& replace)> run;
    };
    const std::vector<Case> cases{
        {.name = "rename",
         .message = true,
         .run =
             [](motrack::MainWindow& window, const std::function<void()>& replace)
         {
             const DialogAnswers answers({typeName("typed", replace)});
             child<QAction>(window, "renamePointMass").trigger();
             EXPECT_EQ(answers.given(), 1u);
         }},
        {.name = "mass",
         .message = true,
         .run =
             [](motrack::MainWindow& window, const std::function<void()>& replace)
         {
             const DialogAnswers answers({typeMass("7", replace)});
             child<QAction>(window, "setPointMassValue").trigger();
             EXPECT_EQ(answers.given(), 1u);
         }},
        {.name = "row menu delete",
         .message = true,
         .run =
             [](motrack::MainWindow& window, const std::function<void()>& replace)
         {
             auto& menu = rowMenu(window, "A");
             replace();
             menu.findChild<QAction*>("removeRowTrack")->trigger();
             close(menu);
         }},
        {.name = "calibration dialog",
         .message = true,
         .run =
             [](motrack::MainWindow& window, const std::function<void()>& replace)
         {
             child<QAction>(window, "calibrationStick").trigger();
             EXPECT_TRUE(click(window, 1, 2, false));
             const DialogAnswers answers({[&](QDialog& dialog)
                                          {
                                              replace();
                                              dialog.accept();
                                          }});
             EXPECT_TRUE(click(window, 30, 2, false));
             EXPECT_EQ(answers.given(), 1u);
         }},
        {.name = "clip settings",
         .message = true,
         .run =
             [](motrack::MainWindow& window, const std::function<void()>& replace)
         {
             const DialogAnswers answers({[&](QDialog& dialog)
                                          {
                                              replace();
                                              dialog.findChild<QSpinBox*>("clipStride")->setValue(2);
                                              dialog.accept();
                                          }});
             child<QAction>(window, "clipSettings").trigger();
             EXPECT_EQ(answers.given(), 1u);
         }},
        {.name = "vector tip",
         .message = false,
         .run =
             [](motrack::MainWindow& window, const std::function<void()>& replace)
         {
             choose(window, "v (vector)");
             EXPECT_TRUE(click(window, 1, 2));
             replace();
             choose(window, "three (vector)");
             EXPECT_TRUE(click(window, 3, 4)); // A tail of its own, and no arrow.
             choose(window, "two");
         }},
    };
    for (const auto& item : cases)
    {
        SCOPED_TRACE(item.name);
        motrack::MainWindow window;
        window.show();
        ASSERT_TRUE(window.loadProject(first));
        ASSERT_EQ(chosen(window), "A");
        bool replaced = false;
        item.run(window,
                 [&]
                 {
                     replaced = window.loadProject(second);
                     EXPECT_EQ(chosen(window), "two") << "The saved selection, not the old identity.";
                 });
        ASSERT_TRUE(replaced);
        if (item.message)
        {
            EXPECT_EQ(status(window), STALE);
        }
        EXPECT_EQ(listed(window), (QStringList{"one", "two", "three (vector)"}));
        EXPECT_EQ(chosen(window), "two");
        EXPECT_FALSE(window.isWindowModified());
        EXPECT_FALSE(child<QAction>(window, "undoEdit").isEnabled());
        // A mark after the replacement goes to the track that is selected now.
        EXPECT_TRUE(click(window, 8, 9));
        ASSERT_EQ(child<QTableWidget>(window, "marksTable").rowCount(), 1);
        EXPECT_EQ(child<QTableWidget>(window, "marksTable").item(0, 0)->text(), "two");
    }
}

TEST(TrackUi, ARowsMenuActsOnItsRowAndUndoSelectsWhatItRestores)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "rows.trk", {massTrack("A"), massTrack("B"), massTrack("C")}));
    auto& window = *bench.window;
    auto& list = child<QListView>(window, "trackList");
    auto& undo = child<QAction>(window, "undoEdit");
    auto& redo = child<QAction>(window, "redoEdit");
    choose(window, "C");
    QTest::mouseClick(list.viewport(), Qt::RightButton, {}, list.visualRect(list.model()->index(0, 0)).center());
    EXPECT_EQ(chosen(window), "C") << "A right click selects nothing.";
    auto& menu = rowMenu(window, "A");
    menu.findChild<QAction*>("removeRowTrack")->trigger();
    close(menu);
    EXPECT_EQ(listed(window), (QStringList{"B", "C"}));
    EXPECT_EQ(chosen(window), "C");
    undo.trigger();
    EXPECT_EQ(listed(window), (QStringList{"A", "B", "C"}));
    EXPECT_EQ(chosen(window), "A");
    redo.trigger();
    EXPECT_TRUE(chosen(window).isEmpty());
    EXPECT_EQ(status(window), "Redo removed A.");

    // Any other step keeps the selection and names the track it changed.
    undo.trigger();
    choose(window, "C");
    // No mass is saved for B or C, so a mass meant for B would also fit the selected track, C.
    const auto massOf = [&](std::string_view name)
    {
        return std::get<model::PointMassState>(*bench.document().object(idOf(bench.document(), name))->value).mass;
    };
    ASSERT_EQ(massOf("B"), massOf("C"));
    const auto unsaved = massOf("C");
    {
        const DialogAnswers answers({typeMass("7")});
        rowMenu(window, "B").findChild<QAction*>("setRowMass")->trigger();
        EXPECT_EQ(answers.given(), 1u);
    }
    EXPECT_EQ(massOf("B"), 7.0);
    EXPECT_EQ(massOf("C"), unsaved);
    EXPECT_EQ(chosen(window), "C");
    undo.trigger();
    EXPECT_EQ(massOf("B"), unsaved);
    EXPECT_EQ(chosen(window), "C");
    const QPointer<QMenu> rename = &rowMenu(window, "B");
    {
        // Showing the dialog closes the menu, so the menu and its key are gone before the dialog is answered.
        const DialogAnswers answers({typeName("Ball",
                                              [&]
                                              {
                                                  QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
                                                  EXPECT_TRUE(rename.isNull());
                                              })});
        rename->findChild<QAction*>("renameRowTrack")->trigger();
        EXPECT_EQ(answers.given(), 1u);
    }
    EXPECT_EQ(chosen(window), "C");
    undo.trigger();
    EXPECT_EQ(status(window), "Undo changed B.");
    EXPECT_EQ(chosen(window), "C");
    redo.trigger();
    EXPECT_EQ(status(window), "Redo changed Ball.");
    EXPECT_EQ(chosen(window), "C");
    child<QAction>(window, "newVector").trigger();
    EXPECT_EQ(chosen(window), "Vector 1 (vector)");
    choose(window, "C");
    undo.trigger();
    EXPECT_EQ(status(window), "Undo removed Vector 1 (vector).");
    EXPECT_EQ(chosen(window), "C");
    redo.trigger();
    EXPECT_EQ(chosen(window), "Vector 1 (vector)");

    // A step that no longer fits the document is refused, says so and changes nothing.
    const auto ball = idOf(bench.document(), "Ball");
    choose(window, "C");
    bench.elsewhere(SetField{.object = ball, .field = "mass", .before = osp::DecodeError::Missing, .after = 2.0});
    auto parts = bench.document().parts();
    for (auto& object : parts.objects)
    {
        if (object.id == ball)
        {
            auto state = std::get<model::PointMassState>(*object.value);
            state.mass = 3.0;
            object.value = std::make_shared<const model::TypedValue>(state);
        }
    }
    auto changed = TrackerDocument::assemble(std::move(parts));
    ASSERT_TRUE(changed);
    bench.edits().update(bench.document(), *std::move(changed));
    const auto before = bench.snapshot();
    undo.trigger();
    EXPECT_EQ(status(window), STALE);
    EXPECT_EQ(bench.document(), before);
    EXPECT_EQ(chosen(window), "C");
}

/// Holds every thread of a pool, so that what is started meanwhile waits until it is released.
class HeldPool
{
  public:
    explicit HeldPool(QThreadPool& pool) : m_Pool(&pool), m_Threads(pool.maxThreadCount())
    {
        for (int thread = 0; thread < m_Threads; ++thread)
        {
            pool.start(
                [this]
                {
                    m_Entered.release();
                    static_cast<void>(m_Release.tryAcquire(1, 10'000));
                });
        }
        m_Held = m_Entered.tryAcquire(m_Threads, 5'000);
    }

    ~HeldPool()
    {
        release();
        static_cast<void>(m_Pool->waitForDone(5'000));
    }

    HeldPool(const HeldPool&) = delete;
    HeldPool& operator=(const HeldPool&) = delete;
    HeldPool(HeldPool&&) = delete;
    HeldPool& operator=(HeldPool&&) = delete;

    [[nodiscard]] bool held() const
    {
        return m_Held;
    }

    void release()
    {
        m_Release.release(std::exchange(m_Threads, 0));
    }

  private:
    QThreadPool* m_Pool;
    int m_Threads;
    QSemaphore m_Entered;
    QSemaphore m_Release;
    bool m_Held = false;
};

TEST(TrackUi, AnAutoTrackerRunMarksItsOwnTrackOrNothing)
{
    enum class Meanwhile : std::uint8_t
    {
        Nothing,
        AnEarlierRowRemoved,
        ItsTrackRemovedByUndo,
        TheFrameMarked,
        AnotherTrackSelected,
    };
    for (const auto meanwhile : {Meanwhile::Nothing,
                                 Meanwhile::AnEarlierRowRemoved,
                                 Meanwhile::ItsTrackRemovedByUndo,
                                 Meanwhile::TheFrameMarked,
                                 Meanwhile::AnotherTrackSelected})
    {
        SCOPED_TRACE(static_cast<int>(meanwhile));
        const QTemporaryDir folder;
        const Bench bench(
            writeExperiment(folder, "run.trk", {massTrack("A"), massTrack("Ball", {{0, {.x = 22, .y = 22}}}), massTrack("C")}, "Ball"));
        auto& window = *bench.window;
        auto& action = child<QAction>(window, "autoTracker");
        auto& slider = child<QSlider>(window, "stepSlider");
        const auto a = idOf(bench.document(), "A");
        const auto c = idOf(bench.document(), "C");
        auto tracked = idOf(bench.document(), "Ball");
        if (meanwhile == Meanwhile::ItsTrackRemovedByUndo)
        {
            child<QAction>(window, "newPointMass").trigger();
            tracked = required(idOf(bench.document(), "Point Mass 4").isValid() ? std::optional(idOf(bench.document(), "Point Mass 4"))
                                                                                : std::nullopt);
            ASSERT_TRUE(click(window, 22, 22));
            slider.setValue(0);
        }
        ASSERT_TRUE(action.isEnabled());
        HeldPool held(bench.workspace->services()->analysisPool());
        ASSERT_TRUE(held.held());
        const std::weak_ptr<const motrack::LegacyProject> cached = bench.workspace->session().legacyView(bench.id);
        action.trigger();
        slider.setValue(1); // The match of this frame waits for the held pool.
        ASSERT_TRUE(action.isChecked());
        switch (meanwhile)
        {
        case Meanwhile::Nothing:
            break;
        case Meanwhile::AnEarlierRowRemoved:
            bench.elsewhere(model::Remove{.object = a}); // Every later track moves up a row.
            break;
        case Meanwhile::ItsTrackRemovedByUndo:
            ASSERT_TRUE(bench.edits().undo(bench.document()));
            ASSERT_TRUE(bench.edits().undo(bench.document()));
            ASSERT_EQ(bench.document().object(tracked), nullptr);
            break;
        case Meanwhile::TheFrameMarked:
            bench.elsewhere(model::setMark(bench.document(), tracked, 1, model::Mark{.x = 5, .y = 6}).value());
            break;
        case Meanwhile::AnotherTrackSelected:
            choose(window, "C");
            EXPECT_FALSE(action.isChecked());
            break;
        }
        const auto before = bench.snapshot();
        const auto revision = bench.edits().revision();
        held.release();
        ASSERT_TRUE(bench.workspace->services()->analysisPool().waitForDone(5'000));
        ASSERT_TRUE(QTest::qWaitFor([&] { return !action.isChecked(); }));
        QCoreApplication::processEvents();

        if (meanwhile == Meanwhile::Nothing || meanwhile == Meanwhile::AnEarlierRowRemoved)
        {
            EXPECT_EQ(markOf(bench.document(), tracked, 1), (model::Mark{.x = 28, .y = 22}));
            EXPECT_EQ(markOf(bench.document(), tracked, 2), (model::Mark{.x = 34, .y = 22}));
            EXPECT_EQ(status(window), "AutoTracker reached the end of the clip.");
            EXPECT_EQ(chosen(window), "Ball");
        }
        else
        {
            EXPECT_EQ(bench.document(), before);
            EXPECT_EQ(bench.edits().revision(), revision);
        }
        if (meanwhile == Meanwhile::Nothing)
        {
            EXPECT_FALSE(cached.expired()) << "A run of marks must not rebuild the legacy view.";
        }
        else if (meanwhile == Meanwhile::ItsTrackRemovedByUndo)
        {
            EXPECT_EQ(status(window), "AutoTracker stopped because its track is no longer in this experiment.");
            EXPECT_TRUE(chosen(window).isEmpty());
        }
        else if (meanwhile == Meanwhile::TheFrameMarked)
        {
            EXPECT_EQ(status(window), "AutoTracker stopped at an existing mark.");
            EXPECT_EQ(markOf(bench.document(), tracked, 1), (model::Mark{.x = 5, .y = 6}));
        }
        for (const auto other : {a, c})
        {
            for (int frame = 0; frame < 3; ++frame)
            {
                EXPECT_EQ(markOf(bench.document(), other, frame), std::nullopt) << other.value << " at " << frame;
            }
        }
    }
}

TEST(TrackUi, AnAutoTrackerRunWhoseTrackIsGoneStopsAtTheNextFrame)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "gone.trk", {massTrack("A"), massTrack("Ball", {{0, {.x = 22, .y = 22}}})}, "Ball"));
    auto& window = *bench.window;
    auto& action = child<QAction>(window, "autoTracker");
    ASSERT_TRUE(action.isEnabled());
    action.trigger();
    ASSERT_TRUE(action.isChecked());
    bench.elsewhere(model::Remove{.object = idOf(bench.document(), "Ball")});
    const auto before = bench.snapshot();
    child<QSlider>(window, "stepSlider").setValue(1);
    EXPECT_FALSE(action.isChecked());
    EXPECT_EQ(status(window), "AutoTracker stopped because its track is no longer in this experiment.");
    EXPECT_EQ(bench.document(), before);
}

TEST(TrackUi, AMatchOfAReplacedDocumentMarksNothingInTheNewOne)
{
    const QTemporaryDir folder;
    const std::map<int, model::Mark> start{{0, {.x = 22, .y = 22}}};
    const auto first = writeExperiment(folder, "first.trk", {massTrack("A", start)});
    const auto second = writeExperiment(folder, "second.trk", {massTrack("other", start)});
    motrack::MainWindow window;
    window.show();
    ASSERT_TRUE(window.loadProject(first));
    auto& action = child<QAction>(window, "autoTracker");
    auto& marks = child<QTableWidget>(window, "marksTable");
    auto& pool = window.executionServices().analysisPool();
    HeldPool held(pool);
    ASSERT_TRUE(held.held());
    action.trigger();
    child<QSlider>(window, "stepSlider").setValue(1);
    ASSERT_TRUE(action.isChecked());
    ASSERT_TRUE(window.loadProject(second));
    EXPECT_FALSE(action.isChecked());
    held.release();
    ASSERT_TRUE(pool.waitForDone(5'000));
    QCoreApplication::processEvents();
    ASSERT_EQ(marks.rowCount(), 1);
    EXPECT_EQ(marks.item(0, 0)->text(), "other");
    EXPECT_FALSE(window.isWindowModified());
}

TEST(TrackUi, EveryTabHasItsOwnSelectionAndAReopenedEditorStartsAgain)
{
    const QTemporaryDir folder;
    const auto path = writeExperiment(folder, "tabs.trk", {massTrack("A"), massTrack("B"), track("CoordAxes", "axes")}, "B");
    Bench first(path);
    const Bench second(path, first.workspace);
    ASSERT_NE(first.id, second.id);
    EXPECT_EQ(chosen(*first.window), "B");
    EXPECT_EQ(chosen(*second.window), "B");
    choose(*first.window, "A");
    EXPECT_EQ(chosen(*second.window), "B");

    // Both experiments number their tracks alike. Each editor edits its own.
    child<QAction>(*first.window, "removePointMass").trigger();
    EXPECT_EQ(listed(*first.window), (QStringList{"B", "axes"}));
    EXPECT_EQ(listed(*second.window), (QStringList{"A", "B", "axes"}));
    EXPECT_EQ(chosen(*second.window), "B");
    EXPECT_TRUE(click(*second.window, 3, 4));
    EXPECT_EQ(markOf(second.document(), idOf(second.document(), "B"), 0), (model::Mark{.x = 3, .y = 4}));
    EXPECT_EQ(markOf(first.document(), idOf(first.document(), "B"), 0), std::nullopt);

    // Selecting is not an edit and is not kept: a reopened editor applies the Open rule again.
    const auto revision = second.edits().revision();
    choose(*second.window, "axes");
    EXPECT_EQ(second.edits().revision(), revision);
    EXPECT_TRUE(chosen(*first.window).isEmpty());
    first.open();
    EXPECT_EQ(chosen(*first.window), "B");
    EXPECT_EQ(chosen(*second.window), "axes");
}

TEST(TrackUi, TheListDockHidesNeverFloatsAndOffersTheNewActions)
{
    const QTemporaryDir folder;
    const Bench bench(writeExperiment(folder, "dock.trk", {massTrack("A")}));
    const auto& window = *bench.window;
    auto& dock = child<QDockWidget>(window, "trackDock");
    auto& list = child<QListView>(window, "trackList");
    auto& toggle = child<QAction>(window, "showTracks");
    EXPECT_EQ(dock.windowTitle(), "Tracks");
    EXPECT_EQ(toggle.text(), "Tracks");
    EXPECT_EQ(list.accessibleName(), "Tracks");
    EXPECT_EQ(list.editTriggers(), QAbstractItemView::NoEditTriggers);
    EXPECT_EQ(dock.features(), QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable);
    EXPECT_TRUE(dock.isVisible());
    toggle.trigger();
    EXPECT_FALSE(dock.isVisible());
    toggle.trigger();
    EXPECT_TRUE(dock.isVisible());
    EXPECT_EQ(child<QToolButton>(window, "newTrack").menu()->actions(),
              (QList<QAction*>{&child<QAction>(window, "newPointMass"), &child<QAction>(window, "newVector")}));
}

} // namespace
