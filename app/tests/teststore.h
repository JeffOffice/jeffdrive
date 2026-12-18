#pragma once
// A bucket in memory that a test can take away or slow down, and a controller driven by a jd::RunnerBridge over it.

#include "drivekey.h"
#include "memstore.h"
#include "runnerbridge.h"
#include "synccontroller.h"
#include "runnerbridge.h"
#include "synccontroller.h"

#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <functional>
#include <chrono>
#include <random>
#include <thread>

namespace jdtest {

constexpr int kWait = 30000;   // generous: a slow machine is slower, never wrong

using S = jd::SyncStatus::State;

// One compact block for the test log when a wait for a file (or for a runner to go quiet) runs out: for each of the two
// computers, what the runner says (its state, the counters, the problems, the kind of watcher), what the Status page says,
// and whether the file is there; and which journal objects the shared bucket holds. `Comp` has `name`, `bucket`, `folder`,
// `runner()`, `controller`, and `file()`.
template <class C>
QString compDiag(C &c, const QString &rel)
{
    static const char *const names[] = {"Starting", "UpToDate", "Syncing", "Paused", "NotConnected", "NeedsAttention", "Restoring"};
    const jd::RunnerStatus st = c.runner()->status();
    QString problems;
    for (const jd::Problem &p : st.problems)
        problems += QString(" [kind %1 %2 %3]").arg(int(p.kind)).arg(QString::fromStdString(p.path), QString::fromStdString(p.message));
    const QFileInfo fi(c.file(rel));
    return QString("%1: runner %2, page state %3 (%4 problems), publish %5 pull %6 poll %7, watcher %8, retryAt %9, problems:%10, file %11")
        .arg(c.name, names[int(st.state)])
        .arg(int(c.controller.status().state))
        .arg(c.controller.status().problemCount)
        .arg(st.publishPasses)
        .arg(st.pullPasses)
        .arg(st.pollPasses)
        .arg(st.scanningWatcher ? "scanning" : "system")
        .arg(st.retryAtMs)
        .arg(problems.isEmpty() ? " none" : problems)
        .arg(fi.exists() ? QString("%1 bytes").arg(fi.size()) : QString("absent"));
}

template <class C>
void reportWait(const char *what, const QString &rel, qint64 elapsedMs, bool idleGaveUp, C &a, C &b)
{
    QStringList keys;
    QDir bucketDir(a.bucket);
    QDirIterator it(a.bucket, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString k = bucketDir.relativeFilePath(it.next());
        if (k.startsWith("journal/")) keys << k;
    }
    keys.sort();
    const int n = int(keys.size());
    if (n > 12) keys = keys.mid(0, 12);
    qWarning("WAIT TIMED OUT (%s '%s') after %lld ms; an earlier idle-wait gave up: %s\n  %s\n  %s\n  journal objects in the bucket: %d%s",
             what, qPrintable(rel), elapsedMs, idleGaveUp ? "yes" : "no", qPrintable(compDiag(a, rel)), qPrintable(compDiag(b, rel)), n,
             qPrintable(n ? QString(" (%1%2)").arg(keys.join(' '), n > 12 ? " ..." : "") : QString()));
}

// Waits up to kWait for `done()`; on a timeout prints the block above and returns false.
template <class C, class F>
bool waitDiag(F done, const char *what, const QString &rel, bool idleGaveUp, C &a, C &b)
{
    QElapsedTimer t;
    t.start();
    if (QTest::qWaitFor(done, kWait)) return true;
    reportWait(what, rel, t.elapsed(), idleGaveUp, a, b);
    return false;
}

// What a test does to its bucket while the runner is using it.
struct Flags {
    std::atomic<bool> down{false};     // every request fails as "no connection"
    std::atomic<int> putDelayMs{0};    // every put takes this long
    std::atomic<int> puts{0};
    std::atomic<int> puttingNow{0};    // puts in progress
    std::atomic<int> existsFailures{0};   // the next this many exists() calls fail as "no connection" (the bucket cannot say)
};

class TestStore : public jd::ObjectStore {
public:
    TestStore(jd::ObjectStore &inner, std::shared_ptr<Flags> f) : inner_(inner), f_(std::move(f)) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override
    {
        if (jd::Status s = gate(true); !s.ok()) return s;
        return inner_.put(k, d);
    }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override
    {
        if (jd::Status s = gate(true); !s.ok()) return s;
        return inner_.putIfAbsent(k, d);
    }
    jd::Result<jd::Bytes> get(const std::string &k) override { return pass<jd::Bytes>([&] { return inner_.get(k); }); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return pass<jd::Bytes>([&] { return inner_.getRange(k, o, l); }); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return pass<jd::Tail>([&] { return inner_.getTail(k, l); }); }
    jd::Result<bool> exists(const std::string &k) override
    {
        if (f_->existsFailures > 0 && f_->existsFailures-- > 0) {
            jd::Result<bool> r;
            r.status = jd::Status::error(jd::Status::Unavailable, "no connection");
            return r;
        }
        return pass<bool>([&] { return inner_.exists(k); });
    }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override
    {
        return pass<std::vector<std::string>>([&] { return inner_.list(p, a, n); });
    }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override
    {
        return pass<std::vector<std::string>>([&] { return inner_.listFolders(p, n); });
    }
    jd::Status remove(const std::string &k) override
    {
        if (jd::Status s = gate(false); !s.ok()) return s;
        return inner_.remove(k);
    }

private:
    jd::Status gate(bool isPut)
    {
        if (f_->down) return jd::Status::error(jd::Status::Unavailable, "no connection");
        if (isPut) {
            ++f_->puts;
            if (const int ms = f_->putDelayMs) {
                ++f_->puttingNow;
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                --f_->puttingNow;
            }
        }
        return jd::Status::good();
    }
    template <class T, class F> jd::Result<T> pass(F f)
    {
        if (jd::Status s = gate(false); !s.ok()) {
            jd::Result<T> r;
            r.status = s;
            return r;
        }
        return f();
    }
    jd::ObjectStore &inner_;
    std::shared_ptr<Flags> f_;
};

inline QString nameOf(const QString &folder, const QString &rel) { return folder + "/" + rel; }

inline void writeFile(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(bytes);
}

inline QByteArray randomBytes(int n, unsigned seed)
{
    std::mt19937 g(seed);
    QByteArray b(n, 0);
    for (char &c : b) c = char(g());
    return b;
}

// A controller driven by a bridge over a bucket in memory and a temporary folder.
struct Rig {
    QTemporaryDir dir;
    jdtest::MemStore bucket;
    std::shared_ptr<Flags> flags = std::make_shared<Flags>();
    QDateTime now{QDate(2026, 11, 30), QTime(14, 20)};
    jd::SyncController controller{[this] { return now; }};
    std::vector<S> states;                 // every state the controller took, in order
    std::vector<QThread *> threads;        // the thread each change was announced on
    std::unique_ptr<jd::RunnerBridge> bridge;  // (last: it is stopped before the rest goes)

