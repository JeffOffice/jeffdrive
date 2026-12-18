#include "appshell.h"

#include "drivedisconnect.h"
#include "drivestab.h"
#include "statusmodel.h"
#include "trayicons.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QFileInfo>
#include <QUrl>

#include <mutex>
#include <optional>
#include <thread>

namespace jd {

AppShell::AppShell(bool trayAvailable, QObject *parent)
    : QObject(parent), m_controller(), m_window(&m_controller, trayAvailable), m_menu(&m_controller)
{
    auto openFolder = [this] {
        if (!m_controller.folder().isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(m_controller.folder()));
    };
    connect(&m_menu, &TrayMenu::openFolderRequested, this, openFolder);
    connect(&m_window, &MainWindow::openFolderRequested, this, openFolder);
    connect(&m_menu, &TrayMenu::openWindowRequested, &m_window, &MainWindow::bringForward);
    connect(&m_menu, &TrayMenu::showStatusRequested, this, [this] { m_window.bringForward(); m_window.showPage(QStringLiteral("status")); });
    connect(&m_menu, &TrayMenu::shareFileRequested, this, [this] { m_window.bringForward(); m_window.startShare(); });
    connect(&m_menu, &TrayMenu::showSettingsRequested, this, [this] { m_window.bringForward(); m_window.showPage(QStringLiteral("settings")); });
    auto showInFolder = [this](const QString &path) {
        // the file's folder, or the nearest one that is still there, never one outside the drive's folder
        const QString dir = StatusModel::folderToShow(m_controller.folder(), path);
        if (!dir.isEmpty()) QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    };
    connect(&m_menu, &TrayMenu::showInFolderRequested, this, showInFolder);
    connect(&m_window, &MainWindow::showInFolderRequested, this, showInFolder);
    connect(&m_menu, &TrayMenu::retryRequested, this, &AppShell::retryStart);
    connect(&m_menu, &TrayMenu::setUpRequested, this, [this] { showSetup(); });
    connect(&m_window, &MainWindow::setUpRequested, this, [this] { showSetup(); });
    connect(&m_window, &MainWindow::reenterKeysRequested, this, [this] { showSetup(true); });
    connect(&m_window, &MainWindow::deleteAllRequested, this, [this](qint64 shown) {
        if (m_bridge) m_bridge->deleteAll(shown);
    });
    connect(&m_window, &MainWindow::dismissKeptCopiesRequested, this, [this] {
        if (m_bridge) m_bridge->dismissKeptCopies();
    });
    connect(&m_window, &MainWindow::choiceRequested, this, [this] {
        if (m_bridge) m_bridge->comeback()->reopen();
    });
    connect(&m_window, &MainWindow::dismissChoiceProblemRequested, this, [this] {
        if (m_bridge) m_bridge->comeback()->dismissFailures();
    });
    connect(&m_window, &MainWindow::retryRequested, this, [this] {
        if (m_bridge) m_bridge->tryAgain();   // a running drive tries its trouble again; one that never started starts
        else retryStart();
    });
    m_window.setDriveSource([this]() -> std::optional<DriveConfig> {
        if (!m_settings) return std::nullopt;
        DriveConfig c = loadDriveSettings(m_settings, m_env);
        if (!driveIsPlaced(c)) return std::nullopt;
        return c;
    });
    connect(&m_window, &MainWindow::disconnectRequested, this, &AppShell::disconnectDrive);
    connect(&m_menu, &TrayMenu::quitRequested, this, &AppShell::quit);
    connect(&m_window, &MainWindow::quitRequested, this, &AppShell::quit);
    // Quits that do not come from the menu: the system's (a Mac's Command+Q, the Dock and menu bar Quit, logging out, restarting, and shutting down reach
    // the application as QEvent::Quit) and any end of the event loop (a session that ends on Windows or Linux closes the window and then ends it).
    qApp->installEventFilter(this);
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this] { if (!m_shuttingDown) shutDown(); });

    connect(&m_conflicts, &ConflictNotice::noticeReady, this, [this](const QString &title, const QString &text) {
        if (m_tray) m_tray->showMessage(title, text, QSystemTrayIcon::Information, 10000);
        Q_EMIT noticeShown(title, text);
    });

    if (trayAvailable) {
        m_tray = new QSystemTrayIcon(this);
        connect(m_tray, &QSystemTrayIcon::messageClicked, this, &AppShell::noticeClicked);
        m_tray->setContextMenu(m_menu.menu());
        connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
            if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) m_window.bringForward();
        });
        connect(&m_controller, &SyncController::changed, this, &AppShell::updateTray);
        updateTray();
        m_tray->show();
    }
}

