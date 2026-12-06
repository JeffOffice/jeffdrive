#include "testmain.h"

#include "appshell.h"

#include <QCloseEvent>
#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QTest>
#include <QTimer>

// What the system asks of the program besides the tray menu's Quit: the application-level quit (Command+Q, the Dock's and the menu bar's Quit, logging out,
// restarting, and shutting down on a Mac arrive as a QEvent::Quit sent to the application) and the end of the event loop (aboutToQuit).
// Each must end the way the menu's Quit does: the drive stopped, and the window letting go.
namespace {
// Stands in for what Qt does with the application's QEvent::Quit after the filters (it closes the windows and ends the event loop, and the loop
// then refuses to run again for the rest of this process). Installed before the shell's filter, so that it runs after it.
class QuitSwallower : public QObject {
public:
    QuitSwallower() { qApp->installEventFilter(this); }
    int seen = 0;
protected:
    bool eventFilter(QObject *o, QEvent *e) override
    {
        if (o != qApp || e->type() != QEvent::Quit) return false;
        ++seen;
        return true;
    }
};
} // namespace

class QuitTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void anApplicationQuitLetsTheWindowCloseInsteadOfRefusing()
    {
        QuitSwallower swallow;
        jd::AppShell shell(false);
        shell.window()->show();
        QEvent quit(QEvent::Quit);
        QCoreApplication::sendEvent(qApp, &quit);
        QCOMPARE(swallow.seen, 1);   // (the filters ran, and the quit reached the end of them)
        QVERIFY(shell.shuttingDown());
        // what Qt does next with each visible window: closes it, and the quit goes on only if the window did not refuse
        QVERIFY2(shell.window()->close(), "the window refused to close: Command+Q only minimized it, and logging out would be cancelled");
        QVERIFY(!shell.window()->isVisible());
    }
    void anApplicationQuitWithTheWindowHiddenInTheTrayStillStopsTheDrive()
    {
        QuitSwallower swallow;
        jd::AppShell shell(true);
        shell.window()->show();
        shell.window()->close();   // (hidden to the tray)
        QVERIFY(!shell.window()->isVisible());
        QVERIFY(!shell.shuttingDown());
        QEvent quit(QEvent::Quit);
        QCoreApplication::sendEvent(qApp, &quit);
        QCOMPARE(swallow.seen, 1);
        QVERIFY(shell.shuttingDown());
    }
    void theEndOfTheEventLoopStopsTheDriveToo()
    {
        jd::AppShell shell(false);
        shell.window()->show();
        QVERIFY(!shell.shuttingDown());
        QVERIFY(QMetaObject::invokeMethod(qApp, "aboutToQuit"));
        QVERIFY(shell.shuttingDown());
        QCloseEvent e;
        QCoreApplication::sendEvent(shell.window(), &e);
        QVERIFY(e.isAccepted());
    }
    void theMenusQuitStillEndsTheProgramThroughItsOwnAction()
    {
        jd::AppShell shell(false);
        int quits = 0;
        shell.setQuitAction([&quits] { ++quits; });
        shell.quit();
        QCOMPARE(quits, 1);
        QVERIFY(shell.shuttingDown());
    }
    void aCloseOfTheWindowAloneStillOnlyHidesIt()
    {
        jd::AppShell shell(true);
        shell.window()->show();
        QCloseEvent e;
        QCoreApplication::sendEvent(shell.window(), &e);
        QVERIFY(!e.isAccepted());
        QVERIFY(!shell.shuttingDown());
    }
};

JD_TEST(QuitTests);
#include "quit_test.moc"
