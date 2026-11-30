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

#include <memory>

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
    // Starts syncing the drive the settings name, and returns at once: the settings are read here, the keys come from the
    // password store on a thread of their own (one conversation, so at most one prompt), and the drive starts when they
    // arrive. Until then the status is "Starting"; a store that is locked and stays so, or is not there, gives "could not
    // start" with a way to try again (retryStart). With no drive set up (or no secret key) nothing starts and the program
    // shows "not set up". Nothing here ever holds the person's secrets longer than the start takes: a finished setup
    // calls retryStart() too, and no secret travels in the call.
    void startDrive(const SettingsReader &settings, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment(),
                    const QString &stateFolder = DriveConfig::defaultStateFolder(), std::shared_ptr<SecretStore> secrets = nullptr);
    void retryStart();
    // The drive has been started (or has been found not to be set up, or could not start) since the last startDrive/retryStart.
    bool startFinished() const { return m_startFinished; }
    RunnerBridge *bridge() { return m_bridge.get(); }
    // Ends the program (the window would otherwise refuse to close and hold it).
    void quit();

Q_SIGNALS:
    void startSettled();   // startFinished() just became true

private:
    struct StartToken;
    void begin(const DriveConfig &config);
    void settle(int generation, DriveConfig config);
    void updateTray();
    SyncController m_controller;
    std::unique_ptr<RunnerBridge> m_bridge;
    MainWindow m_window;
    TrayMenu m_menu;
    QSystemTrayIcon *m_tray = nullptr;
    SettingsReader m_settings;
    QProcessEnvironment m_env;
    QString m_stateFolder;
    std::shared_ptr<SecretStore> m_secrets;
    std::shared_ptr<StartToken> m_token;
    int m_generation = 0;
    bool m_startFinished = true;
};

} // namespace jd
