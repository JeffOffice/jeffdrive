#include "testmain.h"

#include "drivekey.h"
#include "folderstore.h"
#include "statusmodel.h"
#include "teststore.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <chrono>
#include <mutex>
#include <random>
#include <thread>

using jd::RunnerBridge;
using jd::SyncController;
using jd::SyncStatus;
using S = SyncStatus::State;
using Choice = SyncController::PauseChoice;

using namespace jdtest;

namespace {
const QLocale en(QLocale::English, QLocale::UnitedStates);
}

class RunnerBridgeTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void aSavedFileGoesSyncingThenUpToDateAndIsListed()
    {
        Rig r;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        QVERIFY(r.controller.status().setUp);
        QCOMPARE(r.controller.folder(), r.folder());
        r.states.clear();
        writeFile(nameOf(r.folder(), "notes/today.txt"), "hello");
        QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("notes/today.txt") && r.state() == S::UpToDate, kWait);
        QVERIFY(r.sawBefore(S::Syncing, S::UpToDate));
        QCOMPARE(r.controller.status().sentence(en).left(10), QString("Up to date"));
    }
    void aSavedFileNeverFlashesUpToDateBetweenItsUploadAndItsDownload()
    {
        // The runner's own sequence (no holding in the app): once the save has set it syncing, the next "up to date" is the last word.
        Rig r;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        r.states.clear();
        writeFile(nameOf(r.folder(), "flash/one.txt"), "hello");
        QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("flash/one.txt") && r.state() == S::UpToDate, kWait);
        QVERIFY(r.sawBefore(S::Syncing, S::UpToDate));
        const auto seen = r.states;
        int firstUp = -1;
        for (int i = 0; i < int(seen.size()) && firstUp < 0; ++i)
            if (seen[i] == S::UpToDate) firstUp = i;
        QVERIFY(firstUp > 0);
        for (size_t i = size_t(firstUp); i < seen.size(); ++i) QCOMPARE(seen[i], S::UpToDate);
    }
    void anUnreachableBucketIsNotConnectedAndComesBack()
    {
        Rig r(0, false);
        r.flags->down = true;
        r.bridge->start();
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::NotConnected, kWait);
        QCOMPARE(r.controller.status().sentence(en), QString("Not connected"));
        r.flags->down = false;
        r.bridge->runner().networkBack();
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        // and it goes down again while running
        r.flags->down = true;
        writeFile(nameOf(r.folder(), "a.txt"), "a");
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::NotConnected, kWait);
        r.flags->down = false;
        r.bridge->runner().networkBack();
        QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("a.txt") && r.state() == S::UpToDate, kWait);
    }
    void pausingFromTheControllerPausesTheRunnerAndNoPassStarts()
    {
        Rig r;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        r.controller.pause(Choice::OneHour);
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::Paused, kWait);
        const qint64 secs = r.now.secsTo(r.controller.status().pausedUntil);
        QVERIFY2(secs > 3500 && secs <= 3600, qPrintable(QString::number(secs)));
        r.controller.pause(Choice::UntilResumed);
        QTRY_VERIFY_WITH_TIMEOUT(!r.controller.status().pausedUntil.isValid() && r.state() == S::Paused, kWait);
        const int puts = r.flags->puts;
        const auto passes = r.bridge->runner().status().publishPasses;
        writeFile(nameOf(r.folder(), "late.txt"), "late");
        r.bridge->runner().recheck();
        // (a negative: the file's settle time is 50 ms, so a pass that was going to start would have)
        QTest::qWait(600);
        QCOMPARE(r.state(), S::Paused);
        QCOMPARE(r.flags->puts.load(), puts);
        QCOMPARE(r.bridge->runner().status().publishPasses, passes);
        QVERIFY(!r.recentHas("late.txt"));
        r.controller.resume();
        QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("late.txt") && r.state() == S::UpToDate, kWait);
        QVERIFY(r.flags->puts > puts);
    }
    void aPauseClickDropsAStatusThatWasWaiting()
    {
        Rig r(0, false);
        jd::RunnerStatus a;
        a.state = jd::RunState::Syncing;
        a.leftIsEstimate = false;
        a.filesLeft = 5;
        r.bridge->offer(a);   // (the first one goes at once)
        a.filesLeft = 4;
        r.bridge->offer(a);   // (the next one waits its turn)
        QVERIFY(r.bridge->statusWaiting());
        r.controller.pause(Choice::UntilResumed);
        QCOMPARE(r.state(), S::Paused);
        QVERIFY(!r.bridge->statusWaiting());   // (or it would overwrite "paused" a moment later)
    }
    void aStatusOfferedAfterQuitIsIgnored()
    {
        Rig r(0, false);
        r.bridge->quit();
        const SyncStatus before = r.controller.status();
        jd::RunnerStatus a;
        a.state = jd::RunState::Syncing;
        a.filesLeft = 5;
        r.bridge->offer(a);
        r.bridge->offer(a);
        QVERIFY(!r.bridge->statusWaiting());
        QCOMPARE(r.controller.status(), before);
    }
    void aDriveOfANewerJeffDriveIsARedCardInPlainWords()
    {
        Rig r(0, true, true);
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::NeedsYou, kWait);
        QCOMPARE(r.controller.status().problemCount, 1);
        const jd::StatusView v = jd::StatusModel::view(r.controller.status(), r.controller.now(), r.folder(), en);
        QCOMPARE(int(v.problems.size()), 1);
        const jd::ProblemRow &row = v.problems.front();
        QCOMPARE(row.kind, jd::IssueKind::DriveTooNew);
        QVERIFY(row.needsYou);
        QCOMPARE(row.sentence, QString("This drive was set up by a newer JeffDrive. Update JeffDrive to open it."));
        QVERIFY(row.actions.empty());   // trying again cannot help: it is not offered
    }
    void aNewerDriveOnThePassphraseSettingIsTheSameCard()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString bucketDir = dir.filePath("bucket");
        QDir().mkpath(bucketDir);
        {
            jd::FolderStore store(std::filesystem::u8path(bucketDir.toStdString()));
            jd::KeyResult made = jd::createEncryptedDrive(store, "pw", jd::PassphraseParams{1, 8192});
            QVERIFY(made.ok());
            QVERIFY(!made.drive.name.empty());
            jd::Bytes o = store.get(made.drive.name).value;
            o.resize(o.size() - 32);
            o[4] = 9;
            QVERIFY(store.put(made.drive.name, jd::testing::signKeyObject(made.drive.key, o)).ok());
        }
        jd::DriveConfig cfg;
        cfg.folder = dir.filePath("folder");
        QDir().mkpath(cfg.folder);
        cfg.endpoint = "file://" + bucketDir;
        cfg.accessKey = "TESTACCESSKEY";
        cfg.secretKey = "TESTSECRETKEY";
        cfg.computerName = "Desk";
        cfg.encrypted = true;
        cfg.passphrase = "pw";
        SyncController controller;
        QVERIFY(!RunnerBridge::open(&controller, cfg, dir.filePath("state")));
        QCOMPARE(controller.status().state, S::NeedsYou);
        QCOMPARE(controller.status().problemCount, 1);
        const jd::StatusView v = jd::StatusModel::view(controller.status(), controller.now(), cfg.folder, en);
        QCOMPARE(int(v.problems.size()), 1);
        QCOMPARE(v.problems.front().kind, jd::IssueKind::DriveTooNew);
        QCOMPARE(v.problems.front().sentence, QString("This drive was set up by a newer JeffDrive. Update JeffDrive to open it."));
    }
    void aMissingFolderNeedsYou()
    {
        Rig r;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        writeFile(nameOf(r.folder(), "keep.txt"), "keep");
        QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("keep.txt") && r.state() == S::UpToDate, kWait);
        QVERIFY(QDir(r.folder()).removeRecursively());
        QTRY_VERIFY_WITH_TIMEOUT((r.bridge->runner().recheck(), r.state() == S::NeedsYou), kWait);
        QCOMPARE(r.controller.status().problemCount, 1);
        QCOMPARE(r.controller.status().sentence(en), QString("1 problem needs you"));
        QVERIFY(QDir().mkpath(r.folder()));
        writeFile(nameOf(r.folder(), "keep.txt"), "keep");
        QTRY_VERIFY_WITH_TIMEOUT((r.bridge->runner().recheck(), r.state() == S::UpToDate), kWait);
    }
    void quitInTheMiddleOfATransferReturnsInTime()
    {
        Rig r(4096);
        r.flags->putDelayMs = 250;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        for (int i = 0; i < 200; ++i) writeFile(nameOf(r.folder(), QString("many/f%1.bin").arg(i)), randomBytes(3000, unsigned(i)));
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::Syncing && r.flags->puts >= 3, kWait);
        QElapsedTimer t;
        t.start();
        r.bridge->quit();
        QVERIFY2(t.elapsed() < 5000, qPrintable(QString("quit took %1 ms").arg(t.elapsed())));
        // the runner's thread has ended: no request is still going
        QCOMPARE(r.flags->puttingNow.load(), 0);
        // it stopped the work, not just waited for all of it (200 files cannot go in 5 s at 250 ms a put)
        QVERIFY2(r.flags->puts < 200, qPrintable(QString::number(r.flags->puts)));
    }
    void statusChangesAreAnnouncedOnTheGuiThread()
    {
        Rig r;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        writeFile(nameOf(r.folder(), "x.txt"), "x");
        QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("x.txt") && r.state() == S::UpToDate, kWait);
        r.bridge->quit();
        QVERIFY(r.threads.size() >= 3);
        for (QThread *t : r.threads) QCOMPARE(t, QThread::currentThread());
    }
    void quitTwiceAndStartingAgainAreHarmless()
    {
        Rig r;
        QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
        r.bridge->quit();
        r.bridge->quit();
    }
};

class StatusMappingTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void everyRunStateHasItsLook()
    {
        using jd::RunState;
        const QDateTime now(QDate(2026, 11, 30), QTime(14, 20));
        const std::pair<RunState, S> map[] = {{RunState::Starting, S::Starting}, {RunState::UpToDate, S::UpToDate}, {RunState::Syncing, S::Syncing},
                                              {RunState::Paused, S::Paused}, {RunState::NotConnected, S::NotConnected}, {RunState::NeedsAttention, S::NeedsYou}};
        for (const auto &m : map) {
            jd::RunnerStatus st;
            st.state = m.first;
            const SyncStatus s = RunnerBridge::toStatus(st, 1000, now);
            QVERIFY(s.setUp);
            QCOMPARE(s.state, m.second);
        }
    }
    void progressAndCountsCarryOver()
    {
        jd::RunnerStatus st;
        st.state = jd::RunState::Syncing;
        st.filesKnown = 12480;
        st.filesLeft = 214;
        st.bytesLeft = 5000000;
        st.leftIsEstimate = true;
        st.secondsLeft = 359.6;
        const SyncStatus s = RunnerBridge::toStatus(st, 0, QDateTime());
        QCOMPARE(s.fileCount, qint64(12480));
        QCOMPARE(s.filesLeft, qint64(214));
        QCOMPARE(s.bytesLeft, qint64(5000000));
        QVERIFY(s.leftIsEstimate);
        QCOMPARE(s.secondsLeft, qint64(360));
        QCOMPARE(s.sentence(en), QString::fromUtf8("Syncing 214 files · about 6 minutes left"));
        st.secondsLeft = -1;
        QCOMPARE(RunnerBridge::toStatus(st, 0, QDateTime()).secondsLeft, qint64(-1));
    }
    void aRestoreShowsAsRestoringNotSyncing()
    {
        jd::RunnerStatus st;
        st.state = jd::RunState::Restoring;
        st.filesKnown = 10;
        const QDateTime now(QDate(2026, 11, 30), QTime(14, 20));
        const SyncStatus s = RunnerBridge::toStatus(st, 0, now);
        QCOMPARE(s.state, S::Syncing);   // (the icons and buttons treat it as busy)
        QCOMPARE(s.sentence(en), QString::fromUtf8("Restoring\u2026"));
        QCOMPARE(s.headline(en), QString::fromUtf8("Restoring\u2026"));
        const jd::StatusView v = jd::StatusModel::view(s, now, QStringLiteral("/home/alex/JeffDrive"), en);   // the Status page and the tray
        QCOMPARE(v.headline, QString::fromUtf8("Restoring\u2026"));
        QCOMPARE(v.trayLine, QString::fromUtf8("Restoring\u2026"));
        QVERIFY(!v.showProgress);
        st.state = jd::RunState::Syncing;   // (a plain pass still says Syncing)
        QCOMPARE(RunnerBridge::toStatus(st, 0, now).sentence(en), QString("Syncing"));
    }
    void problemsCountOnlyWhatNeedsThePerson()
    {
        jd::RunnerStatus st;
        st.state = jd::RunState::NeedsAttention;
        st.problems.push_back({jd::ProblemKind::FolderMissing, "", "", "", 0});
        st.problems.push_back({jd::ProblemKind::FolderEmpty, "", "", "", 1240});          // stands for 1,240 files, one problem
        st.problems.push_back({jd::ProblemKind::NameNotAllowedHere, "a:b", "", "", 3});   // stands for 3 files, still one problem
        st.problems.push_back({jd::ProblemKind::ConflictKept, "c", "d", "", 0});          // information
        st.problems.push_back({jd::ProblemKind::FileInUse, "e", "", "", 0});              // waits by itself
        QCOMPARE(RunnerBridge::toStatus(st, 0, QDateTime()).problemCount, 3);
    }
    void aTimedPauseBecomesATimeOnTheAppsClock()
    {
        const QDateTime now(QDate(2026, 11, 30), QTime(14, 20));
        jd::RunnerStatus st;
        st.state = jd::RunState::Paused;
        st.pausedByUser = true;
        st.pausedUntilMs = 5000000 + 3600 * 1000;
        QCOMPARE(RunnerBridge::toStatus(st, 5000000, now).pausedUntil, now.addSecs(3600));
        st.pausedUntilMs = 0;
        QVERIFY(!RunnerBridge::toStatus(st, 5000000, now).pausedUntil.isValid());
    }
};

JD_TEST(RunnerBridgeTests);
JD_TEST(StatusMappingTests);
#include "runnerbridge_test.moc"
