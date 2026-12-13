#pragma once

#include <QApplication>
#include <QFileDialog>
#include <QFileInfo>
#include <QStringList>
#include <QTimer>

namespace motrack::test
{

/// Accepts every save dialog with the name that it offers, as a user who only presses Enter. `names` are those names.
class AcceptOfferedNames
{
  public:
    AcceptOfferedNames() // The timer writes `names`, so no object of this class may be const.
    {
        QObject::connect(&m_Timer,
                         &QTimer::timeout,
                         [this]
                         {
                             auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
                             if (!dialog || dialog->selectedFiles().size() != 1)
                                 return;
                             // Without a name, accepting would do nothing and the test would wait without end.
                             const QFileInfo offered(dialog->selectedFiles().front());
                             names.push_back(offered.fileName());
                             if (offered.isDir() || names.size() > 20)
                                 dialog->reject();
                             else // QFileDialog::accept is protected; dispatch through the public QDialog slot.
                                 QMetaObject::invokeMethod(dialog, "accept");
                         });
        m_Timer.start(5);
    }

    QStringList names;

  private:
    QTimer m_Timer;
};

} // namespace motrack::test
