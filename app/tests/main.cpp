#include "testmain.h"

#include "look.h"

#include "app/settings.h"

#include <QApplication>
#include <QCoreApplication>
#include <QFileInfo>
#include <QFontDatabase>
#include <QProcess>
#include <QTest>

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
    int failed = 0;
    for (const QString &name : names) {
        QProcess child;
        child.setProcessChannelMode(QProcess::ForwardedChannels);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("JD_TEST_ONLY"), name);
        child.setProcessEnvironment(env);
        child.start(core.applicationFilePath(), args);
        if (!child.waitForFinished(-1) || child.exitStatus() != QProcess::NormalExit || child.exitCode() != 0) ++failed;
    }
    return failed ? 1 : 0;
}

int main(int argc, char *argv[])
{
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
