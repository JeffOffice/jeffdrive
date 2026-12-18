#pragma once
// The running program: the controller, the main window, and the tray icon with
// its menu, wired together.

#include "appsettings.h"
#include "autostart.h"
#include "comebacknotice.h"
#include "conflictnotice.h"
#include "mainwindow.h"
#include "driveconfig.h"
#include "exportmodel.h"
#include "historymodel.h"
#include "retentionmodel.h"
#include "runnerbridge.h"
#include "setupmodel.h"
#include "setupwindow.h"
#include "sharemodel.h"
#include "synccontroller.h"
#include "traymenu.h"

#include <QObject>
#include <QSettings>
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
    ShareModel *shareModel() { return m_share.get(); }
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
    // Disconnect This Computer. `settings` is where setup saved the drive (not owned; it outlives the shell); the keys are removed from the
    // password store startDrive was given. Without these two there is nothing to disconnect from.
    void setDriveSettings(QSettings *settings) { m_driveSettings = settings; }
    // Stops syncing here and forgets the drive: the runner is stopped (a pass in progress is asked to pause), the saved settings go, then the
    // keys go from the password store, and Setup's first step is shown. The files in the drive's folder, everything in the bucket, and this
    // computer's record of the drive (the state folder) are never touched. Returns at once; disconnectFinished says how it ended. A failure
    // before the settings are gone leaves the drive connected (and running again); after that the drive is disconnected, and a key the store
    // would not remove is named in the message.
    void disconnectDrive();
    bool disconnecting() const { return m_disconnecting; }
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
    // Ends were asked for, by the menu's Quit or by the system (Command+Q, logging out, the end of the event loop): the drive is stopped and the window lets go.
    bool shuttingDown() const { return m_shuttingDown; }

protected:
    // The application-level quit (QEvent::Quit, which the system's own Quit requests become) stops the drive and frees the window first, so that the window
    // does not refuse it.
    bool eventFilter(QObject *watched, QEvent *event) override;

Q_SIGNALS:
    void startSettled();   // startFinished() just became true
    // Disconnect This Computer ended: `disconnected` (else the drive is still connected, and running), and what to tell the person.
    void disconnectFinished(bool disconnected, const QString &message);
    void noticeShown(const QString &title, const QString &text);   // a notice was given (to the tray, when there is one)

private:
    struct StartToken;
    void begin(const DriveConfig &config, const StoreTuning &tuning);
    void settle(int generation, DriveConfig config, StoreTuning tuning);
    void updateTray();
    void stopDrive();
    void shutDown();
    void finishDisconnect(const QStringList &keysLeft);
    SyncController m_controller;
    std::unique_ptr<RunnerBridge> m_bridge;
    std::shared_ptr<ConnectionRecord> m_connection;   // how the drive's last connection is protected (a new one for each start)
    std::unique_ptr<HistoryModel> m_history;
    std::unique_ptr<ComebackNoticeHost> m_comebackNotice;   // (the notice for files the drive deleted; gone before the runner)
    std::unique_ptr<RetentionModel> m_retention;   // (the Drives tab's "keep old versions for" row; gone before the runner)
    std::unique_ptr<ShareModel> m_share;   // (one for each drive configuration: made when the drive starts, gone when it stops)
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
    QSettings *m_driveSettings = nullptr;
    bool m_disconnecting = false;
    bool m_shuttingDown = false;
    QString m_disconnectedName;
    bool m_needsSetup = false, m_showSetupAtLaunch = true;
};

} // namespace jd