// What the thread that asks the password store finds when it comes back: the shell if it is still there. (The thread may be
// stuck on a prompt nobody answers, so nothing waits for it; it holds the store and this token only.)
struct AppShell::StartToken {
    std::mutex m;
    AppShell *shell = nullptr;
};

bool AppShell::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == qApp && event->type() == QEvent::Quit && !m_shuttingDown) shutDown();   // (then the system's quit goes on as it would: the windows close, the loop ends)
    return QObject::eventFilter(watched, event);
}

AppShell::~AppShell()
{
    if (m_token) {
        std::lock_guard<std::mutex> g(m_token->m);
        m_token->shell = nullptr;
    }
    if (m_tray) m_tray->hide();
    delete m_setup.data();   // (a window of its own, with no parent)
}

void AppShell::setAppSettings(AppSettings *settings, Autostart *autostart)
{
    m_app = settings;
    m_window.setSettings(settings, autostart);
    if (!settings) return;
    m_conflicts.setEnabled(settings->conflictNotice());
    connect(settings, &AppSettings::conflictNoticeChanged, &m_conflicts, &ConflictNotice::setEnabled);
    // The Leave Out list reaches a running sync at once (its next pass uses it); a drive that starts later is given it at the start.
    connect(settings, &AppSettings::leaveOutChanged, this, [this] {
        if (!m_bridge || !m_app) return;
        std::vector<std::string> names;
        for (const QString &n : m_app->leaveOutNames()) names.push_back(n.toStdString());
        m_bridge->runner().setLeaveOut(names);
        m_bridge->setMarksLeaveOut(names);
    });
}

void AppShell::noticeClicked()
{
    m_window.bringForward();
    m_window.showPage(QStringLiteral("status"));
}

void AppShell::startDrive(const SettingsReader &settings, const QProcessEnvironment &env, const QString &stateFolder, std::shared_ptr<SecretStore> secrets)
{
    m_settings = settings;
    m_env = env;
    m_stateFolder = stateFolder;
    m_secrets = std::move(secrets);
    retryStart();
}

// The setup window, made new each time (a cancelled one is gone, with what was typed in it). It is shown above the main window's
// place; a finished setup starts the drive through the same path as a launch (retryStart), and closing the last page shows the
// main window, whose Status page then says what the drive is doing.
void AppShell::showSetup(bool reenterKeys)
{
    if (!m_makeServices) return;
    if (m_setup) {
        m_setup->show();
        m_setup->raise();
        m_setup->activateWindow();
        return;
    }
    SetupModel::Services services = m_makeServices();
    services.reenterKeys = reenterKeys;
    services.trayAvailable = m_tray != nullptr;
    if (!services.startDrive) services.startDrive = [this] { retryStart(); };
    m_setup = new SetupWindow(std::move(services));
    SetupWindow *w = m_setup.data();
    // (the pointer is let go at once: a second "Set Up" right after must not show a window that is about to be deleted)
    connect(w, &SetupWindow::setupCancelled, this, [this, w] {
        if (m_setup.data() == w) m_setup = nullptr;
        w->deleteLater();
        if (!m_tray) m_window.bringForward();   // with no tray the main window is where the program is
    });
    connect(w, &SetupWindow::doneClosed, this, [this, w] {
        if (m_setup.data() == w) m_setup = nullptr;
        w->deleteLater();
        retryStart();   // a finished setup always starts the drive (nothing happens when it is running already)
        m_window.bringForward();
        m_window.showPage(QStringLiteral("status"));
    });
    w->show();
    w->raise();
    w->activateWindow();
}

