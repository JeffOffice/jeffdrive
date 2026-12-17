#include "testmain.h"

#include "emblembackend.h"
#include "emblemmarks.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using jd::EmblemBackend;
using jd::FileMarks;
using jd::MarkSettings;
using jd::MarkSnapshot;

namespace fs = std::filesystem;

namespace {

// The "disk" a fake backend writes to, and the count of its calls.
struct FakeDisk {
    std::mutex m;
    std::map<std::string, std::string> emblems;   // absolute path -> our emblem
    uint64_t calls = 0;
    std::vector<std::string> log;   // every path asked about
    bool failAll = false;
    bool vanish = false;           // each call deletes the file it is asked about, and fails (it was deleted while the call ran)
    int delayMs = 0;               // each call takes this long
    bool hang = false;             // each call waits until it is cancelled (or a second and a half has passed: a test must end)
    int lateStartMs = 0;           // a hanging call starts this late: a cancel sent before then finds no call to cancel
    bool inCall = false, cancelled = false;
    std::condition_variable cv;
    std::string get(const std::string &p)
    {
        std::lock_guard<std::mutex> lock(m);
        auto it = emblems.find(p);
        return it == emblems.end() ? std::string() : it->second;
    }
    size_t size()
    {
        std::lock_guard<std::mutex> lock(m);
        return emblems.size();
    }
    void set(bool FakeDisk::*flag, bool value)
    {
        std::lock_guard<std::mutex> lock(m);
        this->*flag = value;
    }
    std::vector<std::string> paths()
    {
        std::lock_guard<std::mutex> lock(m);
        return log;
    }
    void mark(const std::string &p, const std::string &emblem)
    {
        std::lock_guard<std::mutex> lock(m);
        emblems[p] = emblem;
    }
    bool waiting()
    {
        std::lock_guard<std::mutex> lock(m);
        return inCall;
    }
    uint64_t callCount()
    {
        std::lock_guard<std::mutex> lock(m);
        return calls;
    }
};

class FakeBackend : public EmblemBackend {
public:
    explicit FakeBackend(std::shared_ptr<FakeDisk> d) : d_(std::move(d)) {}
    Result apply(const std::string &path, const std::string &emblem) override
    {
        std::unique_lock<std::mutex> lock(d_->m);
        ++d_->calls;
        d_->log.push_back(path);
        if (d_->hang) {
            if (d_->lateStartMs > 0) {
                const int ms = d_->lateStartMs;
                lock.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                lock.lock();
            }
            d_->inCall = true;
            d_->cancelled = false;
            d_->cv.wait_for(lock, std::chrono::milliseconds(1500), [&] { return d_->cancelled; });
            d_->inCall = false;
            return Result::Failed;
        }
        if (d_->delayMs > 0) {
            const int ms = d_->delayMs;
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            lock.lock();
        }
        std::error_code ec;
        if (d_->vanish && fs::is_regular_file(fs::u8path(path), ec)) {
            fs::remove(fs::u8path(path), ec);
            return Result::Failed;
        }
        if (d_->failAll || !fs::exists(fs::u8path(path), ec)) return Result::Failed;
        auto it = d_->emblems.find(path);
        const std::string now = it == d_->emblems.end() ? std::string() : it->second;
        if (now == emblem) return Result::Unchanged;
        if (emblem.empty()) d_->emblems.erase(path);
        else d_->emblems[path] = emblem;
        return Result::Wrote;
    }
    void cancel() override
    {
        std::lock_guard<std::mutex> lock(d_->m);
        if (d_->inCall) {
            d_->cancelled = true;
            d_->cv.notify_all();
        }
    }

private:
    std::shared_ptr<FakeDisk> d_;
};

MarkSnapshot settled()
{
    MarkSnapshot s;
    s.firstScanDone = true;
    return s;
}

void touch(const QString &path)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) f.write("x");
}

MarkSettings quick()
{
    MarkSettings s;
    s.batchGapMs = 0;
    return s;
}

bool haveSessionBus()
{
    if (!qEnvironmentVariableIsEmpty("DBUS_SESSION_BUS_ADDRESS")) return true;
    return QFileInfo::exists(QStringLiteral("/run/user/%1/bus").arg(qulonglong(::getuid())));
}

QString name(const std::string &s) { return QString::fromStdString(s); }

