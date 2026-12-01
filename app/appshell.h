#pragma once
// The running program: the controller, the main window, and the tray icon with
// its menu, wired together.

#include "appsettings.h"
#include "autostart.h"
#include "conflictnotice.h"
#include "mainwindow.h"
#include "driveconfig.h"
#include "exportmodel.h"
#include "historymodel.h"
#include "runnerbridge.h"
#include "setupmodel.h"
#include "setupwindow.h"
#include "synccontroller.h"
#include "traymenu.h"

#include <QObject>
#include <QSystemTrayIcon>

#include <QPointer>
#include <functional>
#include <optional>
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
    // Setup. `makeServices` gives the model what it needs (the keys' store, the settings, and so on); the shell adds the part that
    // starts the drive. With no drive on this computer, startDrive shows the setup window (and not the main window); Cancel leaves
    // the program running with no drive, and the tray menu and the Status page offer setup again.
    void setSetupServices(std::function<SetupModel::Services()> makeServices) { m_makeServices = std::move(makeServices); }
    bool needsSetup() const { return m_needsSetup; }
    SetupWindow *setupWindow() const { return m_setup.data(); }
    void showSetup(bool reenterKeys = false);
    // The program's settings and the sign-in entry (neither owned; they outlive the shell): the Settings page changes them, and the
    // shell follows them (the notice when a file is kept twice, the limits and proxy a drive starts with). `autostart` may be null.
    void setAppSettings(AppSettings *settings, Autostart *autostart = nullptr);
    // The notice "Two versions of a file were kept": copies are added as the drive reports them; one notice goes after the last.
    ConflictNotice *conflictNotices() { return &m_conflicts; }
    // The person clicked the notice: the Status page.
    void noticeClicked();
    // What ends the program (QCoreApplication::quit by default); a test gives its own.
    void setQuitAction(std::function<void()> quit) { m_quitAction = std::move(quit); }
    // (false: set the window up but leave it hidden at launch, for a program started in the background with a tray to offer it from)
    void setShowSetupAtLaunch(bool on) { m_showSetupAtLaunch = on; }
    // Ends the program (the window would otherwise refuse to close and hold it).
    void quit();

Q_SIGNALS:
    void startSettled();   // startFinished() just became true
    void noticeShown(const QString &title, const QString &text);   // a notice was given (to the tray, when there is one)

private:
    struct StartToken;
    void begin(const DriveConfig &config, const StoreTuning &tuning);
    void settle(int generation, DriveConfig config, StoreTuning tuning);
    void updateTray();
    SyncController m_controller;
    std::unique_ptr<RunnerBridge> m_bridge;
    std::unique_ptr<HistoryModel> m_history;
    std::unique_ptr<ExportModel> m_export;   // (after the history model, which it asks: gone first)   // (after the bridge: gone first, because it uses the runner)
    ConflictNotice m_conflicts;
    AppSettings *m_app = nullptr;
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
    std::function<SetupModel::Services()> m_makeServices;
    QPointer<SetupWindow> m_setup;
    std::function<void()> m_quitAction;
    bool m_needsSetup = false, m_showSetupAtLaunch = true;
};

} // namespace jd
