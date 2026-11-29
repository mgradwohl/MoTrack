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
#include "track_list_model.hpp"
#include "track_selection.hpp"

#include <QAbstractItemModelTester>
#include <QApplication>
#include <QComboBox>
#include <QIcon>
#include <QImage>
#include <QItemSelectionModel>
#include <QListView>
#include <QLoggingCategory>
#include <QSignalSpy>
#include <QStringList>
#include <QTest>
#include <gtest/gtest.h>

#include <cstdint>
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

TrackerDocument import(std::vector<osp::PropertyValue> tracks, std::optional<std::string_view> selected = std::nullopt)
{
    osp::ObjectValue panel{.className = cls("TrackerPanel")};
    if (selected)
    {
        panel.properties.push_back(osp::stringProperty("selectedtrack", *selected));
    }
    panel.properties.push_back(osp::collectionProperty("tracks", "java.util.ArrayList", std::move(tracks)));
    auto xml = osp::write(panel);
    if (!xml)
    {
        throw std::runtime_error(xml.error().message);
    }
    auto source = osp::parse(*std::move(xml));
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
    EXPECT_EQ(role(0, Qt::ToolTipRole).toString(), "Tracker class: PointMass");
    EXPECT_EQ(role(2, Qt::ToolTipRole).toString(), "Tracker class: CenterOfMass\n" + TrackListModel::readOnlyReason());
    EXPECT_EQ(TrackListModel::readOnlyReason(), "MoTrack does not edit this kind of track yet.");
    for (int row = 0; row < rows.rowCount(); ++row)
    {
        SCOPED_TRACE(row);
        const auto& listed = rows.rows()[static_cast<std::size_t>(row)];
        EXPECT_EQ(role(row, Qt::AccessibleDescriptionRole), role(row, Qt::ToolTipRole));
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
    const auto before = rows.index(center).data(Qt::ToolTipRole).toString();
    Signals changes(rows);

    owner.apply(model::Remove{.object = idOf(owner.document, "A")});
    owner.refresh(rows);
    // The deleted track's row goes, and the row that refers to it changes.
    EXPECT_EQ(changes.take(), (Counts{0, 0, 1, 0, 1}));
    EXPECT_EQ(rows.index(center - 1).data(Qt::ToolTipRole).toString(),
              before + "\nIt refers to a deleted track. Tracker files cannot be saved until that track is restored.");
    ASSERT_TRUE(owner.history.undo(owner.document));
    owner.refresh(rows);
    EXPECT_EQ(rows.index(center).data(Qt::ToolTipRole).toString(), before);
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
            return std::uniform_int_distribution<std::size_t>(0, count - 1)(random);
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

} // namespace
