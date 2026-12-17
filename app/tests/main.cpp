#include "testmain.h"

#include "look.h"

#include "app/settings.h"

#include <QApplication>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QFontDatabase>
#include <QProcess>
#include <QTest>

#include <cstdio>
#include <memory>

namespace jdtest {
std::vector<Maker> &registry()
{
    static std::vector<Maker> r;
    return r;
}
} // namespace jdtest

// Each test class runs in a process of its own. Inside one process a class that skips in initTestCase() or init() left the
// framework in a state that made every class after it report 0 tests (and the run still ended OK).
static int runEachClassApart(int argc, char *argv[])
{
    QCoreApplication core(argc, argv);
    QStringList names;
    for (const auto &make : jdtest::registry()) {
        std::unique_ptr<QObject> t(make());
        const QString name = QString::fromLatin1(t->metaObject()->className());
        if (!names.contains(name)) names << name;
    }
    QStringList args = core.arguments().mid(1);
    // Nothing waits in a buffer: a run that is killed or hangs still shows everything printed so far.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    int failed = 0;
    // A class that hangs is stopped after JD_TEST_CLASS_SECONDS (default 900), so a stuck one cannot hold the whole run.
    const int limitSeconds = qEnvironmentVariableIntValue("JD_TEST_CLASS_SECONDS") > 0 ? qEnvironmentVariableIntValue("JD_TEST_CLASS_SECONDS") : 900;
    const QString exe = core.applicationFilePath();
    std::printf("test program: %s, %d classes\n", qPrintable(exe), int(names.size()));
    for (const QString &name : names) {
        QProcess child;
        // The child's output (both channels) is read here and written out at once: forwarding it through the handles the
        // parent inherited lost all of it on Windows, and Qt sends its own messages to the debugger there unless told not to.
        child.setProcessChannelMode(QProcess::MergedChannels);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("JD_TEST_ONLY"), name);
        env.insert(QStringLiteral("QT_LOGGING_TO_CONSOLE"), QStringLiteral("1"));
        child.setProcessEnvironment(env);
        child.start(exe, args);
        // A class that crashes, hangs, or does not start prints no Totals line, so the run would show only a smaller count:
        // this line names it (the workflow summary shows it).
        QString why;
        const auto pass = [&child] {
            const QByteArray out = child.readAll();
            if (!out.isEmpty()) {
                std::fwrite(out.constData(), 1, size_t(out.size()), stdout);
                std::fflush(stdout);
            }
        };
        if (!child.waitForStarted()) {
            why = QStringLiteral("did not start: %1").arg(child.errorString());
        } else {
            QElapsedTimer clock;
            clock.start();
            bool timedOut = false;
            while (child.state() != QProcess::NotRunning) {
                child.waitForReadyRead(200);
                pass();
                if (clock.elapsed() > qint64(limitSeconds) * 1000) { timedOut = true; break; }
            }
            if (timedOut) {
                child.kill();
                child.waitForFinished(10000);
                why = QStringLiteral("timed out after %1 s and was stopped").arg(limitSeconds);
            }
            pass();
            if (why.isEmpty() && child.exitStatus() != QProcess::NormalExit) {
#ifdef Q_OS_WIN
                why = QStringLiteral("crashed (exit code 0x%1)").arg(quint32(child.exitCode()), 8, 16, QLatin1Char('0'));
#else
                why = QStringLiteral("crashed (signal %1)").arg(child.exitCode());
#endif
                if (!child.errorString().isEmpty()) why += QStringLiteral(": ") + child.errorString();
            }
        }
        if (why.isEmpty() && child.exitCode() != 0)
            why = QStringLiteral("ended with exit code %1").arg(child.exitCode());
        if (!why.isEmpty()) {
            std::printf("CLASS FAILED: %s %s\n", qPrintable(name), qPrintable(why));
            ++failed;
        } else {
            std::printf("class ended: %s\n", qPrintable(name));
        }
    }
    std::printf("classes run: %d, failed: %d\n", int(names.size()), failed);
    return failed ? 1 : 0;
}

int main(int argc, char *argv[])
{
    qputenv("JD_NO_FILE_MARKS", "1");   // (a test that starts a drive writes no file manager mark; the marks have tests of their own)
    if (qEnvironmentVariableIsEmpty("JD_TEST_ONLY")) return runEachClassApart(argc, argv);
    qputenv("QT_QPA_PLATFORM", qEnvironmentVariableIsSet("QT_QPA_PLATFORM") ? qgetenv("QT_QPA_PLATFORM") : QByteArray("offscreen"));
    qputenv("JP_TESTING", "1");   // the settings of a test run are kept apart from the person's
    QApplication app(argc, argv);
#ifdef Q_OS_WIN
    // The offscreen platform on Windows has no fonts of its own, and text that is measured or drawn needs one: the system's.
    if (QFontDatabase::families().isEmpty()) {
        const QString fonts = qEnvironmentVariable("WINDIR", QStringLiteral("C:/Windows")) + QStringLiteral("/Fonts");
        for (const QString &f : {"segoeui.ttf", "arial.ttf", "consola.ttf"})
            if (QFileInfo::exists(fonts + QLatin1Char('/') + f)) QFontDatabase::addApplicationFont(fonts + QLatin1Char('/') + f);
    }
#endif
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));   // (the sentences and times the tests expect, whatever this machine speaks)
    jp::keepSettingsApart();
    jd::setUpLook();
    QApplication::setQuitOnLastWindowClosed(false);
    // JD_TEST_ONLY=Name1,Name2 runs only those classes, in this process (the default is one process for each class)
    const QStringList only = qEnvironmentVariable("JD_TEST_ONLY").split(QLatin1Char(','), Qt::SkipEmptyParts);
    int failed = 0;
    for (const auto &make : jdtest::registry()) {
        std::unique_ptr<QObject> t(make());
        if (!only.isEmpty() && !only.contains(QString::fromLatin1(t->metaObject()->className()))) continue;
        failed += QTest::qExec(t.get(), argc, argv);
    }
    return failed ? 1 : 0;
}
