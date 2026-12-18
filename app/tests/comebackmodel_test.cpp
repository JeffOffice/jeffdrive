#include "testmain.h"

#include "comebackmodel.h"

#include <QSignalSpy>
#include <QTest>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

using jd::ChoiceAnswer;
using jd::ChoiceFailure;
using jd::ComebackModel;
using jd::IssueKind;

namespace {

// What the engine would do, as a test wants it: answers from a script, and can be held until the test lets it go.
class FakeBackend : public jd::ComebackBackend {
public:
    jd::ChoiceAnswer deleteHere(const QStringList &paths) override { return run(paths, false); }
    jd::ChoiceAnswer keepAsCopies(const QStringList &paths) override { return run(paths, true); }
    void release()
    {
        std::lock_guard<std::mutex> lock(m);
        open = true;
        cv.notify_all();
    }
    QStringList failPaths;          // these stay, with a sentence
    bool holdUntilReleased = false;
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    std::atomic<int> calls{0};
    QStringList lastPaths;
    bool lastKeep = false;
    std::thread::id lastThread;

private:
    jd::ChoiceAnswer run(const QStringList &paths, bool keep)
    {
        std::unique_lock<std::mutex> lock(m);
        ++calls;
        lastPaths = paths;
        lastKeep = keep;
        lastThread = std::this_thread::get_id();
        if (holdUntilReleased) cv.wait(lock, [this] { return open; });
        jd::ChoiceAnswer a;
        for (const QString &p : paths) {
            if (failPaths.contains(p)) a.failed.push_back({p, QStringLiteral("The system would not move it to the Trash.")});
            else a.done << p;
        }
        return a;
    }
};

} // namespace

class ComebackModelTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void pathsArriveAndAskForTheNoticeOnce()
    {
        ComebackModel m;
        QSignalSpy notice(&m, &ComebackModel::noticeWanted);
        QSignalSpy changed(&m, &ComebackModel::awaitingChanged);
        m.setAwaiting({"a.txt", "b/c.txt"});
        QCOMPARE(m.awaiting(), QStringList({"a.txt", "b/c.txt"}));
        QCOMPARE(notice.count(), 1);
        QCOMPARE(changed.count(), 1);
        m.setAwaiting({"a.txt", "b/c.txt"});   // (the engine says the same again)
        QCOMPARE(notice.count(), 1);
        QCOMPARE(changed.count(), 1);
        m.setAwaiting({"b/c.txt"});            // (fewer: nothing new to ask)
        QCOMPARE(notice.count(), 1);
        QCOMPARE(changed.count(), 2);
        m.setAwaiting({"b/c.txt", "d.txt"});   // (a new file waits: the notice again, for all of them)
        QCOMPARE(notice.count(), 2);
    }
    void anEmptyListClearsAndEndsTheNotice()
    {
        ComebackModel m;
        m.setAwaiting({"a.txt"});
        QSignalSpy changed(&m, &ComebackModel::awaitingChanged);
        QSignalSpy notice(&m, &ComebackModel::noticeWanted);
        m.setAwaiting({});
        QVERIFY(m.awaiting().isEmpty());
        QCOMPARE(changed.count(), 1);
        QCOMPARE(notice.count(), 0);
        QVERIFY(m.issues().empty());
        m.setAwaiting({"a.txt"});   // (it was cleared: waiting again is news)
        QCOMPARE(notice.count(), 1);
    }
    void reopenAsksForTheNoticeAgainOnlyWhileFilesWait()
    {
        ComebackModel m;
        QSignalSpy notice(&m, &ComebackModel::noticeWanted);
        m.reopen();
        QCOMPARE(notice.count(), 0);
        m.setAwaiting({"a.txt"});
        m.reopen();
        QCOMPARE(notice.count(), 2);
    }
    void deleteHereAnswersForAllOfThemOffTheWindowsThreadAndNeverWaitsForTheEngine()
    {
        FakeBackend b;
        b.holdUntilReleased = true;
        ComebackModel m(&b);
        m.setAwaiting({"a.txt", "b.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        m.deleteHere();   // (returns at once although the engine is held)
        QVERIFY(m.busy());
        m.deleteHere();   // (one answer at a time)
        m.keepAsCopies();
        QTRY_COMPARE(b.calls.load(), 1);
        QVERIFY(b.lastThread != std::this_thread::get_id());
        QCOMPARE(b.lastPaths, QStringList({"a.txt", "b.txt"}));
        QVERIFY(!b.lastKeep);
        QCOMPARE(answered.count(), 0);
        b.release();
        QTRY_COMPARE(answered.count(), 1);
        QVERIFY(!m.busy());
        QCOMPARE(b.calls.load(), 1);
        const auto a = answered.first().first().value<ChoiceAnswer>();
        QCOMPARE(a.done, QStringList({"a.txt", "b.txt"}));
        QVERIFY(a.failed.isEmpty());
        QVERIFY(m.failures().isEmpty());
    }
    void keepAsCopiesGoesToTheEngineAsKeep()
    {
        FakeBackend b;
        ComebackModel m(&b);
        m.setAwaiting({"a.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        m.keepAsCopies();
        QTRY_COMPARE(answered.count(), 1);
        QVERIFY(b.lastKeep);
    }
    void aPartialFailureIsListedWithItsSentenceAndTheFileStillWaits()
    {
        FakeBackend b;
        b.failPaths = {"b.txt"};
        ComebackModel m(&b);
        m.setAwaiting({"a.txt", "b.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        QSignalSpy notice(&m, &ComebackModel::noticeWanted);
        m.deleteHere();
        QTRY_COMPARE(answered.count(), 1);
        m.setAwaiting({"b.txt"});   // (what the engine says after: the one that stayed)
        QCOMPARE(m.failures(), QList<ChoiceFailure>({{"b.txt", "The system would not move it to the Trash."}}));
        QCOMPARE(notice.count(), 0);   // (no new notice for a file that was already asked about)
        bool failedRow = false, waitingRow = false;
        for (const jd::Issue &i : m.issues()) {
            if (i.kind == IssueKind::ChoiceFailed) {
                failedRow = i.path == "b.txt" && i.otherPath == "The system would not move it to the Trash.";
            }
            if (i.kind == IssueKind::AwaitingChoice) waitingRow = i.path == "b.txt";
        }
        QVERIFY(failedRow);
        QVERIFY(waitingRow);
        m.dismissFailures();
        QVERIFY(m.failures().isEmpty());
        for (const jd::Issue &i : m.issues()) QVERIFY(i.kind != IssueKind::ChoiceFailed);
    }
    void aFileTheEngineNoLongerHasWaitingIsNotSaidToStillWait()
    {
        FakeBackend b;
        b.failPaths = {"a.txt", "b.txt"};
        ComebackModel m(&b);
        m.setAwaiting({"a.txt", "b.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        m.deleteHere();
        QTRY_COMPARE(answered.count(), 1);
        m.setAwaiting({"a.txt"});   // (b changed since it was found: the engine dropped it)
        std::map<QString, bool> waits;
        for (const jd::Issue &i : m.issues())
            if (i.kind == IssueKind::ChoiceFailed) waits[i.path] = i.stillWaits;
        QCOMPARE(waits.size(), size_t(2));
        QVERIFY(waits["a.txt"]);
        QVERIFY(!waits["b.txt"]);
        m.setAwaiting({"a.txt", "b.txt"});   // (found again by a later walk: it waits again)
        for (const jd::Issue &i : m.issues())
            if (i.kind == IssueKind::ChoiceFailed) QVERIFY(i.stillWaits);
    }
    void aKeepThatDidNotHappenIsListedAndMarkedAsAKeep()
    {
        FakeBackend b;
        b.failPaths = {"b.txt"};
        ComebackModel m(&b);
        m.setAwaiting({"a.txt", "b.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        m.keepAsCopies();
        QTRY_COMPARE(answered.count(), 1);
        m.setAwaiting({"b.txt"});
        QCOMPARE(m.failures().size(), 1);
        QCOMPARE(m.failures().first().path, QString("b.txt"));
        int n = 0;
        for (const jd::Issue &i : m.issues())
            if (i.kind == IssueKind::ChoiceFailed) {
                ++n;
                QVERIFY(i.keepFailed);
            }
        QCOMPARE(n, 1);
        b.failPaths.clear();   // (a Delete Here afterwards is not a keep)
        m.deleteHere();
        QTRY_COMPARE(answered.count(), 2);
        QVERIFY(m.failures().isEmpty());
    }
    void aNewAnswerForgetsTheLastOnesFailures()
    {
        FakeBackend b;
        b.failPaths = {"a.txt"};
        ComebackModel m(&b);
        m.setAwaiting({"a.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        m.deleteHere();
        QTRY_COMPARE(answered.count(), 1);
        QCOMPARE(m.failures().size(), 1);
        b.failPaths.clear();
        m.deleteHere();
        QTRY_COMPARE(answered.count(), 2);
        QVERIFY(m.failures().isEmpty());
    }
    void withNoDriveAnAnswerSaysSoAndChangesNothing()
    {
        ComebackModel m;
        m.setAwaiting({"a.txt"});
        QSignalSpy answered(&m, &ComebackModel::answered);
        m.deleteHere();
        QTRY_COMPARE(answered.count(), 1);
        QVERIFY(!answered.first().first().value<ChoiceAnswer>().ran);
        QVERIFY(!m.busy());
        QCOMPARE(m.awaiting(), QStringList({"a.txt"}));
    }
    void nothingWaitingMeansNothingIsAsked()
    {
        FakeBackend b;
        ComebackModel m(&b);
        m.deleteHere();
        m.keepAsCopies();
        QTest::qWait(30);
        QCOMPARE(b.calls.load(), 0);
    }
    void issuesListEveryWaitingFileAndEveryHeldFile()
    {
        ComebackModel m;
        m.setAwaiting({"a.txt", "b.txt", "c.txt"});
        m.setNotBackedUp({"x.txt"}, "The drive could not be asked.");
        QSignalSpy issues(&m, &ComebackModel::issuesChanged);
        int waiting = 0, held = 0;
        for (const jd::Issue &i : m.issues()) {
            if (i.kind == IssueKind::AwaitingChoice) {
                ++waiting;
                QCOMPARE(i.count, qint64(3));
            }
            if (i.kind == IssueKind::HeldUnsure) {
                ++held;
                QCOMPARE(i.path, QString("x.txt"));
                QCOMPARE(i.otherPath, QString("The drive could not be asked."));
            }
        }
        QCOMPARE(waiting, 3);
        QCOMPARE(held, 1);
        m.setNotBackedUp({}, {});   // (the drive answered)
        QCOMPARE(issues.count(), 1);
        for (const jd::Issue &i : m.issues()) QVERIFY(i.kind != IssueKind::HeldUnsure);
    }
};

JD_TEST(ComebackModelTests);

#include "comebackmodel_test.moc"
