#include "testmain.h"

#include "appshell.h"
#include "appsettings.h"
#include "conflictnotice.h"
#include "teststore.h"

#include "app/filescreen.h"

#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using jd::ConflictCopy;
using jd::ConflictNotice;

namespace {
ConflictCopy copy(const char *c, const char *o) { return {QString::fromUtf8(c), QString::fromUtf8(o)}; }
}

class ConflictNoticeTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void oneCopyIsOneNoticeThatNamesBothFiles()
    {
        ConflictNotice n(0);
        QSignalSpy spy(&n, &ConflictNotice::noticeReady);
        n.add({copy("Budget (conflict from Laptop).xlsx", "Budget.xlsx")});
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.first().at(1).toString(),
                 QString("Two versions of Budget.xlsx were kept. The other one is saved as Budget (conflict from Laptop).xlsx."));
        QVERIFY(!spy.first().at(0).toString().isEmpty());
        QTest::qWait(60);   // (nothing more follows)
        QCOMPARE(spy.count(), 1);
    }
    void manyCopiesInOneSyncAreOneNotice()
    {
        ConflictNotice n(0);
        QSignalSpy spy(&n, &ConflictNotice::noticeReady);
        n.add({copy("a (c).txt", "a.txt"), copy("b (c).txt", "b.txt")});
        n.add({copy("c (c).txt", "c.txt")});
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.first().at(1).toString(), QString("3 files were changed in two places. Both versions of each were kept."));
        QTest::qWait(60);
        QCOMPARE(spy.count(), 1);
    }
    void aNoticeWaitsForTheQuietAfterTheLastCopy()
    {
        ConflictNotice n(100000);   // (never, in this test)
        QSignalSpy spy(&n, &ConflictNotice::noticeReady);
        n.add({copy("a (c).txt", "a.txt")});
        QTest::qWait(30);
        QCOMPARE(spy.count(), 0);
    }
    void nothingComesWhenItIsSwitchedOff()
    {
        ConflictNotice n(0);
        QSignalSpy spy(&n, &ConflictNotice::noticeReady);
        n.setEnabled(false);
        n.add({copy("a (c).txt", "a.txt")});
        QTest::qWait(60);
        QCOMPARE(spy.count(), 0);
        n.setEnabled(true);   // (what came while it was off is not said later)
        QTest::qWait(60);
        QCOMPARE(spy.count(), 0);
        n.add({copy("b (c).txt", "b.txt")});
        QTRY_COMPARE(spy.count(), 1);
    }
    void aCopyWaitingWhenItIsSwitchedOffIsDropped()
    {
        ConflictNotice n(50);
        QSignalSpy spy(&n, &ConflictNotice::noticeReady);
        n.add({copy("a (c).txt", "a.txt")});
        n.setEnabled(false);
        QTest::qWait(150);
        QCOMPARE(spy.count(), 0);
    }
    void theBridgeSaysEachNewCopyOnce()
    {
        jdtest::Rig r(0, false);
        QSignalSpy spy(r.bridge.get(), &jd::RunnerBridge::conflictCopiesKept);
        jd::RunnerStatus st;
        st.state = jd::RunState::Syncing;
        jd::Problem p;
        p.kind = jd::ProblemKind::ConflictKept;
        p.path = "notes/plan (conflict from Laptop).txt";
        p.otherPath = "notes/plan.txt";
        st.problems.push_back(p);
        r.bridge->offer(st);
        QCOMPARE(spy.count(), 1);
        const auto first = spy.first().at(0).value<QList<ConflictCopy>>();
        QCOMPARE(first.size(), 1);
        QCOMPARE(first.first().copy, QString("plan (conflict from Laptop).txt"));   // (names, not paths)
        QCOMPARE(first.first().original, QString("plan.txt"));
        r.bridge->offer(st);   // the same status again: the same copy is not new
        QCOMPARE(spy.count(), 1);
        jd::Problem q = p;
        q.path = "notes/other (conflict from Laptop).txt";
        q.otherPath = "notes/other.txt";
        st.problems.push_back(q);
        r.bridge->offer(st);
        QCOMPARE(spy.count(), 2);
        QCOMPARE(spy.last().at(0).value<QList<ConflictCopy>>().size(), 1);   // (only the new one)
        // a problem that is not a kept copy says nothing
        jd::Problem other;
        other.kind = jd::ProblemKind::DiskFull;
        st.problems.push_back(other);
        r.bridge->offer(st);
        QCOMPARE(spy.count(), 2);
    }
    void theShellShowsTheNoticeOnceAndClickingItOpensStatus()
    {
        QTemporaryDir tmp;
        QSettings store(tmp.filePath("s.ini"), QSettings::IniFormat);
        jd::AppSettings settings(&store, std::make_shared<jd::MemorySecretStore>());
        jd::AppShell shell(false);
        shell.setAppSettings(&settings);
        shell.conflictNotices()->setQuietMs(0);
        QSignalSpy spy(&shell, &jd::AppShell::noticeShown);
        shell.conflictNotices()->add({copy("a (c).txt", "a.txt"), copy("b (c).txt", "b.txt")});
        QTRY_COMPARE(spy.count(), 1);
        QCOMPARE(spy.first().at(1).toString(), QString("2 files were changed in two places. Both versions of each were kept."));
        shell.window()->showPage("settings");
        shell.noticeClicked();
        QCOMPARE(shell.window()->screen()->currentPage(), QString("status"));
        // switched off in the settings: no notice
        settings.setConflictNotice(false);
        shell.conflictNotices()->add({copy("c (c).txt", "c.txt")});
        QTest::qWait(60);
        QCOMPARE(spy.count(), 1);
        settings.setConflictNotice(true);
        shell.conflictNotices()->add({copy("d (c).txt", "d.txt")});
        QTRY_COMPARE(spy.count(), 2);
        QCOMPARE(spy.last().at(1).toString(), QString("Two versions of d.txt were kept. The other one is saved as d (c).txt."));
    }
};

JD_TEST(ConflictNoticeTests);

#include "conflictnotice_test.moc"
