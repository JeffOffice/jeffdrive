#include "testmain.h"

#include "look.h"

#include "app/settings.h"

#include <QApplication>
#include <QTest>

namespace jdtest {
std::vector<Maker> &registry()
{
    static std::vector<Maker> r;
    return r;
}
} // namespace jdtest

int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", qEnvironmentVariableIsSet("QT_QPA_PLATFORM") ? qgetenv("QT_QPA_PLATFORM") : QByteArray("offscreen"));
    qputenv("JP_TESTING", "1");   // the settings of a test run are kept apart from the person's
    QApplication app(argc, argv);
    jp::keepSettingsApart();
    jd::setUpLook();
    QApplication::setQuitOnLastWindowClosed(false);
    // QT_TEST_ONLY=Name1,Name2 runs only those classes
    const QStringList only = qEnvironmentVariable("JD_TEST_ONLY").split(QLatin1Char(','), Qt::SkipEmptyParts);
    int failed = 0;
    for (const auto &make : jdtest::registry()) {
        std::unique_ptr<QObject> t(make());
        if (!only.isEmpty() && !only.contains(QString::fromLatin1(t->metaObject()->className()))) continue;
        failed += QTest::qExec(t.get(), argc, argv);
    }
    return failed ? 1 : 0;
}
