#include "workspace_window.hpp"

#include "local_media_path.hpp"
#include "lost_data_text.hpp"
#include "main_window.hpp"
#include "number_input.hpp"
#include "tracker_archive.hpp"
#include "workspace_document.hpp"
#include "workspace_input.hpp"

#include <QAction>
#include <QCloseEvent>
#include <QCollator>
#include <QCoreApplication>
#include <QDir>
#include <QDragEnterEvent>
#include <QDragLeaveEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QEventLoop>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QImageReader>
#include <QLabel>
#include <QListWidget>
#include <QMenuBar>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>
#include <QVBoxLayout>
#include <QtConcurrentRun>

#include <algorithm>
#include <array>
#include <iterator>
#include <memory>
#include <ranges>
#include <utility>

namespace motrack
{
namespace
{

/// What Save writes for this source: its `.motrack`, and both files only while an interrupted save is finished.
QStringList saveDestinations(const WorkspaceSession& session, QUuid source)
{
    const auto standard = localProjectPath(session.standardSavePath(source));
    if (!standard.isEmpty() && session.requiresPairedSave(source))
    {
        const QFileInfo file(standard);
        return {standard, file.dir().filePath(file.completeBaseName() + ".motrack")};
    }
    const auto native = localProjectPath(session.nativeSavePath(source));
    return native.isEmpty() ? QStringList{} : QStringList{native};
}

QMessageBox::StandardButton askQuestion(QWidget* parent,
                                        const QString& title,
                                        const QString& message,
                                        QMessageBox::StandardButtons buttons,
                                        QMessageBox::StandardButton defaultButton,
                                        const char* name)
{
    bool ownerAlive = true;
    bool dialogAlive = true;
    QObject lifetime;
    QObject::connect(parent, &QObject::destroyed, &lifetime, [&] { ownerAlive = false; });
    auto* dialog = new QMessageBox(QMessageBox::Question, title, message, buttons, parent);
    dialog->setTextFormat(Qt::PlainText);
    dialog->setObjectName(name);
    dialog->setDefaultButton(defaultButton);
    QObject::connect(dialog, &QObject::destroyed, &lifetime, [&] { dialogAlive = false; });
    (void)dialog->exec();
    const auto choice = ownerAlive && dialogAlive ? dialog->standardButton(dialog->clickedButton()) : QMessageBox::Cancel;
    if (dialogAlive)
        delete dialog;
    return choice;
}

/// A file manager deletes the original after a reported move, so a drop only ever copies or links.
Qt::DropAction safeDropAction(Qt::DropActions possible)
{
    if (possible.testFlag(Qt::CopyAction))
        return Qt::CopyAction;
    return possible.testFlag(Qt::LinkAction) ? Qt::LinkAction : Qt::IgnoreAction;
}

/// Insert into a set and report whether the value was new.
[[nodiscard]] bool insertNew(QSet<QString>& set, const QString& value)
{
    const auto before = set.size();
    set.insert(value);
    return set.size() != before;
}

/// A tooltip that shows this text exactly as written.
QString plainToolTip(const QString& text)
{
    return Qt::mightBeRichText(text) ? Qt::convertFromPlainText(text) : text;
}

/// Tab or menu text that shows @p text exactly as written. Qt reads '&' there as the mark of a keyboard shortcut and
/// shows "&&" as '&' (#458).
QString literalMnemonicText(QString text)
{
    return text.replace('&', QStringLiteral("&&"));
}

/// Window-title text that shows @p text exactly as written. Qt reads "[*]" there as the place of the unsaved-changes
/// mark and shows "[*][*]" as "[*]" (#458).
QString literalTitleText(QString text)
{
    return text.replace(QStringLiteral("[*]"), QStringLiteral("[*][*]"));
}

/// Window-modal, without a nested event loop: why a project that lost data did not open, and what it lost.
void showLostData(QWidget* parent, const QString& name, const QStringList& lines)
{
    auto* box =
        new QMessageBox(QMessageBox::Warning,
                        QCoreApplication::translate("motrack::WorkspaceWindow", "Open project"),
                        name.isEmpty() ? LostDataText::refusedOpen()
                                       : QCoreApplication::translate("motrack::WorkspaceWindow", "%1 could not be opened.").arg(name) +
                                             '\n' + LostDataText::refusedOpen(),
                        QMessageBox::Ok,
                        parent);
    box->setTextFormat(Qt::PlainText);
    box->setObjectName("workspaceLostDataRefusal");
    box->setInformativeText(LostDataText::limited(lines).join('\n'));
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

/// Window-modal summary without a nested event loop; tests and users dismiss it independently.
void showProblems(QWidget* parent, const QString& text, const QStringList& problems, const char* name)
{
    const auto listed = LostDataText::limited(problems);
    auto* box = new QMessageBox(
        QMessageBox::Warning, QCoreApplication::translate("motrack::WorkspaceWindow", "Tabset"), text, QMessageBox::Ok, parent);
    box->setTextFormat(Qt::PlainText);
    box->setObjectName(name);
    box->setInformativeText(listed.join('\n'));
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->open();
}

} // namespace

WorkspaceWindow::WorkspaceWindow(std::shared_ptr<WorkspaceContext> context)
    : m_Context(context ? std::move(context) : std::make_shared<WorkspaceContext>())
{
    setObjectName("workspaceWindow");
    resize(1100, 760);
    auto* central = new QWidget(this);
    auto* layout = new QVBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);
    m_Empty = new QLabel(tr("Open a project, video, or image sequence to begin."), central);
    m_Empty->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_Empty, 1);
    m_Tabs = new QTabWidget(central);
    m_Tabs->setObjectName("experimentTabs");
    m_Tabs->setMovable(true);
    m_Tabs->setTabsClosable(true);
    layout->addWidget(m_Tabs, 1);
    m_Pending = new QListWidget(central);
    m_Pending->setObjectName("pendingWorkspaceInputs");
    m_Pending->setMaximumHeight(80);
    m_Pending->hide();
    layout->addWidget(m_Pending);
    auto* cancelOpen = new QPushButton(tr("Cancel selected open"), central);
    cancelOpen->setObjectName("cancelWorkspaceOpen");
    cancelOpen->hide();
    layout->addWidget(cancelOpen);
    setCentralWidget(central);
    // Experiment views ignore file drags (their QMainWindow base takes only dock-widget drags), so Qt offers
    // files dropped on them to this window too.
    setAcceptDrops(true);
    m_DropOverlay = new QLabel(central);
    m_DropOverlay->setObjectName("workspaceDropOverlay");
    m_DropOverlay->setAlignment(Qt::AlignCenter);
    m_DropOverlay->setWordWrap(true);
    m_DropOverlay->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_DropOverlay->hide();
    connect(cancelOpen,
            &QPushButton::clicked,
            this,
            [this]
            {
                auto* item = m_Pending->currentItem();
                if (!item)
                    return;
                // A chosen file that has not started opening is only queued or being checked, so it is dropped now.
                if (const auto id = item->data(Qt::UserRole).toUuid(); m_Chosen.contains(id))
                    cancelChosenFile(id);
                else if (m_Context->cancelOpen(id))
                    item->setText(tr("Canceling %1…").arg(item->data(Qt::UserRole + 1).toString()));
            });
    connect(m_Pending->model(), &QAbstractItemModel::rowsInserted, cancelOpen, [cancelOpen] { cancelOpen->show(); });
    connect(m_Pending->model(),
            &QAbstractItemModel::rowsRemoved,
            cancelOpen,
            [this, cancelOpen] { cancelOpen->setVisible(m_Pending->count() > 0); });