// The real GIO metadata on temporary paths: what the test sets is cleared again when it ends, on every path out of it (a failed QVERIFY too).
struct RealGio {
    QString gio;
    QStringList paths;
    const char *why = "";
    bool ready(const QString &)
    {
        if (!haveSessionBus()) { why = "no session bus: the fake backend above is all that is tested"; return false; }
        if (!jd::makeSystemEmblemBackend({"x"})) { why = "no GIO library on this computer"; return false; }
        gio = QStandardPaths::findExecutable("gio");
        if (gio.isEmpty()) { why = "no gio program to read the marks back with"; return false; }
        return true;
    }
    void track(const QStringList &p) { paths << p; }
    int set(const QString &path, const QString &emblem) { return QProcess::execute(gio, {"set", "-t", "stringv", path, "metadata::emblems", emblem}); }
    QStringList read(const QString &path)
    {
        QProcess p;
        p.start(gio, {"info", "-a", "metadata::emblems", path});
        p.waitForFinished(20000);
        const QString out = QString::fromUtf8(p.readAllStandardOutput());
        QStringList names;
        const int at = out.indexOf("metadata::emblems:");
        if (at >= 0) {
            QString rest = out.mid(at + int(std::strlen("metadata::emblems:"))).trimmed();
            if (rest.startsWith('[')) rest = rest.mid(1, rest.indexOf(']') - 1);
            for (const QString &n : rest.split(',', Qt::SkipEmptyParts)) names << n.trimmed();
        }
        return names;
    }
    void clear()
    {
        if (gio.isEmpty()) return;
        for (const QString &p : paths) QProcess::execute(gio, {"set", "-d", p, "metadata::emblems"});
    }
    ~RealGio() { clear(); }
};

}  // namespace

class EmblemMarksTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    QString m_folder, m_state;
    std::shared_ptr<FakeDisk> m_disk;

    std::unique_ptr<FileMarks> make(MarkSettings s, std::vector<std::string> leaveOut = {})
    {
        FileMarks::Options o;
        o.folder = m_folder.toStdString();
        o.journalPath = (m_state + "/file-marks.journal").toStdString();
        o.leaveOut = std::move(leaveOut);
        o.settings = s;
        o.backend = std::make_unique<FakeBackend>(m_disk);
        return std::make_unique<FileMarks>(std::move(o));
    }
    std::string at(const QString &rel) { return m_disk->get(rel.isEmpty() ? m_folder.toStdString() : (m_folder + "/" + rel).toStdString()); }
    // Starts it, lets its first walk end, and takes one look.
    void startAndLook(FileMarks &m, const MarkSnapshot &s)
    {
        m.start();
        m.waitIdle();   // (the walk)
        m.refresh(s, 0);
        m.waitIdle();
    }

    // A journal as a person's disk or another program may have left it: `lines` are "emblem<TAB>path" (the tab is written for you).
    void writeJournalFile(const QString &root, const QStringList &lines, const QByteArray &extra = QByteArray())
    {
        QFile f(m_state + "/file-marks.journal");
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(("#root=" + root + "\n").toUtf8());
        for (const QString &l : lines) f.write((l + "\n").toUtf8());
        f.write(extra);
    }
    // True when any path the backend was asked about is, once links and ".." are followed, outside the drive's folder.
    bool askedAboutAnythingOutside()
    {
        const QString inside = QFileInfo(m_folder).canonicalFilePath();
        for (const std::string &p : m_disk->paths()) {
            QString c = QFileInfo(name(p)).canonicalFilePath();
            if (c.isEmpty()) c = QFileInfo(QFileInfo(name(p)).absolutePath()).canonicalFilePath();
            if (c != inside && !c.startsWith(inside + "/")) return true;
        }
        return false;
    }

