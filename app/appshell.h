#pragma once
// The running program: the controller, the main window, and the tray icon with
// its menu, wired together.

#include "mainwindow.h"
#include "driveconfig.h"
#include "runnerbridge.h"
#include "synccontroller.h"
#include "traymenu.h"

#include <QObject>
#include <QSystemTrayIcon>

namespace jd {

class AppShell : public QObject {
    Q_OBJECT
public:
    // `trayAvailable`: QSystemTrayIcon::isSystemTrayAvailable(), passed in so a
    // test can ask for the other case.
    explicit AppShell(bool trayAvailable, QObject *parent = nullptr);
    ~AppShell() override;

    SyncController *controller() { return &m_controller; }
    MainWindow *window() { return &m_window; }
    TrayMenu *trayMenu() { return &m_menu; }
    QSystemTrayIcon *tray() { return m_tray; }
    // Starts syncing the drive the settings name. With no drive set up (or no secret key) nothing starts and the
    // program shows "not set up".
    void startDrive(const SettingsReader &settings, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment(),
                    const QString &stateFolder = DriveConfig::defaultStateFolder(), SecretStore *secrets = nullptr);
    // Starts syncing the drive a finished setup made (the same, from its config).
    void startDrive(const DriveConfig &config, const QString &stateFolder = DriveConfig::defaultStateFolder());
    RunnerBridge *bridge() { return m_bridge.get(); }
    // Ends the program (the window would otherwise refuse to close and hold it).
    void quit();

private:
    void updateTray();
    SyncController m_controller;
    std::unique_ptr<RunnerBridge> m_bridge;
    MainWindow m_window;
    TrayMenu m_menu;
    QSystemTrayIcon *m_tray = nullptr;
};

} // namespace jd
