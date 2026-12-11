#include "inspector/inspector_panel.hpp"

#include "display_locale.hpp"
#include "model/dependencies/dependency_graph.hpp"
#include "number_input.hpp"

#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace motrack
{
namespace
{
/// The mass that Tracker loads from a saved finite one, when it differs (`model::loadedMass`): its absolute value, at
/// least 1E-30.
std::optional<double> loadedNumber(const model::TypedValue& value, std::string_view field, const model::FieldValue& saved)
{
    const auto* mass = std::get_if<model::PointMassState>(&value);
    const auto* number = std::get_if<double>(&saved);
    if (mass == nullptr || field != "mass" || number == nullptr || !std::isfinite(*number))
    {
        return std::nullopt;
    }
    const auto loaded = model::loadedMass(*mass);
    return loaded != *number ? std::optional(loaded) : std::nullopt;
}

/// A focusable field that shows a value nobody can edit here, and says so.
QLineEdit* readOnlyField(const QString& text, const QString& name, const QString& reason)
{
    auto* field = new QLineEdit(text);
    field->setReadOnly(true);
    field->setCursorPosition(0);
    field->setAccessibleName(name);
    field->setAccessibleDescription(reason);
    field->setToolTip(reason);
    return field;
}

/// Each image position or displacement component of an element in world units at `frame`, or none where the calibration
/// gives none. Components come in x, y pairs at even offsets; a displacement pair is measured from the position pair
/// before it, as a vector's components from its tail: the world difference between the tail and the tip.
std::vector<std::optional<double>> worldValues(const model::CalibrationView& calibration,
                                               std::int32_t frame,
                                               const std::vector<model::CoordinateSpace>& spaces,
                                               const std::vector<double>& values)
{
    std::vector<std::optional<double>> world(values.size());
    std::optional<model::WorldPoint> position;
    double x = 0.0;
    double y = 0.0;
    for (std::size_t c = 0; c + 1 < values.size() && c + 1 < spaces.size(); c += 2)
    {
        if (spaces[c] == model::CoordinateSpace::ImagePosition)
        {
            x = values[c];
            y = values[c + 1];
            position = calibration.world(frame, x, y);
            if (position)
            {
                world[c] = position->x;
                world[c + 1] = position->y;
            }
        }
        else if (spaces[c] == model::CoordinateSpace::ImageDisplacement && position)
        {
            if (const auto tip = calibration.world(frame, x + values[c], y + values[c + 1]))
            {
                world[c] = tip->x - position->x;
                world[c + 1] = tip->y - position->y;
            }
        }
    }
    return world;
}

/// An element's components in the order of `ComponentSemantics`, which is the order Tracker saves them.
std::vector<double> componentValues(const model::CommandValue& element)
{
    if (const auto* mark = std::get_if<model::FrameElement<model::Mark>>(&element))
    {
        return {mark->value.x, mark->value.y};
    }
    if (const auto* sample = std::get_if<model::FrameElement<model::VectorSample>>(&element))
    {
        return {sample->value.xTail, sample->value.yTail, sample->value.xComponent, sample->value.yComponent};
    }
    return {};
}

/// The reference-only descriptor of an untyped owner class that a dependency's kind and slot fall in.
const model::ReferenceDescriptor* referenceOf(std::string_view ownerClass, const model::Dependency& dependency)
{
    for (const auto& field : model::referenceDescriptors())
    {
        if (field.kind == dependency.kind && dependency.slot >= field.slotBase && dependency.slot - field.slotBase < field.maxSlots &&
            std::ranges::contains(field.ownerClasses, ownerClass))
        {
            return &field;
        }
    }
    return nullptr;
}

/// Takes an item's widgets out of the panel and deletes them later: the editor whose commit rebuilt the panel is still
/// running then.
void discard(QLayoutItem* item)
{
    if (item == nullptr)
    {
        return;
    }
    if (auto* widget = item->widget())
    {
        widget->hide();
        widget->setParent(nullptr);
        widget->deleteLater();
    }
    else if (auto* layout = item->layout())
    {
        while (auto* child = layout->takeAt(0))
        {
            discard(child);
        }
    }
    delete item;
}

void clearForm(QFormLayout& form)
{
    while (form.rowCount() > 0)
    {
        const auto row = form.takeRow(0);
        discard(row.labelItem);
        discard(row.fieldItem);
    }
}

} // namespace

InspectorPanel::InspectorPanel(Commit commit, RefusalText refusal, QWidget* parent)
    : QWidget(parent), m_Commit(std::move(commit)), m_Refusal(std::move(refusal)), m_Title(new QLabel), m_Empty(new QLabel),
      m_Track(new QGroupBox(tr("Track"))), m_TrackForm(new QFormLayout(m_Track)), m_Frame(new QGroupBox),
      m_FrameForm(new QFormLayout(m_Frame)), m_Details(new QGroupBox), m_DetailsToggle(new QToolButton), m_DetailsBody(new QWidget),
      m_DetailsForm(new QFormLayout(m_DetailsBody))
{
    setObjectName("inspector");
    m_Title->setObjectName("inspectorTitle");
    m_Title->setTextFormat(Qt::PlainText); // Track names from files are shown exactly as written.
    m_Title->setWordWrap(true);
    auto font = m_Title->font();
    font.setBold(true);
    m_Title->setFont(font);
    m_Empty->setObjectName("inspectorEmpty");
    m_Empty->setText(tr("Select a track to see its properties."));
    m_Empty->setWordWrap(true);
    m_Track->setObjectName("inspectorTrack");
    m_Frame->setObjectName("inspectorFrame");
    m_Details->setObjectName("inspectorDetails");
    m_DetailsToggle->setObjectName("inspectorDetailsToggle");
    m_DetailsToggle->setText(tr("Details"));
    m_DetailsToggle->setCheckable(true);
    m_DetailsToggle->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    m_DetailsToggle->setArrowType(Qt::RightArrow);
    m_DetailsToggle->setAutoRaise(true);
    m_DetailsBody->setVisible(false);
    connect(m_DetailsToggle,
            &QToolButton::toggled,
            this,
            [this](bool open)
            {
                m_DetailsToggle->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
                m_DetailsBody->setVisible(open);
            });
    auto* details = new QVBoxLayout(m_Details);
    details->addWidget(m_DetailsToggle);
    details->addWidget(m_DetailsBody);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(m_Title);
    layout->addWidget(m_Empty);
    layout->addWidget(m_Track);
    layout->addWidget(m_Frame);
    layout->addWidget(m_Details);
    layout->addStretch(1);
    rebuild(nullptr, nullptr);
}

void InspectorPanel::showTrack(const model::TrackerDocument* document,
                               const std::optional<TrackKey>& key,
                               const model::ObjectSlot* track,
                               const QString& title,
                               const UnitLabels& units)
{
    if (track == nullptr || document == nullptr)
    {
        m_Calibration.reset();
        if (m_Key)
        {
            m_Key.reset();
            rebuild(nullptr, nullptr);
        }
        return;
    }
    m_Title->setText(title);
    m_Calibration = model::calibrationView(*document);
    // A preserved track's view has no editors, and its references can change with any edit: it is built again.
    if (key != m_Key || track->family() != m_Family || units != m_Units || !presentsFamily(m_Family))
    {
        m_Key = key;
        m_Family = track->family();
        m_Units = units;
        rebuild(document, track);
    }
    refresh(*track);
}

void InspectorPanel::showFrame(std::optional<std::int32_t> frame)
{
    if (frame == m_DisplayedFrame)
    {
        return;
    }
    m_DisplayedFrame = frame;
    refreshFrame();
}

bool InspectorPanel::focusField(std::string_view field)
{
    auto* found = editor(field);
    if (found == nullptr)
    {
        return false;
    }
    found->input()->setFocus(Qt::ShortcutFocusReason);
    found->input()->selectAll();
    return true;
}

FieldEditor* InspectorPanel::editor(std::string_view field) const
{
    const auto found = std::ranges::find(m_Editors, field, &FieldEditor::field);
    return found != m_Editors.end() ? *found : nullptr;
}

void InspectorPanel::clearSections()
{
    // A focused editor reports that it finished editing when it goes away: text it held is dropped, never committed.
    for (auto* editor : m_Editors)
    {
        editor->blockSignals(true);
        editor->input()->blockSignals(true);
    }
    m_Editors.clear();
    m_Before.clear();
    m_Latest.clear();
    m_FrameFields.clear();
    m_Value.reset();
    clearForm(*m_TrackForm);
    clearForm(*m_FrameForm);
    clearForm(*m_DetailsForm);
}

void InspectorPanel::rebuild(const model::TrackerDocument* document, const model::ObjectSlot* track)
{
    clearSections();
    if (track == nullptr || !m_Key)
    {
        m_Family = model::Family::Unknown;
        m_Title->clear();
    }
    else if (presentsFamily(m_Family))
    {
        const TrackKey key = *m_Key;
        for (const auto& field : model::fieldDescriptors(m_Family))
        {
            const auto* entry = findPresentation(m_Family, field.id);
            const auto* semantics = model::fieldSemantics(m_Family, field.id);
            if (entry == nullptr || semantics == nullptr || entry->section == InspectorSection::Hidden)
            {
                continue;
            }
            if (entry->section == InspectorSection::Frame)
            {
                addFrameField(field, *semantics, *entry);
                continue;
            }
            // Every presented field of a Track section is one a command edits with an editor of a kind built so far; the
            // inspector test requires it, and fields of other kinds come with the editors that they need.
            auto* editor = new FieldEditor(m_Family, field, *semantics, *entry, unitText(semantics->quantity, m_Units), m_Refusal);
            auto* label = new QLabel(fieldLabel(*entry));
            label->setBuddy(editor->input());
            m_TrackForm->addRow(label, editor);
            const auto index = m_Editors.size();
            m_Editors.push_back(editor);
            m_Before.emplace_back();
            m_Latest.emplace_back();
            connect(editor, &FieldEditor::problemChanged, this, &InspectorPanel::problemChanged);
            connect(editor, &FieldEditor::holdStarted, this, [this, index] { m_Before.at(index) = m_Latest.at(index); });
            connect(editor,
                    &FieldEditor::commitRequested,
                    this,
                    [this, index, editor = QPointer(editor), key](const model::CommandValue& after)
                    {
                        // The track that the editor showed, even when another one is selected meanwhile.
                        const auto problem = m_Commit(
                            key,
                            model::SetField{
                                .object = key.track, .field = std::string(editor->field()), .before = m_Before.at(index), .after = after});
                        if (!problem.isEmpty() && editor)
                        {
                            editor->refuse(problem);
                        }
                    });
        }
    }
    else if (document != nullptr)
    {
        addPreserved(*document, *track, *m_Key);
    }
    m_Empty->setVisible(track == nullptr);
    m_Track->setVisible(m_TrackForm->rowCount() > 0);
    m_Frame->setVisible(!m_FrameFields.empty());
    m_Details->setVisible(m_DetailsForm->rowCount() > 0);
}

void InspectorPanel::addFrameField(const model::FieldDescriptor& field,
                                   const model::FieldSemantics& semantics,
                                   const FieldPresentation& entry)
{
    FrameField shown{.field = field.id};
    const auto name = fieldLabel(entry);
    const auto reason = tr("Marks and vectors are read-only here. Edit them on the video.");
    auto* heading = new QLabel(name);
    heading->setToolTip(fieldToolTip(entry));
    shown.none = new QLabel(tr("None at this frame"));
    shown.none->setObjectName(
        QStringLiteral("inspector.%1.%2.none").arg(QString::fromUtf8(model::familyName(m_Family)), QString::fromUtf8(field.id)));
    m_FrameForm->addRow(heading, shown.none);
    for (const auto& component : semantics.components)
    {
        const auto* labelled = findComponentPresentation(m_Family, field.id, component.id);
        const auto label = labelled != nullptr ? componentLabel(*labelled) : QString::fromUtf8(component.id);
        const auto unit = unitText(component.quantity, m_Units);
        auto* value = readOnlyField({}, QStringLiteral("%1 %2 (%3)").arg(plainLabel(name), label, unit), reason);
        value->setObjectName(
            QStringLiteral("inspector.%1.%2.%3")
                .arg(QString::fromUtf8(model::familyName(m_Family)), QString::fromUtf8(field.id), QString::fromUtf8(component.id)));
        value->setLayoutDirection(Qt::LeftToRight);
        m_FrameForm->addRow(QStringLiteral("%1 (%2)").arg(label, unit), value);
        shown.components.push_back(value);
        shown.spaces.push_back(component.space);
    }
    // The same positions and displacements in the coordinate system, shown while the document has one (y upwards).
    constexpr model::Quantity LENGTH{.kind = model::QuantityKind::Physical, .powers = {.length = 1}};
    const auto worldUnit = unitText(LENGTH, m_Units);
    for (const auto& component : semantics.components)
    {
        if (component.space == model::CoordinateSpace::None)
        {
            shown.world.push_back(nullptr);
            continue;
        }
        const auto* labelled = findComponentPresentation(m_Family, field.id, component.id);
        const auto label = labelled != nullptr ? componentLabel(*labelled) : QString::fromUtf8(component.id);
        const auto row = worldUnit.isEmpty() ? label : QStringLiteral("%1 (%2)").arg(label, worldUnit);
        auto* value = readOnlyField({}, QStringLiteral("%1 %2").arg(plainLabel(name), row), reason);
        value->setObjectName(
            QStringLiteral("inspector.%1.%2.%3.world")
                .arg(QString::fromUtf8(model::familyName(m_Family)), QString::fromUtf8(field.id), QString::fromUtf8(component.id)));
        value->setLayoutDirection(Qt::LeftToRight);
        m_FrameForm->addRow(row, value);
        shown.world.push_back(value);
    }
    m_FrameFields.push_back(std::move(shown));
}

void InspectorPanel::addPreserved(const model::TrackerDocument& document, const model::ObjectSlot& track, const TrackKey& shown)
{
    // A track withheld because part of its data was lost says so, as the list does.
    const bool withheld = isWithheld(track);
    const auto reason = TrackListModel::readOnlyReason(withheld);
    auto* note = new QLabel(withheld ? reason : tr("Preserved from the Tracker file; MoTrack does not edit it yet."));
    note->setObjectName("inspectorPreserved");
    note->setWordWrap(true);
    m_TrackForm->addRow(note);
    // Text from the file, shown exactly as written.
    const auto shortName = shortClassName(track.className);
    auto* type = readOnlyField(QString::fromUtf8(shortName.data(), static_cast<qsizetype>(shortName.size())), tr("Class"), reason);
    type->setObjectName("inspectorClass");
    m_TrackForm->addRow(tr("Class"), type);
    auto* name = readOnlyField(QString::fromStdString(model::graphLabel(track).value_or(std::string())), tr("Name"), reason);
    name->setObjectName("inspectorName");
    m_TrackForm->addRow(tr("Name"), name);

    const auto& graph = document.graph();
    for (std::size_t facet = 0; facet < model::FACET_COUNT; ++facet)
    {
        for (const auto& dependency : graph.dependencies({.object = track.id, .facet = static_cast<model::Facet>(facet)}))
        {
            const auto* field = referenceOf(track.className, dependency);
            const auto heading = field != nullptr
                                     ? QStringLiteral("%1 %2").arg(QString::fromUtf8(field->property),
                                                                   dataDisplayLocale().toString(dependency.slot - field->slotBase + 1))
                                     : tr("Reference");
            const auto* target = dependency.target ? document.object(*dependency.target) : nullptr;
            const auto targetName = QString::fromStdString(target != nullptr ? model::graphLabel(*target).value_or(dependency.savedName)
                                                                             : dependency.savedName);
            if (dependency.target && graph.contains(*dependency.target))
            {
                // A name is no mnemonic: "A&B" shows as typed.
                auto* button = new QPushButton(QString(targetName).replace('&', QStringLiteral("&&")));
                button->setAccessibleName(targetName);
                button->setObjectName(QStringLiteral("inspectorReference.%1").arg(dependency.target->value));
                button->setToolTip(tr("Select this track."));
                connect(button,
                        &QPushButton::clicked,
                        this,
                        [this, key = TrackKey{.document = shown.document, .track = *dependency.target}] { Q_EMIT selectRequested(key); });
                m_TrackForm->addRow(heading, button);
                continue;
            }
            // A target that the file never resolved is written back as it was; only a deleted one keeps a Tracker file from
            // being saved.
            const auto text = dependency.target ? tr("%1 (deleted)").arg(targetName) : tr("%1 (not found)").arg(targetName);
            auto* missing = readOnlyField(
                text, heading, dependency.target ? tr("Tracker files cannot be saved until the deleted track is restored.") : QString());
            m_TrackForm->addRow(heading, missing);
        }
    }
}

void InspectorPanel::commitHeld()
{
    // A commit refreshes the panel, which may replace its editors.
    const std::vector<QPointer<FieldEditor>> editors(m_Editors.begin(), m_Editors.end());
    for (const auto& editor : editors)
    {
        if (editor)
        {
            editor->commitHeld();
        }
    }
}

void InspectorPanel::refresh(const model::ObjectSlot& track)
{
    m_Value = track.value;
    for (std::size_t i = 0; i < m_Editors.size(); ++i)
    {
        const auto field = m_Editors[i]->field();
        m_Latest[i] = model::fieldValue(*m_Value, field).value_or(model::CommandValue{});
        if (!m_Editors[i]->holdsInput())
        {
            m_Before[i] = m_Latest[i];
        }
        const auto saved = model::scalarValue(*m_Value, *model::findField(m_Family, field));
        m_Editors[i]->showValue(saved, loadedNumber(*m_Value, field, saved));
    }
    refreshFrame();
}

void InspectorPanel::refreshFrame()
{
    m_Frame->setTitle(m_DisplayedFrame ? tr("Frame %1").arg(dataDisplayLocale().toString(*m_DisplayedFrame)) : tr("No frame shown"));
    for (auto& shown : m_FrameFields)
    {
        const auto element = m_Value && m_DisplayedFrame
                                 ? model::fieldValue(*m_Value, shown.field, m_DisplayedFrame).value_or(model::CommandValue{})
                                 : model::CommandValue{};
        const auto values = componentValues(element);
        shown.none->setText(values.empty() ? tr("None at this frame") : QString());
        for (std::size_t c = 0; c < shown.components.size(); ++c)
        {
            shown.components[c]->setText(c < values.size() ? editableNumber(values[c]) : QString());
            shown.components[c]->setCursorPosition(0);
        }
        const auto world = m_Calibration && m_DisplayedFrame ? worldValues(*m_Calibration, *m_DisplayedFrame, shown.spaces, values)
                                                             : std::vector<std::optional<double>>{};
        for (std::size_t c = 0; c < shown.world.size(); ++c)
        {
            auto* value = shown.world[c];
            if (value == nullptr)
            {
                continue;
            }
            m_FrameForm->setRowVisible(value, m_Calibration.has_value());
            const auto shownValue = c < world.size() ? world[c] : std::nullopt;
            value->setText(shownValue ? editableNumber(*shownValue) : QString());
            value->setCursorPosition(0);
        }
    }
}

} // namespace motrack
