#include "testmain.h"

#include "synccontroller.h"

#include <QSignalSpy>
#include <QTest>

using jd::SyncController;
using jd::SyncStatus;
using Choice = SyncController::PauseChoice;

namespace {
struct Rig {
    QDateTime now{QDate(2026, 11, 30), QTime(14, 20)};
    SyncController c{[this] { return now; }};
    Rig()
    {
        SyncStatus s;
        s.setUp = true;
        s.state = SyncStatus::State::Syncing;
        s.filesLeft = 214;
        s.secondsLeft = 360;
        c.setStatus(s);
    }
};
}

class SyncControllerTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void pausingForAnHourEndsAnHourFromNow()
    {
        Rig r;
        QSignalSpy changed(&r.c, &SyncController::changed);
        r.c.pause(Choice::OneHour);
        QCOMPARE(r.c.status().state, SyncStatus::State::Paused);
        QCOMPARE(r.c.status().pausedUntil, QDateTime(QDate(2026, 11, 30), QTime(15, 20)));
        QVERIFY(changed.count() >= 1);
    }
    void pausingUntilTomorrowEndsTomorrowAtSix()
    {
        Rig r;
        r.c.pause(Choice::UntilTomorrow);
        QCOMPARE(r.c.status().pausedUntil, QDateTime(QDate(2026, 12, 1), QTime(6, 0)));
        // late at night "tomorrow" is still the next calendar day
        r.now = QDateTime(QDate(2026, 12, 31), QTime(23, 59));
        r.c.resume();
        r.c.pause(Choice::UntilTomorrow);
        QCOMPARE(r.c.status().pausedUntil, QDateTime(QDate(2027, 1, 1), QTime(6, 0)));
    }
    void pausingUntilResumedHasNoEnd()
    {
        Rig r;
        r.c.pause(Choice::UntilResumed);
        QCOMPARE(r.c.status().state, SyncStatus::State::Paused);
        QVERIFY(!r.c.status().pausedUntil.isValid());
        r.now = r.now.addDays(30);
        r.c.checkPauseExpired();
        QCOMPARE(r.c.status().state, SyncStatus::State::Paused);
    }
    void aTimedPauseEndsWhenItsTimeComes()
    {
        Rig r;
        r.c.pause(Choice::OneHour);
        r.now = r.now.addSecs(3599);
        r.c.checkPauseExpired();
        QCOMPARE(r.c.status().state, SyncStatus::State::Paused);
        r.now = r.now.addSecs(1);
        r.c.checkPauseExpired();
        QCOMPARE(r.c.status().state, SyncStatus::State::Syncing);   // back to what it was
        QCOMPARE(r.c.status().filesLeft, qint64(214));
        QVERIFY(!r.c.status().pausedUntil.isValid());
    }
    void resumeGoesBackToWhatItWas()
    {
        Rig r;
        r.c.pause(Choice::UntilResumed);
        r.c.pause(Choice::OneHour);   // choosing again while paused does not forget the old state
        r.c.resume();
        QCOMPARE(r.c.status().state, SyncStatus::State::Syncing);
        r.c.resume();   // nothing to resume
        QCOMPARE(r.c.status().state, SyncStatus::State::Syncing);
    }
    void nothingPausesBeforeADriveIsSetUp()
    {
        SyncController c;
        QSignalSpy changed(&c, &SyncController::changed);
        c.pause(Choice::OneHour);
        QCOMPARE(c.status().state, SyncStatus::State::UpToDate);
        QCOMPARE(changed.count(), 0);
    }
    void demoStates()
    {
        using S = SyncStatus::State;
        const QList<QPair<QString, S>> names = {{"uptodate", S::UpToDate}, {"syncing", S::Syncing}, {"paused", S::Paused}, {"needsyou", S::NeedsYou}, {"notconnected", S::NotConnected}};
        for (const auto &n : names) {
            SyncController c;
            QVERIFY(c.applyDemoState(n.first));
            QCOMPARE(c.status().state, n.second);
            QVERIFY(c.status().setUp);
            QVERIFY(!c.folder().isEmpty());
        }
        SyncController c;
        QVERIFY(!c.applyDemoState("bogus"));
        QVERIFY(!c.status().setUp);
    }
    void nothingIsMadeUpByDefault()
    {
        SyncController c;
        QVERIFY(!c.status().setUp);
        QVERIFY(c.folder().isEmpty());
        QVERIFY(c.recentFiles().isEmpty());
    }
};

JD_TEST(SyncControllerTests);
#include "synccontroller_test.moc"
