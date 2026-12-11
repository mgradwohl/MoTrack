#pragma once

// Edits through the inspector, as a user would, for the window tests that only need a changed experiment.

#include "main_window.hpp"

#include <QAction>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QString>
#include <QTest>

namespace motrack::test
{

/// Puts `text` in one of the inspector's editors of `view`, as pasted, and commits it with Enter. False when there is
/// no such editor or it shows a problem instead.
inline bool commitInspector(const QWidget& view, const QString& editor, const QString& text)
{
    auto* field = view.findChild<QLineEdit*>(editor);
    auto* problem = view.findChild<QLabel*>(editor + ".problem");
    if (field == nullptr || problem == nullptr)
    {
        return false;
    }
    field->selectAll();
    field->insert(text);
    QTest::keyClick(field, Qt::Key_Return);
    return problem->isHidden();
}

/// Tracks ▸ Set mass… for the selected point mass of `view`, then its mass typed in the inspector.
inline bool editMass(motrack::MainWindow& view, double mass)
{
    auto* action = view.findChild<QAction*>("setPointMassValue");
    if (action == nullptr || !action->isEnabled())
    {
        return false;
    }
    action->trigger();
    return commitInspector(view, "inspector.point-mass.mass", QLocale().toString(mass));
}

} // namespace motrack::test
