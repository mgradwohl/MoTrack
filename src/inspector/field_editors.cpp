#include "inspector/field_editors.hpp"

#include "display_locale.hpp"
#include "number_input.hpp"

#include <QApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QStyle>
#include <QVBoxLayout>

#include <array>
#include <cmath>
#include <utility>

namespace motrack
{
namespace
{

/// A unit raised to a power, as the plot writes "s²".
QString raised(const QString& unit, int power)
{
    static constexpr std::array<const char16_t*, 4> SUPERSCRIPTS{u"", u"", u"²", u"³"};
    if (power == 1)
    {
        return unit;
    }
    return power >= 0 && std::cmp_less(power, SUPERSCRIPTS.size())
               ? unit + QString::fromUtf16(SUPERSCRIPTS.at(static_cast<std::size_t>(power)))
               : unit + '^' + QString::number(power);
}

/// The value a number field's text stands for, read in the regional format first, without the field's own unit.
std::expected<double, QString> readNumber(QString text, const QString& unit)
{
    text = text.trimmed();
    // Tracker's number fields accept their own unit after the number (NumberField, upstream U19).
    if (!unit.isEmpty() && text.size() > unit.size() && text.endsWith(unit))
    {
        text.chop(unit.size());
        text = text.trimmed();
    }
    const auto locale = dataDisplayLocale();
    const auto number = parseUserNumber(text, locale);
    if (!number)
    {
        return std::unexpected(number.error() == NumberInputError::Ambiguous ? ambiguousNumberMessage(locale)
                                                                             : invalidNumberMessage(locale));
    }
    return *number;
}

/// The text of a saved name or number. Other values have no text yet: the editors that need them come with the fields
/// that do (track-ui.md, open question 7).
QString valueText(const model::FieldValue& value)
{
    if (const auto* text = std::get_if<std::string>(&value))
    {
        return QString::fromStdString(*text); // Text from the file, shown exactly as written.
    }
    const auto* number = std::get_if<double>(&value);
    return number != nullptr ? editableNumber(*number) : QString();
}

} // namespace

QString unitText(const model::Quantity& quantity, const UnitLabels& units)
{
    using model::QuantityKind;
    if (quantity.kind != QuantityKind::Physical && quantity.kind != QuantityKind::Pixels)
    {
        return {};
    }
    QStringList above;
    QStringList below;
    if (quantity.kind == QuantityKind::Pixels)
    {
        above.push_back(FieldText::pixels());
    }
    const auto add = [&](const QString& unit, int power)
    {
        if (power > 0)
        {
            above.push_back(raised(unit, power));
        }
        else if (power < 0)
        {
            below.push_back(raised(unit, -power));
        }
    };
    add(units.mass, quantity.powers.mass);
    add(units.length, quantity.powers.length);
    add(units.time, quantity.powers.time);
    auto text = above.isEmpty() ? QStringLiteral("1") : above.join(u'·');
    if (!below.isEmpty())
    {
        text += '/' + below.join(u'·');
    }
    return text;
}

bool FieldEditor::edits(const model::FieldSemantics& semantics) noexcept
{
    return semantics.domain.kind == model::DomainKind::Name || semantics.domain.kind == model::DomainKind::Number;
}

FieldEditor::FieldEditor(model::Family family,
                         const model::FieldDescriptor& field,
                         const model::FieldSemantics& semantics,
                         const FieldPresentation& presentation,
                         QString unit,
                         RefusalText refusal,
                         QWidget* parent)
    : QWidget(parent), m_Family(family), m_Field(field), m_Semantics(semantics), m_ToolTip(fieldToolTip(presentation)),
      m_Unit(std::move(unit)), m_Refusal(std::move(refusal)), m_Input(new QLineEdit), m_Default(new QLabel(FieldText::defaulted())),
      m_ProblemIcon(new QLabel), m_Problem(new QLabel)
{
    const auto object = QStringLiteral("inspector.%1.%2").arg(QString::fromUtf8(model::familyName(family)), QString::fromUtf8(field.id));
    m_Input->setObjectName(object);
    m_Default->setObjectName(object + ".default");
    m_Problem->setObjectName(object + ".problem");
    m_Name = plainLabel(fieldLabel(presentation));
    if (!m_Unit.isEmpty())
    {
        m_Name = QStringLiteral("%1 (%2)").arg(m_Name, m_Unit);
    }
    m_Input->setAccessibleName(m_Name);
    m_Input->setToolTip(m_ToolTip);
    if (semantics.domain.kind == model::DomainKind::Number)
    {
        // Digits stay left to right in a right-to-left form, as the number fields of the dialogs keep them.
        m_Input->setLayoutDirection(Qt::LeftToRight);
        m_Input->setInputMethodHints(Qt::ImhFormattedNumbersOnly);
    }
    m_Input->installEventFilter(this);
    m_Default->setVisible(false);
    m_ProblemIcon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(16, 16));
    m_ProblemIcon->setVisible(false);
    m_Problem->setWordWrap(true);
    m_Problem->setVisible(false);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* value = new QHBoxLayout;
    value->addWidget(m_Input, 1);
    value->addWidget(m_Default);
    if (!m_Unit.isEmpty())
    {
        // Document data, shown as written.
        auto* shownUnit = new QLabel(m_Unit);
        shownUnit->setObjectName(object + ".unit");
        shownUnit->setTextFormat(Qt::PlainText);
        value->addWidget(shownUnit);
    }
    layout->addLayout(value);
    auto* problem = new QHBoxLayout;
    problem->addWidget(m_ProblemIcon, 0, Qt::AlignTop);
    problem->addWidget(m_Problem, 1);
    layout->addLayout(problem);