void AppShell::retryStart()
{
    if (!m_settings || m_bridge) return;   // nothing to start from, or the drive is running already
    const int generation = ++m_generation;
    m_startFinished = false;
    DriveConfig config = loadDriveSettings(m_settings, m_env);   // (the settings are read here, on this thread)
    if (!driveIsPlaced(config)) {   // no drive on this computer
        m_controller.setStatus(SyncStatus());
        m_startFinished = true;
        m_needsSetup = true;
        if (m_showSetupAtLaunch) showSetup();
        Q_EMIT startSettled();
        return;
    }
    m_needsSetup = false;
    SyncStatus starting;
    starting.setUp = true;
    starting.state = SyncStatus::State::Starting;
    m_controller.setFolder(config.folder);
    m_controller.setStatus(starting);
    if (!m_token) {
        m_token = std::make_shared<StartToken>();
        m_token->shell = this;
    }
    // What the settings say now is copied here, on this thread; the proxy password and the system's proxy are asked on the other one.
    std::optional<AppSettings::TuningPlan> plan;
    if (m_app) plan = m_app->tuningPlan();
    std::thread([config = std::move(config), secrets = m_secrets, token = m_token, generation, plan]() mutable {
        addStoreSecrets(config, secrets.get());   // may wait for the person; the window is not held
        StoreTuning tuning;
        if (plan) tuning = AppSettings::resolveTuning(*plan, config.endpoint, secrets.get());
        std::lock_guard<std::mutex> g(token->m);
        AppShell *shell = token->shell;
        if (!shell) return;
        QMetaObject::invokeMethod(shell, [shell, generation, config = std::move(config), tuning = std::move(tuning)]() mutable { shell->settle(generation, std::move(config), std::move(tuning)); }, Qt::QueuedConnection);
    }).detach();
}

void AppShell::settle(int generation, DriveConfig config, StoreTuning tuning)
{
    if (generation != m_generation) return;   // an older start's answer
    m_startFinished = true;
    const SecretError storeError = config.secretError;
    const bool keysMissing = config.accessKey.isEmpty() || config.secretKey.isEmpty();
    if (storeError != SecretError::None && keysMissing) {   // the store could not be asked, and the keys are not from the environment
        SyncStatus s;
        s.setUp = true;
        s.state = SyncStatus::State::CannotStart;
        s.reason = storeError == SecretError::Denied
                       ? QCoreApplication::translate("jd::AppShell", "The password store is locked. Unlock it, and then choose Try Again.")
                   : storeError == SecretError::NoStoreAvailable
                       ? QCoreApplication::translate("jd::AppShell", "This computer's password store is not available. Start it, and then choose Try Again.")
                       : QCoreApplication::translate("jd::AppShell", "JeffDrive could not read its keys from the password store. Choose Try Again.");
        m_controller.setStatus(s);
        Q_EMIT startSettled();
        return;
    }
    const QString folder = config.folder;
    const std::optional<DriveConfig> done = completeDriveConfig(std::move(config));
    if (!done) {   // the settings name a drive but its keys are gone from the password store: they can be typed again
        SyncStatus s;
        s.setUp = true;
        s.state = SyncStatus::State::CannotStart;
        s.keysMissing = true;
        s.reason = SetupModel::keysMissingSentence();
        m_controller.setFolder(folder);
        m_controller.setStatus(s);
        Q_EMIT startSettled();
        return;
    }
    m_connection = std::make_shared<ConnectionRecord>();
    tuning.connection = m_connection;
    m_window.setConnectionRecord(m_connection);
    begin(*done, tuning);
    Q_EMIT startSettled();
}

