#include "appsettings.h"
#include "appshell.h"
#include "autostart.h"
#include "look.h"
#include "secretstore.h"
#include "singleinstance.h"
#include "updatecheck.h"

#include "app/settings.h"
#include "core/appinfo.h"
#include "app/theme.h"

#include <QApplication>
#include <QMessageBox>
#include <QSettings>
#include <QSystemTrayIcon>
#include <QTimer>

namespace {
// The suite's settings object as a store for AppSettings (the same one the theme was always read from).
class SuiteStore : public jd::SettingsStore {
public:
    QVariant value(const QString &key, const QVariant &fallback) const override { return jp::Settings::get().value(key, fallback); }
    void setValue(const QString &key, const QVariant &v) override { jp::Settings::get().setValue(key, v); }
    void sync() override { jp::Settings::get().sync(); }
};
} // namespace

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationVersion(QStringLiteral(JD_VERSION));
    QApplication::setQuitOnLastWindowClosed(false);   // it lives in the tray
    jp::keepSettingsApart();   // (does nothing unless JP_SETTINGS_FOLDER or JP_TESTING is set: the package checks give the program a folder of its own, so that it never reads or writes the person's settings)
    jd::setUpLook();

    jd::SingleInstance instance(jd::SingleInstance::defaultKey());
    switch (instance.run()) {
    case jd::SingleInstance::BecameFirst: break;
    case jd::SingleInstance::HandedOff: return 0;   // another JeffDrive is running and was asked to show its window
    case jd::SingleInstance::FirstNotAnswering: {
        QMessageBox box(QMessageBox::Warning, QStringLiteral("JeffDrive"), jd::SingleInstance::notRespondingText(), QMessageBox::Ok);
        box.exec();
        return 1;   // (it does not start anyway: two copies would fight over the same drive)
    }
    }

    jp::applyUiTheme(jp::Settings::get().value(QStringLiteral("ui/theme"), 0).toInt());   // (the key is AppSettings's theme)
    jp::followSystemTheme();

    // The drive's settings are the program's own (the same file the settings reader below reads); setup writes them, and the keys go to the
    // computer's password store. Made before the shell, so it is destroyed after it: the shell's setup window uses it until the end.
    QSettings driveSettings(QSettings::defaultFormat(), QSettings::UserScope, jp::appInfo().organization, jp::appInfo().name);
    std::shared_ptr<jd::SecretStore> secrets = jd::makeSystemSecretStore();
    // The program's own settings (the theme, the limits, the proxy, and the rest): the Settings page changes them and the shell follows.
    // Made before the shell, so that they are destroyed after it.
    jd::AppSettings appSettings(std::make_unique<SuiteStore>(), secrets);
    std::unique_ptr<jd::Autostart> autostart = jd::makeAutostartForRun(jp::settingsKeptApart());   // (a run kept apart gets one that touches nothing of the person's)
    autostart->refresh();   // (an entry from an older build, or one whose program moved, is made right again; none is made)
    jd::AppShell shell(QSystemTrayIcon::isSystemTrayAvailable());
    shell.setAppSettings(&appSettings, autostart.get());
    shell.setDriveSettings(&driveSettings);
    shell.setSetupServices([&driveSettings, secrets] {
        jd::SetupModel::Services s;
        s.secrets = secrets;
        s.settings = &driveSettings;
        return s;
    });
    const bool background = QCoreApplication::arguments().contains(QStringLiteral("--background")) && QSystemTrayIcon::isSystemTrayAvailable();
    shell.setShowSetupAtLaunch(!background);
    QObject::connect(&instance, &jd::SingleInstance::showRequested, shell.window(), &jd::MainWindow::bringForward);

    // Developer switches, not for people: a made-up state for screenshots (the
    // real drive is then not started), and a quit after some milliseconds for scripted runs.
    const QString demo = qEnvironmentVariable("JD_DEMO_STATE");
    if (!demo.isEmpty()) {
        if (!shell.controller()->applyDemoState(demo)) qWarning("JD_DEMO_STATE: unknown state \"%s\"", qPrintable(demo));
    } else {
        // The window is up already: the keys come from the password store on another thread, and the drive starts when they arrive.
        shell.startDrive([](const QString &key, const QVariant &fallback) { return jp::Settings::get().value(key, fallback); },
                         QProcessEnvironment::systemEnvironment(), jd::DriveConfig::defaultStateFolder(), secrets);
    }
    bool ok = false;
    const int quitAfter = qEnvironmentVariable("JD_QUIT_AFTER_MS").toInt(&ok);
    if (ok) QTimer::singleShot(quitAfter, &shell, &jd::AppShell::quit);
    // (and, for the package checks, the Settings page's own call: JD_SET_AUTOSTART=on or off writes or removes the sign-in entry)
    const QString setAutostart = qEnvironmentVariable("JD_SET_AUTOSTART");
    if (!setAutostart.isEmpty() && autostart->available() && !autostart->setEnabled(setAutostart == QLatin1String("on")))
        qWarning("JD_SET_AUTOSTART: the entry could not be changed");

    if (demo.isEmpty()) jd::startUpdateChecks(shell.window());   // (the check waits a moment, and is quiet unless a new version is out)
#ifdef JD_AUTOSTART_LOGIN_ITEM
    // The Mac's login item starts the program with no argument; the system says so with the launch event, which comes once the program
    // has finished launching, so the window is shown then (and at once when the system says nothing).
    if (!background) jd::whenLaunchedAtLogin([&shell](bool atLogin) { if (!atLogin && !shell.needsSetup()) shell.window()->show(); });
#else
    if (!background && !shell.needsSetup()) shell.window()->show();   // (with no drive, the setup window is what shows)
#endif
    return app.exec();
}
