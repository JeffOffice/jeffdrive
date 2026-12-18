#include "mainwindow.h"

#include "aboutpage.h"
#include "appsettings.h"
#include "autostart.h"
#include "exportmodel.h"
#include "exportpage.h"
#include "historyscreens.h"
#include "look.h"
#include "retentionmodel.h"
#include "settingspage.h"
#include "sharemodel.h"
#include "sharepage.h"
#include "statuspage.h"

#include "app/filescreen.h"

#include <QAbstractButton>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QGuiApplication>
#include <QIcon>
#include <QFocusEvent>
#include <QLabel>
#include <QTimer>

namespace jd {

namespace {
struct PageDef {
    const char *key, *icon, *title;
};
const PageDef kPages[] = {
    {"status", "refresh-cw", QT_TRANSLATE_NOOP("jd::MainWindow", "Status")},
    {"history", "history", QT_TRANSLATE_NOOP("jd::MainWindow", "Version History")},
    {"deleted", "trash-2", QT_TRANSLATE_NOOP("jd::MainWindow", "Deleted Files")},
    {"restore", "calendar-clock", QT_TRANSLATE_NOOP("jd::MainWindow", "Restore to a Day")},
    {"export", "download", QT_TRANSLATE_NOOP("jd::MainWindow", "Export")},
    {"share", "share-2", QT_TRANSLATE_NOOP("jd::MainWindow", "Share Links")},
};
const PageDef kComputerPages[] = {
    {"settings", "settings", QT_TRANSLATE_NOOP("jd::MainWindow", "Settings")},
    {"about", "info", QT_TRANSLATE_NOOP("jd::MainWindow", "About")},
};
}

MainWindow::MainWindow(SyncController *controller, bool hasTray, QWidget *parent)
    : QWidget(parent), m_controller(controller), m_hasTray(hasTray), m_screen(new jp::FileScreen(this))
{
    setWindowTitle(QStringLiteral("JeffDrive"));
    setWindowIcon(QIcon(QStringLiteral(":/app.png")));
    resize(900, 620);
    auto *h = new QHBoxLayout(this);
    h->setContentsMargins(0, 0, 0, 0);
    h->addWidget(m_screen);
    m_flow = new ShareFlow(this);

    // (the File screen's "back" button leaves a document; this window has none)
    for (QAbstractButton *b : m_screen->findChildren<QAbstractButton *>())
        if (b->text().isEmpty() && !b->isCheckable()) b->hide();

    // The sidebar's badge is a picture the File screen paints once, with a white letter; paint it again to suit the theme.
    for (QLabel *l : m_screen->findChildren<QLabel *>())
        if (!l->pixmap().isNull() && l->pixmap().deviceIndependentSize().toSize() == QSize(30, 30)) m_badge = l;
    if (m_badge) m_badge->setPixmap(badgePixmap(this, 30, 13, 8));

    for (const PageDef &p : kPages)
        m_screen->addPage(QString::fromLatin1(p.key), QString::fromLatin1(p.icon), QCoreApplication::translate("jd::MainWindow", p.title));
    m_screen->addSection(QCoreApplication::translate("jd::MainWindow", "This computer"));
    for (const PageDef &p : kComputerPages)
        m_screen->addPage(QString::fromLatin1(p.key), QString::fromLatin1(p.icon), QCoreApplication::translate("jd::MainWindow", p.title));
    if (!hasTray)
        m_screen->addCommand(QStringLiteral("quit"), QStringLiteral("power"), QCoreApplication::translate("jd::MainWindow", "Quit JeffDrive"), [this] { Q_EMIT quitRequested(); });

    // The focus ring follows the page shown, whether a click, the code, or the window's start chose it.
    for (QAbstractButton *b : m_screen->findChildren<QAbstractButton *>()) {
        if (!b->isCheckable()) continue;
        m_nav << b;
        b->installEventFilter(this);
        connect(b, &QAbstractButton::toggled, this, [this](bool on) {
            if (on) syncSidebarFocus();
        });
    }
    m_screen->setPageBuilder([this](const QString &key) -> QWidget * {
        if (key == QLatin1String("status")) {
            auto *page = new StatusPage(m_controller);
            connect(page, &StatusPage::openFolderRequested, this, &MainWindow::openFolderRequested);
            connect(page, &StatusPage::showInFolderRequested, this, &MainWindow::showInFolderRequested);
            connect(page, &StatusPage::versionHistoryRequested, this, &MainWindow::showVersionHistory);
            connect(page, &StatusPage::retryRequested, this, &MainWindow::retryRequested);
            connect(page, &StatusPage::setUpRequested, this, &MainWindow::setUpRequested);
            connect(page, &StatusPage::reenterKeysRequested, this, &MainWindow::reenterKeysRequested);
            connect(page, &StatusPage::deleteAllRequested, this, &MainWindow::deleteAllRequested);
            connect(page, &StatusPage::dismissKeptCopiesRequested, this, &MainWindow::dismissKeptCopiesRequested);
            connect(page, &StatusPage::choiceRequested, this, &MainWindow::choiceRequested);
            connect(page, &StatusPage::dismissChoiceProblemRequested, this, &MainWindow::dismissChoiceProblemRequested);
            return page;
        }
        if (key == QLatin1String("history")) {
            auto *page = new VersionHistoryPage;
            page->setDriveFolder(m_controller->folder());
            page->setModel(m_history);
            m_versionPage = page;
            return page;
        }
        if (key == QLatin1String("deleted")) {
            auto *page = new DeletedFilesPage;
            page->setModel(m_history);
            m_deletedPage = page;
            return page;
        }
        if (key == QLatin1String("restore")) {
            auto *page = new RestoreDayPage;
            page->setModel(m_history);
            m_dayPage = page;
            return page;
        }
        if (key == QLatin1String("export")) {
            auto *page = new ExportPage;
            page->setDriveFolder(m_controller->folder());
            page->setModel(m_export);
            m_exportPage = page;
            return page;
        }
        if (key == QLatin1String("share")) {
            auto *page = new SharePage;
            page->setDriveFolder(m_controller->folder());
            page->setFlow(m_flow);
            page->chooseFile = shareFileChooser;
            m_sharePage = page;
            return page;
        }
        if (key == QLatin1String("settings") && m_settings) {
            auto *page = new SettingsPage(m_settings, m_autostart);
            m_settingsPage = page;
            connect(page, &SettingsPage::openFolderRequested, this, &MainWindow::openFolderRequested);
            connect(page, &SettingsPage::disconnectRequested, this, &MainWindow::disconnectRequested);
            if (m_connectionRecord) page->setConnectionRecord(m_connectionRecord);
            else page->setConnectionSource(m_connectionSource);
            page->setDriveSource(m_driveSource);
            page->setRetentionModel(m_retention);
            return page;
        }
        if (key == QLatin1String("about")) return new AboutPage;
        for (const PageDef &p : kPages)
            if (key == QLatin1String(p.key)) return titlePage(QCoreApplication::translate("jd::MainWindow", p.title));
        for (const PageDef &p : kComputerPages)
            if (key == QLatin1String(p.key)) return titlePage(QCoreApplication::translate("jd::MainWindow", p.title));
        return nullptr;
    });
    m_screen->showPage(QStringLiteral("status"));
}

void MainWindow::showPage(const QString &key) { m_screen->showPage(key); }

void MainWindow::setHistoryModel(HistoryModel *model)
{
    m_history = model;
    if (m_versionPage) m_versionPage->setModel(model);
    if (m_deletedPage) m_deletedPage->setModel(model);
    if (m_dayPage) m_dayPage->setModel(model);
}

void MainWindow::setRetentionModel(RetentionModel *model)
{
    m_retention = model;
    if (m_settingsPage) m_settingsPage->setRetentionModel(model);
}

void MainWindow::setExportModel(ExportModel *model)
{
    m_export = model;
    if (m_exportPage) m_exportPage->setModel(model);
}

void MainWindow::setShareModel(ShareModel *model)
{
    m_flow->setModel(model);   // (forgets the link and the rest: they belong to the drive they were made for)
}

void MainWindow::startShare()
{
    // (a page that is showing is not made again: what is on it stays)
    if (m_screen->currentPage() != QLatin1String("share") || !m_sharePage) m_screen->showPage(QStringLiteral("share"));
    if (!m_sharePage) return;
    m_sharePage->chooseFile = shareFileChooser;   // (a hook set after the page was made counts)
    m_sharePage->startShare();
}

void MainWindow::setSettings(AppSettings *settings, Autostart *autostart)
{
    m_settings = settings;
    m_autostart = autostart;
}

void MainWindow::setDriveSource(std::function<std::optional<DriveConfig>()> source)
{
    m_driveSource = std::move(source);
    if (m_settingsPage) m_settingsPage->setDriveSource(m_driveSource);
}

void MainWindow::setConnectionSource(std::function<std::optional<ConnectionInfo>()> source)
{
    m_connectionSource = std::move(source);
    if (m_settingsPage) m_settingsPage->setConnectionSource(m_connectionSource);
}

void MainWindow::setConnectionRecord(std::shared_ptr<ConnectionRecord> record)
{
    m_connectionRecord = std::move(record);
    if (m_settingsPage) m_settingsPage->setConnectionRecord(m_connectionRecord);
}

void MainWindow::showDisconnectProblem(const QString &problem)
{
    if (m_settingsPage) m_settingsPage->showDisconnectProblem(problem);
}

void MainWindow::showVersionHistory(const QString &path)
{
    m_screen->showPage(QStringLiteral("history"));   // (the page is made new each time it is shown)
    if (m_versionPage) m_versionPage->showLocalFile(path);
}

void MainWindow::bringForward()
{
    showNormal();
    raise();
    activateWindow();
}

void MainWindow::syncSidebarFocus()
{
    QAbstractButton *on = nullptr;
    for (QAbstractButton *b : m_nav)
        if (b->isChecked()) on = b;
    auto *f = qobject_cast<QAbstractButton *>(focusWidget());
    if (on && f && f != on && m_nav.contains(f)) on->setFocus(Qt::OtherFocusReason);
}

// The window's first focus goes to the first sidebar item whatever page is shown; a Tab or a click is the person's own and stays.
bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::FocusIn && static_cast<QFocusEvent *>(event)->reason() == Qt::ActiveWindowFocusReason && m_nav.contains(qobject_cast<QAbstractButton *>(watched)))
        QTimer::singleShot(0, this, [this] { syncSidebarFocus(); });
    return QWidget::eventFilter(watched, event);
}

void MainWindow::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (m_badge && (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange || event->type() == QEvent::ApplicationPaletteChange))
        m_badge->setPixmap(badgePixmap(this, 30, 13, 8));
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_quitting || qGuiApp->isSavingSession()) {   // quitting, or the computer is shutting down
        event->accept();
        return;
    }
    event->ignore();
    if (m_hasTray) hide();
    else showMinimized();
}

} // namespace jd