void AppShell::begin(const DriveConfig &config, const StoreTuning &tuning)
{
    m_controller.setFolder(config.folder);
    m_comebackNotice.reset();
    m_bridge = RunnerBridge::open(&m_controller, config, m_stateFolder, tuning);
    if (!m_bridge) {   // (no drive is running: no link of an older one is kept)
        m_window.setShareModel(nullptr);
        m_share.reset();
    }
    if (m_bridge) {
        connect(m_bridge.get(), &RunnerBridge::conflictCopiesKept, &m_conflicts, &ConflictNotice::add);
        m_comebackNotice = std::make_unique<ComebackNoticeHost>(m_bridge->comeback(), &m_window);
        m_bridge->start();
        m_bridge->enableMarks(m_stateFolder, tuning.leaveOut);   // (Linux only: other systems write no marks)
        m_history = std::make_unique<HistoryModel>(&m_bridge->runner());
        m_window.setHistoryModel(m_history.get());
        m_retention = std::make_unique<RetentionModel>(&m_bridge->runner());
        m_window.setRetentionModel(m_retention.get());
        m_export = std::make_unique<ExportModel>(&m_bridge->runner());
        m_export->setHistory(m_history.get());
        m_export->setBridge(m_bridge.get());
        m_window.setExportModel(m_export.get());
        // The links of this drive configuration: a new model for each start (the drive was disconnected, reconnected, or its keys typed again).
        m_window.setShareModel(nullptr);
        if (m_share) m_share->cancelShare();
        m_share.reset();
        ShareModel::Options so;
        so.config = config;
        so.tuning = tuning;
        m_share = std::make_unique<ShareModel>(std::move(so));
        m_share->setController(&m_controller);
        m_window.setShareModel(m_share.get());
    }
}

void AppShell::quit()
{
    shutDown();
    if (m_quitAction) m_quitAction();
    else QCoreApplication::quit();
}

// Everything that ends the program does this first: the setup window goes, the drive stops, and the main window stops refusing to close.
void AppShell::shutDown()
{
    m_shuttingDown = true;
    if (m_setup) {   // (what was typed is dropped; a finish under way is taken back)
        SetupWindow *w = m_setup.data();
        w->model()->cancel();
        // A dialog of the window's may be open in a loop of its own (a question, the printer, a file dialog): it is closed, and the
        // window is deleted after those loops are out of the code that is running now, never under it.
        for (QDialog *d : w->findChildren<QDialog *>()) d->reject();
        w->hide();
        w->deleteLater();
    }
    m_window.setShareModel(nullptr);
    if (m_share) m_share->cancelShare();
    m_share.reset();   // (it stops a send at its next part; dropping it may wait up to the model's quitWaitMs, 2 seconds, on this thread)
    m_window.setExportModel(nullptr);
    m_export.reset();   // (it stops an export at the end of its round, and lets go of the runner)
    m_window.setRetentionModel(nullptr);
    m_retention.reset();   // (a request under way is waited for)
    m_comebackNotice.reset();   // (it uses the bridge's model: first)
    m_window.setHistoryModel(nullptr);
    m_history.reset();   // (it stops a restore at its next file, and lets go of the runner)
    if (m_bridge) {
        m_bridge->quit();   // stops the runner (a transfer in progress is asked to pause) and waits for it
        m_bridge->waitMarksStopped();   // (the marks come off meanwhile, on their own thread: the program leaves when they are, or after a few seconds)
    }
    m_window.allowClose();
}

namespace {

// "a", "a and b", "a, b, and c"
QString listed(const QStringList &items)
{
    if (items.size() <= 1) return items.value(0);
    if (items.size() == 2) return QCoreApplication::translate("jd::AppShell", "%1 and %2").arg(items.at(0), items.at(1));
    return QCoreApplication::translate("jd::AppShell", "%1, and %2").arg(items.mid(0, items.size() - 1).join(QStringLiteral(", ")), items.last());
}

} // namespace

