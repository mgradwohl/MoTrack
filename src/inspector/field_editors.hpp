#pragma once

#include "inspector/field_presentation.hpp"
#include "model/commands.hpp"
#include "model/descriptors.hpp"

#include <QCoreApplication>
#include <QString>
#include <QWidget>

#include <expected>
#include <functional>
#include <string_view>

class QLabel;
class QLineEdit;

/// The inspector's editors (docs/track-ui.md, "From descriptor to editor"). One factory makes them from a field's
/// descriptor, semantics and presentation, so that other hosts (I3's compact trackbar) can show the same editors.
/// GUI thread only.
namespace motrack
{

/// The panel's unit labels, shown exactly as the file writes them.
struct UnitLabels
{
    QString length;
    QString mass;
    QString time;

    bool operator==(const UnitLabels&) const = default;
};

/// The unit a quantity is shown in: the panel's labels raised to its powers ("kg", "m/s"), "px" for image pixels, or
/// nothing for other quantities.
[[nodiscard]] QString unitText(const model::Quantity& quantity, const UnitLabels& units);

/// Why a value was refused, translated, from its code and the value: a name's reason names the rule it breaks.
using RefusalText = std::function<QString(model::FieldRefusal refusal, const model::CommandValue& value)>;

/// A field that a command edits, with its label's buddy, its unit and the problem under it. It commits on Enter or
/// when it loses the focus, and only a value that passes the field's domain check (`validateField`) and differs from
/// the document's; Escape shows the document's value again. It holds the Undo and Redo keys only while it holds text
/// that it has not committed, so that otherwise the window's Undo and Redo act on the document.
class FieldEditor final : public QWidget
{
    Q_OBJECT

  public:
    /// The kinds of field it edits.
    [[nodiscard]] static bool edits(const model::FieldSemantics& semantics) noexcept;
    /// An editor for `field` of `family`, which `edits` must accept. Its input's object name is
    /// "inspector.<family>.<field>".
    FieldEditor(model::Family family,
                const model::FieldDescriptor& field,
                const model::FieldSemantics& semantics,
                const FieldPresentation& presentation,
                QString unit,
                RefusalText refusal,
                QWidget* parent = nullptr);
    [[nodiscard]] std::string_view field() const noexcept;
    /// The widget that takes the keyboard focus, and the label's buddy.
    [[nodiscard]] QLineEdit* input() const noexcept;
    /// Shows the document's value. Text that the user typed and did not commit stays. `loaded` is the number that
    /// Tracker loads from a saved one, when they differ, as for a negative mass: the editor shows it and notes what the
    /// file saves, without an edit.
    void showValue(const model::FieldValue& value, std::optional<double> loaded = std::nullopt);
    /// Commits typed text that shows no problem, before a command that may use the field's value.
    void commitHeld();
    /// Whether it holds typed text that differs from the document's value.
    [[nodiscard]] bool holdsInput() const noexcept;
    /// Shows the document's value again and clears the problem.
    void restore();
    /// After a refused commit: the text that was committed again, with why.
    void refuse(const QString& problem);
    [[nodiscard]] QString problem() const;

  Q_SIGNALS:
    /// The value to write, which differs from the document's and passes the field's domain check.
    void commitRequested(const model::CommandValue& after);
    /// A problem appeared (non-empty) or was cleared (empty).
    void problemChanged(const QString& problem);
    /// The user began to type text that differs from the document's value. The value it started from is the one that
    /// the commit expects to replace, also after refreshes while the text is held.
    void holdStarted();

  protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    /// The value the text means, nothing when it means the document's value, or why it cannot be written.
    [[nodiscard]] std::expected<std::optional<model::CommandValue>, QString> read(const QString& text) const;
    void edited(const QString& text);
    void commit();
    /// Holds typed text, or not. While it does, it also watches the application, because some actions never take the
    /// focus from it: a toolbar button, a shortcut, closing the window.
    void hold(bool holds);
    /// Before such an action: commits typed text that shows no problem.
    void commitBeforeElsewhere(const QObject* watched, const QEvent& event);
    void showProblem(const QString& problem);
    void describe();

    model::Family m_Family;
    const model::FieldDescriptor& m_Field;
    const model::FieldSemantics& m_Semantics;
    QString m_Name; ///< The accessible name: the label without its mnemonic, with the unit.
    QString m_ToolTip;
    QString m_Unit;
    RefusalText m_Refusal;
    QLineEdit* m_Input;
    QLabel* m_Default;
    QLabel* m_ProblemIcon;
    QLabel* m_Problem;
    QString m_Shown;     ///< The text of the document's value.
    QString m_Committed; ///< The text of the last commit, shown again when it is refused.
    bool m_Holds = false;
};

/// Texts the editors share.
class FieldText
{
    Q_DECLARE_TR_FUNCTIONS(FieldText)

  public:
    [[nodiscard]] static QString defaulted();
    [[nodiscard]] static QString unreadable();
    [[nodiscard]] static QString pixels();
    /// Beside a value that Tracker loads differently from what the file saves.
    [[nodiscard]] static QString saved(const QString& value);
};

} // namespace motrack
