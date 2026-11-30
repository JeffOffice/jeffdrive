#include "appshell.h"

#include "trayicons.h"

#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QUrl>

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
    connect(&m_menu, &TrayMenu::showSettingsRequested, this, [this] { m_window.bringForward(); m_window.showPage(QStringLiteral("settings")); });
    connect(&m_menu, &TrayMenu::showInFolderRequested, this, [](const QString &path) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
    });
    connect(&m_menu, &TrayMenu::quitRequested, this, &AppShell::quit);
    connect(&m_window, &MainWindow::quitRequested, this, &AppShell::quit);

    if (trayAvailable) {
        m_tray = new QSystemTrayIcon(this);
        m_tray->setContextMenu(m_menu.menu());
        connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
            if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick) m_window.bringForward();
        });
        connect(&m_controller, &SyncController::changed, this, &AppShell::updateTray);
        updateTray();
        m_tray->show();
    }
}

AppShell::~AppShell()
{
    if (m_tray) m_tray->hide();
}

void AppShell::startDrive(const SettingsReader &settings, const QProcessEnvironment &env, const QString &stateFolder, SecretStore *secrets)
{
    const std::optional<DriveConfig> config = loadDriveConfig(settings, env, secrets);
    if (!config) return;
    startDrive(*config, stateFolder);
}

void AppShell::startDrive(const DriveConfig &config, const QString &stateFolder)
{
    m_controller.setFolder(config.folder);
    m_bridge = RunnerBridge::open(&m_controller, config, stateFolder);
    if (m_bridge) m_bridge->start();
}

void AppShell::quit()
{
    if (m_bridge) m_bridge->quit();   // stops the runner (a transfer in progress is asked to pause) and waits for it
    m_window.allowClose();
    QCoreApplication::quit();
}

void AppShell::updateTray()
{
    m_tray->setIcon(trayIcon(markFor(m_controller.status())));
    m_tray->setToolTip(QStringLiteral("JeffDrive\n") + m_controller.status().sentence());
}

} // namespace jd