// What the drive stops doing before anything is taken away: what asks the runner for things goes first, then the runner, which is asked to
// pause the pass in progress and waited for.
void AppShell::stopDrive()
{
    m_window.setShareModel(nullptr);
    if (m_share) m_share->cancelShare();
    m_share.reset();   // (dropping it may wait up to the model's quitWaitMs, 2 seconds, on this thread)
    m_window.setExportModel(nullptr);
    m_export.reset();
    m_window.setRetentionModel(nullptr);
    m_retention.reset();
    m_comebackNotice.reset();
    m_window.setHistoryModel(nullptr);
    m_history.reset();
    if (m_bridge) {
        m_bridge->stopMarks(true);   // (a drive that is stopped, disconnected, or restarted leaves no marks, whatever the quit setting says)
        m_bridge->quit();
        m_bridge.reset();
    }
}

void AppShell::disconnectDrive()
{
    if (m_disconnecting) return;
    const QString name = m_settings ? DrivesTab::driveName(loadDriveSettings(m_settings, m_env)) : QString();
    if (!m_driveSettings || !m_settings || !driveIsPlaced(loadDriveSettings(m_settings, m_env))) {
        const QString message = QCoreApplication::translate("jd::AppShell", "There is no drive on this computer to disconnect.");
        m_window.showDisconnectProblem(message);
        Q_EMIT disconnectFinished(false, message);
        return;
    }
    m_disconnecting = true;
    ++m_generation;   // (the answer of a start that is still waiting for the password store is dropped)
    m_startFinished = true;
    stopDrive();
    // The settings go first: they are what says this computer has a drive. If they cannot be removed nothing else was touched, and the drive
    // starts again; once they are gone the drive is disconnected whatever the password store does next.
    QString problem;
    if (!removeDriveSettings(*m_driveSettings, &problem)) {
        m_disconnecting = false;
        const QString message = QCoreApplication::translate("jd::AppShell", "%1 This computer is still connected to the %2 drive, and nothing was changed.").arg(problem, name);
        retryStart();
        m_window.showDisconnectProblem(message);
        Q_EMIT disconnectFinished(false, message);
        return;
    }
    m_disconnectedName = name;
    if (!m_token) {
        m_token = std::make_shared<StartToken>();
        m_token->shell = this;
    }
    // The keys go on a thread of their own (the store may ask the person to unlock it). Setup is not shown until it is done: a Setup that
    // finished meanwhile would have its new keys removed.
    std::thread([secrets = m_secrets, token = m_token]() {
        const QStringList left = secrets ? removeDriveSecrets(*secrets) : QStringList();
        std::lock_guard<std::mutex> g(token->m);
        AppShell *shell = token->shell;
        if (!shell) return;
        QMetaObject::invokeMethod(shell, [shell, left] { shell->finishDisconnect(left); }, Qt::QueuedConnection);
    }).detach();
}

void AppShell::finishDisconnect(const QStringList &keysLeft)
{
    m_disconnecting = false;
    m_controller.setFolder(QString());
    m_controller.setStatus(SyncStatus());
    QString message = QCoreApplication::translate("jd::AppShell", "This computer is disconnected from the %1 drive. Your files are still in the folder and in your drive.").arg(m_disconnectedName);
    if (!keysLeft.isEmpty()) {
        QStringList names;
        for (const QString &k : keysLeft) names << secretNameForPeople(k);
        message += QLatin1Char(' ') + QCoreApplication::translate("jd::AppShell", "JeffDrive could not remove these keys from this computer's password store: %1. Remove them there to finish.").arg(listed(names));
    }
    m_window.hide();   // (with no drive, Setup is what shows)
    retryStart();      // (no drive is placed now: "not set up", and Setup when it is allowed at launch)
    showSetup();
    if (m_tray) m_tray->showMessage(QCoreApplication::translate("jd::AppShell", "Disconnected"), message, QSystemTrayIcon::Information, 10000);
    Q_EMIT noticeShown(QCoreApplication::translate("jd::AppShell", "Disconnected"), message);
    Q_EMIT disconnectFinished(true, message);
}

void AppShell::updateTray()
{
    const StatusView view = StatusModel::view(m_controller.status(), m_controller.now(), m_controller.folder());
    m_tray->setIcon(trayIcon(view.mark));
    m_tray->setToolTip(QStringLiteral("JeffDrive\n") + view.trayLine);
}

} // namespace jd
