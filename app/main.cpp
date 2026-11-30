#include "appshell.h"
#include "look.h"
#include "singleinstance.h"

#include "app/settings.h"
#include "app/theme.h"

#include <QApplication>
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

    jd::AppShell shell(QSystemTrayIcon::isSystemTrayAvailable());
    QObject::connect(&instance, &jd::SingleInstance::showRequested, shell.window(), &jd::MainWindow::bringForward);

    // Developer switches, not for people: a made-up state for screenshots (the
    // real drive is then not started), and a quit after some milliseconds for scripted runs.
    const QString demo = qEnvironmentVariable("JD_DEMO_STATE");
    if (!demo.isEmpty()) {
        if (!shell.controller()->applyDemoState(demo)) qWarning("JD_DEMO_STATE: unknown state \"%s\"", qPrintable(demo));
    } else {
        // The window is up already: the keys come from the password store on another thread, and the drive starts when they arrive.
        std::shared_ptr<jd::SecretStore> secrets = jd::makeSystemSecretStore();
        shell.startDrive([](const QString &key, const QVariant &fallback) { return jp::Settings::get().value(key, fallback); },
                         QProcessEnvironment::systemEnvironment(), jd::DriveConfig::defaultStateFolder(), secrets);
    }
    bool ok = false;
    const int quitAfter = qEnvironmentVariable("JD_QUIT_AFTER_MS").toInt(&ok);
    if (ok) QTimer::singleShot(quitAfter, &shell, &jd::AppShell::quit);

    if (!QCoreApplication::arguments().contains(QStringLiteral("--background")) || !QSystemTrayIcon::isSystemTrayAvailable())
        shell.window()->show();
    return app.exec();
}
