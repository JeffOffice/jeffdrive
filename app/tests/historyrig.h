#pragma once
// Two computers of a drive that lives in a folder on disk, each run by a real runner, for the tests of the history screens
// (the same rig as historymodel_test.cpp: an on-disk store, a fast runner clock, and downloads that can be slowed).

#include "driveconfig.h"
#include "drivestore.h"
#include "historymodel.h"
#include "runnerbridge.h"
#include "synccontroller.h"
#include "watcher.h"
#include "teststore.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

namespace histrig {

// The engine's on-disk store, with every download slowed on request (so a restore stays "running" long enough to be seen).
class SlowGets : public jd::ObjectStore {
public:
    SlowGets(std::unique_ptr<jd::ObjectStore> inner, std::shared_ptr<std::atomic<int>> delay) : inner_(std::move(inner)), delay_(std::move(delay)) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_->put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return inner_->putIfAbsent(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { slow(); return inner_->get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { slow(); return inner_->getRange(k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return inner_->getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override { return inner_->exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_->list(p, a, n); }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_->listFolders(p, n); }
    jd::Status remove(const std::string &k) override { return inner_->remove(k); }

private:
    void slow() const
    {
        if (const int ms = *delay_) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    std::unique_ptr<jd::ObjectStore> inner_;
    std::shared_ptr<std::atomic<int>> delay_;
};

// The runner's clock, run fast (polls every 30 s become one every 0.6 s), so two computers see each other's changes at once.
class FastClock : public jd::RunnerClock {
public:
    static constexpr int64_t kScale = 50;
    int64_t nowMs() override { return realMs() * kScale; }
    void waitUntil(int64_t deadlineMs, jd::FolderWatcher &watcher) override
    {
        const int64_t rem = deadlineMs - nowMs();
        if (rem <= 0) return;
        watcher.wait(std::min<int64_t>(std::max<int64_t>(rem / kScale, 1), 3600 * 1000));
    }
    void kick(jd::FolderWatcher &watcher) override { watcher.wake(); }

private:
    static int64_t realMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
};

// How long the runner waits for a changed file to be still, on its own (fast) clock.
constexpr int64_t kSettleMs = 2000;

// One computer of a drive that lives in a folder on disk, with its own state, run by a real runner.
struct Comp {
    jd::SyncController controller;
    std::shared_ptr<std::atomic<int>> getDelay = std::make_shared<std::atomic<int>>(0);
    std::unique_ptr<jd::RunnerBridge> bridge;
    QString folder;
    QString bucket, name;

    // `scanning`: the watcher that only looks at the folder every so often (what macOS has), whatever this system offers.
    Comp(const QString &root, const QString &name, const QString &bucket, bool start = true, bool scanning = false) : folder(root + "/" + name + "/folder"), bucket(bucket), name(name)
    {
        QDir().mkpath(folder);
        jd::DriveConfig cfg;
        cfg.folder = folder;
        cfg.endpoint = "file://" + bucket;
        cfg.accessKey = "TESTACCESSKEY";
        cfg.secretKey = "TESTSECRETKEY";
        cfg.computerName = name;
        QString error;
        std::unique_ptr<jd::ObjectStore> inner = jd::makeStore(cfg, &error);
        jd::RunnerBridge::Setup setup;
        setup.store = std::make_unique<SlowGets>(std::move(inner), getDelay);
        setup.folder = folder;
        setup.stateFolder = root + "/" + name + "/state";
        setup.computerName = name;
        setup.runner.clock = std::make_shared<FastClock>();
        if (scanning) {
            jd::WatchOptions w;
            w.root = std::filesystem::u8path(folder.toStdString());
            w.stateFolder = std::filesystem::u8path(setup.stateFolder.toStdString());
            setup.runner.watcher = jd::makeScanningWatcher(w);
        }
        setup.runner.settleMs = kSettleMs;
        setup.runner.backoffStartMs = 2000;
        setup.runner.backoffMaxMs = 10000;
        bridge = std::make_unique<jd::RunnerBridge>(&controller, std::move(setup));
        if (start) bridge->start();
    }
    jd::SyncRunner *runner() { return &bridge->runner(); }
    QString file(const QString &rel) const { return folder + "/" + rel; }
    QByteArray read(const QString &rel) const
    {
        QFile f(file(rel));
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
    }
    bool has(const QString &rel, const QByteArray &bytes) const { return read(rel) == bytes; }
};


inline QDateTime fixedNow() { return QDateTime(QDate(2026, 11, 30), QTime(14, 20), QTimeZone::UTC); }
inline QLocale us() { return QLocale(QLocale::English, QLocale::UnitedStates); }

inline jd::HistoryModel::Options opts(int pageSize = 3)
{
    jd::HistoryModel::Options o;
    o.now = fixedNow;
    o.locale = us();
    o.zone = QTimeZone::UTC;
    o.pageSize = pageSize;
    o.watchMs = 40;
    return o;
}

// Waits until the computer's first full sync is done. A file made before that can be published by it without the watcher
// ever having seen it (the watcher's first look is taken when the runner starts), and a scanning watcher (macOS) then
// misses its removal until its first scan: the file would stay on the other computer. A wait that runs out prints what both
// computers were doing (the test then goes on, and its later check decides) and returns false.
inline bool firstSyncDone(Comp &c, Comp &other)
{
    QElapsedTimer t;
    t.start();
    for (;;) {
        const jd::RunnerStatus st = c.runner()->status();
        const bool working = st.state == jd::RunState::Starting || st.state == jd::RunState::Syncing;
        if (st.pullPasses > 0 || !working) return true;   // (the first full sync ends with its pull)
        if (t.elapsed() >= jdtest::kWait) break;
        QTest::qWait(10);
    }
    jdtest::reportWait("first sync", QString(), t.elapsed(), false, c, other);
    return false;
}

// Writes `bytes` to `rel` on `from` and waits until `to` has them (so they are published, and one version).
inline void put(Comp &from, Comp &to, const QString &rel, const QByteArray &bytes)
{
    bool gaveUp = !firstSyncDone(from, to);
    gaveUp = !firstSyncDone(to, from) || gaveUp;
    jdtest::writeFile(from.file(rel), bytes);
    QVERIFY(jdtest::waitDiag([&] { return to.has(rel, bytes); }, "file to arrive", rel, gaveUp, from, to));
}
inline void gone(Comp &from, Comp &to, const QString &rel)
{
    QVERIFY(QFile::remove(from.file(rel)));
    QVERIFY(jdtest::waitDiag([&] { return !QFile::exists(to.file(rel)); }, "file to leave", rel, false, from, to));
}

} // namespace histrig
