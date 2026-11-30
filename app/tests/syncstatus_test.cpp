#include "testmain.h"

#include "syncstatus.h"

#include <QTest>

using jd::SyncStatus;

namespace {
SyncStatus make(SyncStatus::State state)
{
    SyncStatus s;
    s.setUp = true;
    s.state = state;
    return s;
}
const QLocale en(QLocale::English, QLocale::UnitedStates);
}

class SyncStatusTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void upToDateWithGroupedCount()
    {
        SyncStatus s = make(SyncStatus::State::UpToDate);
        s.fileCount = 12480;
        QCOMPARE(s.sentence(en), QString::fromUtf8("Up to date · 12,480 files"));
    }
    void upToDateOneZeroAndHugeCounts()
    {
        SyncStatus s = make(SyncStatus::State::UpToDate);
        s.fileCount = 1;
        QCOMPARE(s.sentence(en), QString::fromUtf8("Up to date · 1 file"));
        s.fileCount = 0;
        QCOMPARE(s.sentence(en), QString::fromUtf8("Up to date · 0 files"));
        s.fileCount = Q_INT64_C(9223372036854775807);
        QCOMPARE(s.sentence(en), QString::fromUtf8("Up to date · 9,223,372,036,854,775,807 files"));
    }
    void numbersFollowTheLocale()
    {
        SyncStatus s = make(SyncStatus::State::UpToDate);
        s.fileCount = 12480;
        QCOMPARE(s.sentence(QLocale(QLocale::German, QLocale::Germany)), QString::fromUtf8("Up to date · 12.480 files"));
    }
    void syncingWithCountAndTime()
    {
        SyncStatus s = make(SyncStatus::State::Syncing);
        s.filesLeft = 214;
        s.secondsLeft = 360;
        QCOMPARE(s.sentence(en), QString::fromUtf8("Syncing 214 files · about 6 minutes left"));
    }
    void syncingOneFileUnknownTimeAndNothingLeft()
    {
        SyncStatus s = make(SyncStatus::State::Syncing);
        s.filesLeft = 1;
        s.secondsLeft = 20;
        QCOMPARE(s.sentence(en), QString::fromUtf8("Syncing 1 file · less than a minute left"));
        s.filesLeft = 214;
        s.secondsLeft = -1;
        QCOMPARE(s.sentence(en), QString("Syncing 214 files"));
        s.filesLeft = 0;
        QCOMPARE(s.sentence(en), QString("Syncing"));
    }
    void syncingHugeCounts()
    {
        SyncStatus s = make(SyncStatus::State::Syncing);
        s.filesLeft = Q_INT64_C(9223372036854775807);
        s.secondsLeft = Q_INT64_C(9223372036854775807);
        const QString text = s.sentence(en);
        QVERIFY2(text.startsWith("Syncing 9,223,372,036,854,775,807 files"), qPrintable(text));
        QVERIFY2(text.endsWith(" hours left"), qPrintable(text));
    }
    void timeLeftRoundsSensibly_data()
    {
        QTest::addColumn<qint64>("seconds");
        QTest::addColumn<QString>("text");
        QTest::newRow("zero") << qint64(0) << "less than a minute";
        QTest::newRow("59 s") << qint64(59) << "less than a minute";
        QTest::newRow("60 s") << qint64(60) << "about 1 minute";
        QTest::newRow("89 s") << qint64(89) << "about 1 minute";
        QTest::newRow("90 s") << qint64(90) << "about 2 minutes";
        QTest::newRow("6 min") << qint64(360) << "about 6 minutes";
        QTest::newRow("59 min") << qint64(3569) << "about 59 minutes";
        QTest::newRow("59.5 min") << qint64(3570) << "about 1 hour";
        QTest::newRow("1 h") << qint64(3600) << "about 1 hour";
        QTest::newRow("89.9 min") << qint64(5399) << "about 1 hour";
        QTest::newRow("90 min") << qint64(5400) << "about 2 hours";
        QTest::newRow("3 h") << qint64(3 * 3600) << "about 3 hours";
        QTest::newRow("a week") << qint64(7 * 24 * 3600) << "about 168 hours";
    }
    void timeLeftRoundsSensibly()
    {
        QFETCH(qint64, seconds);
        QFETCH(QString, text);
        QCOMPARE(jd::timeLeftText(seconds, en), text);
    }
    void pausedAndNotConnected()
    {
        QCOMPARE(make(SyncStatus::State::Paused).sentence(en), QString("Paused"));
        QCOMPARE(make(SyncStatus::State::NotConnected).sentence(en), QString("Not connected"));
        QVERIFY(make(SyncStatus::State::NotConnected).looksPaused());
        QVERIFY(make(SyncStatus::State::Paused).looksPaused());
        QVERIFY(!make(SyncStatus::State::NeedsYou).looksPaused());
    }
    void problemsUseTheRightForm()
    {
        SyncStatus s = make(SyncStatus::State::NeedsYou);
        s.problemCount = 1;
        QCOMPARE(s.sentence(en), QString("1 problem needs you"));
        s.problemCount = 3;
        QCOMPARE(s.sentence(en), QString("3 problems need you"));
        s.problemCount = 0;   // a problem state always has at least one
        QCOMPARE(s.sentence(en), QString("1 problem needs you"));
        s.problemCount = 1234567;
        QCOMPARE(s.sentence(en), QString("1,234,567 problems need you"));
    }
    void notSetUp()
    {
        SyncStatus s;
        QVERIFY(!s.setUp);
        QCOMPARE(s.sentence(en), QString("JeffDrive is not set up yet"));
    }
    void pausedDetailSaysWhenItEnds()
    {
        SyncStatus s = make(SyncStatus::State::Paused);
        const QDateTime now(QDate(2026, 11, 30), QTime(14, 20));
        QCOMPARE(s.detail(now, en), QString());   // until the person resumes
        s.pausedUntil = QDateTime(QDate(2026, 11, 30), QTime(15, 20));
        const QString same = s.detail(now, en);
        QVERIFY2(same.startsWith("Resumes at ") && same.contains(en.toString(QTime(15, 20), QLocale::ShortFormat)), qPrintable(same));
        s.pausedUntil = QDateTime(QDate(2026, 12, 1), QTime(6, 0));
        const QString next = s.detail(now, en);
        QVERIFY2(next.contains(en.toString(QDate(2026, 12, 1), QLocale::LongFormat)), qPrintable(next));
        s.state = SyncStatus::State::UpToDate;
        QCOMPARE(s.detail(now, en), QString());
    }
    void statusPageHeadlineReadsAsTheDesignDrawsIt()
    {
        SyncStatus s = make(SyncStatus::State::UpToDate);
        s.fileCount = 12480;
        QCOMPARE(s.headline(en), QString("Everything is up to date"));
        QCOMPARE(s.sentence(en), QString::fromUtf8("Up to date · 12,480 files"));   // the tray keeps the shorter one
        s = make(SyncStatus::State::NeedsYou);
        s.problemCount = 1;
        QCOMPARE(s.headline(en), QString("1 problem needs you"));
        s = make(SyncStatus::State::NotConnected);
        QCOMPARE(s.headline(en), QString("Not connected"));
        QCOMPARE(s.detail(QDateTime(), en), QString("JeffDrive will sync when the connection is back."));
        s = make(SyncStatus::State::Syncing);
        s.filesLeft = 214;
        s.secondsLeft = 360;
        QCOMPARE(s.headline(en), s.sentence(en));
        SyncStatus none;
        QCOMPARE(none.headline(en), QString("JeffDrive is not set up yet"));
    }
};

JD_TEST(SyncStatusTests);
#include "syncstatus_test.moc"