private Q_SLOTS:
    void init()
    {
        QVERIFY(m_tmp.isValid());
        QDir(m_tmp.path()).removeRecursively();
        QDir().mkpath(m_tmp.path() + "/drive");
        QDir().mkpath(m_tmp.path() + "/state");
        m_folder = m_tmp.path() + "/drive";
        m_state = m_tmp.path() + "/state";
        m_disk = std::make_shared<FakeDisk>();
        QDir().mkpath(m_folder + "/a/b");
        QDir().mkpath(m_folder + "/c");
        touch(m_folder + "/a/b/f.txt");
        touch(m_folder + "/a/g.txt");
        touch(m_folder + "/c/h.txt");
        touch(m_folder + "/top.txt");
        touch(m_folder + "/.jd-abc-1");
        touch(m_folder + "/skip.tmp");
    }

    void bydefaultFoldersGetACheckAndFilesInSyncGetNothing()
    {
        auto m = make(quick(), {"*.tmp"});
        startAndLook(*m, settled());
        const std::string synced = MarkSettings().emblemSynced;
        QCOMPARE(name(at("")), name(synced));
        QCOMPARE(name(at("a")), name(synced));
        QCOMPARE(name(at("a/b")), name(synced));
        QCOMPARE(name(at("c")), name(synced));
        QCOMPARE(m_disk->size(), size_t(4));   // (no file, no ".jd-" file, no left-out name)
        QCOMPARE(m->counts().written, uint64_t(4));
        QCOMPARE(m->counts().queued, uint64_t(4));
        QCOMPARE(m->counts().walks, uint64_t(1));
        // Looking again at the same news writes nothing.
        m->refresh(settled(), 1);
        m->waitIdle();
        QCOMPARE(m->counts().queued, uint64_t(4));
        QCOMPARE(m_disk->callCount(), uint64_t(4));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void aFileThatIsSyncingOrInTroubleIsMarkedAndItsFoldersFollowThenItAllReturns()
    {
        auto m = make(quick());
        startAndLook(*m, settled());
        const MarkSettings d;
        MarkSnapshot s = settled();
        s.syncing = {"a/b/f.txt"};
        s.problem = {"c/h.txt"};
        s.passRunning = true;   // (a pass is running: no new check is written, what is listed shows)
        m->refresh(s, 1);
        m->waitIdle();
        QCOMPARE(name(at("a/b/f.txt")), name(d.emblemSyncing));
        QCOMPARE(name(at("a/b")), name(d.emblemSyncing));
        QCOMPARE(name(at("a")), name(d.emblemSyncing));
        QCOMPARE(name(at("c/h.txt")), name(d.emblemProblem));
        QCOMPARE(name(at("c")), name(d.emblemProblem));
        QCOMPARE(name(at("")), name(d.emblemProblem));   // the worst of what is inside
        QCOMPARE(m->counts().written, uint64_t(4 + 6));   // (the four checks, then six changes)
        // Settled again: the file marks come off and the folders go back to a check.
        m->refresh(settled(), 2);
        m->waitIdle();
        QCOMPARE(at("a/b/f.txt"), std::string());
        QCOMPARE(at("c/h.txt"), std::string());
        QCOMPARE(name(at("a/b")), name(d.emblemSynced));
        QCOMPARE(name(at("")), name(d.emblemSynced));
        QCOMPARE(m->counts().written, uint64_t(4 + 6 + 6));
        QCOMPARE(m_disk->size(), size_t(4));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void beforeTheFirstScanOnlyTheDrivesFolderSaysSyncing()
    {
        auto m = make(quick());
        MarkSnapshot s;   // no first scan
        startAndLook(*m, s);
        QCOMPARE(name(at("")), name(MarkSettings().emblemSyncing));
        QCOMPARE(m_disk->size(), size_t(1));
        QCOMPARE(m->counts().written, uint64_t(1));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void everyFileIsTheOtherChoice()
    {
        MarkSettings s = quick();
        s.scope = MarkSettings::Scope::EveryFile;
        auto m = make(s, {"*.tmp"});
        startAndLook(*m, settled());
        // 4 folders and 4 files (f, g, h, top); not ".jd-abc-1", not skip.tmp.
        QCOMPARE(m_disk->size(), size_t(8));
        QCOMPARE(name(at("a/b/f.txt")), name(s.emblemSynced));
        QCOMPARE(name(at("top.txt")), name(s.emblemSynced));
        QCOMPARE(at("skip.tmp"), std::string());
        QCOMPARE(m->counts().written, uint64_t(8));
        m->stop(true);
        QVERIFY(m->waitStopped(10000));
        QCOMPARE(m_disk->size(), size_t(0));
    }

    void theCapHoldsAndTroubleComesBeforeChecks()
    {
        for (int i = 0; i < 30; ++i) QDir().mkpath(m_folder + "/many/d" + QString::number(i));
        MarkSettings s = quick();
        s.maxMarks = 10;
        s.batchSize = 3;
        auto m = make(s);
        touch(m_folder + "/many/d29/x.txt");
        MarkSnapshot snap = settled();
        snap.problem = {"many/d29/x.txt", "top.txt"};
        startAndLook(*m, snap);
        QCOMPARE(m_disk->size(), size_t(10));
        QCOMPARE(m->counts().written, uint64_t(10));
        QCOMPARE(m->shown().size(), size_t(10));
        QCOMPARE(name(at("top.txt")), name(s.emblemProblem));   // (trouble first)
        QCOMPARE(name(at("many/d29")), name(s.emblemProblem));
        QCOMPARE(name(at("")), name(s.emblemProblem));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void writesGoInBatchesWithARestAndLeaveTheCallerFree()
    {
        for (int i = 0; i < 24; ++i) QDir().mkpath(m_folder + "/n/d" + QString::number(i));
        MarkSettings s;
        s.batchSize = 5;
        s.batchGapMs = 1;   // (a rest, kept short: nothing here depends on how long it is)
        auto m = make(s);
        m->start();
        m->waitIdle();
        m->refresh(settled(), 0);   // returns at once: the writes are the worker's
        QTRY_VERIFY(m->counts().queued >= 24);
        m->waitIdle();
        QCOMPARE(m->counts().written, m->counts().queued);
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void deletingAHundredFilesDoesNotLatchTheMarksDead()
    {
        QStringList files;
        for (int i = 0; i < 100; ++i) files << "gone/f" + QString::number(i) + ".txt";
        for (const QString &f : files) touch(m_folder + "/" + f);
        auto m = make(quick());
        startAndLook(*m, settled());
        const MarkSettings d;
        MarkSnapshot snap = settled();   // (the runner still lists the files that were deleted a moment ago)
        for (const QString &f : files) snap.syncing.push_back(f.toStdString());
        QDir(m_folder + "/gone").removeRecursively();
        QDir().mkpath(m_folder + "/gone");
        m->refresh(snap, 1);
        m->waitIdle();
        QCOMPARE(m->counts().failed, uint64_t(0));
        // The marks still work.
        touch(m_folder + "/gone/new.txt");
        MarkSnapshot next = settled();
        next.syncing = {"gone/new.txt"};
        m->refresh(next, 2);
        m->waitIdle();
        QCOMPARE(name(at("gone/new.txt")), name(d.emblemSyncing));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void filesDeletedWhileTheCallRunsAreNotFailuresEither()
    {
        QStringList files;
        for (int i = 0; i < 100; ++i) files << "gone/f" + QString::number(i) + ".txt";
        for (const QString &f : files) touch(m_folder + "/" + f);
        auto m = make(quick());
        startAndLook(*m, settled());
        const MarkSettings d;
        MarkSnapshot snap = settled();
        for (const QString &f : files) snap.syncing.push_back(f.toStdString());
        m_disk->set(&FakeDisk::vanish, true);   // (each file is deleted inside the call that writes to it, and the call fails)
        m->refresh(snap, 1);
        m->waitIdle();
        QCOMPARE(m->counts().failed, uint64_t(0));
        QVERIFY(m->counts().gone >= 100);
        m_disk->set(&FakeDisk::vanish, false);
        touch(m_folder + "/gone/new.txt");
        MarkSnapshot next = settled();
        next.syncing = {"gone/new.txt"};
        m->refresh(next, 2);
        m->waitIdle();
        QCOMPARE(name(at("gone/new.txt")), name(d.emblemSyncing));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void aBackendThatNeverWorksIsGivenUpOnAndNothingHangs()
    {
        for (int i = 0; i < 60; ++i) QDir().mkpath(m_folder + "/z/d" + QString::number(i));
        m_disk->failAll = true;
        MarkSettings s = quick();
        s.batchSize = 20;
        auto m = make(s);
        startAndLook(*m, settled());
        QCOMPARE(m->counts().failed, uint64_t(50));
        QCOMPARE(m->counts().written, uint64_t(0));
        m->refresh(settled(), 1);
        m->waitIdle();   // (returns: the worker has given up)
        m->stop(true);
        QVERIFY(m->waitStopped(10000));
    }

    void atTheNextStartWhatWasLeftIsPutRight()
    {
        MarkSettings s = quick();
        s.removeOnQuit = false;
        {
            auto m = make(s);
            startAndLook(*m, settled());
            QCOMPARE(m_disk->size(), size_t(4));
            m->stop(m->removeOnQuit());   // (leave them)
        }
        QCOMPARE(m_disk->size(), size_t(4));
        // Meanwhile: folder c is gone, folder e is new, and a file is changed.
        QDir(m_folder + "/c").removeRecursively();
        QDir().mkpath(m_folder + "/e");
        auto m2 = make(s);
        m2->start();
        m2->waitIdle();
        // Before the first scan nothing is taken off: what is shown is what was shown.
        MarkSnapshot unsure;
        m2->refresh(unsure, 0);
        m2->waitIdle();
        QCOMPARE(name(at("c")), name(s.emblemSynced));
        // Once settled: e gets a check, and c's mark comes off (its folder is gone, so that fails, and is not tried again).
        MarkSnapshot now = settled();
        now.syncing = {"a/g.txt"};
        m2->refresh(now, 1);
        m2->waitIdle();
        QCOMPARE(name(at("e")), name(s.emblemSynced));
        QCOMPARE(name(at("a/g.txt")), name(s.emblemSyncing));
        QCOMPARE(name(at("a")), name(s.emblemSyncing));
        QVERIFY(m2->counts().gone >= 1);   // (the removal: the folder is not there)
        QVERIFY(m2->shown().count("c") == 0);
        m2->stop(true);
        QVERIFY(m2->waitStopped(10000));
        QCOMPARE(m_disk->size(), size_t(1));   // (c's stays: the folder is gone and nothing can reach it)
    }

    void quitTakesOffEveryMarkNotJustTheFirstFiveHundred()
    {
        for (int i = 0; i < 600; ++i) QDir().mkpath(m_folder + "/q/d" + QString::number(i));
        auto m = make(quick());
        startAndLook(*m, settled());
        QCOMPARE(m_disk->size(), size_t(4 + 1 + 600));
        m->stop(true);
        QVERIFY(m->waitStopped(10000));
        QCOMPARE(m_disk->size(), size_t(0));
    }

    void quitStopsAtItsDeadlineAndTheNextStartTakesOffTheRest()
    {
        QStringList files;
        for (int i = 0; i < 40; ++i) files << "q/f" + QString::number(i) + ".txt";
        for (const QString &f : files) touch(m_folder + "/" + f);
        MarkSettings s = quick();
        s.quitDeadlineMs = 250;
        MarkSnapshot busy = settled();   // (all of them are syncing, so every one has a mark of its own)
        for (const QString &f : files) busy.syncing.push_back(f.toStdString());
        {
            auto m = make(s);
            startAndLook(*m, busy);
            QCOMPARE(m_disk->size(), size_t(40 + 1 + 4));   // (the files, folder q, and the four folders)
            m_disk->delayMs = 40;   // (a slow service: 45 removals would take about two seconds)
            QElapsedTimer t;
            t.start();
            m->stop(true);
            QVERIFY2(t.elapsed() < 200, "stop() waited");
            QVERIFY(m->waitStopped(4000));
            QVERIFY2(t.elapsed() < 1500, qPrintable(QString::number(t.elapsed())));
            QVERIFY(m_disk->size() > 0);    // (cut off at the deadline)
            QVERIFY(m_disk->size() < 45);   // (but some came off)
        }
        m_disk->delayMs = 0;
        // The next start finds what is left in its journal and takes it off: all the files are in sync now, and a file in sync has no mark.
        auto m2 = make(s);
        startAndLook(*m2, settled());
        for (const QString &f : files) QCOMPARE(at(f), std::string());
        QCOMPARE(m_disk->size(), size_t(5));   // (the five folders, each with its check)
        m2->stop(true);
        QVERIFY(m2->waitStopped(5000));
        QCOMPARE(m_disk->size(), size_t(0));
    }

    void aRemovalThatTheQuitInterruptedIsDoneAtTheNextStart()
    {
        MarkSettings s = quick();
        s.batchSize = 1;
        s.quitDeadlineMs = 100;
        MarkSnapshot busy = settled();
        busy.syncing = {"a/g.txt", "c/h.txt"};
        {
            auto m = make(s);
            startAndLook(*m, busy);
            QCOMPARE(m_disk->size(), size_t(2 + 4));
            m_disk->set(&FakeDisk::hang, true);   // (the removals that follow stop at the first one)
            m->refresh(settled(), 1);
            QTRY_VERIFY(m_disk->waiting());
            m->stop(false);
            QVERIFY(m->waitStopped(5000));
        }
        m_disk->set(&FakeDisk::hang, false);
        const MarkSettings d;
        QCOMPARE(name(at("a/g.txt")), name(d.emblemSyncing));   // (still there: the quit ended with the removals undone)
        auto m2 = make(s);
        startAndLook(*m2, settled());
        QCOMPARE(at("a/g.txt"), std::string());
        QCOMPARE(at("c/h.txt"), std::string());
        QCOMPARE(name(at("a")), name(d.emblemSynced));
        QCOMPARE(name(at("")), name(d.emblemSynced));
        m2->stop(false);
        QVERIFY(m2->waitStopped(5000));
    }

    void aRemovalThatFailedStaysInTheJournalAndIsDoneAtTheNextStart()
    {
        MarkSettings s = quick();
        MarkSnapshot busy = settled();
        busy.syncing = {"a/g.txt"};
        {
            auto m = make(s);
            startAndLook(*m, busy);
            m_disk->set(&FakeDisk::hang, false);
            m_disk->failAll = true;   // (the service is down while the file comes back in sync: the removal fails)
            m->refresh(settled(), 1);
            m->waitIdle();
            QVERIFY(m->counts().failed >= 1);
            m->stop(false);
            QVERIFY(m->waitStopped(5000));
        }
        const MarkSettings d;
        QCOMPARE(name(at("a/g.txt")), name(d.emblemSyncing));
        m_disk->failAll = false;
        auto m2 = make(s);
        startAndLook(*m2, settled());
        QCOMPARE(at("a/g.txt"), std::string());
        m2->stop(false);
        QVERIFY(m2->waitStopped(5000));
    }

    void writesThatTheQuitDroppedAreWrittenAtTheNextStart()
    {
        MarkSettings s = quick();
        s.batchSize = 1;
        s.quitDeadlineMs = 100;
        {
            auto m = make(s);
            m_disk->set(&FakeDisk::hang, true);   // (the first write hangs, the other three wait behind it)
            m->start();
            m->waitIdle();
            m->refresh(settled(), 0);
            QTRY_VERIFY(m_disk->waiting());
            m->stop(false);
            QVERIFY(m->waitStopped(5000));
        }
        m_disk->set(&FakeDisk::hang, false);
        QCOMPARE(m_disk->size(), size_t(0));
        auto m2 = make(s);
        startAndLook(*m2, settled());
        const MarkSettings d;
        QCOMPARE(m_disk->size(), size_t(4));   // (all four: the dropped ones are not taken for written)
        QCOMPARE(name(at("c")), name(d.emblemSynced));
        m2->stop(false);
        QVERIFY(m2->waitStopped(5000));
    }

    void startReconcileLooksAtTheFoldersNotOnlyAtTheJournal()
    {
        const MarkSettings d;
        for (const QString &f : {QString(), QString("a"), QString("a/b"), QString("c")}) m_disk->mark((f.isEmpty() ? m_folder : m_folder + "/" + f).toStdString(), d.emblemSynced);
        // (no journal at all: a deleted state folder, say) and room for two marks only
        MarkSettings s = quick();
        s.maxMarks = 2;
        auto m = make(s);
        startAndLook(*m, settled());
        QCOMPARE(m_disk->size(), size_t(2));
        QCOMPARE(name(at("")), name(d.emblemSynced));
        QCOMPARE(name(at("a")), name(d.emblemSynced));
        QCOMPARE(at("a/b"), std::string());
        QCOMPARE(at("c"), std::string());
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void stopNeverWaitsForABackendThatHangsAndTheDeadlineCancelsItsCall()
    {
        MarkSettings s = quick();
        s.quitDeadlineMs = 300;
        s.callTimeoutMs = 5000;   // (longer than the deadline: it is the deadline that ends the call)
        auto m = make(s);
        startAndLook(*m, settled());
        m_disk->set(&FakeDisk::hang, true);
        MarkSnapshot snap = settled();
        snap.syncing = {"a/g.txt"};
        m->refresh(snap, 1);   // (the writes of this look hang in the backend)
        QTRY_VERIFY(m_disk->waiting());
        QElapsedTimer t;
        t.start();
        m->stop(true);
        QVERIFY2(t.elapsed() < 200, "stop() waited for the worker");
        QVERIFY(m->waitStopped(5000));
        QVERIFY2(t.elapsed() < 1400, qPrintable(QString::number(t.elapsed())));   // (the call was cancelled, not waited out: the fake gives up after 1.5 s)
    }

    void aCancelSentBeforeTheCallStartsIsSentAgain()
    {
        MarkSettings s = quick();
        s.callTimeoutMs = 50;
        auto m = make(s);
        startAndLook(*m, settled());
        m_disk->set(&FakeDisk::hang, true);
        {
            std::lock_guard<std::mutex> lock(m_disk->m);
            m_disk->lateStartMs = 200;   // (the watchdog fires at 50 ms, while the call has not started)
        }
        MarkSnapshot snap = settled();
        snap.syncing = {"a/g.txt"};
        QElapsedTimer t;
        t.start();
        m->refresh(snap, 1);
        m->waitIdle();   // (three calls, each started late and each cancelled)
        QCOMPARE(m->counts().failed, uint64_t(3));
        QVERIFY2(t.elapsed() < 1400, qPrintable(QString::number(t.elapsed())));   // (a lost cancel waits out the fake's 1.5 s)
        {
            std::lock_guard<std::mutex> lock(m_disk->m);
            m_disk->lateStartMs = 0;
        }
        m_disk->set(&FakeDisk::hang, false);
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void aCallThatHangsIsCancelledAfterTheCallTimeoutAndCountsAsAFailure()
    {
        MarkSettings s = quick();
        s.callTimeoutMs = 100;
        auto m = make(s);
        startAndLook(*m, settled());
        m_disk->set(&FakeDisk::hang, true);
        MarkSnapshot snap = settled();
        snap.syncing = {"a/g.txt"};
        QElapsedTimer t;
        t.start();
        m->refresh(snap, 1);
        m->waitIdle();   // (a/g.txt, the folder a, and the drive's folder: three calls, each cancelled)
        QCOMPARE(m->counts().failed, uint64_t(3));
        QVERIFY2(t.elapsed() < 1400, qPrintable(QString::number(t.elapsed())));
        m_disk->set(&FakeDisk::hang, false);
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void leaveOutChangesReachTheMarksWhileTheyRun()
    {
        auto m = make(quick());
        startAndLook(*m, settled());
        const MarkSettings d;
        QCOMPARE(name(at("c")), name(d.emblemSynced));
        m->setLeaveOut({"c"});   // c is left out now: its mark comes off, and it is not marked again
        m->waitIdle();
        QCOMPARE(at("c"), std::string());
        QCOMPARE(m->counts().walks, uint64_t(2));
        m->refresh(settled(), 1);
        m->waitIdle();
        QCOMPARE(at("c"), std::string());
        m->setLeaveOut({});   // and back: a new walk finds it, and it gets its check again
        m->waitIdle();
        QCOMPARE(name(at("c")), name(d.emblemSynced));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void refreshHandsOverAndReturnsAtOnceWhileTheWorkerIsBusy()
    {
        MarkSettings s = quick();
        s.callTimeoutMs = 400;
        auto m = make(s);
        startAndLook(*m, settled());
        m_disk->set(&FakeDisk::hang, true);
        MarkSnapshot snap = settled();
        snap.syncing = {"a/g.txt"};
        m->refresh(snap, 1);
        QTRY_VERIFY(m_disk->waiting());
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 200; ++i) m->refresh(snap, 2 + i);   // (the worker is inside a hanging call: none of these waits for it)
        QVERIFY2(t.elapsed() < 200, qPrintable(QString::number(t.elapsed())));
        m_disk->set(&FakeDisk::hang, false);
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void journalPathsThatGoUpOrOutAreNeverApplied()
    {
        const QString outside = m_tmp.path() + "/outside";
        touch(outside + "/x");
        touch(outside + "/y");
        const MarkSettings d;
        for (const QString &f : {outside + "/x", outside + "/y"}) m_disk->mark(f.toStdString(), d.emblemSynced);
        m_disk->mark((m_folder + "/top.txt").toStdString(), d.emblemSynced);
        const QString e = name(d.emblemSynced);
        writeJournalFile(m_folder, {e + "\t../outside/x", e + "\t" + outside + "/y", e + "\ta/../../outside/x", e + "\ta//b", e + "\t./a", e + "\ta/./b",
                                   e + "\ta/b/", e + "\t", e + "\ttop.txt"});
        auto m = make(quick());
        startAndLook(*m, settled());
        QVERIFY(!askedAboutAnythingOutside());
        QCOMPARE(m_disk->get((outside + "/x").toStdString()), d.emblemSynced);
        QCOMPARE(m_disk->get((outside + "/y").toStdString()), d.emblemSynced);
        QCOMPARE(at("top.txt"), std::string());   // (the one good line is still honored: this file is not wanted a mark)
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void aJournalOfAnotherDriveIsNotAppliedHere()
    {
        const MarkSettings d;
        m_disk->mark((m_folder + "/top.txt").toStdString(), d.emblemSynced);
        writeJournalFile(m_tmp.path() + "/another-drive", {name(d.emblemSynced) + "\ttop.txt"});
        auto m = make(quick());
        startAndLook(*m, settled());
        QCOMPARE(name(at("top.txt")), name(d.emblemSynced));   // (not taken off: it was not ours to judge)
        for (const std::string &p : m_disk->paths()) QVERIFY2(p != (m_folder + "/top.txt").toStdString(), p.c_str());
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
        QFile f(m_state + "/file-marks.journal");   // (and the journal is this drive's now)
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(f.readLine()).trimmed(), "#root=" + m_folder);
    }

    void aLinkOnTheWayOrAtTheEndIsNeverMarked()
    {
        const QString outside = m_tmp.path() + "/outside";
        touch(outside + "/x");
        QVERIFY(jdtest::makeLink(outside, m_folder + "/link"));
        const MarkSettings d;
        m_disk->mark((outside + "/x").toStdString(), d.emblemProblem);
        writeJournalFile(m_folder, {name(d.emblemSynced) + "\tlink/x", name(d.emblemSynced) + "\tlink"});   // (so that what is wanted differs from it)
        auto m = make(quick());
        MarkSnapshot snap = settled();
        snap.problem = {"link/x"};   // (the runner lists a problem path under the link)
        startAndLook(*m, snap);
        QVERIFY(!askedAboutAnythingOutside());
        for (const std::string &p : m_disk->paths()) QVERIFY2(p != (m_folder + "/link").toStdString(), p.c_str());
        QCOMPARE(m_disk->get((outside + "/x").toStdString()), d.emblemProblem);
        QVERIFY(m->counts().refused >= 2);
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void aJournalOverTheSizeCapIsNotRead()
    {
        const MarkSettings d;
        m_disk->mark((m_folder + "/top.txt").toStdString(), d.emblemSynced);
        QByteArray many;
        const QByteArray line = (name(d.emblemSynced) + "\ttop.txt\n").toUtf8();
        for (int i = 0; i < 200000; ++i) many += line;   // (more than 4 MB)
        writeJournalFile(m_folder, {}, many);
        auto m = make(quick());
        startAndLook(*m, settled());
        QCOMPARE(name(at("top.txt")), name(d.emblemSynced));
        m->stop(false);
        QVERIFY(m->waitStopped(5000));
    }

    void ourEmblemsAreJeffDrivesOwnNames()
    {
        const MarkSettings d;
        for (const std::string &n : {d.emblemSynced, d.emblemSyncing, d.emblemProblem}) QVERIFY2(n.compare(0, 10, "jeffdrive-") == 0, n.c_str());
    }

    void realGioWritesAndReadsBackOnATemporaryFolderAndKeepsTheOthersEmblems()
    {
        RealGio g;
        if (!g.ready(m_folder)) QSKIP(g.why);
        const MarkSettings d;
        std::unique_ptr<EmblemBackend> be = jd::makeSystemEmblemBackend({d.emblemSynced, d.emblemSyncing, d.emblemProblem});
        const QString file = m_folder + "/top.txt", folder = m_folder + "/a";
        g.track({file, folder, m_folder, m_folder + "/a/b", m_folder + "/c"});
        // The person's own emblem is there first.
        QCOMPARE(g.set(file, "emblem-favorite"), 0);
        QVERIFY(be->apply(file.toStdString(), d.emblemSyncing) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(file), (QStringList{"emblem-favorite", name(d.emblemSyncing)}));
        // Ours is replaced by the next one, not added to it, and the same one again writes nothing.
        QVERIFY(be->apply(file.toStdString(), d.emblemSynced) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(file), (QStringList{"emblem-favorite", name(d.emblemSynced)}));
        QVERIFY(be->apply(file.toStdString(), d.emblemSynced) == EmblemBackend::Result::Unchanged);
        // Taken off: the person's stays.
        QVERIFY(be->apply(file.toStdString(), std::string()) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(file), (QStringList{"emblem-favorite"}));
        // A folder with nothing of the person's: marked, then clear.
        QVERIFY(be->apply(folder.toStdString(), d.emblemSynced) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(folder), (QStringList{name(d.emblemSynced)}));
        QVERIFY(be->apply(folder.toStdString(), std::string()) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(folder), QStringList());
        QVERIFY(be->apply((m_folder + "/nothing-here.txt").toStdString(), d.emblemSynced) == EmblemBackend::Result::Failed);

        // The whole thing, with the real backend, on this folder.
        g.clear();
        FileMarks::Options o;
        o.folder = m_folder.toStdString();
        o.journalPath = (m_state + "/file-marks.journal").toStdString();
        o.settings = quick();
        o.backend = jd::makeSystemEmblemBackend({d.emblemSynced, d.emblemSyncing, d.emblemProblem});
        FileMarks m(std::move(o));
        startAndLook(m, settled());
        QCOMPARE(g.read(m_folder), (QStringList{name(d.emblemSynced)}));
        QCOMPARE(g.read(m_folder + "/a/b"), (QStringList{name(d.emblemSynced)}));
        QCOMPARE(g.read(m_folder + "/top.txt"), QStringList());
        QCOMPARE(m.counts().failed, uint64_t(0));
        m.stop(true);
        QVERIFY(m.waitStopped(10000));
        QCOMPARE(g.read(m_folder), QStringList());
        QCOMPARE(g.read(m_folder + "/a/b"), QStringList());
    }

    void aPersonsOwnEmblemImportantIsNeverTakenForOurs()
    {
        RealGio g;
        if (!g.ready(m_folder)) QSKIP(g.why);
        const MarkSettings d;
        std::unique_ptr<EmblemBackend> be = jd::makeSystemEmblemBackend({d.emblemSynced, d.emblemSyncing, d.emblemProblem});
        const QString file = m_folder + "/top.txt";
        g.track({file});
        QCOMPARE(g.set(file, "emblem-important"), 0);   // (the person marked it themselves; also the name the first version used for a problem)
        QVERIFY(be->apply(file.toStdString(), d.emblemProblem) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(file), (QStringList{"emblem-important", name(d.emblemProblem)}));
        QVERIFY(be->apply(file.toStdString(), std::string()) == EmblemBackend::Result::Wrote);
        QCOMPARE(g.read(file), (QStringList{"emblem-important"}));
        QVERIFY(be->apply(file.toStdString(), std::string()) == EmblemBackend::Result::Unchanged);   // (nothing of ours left to take off)
        QCOMPARE(g.read(file), (QStringList{"emblem-important"}));
    }
};

JD_TEST(EmblemMarksTests);

#include "emblemmarks_test.moc"