    auto* openProjectAction = new QAction(tr("&Open project…"), this);
    openProjectAction->setObjectName("workspaceOpenProject");
    openProjectAction->setShortcut(QKeySequence::Open);
    auto* openMovieAction = new QAction(tr("Open &video…"), this);
    openMovieAction->setObjectName("workspaceOpenMovie");
    auto* openImagesAction = new QAction(tr("Open &images…"), this);
    openImagesAction->setObjectName("workspaceOpenImages");
    auto* captureAction = new QAction(tr("Capture from &camera…"), this);
    captureAction->setObjectName("workspaceCaptureCamera");
    captureAction->setToolTip(tr("Record a clip with a camera and open it as a new experiment."));
    m_OpenActions = {openProjectAction, openMovieAction, openImagesAction, captureAction};
    m_CameraSources = []
    {
        return std::make_unique<QtCameraSource>();
    };
    connect(captureAction, &QAction::triggered, this, [this] { (void)captureFromCamera(); });
    connect(openProjectAction,
            &QAction::triggered,
            this,
            [this]
            {
                bool alive = true;
                QObject lifetime;
                connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
                const auto path = QFileDialog::getOpenFileName(
                    this, tr("Open project"), {}, tr("MoTrack and Tracker projects (*.motrack *.trk *.trz *.zip)"));
                if (alive && !path.isEmpty())
                    openChosenFile(path, LaunchFileKind::Project);
            });
    connect(openMovieAction,
            &QAction::triggered,
            this,
            [this]
            {
                bool alive = true;
                QObject lifetime;
                connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
                const auto path = QFileDialog::getOpenFileName(this, tr("Open video"));
                if (alive && !path.isEmpty())
                    openChosenFile(path, LaunchFileKind::Movie);
            });
    connect(openImagesAction,
            &QAction::triggered,
            this,
            [this]
            {
                bool alive = true;
                QObject lifetime;
                connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
                QStringList patterns;
                for (const auto& format : QImageReader::supportedImageFormats())
                    patterns.push_back("*." + QString::fromLatin1(format));
                auto paths = QFileDialog::getOpenFileNames(this, tr("Open image sequence"), {}, tr("Images (%1)").arg(patterns.join(' ')));
                if (!alive || paths.isEmpty())
                    return;
                const auto rate = askNumber(this, tr("Image sequence timing"), tr("Frames per second (0 for unknown)"), 30, 0, 1000000);
                if (!alive || !rate)
                    return;
                QCollator collator;
                collator.setNumericMode(true);
                std::ranges::sort(paths,
                                  [&collator](const auto& left, const auto& right)
                                  {
                                      const auto order = collator.compare(left, right);
                                      return order < 0 || (order == 0 && left < right);
                                  });
                (void)openImages(paths, *rate);
            });
    m_SaveAll = new QAction(tr("Save &all projects"), this);
    m_SaveAll->setObjectName("saveAllProjects");
    m_SaveTabset = new QAction(tr("Save &tabset as…"), this);
    m_SaveTabset->setObjectName("saveTrackerTabset");
    m_SaveTabset->setToolTip(tr("Save a Tracker tabset that reopens all open projects together."));
    connect(m_SaveTabset, &QAction::triggered, this, [this] { (void)saveTabset(); });
    m_HideView = new QAction(tr("&Hide experiment view"), this);
    m_HideView->setObjectName("hideExperimentView");
    m_HideView->setShortcut(QKeySequence::Close);
    m_Revert = new QAction(tr("&Revert experiment…"), this);
    m_Revert->setObjectName("revertExperiment");
    m_CloseSource = new QAction(tr("Close &project…"), this);
    m_CloseSource->setObjectName("closeWorkspaceProject");
    m_CloseSource->setToolTip(tr("Close all experiments belonging to this project, including hidden views."));
    m_Quit = new QAction(tr("&Quit"), this);
    m_Quit->setShortcut(QKeySequence::Quit);
    connect(m_SaveAll, &QAction::triggered, this, [this] { (void)saveAll(); });
    connect(m_Revert,
            &QAction::triggered,
            this,
            [this]
            {
                if (const auto document = currentDocument())
                    (void)revertDocument(*document);
            });
    connect(m_HideView,
            &QAction::triggered,
            this,
            [this]
            {
                if (const auto document = currentDocument())
                    (void)hideDocument(*document);
            });
    connect(m_CloseSource,
            &QAction::triggered,
            this,
            [this]
            {
                if (const auto document = currentDocument())
                    (void)closeSource(m_Context->session().sourceId(*document));
            });
    connect(m_Quit, &QAction::triggered, this, &QWidget::close);
    m_EmptyFileMenu = new QMenu(tr("&File"), this);
    m_EmptyFileMenu->addActions(m_OpenActions);
    m_EmptyFileMenu->addSeparator();
    m_EmptyFileMenu->addActions({m_SaveAll, m_SaveTabset, m_Revert, m_HideView, m_CloseSource, m_Quit});
    m_ExperimentsMenu = new QMenu(tr("&Experiments"), this);
    m_ExperimentsMenu->setObjectName("workspaceExperimentsMenu");
    m_ExperimentsMenu->setToolTipsVisible(true);
    connect(m_ExperimentsMenu, &QMenu::aboutToShow, this, &WorkspaceWindow::rebuildExperimentsMenu);
    auto* toolbar = addToolBar(tr("Workspace"));
    toolbar->addActions(m_OpenActions);
    toolbar->addAction(m_SaveAll);
    connect(m_Tabs,
            &QTabWidget::currentChanged,
            this,
            [this]
            {
                if (const auto document = currentDocument())
                    (void)showDocument(*document);
                refreshMenus();
            });
    connect(m_Tabs,
            &QTabWidget::tabCloseRequested,
            this,
            [this](int index)
            {
                const auto document = m_Pages.key(m_Tabs->widget(index));
                if (!document.isNull())
                    (void)hideDocument(document);
            });
    connect(m_Tabs->tabBar(),
            &QTabBar::tabMoved,
            this,
            [this](int, int to)
            {
                const auto document = m_Pages.key(m_Tabs->widget(to));
                if (!document.isNull())
                    m_Context->session().moveDocument(document, static_cast<std::size_t>(to));
            });
    connect(m_Context.get(), &WorkspaceContext::sourceChanged, this, [this] { refreshLabels(); });
    connect(&m_Checks,
            &QFutureWatcher<RequestedFileCheck>::finished,
            this,
            [this]
            {
                // A copy: applying the answer may start the next check, which replaces m_CheckedFile.
                const auto file = m_CheckedFile;
                applyRequestedFileCheck(m_LastCheck, file, m_Checks.result());
            });
    connect(&m_TabsetChecks,
            &QFutureWatcher<RequestedFileCheck>::finished,
            this,
            [this] { applyTabsetFileCheck(m_TabsetCheck, m_TabsetCheckedPath, m_TabsetChecks.result()); });
    connect(m_Context.get(),
            &WorkspaceContext::inputOpened,
            this,
            [this](QUuid request, QUuid source, const QList<QUuid>& opened, const QList<UnreadableProject>& unreadable)
            {
                const bool requested = m_Requested && m_Requested->request == request;
                finishOpen(request);
                // Reopened files are listed by a saved tabset again.
                for (const auto& file : sourceLocalFiles(source))
                    m_ClosedFiles.remove(tabsetNameKey(file));
                // Kept for the source's lifetime so the Experiments menu can list them, as Tracker keeps a failed tab.
                if (!unreadable.isEmpty())
                    m_Unreadable.insert(source, unreadable);
                // A tabset entry naming an archive member shows only that member.
                const auto documents =
                    m_Tabset && m_Tabset->request == request ? shownDocuments(*m_Tabset, source, opened, unreadable) : opened;
                addDocuments(documents);
                const auto notices = reportArchiveLimits(opened, unreadable);
                // A requested file's notices join its batch summary; the batch's next open replaces the status message.
                // Unreadable member projects are an incomplete import; skipped or omitted members only inform. A file
                // chosen in the menu keeps them in the status bar, as menu opens always have.
                if (requested && m_Requested && !m_Requested->chosen)
                {
                    for (const auto& notice : notices.limits)
                        m_Requested->notices.push_back(tr("%1: %2").arg(m_Requested->current, notice));
                    if (!notices.unreadable.isEmpty())
                        m_Requested->problems.push_back(tr("%1: %2").arg(m_Requested->current, notices.unreadable));
                }
                completeTabsetInput(request, documents, {});
            });
    connect(m_Context.get(),
            &WorkspaceContext::tabsetOpened,
            this,
            [this](QUuid request, const QString& tabset, const std::vector<TabsetItem>& items)
            {
                finishOpen(request);
                if (m_Tabset && m_Tabset->request == request)
                {
                    // A located file was itself a tabset: open its files in place.
                    expandInPlace(*m_Tabset, items);
                    completeTabsetInput(request, {}, {});
                    return;
                }
                // One tabset opens at a time; its prompts run after the context's completion handler has returned.
                m_ExpandedTabsets.push_back({.tabset = tabset, .items = items});
                refreshLabels();
                QTimer::singleShot(0, this, &WorkspaceWindow::beginQueuedTabset);
                if (m_Tabset && !m_Tabset->request) // This open may have used the slot the active tabset was waiting for.
                    QTimer::singleShot(0, this, &WorkspaceWindow::continueTabset);
            });
    connect(m_Context.get(),
            &WorkspaceContext::inputFailed,
            this,
            [this](QUuid request, const QString& diagnostic, const std::vector<MissingData>& missing)
            {
                if (missing.empty())
                {
                    finishOpen(request, diagnostic);
                    statusBar()->showMessage(tr("Could not open: %1").arg(diagnostic));
                    completeTabsetInput(request, {}, diagnostic);
                    return;
                }
                // A requested file or a tabset member is listed with its batch's other problems; a file opened alone or
                // chosen in the menu has its own message (finishOpen).
                const bool inBatch =
                    (m_Requested && m_Requested->request == request && !m_Requested->chosen) || (m_Tabset && m_Tabset->request == request);
                const auto* item = m_Opening.value(request);
                const auto name = item != nullptr ? item->data(Qt::UserRole + 1).toString() : QString{};
                const auto lines = LostDataText::lines(missing);
                const auto problem = LostDataText::refusedOpen() + '\n' + LostDataText::limited(lines).join('\n');
                finishOpen(request, problem);
                statusBar()->showMessage(tr("Could not open: %1").arg(LostDataText::refusedOpen()));
                completeTabsetInput(request, {}, problem);
                if (!inBatch && isVisible())
                    showLostData(this, name, lines);
            });
    connect(m_Context.get(),
            &WorkspaceContext::inputCancelled,
            this,
            [this](QUuid request)
            {
                finishOpen(request, {}, true);
                statusBar()->showMessage(tr("Opening canceled."));
                completeTabsetInput(request, {}, {}, true);
            });
    QList<QUuid> visible;
    for (const auto document : m_Context->session().tabs())
        visible.push_back(document);
    addDocuments(visible);
}

WorkspaceWindow::~WorkspaceWindow()
{
    // Stops a recording and removes its temporary file before the window's other children go.
    delete m_Capture;
    disconnect(m_Tabs, nullptr, this, nullptr);
    disconnect(m_Tabs->tabBar(), nullptr, this, nullptr);
    disconnect(m_Context.get(), nullptr, this, nullptr);
    for (auto request = m_Opening.cbegin(); request != m_Opening.cend(); ++request)
        (void)m_Context->cancelOpen(request.key());
    // QObject deletes children after C++ members. Destroy borrowed editors while the registry/map
    // still exist, and prevent their destruction callbacks from scheduling work on this owner.
    menuBar()->clear();
    for (auto* editor : std::as_const(m_Views))
    {
        disconnect(editor, nullptr, this, nullptr);
        delete editor;
    }
    m_Views.clear();
    for (auto page = m_Pages.cbegin(); page != m_Pages.cend(); ++page)
        m_Context->session().hideDocument(page.key());
}

const std::shared_ptr<WorkspaceContext>& WorkspaceWindow::context() const
{
    return m_Context;
}

std::optional<QUuid> WorkspaceWindow::trackOpen(std::optional<QUuid> request, const QString& label)
{
    if (!request)
    {
        statusBar()->showMessage(tr("Two files are already opening. Wait for one to finish or cancel an open."));
        return std::nullopt;
    }
    auto* item = new QListWidgetItem(tr("Opening %1…").arg(label), m_Pending);
    item->setData(Qt::UserRole, *request);
    item->setData(Qt::UserRole + 1, label);
    m_Opening.insert(*request, item);
    m_Pending->setCurrentItem(item);
    m_Pending->show();
    refreshLabels();
    return request;
}

std::optional<QUuid> WorkspaceWindow::openProject(const QString& path)
{
    return trackOpen(m_Context->openProject(path), QFileInfo(path).fileName());
}

std::optional<QUuid> WorkspaceWindow::openMovie(const QString& path)
{
    return trackOpen(m_Context->openMovie(path), QFileInfo(path).fileName());
}

void WorkspaceWindow::setCameraSourceFactory(CameraSourceFactory factory)
{
    m_CameraSources = std::move(factory);
}