    QString folder() const { return dir.filePath("folder"); }
    // newerDrive: the bucket holds the key object of a newer JeffDrive, and the open brings key objects up to date (as the app's does).
    explicit Rig(size_t packTarget = 0, bool start = true, bool newerDrive = false)
    {
        if (newerDrive) {
            jd::createUnencryptedDrive(bucket);
            bucket.objects.begin()->second[4] = 9;
        }
        QDir().mkpath(folder());
        jd::RunnerBridge::Setup setup;
        setup.store = std::make_unique<TestStore>(bucket, flags);
        setup.folder = folder();
        setup.stateFolder = dir.filePath("state");
        setup.computerName = "Desk";
        setup.device.upgradeKeyObject = newerDrive;
        if (packTarget) setup.device.packTarget = packTarget;
        setup.runner.settleMs = 50;
        setup.runner.backoffStartMs = 50;
        setup.runner.backoffMaxMs = 200;
        connect(&controller, &jd::SyncController::changed, [this] {   // (no context object: runs on the announcing thread)
            threads.push_back(QThread::currentThread());
            if (states.empty() || states.back() != controller.status().state) states.push_back(controller.status().state);
        });
        bridge = std::make_unique<jd::RunnerBridge>(&controller, std::move(setup));
        if (start) bridge->start();
    }
    static void connect(jd::SyncController *c, void (jd::SyncController::*sig)(), std::function<void()> f) { QObject::connect(c, sig, std::move(f)); }
    S state() const { return controller.status().state; }
    bool recentHas(const QString &rel) const { return controller.recentFiles().contains(nameOf(folder(), rel)); }
    bool sawBefore(S first, S then) const
    {
        const auto a = std::find(states.begin(), states.end(), first);
        return a != states.end() && std::find(a, states.end(), then) != states.end();
    }
};

} // namespace jdtest