    connect(m_Input, &QLineEdit::textEdited, this, &FieldEditor::edited);
    connect(m_Input, &QLineEdit::editingFinished, this, &FieldEditor::commit);
}

std::string_view FieldEditor::field() const noexcept
{
    return m_Field.id;
}

QLineEdit* FieldEditor::input() const noexcept
{
    return m_Input;
}

void FieldEditor::showValue(const model::FieldValue& value, std::optional<double> loaded)
{
    const auto* error = std::get_if<osp::DecodeError>(&value);
    const bool missing = error != nullptr && *error == osp::DecodeError::Missing;
    m_Default->setText(loaded ? FieldText::saved(valueText(value)) : FieldText::defaulted());
    if (loaded)
    {
        m_Shown = editableNumber(*loaded);
    }
    else if (missing && !m_Field.loaderDefault.empty())
    {
        // The value Tracker loads, not one the file saves: showing it creates no edit.
        const auto text = QString::fromUtf8(m_Field.loaderDefault);
        m_Shown = m_Semantics.domain.kind == model::DomainKind::Number ? editableNumber(text.toDouble()) : text;
    }
    else
    {
        m_Shown = valueText(value);
    }
    m_Default->setVisible(loaded || (missing && !m_Field.loaderDefault.empty()));
    m_Input->setPlaceholderText(error != nullptr && !missing ? FieldText::unreadable() : QString());
    if (!m_Holds)
    {
        m_Input->setText(m_Shown);
        m_Input->setCursorPosition(0);
    }
}

bool FieldEditor::holdsInput() const noexcept
{
    return m_Holds;
}

void FieldEditor::restore()
{
    hold(false);
    m_Input->setText(m_Shown);
    showProblem({});
}

void FieldEditor::refuse(const QString& problem)
{
    m_Input->setText(m_Committed);
    hold(true);
    showProblem(problem);
}

QString FieldEditor::problem() const
{
    return m_Problem->isVisible() ? m_Problem->text() : QString();
}

bool FieldEditor::eventFilter(QObject* watched, QEvent* event)
{
    if (watched != m_Input)
    {
        commitBeforeElsewhere(watched, *event);
        return QWidget::eventFilter(watched, event);
    }
    const bool escape =
        event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress
            ? static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape && static_cast<QKeyEvent*>(event)->modifiers() == Qt::NoModifier
            : false;
    const bool held = m_Holds || !problem().isEmpty();
    if (event->type() == QEvent::ShortcutOverride)
    {
        auto* key = static_cast<QKeyEvent*>(event);
        if (key->matches(QKeySequence::Undo) || key->matches(QKeySequence::Redo))
        {
            // Unaccepted, the shortcut goes to the window's Undo and Redo, which act on the document.
            return !m_Holds;
        }
        if (escape && held)
        {
            key->accept(); // Escape restores this editor, and leaves the window's Escape alone.
            return true;
        }
    }
    else if (event->type() == QEvent::KeyPress && escape && held)
    {
        restore();
        return true;
    }
    return QWidget::eventFilter(watched, event);
}