CaptureDialog* WorkspaceWindow::captureFromCamera()
{
    if (m_Capture)
    {
        m_Capture->raise();
        m_Capture->activateWindow();
        return m_Capture;
    }
    if (!m_CameraSources)
        return nullptr;
    auto* dialog = new CaptureDialog(m_CameraSources(), this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    connect(dialog,
            &CaptureDialog::recordingSaved,
            this,
            [this](const QString& path)
            {
                const auto name = QDir::toNativeSeparators(path);
                if (openMovie(path))
                    statusBar()->showMessage(tr("Recording saved as %1. Opening it as a new experiment…").arg(name));
                else
                    statusBar()->showMessage(
                        tr("Recording saved as %1. Open it with Open video once the current files finish opening.").arg(name));
            });
    m_Capture = dialog;
    // Not modal: the workspace stays usable, and macOS shows a window rather than a sheet.
    dialog->show();
    return dialog;
}

std::optional<QUuid> WorkspaceWindow::openImages(const QStringList& paths, double frameRate)
{
    return trackOpen(m_Context->openImages(paths, frameRate), tr("%n images", nullptr, static_cast<int>(paths.size())));
}

void WorkspaceWindow::finishOpen(QUuid request, const QString& problem, bool cancelled)
{
    delete m_Opening.take(request);
    m_Pending->setVisible(m_Pending->count() > 0);
    refreshLabels();
    if (!m_Requested)
        return;
    // A file chosen in the menu reports a failure or cancellation in the status bar, as inputFailed and inputCancelled
    // do, and canceling it stops only that file.
    if (auto& batch = *m_Requested; batch.request == request)
    {
        batch.request.reset();
        if (!problem.isEmpty() && !batch.chosen)
            batch.problems.push_back(tr("%1 could not be opened: %2").arg(batch.current, problem));
        // Canceling one requested file stops the rest of its batch, which is otherwise not visible to cancel. Files chosen
        // in the menu meanwhile are the user's own choices, each with its own pending entry, and stay queued.
        if (cancelled && !batch.chosen)
            if (const auto stopped = batch.files.removeIf([](const QueuedFile& file) { return !file.chosen; }); stopped > 0)
                batch.problems.push_back(
                    tr("Opening was canceled; %n remaining file(s) were not opened.", nullptr, static_cast<int>(stopped)));
    }
    // Any completion may free the input slot the batch is waiting for; continue after this notification returns.
    QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

std::optional<QUuid> WorkspaceWindow::requestInput(const QString& path, WorkspaceActivation activation)
{
    if (isWorkspaceProjectPath(path))
        return m_Context->openProject(path, activation);
    // The worker decides between a still image and a movie; animated images keep their frames.
    return m_Context->openMediaFile(path, activation);
}

void WorkspaceWindow::beginQueuedTabset()
{
    // A queued tabset starts once the active one, including its prompts' nested event loops, has finished.
    if (m_ExpandedTabsets.empty() || m_Tabset || m_TabsetPrompting)
        return;
    auto next = std::move(m_ExpandedTabsets.front());
    m_ExpandedTabsets.erase(m_ExpandedTabsets.begin());
    beginTabset(next.tabset, next.items);
}

std::optional<QString> WorkspaceWindow::describeTabsetProblem(const TabsetItem& item) const
{
    const auto listed = QString::fromStdString(item.entry.relative);
    switch (item.status)
    {
    case TabsetItemStatus::Resolved:
    case TabsetItemStatus::Duplicate: // Tracker lists an archive once per experiment tab; open each file once silently.
        return std::nullopt;
    case TabsetItemStatus::Missing:
        return tr("%1: not found.").arg(listed);
    case TabsetItemStatus::Cycle:
        return tr("%1: a tabset that includes itself; skipped.").arg(listed);
    case TabsetItemStatus::Unreadable:
        return tr("%1: could not be read (%2).").arg(listed, QString::fromStdString(item.diagnostic));
    case TabsetItemStatus::TooDeep:
        return tr("%1: tabsets are nested too deeply; skipped.").arg(listed);
    case TabsetItemStatus::TooMany:
        return tr("Only the first %n files were opened.", nullptr, static_cast<int>(MAX_TABSET_ENTRIES));
    }
    return std::nullopt;
}

void WorkspaceWindow::beginTabset(const QString& tabset, const std::vector<TabsetItem>& items)
{
    bool alive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
    m_TabsetPrompting = true;
    const auto prompting = qScopeGuard(
        [&]
        {
            if (alive)
                m_TabsetPrompting = false;
        });
    m_LastTabset = tabset;
    OrderedOpens pending;
    pending.tabset = tabset;
    // Every resolved file is canonical; a located file must not duplicate one of them or another located file.
    QSet<QString> resolved;
    for (const auto& item : items)
        if (item.status == TabsetItemStatus::Resolved)
            resolved.insert(tabsetTargetKey(item.file, item.member));
    for (const auto& item : items)
    {
        const auto listed = QString::fromStdString(item.entry.relative);
        if (item.status == TabsetItemStatus::Resolved)
        {
            pending.files.push_back({.path = item.file, .member = item.member});
            pending.listed.insert(tabsetTargetKey(item.file, item.member));
            // A file closed earlier but listed again is not dropped by a later save, even if it fails to open.
            m_ClosedFiles.remove(tabsetNameKey(item.file));
        }
        else if (item.status != TabsetItemStatus::Missing)
        {
            if (auto problem = describeTabsetProblem(item))
                pending.problems.push_back(*problem);
        }
        else
        {
            const auto answer =
                askQuestion(this,
                            tr("Tabset file not found"),
                            tr("“%1”, listed in %2, was not found. Locate it?").arg(listed, QFileInfo(item.tabset).fileName()),
                            QMessageBox::Yes | QMessageBox::No,
                            QMessageBox::Yes,
                            "workspaceTabsetMissing");
            if (!alive)
                return;
            const auto located = answer == QMessageBox::Yes
                                     ? QFileDialog::getOpenFileName(this,
                                                                    tr("Locate %1").arg(literalTitleText(QFileInfo(listed).fileName())),
                                                                    QFileInfo(item.tabset).path())
                                     : QString{};
            if (!alive)
                return;
            const auto canonical = located.isEmpty() ? QString{} : QFileInfo(located).canonicalFilePath();
            const auto key = canonical.isEmpty() ? QString{} : tabsetIdentityKey(canonical);
            if (key.isEmpty())
                pending.problems.push_back(describeTabsetProblem(item).value_or(listed));
            else if (!resolved.contains(key) && insertNew(pending.listed, key))
            {
                pending.files.push_back({.path = canonical});
                m_ClosedFiles.remove(tabsetNameKey(canonical));
            }
        }
    }
    m_Tabset = std::move(pending);
    continueTabset();
}

bool WorkspaceWindow::tabsetOpening() const
{
    // A pending open, or a requested file that has not opened yet, may still be a tabset that has not been expanded.
    return !m_Opening.isEmpty() || m_Tabset.has_value() || !m_ExpandedTabsets.empty() || m_TabsetPrompting || m_Requested.has_value();
}

void WorkspaceWindow::expandInPlace(OrderedOpens& queue, const std::vector<TabsetItem>& items)
{
    QList<QueuedTarget> nested;
    for (const auto& item : items)
        if (item.status == TabsetItemStatus::Resolved)
        {
            // A file closed earlier but listed again is not dropped by a later save, even if it fails to open.
            m_ClosedFiles.remove(tabsetNameKey(item.file));
            // Skip files this queue already listed or opened, including earlier tabs.
            if (insertNew(queue.listed, tabsetTargetKey(item.file, item.member)))
                nested.push_back({.path = item.file, .member = item.member});
        }
        else if (auto problem = describeTabsetProblem(item))
            queue.problems.push_back(*problem);
    queue.files = nested + queue.files;
    queue.requestIsProject = false;
}

void WorkspaceWindow::continueTabset()
{
    // A requested file that is opening may be listed here too; its completion resumes the tabset.
    if (!m_Tabset || m_Tabset->request || m_Tabset->check != 0 || (m_Requested && m_Requested->request))
        return;
    if (auto& pending = *m_Tabset; !pending.files.isEmpty())
    {
        const auto file = pending.files.front();
        // A file an open source owns is reused, not opened a second time whose later save would replace the first
        // (#255). As for requested files, the request worker checks, because a share can block any file query.
        if (pending.checked != file.path)
        {
            checkTabsetFile(pending, file.path);
            return;
        }
        // Starting an open only queues a worker; no completion can reset the pending tabset here.
        const auto request = requestInput(file.path, WorkspaceActivation::KeepCurrent);
        if (!request)
            return; // Both input slots are busy; the next completion resumes the tabset in order.
        pending.files.removeFirst();
        pending.checked.reset();
        pending.request = request;
        pending.current = queuedLabel(file);
        pending.currentMember = file.member;
        pending.requestIsProject = isWorkspaceProjectPath(file.path);
        (void)trackOpen(request, pending.current);
        return;
    }
    auto finished = std::move(*m_Tabset);
    m_Tabset.reset();
    refreshLabels();
    // Tracker selects the first listed experiment file rather than a video.
    if (finished.select && m_Pages.contains(*finished.select))
        (void)showDocument(*finished.select);
    const auto name = QFileInfo(finished.tabset).fileName();
    statusBar()->showMessage(tr("Opened tabset %1.").arg(name));
    if (!finished.problems.isEmpty() || !finished.notices.isEmpty())
        showProblems(this,
                     finished.problems.isEmpty() ? tr("Some projects listed in %1 cannot be saved as Tracker files.").arg(name)
                                                 : tr("Some files listed in %1 were not opened.").arg(name),
                     finished.problems + finished.notices,
                     "workspaceTabsetProblems");
    QTimer::singleShot(0, this, &WorkspaceWindow::beginQueuedTabset);
    if (m_Requested)
        QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
    Q_EMIT tabsetFinished(finished.tabset);
}

void WorkspaceWindow::checkTabsetFile(OrderedOpens& pending, const QString& file)
{
    pending.check = ++m_LastCheck;
    m_TabsetCheck = pending.check;
    m_TabsetCheckedPath = file;
    try
    {
        m_TabsetChecks.setFuture(QtConcurrent::run(&m_Context->services()->requestPool(),
                                                   [file, sources = openSourceFiles()] { return checkRequestedFile(file, sources, {}); }));
    }
    catch (...)
    {
        pending.check = 0; // Nothing will answer this check, so the tabset must not wait for it.
        throw;
    }
}

void WorkspaceWindow::applyTabsetFileCheck(std::uint64_t check, const QString& file, const RequestedFileCheck& result)
{
    if (!m_Tabset || m_Tabset->check != check)
        return; // The tabset finished or was replaced; never act on its stale answer.
    auto& pending = *m_Tabset;
    pending.check = 0;
    if (pending.files.isEmpty() || pending.files.front().path != file)
    {
        continueTabset(); // Closing the window stopped the remaining files.
        return;
    }
    const auto& session = m_Context->session();
    const auto sources = session.sources();
    if (result.state == RequestedFileState::AlreadyOpen && std::ranges::find(sources, result.source) != sources.end() &&
        !session.sourceDocuments(result.source).empty())
    {
        // The set lists the open file again: show its tab if hidden, and select it if it is the first experiment.
        const auto queued = pending.files.takeFirst();
        const auto documents = session.sourceDocuments(result.source);
        QList<QUuid> shown;
        if (!queued.member.isEmpty())
        {
            // One member of an open archive: its tab, or a problem when the archive did not open it.
            if (const auto member = memberDocument(documents, queued.member))
                shown.push_back(*member);
            else
                pending.problems.push_back(tr("%1: not found.").arg(queuedLabel(queued)));
        }
        else if (pending.partial.contains(result.source))
            shown = {documents.begin(), documents.end()}; // The whole archive after some of its members: all of them.
        else
        {
            const auto visible = std::ranges::find_if(documents, [this](QUuid document) { return m_Pages.contains(document); });
            shown.push_back(visible != documents.end() ? *visible : documents.front());
        }
        QList<QUuid> hidden;
        std::ranges::copy_if(shown, std::back_inserter(hidden), [this](QUuid document) { return !m_Pages.contains(document); });
        if (!hidden.isEmpty())
            addDocuments(hidden);
        if (isWorkspaceProjectPath(file) && !pending.select && !shown.isEmpty())
            pending.select = shown.front();
    }
    else
        pending.checked = file; // Any other answer opens it; opening reports a file that has gone.
    continueTabset();
}

QList<QUuid> WorkspaceWindow::shownDocuments(OrderedOpens& queue,
                                             QUuid source,
                                             const QList<QUuid>& documents,
                                             const QList<UnreadableProject>& unreadable)
{
    if (queue.currentMember.isEmpty())
        return documents;
    // The archive opens whole, so the member stays editable and saves back into it; the other members are hidden, as
    // Tracker opens only the listed member, and stay in the Experiments menu.
    auto& session = m_Context->session();
    const auto member = memberDocument({documents.begin(), documents.end()}, queue.currentMember);
    for (const auto document : documents)
        if (document != member)
            session.hideDocument(document);
    queue.partial.insert(source);
    if (member)
        return {*member};
    const auto key = archiveMemberKey(queue.currentMember.toStdString());
    const auto failed = std::ranges::find_if(
        unreadable, [&](const UnreadableProject& project) { return archiveMemberKey(project.member.toStdString()) == key; });
    queue.problems.push_back(failed != unreadable.end() ? tr("%1: could not be read (%2).").arg(queue.current, failed->reason)
                                                        : tr("%1: not found.").arg(queue.current));
    return {};
}

std::optional<QUuid> WorkspaceWindow::memberDocument(const std::vector<QUuid>& documents, const QString& member) const
{
    const auto key = archiveMemberKey(member.toStdString());
    const auto& session = m_Context->session();
    const auto found = std::ranges::find_if(documents,
                                            [&](QUuid document)
                                            {
                                                const auto& name = session.document(document).archiveMember;
                                                return name && archiveMemberKey(*name) == key;
                                            });
    return found == documents.end() ? std::nullopt : std::optional(*found);
}

QString WorkspaceWindow::queuedLabel(const QueuedTarget& file)
{
    const auto name = QFileInfo(file.path).fileName();
    return file.member.isEmpty() ? name : tr("%1 — %2").arg(name, file.member);
}

void WorkspaceWindow::completeTabsetInput(QUuid request, const QList<QUuid>& documents, const QString& problem, bool cancelled)
{
    if (!m_Tabset)
        return;
    if (m_Tabset->request != request)
    {
        if (!m_Tabset->request) // Another input freed a slot the tabset was waiting for.
            QTimer::singleShot(0, this, &WorkspaceWindow::continueTabset);
        return;
    }
    m_Tabset->request.reset();
    m_Tabset->currentMember.clear();
    if (m_Tabset->requestIsProject && !m_Tabset->select && !documents.isEmpty())
        m_Tabset->select = documents.front();
    // B1's native-file recovery: stale links to the Tracker source were reset, so the experiment opens but cannot
    // be exported. Its view shows the same note once it is selected.
    const auto& session = m_Context->session();
    if (std::ranges::any_of(documents, [&](QUuid document) { return trackerBindingsReset(session.document(document)); }))
        m_Tabset->notices.push_back(tr("%1: %2").arg(m_Tabset->current,
                                                     QCoreApplication::translate("MainWindow",
                                                                                 "Tracker export unavailable: the links to this project's "
                                                                                 "Tracker tracks could not be restored. Measurements are "
                                                                                 "unchanged.")));
    if (!problem.isEmpty())
        m_Tabset->problems.push_back(tr("%1: %2").arg(m_Tabset->current, problem));
    if (cancelled)
    {
        m_Tabset->problems.push_back(tr("Opening canceled; the remaining tabset files were not opened."));
        m_Tabset->files.clear();
    }
    QTimer::singleShot(0, this, &WorkspaceWindow::continueTabset);
}

void WorkspaceWindow::rememberExports(MainWindow& editor, QUuid source)
{
    editor.setTrackerExported(
        [this, source](const MainWindow::ExportedTracker& exported)
        {
            if (const auto before = m_Exported.constFind(source); before != m_Exported.cend())
                m_OlderExports[source].insert(before->path);
            // The file has only this project now.
            m_Exported.removeIf([&](const auto& other) { return other.value().path == exported.path; });
            m_Exported.insert(source, exported);
        });
}

QString WorkspaceWindow::lastExport(QUuid source) const
{
    const auto found = m_Exported.constFind(source);
    return found != m_Exported.cend() && QFileInfo::exists(found->path) ? localProjectPath(found->path) : QString{};
}

QHash<QUuid, std::uint64_t> WorkspaceWindow::sourceRevisions(QUuid source)
{
    QHash<QUuid, std::uint64_t> revisions;
    auto& session = m_Context->session();
    for (const auto document : session.sourceDocuments(source))
        revisions.insert(document, session.history(document).revision());
    return revisions;
}

std::optional<QString> WorkspaceWindow::tabsetReference(QUuid source, QStringList& problems, QStringList& notices, bool& cancelled)
{
    auto& session = m_Context->session();
    const auto name = QFileInfo(session.sourcePath(source)).fileName();
    const auto exported = [&]
    {
        return lastExport(source);
    };
    const auto standard = [&]
    {
        // The last file that Save Tracker project… wrote is newer than the opened one.
        if (auto file = exported(); !file.isEmpty())
            return file;
        // A .zip experiment is never a save target, but until it is saved as a .trz Tracker lists the .zip itself, the
        // archive its tabs were opened from (TrackerPanel.openedFromPath, #224).
        const auto& saved = session.standardSavePath(source);
        return localProjectPath(saved.isEmpty() && isTrackerZipPath(session.sourcePath(source)) ? session.sourcePath(source) : saved);
    };
    // A project that has lost data has no Tracker file and can never get one (DamagedProjectExportError). Its protected
    // original is not a save path either, so it must not reach the raw-media rule below: its .motrack is no video.
    if (std::ranges::any_of(session.sourceDocuments(source), [&](QUuid document) { return hasDamage(session.document(document)); }))
    {
        problems.push_back(tr("%1: some of its saved data was lost or may have been changed, so it cannot be saved as a Tracker "
                              "project and cannot be included.")
                               .arg(name));
        return std::nullopt;
    }
    if (!session.nativeSavePath(source).isEmpty() || !standard().isEmpty())
    {
        if (standard().isEmpty())
        {
            const auto documents = session.sourceDocuments(source);
            // B1 reset this native file's stale links to its Tracker source, so Save Tracker project… is refused.
            if (std::ranges::any_of(documents, [&](QUuid document) { return trackerBindingsReset(session.document(document)); }))
                problems.push_back(tr("%1: its links to the original Tracker tracks could not be restored, so it cannot be saved as "
                                      "a Tracker project. Open the original Tracker file again to include it.")
                                       .arg(name));
            else
                problems.push_back(tr("%1: saved only as a MoTrack project. Use Save Tracker project… to include it.").arg(name));
            return std::nullopt;
        }
        // The .motrack file can be saved while the Tracker file has older work (#469).
        const auto changed = [&]
        {
            if (!exported().isEmpty())
                return m_Exported.value(source).revisions != sourceRevisions(source);
            return std::ranges::any_of(session.sourceDocuments(source),
                                       [&](QUuid document) { return session.history(document).isModified(SaveTarget::Tracker); });
        };
        if (changed())
        {
            const bool update = !exported().isEmpty() && m_Exported.value(source).forTabset;
            const auto answer = askQuestion(this,
                                            tr("Save tabset"),
                                            (update ? tr("%1 does not have your latest changes. Update it for the tabset? Otherwise the "
                                                         "tabset lists it without those changes.")
                                                    : tr("%1 does not have your latest changes. Save a new Tracker file for the tabset? "
                                                         "Otherwise the tabset lists the file without those changes."))
                                                .arg(QFileInfo(standard()).fileName()),
                                            QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel,
                                            QMessageBox::Yes,
                                            "workspaceTabsetSaveQuestion");
            if (answer == QMessageBox::Cancel)
            {
                cancelled = true;
                return std::nullopt;
            }
            if (answer != QMessageBox::Yes)
            {
                // As Tracker lists every tab that has a file, the file is listed as it was last saved.
                notices.push_back(tr("%1: listed without your latest changes.").arg(QFileInfo(standard()).fileName()));
                return standard();
            }
            // Like Tracker, a failed or canceled component save abandons the whole tabset.
            if (!withEditor(source,
                            [again = update ? exported() : QString{}](MainWindow& editor) { return editor.exportTrackerFile(again); }) ||
                changed())
            {
                cancelled = true;
                return std::nullopt;
            }
            if (const auto written = m_Exported.find(source); written != m_Exported.end())
                written->forTabset = true;
        }
        return standard();
    }
    // A MoTrack project without a save path is never media, whatever left its paths empty.
    if (session.sourcePath(source).endsWith(".motrack", Qt::CaseInsensitive))
    {
        problems.push_back(tr("%1: saved only as a MoTrack project. Use Save Tracker project… to include it.").arg(name));
        return std::nullopt;
    }
    // Raw media: Tracker records an unchanged video's own path. A sequence needs a saved project instead.
    if (session.isModified(source))
    {
        problems.push_back(tr("%1: changed media must be saved as a Tracker project before it can be included.").arg(name));
        return std::nullopt;
    }
    const auto documents = session.sourceDocuments(source);
    if (documents.size() != 1 || session.document(documents.front()).project.media().references.size() != 1)
    {
        problems.push_back(tr("%1: image sequences must be saved as a Tracker project before they can be included.").arg(name));
        return std::nullopt;
    }
    return localProjectPath(session.sourcePath(source));
}

QStringList WorkspaceWindow::sourceLocalFiles(QUuid source) const
{
    const auto& session = m_Context->session();
    QStringList files;
    auto paths = QStringList{session.sourcePath(source), session.standardSavePath(source), session.nativeSavePath(source)};
    paths.append(m_OlderExports.value(source).values());
    if (const auto exported = m_Exported.constFind(source); exported != m_Exported.cend())
        paths.push_back(exported->path);
    for (const auto& path : std::as_const(paths))
        if (auto local = localProjectPath(path); !local.isEmpty())
            files.push_back(std::move(local));
    return files;
}

bool WorkspaceWindow::saveTabset(const QString& path)
{
    if (m_Busy)
        return false;
    // A tabset that is still opening would be saved, possibly over itself, with only the files opened so far. Any open
    // in progress may turn out to be such a tabset.
    const auto waitForOpening = tr("Wait until every file has finished opening before saving a tabset.");
    if (tabsetOpening())
    {
        statusBar()->showMessage(waitForOpening);
        return false;
    }
    setBusy(true);
    refreshLabels();
    bool alive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
    const auto context = m_Context;
    auto& session = context->session();
    const auto offered = m_LastTabset; // Before any prompt, during which another tabset could start opening.
    const auto finish = [&](const QString& message)
    {
        setBusy(false);
        refreshLabels();
        if (!message.isEmpty())
            statusBar()->showMessage(message);
    };
    // Tracker lists tabs in order; hidden-only sources follow in workspace order.
    std::vector<QUuid> ordered;
    for (const auto document : session.tabs())
        if (const auto source = session.sourceId(document); std::ranges::find(ordered, source) == ordered.end())
            ordered.push_back(source);
    for (const auto source : session.sources())
        if (std::ranges::find(ordered, source) == ordered.end())
            ordered.push_back(source);
    QStringList problems;
    QStringList notices;
    std::vector<std::pair<QUuid, QString>> references;
    QHash<QUuid, QHash<QUuid, std::uint64_t>> listedRevisions;
    for (const auto source : ordered)
    {
        bool cancelled = false;
        auto file = tabsetReference(source, problems, notices, cancelled);
        if (!alive)
            return false;
        if (cancelled)
        {
            finish(tr("Tabset not saved."));
            return false;
        }
        // The prompts and saves above run nested event loops in which an open can begin.
        if (tabsetOpening())
        {
            finish(waitForOpening);
            return false;
        }
        if (file && !file->isEmpty())
        {
            listedRevisions.insert(source, sourceRevisions(source));
            references.emplace_back(source, std::move(*file));
        }
    }
    if (references.empty())
    {
        finish(tr("No open project has a saved Tracker file or unchanged video to include in a tabset."));
        if (!problems.isEmpty())
            showProblems(this, tr("No tabset was saved."), problems, "workspaceTabsetProblems");
        return false;
    }
    auto destination = path;
    if (destination.isEmpty())
    {
        // The default suffix is applied before the dialog's overwrite confirmation sees the filename.
        auto* dialog = new QFileDialog(this, tr("Save tabset"), {}, tr("Tracker tabsets (*.trk)"));
        dialog->setObjectName("workspaceTabsetSaveDialog");
        dialog->setAcceptMode(QFileDialog::AcceptSave);
        dialog->setDefaultSuffix("trk");
        // Offer the tabset opened last, so an edited set is saved back over the file it came from.
        if (!offered.isEmpty())
            dialog->selectFile(offered);
        bool dialogAlive = true;
        connect(dialog, &QObject::destroyed, &lifetime, [&] { dialogAlive = false; });
        const bool accepted = dialog->exec() == QDialog::Accepted;
        if (!alive)
            return false;
        if (dialogAlive)
        {
            if (accepted && !dialog->selectedFiles().isEmpty())
                destination = dialog->selectedFiles().front();
            delete dialog;
        }
        if (destination.isEmpty())
        {
            finish({});
            return false;
        }
        if (tabsetOpening())
        {
            finish(waitForOpening);
            return false;
        }
    }
    // As Tracker does, a tabset always ends in .trk, so that it reopens as one. A different existing file is not
    // replaced without being chosen.
    if (const auto tracker = trackerTabsetPath(destination); tracker != destination)
    {
        if (QFileInfo::exists(tracker))
        {
            finish(tr("Tabsets end in .trk, and %1 already exists. Choose it to replace it.").arg(QFileInfo(tracker).fileName()));
            return false;
        }
        destination = tracker;
    }
    const auto physical = localProjectPath(destination);
    if (physical.isEmpty())
    {
        finish(tr("The tabset folder is unavailable."));
        return false;
    }
    const auto name = QFileInfo(physical).fileName();
    // Never replace an experiment, companion or media file that belongs to an open source.
    for (const auto source : session.sources())
    {
        auto owned = sourceLocalFiles(source);
        // A `.motrack` beside the Tracker file can hold its newer work.
        if (const auto standard = localProjectPath(session.standardSavePath(source)); !standard.isEmpty())
            owned.push_back(QFileInfo(standard).dir().filePath(QFileInfo(standard).completeBaseName() + ".motrack"));
        if (std::ranges::any_of(owned, [&](const QString& file) { return !file.isEmpty() && sameLocalFile(file, physical); }))
        {
            finish(tr("%1 belongs to an open project. Choose another tabset filename.").arg(name));
            return false;
        }
    }
    // Edits made after the answer about a file would otherwise be missing from it without a word.
    const auto sources = session.sources();
    if (std::ranges::any_of(references,
                            [&](const auto& reference)
                            {
                                return std::ranges::find(sources, reference.first) == sources.end() ||
                                       listedRevisions.value(reference.first) != sourceRevisions(reference.first);
                            }))
    {
        finish(tr("A project changed while the tabset was being prepared. Save the tabset again."));
        return false;
    }
    std::vector<QString> files;
    files.reserve(references.size());
    for (const auto& [source, file] : references)
        files.push_back(file);
    // A tabset that lists the opened Tracker file, or an earlier copy, gets the newer one in its place.
    std::vector<TabsetReplacement> replaced;
    for (const auto& [source, file] : references)
    {
        auto older = m_OlderExports.value(source);
        older.insert(session.sourcePath(source));
        older.insert(session.standardSavePath(source));
        for (const auto& path : std::as_const(older))
            if (const auto local = localProjectPath(path); !local.isEmpty() && !sameLocalFile(local, file))
                replaced.push_back({.older = tabsetIdentityKey(local), .file = file});
    }
    std::vector<TabsetFileKeys> closed;
    closed.reserve(m_ClosedFiles.size());
    for (const auto& [name, identity] : m_ClosedFiles.asKeyValueRange())
        closed.push_back({.name = name, .identity = identity});
    const auto workingDirectory = QDir::currentPath();
    // Reading the existing tabset (up to 32 MiB), resolving its entries and writing run on the save worker. As for a
    // project save, the window keeps painting while user input waits.
    statusBar()->showMessage(tr("Saving tabset %1…").arg(name));
    QEventLoop loop;
    QFutureWatcher<TabsetSave> watcher;
    connect(&watcher, &QFutureWatcher<TabsetSave>::finished, &loop, &QEventLoop::quit);
    connect(this, &QObject::destroyed, &loop, &QEventLoop::quit);
    // One immutable job, so that copying the task cannot throw.
    struct Job
    {
        QString path;
        std::vector<QString> files;
        QString workingDirectory;
        std::vector<TabsetFileKeys> closed;
        std::vector<TabsetReplacement> replaced;
    };
    const auto job = std::make_shared<const Job>(Job{.path = physical,
                                                     .files = std::move(files),
                                                     .workingDirectory = workingDirectory,
                                                     .closed = std::move(closed),
                                                     .replaced = std::move(replaced)});
    watcher.setFuture(QtConcurrent::run(&context->services()->savePool(),
                                        [job]
                                        {
                                            TabsetSave result;
                                            try
                                            {
                                                result = saveTrackerTabsetFiles(
                                                    job->path, job->files, job->workingDirectory, job->closed, job->replaced);
                                            }
                                            catch (...)
                                            {
                                                // Nothing that allocates here: the worker must not throw.
                                                result = TabsetSave{};
                                            }
                                            return result;
                                        }));
    loop.exec(QEventLoop::ExcludeUserInputEvents);
    if (!alive)
        return false;
    const auto result = watcher.result();
    switch (result.status)
    {
    case TabsetSave::Status::NotTabset:
        finish(tr("%1 exists and is not a tabset. Choose another filename so it is not replaced.").arg(name));
        return false;
    case TabsetSave::Status::Unreadable:
        finish(tr("%1 is a tabset that MoTrack cannot read (%2). Choose another filename so it is not replaced.")
                   .arg(name, QString::fromStdString(result.diagnostic)));
        return false;
    case TabsetSave::Status::Failed:
        finish(result.refusal              ? LostDataText::refusedDestination(*result.refusal, job->path)
               : result.diagnostic.empty() ? tr("Tabset not saved.")
                                           : tr("Could not save the tabset: %1").arg(QString::fromStdString(result.diagnostic)));
        return false;
    case TabsetSave::Status::Saved:
        break;
    }
    const auto listed = [](const TabsetEntry& entry)
    {
        return QString::fromStdString(entry.relative);
    };
    for (const auto& entry : result.changes.unopened)
        notices.push_back(tr("%1: not open, so the tabset still lists it as before.").arg(listed(entry)));
    for (const auto& entry : result.changes.closed)
        notices.push_back(tr("%1: closed, so the tabset no longer lists it.").arg(listed(entry)));
    for (const auto& entry : result.changes.repeated)
        notices.push_back(tr("%1: listed more than once, so one of its entries was removed.").arg(listed(entry)));
    finish(tr("Saved tabset %1.").arg(name));
    if (!problems.isEmpty() || !notices.isEmpty())
        showProblems(this,
                     problems.isEmpty() ? tr("Saved tabset %1, with notes.").arg(name)
                                        : tr("Some projects were not included in %1.").arg(name),
                     problems + notices,
                     "workspaceTabsetProblems");
    return true;
}

void WorkspaceWindow::openFiles(RequestedFiles requested)
{
    constexpr qsizetype MAX_REQUESTED_FILES = 256;
    // Assign rather than emplace: libstdc++ checks the nested type's default construction while this class is
    // still incomplete, when its default member initializers are not yet usable.
    if (!m_Requested)
        m_Requested = RequestedBatch{};
    auto& batch = *m_Requested;
    for (const auto& link : requested.remote)
        batch.problems.push_back(tr("%1 is not a local file. Download it, then open the downloaded copy.").arg(link));
    for (auto& file : requested.files)
    {
        if (batch.accepted == MAX_REQUESTED_FILES)
        {
            batch.problems.push_back(tr(
                "Only %n files can be requested at a time; the others were not opened.", nullptr, static_cast<int>(MAX_REQUESTED_FILES)));
            ++batch.accepted;
        }
        if (batch.accepted > MAX_REQUESTED_FILES)
            continue;
        batch.files.push_back({.path = std::move(file), .chosen = std::nullopt, .id = {}});
        ++batch.accepted;
    }
    refreshLabels(); // Save tabset waits until requested files, which may include a tabset, have opened.
    // Start after the caller returns: a drop or file-open event finishes before any summary is shown.
    QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

void WorkspaceWindow::openChosenFile(const QString& path, LaunchFileKind entry)
{
    // The same queue as requested files: its check runs on the request worker and it waits for prompts, tabsets and a
    // free slot. Edits in two copies of one file would compete: the later save is refused (#255).
    if (!m_Requested)
        m_Requested = RequestedBatch{};
    const auto id = QUuid::createUuid();
    m_Requested->files.push_back({.path = path, .chosen = entry, .id = id});
    // Shown at once: the check may wait for an unresponsive share or for files queued before it, and Cancel selected
    // open drops it meanwhile. Opening replaces it with the open's own entry.
    const auto name = QFileInfo(path).fileName();
    auto* item = new QListWidgetItem(tr("Checking %1…").arg(name), m_Pending);
    item->setData(Qt::UserRole, id);
    item->setData(Qt::UserRole + 1, name);
    m_Chosen.insert(id, item);
    m_Pending->setCurrentItem(item);
    m_Pending->show();
    refreshLabels(); // Save tabset waits for it too, since a chosen project may be a tabset.
    QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

void WorkspaceWindow::releaseChosenItem(const QueuedFile& file)
{
    if (file.id.isNull())
        return;
    delete m_Chosen.take(file.id);
    m_Pending->setVisible(m_Pending->count() > 0);
}

void WorkspaceWindow::cancelChosenFile(QUuid id)
{
    if (m_Requested)
    {
        auto& batch = *m_Requested;
        const auto matches = [id](const QueuedFile& file)
        {
            return file.id == id;
        };
        batch.files.removeIf(matches);
        // A checked file no longer counts as requested: it did not open.
        if (batch.ready && matches(*batch.ready))
        {
            batch.started.removeOne(batch.ready->path);
            batch.ready.reset();
        }
        if (batch.select && matches(batch.select->second))
        {
            batch.started.removeOne(batch.select->second.path);
            batch.select.reset();
        }
        if (batch.choice && matches(batch.choice->first))
        {
            batch.started.removeOne(batch.choice->first.path);
            batch.choice.reset();
            if (auto* question = m_CompanionQuestion.data())
            {
                m_CompanionQuestion.clear();
                question->close();
            }
        }
        // The batch goes on; the worker's late answer no longer matches its check and is ignored.
        if (batch.check != 0 && matches(m_CheckedFile))
            batch.check = 0;
    }
    delete m_Chosen.take(id);
    m_Pending->setVisible(m_Pending->count() > 0);
    statusBar()->showMessage(tr("Opening canceled."));
    refreshLabels();
    QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

void WorkspaceWindow::continueRequestedFiles()
{
    // Hold while a modal prompt runs its nested event loop (setBusy resumes), or while a check or open runs.
    if (!m_Requested || m_Busy || m_Requested->check != 0 || m_Requested->request)
        return;
    auto& batch = *m_Requested;
    // A tabset's files open first, in its place, whether it was requested or opened from the menu; continueTabset
    // resumes the batch when it finishes. The tabset may open a file this batch already checked, so check it again.
    if (m_Tabset || !m_ExpandedTabsets.empty() || m_TabsetPrompting)
    {
        if (batch.ready)
        {
            auto file = std::move(*batch.ready);
            batch.ready.reset();
            batch.started.removeOne(file.path);
            batch.files.prepend(std::move(file));
        }
        if (batch.choice && !m_CompanionQuestion)
        {
            auto file = std::move(batch.choice->first);
            batch.choice.reset();
            batch.started.removeOne(file.path);
            batch.files.prepend(std::move(file));
        }
        return;
    }
    if (batch.choice)
    {
        if (!m_CompanionQuestion)
            askAboutCompanion(batch.choice->first.path, batch.choice->second);
        return;
    }
    if (batch.select)
    {
        auto [source, file] = std::move(*batch.select);
        batch.select.reset();
        auto& session = m_Context->session();
        const auto sources = session.sources();
        if (std::ranges::find(sources, source) != sources.end() && !session.sourceDocuments(source).empty())
        {
            // Its tab is selected, and a hidden view is shown again.
            const auto documents = session.sourceDocuments(source);
            const auto visible = std::ranges::find_if(documents, [this](QUuid document) { return m_Pages.contains(document); });
            (void)showDocument(visible != documents.end() ? *visible : documents.front());
            statusBar()->showMessage(tr("%1 is already open.").arg(QFileInfo(file.path).fileName()));
            releaseChosenItem(file);
        }
        else
            batch.ready = std::move(file); // Released since the worker looked; open it again.
    }
    if (batch.ready)
    {
        // Otherwise Open images or a camera recording holds both slots; their completion resumes the batch.
        if (m_Context->canOpen())
        {
            auto file = std::move(*batch.ready);
            batch.ready.reset();
            startRequestedOpen(batch, file);
        }
        return;
    }
    if (!batch.files.isEmpty())
    {
        checkNextRequestedFile(batch);
        return;
    }
    auto finished = std::move(batch);
    m_Requested.reset();
    refreshLabels();
    if (const auto all = finished.problems + finished.notices; !all.isEmpty() && isVisible())
    {
        constexpr qsizetype MAX_LISTED = 20;
        auto listed = all.first(std::min(all.size(), MAX_LISTED));
        if (const auto more = static_cast<int>(all.size() - MAX_LISTED); more > 0)
            listed.push_back(tr("…and %n more problem(s).", nullptr, more));
        // Window-modal without a nested event loop: later requests and completions continue independently.
        auto* box = new QMessageBox(QMessageBox::Warning,
                                    tr("Open files"),
                                    finished.problems.isEmpty() ? tr("Some requested files opened with limits.")
                                                                : tr("Some requested files could not be opened, or opened with limits."),
                                    QMessageBox::Ok,
                                    this);
        box->setTextFormat(Qt::PlainText);
        box->setObjectName("workspaceRequestedFileProblems");
        box->setInformativeText(listed.join('\n'));
        box->setAttribute(Qt::WA_DeleteOnClose);
        box->open();
    }
    Q_EMIT filesOpened(finished.problems, finished.notices);
}

QList<std::pair<QUuid, QString>> WorkspaceWindow::openSourceFiles() const
{
    // A source owns the file it was opened from and its save destinations, which Save As and paired saves set.
    QList<std::pair<QUuid, QString>> files;
    const auto& session = m_Context->session();
    for (const auto source : session.sources())
        for (const auto& owned : {session.sourcePath(source), session.nativeSavePath(source), session.standardSavePath(source)})
            if (!owned.isEmpty())
                files.emplace_back(source, owned);
    return files;
}

void WorkspaceWindow::checkNextRequestedFile(RequestedBatch& batch)
{
    auto file = batch.files.takeFirst();
    batch.current = QFileInfo(file.path).fileName();
    batch.chosen = file.chosen.has_value();
    auto sources = openSourceFiles();
    // A file chosen again in the menu is compared with the open sources only: it is selected if it is open, and tried
    // again if an earlier attempt failed. Nothing else of the batch is opening while it is checked.
    auto earlier = batch.chosen ? QStringList{} : batch.started;
    batch.check = ++m_LastCheck;
    m_CheckedFile = file;
    // A sleeping network share can block any file query, so the worker answers and the window acts on it. Watching
    // the new check stops delivery of a stale one, such as a check that was still running when its batch stopped.
    try
    {
        m_Checks.setFuture(QtConcurrent::run(&m_Context->services()->requestPool(),
                                             [path = std::move(file.path), sources = std::move(sources), earlier = std::move(earlier)]
                                             { return checkRequestedFile(path, sources, earlier); }));
    }
    catch (...)
    {
        batch.check = 0; // Nothing will answer this check, so the batch must not wait for it.
        throw;
    }
}

void WorkspaceWindow::applyRequestedFileCheck(std::uint64_t check, const QueuedFile& file, const RequestedFileCheck& result)
{
    if (!m_Requested || m_Requested->check != check)
        return; // The batch was stopped or has finished; never act on its stale answer.
    auto& batch = *m_Requested;
    batch.check = 0;
    const auto shown = QDir::toNativeSeparators(file.path);
    // A file chosen in the menu reports in the status bar, as menu opens always have.
    const auto report = [&](const QString& problem)
    {
        if (file.chosen)
            statusBar()->showMessage(problem);
        else
            batch.problems.push_back(problem);
    };
    switch (result.state)
    {
    case RequestedFileState::Missing:
        report(tr("%1 was not found.").arg(shown));
        releaseChosenItem(file);
        break;
    case RequestedFileState::Folder:
        report(tr("%1 is a folder. Use Open images… to choose its images.").arg(shown));
        releaseChosenItem(file);
        break;
    case RequestedFileState::Repeated:
        releaseChosenItem(file);
        break;
    case RequestedFileState::AlreadyOpen:
        // Edits in two copies of one file would compete: the later save is refused (#255).
        batch.started.push_back(file.path);
        batch.select = std::pair(result.source, file);
        break;
    case RequestedFileState::Open:
        batch.started.push_back(file.path);
        if (m_AskAboutCompanions && !result.companion.isEmpty() && (!file.chosen || *file.chosen == LaunchFileKind::Project))
            batch.choice = std::pair(file, result.companion);
        else
            batch.ready = file;
        break;
    }
    continueRequestedFiles();
    if (m_Tabset)
        QTimer::singleShot(0, this, &WorkspaceWindow::continueTabset);
}

void WorkspaceWindow::setCompanionQuestion(bool ask)
{
    m_AskAboutCompanions = ask;
}

void WorkspaceWindow::askAboutCompanion(const QString& path, const QString& companion)
{
    const auto native = QFileInfo(companion).fileName();
    const auto tracker = QFileInfo(path).fileName();
    // Window-modal without a nested event loop, like the summary of a batch.
    auto* question =
        new QMessageBox(QMessageBox::Question,
                        tr("Open project"),
                        tr("%1 is next to this Tracker file and may have newer work. Which one do you want to open?").arg(native),
                        QMessageBox::Cancel,
                        this);
    question->setObjectName("companionQuestion");
    question->setTextFormat(Qt::PlainText);
    question->setAttribute(Qt::WA_DeleteOnClose);
    // An ampersand in a file name is not a shortcut.
    const auto label = [](QString name)
    {
        return tr("Open %1").arg(name.replace('&', "&&"));
    };
    auto* openNative = question->addButton(label(native), QMessageBox::AcceptRole);
    openNative->setObjectName("openCompanion");
    question->addButton(label(tracker), QMessageBox::AcceptRole)->setObjectName("openTrackerFile");
    question->setDefaultButton(openNative);
    question->setEscapeButton(QMessageBox::Cancel);
    connect(question, &QDialog::finished, this, [this, question] { applyCompanionAnswer(question); });
    m_CompanionQuestion = question;
    question->open();
}

void WorkspaceWindow::applyCompanionAnswer(QMessageBox* question)
{
    if (m_CompanionQuestion != question)
        return; // Closing the window has already answered it.
    m_CompanionQuestion.clear();
    if (!m_Requested || !m_Requested->choice)
        return;
    auto& batch = *m_Requested;
    auto [file, companion] = std::move(*batch.choice);
    batch.choice.reset();
    const auto* clicked = question->clickedButton();
    const auto answer = clicked ? clicked->objectName() : QString{};
    if (answer == "openTrackerFile")
        batch.ready = std::move(file);
    else
    {
        batch.started.removeOne(file.path); // It did not open.
        if (answer == "openCompanion")
        {
            // Checked like every other file: it may be open already, or gone since the question was asked.
            file.path = companion;
            batch.files.prepend(std::move(file));
        }
        else
        {
            releaseChosenItem(file);
            statusBar()->showMessage(tr("Opening canceled."));
        }
    }
    QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

void WorkspaceWindow::startRequestedOpen(RequestedBatch& batch, const QueuedFile& file)
{
    releaseChosenItem(file); // The open's own entry replaces it.
    const auto& path = file.path;
    std::optional<QUuid> request;
    // A file chosen in the menu opens through the entry point the user chose, whatever its suffix.
    switch (file.chosen ? *file.chosen : launchFileKind(path))
    {
    case LaunchFileKind::Project:
        request = m_Context->openProject(path);
        break;
    case LaunchFileKind::Image:
        request = m_Context->openImages({path}, 0.0);
        break;
    case LaunchFileKind::Movie:
        request = m_Context->openMovie(path);
        break;
    }
    batch.current = QFileInfo(path).fileName();
    batch.chosen = file.chosen.has_value();
    batch.request = trackOpen(request, batch.current);
}

void WorkspaceWindow::stopRequestedFiles()
{
    if (!m_Requested)
        return;
    auto& batch = *m_Requested;
    const auto stopped = batch.files.size() + (batch.ready ? 1 : 0) + (batch.choice ? 1 : 0) + (batch.check != 0 ? 1 : 0);
    for (const auto& file : std::as_const(batch.files))
        releaseChosenItem(file);
    for (const auto* waiting : {batch.ready ? &*batch.ready : nullptr,
                                batch.select ? &batch.select->second : nullptr,
                                batch.choice ? &batch.choice->first : nullptr,
                                batch.check != 0 ? &m_CheckedFile : nullptr})
        if (waiting)
            releaseChosenItem(*waiting);
    batch.files.clear();
    batch.ready.reset();
    batch.select.reset();
    batch.choice.reset();
    if (auto* question = m_CompanionQuestion.data())
    {
        m_CompanionQuestion.clear();
        question->close();
    }
    batch.check = 0;
    if (stopped > 0)
        batch.problems.push_back(tr("Closing the window stopped %n requested file(s) from opening.", nullptr, static_cast<int>(stopped)));
    QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

void WorkspaceWindow::setBusy(bool busy)
{
    m_Busy = busy;
    if (!busy && m_Requested)
        QTimer::singleShot(0, this, &WorkspaceWindow::continueRequestedFiles);
}

RequestedFiles WorkspaceWindow::acceptDrag(QDropEvent* event)
{
    auto dropped = event->mimeData() ? droppedFiles(*event->mimeData()) : RequestedFiles{};
    const auto action = safeDropAction(event->possibleActions());
    if (action == Qt::IgnoreAction || dropped.files.isEmpty())
    {
        event->ignore();
        dropped.files.clear();
        return dropped;
    }
    event->setDropAction(action);
    event->accept();
    return dropped;
}

void WorkspaceWindow::dragEnterEvent(QDragEnterEvent* event)
{
    const auto dropped = acceptDrag(event);
    if (dropped.files.isEmpty())
    {
        if (!dropped.remote.isEmpty())
            statusBar()->showMessage(tr("Only local files can be dropped here. Download a linked file first."));
        return;
    }
    auto text = tr("Drop to open %n file(s)", nullptr, static_cast<int>(dropped.files.size()));
    if (!dropped.remote.isEmpty())
        text += '\n' + tr("%n link(s) to files that are not local will be skipped.", nullptr, static_cast<int>(dropped.remote.size()));
    // Follow the current palette, including a theme change since the last drag.
    const auto accent = palette().color(QPalette::Highlight);
    auto fill = palette().color(QPalette::Base);
    fill.setAlpha(230);
    m_DropOverlay->setStyleSheet(QStringLiteral("QLabel#workspaceDropOverlay { border: 3px dashed %1; border-radius: 12px; "
                                                "background-color: rgba(%2, %3, %4, %5); padding: 24px; }")
                                     .arg(accent.name())
                                     .arg(fill.red())
                                     .arg(fill.green())
                                     .arg(fill.blue())
                                     .arg(fill.alpha()));
    auto overlayFont = font();
    if (overlayFont.pointSizeF() > 0)
        overlayFont.setPointSizeF(overlayFont.pointSizeF() * 1.4);
    m_DropOverlay->setFont(overlayFont);
    m_DropOverlay->setText(text);
    m_DropOverlay->setGeometry(centralWidget()->rect().adjusted(12, 12, -12, -12));
    m_DropOverlay->raise();
    m_DropOverlay->show();
}

void WorkspaceWindow::dragMoveEvent(QDragMoveEvent* event)
{
    // The enter event already examined the data; keep its decision and only refuse a move-only drag.
    if (m_DropOverlay->isVisible() && safeDropAction(event->possibleActions()) != Qt::IgnoreAction)
    {
        event->setDropAction(safeDropAction(event->possibleActions()));
        event->accept();
    }
    else
        event->ignore();
}

void WorkspaceWindow::dragLeaveEvent(QDragLeaveEvent* event)
{
    m_DropOverlay->hide();
    event->accept();
}

void WorkspaceWindow::dropEvent(QDropEvent* event)
{
    m_DropOverlay->hide();
    if (auto dropped = acceptDrag(event); !dropped.files.isEmpty())
        openFiles(std::move(dropped));
}

WorkspaceWindow::ArchiveNotices WorkspaceWindow::reportArchiveLimits(const QList<QUuid>& documents,
                                                                     const QList<UnreadableProject>& unreadable)
{
    if (documents.isEmpty())
        return {};
    ArchiveNotices shown;
    auto& notices = shown.limits;
    if (const auto& archive = m_Context->session().document(documents.front()).archivePayload)
    {
        const auto skipped = static_cast<int>(archive->skippedMembers().size());
        const auto omitted = static_cast<int>(archive->omittedOnSave().size());
        if (skipped > 0)
            notices.push_back(tr("%n archive member(s) with unsafe names were not extracted.", nullptr, skipped));
        if (omitted > 0)
            notices.push_back(tr("Saving this Tracker archive omits %n duplicate copy(ies) among them.", nullptr, omitted));
        if (skipped > omitted)
            notices.push_back(tr("Saved archives keep the other %n unchanged; their names may show the author's folder or user names.",
                                 nullptr,
                                 skipped - omitted));
    }
    // Tracker shows no mark for a step saved without a finite position either (#229).
    std::size_t ignored = 0;
    for (const auto document : documents)
        ignored += model::ignoredPointMassSteps(m_Context->session().document(document).project);
    if (ignored > 0)
        notices.push_back(tr("%n saved step(s) without a position were ignored.", nullptr, static_cast<int>(ignored)));
    // Name one project so a large archive cannot flood the status bar; the Experiments menu lists them all.
    if (unreadable.size() == 1)
        shown.unreadable = tr("Could not read the Tracker project %1; see the Experiments menu.").arg(unreadable.front().member);
    else if (unreadable.size() > 1)
        shown.unreadable = tr("Could not read %1 and %n other Tracker project(s); see the Experiments menu.",
                              nullptr,
                              static_cast<int>(unreadable.size() - 1))
                               .arg(unreadable.front().member);
    auto message = notices;
    if (!shown.unreadable.isEmpty())
        message.push_back(shown.unreadable);
    if (!message.isEmpty())
        statusBar()->showMessage(message.join(' '));
    return shown;
}

std::optional<QUuid> WorkspaceWindow::currentDocument() const
{
    const auto document = m_Pages.key(m_Tabs->currentWidget());
    return document.isNull() ? std::nullopt : std::optional(document);
}

QString WorkspaceWindow::projectName(QUuid source) const
{
    const auto& session = m_Context->session();
    const auto& saved = session.nativeSavePath(source);
    return QFileInfo(saved.isEmpty() ? session.sourcePath(source) : saved).fileName();
}

QString WorkspaceWindow::documentLabel(QUuid document) const
{
    const auto& session = m_Context->session();
    const auto source = session.sourceId(document);
    const auto name = projectName(source);
    const auto& member = session.document(document).archiveMember;
    return member ? tr("%1 — %2").arg(name, QString::fromStdString(*member)) : name;
}

void WorkspaceWindow::addDocuments(const QList<QUuid>& documents)
{
    const auto selected = m_Context->session().activeDocument();
    {
        const QSignalBlocker block(m_Tabs);
        for (const auto document : documents)
        {
            if (m_Pages.contains(document))
                continue;
            auto* page = new QWidget(m_Tabs);
            m_Pages.insert(document, page);
            const auto index = m_Tabs->addTab(page, literalMnemonicText(documentLabel(document)));
            for (const auto side : {QTabBar::LeftSide, QTabBar::RightSide})
                if (auto* button = m_Tabs->tabBar()->tabButton(index, side))
                    button->setToolTip(tr("Hide view; keep this experiment in the workspace"));
        }
    }
    if (selected && m_Pages.contains(*selected))
        (void)showDocument(*selected);
    refreshMenus();
}

void WorkspaceWindow::createView(QUuid document)
{
    auto* editor = new MainWindow(m_Context, document);
    editor->setParent(m_Tabs, Qt::Widget);
    editor->menuBar()->setNativeMenuBar(false);
    editor->menuBar()->hide();
    auto* file = editor->menuBar()->actions().front()->menu();
    for (const auto* name : {"openProject", "openMovie", "openImages"})
        if (auto* action = editor->findChild<QAction*>(name))
        {
            action->setVisible(false);
            action->setShortcut({});
        }
    file->insertActions(file->actions().front(), m_OpenActions);
    file->addSeparator();
    file->addActions({m_SaveAll, m_SaveTabset, m_Revert, m_HideView, m_CloseSource, m_Quit});
    rememberExports(*editor, m_Context->session().sourceId(document));
    const QSignalBlocker block(m_Tabs);
    auto* placeholder = m_Pages.value(document);
    const auto index = m_Tabs->indexOf(placeholder);
    m_Tabs->removeTab(index);
    delete placeholder;
    m_Pages.insert(document, editor);
    m_Views.insert(document, editor);
    m_Tabs->insertTab(index, editor, literalMnemonicText(documentLabel(document)));
    for (const auto side : {QTabBar::LeftSide, QTabBar::RightSide})
        if (auto* button = m_Tabs->tabBar()->tabButton(index, side))
            button->setToolTip(tr("Hide view; keep this experiment in the workspace"));
    connect(editor,
            &QObject::destroyed,
            this,
            [this, document]
            {
                m_Views.remove(document);
                m_Pages.remove(document);
                QTimer::singleShot(0, this, &WorkspaceWindow::refreshMenus);
            });
}

bool WorkspaceWindow::showDocument(QUuid document)
{
    (void)m_Context->session().document(document);
    if (!m_Pages.contains(document))
        addDocuments({document});
    if (!m_Views.contains(document))
        createView(document);
    m_Tabs->setCurrentWidget(m_Views.value(document));
    m_Context->session().showDocument(document);
    refreshMenus();
    return true;
}

void WorkspaceWindow::removeView(QUuid document, bool activateRemaining)
{
    auto* page = m_Pages.take(document);
    if (!page)
        return;
    m_Views.remove(document);
    menuBar()->clear(); // Drop borrowed actions before destroying their owner.
    {
        const QSignalBlocker block(m_Tabs);
        m_Tabs->removeTab(m_Tabs->indexOf(page));
        delete page;
    }
    m_Context->session().hideDocument(document);
    if (activateRemaining)
        if (const auto active = currentDocument())
            (void)showDocument(*active);
    refreshMenus();
}

bool WorkspaceWindow::hideDocument(QUuid document)
{
    if (m_Busy || !m_Pages.contains(document))
        return false;
    removeView(document);
    statusBar()->showMessage(tr("View hidden. Reopen it from the Experiments menu; its edits are retained."));
    return true;
}

bool WorkspaceWindow::revertDocument(QUuid document)
{
    if (m_Busy)
        return false;
    const auto context = m_Context;
    auto& session = context->session();
    if (!session.canRestoreSavedDocument(document))
    {
        statusBar()->showMessage(tr("Cannot revert while a save is pending or the saved files need recovery or a fresh paired save."));
        return false;
    }
    setBusy(true);
    refreshLabels();
    session.stopActivity(document);
    const auto checkpoint = session.documentCheckpoint(document);
    bool alive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
    const auto answer = askQuestion(
        this,
        tr("Revert experiment?"),
        tr("Discard changes to %1 and restore its last saved or opened state? This clears its undo history.").arg(documentLabel(document)),
        QMessageBox::Discard | QMessageBox::Cancel,
        QMessageBox::Cancel,
        "workspaceRevertQuestion");
    if (!alive)
        return false;
    setBusy(false);
    refreshLabels();
    if (answer != QMessageBox::Discard)
        return false;
    const auto current = session.documentCheckpoint(document);
    if (current.identity != checkpoint.identity || current.revision != checkpoint.revision || !session.canRestoreSavedDocument(document))
    {
        statusBar()->showMessage(tr("The experiment changed during confirmation. Review it before reverting."));
        return false;
    }
    const auto selected = currentDocument();
    const auto position = m_Tabs->indexOf(m_Pages.value(document));
    removeView(document, false);
    const bool restored = session.restoreSavedDocument(document);
    if (position >= 0)
    {
        (void)showDocument(document);
        m_Tabs->tabBar()->moveTab(m_Tabs->indexOf(m_Pages.value(document)), position);
        if (selected && *selected != document)
            (void)showDocument(*selected);
    }
    context->notifySourceChanged(session.sourceId(document));
    refreshLabels();
    if (restored)
        statusBar()->showMessage(tr("Experiment restored. Other experiments retain their edits."));
    return restored;
}

void WorkspaceWindow::refreshMenus()
{
    menuBar()->clear();
    const auto document = currentDocument();
    auto* editor = document ? m_Views.value(*document) : nullptr;
    if (editor)
        menuBar()->addActions(editor->menuBar()->actions());
    else
        menuBar()->addMenu(m_EmptyFileMenu);
    menuBar()->addMenu(m_ExperimentsMenu);
    refreshLabels();
}

void WorkspaceWindow::refreshLabels()
{
    auto& session = m_Context->session();
    for (auto view = m_Pages.cbegin(); view != m_Pages.cend(); ++view)
    {
        const auto source = session.sourceId(view.key());
        const auto index = m_Tabs->indexOf(view.value());
        const auto label = documentLabel(view.key());
        m_Tabs->setTabText(index, literalMnemonicText(session.isModified(source) ? tr("%1 *").arg(label) : label));
        const auto& saved = session.nativeSavePath(source);
        m_Tabs->setTabToolTip(index, plainToolTip(saved.isEmpty() ? session.sourcePath(source) : saved));
    }
    m_Empty->setVisible(m_Tabs->count() == 0);
    m_Tabs->setVisible(m_Tabs->count() > 0);
    m_HideView->setEnabled(!m_Busy && currentDocument().has_value());
    m_Revert->setEnabled(!m_Busy && currentDocument().has_value());
    m_CloseSource->setEnabled(!m_Busy && currentDocument().has_value());
    const auto sources = session.sources();
    m_SaveAll->setEnabled(!m_Busy && !sources.empty());
    m_SaveTabset->setEnabled(!m_Busy && !sources.empty() && !tabsetOpening());
    const auto current = currentDocument();
    setWindowTitle(current ? tr("%1[*] — MoTrack").arg(literalTitleText(documentLabel(*current))) : tr("MoTrack[*]"));
    setWindowModified(std::ranges::any_of(sources, [&session](QUuid source) { return session.isModified(source); }));
}

void WorkspaceWindow::rebuildExperimentsMenu()
{
    m_ExperimentsMenu->clear();
    for (const auto source : m_Context->session().sources())
        for (const auto document : m_Context->session().sourceDocuments(source))
        {
            const auto label = documentLabel(document);
            auto* action =
                m_ExperimentsMenu->addAction(literalMnemonicText(m_Pages.contains(document) ? label : tr("%1 (hidden)").arg(label)));
            action->setData(document);
            action->setCheckable(true);
            action->setChecked(currentDocument() == document);
            connect(action, &QAction::triggered, this, [this, document] { (void)showDocument(document); });
        }
    for (const auto source : m_Context->session().sources())
    {
        const auto name = QFileInfo(m_Context->session().sourcePath(source)).fileName();
        for (const auto& project : m_Unreadable.value(source))
        {
            // Choosing the entry states the reason; the text alone tells keyboard and screen-reader users.
            auto* action = m_ExperimentsMenu->addAction(literalMnemonicText(tr("%1 — %2 (could not be read)").arg(name, project.member)));
            action->setToolTip(plainToolTip(project.reason));
            connect(action,
                    &QAction::triggered,
                    this,
                    [this, project] { statusBar()->showMessage(tr("Could not read %1: %2").arg(project.member, project.reason)); });
        }
    }
}

bool WorkspaceWindow::saveSource(QUuid source)
{
    const auto context = m_Context;
    const auto destinations = saveDestinations(context->session(), source);
    for (const auto other : context->session().sources())
        if (other != source && context->session().isModified(other))
            for (const auto& destination : saveDestinations(context->session(), other))
                if (std::ranges::any_of(destinations, [&](const auto& own) { return sameLocalFile(own, destination); }))
                {
                    statusBar()->showMessage(
                        tr("Two modified projects share %1. Save one to a different filename before saving or closing both.")
                            .arg(destination));
                    return false;
                }
    return withEditor(source, [](MainWindow& editor) { return editor.saveCurrentWorkspace(); });
}

bool WorkspaceWindow::withEditor(QUuid source, const std::function<bool(MainWindow&)>& action)
{
    const auto context = m_Context;
    const auto documents = context->session().sourceDocuments(source);
    if (documents.empty())
        return false;
    const auto selected = context->session().activeDocument().value_or(QUuid{});
    MainWindow* editor = nullptr;
    for (const auto document : documents)
    {
        editor = m_Views.value(document);
        if (editor)
            break;
    }
    if (!editor && m_Pages.contains(documents.front()))
    {
        createView(documents.front());
        editor = m_Views.value(documents.front());
    }
    const bool temporary = !editor;
    if (temporary)
    {
        editor = new MainWindow(context, documents.front());
        editor->setParent(this, Qt::Widget);
        editor->hide();
        rememberExports(*editor, source);
    }
    bool ownerAlive = true;
    bool editorAlive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { ownerAlive = false; });
    connect(editor, &QObject::destroyed, &lifetime, [&] { editorAlive = false; });
    const bool saved = action(*editor);
    const auto diagnostic = editorAlive ? editor->statusBar()->currentMessage() : QString{};
    if (temporary && editorAlive)
        delete editor;
    if (!ownerAlive)
        return false;
    if (!selected.isNull() && std::ranges::find(context->session().tabs(), selected) != context->session().tabs().end())
        context->session().showDocument(selected);
    // A temporary editor for hidden experiments is gone now; carry its result (such as omitted archive
    // members) to this window either way.
    if (!saved)
        statusBar()->showMessage(tr("Save canceled or failed: %1").arg(diagnostic));
    else if (!diagnostic.isEmpty())
        statusBar()->showMessage(diagnostic);
    refreshLabels();
    return saved;
}

bool WorkspaceWindow::saveAll()
{
    if (m_Busy)
        return false;
    // Text typed in an inspector belongs to its document's changes, before anything decides what to save.
    for (auto* view : std::as_const(m_Views))
        view->commitTypedInput();
    setBusy(true);
    refreshLabels();
    bool alive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
    const auto context = m_Context;
    const auto sources = context->session().sources();
    bool saved = true;
    for (const auto source : sources)
        if (context->session().isModified(source))
        {
            saved = saveSource(source);
            if (!alive)
                return false;
            if (!saved)
                break;
        }
    setBusy(false);
    refreshLabels();
    return saved;
}

std::optional<WorkspaceDiscard> WorkspaceWindow::confirmSourceClose(QUuid source)
{
    if (!m_Context->session().isModified(source))
        return WorkspaceDiscard::RejectModified;
    const auto name = projectName(source);
    const auto choice =
        askQuestion(this,
                    tr("Close project?"),
                    tr("Save changes to %1? This includes every experiment in the project, including hidden views.").arg(name),
                    QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel,
                    QMessageBox::Save,
                    "workspaceCloseQuestion");
    if (choice == QMessageBox::Discard)
        return WorkspaceDiscard::Confirmed;
    if (choice == QMessageBox::Save && saveSource(source))
        return WorkspaceDiscard::RejectModified;
    return std::nullopt;
}

bool WorkspaceWindow::releaseSource(QUuid source, WorkspaceDiscard discard)
{
    if (m_Context->session().hasPendingOperations(source) ||
        (discard == WorkspaceDiscard::RejectModified && m_Context->session().isModified(source)))
        return false;
    for (const auto document : m_Context->session().sourceDocuments(source))
        removeView(document, false);
    // Taken while the files are still those the source opened and saved: a later file may get one's id.
    std::vector<TabsetFileKeys> closing;
    for (const auto& file : sourceLocalFiles(source))
        closing.push_back(tabsetFileKeys(file));
    const bool released = m_Context->session().releaseSource(source, discard);
    if (released)
    {
        m_Unreadable.remove(source);
        m_Exported.remove(source);
        m_OlderExports.remove(source);
        // Saving over a tabset drops the entries of files the user closed, and keeps those that did not open.
        for (const auto& keys : closing)
            m_ClosedFiles.insert(keys.name, keys.identity);
    }
    if (const auto active = currentDocument())
        (void)showDocument(*active);
    refreshMenus();
    return released;
}

bool WorkspaceWindow::closeSource(QUuid source)
{
    if (m_Busy || m_Context->session().hasPendingOperations(source))
        return false;
    setBusy(true);
    for (const auto document : m_Context->session().sourceDocuments(source))
        m_Context->session().stopActivity(document);
    bool alive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
    const auto discard = confirmSourceClose(source);
    if (!alive)
        return false;
    const bool closed = discard && releaseSource(source, *discard);
    setBusy(false);
    refreshLabels();
    return closed;
}

void WorkspaceWindow::closeEvent(QCloseEvent* event)
{
    event->ignore();
    if (m_Busy)
        return;
    // Requested files must not start opens while the close prompts run, even if the close is then canceled.
    // Requests arriving during the prompts wait (busy) and are stopped too if the close goes ahead.
    stopRequestedFiles();
    // Queued tabset work must not start new opens while the close prompts run, even if the close is then canceled.
    m_ExpandedTabsets.clear();
    if (m_Tabset && !m_Tabset->files.isEmpty())
    {
        m_Tabset->files.clear();
        m_Tabset->problems.push_back(tr("Closing the window stopped the remaining tabset files."));
    }
    if (m_Capture && (m_Capture->hasUnsavedRecording() || m_Capture->state() == CaptureDialog::State::Saving))
    {
        // A camera recording that is not saved yet is asked about first. Keeping it cancels this close:
        // the clip is saved and opened as an experiment, which the user then sees.
        setBusy(true);
        bool alive = true;
        QObject lifetime;
        connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
        const bool close = m_Capture->confirmClose();
        if (!alive)
            return;
        setBusy(false);
        if (!close)
        {
            using enum CaptureDialog::State;
            if (m_Capture && (m_Capture->state() == Finishing || m_Capture->state() == Saving))
                statusBar()->showMessage(tr("The camera recording is kept: it opens as a new experiment once it is saved."));
            return;
        }
    }
    for (auto request = m_Opening.cbegin(); request != m_Opening.cend(); ++request)
        (void)m_Context->cancelOpen(request.key());
    const auto context = m_Context;
    const auto sources = context->session().sources();
    if (std::ranges::any_of(sources, [&](QUuid source) { return context->session().hasPendingOperations(source); }))
    {
        statusBar()->showMessage(tr("Wait for the current save to finish before closing the workspace."));
        return;
    }
    setBusy(true);
    bool alive = true;
    QObject lifetime;
    connect(this, &QObject::destroyed, &lifetime, [&] { alive = false; });
    std::vector<std::pair<QUuid, WorkspaceDiscard>> decisions;
    QHash<QUuid, std::uint64_t> approvedRevisions;
    for (const auto source : sources)
        for (const auto document : context->session().sourceDocuments(source))
            context->session().stopActivity(document);
    for (const auto source : sources)
    {
        const auto discard = confirmSourceClose(source);
        if (!alive)
            return;
        if (!discard)
        {
            setBusy(false);
            refreshLabels();
            return;
        }
        decisions.emplace_back(source, *discard);
        for (const auto document : context->session().sourceDocuments(source))
            approvedRevisions.insert(document, context->session().documentCheckpoint(document).revision);
    }
    if (context->session().sources() != sources ||
        std::ranges::any_of(sources, [&](QUuid source) { return context->session().hasPendingOperations(source); }))
    {
        setBusy(false);
        refreshLabels();
        return;
    }
    // A later modal prompt can dispatch queued edits. Never release earlier sources against an
    // obsolete decision, and perform this complete preflight before releasing the first source.
    for (const auto source : sources)
        for (const auto document : context->session().sourceDocuments(source))
            if (!approvedRevisions.contains(document) ||
                approvedRevisions.value(document) != context->session().documentCheckpoint(document).revision)
            {
                setBusy(false);
                refreshLabels();
                return;
            }
    for (const auto& [source, discard] : decisions)
        if (!releaseSource(source, discard))
        {
            setBusy(false);
            return;
        }
    stopRequestedFiles(); // Requests that arrived during the prompts do not open into a closed window.
    setBusy(false);
    // The recording was confirmed for discarding above; its window removes the temporary file.
    if (m_Capture)
        m_Capture->discardAndClose();
    event->accept();
}

} // namespace motrack
