#include "testmain.h"

#include "markindex.h"

#include <QTest>

#include <string>

using jd::Mark;
using jd::MarkIndex;
using jd::MarkSnapshot;

namespace {

MarkSnapshot settled()
{
    MarkSnapshot s;
    s.firstScanDone = true;
    return s;
}

// 100,000 paths three folders deep ("d7/s3/f123.txt"): every one has three folders above it counting the drive's own.
std::string synthetic(int i) { return "d" + std::to_string(i % 50) + "/s" + std::to_string(i % 20) + "/f" + std::to_string(i) + ".txt"; }

}  // namespace

class MarkIndexTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void nothingListedAndSettledIsEverythingInSyncAndNothingIsStored()
    {
        MarkIndex idx;
        idx.update(settled());
        QVERIFY(idx.settled());
        QVERIFY(idx.listed().empty());
        QCOMPARE(idx.foldersWithTrouble(), size_t(0));
        QCOMPARE(idx.counterUpdates(), uint64_t(0));
        QVERIFY(idx.markOf("") == Mark::InSync);
        QVERIFY(idx.markOf("any/folder/file.txt") == Mark::InSync);
    }
    void beforeTheFirstScanOrWhileAPassRunsNothingIsCalledInSync()
    {
        MarkIndex idx;
        MarkSnapshot s;   // (no first scan yet)
        idx.update(s);
        QVERIFY(!idx.settled());
        QVERIFY(idx.markOf("a/b.txt") == Mark::Unknown);
        QVERIFY(idx.markOf("") == Mark::Syncing);   // the drive's folder says syncing
        s = settled();
        s.passRunning = true;
        idx.update(s);
        QVERIFY(idx.markOf("a/b.txt") == Mark::Unknown);
        QVERIFY(idx.markOf("") == Mark::Syncing);
        s = settled();
        s.truncated = true;   // (the list is a part of the changed paths)
        s.syncing = {"a/x.txt"};
        idx.update(s);
        QVERIFY(idx.markOf("other/y.txt") == Mark::Unknown);
        QVERIFY(idx.markOf("a/x.txt") == Mark::Syncing);   // (what is listed is still said)
        QVERIFY(idx.markOf("a") == Mark::Syncing);
    }
    void aFolderShowsTheWorstThingInsideIt()
    {
        MarkIndex idx;
        MarkSnapshot s = settled();
        s.waiting = {"a/w.txt"};
        s.syncing = {"a/b/s.txt", "c/s2.txt"};
        s.attention = {"a/b/kept (copy).txt", "a/b/kept.txt"};
        s.problem = {"a/p.txt", "a/b/s.txt"};   // (a path in two lists takes the worse)
        idx.update(s);
        QVERIFY(idx.markOf("a/b/s.txt") == Mark::Problem);
        QVERIFY(idx.markOf("a/b/kept.txt") == Mark::Attention);
        QVERIFY(idx.markOf("a/w.txt") == Mark::Waiting);
        QVERIFY(idx.markOf("a/b") == Mark::Problem);
        QVERIFY(idx.markOf("a") == Mark::Problem);
        QVERIFY(idx.markOf("c") == Mark::Syncing);
        QVERIFY(idx.markOf("") == Mark::Problem);
        QVERIFY(idx.markOf("d") == Mark::InSync);       // a folder with nothing listed inside
        QVERIFY(idx.markOf("a/fine.txt") == Mark::InSync);
        // Only trouble shows: a, a/b, c, and the drive's folder.
        QCOMPARE(idx.foldersWithTrouble(), size_t(4));
    }
    void aWaitingFileAloneIsWaitingAndAttentionBeatsSyncing()
    {
        MarkIndex idx;
        MarkSnapshot s = settled();
        s.waiting = {"x/w.txt"};
        s.syncing = {"y/s.txt"};
        s.attention = {"y/k.txt"};
        idx.update(s);
        QVERIFY(idx.markOf("x") == Mark::Waiting);
        QVERIFY(idx.markOf("y") == Mark::Attention);
        QVERIFY(idx.markOf("") == Mark::Attention);
    }
    void leftOutNamesAreNeverMarkedAndNeverColorAFolder()
    {
        MarkIndex idx;
        idx.setLeaveOut({"*.tmp", "node_modules"});
        MarkSnapshot s = settled();
        s.syncing = {"a/b.tmp", "node_modules/x/y.js", "a/real.txt"};
        s.problem = {"z/c.tmp"};
        idx.update(s);
        QVERIFY(idx.markOf("a/b.tmp") == Mark::LeftOut);
        QVERIFY(idx.markOf("node_modules/x/y.js") == Mark::LeftOut);
        QVERIFY(idx.markOf("node_modules") == Mark::LeftOut);
        QVERIFY(idx.markOf("a") == Mark::Syncing);   // from real.txt only
        QVERIFY(idx.markOf("z") == Mark::InSync);    // its only trouble is a left-out name
        QCOMPARE(idx.listed().size(), size_t(1));
    }
    void aHundredThousandPathsCostOneCountPerFolderAboveEachAndOneMatchEach()
    {
        MarkIndex idx;
        idx.setLeaveOut({"*.tmp"});
        MarkSnapshot s = settled();
        const int n = 100000;
        for (int i = 0; i < n; ++i) s.syncing.push_back(synthetic(i));
        idx.update(s);
        // Work, counted (no timing): 3 counts a path (d, d/s, and the drive's folder), one Leave Out match a path.
        QCOMPARE(idx.counterUpdates(), uint64_t(3) * n);
        QCOMPARE(idx.leaveOutChecks(), uint64_t(n));
        QCOMPARE(idx.listed().size(), size_t(n));
        // 50 folders d0..d49, and below each the s folders its paths use: i%50 and i%20 are tied (gcd 10), so 50 * 2 = 100 of them, plus the root.
        QCOMPARE(idx.foldersWithTrouble(), size_t(50 + 100 + 1));
        // A query is one lookup and one match: no counting.
        const uint64_t before = idx.counterUpdates();
        const uint64_t checks = idx.leaveOutChecks();
        QVERIFY(idx.markOf("d7") == Mark::Syncing);
        QVERIFY(idx.markOf("d7/s7") == Mark::Syncing);
        QVERIFY(idx.markOf(synthetic(7)) == Mark::Syncing);
        QVERIFY(idx.markOf("d7/s3") == Mark::InSync);   // (no path uses that folder: i % 50 == 7 gives i % 20 of 7 or 17)
        QCOMPARE(idx.counterUpdates(), before);
        QCOMPARE(idx.leaveOutChecks(), checks + 4);
        // One problem among them: the folders above it show it, their siblings still say syncing.
        s.problem = {synthetic(12345)};
        idx.update(s);
        QVERIFY(idx.markOf("d45/s5") == Mark::Problem);
        QVERIFY(idx.markOf("d45") == Mark::Problem);
        QVERIFY(idx.markOf("d44") == Mark::Syncing);
        // Everything in sync: nothing stored, and the empty update counts nothing.
        const uint64_t work = idx.counterUpdates();
        idx.update(settled());
        QVERIFY(idx.listed().empty());
        QCOMPARE(idx.foldersWithTrouble(), size_t(0));
        QCOMPARE(idx.counterUpdates(), work);
        QVERIFY(idx.markOf("d7/s7") == Mark::InSync);
    }
};

JD_TEST(MarkIndexTests);

#include "markindex_test.moc"