std::expected<std::optional<model::CommandValue>, QString> FieldEditor::read(const QString& text) const
{
    model::CommandValue value;
    if (m_Semantics.domain.kind == model::DomainKind::Name)
    {
        // A name from a file can have spaces at its ends, so taking it as it is must not trim it.
        const auto name = text.trimmed();
        if (text == m_Shown || name == m_Shown)
        {
            return std::nullopt;
        }
        value = name.toStdString();
    }
    else
    {
        const auto number = readNumber(text, m_Unit);
        if (!number)
        {
            return std::unexpected(number.error());
        }
        if (const auto shown = readNumber(m_Shown, {}); shown && *shown == *number)
        {
            return std::nullopt;
        }
        value = *number;
    }
    if (const auto valid = model::validateField(m_Family, m_Field.id, value); !valid)
    {
        return std::unexpected(m_Refusal(valid.error(), value));
    }
    return value;
}

void FieldEditor::edited(const QString& text)
{
    hold(text != m_Shown);
    const auto value = read(text);
    showProblem(value ? QString() : value.error());
}

void FieldEditor::commit()
{
    if (!m_Holds)
    {
        return;
    }
    const auto value = read(m_Input->text());
    if (!value)
    {
        showProblem(value.error());
        return;
    }
    if (!*value)
    {
        restore(); // The document's value, written differently: no edit.
        return;
    }
    m_Committed = m_Input->text();
    hold(false);
    showProblem({});
    Q_EMIT commitRequested(**value);
}

void FieldEditor::hold(bool holds)
{
    if (holds == m_Holds)
    {
        return;
    }
    m_Holds = holds;
    if (holds)
    {
        qApp->installEventFilter(this);
        Q_EMIT holdStarted();
    }
    else
    {
        qApp->removeEventFilter(this);
    }
}

void FieldEditor::commitHeld()
{
    if (m_Holds && problem().isEmpty())
    {
        commit(); // Text with a problem waits for the user, who sees why.
    }
}

void FieldEditor::commitBeforeElsewhere(const QObject* watched, const QEvent& event)
{
    if (!m_Holds || !problem().isEmpty())
    {
        return; // Text with a problem waits for the user, who sees why.
    }
    switch (event.type())
    {
    case QEvent::Shortcut: // Ctrl+S, for example: the line edit keeps the focus.
        break;
    case QEvent::Close:
        // The window asks about unsaved changes only after this. Tooltips and popups close too, while the user types.
        if (watched != m_Input->window())
        {
            return;
        }
        break;
    case QEvent::MouseButtonPress:
    {
        // A press in a widget that will not take the focus, such as a toolbar button. A press on the editor, or on the
        // menu it opened, is not elsewhere; one that is first delivered to the window is seen again at its widget.
        if (!watched->isWidgetType())
        {
            return;
        }
        for (const auto* object = watched; object != nullptr; object = object->parent())
        {
            if (object == m_Input)
            {
                return;
            }
        }
        break;
    }
    default:
        return;
    }
    commit();
}

void FieldEditor::showProblem(const QString& problem)
{
    if (problem == this->problem())
    {
        return;
    }
    m_Problem->setText(problem);
    m_Problem->setVisible(!problem.isEmpty());
    m_ProblemIcon->setVisible(!problem.isEmpty());
    describe();
    Q_EMIT problemChanged(problem);
}

void FieldEditor::describe()
{
    const auto problem = this->problem();
    m_Input->setAccessibleDescription(problem.isEmpty() ? m_ToolTip : problem);
}

QString FieldText::defaulted()
{
    return tr("(default)");
}

QString FieldText::unreadable()
{
    return tr("Unreadable in the file");
}

QString FieldText::pixels()
{
    return tr("px");
}

QString FieldText::saved(const QString& value)
{
    return tr("(the file saves %1)").arg(value);
}

} // namespace motrack
