#include "appshell.h"
#include "look.h"
#include "secretstore.h"
#include "singleinstance.h"

#include "app/settings.h"
#include "core/appinfo.h"
#include "app/theme.h"

#include <QApplication>
#include <QSettings>
#include <QSystemTrayIcon>
#include <QTimer>

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationVersion(QStringLiteral(JD_VERSION));
    QApplication::setQuitOnLastWindowClosed(false);   // it lives in the tray
    jd::setUpLook();

    jd::SingleInstance instance(jd::SingleInstance::defaultKey());
    if (!instance.start()) return 0;   // another JeffDrive is running and was asked to show its window

    jp::applyUiTheme(jp::Settings::get().value(QStringLiteral("ui/theme"), 0).toInt());
    jp::followSystemTheme();

    // The drive's settings are the program's own (the same file the settings reader below reads); setup writes them, and the keys go to the
    // computer's password store. Made before the shell, so it is destroyed after it: the shell's setup window uses it until the end.
    QSettings driveSettings(QSettings::defaultFormat(), QSettings::UserScope, jp::appInfo().organization, jp::appInfo().name);
    jd::AppShell shell(QSystemTrayIcon::isSystemTrayAvailable());
    std::shared_ptr<jd::SecretStore> secrets = jd::makeSystemSecretStore();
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

    if (!background && !shell.needsSetup()) shell.window()->show();   // (with no drive, the setup window is what shows)
    return app.exec();
}
