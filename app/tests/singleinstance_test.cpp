#include "testmain.h"

#include "singleinstance.h"

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTest>

using jd::SingleInstance;

class SingleInstanceTests : public QObject {
    Q_OBJECT
    static QString key(const char *what) { return QStringLiteral("jeffdrive-test-%1-%2").arg(QCoreApplication::applicationPid()).arg(QLatin1String(what)); }

private Q_SLOTS:
    void theSecondStartAsksTheFirstToShowItsWindowAndEnds()
    {
        SingleInstance first(key("a"));
        QVERIFY(first.start());
        QSignalSpy shown(&first, &SingleInstance::showRequested);
        SingleInstance second(key("a"));
        QVERIFY(!second.start());
        QTRY_COMPARE(shown.count(), 1);
        SingleInstance third(key("a"));
        QVERIFY(!third.start());
        QTRY_COMPARE(shown.count(), 2);
    }
    void differentKeysDoNotMeet()
    {
        SingleInstance one(key("b1")), two(key("b2"));
        QVERIFY(one.start());
        QVERIFY(two.start());
    }
    void aStartAfterTheFirstEndedIsTheFirstAgain()
    {
        {
            SingleInstance first(key("c"));
            QVERIFY(first.start());
        }
        SingleInstance again(key("c"));
        QVERIFY(again.start());
    }
    void theKeyIsOnePerUser()
    {
        QVERIFY(SingleInstance::defaultKey().startsWith("jeffdrive-"));
        QCOMPARE(SingleInstance::defaultKey(), SingleInstance::defaultKey());
    }
};

JD_TEST(SingleInstanceTests);
#include "singleinstance_test.moc"
