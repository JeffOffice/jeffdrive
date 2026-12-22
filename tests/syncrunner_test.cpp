// The sync runner: a folder kept in sync by a thread of its own. Most of these tests give the runner a pretend
// clock that moves only when the test says so (an hour passes in a moment, and nothing sleeps for a settle time
// or a poll period), and a watcher the test feeds by hand or a real one on a real folder. Waits are on conditions
// with a generous deadline, never a fixed sleep; the tests that need the system's own file watcher run on Linux only.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <set>
#include <random>
#include <mutex>
#include <stdexcept>
#include <thread>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#endif
#include "check.h"
#include "drivekey.h"
#include "history.h"
#include "memstore.h"
#include "platform.h"
#include "policy.h"
#include "syncrunner.h"
#include "watcher_internal.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

int64_t realMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Something a test may be waiting for has happened (a status was delivered, a clock was looked at).
std::mutex g_progressM;
std::condition_variable g_progress;
void progressed() {
    { std::lock_guard<std::mutex> lock(g_progressM); }
    g_progress.notify_all();
}

// A clock that moves when the test moves it. The runner waits in waitUntil() for the clock to reach its
// deadline; the wait also watches the (real or pretend) watcher in short real slices.
class ManualClock : public RunnerClock {
public:
    int64_t nowMs() override {
        std::lock_guard<std::mutex> lock(m_);
        return now_;
    }
    void waitUntil(int64_t deadline, FolderWatcher &w) override {
        for (;;) {
            int64_t n;
            {
                std::lock_guard<std::mutex> lock(m_);
                n = now_;
                deadline_ = deadline;
                if (kicked_) {
                    kicked_ = false;
                    return;
                }
                if (n >= deadline) return;
                ++spins_;
            }
            w.service(n);
            idle_.notify_all();
            if (w.pending()) {
                std::lock_guard<std::mutex> lock(m_);
                ++pendingSeen_;
                return;
            }
            w.wait(2);
        }
    }
    void kick(FolderWatcher &w) override {
        {
            std::lock_guard<std::mutex> lock(m_);
            kicked_ = true;
            ++kicks_;
        }
        idle_.notify_all();
        w.wake();
    }
    uint64_t kicks() {
        std::lock_guard<std::mutex> lock(m_);
        return kicks_;
    }
    // How many times the runner found its watcher holding something (so a test knows an event has arrived).
    uint64_t pendingSeen() {
        std::lock_guard<std::mutex> lock(m_);
        return pendingSeen_;
    }
    // Sets the time without waiting for the runner.
    void jumpTo(int64_t t) {
        std::lock_guard<std::mutex> lock(m_);
        now_ = std::max(now_, t);
    }
    // True once the runner has gone through a few idle looks since this call (so it has seen everything made before it).
    bool awaitIdle() {
        uint64_t s0;
        {
            std::lock_guard<std::mutex> lock(m_);
            s0 = spins_;
        }
        std::unique_lock<std::mutex> lock(m_);
        return idle_.wait_for(lock, std::chrono::seconds(20), [&] { return spins_ >= s0 + 3; });
    }
    // Moves the clock to `t`, stopping at each deadline on the way so the runner does what it would have done.
    bool advanceTo(int64_t t) {
        bool ok = awaitIdle();
        for (;;) {
            int64_t d;
            {
                std::lock_guard<std::mutex> lock(m_);
                d = deadline_;
                if (d > t || d <= now_) {
                    now_ = std::max(now_, t);
                    break;
                }
                now_ = d;
            }
            ok = awaitIdle() && ok;
        }
        return awaitIdle() && ok;
    }
    bool advance(int64_t ms) { return advanceTo(nowMs() + ms); }

private:
    std::mutex m_;
    int64_t now_ = 1000000;  // not zero: nothing here may treat 0 as "never"
    int64_t deadline_ = 0;
    bool kicked_ = false;
    uint64_t spins_ = 0, kicks_ = 0, pendingSeen_ = 0;
    std::condition_variable idle_;
};

// A watcher the test feeds by hand.
class ManualWatcher : public FolderWatcher {
public:
    bool start() override { return true; }
    void stop() override {}
    void service(int64_t) override {}
    std::function<void()> onTake;   // a test holds the runner's thread here (before it enters the device)
    WatchChanges take() override {
        if (onTake) onTake();
        std::lock_guard<std::mutex> lock(m_);
        return changes_.take();
    }
    bool pending() const override {
        std::lock_guard<std::mutex> lock(m_);
        return changes_.any();
    }
    int64_t nextServiceMs() const override { return INT64_MAX; }
    void wait(int64_t t) override { waker_.wait(t); }
    void wake() override { waker_.wake(); }
    bool scanning() const override { return false; }
    bool ranOutOfWatches() const override { return false; }
    bool rootLost() const override { return lost_; }
    // The folder is gone (or back: then everything is reported as changed, as the real watchers do).
    void setLost(bool lost) {
        {
            std::lock_guard<std::mutex> lock(m_);
            lost_ = lost;
            if (!lost) changes_.rescanAll();
        }
        waker_.wake();
    }
    // The folder is back and nothing wakes the runner (only a request to try again will look).
    void setLostQuietly(bool lost) {
        std::lock_guard<std::mutex> lock(m_);
        lost_ = lost;
        if (!lost) changes_.rescanAll();
    }
    void push(const std::string &path, bool folder = false) {
        {
            std::lock_guard<std::mutex> lock(m_);
            changes_.add(path, folder);
        }
        waker_.wake();
    }

private:
    mutable std::mutex m_;
    ChangeSet changes_;
    Waker waker_;
    std::atomic<bool> lost_{false};
};

// The bucket seen from one computer: it can be turned off, refused, or made slow.
class ModeStore : public ObjectStore {
public:
    enum Mode { Online, Offline, Denied, BucketGone, StorageFull };
    explicit ModeStore(ObjectStore &inner) : inner_(inner) {}
    std::atomic<int> mode{Online};
    std::atomic<int> putDelayMs{0};
    std::atomic<int> putsSeen{0};
    // Armed, the next read of any kind runs this once (it may block the runner's thread).
    std::function<void()> readHook;
    std::atomic<bool> readHookArmed{false};
    // Called for every request that reaches the store (before it is answered), on the runner's thread.
    std::function<void()> traffic;
    Status put(const std::string &k, const Bytes &d) override {
        if (traffic) traffic();
        ++putsSeen;
        if (putDelayMs) std::this_thread::sleep_for(std::chrono::milliseconds(putDelayMs.load()));
        if (Status s = gate(); !s.ok()) return s;
        return inner_.put(k, d);
    }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        if (traffic) traffic();
        ++putsSeen;
        if (putDelayMs) std::this_thread::sleep_for(std::chrono::milliseconds(putDelayMs.load()));
        if (Status s = gate(); !s.ok()) return s;
        return inner_.putIfAbsent(k, d);
    }
    Result<Bytes> get(const std::string &k) override {
        if (traffic) traffic();
        return pass(inner_.get(k));
    }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        if (traffic) traffic();
        return pass(inner_.getRange(k, o, l));
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return pass(inner_.getTail(k, l)); }
    Result<bool> exists(const std::string &k) override { return pass(inner_.exists(k)); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        return pass(inner_.list(p, a, n));
    }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return pass(inner_.listFolders(p, n)); }
    Status remove(const std::string &k) override {
        if (Status s = gate(); !s.ok()) return s;
        return inner_.remove(k);
    }

private:
    Status gate() {
        if (mode == Offline) return Status::error(Status::Unavailable, "no network");
        if (mode == Denied) return Status::error(Status::AccessRefused, "the keys were refused");
        if (mode == BucketGone) {
            Status s = Status::error(Status::IoError, "the bucket does not exist (HTTP 404, NoSuchBucket)");
            s.why = Status::Why::BucketGone;
            return s;
        }
        if (mode == StorageFull) {
            Status s = Status::error(Status::AccessRefused, "the storage is full (HTTP 403, QuotaExceeded)");
            s.why = Status::Why::StorageFull;
            return s;
        }
        return Status::good();
    }
    template <class T> T pass(T r) {
        if (readHookArmed.exchange(false) && readHook) readHook();
        if (Status s = gate(); !s.ok()) {
            T bad;
            bad.status = s;
            return bad;
        }
        return r;
    }
    ObjectStore &inner_;
};

fs::path runnerDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

int g_stamp = 0;

void writeFile(const fs::path &p, const std::string &text) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o << text;
    }
    // A time no other write had, so an edit never hides behind an unchanged size and time.
    setModifiedTime(p, 1700000000000LL + int64_t(++g_stamp) * 1000 + 123);
}

std::string readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::map<std::string, std::string> imageOf(const fs::path &root) {
    std::map<std::string, std::string> m;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string rel = it->path().lexically_relative(root).generic_string();
        m[rel] = it->is_regular_file() ? readFile(it->path()) : std::string("<folder>");
    }
    return m;
}

std::string body(int seed, size_t n) {
    std::mt19937_64 g(uint64_t(seed) * 7919 + 1);
    std::string s(n, 'x');
    for (char &c : s) c = char('a' + g() % 26);
    return s;
}

struct StatusLog {
    std::mutex m;
    std::vector<RunnerStatus> all;
    std::vector<int64_t> at;  // real ms
    std::thread::id callbackThread;
    bool oneThread = true;
    std::function<void(const RunnerStatus &)> extra;  // set before start(); runs after the status is logged
    void add(const RunnerStatus &s) {
        {
            std::lock_guard<std::mutex> lock(m);
            if (all.empty()) callbackThread = std::this_thread::get_id();
            else if (callbackThread != std::this_thread::get_id()) oneThread = false;
            all.push_back(s);
            at.push_back(realMs());
        }
        progressed();
        if (extra) extra(s);
    }
    size_t count() {
        std::lock_guard<std::mutex> lock(m);
        return all.size();
    }
};

// The scanning watcher, with something done right after it takes its first look (a file made between that look and the first sync).
class StartHookWatcher : public FolderWatcher {
public:
    StartHookWatcher(std::unique_ptr<FolderWatcher> inner, std::function<void()> after) : in_(std::move(inner)), after_(std::move(after)) {}
    bool start() override {
        const bool ok = in_->start();
        if (after_) after_();
        return ok;
    }
    void stop() override { in_->stop(); }
    void service(int64_t nowMs) override { in_->service(nowMs); }
    WatchChanges take() override { return in_->take(); }
    bool pending() const override { return in_->pending(); }
    int64_t nextServiceMs() const override { return in_->nextServiceMs(); }
    void wait(int64_t timeoutMs) override { in_->wait(timeoutMs); }
    void wake() override { in_->wake(); }
    bool scanning() const override { return in_->scanning(); }
    bool ranOutOfWatches() const override { return in_->ranOutOfWatches(); }
    bool rootLost() const override { return in_->rootLost(); }
    void adopt(const std::vector<std::string> &paths, int64_t nowMs) override { in_->adopt(paths, nowMs); }
    void seen(const std::string &path, const FileFacts &facts) override { in_->seen(path, facts); }

private:
    std::unique_ptr<FolderWatcher> in_;
    std::function<void()> after_;
};

struct Computer {
    std::string name;
    fs::path folder, state;
    std::unique_ptr<CountingStore> counting;
    std::unique_ptr<ModeStore> mode;
    std::shared_ptr<ManualClock> clock;
    ManualWatcher *manual = nullptr;
    std::unique_ptr<SyncRunner> runner;
    StatusLog log;
    Device *device = nullptr;

    CountingStore &counts() { return *counting; }
    RunnerStatus st() { return runner->status(); }
    bool has(ProblemKind k) {
        for (const Problem &p : st().problems)
            if (p.kind == k) return true;
        return false;
    }
    size_t countOf(ProblemKind k) {
        size_t n = 0;
        for (const Problem &p : st().problems) n += p.kind == k;
        return n;
    }
};

struct MakeOptions {
    bool manualWatcher = true;   // fed by hand; false: the real one on the folder
    bool manualClock = true;
    bool scanningWatcher = false;
    size_t packTarget = 0;
    int64_t settleMs = 1000, busyLimitMs = 30000;
    std::function<void()> badNameStep;
    std::function<bool()> maySyncNow;
    std::vector<std::string> leaveOut;   // the Leave Out list the device starts with
    bool folderChoice = false;           // Device::Options::folderChoice
    bool upgradeKeys = false;            // Device::Options::upgradeKeyObject
    int64_t heldReadMs = 0;              // Device::Options::heldReadMs (the device's clock is the real one, the runner's the manual one)
    std::function<void()> afterWatcherStart;   // the real or scanning watcher (not the hand-fed one): run right after the watcher's first look, before the first sync
};

std::unique_ptr<Computer> makeComputer(const std::string &name, MemStore &bucket, const std::string &testName, MakeOptions mo = {}) {
    auto c = std::make_unique<Computer>();
    c->name = name;
    c->folder = runnerDir(testName + "_" + name);
    c->state = runnerDir(testName + "_" + name + "_state");
    c->counting = std::make_unique<CountingStore>(bucket);
    c->mode = std::make_unique<ModeStore>(*c->counting);
    Device::Options dopt;
    dopt.displayName = name;
    if (mo.packTarget) dopt.packTarget = mo.packTarget;
    dopt.leaveOut = mo.leaveOut;
    dopt.folderChoice = mo.folderChoice;
    dopt.heldReadMs = mo.heldReadMs;
    dopt.upgradeKeyObject = mo.upgradeKeys;
    auto device = std::make_unique<Device>(*c->mode, c->folder, c->state, dopt);
    c->device = device.get();
    RunnerOptions ro;
    ro.folder = c->folder;
    ro.stateFolder = c->state;
    ro.settleMs = mo.settleMs;
    ro.busyLimitMs = mo.busyLimitMs;
    ro.onBadNameStep = mo.badNameStep;
    if (mo.manualClock) {
        c->clock = std::make_shared<ManualClock>();
        ro.clock = c->clock;
    }
    WatchOptions wo;
    wo.root = c->folder;
    wo.stateFolder = c->state;
    if (mo.manualWatcher) {
        auto w = std::make_unique<ManualWatcher>();
        c->manual = w.get();
        ro.watcher = std::move(w);
    } else if (mo.scanningWatcher) {
        ro.watcher = makeScanningWatcher(wo);
        if (mo.afterWatcherStart) ro.watcher = std::make_unique<StartHookWatcher>(std::move(ro.watcher), mo.afterWatcherStart);
    } else {
        ro.watcher = makeFolderWatcher(wo);
        if (mo.afterWatcherStart) ro.watcher = std::make_unique<StartHookWatcher>(std::move(ro.watcher), mo.afterWatcherStart);
    }
    StatusLog *log = &c->log;
    ro.onStatus = [log](const RunnerStatus &s) { log->add(s); };
    c->runner = std::make_unique<SyncRunner>(std::move(device), std::move(ro));
    if (mo.maySyncNow) c->runner->setMaySyncNow(mo.maySyncNow);
    return c;
}

// Waits on a condition (woken by every delivered status, and every few ms besides) until `f` is true or the
// deadline, which is generous: a slow machine is slower, never wrong.
bool untilTrue(const std::function<bool()> &f, int ms = 20000) {
    const int64_t end = realMs() + ms;
    std::unique_lock<std::mutex> lock(g_progressM);
    while (!f()) {
        if (realMs() >= end) return f();
        g_progress.wait_for(lock, std::chrono::milliseconds(5));
    }
    return true;
}

// Starts it and waits until its first sync is done.
bool startAndSettle(Computer &c) {
    c.runner->start();
    if (c.clock) {
        if (!c.clock->awaitIdle()) return false;
    } else {
        untilTrue([&] { return c.runner->status().state == RunState::UpToDate; });
    }
    return c.runner->status().state == RunState::UpToDate;
}

int bucketPuts(Computer &c) { return c.counts().puts; }

}  // namespace

TEST(runner_eta_waits_for_three_seconds_of_data) {
    EtaEstimator e;
    CHECK(e.secondsLeft(100) < 0);  // nothing seen
    e.add(0, 0);
    e.add(1000, 10);
    e.add(2000, 20);
    CHECK(e.secondsLeft(100) < 0);  // under 3 s
    e.add(3000, 30);
    const double s = e.secondsLeft(100);
    CHECK(s > 0);
    // A steady 10 per second: 100 left is about 10 s; smoothing may lag a little.
    for (int t = 4; t <= 12; ++t) e.add(t * 1000, 10.0 * t);
    const double steady = e.secondsLeft(100);
    CHECK(steady > 9.0 && steady < 11.0);
    // A sudden stop pulls the rate down gradually, not at once.
    e.add(13000, 120);
    const double slower = e.secondsLeft(100);
    CHECK(slower > steady && slower < steady * 2);
    CHECK_EQ(e.secondsLeft(0), 0.0);
}

TEST(runner_first_sync_publishes_the_folder_and_ends_up_to_date) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_first");
    writeFile(a->folder / "one.txt", body(1, 3000));
    writeFile(a->folder / "sub" / "two.txt", body(2, 5000));
    CHECK(startAndSettle(*a));
    const RunnerStatus s = a->st();
    CHECK(s.state == RunState::UpToDate);
    CHECK_EQ(s.filesKnown, uint64_t(2));
    CHECK(s.problems.empty());
    CHECK(bucketPuts(*a) > 0);
    // The callback ran on the runner's thread (one thread for all calls, and not this one).
    CHECK(a->log.count() > 0);
    CHECK(a->log.oneThread);
    CHECK(a->log.callbackThread != std::this_thread::get_id());
    // It went through Starting and Syncing on the way.
    bool syncing = false;
    for (const RunnerStatus &r : a->log.all) syncing = syncing || r.state == RunState::Syncing;
    CHECK(syncing);
    a->runner->stop();
}

// An online-only file is brought by a request to the runner, as a pass of its own thread.
TEST(runner_hydrate_brings_an_online_only_file_and_says_what_it_did) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_hydrate");
    writeFile(a->folder / "Work" / "plan.txt", body(1, 3000));
    writeFile(a->folder / "Photos" / "big.bin", body(2, 9000));
    CHECK(startAndSettle(*a));
    MakeOptions mo;
    mo.folderChoice = true;
    auto b = makeComputer("Beta", bucket, "runner_hydrate", mo);
    CHECK(b->device->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
    CHECK(startAndSettle(*b));
    CHECK(fs::exists(b->folder / "Work" / "plan.txt"));
    CHECK(!fs::exists(b->folder / "Photos" / "big.bin"));
    b->runner->hydrate({"Photos/big.bin"});
    untilTrue([&] { return b->runner->status().hydratePasses >= 1; });
    const RunnerStatus s = b->st();
    CHECK_EQ(s.hydratePasses, uint64_t(1));
    CHECK_EQ(s.hydrated, uint64_t(1));
    CHECK(s.hydrateRefused.empty());
    CHECK(fs::exists(b->folder / "Photos" / "big.bin"));
    a->runner->stop();
    b->runner->stop();
}

// A request to bring an online-only file while the folder is held is refused, with the reason in the status, and nothing is brought.
TEST(runner_hydrate_while_the_folder_is_held_is_refused_and_says_why) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_hydrate_held");
    writeFile(a->folder / "Work" / "plan.txt", body(1, 3000));
    writeFile(a->folder / "Work" / "more.txt", body(3, 3000));
    writeFile(a->folder / "Photos" / "big.bin", body(2, 9000));
    CHECK(startAndSettle(*a));
    MakeOptions mo;
    mo.folderChoice = true;
    mo.heldReadMs = 1;
    auto b = makeComputer("Beta", bucket, "runner_hydrate_held", mo);
    CHECK(b->device->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
    CHECK(startAndSettle(*b));
    CHECK(fs::exists(b->folder / "Work" / "plan.txt"));
    CHECK(!fs::exists(b->folder / "Photos" / "big.bin"));
    // Everything that was here is gone: the folder is held until the person answers.
    fs::remove(b->folder / "Work" / "plan.txt");
    fs::remove(b->folder / "Work" / "more.txt");
    b->manual->push("Work/plan.txt");
    CHECK(b->clock->advance(2000));
    CHECK(b->clock->awaitIdle());
    CHECK(b->has(ProblemKind::FolderEmpty));
    b->runner->hydrate({"Photos/big.bin"});
    CHECK(untilTrue([&] { return b->runner->status().hydratePasses >= 1; }));
    const RunnerStatus s = b->st();
    CHECK_EQ(s.hydratePasses, uint64_t(1));
    CHECK_EQ(s.hydrated, uint64_t(0));
    CHECK(!s.hydrateRefused.empty());
    CHECK(!fs::exists(b->folder / "Photos" / "big.bin"));
    CHECK(b->has(ProblemKind::FolderEmpty));
    a->runner->stop();
    b->runner->stop();
}

// The file manager marks: the runner says which paths are not in sync, and says so only after the first full scan.
TEST(runner_mark_snapshot_is_empty_and_scanned_once_settled_and_lists_waiting_changes) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_marks");
    writeFile(a->folder / "one.txt", body(1, 3000));
    CHECK(!a->runner->markSnapshot().firstScanDone);   // (before the first scan nothing may be called in sync)
    CHECK(startAndSettle(*a));
    MarkSnapshot s = a->runner->markSnapshot();
    CHECK(s.firstScanDone);
    CHECK(!s.passRunning);
    CHECK(!s.truncated);
    CHECK(s.syncing.empty() && s.waiting.empty() && s.attention.empty() && s.problem.empty());
    // A changed file is listed until it is published, and not after.
    writeFile(a->folder / "doc.txt", body(3, 2000));
    a->manual->push("doc.txt");
    CHECK(a->clock->awaitIdle());   // (the runner has taken it in, and waits for the settle time)
    s = a->runner->markSnapshot();
    CHECK_EQ(s.syncing.size(), size_t(1));
    if (!s.syncing.empty()) CHECK(s.syncing.at(0) == "doc.txt");
    CHECK(a->clock->advance(1000));
    s = a->runner->markSnapshot();
    CHECK(s.syncing.empty());
    CHECK(s.firstScanDone);
    // More changed paths than the limit: the first ones, and the flag.
    for (int i = 0; i < 25; ++i) {
        writeFile(a->folder / "many" / ("f" + std::to_string(i) + ".txt"), body(i, 100));
        a->manual->push("many/f" + std::to_string(i) + ".txt");
    }
    CHECK(a->clock->awaitIdle());
    s = a->runner->markSnapshot(10);
    CHECK_EQ(s.syncing.size(), size_t(10));
    CHECK(s.truncated);
    CHECK_EQ(a->runner->markSnapshot().syncing.size(), size_t(25));
    CHECK(!a->runner->markSnapshot().truncated);
    CHECK(a->clock->advance(1000));
    CHECK(a->runner->markSnapshot().syncing.empty());
    a->runner->stop();
}

TEST(runner_mark_snapshot_lists_a_path_with_a_problem) {
    if (!jdtest::canMakeName(runnerDir("marks_name_probe"), "what?.txt")) return jdtest::skip("runner_mark_snapshot_lists_a_path_with_a_problem", "this system cannot hold a file named what?.txt");
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_marks_problem");
    writeFile(a->folder / "fine.txt", body(80, 500));
    writeFile(a->folder / "docs" / "what?.txt", body(81, 500));
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    const MarkSnapshot s = a->runner->markSnapshot();
    CHECK(s.firstScanDone);
    CHECK_EQ(s.problem.size(), size_t(1));
    CHECK(s.problem.at(0) == "docs/what?.txt");
    a->runner->stop();
}

#ifdef __linux__
// The bar: a saved file starts publishing within 2 seconds. Measured on the runner's own clock, which the test
// moves, so a loaded machine cannot fail it; what stays real is that the system's file watcher told the runner
// (waited for on a condition with a 20 s deadline) without the 30-second scan, and that the pass then ran.
TEST(runner_a_saved_file_starts_publishing_within_two_seconds) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;  // the real watcher, the pretend clock
    auto a = makeComputer("Alpha", bucket, "runner_two_sec", mo);
    writeFile(a->folder / "first.txt", body(1, 1000));
    CHECK(startAndSettle(*a));
    const uint64_t passes0 = a->st().publishPasses;
    const uint64_t seen0 = a->clock->pendingSeen();
    const int64_t saved = a->clock->nowMs();
    writeFile(a->folder / "report.txt", body(2, 4000));
    // The watcher has delivered the event to the runner (no clock time has passed yet).
    CHECK(untilTrue([&] { return a->clock->pendingSeen() > seen0; }));
    CHECK(a->clock->awaitIdle());
    CHECK_EQ(a->clock->nowMs(), saved);
    // Not started at once: held for the settle time ...
    CHECK(a->clock->advance(900));
    CHECK_EQ(a->st().publishPasses, passes0);
    // ... and started when it is over, well inside 2 seconds.
    CHECK(a->clock->advance(100));
    CHECK_EQ(a->st().publishPasses, passes0 + 1);
    CHECK(a->clock->nowMs() - saved <= 1000);
    CHECK(untilTrue([&] { return a->st().state == RunState::UpToDate; }));
    const RunnerStatus s = a->st();
    CHECK(!s.recent.empty());
    CHECK(s.recent.front().path == "report.txt");
    CHECK(s.recent.front().here);
    CHECK(s.recent.front().kind == RecentChange::Added);
    a->runner->stop();
}
#endif

TEST(runner_waits_for_the_settle_time_then_publishes) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_settle");
    CHECK(startAndSettle(*a));
    const int puts0 = bucketPuts(*a);
    const uint64_t passes0 = a->st().publishPasses;
    writeFile(a->folder / "doc.txt", body(3, 2000));
    a->manual->push("doc.txt");
    CHECK(a->clock->advance(999));
    CHECK_EQ(a->st().publishPasses, passes0);
    CHECK_EQ(bucketPuts(*a), puts0);
    // Still being written: another event pushes the wait out.
    a->manual->push("doc.txt");
    CHECK(a->clock->advance(999));
    CHECK_EQ(a->st().publishPasses, passes0);
    CHECK(a->clock->advance(1));
    CHECK_EQ(a->st().publishPasses, passes0 + 1);
    CHECK(bucketPuts(*a) > puts0);
    a->runner->stop();
}

TEST(runner_a_file_that_keeps_changing_is_not_published_until_it_rests) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_busy");
    CHECK(startAndSettle(*a));
    const int puts0 = bucketPuts(*a);
    const uint64_t passes0 = a->st().publishPasses;
    const fs::path f = a->folder / "log.db";
    // Rewritten every 200 ms for 35 s. Every other write leaves the file cut short, as a program does between
    // its two writes; none of those states may reach the bucket.
    for (int i = 0; i < 175; ++i) {
        writeFile(f, (i % 2) ? body(i, 3000) : body(i, 1200));
        a->manual->push("log.db");
        CHECK(a->clock->advance(200));
        if (i == 140) {
            // 28 s in: still just waiting.
            CHECK(!a->has(ProblemKind::FileInUse));
        }
        if (i == 150) CHECK(a->has(ProblemKind::FileInUse));  // past 30 s: reported, not a failure
        CHECK_EQ(a->st().publishPasses, passes0);
    }
    CHECK_EQ(bucketPuts(*a), puts0);
    RunnerStatus s = a->st();
    CHECK(a->has(ProblemKind::FileInUse));
    CHECK(s.state != RunState::NeedsAttention);  // in use is not a failure
    bool named = false;
    for (const Problem &p : s.problems) named = named || (p.kind == ProblemKind::FileInUse && p.path == "log.db");
    CHECK(named);
    // It rests: a second later it is published, and the problem goes.
    writeFile(f, body(999, 2500));
    a->manual->push("log.db");
    CHECK(a->clock->advance(1000));
    CHECK_EQ(a->st().publishPasses, passes0 + 1);
    CHECK(!a->has(ProblemKind::FileInUse));
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(bucketPuts(*a) > puts0);
    a->runner->stop();
}

#ifdef __linux__
TEST(runner_two_computers_converge_and_then_stay_quiet) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;  // real inotify on both folders, pretend clocks
    auto a = makeComputer("Alpha", bucket, "runner_pair", mo);
    auto b = makeComputer("Bravo", bucket, "runner_pair", mo);
    writeFile(a->folder / "seed.txt", body(9, 1000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));  // B joins, and knows Alpha from now on
    writeFile(a->folder / "notes.txt", body(10, 6000));
    writeFile(a->folder / "docs" / "plan.txt", body(11, 9000));
    CHECK(a->clock->advance(1000));  // settled: A publishes
    CHECK(a->st().publishPasses >= 2);
    const uint64_t bpub0 = b->st().publishPasses;
    const int bputs0 = bucketPuts(*b);
    CHECK(b->clock->advance(30000));  // B's poll finds it, and pulls
    CHECK(b->clock->advance(1500));   // B's own watcher events about what it just wrote are in; they settle
    CHECK(untilTrue([&] { return imageOf(a->folder) == imageOf(b->folder) && imageOf(b->folder).count("docs/plan.txt"); }, 5000));
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(b->st().state == RunState::UpToDate);
    CHECK(imageOf(a->folder) == imageOf(b->folder));
    // What B wrote while pulling is not news to B: no publish followed it, and nothing was written to the bucket.
    CHECK_EQ(b->st().publishPasses, bpub0);
    CHECK_EQ(bucketPuts(*b), bputs0);
    // B's recent list names what came from Alpha.
    const RunnerStatus bs = b->st();
    CHECK(bs.recent.size() >= 2);
    for (const RecentChange &r : bs.recent) {
        CHECK(!r.here);
        CHECK(r.byComputer == "Alpha");
        CHECK(r.kind == RecentChange::Added);
    }
    CHECK_EQ(bs.filesKnown, uint64_t(3));
    // Quiet from here: ten minutes of polls, and not one publish, pull, or write on either side.
    const uint64_t apub = a->st().publishPasses, bpub = b->st().publishPasses, bpull = b->st().pullPasses, apull = a->st().pullPasses;
    const int aputs = bucketPuts(*a), bputs = bucketPuts(*b);
    for (int i = 0; i < 20; ++i) {
        CHECK(a->clock->advance(30000));
        CHECK(b->clock->advance(30000));
    }
    CHECK_EQ(a->st().publishPasses, apub);
    CHECK_EQ(b->st().publishPasses, bpub);
    CHECK_EQ(b->st().pullPasses, bpull);
    CHECK_EQ(a->st().pullPasses, apull);
    CHECK_EQ(bucketPuts(*a), aputs);
    CHECK_EQ(bucketPuts(*b), bputs);
    CHECK(b->st().pollPasses > 0);
    a->runner->stop();
    b->runner->stop();
}
#endif

TEST(runner_offline_retries_with_backoff_and_at_once_when_the_network_is_back) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_offline");
    writeFile(a->folder / "keep.txt", body(20, 2000));
    a->mode->mode = ModeStore::Offline;
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    RunnerStatus s = a->st();
    CHECK(s.state == RunState::NotConnected);
    CHECK(a->has(ProblemKind::BucketUnreachable));
    // 5 s, doubling, up to 5 minutes.
    const int64_t expect[] = {5000, 10000, 20000, 40000, 80000, 160000, 300000, 300000};
    int64_t from = a->clock->nowMs();
    for (int64_t want : expect) {
        s = a->st();
        CHECK_EQ(s.retryAtMs - from, want);
        from = s.retryAtMs;
        CHECK(a->clock->advanceTo(s.retryAtMs - 1));
        CHECK(a->st().retryAtMs == s.retryAtMs);  // not tried early
        CHECK(a->clock->advanceTo(s.retryAtMs));
        CHECK(a->st().state == RunState::NotConnected);
    }
    // Back on: a hint from the app tries at once, with the clock where it is.
    a->mode->mode = ModeStore::Online;
    const int64_t at = a->clock->nowMs();
    a->runner->networkBack();
    CHECK(a->clock->awaitIdle());
    CHECK_EQ(a->clock->nowMs(), at);
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(!a->has(ProblemKind::BucketUnreachable));
    CHECK(bucketPuts(*a) > 0);
    // resume() does the same.
    a->mode->mode = ModeStore::Offline;
    writeFile(a->folder / "more.txt", body(21, 1000));
    a->manual->push("more.txt");
    CHECK(a->clock->advance(1000));
    CHECK(a->st().state == RunState::NotConnected);
    a->mode->mode = ModeStore::Online;
    a->runner->resume();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_refused_keys_need_attention) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_denied");
    writeFile(a->folder / "x.txt", body(30, 1000));
    a->mode->mode = ModeStore::Denied;
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    RunnerStatus s = a->st();
    CHECK(s.state == RunState::NeedsAttention);
    CHECK(a->has(ProblemKind::AccessDenied));
    CHECK(!a->has(ProblemKind::BucketUnreachable));
    a->mode->mode = ModeStore::Online;
    a->runner->resume();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(a->st().problems.empty());
    a->runner->stop();
}

TEST(runner_a_drive_of_a_newer_jeffdrive_needs_the_person_and_is_not_tried_again) {
    MemStore bucket;
    createUnencryptedDrive(bucket);
    bucket.objects.begin()->second[4] = 9;   // a key object of a newer version
    MakeOptions mo;
    mo.upgradeKeys = true;
    auto a = makeComputer("Alpha", bucket, "runner_newer", mo);
    writeFile(a->folder / "x.txt", body(30, 1000));
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    RunnerStatus s = a->st();
    CHECK(s.state == RunState::NeedsAttention);
    CHECK(a->has(ProblemKind::DriveTooNew));
    CHECK(!a->has(ProblemKind::Other));
    CHECK_EQ(s.retryAtMs, int64_t(0));   // no retry is planned
    // Neither time passing nor Try Again asks the bucket again.
    const int asked = a->counts().total();
    CHECK(a->clock->advance(24 * 3600 * 1000));
    a->runner->resume();
    a->runner->recheck();
    CHECK(a->clock->awaitIdle());
    CHECK(a->clock->advance(24 * 3600 * 1000));
    CHECK_EQ(a->counts().total(), asked);
    CHECK(a->st().state == RunState::NeedsAttention);
    CHECK(a->has(ProblemKind::DriveTooNew));
    a->runner->stop();
}

TEST(runner_pause_mid_pass_loses_nothing_and_resume_finishes) {
    MemStore bucket;
    MakeOptions mo;
    mo.packTarget = 4096;  // many packs: a pass has many safe points
    auto a = makeComputer("Alpha", bucket, "runner_pause_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_pause_b", mo);
    for (int i = 0; i < 30; ++i) writeFile(a->folder / ("f" + std::to_string(i) + ".bin"), body(100 + i, 6000));
    a->mode->putDelayMs = 20;
    a->runner->start();
    CHECK(untilTrue([&] { return a->mode->putsSeen >= 3; }));
    a->runner->pause();
    CHECK(untilTrue([&] { return a->st().state == RunState::Paused; }));
    CHECK(a->clock->awaitIdle());
    // The pass stopped at a safe point: no more writes come while paused.
    const int seen = a->mode->putsSeen;
    CHECK(a->clock->advance(5000));
    CHECK_EQ(int(a->mode->putsSeen), seen);
    CHECK(seen < 30);
    CHECK(a->st().pausedByUser);
    a->mode->putDelayMs = 0;
    a->runner->resume();
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return a->st().state == RunState::UpToDate; }));
    CHECK(a->st().problems.empty());
    // Nothing was lost: another computer gets all thirty files, byte for byte.
    CHECK(startAndSettle(*b));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    CHECK_EQ(imageOf(b->folder).size(), size_t(30));
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_stop_during_a_pass_returns_promptly_and_a_restart_finishes) {
    MemStore bucket;
    MakeOptions mo;
    mo.packTarget = 4096;
    auto a = makeComputer("Alpha", bucket, "runner_stop_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_stop_b", mo);
    for (int i = 0; i < 40; ++i) writeFile(a->folder / ("g" + std::to_string(i) + ".bin"), body(200 + i, 6000));
    a->mode->putDelayMs = 30;  // a whole pass would take over a second
    a->runner->start();
    CHECK(untilTrue([&] { return a->mode->putsSeen >= 3; }));
    const int64_t t0 = realMs();
    a->runner->stop();
    const int64_t took = realMs() - t0;
    CHECK(took < 5000);
    // It stopped at a safe point, with most of the work undone.
    CHECK(a->mode->putsSeen < 40);
    // stop() joined the thread: nothing can write after it has returned.
    const int seen = a->mode->putsSeen;
    CHECK_EQ(int(a->mode->putsSeen), seen);
    // Started again, the same runner finishes the job.
    a->mode->putDelayMs = 0;
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return a->st().state == RunState::UpToDate; }));
    CHECK(startAndSettle(*b));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    CHECK_EQ(imageOf(b->folder).size(), size_t(40));
    a->runner->stop();
    b->runner->stop();
}

#ifdef __linux__
TEST(runner_a_conflict_on_both_sides_keeps_both_and_says_so) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    auto a = makeComputer("Alpha", bucket, "runner_conflict", mo);
    auto b = makeComputer("Bravo", bucket, "runner_conflict", mo);
    writeFile(a->folder / "story.txt", body(40, 3000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));  // B pulls the story at its start
    CHECK(readFile(b->folder / "story.txt") == readFile(a->folder / "story.txt"));
    // Each has heard of the other (a computer not seen before is looked for in the bucket once an hour when the drive is quiet).
    writeFile(b->folder / "from_b.txt", body(43, 700));
    CHECK(b->clock->advance(1000));
    CHECK(a->clock->advance(61 * 60 * 1000));
    CHECK(untilTrue([&] { return fs::exists(a->folder / "from_b.txt"); }, 5000));
    CHECK(a->clock->advance(1500));
    CHECK(b->clock->advance(1500));
    // Both edit the story before either has heard of the other's edit.
    const std::string va = body(41, 3500), vb = body(42, 3600);
    writeFile(a->folder / "story.txt", va);
    writeFile(b->folder / "story.txt", vb);
    CHECK(a->clock->advance(1000));
    CHECK(b->clock->advance(1000));
    for (int round = 0; round < 3; ++round) {
        CHECK(a->clock->advance(6 * 60 * 1000));
        CHECK(b->clock->advance(6 * 60 * 1000));
        CHECK(a->clock->advance(1500));
        CHECK(b->clock->advance(1500));
    }
    const auto ia = imageOf(a->folder), ib = imageOf(b->folder);
    CHECK(ia == ib);
    CHECK_EQ(ia.size(), size_t(3));  // the story, the copy of the other version, and the other file
    bool haveA = false, haveB = false;
    std::string copyName;
    for (const auto &kv : ia) {
        haveA = haveA || kv.second == va;
        haveB = haveB || kv.second == vb;
        if (kv.first != "story.txt" && kv.first != "from_b.txt") copyName = kv.first;
    }
    CHECK(haveA);
    CHECK(haveB);
    CHECK(!copyName.empty());
    // Each computer says it once, naming both paths.
    for (Computer *c : {a.get(), b.get()}) {
        CHECK_EQ(c->countOf(ProblemKind::ConflictKept), size_t(1));
        for (const Problem &p : c->st().problems)
            if (p.kind == ProblemKind::ConflictKept) {
                CHECK(p.path == copyName);
                CHECK(p.otherPath == "story.txt");
            }
        CHECK(c->st().state == RunState::UpToDate);  // a notice is not a problem to fix
    }
    a->runner->clearNotices();
    CHECK(!a->has(ProblemKind::ConflictKept));
    CHECK(b->has(ProblemKind::ConflictKept));
    a->runner->stop();
    b->runner->stop();
}
#endif

// A computer that lost its records holds a file the drive never saw, at a name the drive has another file at: the file is kept as
// "name (kept copy N)", and the runner says so (KeptCopy: the copy and the name it had) until the person dismisses it.
TEST(runner_says_a_kept_copy_until_it_is_dismissed) {
    MemStore bucket;
    auto b = makeComputer("Bravo", bucket, "runner_kept_b");
    writeFile(b->folder / "f1.txt", body(60, 2000));
    CHECK(startAndSettle(*b));
    auto a = makeComputer("Alpha", bucket, "runner_kept_a");   // (a new computer: no records at all)
    writeFile(a->folder / "f1.txt", body(61, 2100));
    CHECK(startAndSettle(*a));
    CHECK_EQ(a->countOf(ProblemKind::KeptCopy), size_t(1));
    for (const Problem &p : a->st().problems)
        if (p.kind == ProblemKind::KeptCopy) {
            CHECK(p.path == "f1 (kept copy 1).txt");
            CHECK(p.otherPath == "f1.txt");
            CHECK_EQ(p.count, uint64_t(1));
        }
    CHECK(readFile(a->folder / "f1 (kept copy 1).txt") == body(61, 2100));
    CHECK(a->st().state == RunState::UpToDate);   // the notice is not a problem to fix
    a->runner->clearKeptCopies();
    CHECK(!a->has(ProblemKind::KeptCopy));
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_a_quiet_hour_wakes_only_for_the_polls) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_idle");
    writeFile(a->folder / "x.txt", body(50, 1000));
    CHECK(startAndSettle(*a));
    const uint64_t wake0 = a->runner->wakeUps();
    const uint64_t polls0 = a->st().pollPasses;
    const int puts0 = bucketPuts(*a);
    CHECK(a->clock->advance(3600 * 1000));
    const uint64_t polls = a->st().pollPasses - polls0;
    const uint64_t wakes = a->runner->wakeUps() - wake0;
    // 20 polls at 30 s, then every minute, 2 minutes, and at last every 5 minutes.
    CHECK(polls >= 25 && polls <= 60);
    CHECK(wakes <= polls + 2);
    CHECK_EQ(bucketPuts(*a), puts0);
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

// Where no system watcher exists (macOS, Windows' fallback) the scanning watcher only knows the files it has looked at. A file a pull
// put in place that is removed before the next scan was never looked at: its removal showed nowhere, and the drive kept the file.
TEST(runner_with_the_scanning_watcher_a_pulled_file_removed_before_any_scan_is_published_as_deleted) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    auto a = makeComputer("Alpha", bucket, "runner_pull_rm_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_pull_rm_b");  // fed by hand
    writeFile(a->folder / "seed.txt", body(9, 1000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    const int bputs0 = bucketPuts(*b);
    writeFile(b->folder / "theirs.txt", body(10, 4000));
    b->manual->push("theirs.txt");
    CHECK(b->clock->advance(1500));  // B publishes it
    CHECK(untilTrue([&] { return bucketPuts(*b) > bputs0; }, 5000));
    CHECK(a->clock->advance(30000));  // A's poll finds it, and pulls
    CHECK(untilTrue([&] { return fs::exists(a->folder / "theirs.txt"); }, 5000));
    // The person (or a restore) removes it at once, before A's next scan.
    std::error_code ec;
    fs::remove(a->folder / "theirs.txt", ec);
    CHECK(!ec);
    CHECK(a->clock->advance(30000));  // the scan
    CHECK(a->clock->advance(5000));
    CHECK(b->clock->advance(30000));  // B's poll finds the deletion
    CHECK(untilTrue([&] { return !fs::exists(b->folder / "theirs.txt"); }, 5000));
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
    b->runner->stop();
}

// The scanning watcher takes its picture of the folder when it starts; the first sync then publishes what is there. A file made in
// between is published but is in no picture of the watcher's, so its removal before the first scan was never seen (found on macOS).
TEST(runner_with_the_scanning_watcher_a_file_made_before_the_first_sync_and_removed_before_the_first_scan_is_published_as_deleted) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    Computer *ap = nullptr;
    mo.afterWatcherStart = [&] { writeFile(ap->folder / "race.txt", body(70, 2000)); writeFile(ap->folder / "zz-keep.txt", body(98, 300)); };
    auto a = makeComputer("Alpha", bucket, "runner_race_gone_a", mo);
    ap = a.get();
    auto b = makeComputer("Bravo", bucket, "runner_race_gone_b");
    CHECK(startAndSettle(*a));
    CHECK(a->device->knownDriveState().files.count("race.txt") == 1);
    CHECK(startAndSettle(*b));
    CHECK(fs::exists(b->folder / "race.txt"));
    std::error_code ec;
    fs::remove(a->folder / "race.txt", ec);
    CHECK(!ec);
    CHECK(a->clock->advance(30000));  // the first scan
    CHECK(a->clock->advance(5000));
    CHECK(b->clock->advance(30000));  // B's poll finds the deletion
    CHECK(untilTrue([&] { return !fs::exists(b->folder / "race.txt"); }, 5000));
    CHECK(a->device->knownDriveState().files.count("race.txt") == 0);
    a->runner->stop();
    b->runner->stop();
}

// The system's own watcher: on Linux its watches are set at start(), so a file made before the first sync is queued as an event and its
// removal is a second one; elsewhere it is the scanning watcher, which reports the removal at its next scan. A scan period and the settle
// time pass on A's clock, so the removal is published either way.
TEST(runner_with_the_system_watcher_a_file_made_before_the_first_sync_and_removed_at_once_is_published_as_deleted) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    Computer *ap = nullptr;
    mo.afterWatcherStart = [&] { writeFile(ap->folder / "race.txt", body(75, 2000)); writeFile(ap->folder / "zz-keep.txt", body(97, 300)); };
    auto a = makeComputer("Alpha", bucket, "runner_race_native_a", mo);
    ap = a.get();
    auto b = makeComputer("Bravo", bucket, "runner_race_native_b");
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    CHECK(fs::exists(b->folder / "race.txt"));
    fs::remove(a->folder / "race.txt");
    CHECK(a->clock->advance(30000));  // a scan, where the system watcher is the scanning one
    CHECK(a->clock->advance(5000));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return !fs::exists(b->folder / "race.txt"); }, 5000));
    a->runner->stop();
    b->runner->stop();
}

// The same hole for a file that was there: changed after the watcher's look (the sync publishes that), then put back exactly as the
// watcher saw it, which the scan alone takes for no change.
TEST(runner_with_the_scanning_watcher_a_file_changed_before_the_first_sync_and_put_back_is_published_again) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    Computer *ap = nullptr;
    int64_t firstTime = 0;
    mo.afterWatcherStart = [&] {
        writeFile(ap->folder / "doc.txt", body(72, 3000));
        setModifiedTime(ap->folder / "doc.txt", firstTime + 5000);  // a time of its own, whatever the file clock's grain
    };
    auto a = makeComputer("Alpha", bucket, "runner_race_back_a", mo);
    ap = a.get();
    auto b = makeComputer("Bravo", bucket, "runner_race_back_b");
    writeFile(a->folder / "doc.txt", body(71, 3000));
    firstTime = fileFacts(a->folder / "doc.txt").mtimeMs;
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    CHECK(readFile(b->folder / "doc.txt") == body(72, 3000));
    CHECK(a->device->knownDriveState().files.at("doc.txt").mtimeMs != firstTime);
    writeFile(a->folder / "doc.txt", body(71, 3000));
    setModifiedTime(a->folder / "doc.txt", firstTime);  // as the watcher first saw it
    CHECK(a->clock->advance(30000));
    CHECK(a->clock->advance(5000));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return readFile(b->folder / "doc.txt") == body(71, 3000); }, 5000));
    a->runner->stop();
    b->runner->stop();
}

// Every publish pass reads the whole folder, not only the first: a file made after the last scan and published by a later full sync
// (here a changed Leave Out list asks for one) is as unknown to the watcher.
TEST(runner_with_the_scanning_watcher_a_file_published_by_a_later_full_sync_and_removed_before_the_scan_is_published_as_deleted) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    auto a = makeComputer("Alpha", bucket, "runner_late_gone_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_late_gone_b");
    writeFile(a->folder / "zz-keep.txt", body(96, 300));  // (a folder that loses its last file is asked about)
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    CHECK(a->clock->advance(30000));  // a scan: the watcher's picture is fresh
    writeFile(a->folder / "late.txt", body(73, 1500));
    a->runner->setLeaveOut({"*.zzz"});  // a full sync, which publishes it
    CHECK(untilTrue([&] { return a->device->knownDriveState().files.count("late.txt") == 1; }));
    CHECK(a->clock->awaitIdle());
    std::error_code ec;
    fs::remove(a->folder / "late.txt", ec);
    CHECK(!ec);
    CHECK(a->clock->advance(30000));  // the next scan
    CHECK(a->clock->advance(5000));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return !fs::exists(b->folder / "late.txt"); }, 5000));
    a->runner->stop();
    b->runner->stop();
}

// The folder goes away (an unmounted disk) after the sync published what was in it: the scan must not turn that into deletions.
TEST(runner_with_the_scanning_watcher_a_lost_folder_is_not_published_as_deletions) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    Computer *ap = nullptr;
    mo.afterWatcherStart = [&] { writeFile(ap->folder / "race.txt", body(76, 1200)); };
    auto a = makeComputer("Alpha", bucket, "runner_lost_a", mo);
    ap = a.get();
    auto b = makeComputer("Bravo", bucket, "runner_lost_b");
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    CHECK(fs::exists(b->folder / "race.txt"));
    const fs::path away = fs::path(a->folder.string() + "_away");
    std::error_code ec;
    fs::remove_all(away, ec);
    fs::rename(a->folder, away);
    CHECK(a->clock->advance(30000));  // the scan finds nothing there
    CHECK(a->clock->advance(5000));
    CHECK(b->clock->advance(30000));
    CHECK(a->device->knownDriveState().files.count("race.txt") == 1);
    CHECK(fs::exists(b->folder / "race.txt"));
    fs::rename(away, a->folder);
    CHECK(a->clock->advance(35000));
    CHECK(b->clock->advance(30000));
    CHECK(a->device->knownDriveState().files.count("race.txt") == 1);
    CHECK(fs::exists(b->folder / "race.txt"));
    a->runner->stop();
    b->runner->stop();
}

// A name on the Leave Out list is not read by the sync, so the watcher is never told of it: nothing about it is published.
TEST(runner_with_the_scanning_watcher_a_left_out_file_made_before_the_first_sync_is_never_published) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    mo.leaveOut = {"*.tmp"};
    Computer *ap = nullptr;
    mo.afterWatcherStart = [&] { writeFile(ap->folder / "x.tmp", body(74, 900)); };
    auto a = makeComputer("Alpha", bucket, "runner_race_leftout", mo);
    ap = a.get();
    CHECK(startAndSettle(*a));
    CHECK(a->device->knownDriveState().files.count("x.tmp") == 0);
    const uint64_t passes = a->st().publishPasses;
    const int puts = bucketPuts(*a);
    fs::remove(a->folder / "x.tmp");
    CHECK(a->clock->advance(30000));
    CHECK(a->clock->advance(5000));
    CHECK_EQ(a->st().publishPasses, passes);
    CHECK_EQ(bucketPuts(*a), puts);
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_a_quiet_hour_with_the_scanning_watcher_wakes_for_polls_and_scans) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    mo.scanningWatcher = true;
    auto a = makeComputer("Alpha", bucket, "runner_idle_scan", mo);
    writeFile(a->folder / "x.txt", body(51, 1000));
    CHECK(startAndSettle(*a));
    const uint64_t wake0 = a->runner->wakeUps();
    const uint64_t polls0 = a->st().pollPasses;
    CHECK(a->clock->advance(3600 * 1000));
    const uint64_t polls = a->st().pollPasses - polls0;
    const uint64_t wakes = a->runner->wakeUps() - wake0;
    CHECK(wakes <= polls + 3600 / 30 + 3);  // a poll or a scan, never more often
    CHECK(wakes >= 3600 / 30 - 2);
    CHECK(a->st().scanningWatcher);
    CHECK(!a->st().ranOutOfWatches);
    a->runner->stop();
}

TEST(runner_may_i_sync_now_holds_everything) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_held");
    CHECK(startAndSettle(*a));
    std::atomic<bool> may{false};
    a->runner->setMaySyncNow([&] { return may.load(); });
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::Paused);
    CHECK(a->st().heldByApp);
    CHECK(!a->st().pausedByUser);
    const uint64_t passes0 = a->st().publishPasses;
    writeFile(a->folder / "wait.txt", body(60, 1500));
    a->manual->push("wait.txt");
    CHECK(a->clock->advance(5000));
    CHECK_EQ(a->st().publishPasses, passes0);
    may = true;
    a->runner->recheck();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(!a->st().heldByApp);
    CHECK_EQ(a->st().publishPasses, passes0 + 1);
    a->runner->stop();
}

TEST(runner_pause_until_a_time_ends_by_itself) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_pause_until");
    CHECK(startAndSettle(*a));
    const int64_t until = a->clock->nowMs() + 60000;
    a->runner->pause(until);
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::Paused);
    writeFile(a->folder / "p.txt", body(61, 800));
    a->manual->push("p.txt");
    CHECK(a->clock->advanceTo(until - 1));
    CHECK(a->st().state == RunState::Paused);
    CHECK_EQ(a->st().publishPasses, uint64_t(1));
    CHECK(a->clock->advanceTo(until + 1000));
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(!a->st().pausedByUser);
    CHECK(a->st().publishPasses >= 2);
    a->runner->stop();
}

TEST(runner_a_full_disk_is_reported_and_clears_when_there_is_room) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_full_a");
    auto b = makeComputer("Bravo", bucket, "runner_full_b");
    writeFile(a->folder / "big.bin", body(70, 20000));
    CHECK(startAndSettle(*a));
    std::atomic<bool> tiny{true};
    // The rule keeps the larger of 1 GB or 5% of the disk free.
    b->device->hooks.freeSpace = [&](const fs::path &) {
        FreeSpace f;
        f.known = true;
        f.total = uint64_t(100) << 30;
        f.available = tiny ? uint64_t(500) << 20 : uint64_t(50) << 30;
        return f;
    };
    b->runner->start();
    CHECK(b->clock->awaitIdle());
    CHECK(b->has(ProblemKind::DiskFull));
    CHECK(b->st().state == RunState::NeedsAttention);
    CHECK(!fs::exists(b->folder / "big.bin"));
    tiny = false;
    CHECK(b->clock->advance(30000));
    b->runner->resume();
    CHECK(b->clock->awaitIdle());
    CHECK(b->clock->advance(30000));
    CHECK(!b->has(ProblemKind::DiskFull));
    CHECK(b->st().state == RunState::UpToDate);
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_a_file_held_open_is_listed_and_placed_later_with_nothing_new_from_the_drive) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_busy_a");
    auto b = makeComputer("Bravo", bucket, "runner_busy_b");
    writeFile(a->folder / "doc.txt", body(90, 3000));
    writeFile(a->folder / "other.txt", body(91, 3000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    CHECK(readFile(b->folder / "doc.txt") == body(90, 3000));
    // From here the file is "open in another program" for the whole short wait of two pulls (kBusyTries tries each), and for 20 tries
    // of the third: the first pull and the retry 5 s later find it held, the retry 10 s after that places the file.
    std::atomic<int> calls{0};
    b->device->hooks.moveAsideBusy = [&](const std::string &p) { return p == "doc.txt" && calls++ < 2 * kBusyTries + 20; };
    b->device->hooks.busyPause = [](int) {};  // (no real waiting)
    writeFile(a->folder / "doc.txt", body(92, 4000));
    writeFile(a->folder / "other.txt", body(93, 4000));
    a->manual->push("doc.txt");
    a->manual->push("other.txt");
    CHECK(a->clock->advance(1000));  // A publishes both
    const int aputs = bucketPuts(*a);
    CHECK(b->clock->advance(30000));  // B's poll finds them, and pulls
    CHECK(untilTrue([&] { return readFile(b->folder / "other.txt") == body(93, 4000); }, 5000));  // the other file is placed
    CHECK(readFile(b->folder / "doc.txt") == body(90, 3000));  // the held one is untouched
    CHECK(b->has(ProblemKind::FileLockedIncoming));
    bool named = false;
    for (const Problem &p : b->st().problems) named = named || (p.kind == ProblemKind::FileLockedIncoming && p.path == "doc.txt");
    CHECK(named);
    // The runner keeps trying on its own schedule (5 s, then 10 s), and nothing more comes from the drive.
    const uint64_t pulls0 = b->st().pullPasses;
    CHECK(b->clock->advance(5000));  // the second pull: held for all of its tries again
    CHECK(readFile(b->folder / "doc.txt") == body(90, 3000));
    CHECK(b->has(ProblemKind::FileLockedIncoming));
    CHECK(b->clock->advance(10000));  // the third: the hold ends within it
    CHECK(readFile(b->folder / "doc.txt") == body(92, 4000));
    CHECK_EQ(b->st().pullPasses, pulls0 + 2);
    CHECK(!b->has(ProblemKind::FileLockedIncoming));
    CHECK(b->st().state == RunState::UpToDate);
    CHECK_EQ(bucketPuts(*a), aputs);
    // Nothing waits any more: quiet from here (no pull but those a poll finds news for).
    const uint64_t pulls1 = b->st().pullPasses;
    for (int i = 0; i < 10; ++i) CHECK(b->clock->advance(30000));
    CHECK_EQ(b->st().pullPasses, pulls1);
    for (const auto &e : fs::directory_iterator(b->folder)) CHECK(e.path().filename().string().compare(0, 4, ".jd-") != 0);
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_a_name_this_drive_refuses_is_listed_and_the_rest_is_synced) {
    if (!jdtest::canMakeName(runnerDir("name_probe"), "what?.txt")) return jdtest::skip("runner_a_name_this_drive_refuses_is_listed_and_the_rest_is_synced", "this system cannot hold a file named what?.txt");
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_names");
    writeFile(a->folder / "fine.txt", body(80, 500));
    writeFile(a->folder / "docs" / "what?.txt", body(81, 500));
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::NeedsAttention);
    bool named = false;
    for (const Problem &p : a->st().problems) named = named || (p.kind == ProblemKind::NameNotAllowedHere && p.path == "docs/what?.txt");
    CHECK(named);
    CHECK_EQ(a->st().filesKnown, uint64_t(1));
    // Renamed, the problem goes.
    fs::rename(a->folder / "docs" / "what?.txt", a->folder / "docs" / "what.txt");
    a->manual->push("docs/what.txt");
    CHECK(a->clock->advance(1000));
    CHECK(!a->has(ProblemKind::NameNotAllowedHere));
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_progress_of_a_pull_and_the_last_ten_changes) {
    MemStore bucket;
    MakeOptions mo;
    auto a = makeComputer("Alpha", bucket, "runner_prog_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_prog_b", mo);
    for (int i = 0; i < 12; ++i) writeFile(a->folder / ("p" + std::to_string(i) + ".txt"), body(300 + i, 2000 + 100 * size_t(i)));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));  // joins and pulls all twelve at its start
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    const RunnerStatus s = b->st();
    CHECK_EQ(s.recent.size(), size_t(10));  // twelve happened; the last ten are kept
    CHECK_EQ(s.filesKnown, uint64_t(12));
    // While it pulled, the callback was told how much was left, and it went down.
    uint64_t first = 0, last = UINT64_MAX;
    bool bytes = false;
    bool leftSeen = false;
    {
        std::lock_guard<std::mutex> lock(b->log.m);
        for (const RunnerStatus &r : b->log.all)
            if (r.state == RunState::Syncing && !r.leftIsEstimate && r.filesLeft > 0) {
                if (!leftSeen) first = r.filesLeft;
                leftSeen = true;
                last = r.filesLeft;
                bytes = bytes || r.bytesLeft > 0;
            }
    }
    CHECK(leftSeen);
    CHECK(bytes);
    CHECK(first >= last);
    a->runner->stop();
    b->runner->stop();
}

#ifdef __linux__
TEST(runner_tells_when_the_system_ran_out_of_watches) {
    MemStore bucket;
    MakeOptions mo;
    mo.manualWatcher = false;
    auto a = makeComputer("Alpha", bucket, "runner_enospc", mo);
    // The Computer made its watcher with room; make another that is refused, and run on that.
    fs::create_directories(a->folder / "d1");
    fs::create_directories(a->folder / "d2");
    WatchOptions wo;
    wo.root = a->folder;
    wo.stateFolder = a->state;
    wo.failWatchAt = 2;
    wo.scanPeriodMs = 30000;
    RunnerOptions ro;
    ro.folder = a->folder;
    ro.stateFolder = a->state;
    ro.clock = a->clock;
    ro.watcher = makeFolderWatcher(wo);
    Device::Options dopt;
    dopt.displayName = "Alpha";
    auto device = std::make_unique<Device>(*a->mode, a->folder, a->state, dopt);
    a->runner = std::make_unique<SyncRunner>(std::move(device), std::move(ro));
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().scanningWatcher);
    CHECK(a->st().ranOutOfWatches);
    CHECK(a->st().state == RunState::UpToDate);
    // A file saved in a folder that has no watch is still noticed, at the next scan.
    writeFile(a->folder / "d2" / "late.txt", body(90, 900));
    CHECK(a->clock->advance(30000));
    CHECK(a->clock->advance(1000));
    CHECK(a->st().publishPasses >= 2);
    a->runner->stop();
}
#endif

namespace {

// Holds the runner's thread inside the bucket's next read until the test lets go.
struct ReadGate {
    std::mutex m;
    std::condition_variable cv;
    bool entered = false, release = false;
    void arm(Computer &c) {
        c.mode->readHook = [this] {
            std::unique_lock<std::mutex> lock(m);
            entered = true;
            cv.notify_all();
            cv.wait_for(lock, std::chrono::seconds(30), [&] { return release; });
        };
        c.mode->readHookArmed = true;
    }
    bool waitEntered() {
        std::unique_lock<std::mutex> lock(m);
        return cv.wait_for(lock, std::chrono::seconds(20), [&] { return entered; });
    }
    void let() {
        { std::lock_guard<std::mutex> lock(m); release = true; }
        cv.notify_all();
    }
};

// Alpha knows Bravo; Bravo has published a file Alpha has not read. The next time Alpha polls it finds something new.
// Returns with Alpha's poll due once its clock is moved past `pollAt`.
struct PollRig {
    MemStore bucket;
    std::unique_ptr<Computer> a, b;
    int64_t pollAt = 0;
    explicit PollRig(const std::string &name) {
        b = makeComputer("Bravo", bucket, name);
        a = makeComputer("Alpha", bucket, name);
        writeFile(b->folder / "seed.txt", body(6, 500));  // a computer with nothing published is not known to the others
        CHECK(startAndSettle(*b));
        CHECK(startAndSettle(*a));  // Alpha lists the computers at its start, so it knows Bravo
        writeFile(b->folder / "news.txt", body(7, 2000));
        b->manual->push("news.txt");
        CHECK(b->clock->advance(1000));
        pollAt = a->clock->nowMs() + 31000;
    }
};

}  // namespace

TEST(runner_stop_while_polling_starts_no_pull_and_returns) {
    PollRig rig("runner_stop_poll");
    Computer &a = *rig.a;
    const uint64_t pulls0 = a.st().pullPasses;
    ReadGate gate;
    gate.arm(a);
    const uint64_t kicks0 = a.clock->kicks();
    a.clock->jumpTo(rig.pollAt);
    CHECK(gate.waitEntered());  // the poll is on the network
    std::thread t([&] { a.runner->stop(); });
    CHECK(untilTrue([&] { return a.clock->kicks() > kicks0; }));  // stop() has been asked for
    gate.let();
    t.join();
    CHECK_EQ(a.st().pullPasses, pulls0);  // what the poll found waits for the next start
    CHECK(a.st().pollPasses >= 1);
}

TEST(runner_pause_between_publish_and_pull_starts_no_pull) {
    if (!jdtest::canMakeName(runnerDir("name_probe"), "bad:name.txt")) return jdtest::skip("runner_pause_between_publish_and_pull_starts_no_pull", "this system cannot hold a file named bad:name.txt");
    MemStore bucket;
    std::atomic<bool> done{false};
    std::function<void()> pauseOnce;
    MakeOptions mo;
    mo.badNameStep = [&] { if (pauseOnce) pauseOnce(); };
    auto a = makeComputer("Alpha", bucket, "runner_pause_between", mo);
    CHECK(startAndSettle(*a));
    const uint64_t pulls0 = a->st().pullPasses;
    const uint64_t pubs0 = a->st().publishPasses;
    // The walk for refused names runs after the publish has ended and before its pull begins: the moment between.
    pauseOnce = [&] {
        if (!done.exchange(true)) a->runner->pause();
    };
    writeFile(a->folder / "n.txt", body(8, 3000));
    writeFile(a->folder / "bad:name.txt", body(9, 100));
    a->manual->push("n.txt");
    a->manual->push("bad:name.txt");
    CHECK(a->clock->advance(1000));
    CHECK(done);
    CHECK_EQ(a->st().publishPasses, pubs0 + 1);
    CHECK_EQ(a->st().pullPasses, pulls0);
    CHECK(a->st().state == RunState::Paused);
    // Resumed, the pull that was held back is made.
    a->runner->resume();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().pullPasses > pulls0);
    CHECK(a->st().state != RunState::Paused);
    a->runner->stop();
}

TEST(runner_pause_during_the_bad_name_walk_stops_the_walk) {
    if (!jdtest::canMakeName(runnerDir("name_probe"), "what?.txt")) return jdtest::skip("runner_pause_during_the_bad_name_walk_stops_the_walk", "this system cannot hold a file named what?.txt");
    MemStore bucket;
    MakeOptions mo;
    std::atomic<int> steps{0};
    Computer *self = nullptr;
    mo.badNameStep = [&] {
        if (steps++ == 0) self->runner->pause();
    };
    auto a = makeComputer("Alpha", bucket, "runner_walk_pause", mo);
    self = a.get();
    for (int i = 0; i < 400; ++i) writeFile(a->folder / ("f" + std::to_string(1000 + i) + ".txt"), body(i, 50));
    writeFile(a->folder / "what?.txt", body(9, 50));  // the drive refuses this name: a walk looks for it
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::Paused);
    CHECK(steps >= 1 && steps <= 2);  // 400 entries make over 20 steps; a walk that heard the pause stopped at once
    const uint64_t pulls = a->st().pullPasses;
    // Resumed, the walk is made again, and finds the name.
    a->runner->resume();
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::NameNotAllowedHere));
    CHECK(a->st().pullPasses > pulls);
    a->runner->stop();
}

#ifndef _WIN32
TEST(runner_a_file_that_cannot_be_read_is_a_problem_and_is_tried_again) {
#ifdef __linux__
    if (geteuid() == 0) return;  // root reads everything: nothing to show
#endif
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_unreadable");
    writeFile(a->folder / "fine.txt", body(10, 1000));
    writeFile(a->folder / "locked.txt", body(11, 1500));
    fs::permissions(a->folder / "locked.txt", fs::perms::none);
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    // Not "up to date": the file is named, and counted.
    CHECK(a->st().state == RunState::NeedsAttention);
    bool named = false;
    for (const Problem &p : a->st().problems) named = named || (p.kind == ProblemKind::FileNoPermission && p.path == "locked.txt" && p.count == 1);
    CHECK(named);
    CHECK_EQ(a->st().filesKnown, uint64_t(1));
    // Tried again on the back-off timer (5 s, then 10 s), with no event from the folder.
    const uint64_t pubs = a->st().publishPasses;
    CHECK(a->clock->advance(5000));
    CHECK(a->st().publishPasses > pubs);
    CHECK(a->st().state == RunState::NeedsAttention);
    const uint64_t pubs2 = a->st().publishPasses;
    CHECK(a->clock->advance(4000));
    CHECK_EQ(a->st().publishPasses, pubs2);  // doubled: not yet
    // Readable now: the next try publishes it and the problem goes.
    fs::permissions(a->folder / "locked.txt", fs::perms::owner_read | fs::perms::owner_write);
    CHECK(a->clock->advance(6000));
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(a->st().problems.empty());
    CHECK_EQ(a->st().filesKnown, uint64_t(2));
    // And it stays quiet from then on.
    const uint64_t pubs3 = a->st().publishPasses;
    CHECK(a->clock->advance(120000));
    CHECK_EQ(a->st().publishPasses, pubs3);
    a->runner->stop();
}
#endif

// The reasons a file cannot be opened, from the system's own codes (the same on every system).
TEST(read_fault_is_told_from_the_systems_own_codes) {
    CHECK(readFaultFromErrno(0) == ReadFault::None);
    CHECK(readFaultFromErrno(16) == ReadFault::Locked);  // EBUSY
    CHECK(readFaultFromErrno(26) == ReadFault::Locked);  // ETXTBSY
    CHECK(readFaultFromErrno(11) == ReadFault::Locked);  // EAGAIN, EWOULDBLOCK
    CHECK(readFaultFromErrno(13) == ReadFault::NoPermission);  // EACCES
    CHECK(readFaultFromErrno(1) == ReadFault::NoPermission);   // EPERM
    CHECK(readFaultFromErrno(2) == ReadFault::Other);          // ENOENT
    CHECK(readFaultFromErrno(5) == ReadFault::Other);          // EIO
    CHECK(readFaultFromWinError(32) == ReadFault::Locked);   // ERROR_SHARING_VIOLATION
    CHECK(readFaultFromWinError(33) == ReadFault::Locked);   // ERROR_LOCK_VIOLATION
    CHECK(readFaultFromWinError(5) == ReadFault::NoPermission);  // ERROR_ACCESS_DENIED
    CHECK(readFaultFromWinError(2) == ReadFault::Other);
    CHECK(readFaultFromWinError(0) == ReadFault::None);
#ifndef _WIN32
    const fs::path d = runnerDir("read_fault_real");
    writeFile(d / "fine.txt", "x");
    CHECK(whyUnreadable(d / "fine.txt") == ReadFault::None);
    CHECK(whyUnreadable(d / "gone.txt") == ReadFault::Other);
    setReadFault([&](const fs::path &p) { return p.filename() == "fine.txt" ? ReadFault::Locked : ReadFault::None; });
    CHECK(whyUnreadable(d / "fine.txt") == ReadFault::Locked);
    setReadFault(nullptr);
    CHECK(whyUnreadable(d / "fine.txt") == ReadFault::None);
#endif
}

#ifndef _WIN32
// A named pipe with no writer must not hold the probe: opening it for reading would wait for a writer forever.
TEST(read_probe_does_not_wait_on_a_named_pipe) {
    const fs::path d = runnerDir("read_fault_pipe");
    const fs::path pipe = d / "pipe";
    CHECK(::mkfifo(pipe.c_str(), 0600) == 0);
    std::mutex m;
    std::condition_variable cv;
    bool returned = false;
    std::thread probe([&] {
        whyUnreadable(pipe);
        std::lock_guard<std::mutex> g(m);
        returned = true;
        cv.notify_all();
    });
    std::unique_lock<std::mutex> lk(m);
    const bool inTime = cv.wait_for(lk, std::chrono::seconds(2), [&] { return returned; });
    lk.unlock();
    CHECK(inTime);
    if (!inTime) {
        // Let the stuck open finish (a writer arrives) so the thread can be joined.
        const int w = ::open(pipe.c_str(), O_WRONLY | O_NONBLOCK);
        if (w >= 0) ::close(w);
    }
    probe.join();
}
#endif

TEST(runner_a_file_another_program_holds_is_told_apart_and_is_tried_again) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_locked");
    writeFile(a->folder / "fine.txt", body(10, 1000));
    writeFile(a->folder / "Budget 2026.xlsx", body(11, 1500));
    setReadFault([](const fs::path &p) { return p.filename() == "Budget 2026.xlsx" ? ReadFault::Locked : ReadFault::None; });
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    bool named = false;
    for (const Problem &p : a->st().problems) named = named || (p.kind == ProblemKind::FileLocked && p.path == "Budget 2026.xlsx" && p.count == 1);
    CHECK(named);
    CHECK_EQ(a->countOf(ProblemKind::Other), size_t(0));
    CHECK_EQ(a->countOf(ProblemKind::FileLocked), size_t(1));  // once, however often the connection's problems are cleared
    // It waits: nothing is wrong that the person must fix.
    CHECK(a->st().state == RunState::UpToDate);
    CHECK_EQ(a->st().filesKnown, uint64_t(1));
    // The program lets go: the next try (5 s) sends it, and the problem goes.
    setReadFault(nullptr);
    CHECK(a->clock->advance(5000));
    CHECK(a->st().problems.empty());
    CHECK_EQ(a->st().filesKnown, uint64_t(2));
    a->runner->stop();
}

// A file call that throws inside a pass must not end the sync thread (an uncaught exception there stops the program).
TEST(runner_an_exception_inside_a_pass_is_a_problem_and_the_pass_is_tried_again) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_pass_throws");
    writeFile(a->folder / "fine.txt", body(10, 1000));
    std::atomic<bool> throwing{true};
    setFactsFault([&](const fs::path &p) -> bool {
        if (throwing && p.filename() == "fine.txt") throw std::runtime_error("a file call threw");
        return false;
    });
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::NeedsAttention);
    CHECK_EQ(a->countOf(ProblemKind::Other), size_t(1));
    // The call works again: the next try (5 s) syncs the file, and the problem goes.
    throwing = false;
    CHECK(a->clock->advance(5000));
    setFactsFault(nullptr);
    CHECK(a->st().problems.empty());
    CHECK(a->st().state == RunState::UpToDate);
    CHECK_EQ(a->st().filesKnown, uint64_t(1));
    a->runner->stop();
}

TEST(runner_a_file_this_user_may_not_read_is_told_apart) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_noperm");
    writeFile(a->folder / "fine.txt", body(10, 1000));
    writeFile(a->folder / "secret.txt", body(11, 1500));
    setReadFault([](const fs::path &p) { return p.filename() == "secret.txt" ? ReadFault::NoPermission : ReadFault::None; });
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    setReadFault(nullptr);
    bool named = false;
    for (const Problem &p : a->st().problems) named = named || (p.kind == ProblemKind::FileNoPermission && p.path == "secret.txt");
    CHECK(named);
    CHECK(a->st().state == RunState::NeedsAttention);
    a->runner->stop();
}

TEST(runner_a_gone_bucket_and_a_full_account_are_typed) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_typed_store");
    writeFile(a->folder / "x.txt", body(30, 1000));
    a->mode->mode = ModeStore::BucketGone;
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::BucketGone));
    CHECK(!a->has(ProblemKind::Other));
    CHECK(a->st().state == RunState::NeedsAttention);
    a->mode->mode = ModeStore::StorageFull;
    a->runner->networkBack();
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::StorageFull));
    CHECK(!a->has(ProblemKind::BucketGone));  // the old answer is replaced, not kept beside it
    CHECK(!a->has(ProblemKind::AccessDenied));
    CHECK(a->st().state == RunState::NeedsAttention);
    a->mode->mode = ModeStore::Online;
    a->runner->networkBack();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().problems.empty());
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

// The file being sent or fetched is in the status while a pass runs, and gone between files and passes.
TEST(runner_status_names_the_file_in_flight) {
    MemStore bucket;
    MakeOptions mo;
    mo.packTarget = 16 * 1024;  // a pack goes out while a file is still being read
    auto a = makeComputer("Alpha", bucket, "runner_flight_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_flight_b", mo);
    const std::set<std::string> names = {"one.txt", "two.txt", "three.txt"};
    for (const std::string &n : names) writeFile(a->folder / n, body(int(n.size()), 200000));
    std::mutex seenM;
    std::set<std::string> seen;
    bool badName = false;
    // The file being stored is named while it is stored (the hook runs when the file is stored and not yet checked again).
    a->device->hooks.afterStore = [&](const std::string &path) {
        const std::string f = a->runner->status().currentFile;
        std::lock_guard<std::mutex> lock(seenM);
        if (f == path) seen.insert(f);
        else badName = true;
    };
    CHECK(startAndSettle(*a));
    a->device->hooks.afterStore = nullptr;
    CHECK(a->st().currentFile.empty());  // between passes
    {
        std::lock_guard<std::mutex> lock(seenM);
        CHECK(!badName);
        CHECK_EQ(seen.size(), size_t(3));
    }
    {
        std::lock_guard<std::mutex> lock(seenM);
        seen.clear();
    }
    b->mode->traffic = [&] {
        const std::string f = b->runner->status().currentFile;
        std::lock_guard<std::mutex> lock(seenM);
        if (!f.empty()) seen.insert(f);
        if (!f.empty() && !names.count(f)) badName = true;
    };
    CHECK(startAndSettle(*b));  // joins and pulls all three
    b->mode->traffic = nullptr;
    CHECK(b->st().currentFile.empty());
    {
        std::lock_guard<std::mutex> lock(seenM);
        CHECK(!badName);
        CHECK(!seen.empty());
    }
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_a_churning_file_is_left_out_when_another_file_is_published) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_leave_out_a");
    auto b = makeComputer("Bravo", bucket, "runner_leave_out_b");
    const std::string original = body(1, 2000);
    writeFile(a->folder / "log.db", original);
    CHECK(startAndSettle(*a));
    const fs::path f = a->folder / "log.db";
    // Rewritten every 200 ms for 36 s; at 32 s another file is saved and rests.
    std::string last;
    for (int i = 0; i < 180; ++i) {
        last = (i % 2) ? body(i + 5, 3000) : body(i + 5, 1200);
        writeFile(f, last);
        a->manual->push("log.db");
        if (i == 160) {
            writeFile(a->folder / "other.txt", body(500, 700));
            a->manual->push("other.txt");
        }
        CHECK(a->clock->advance(200));
    }
    CHECK(a->has(ProblemKind::FileInUse));
    CHECK(a->st().publishPasses >= 2);  // other.txt went, though log.db was still changing
    // Another computer sees other.txt and log.db as it was before the churn: no half-written state.
    CHECK(startAndSettle(*b));
    CHECK(readFile(b->folder / "other.txt") == body(500, 700));
    CHECK(readFile(b->folder / "log.db") == original);
    // It rests: published, and the problem goes.
    a->manual->push("log.db");
    CHECK(a->clock->advance(1000));
    CHECK(!a->has(ProblemKind::FileInUse));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return readFile(b->folder / "log.db") == last; }, 10000));
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_a_missing_folder_publishes_nothing_and_is_resumed_when_it_returns) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_root_lost_a");
    auto b = makeComputer("Bravo", bucket, "runner_root_lost_b");
    const std::string keep = body(1, 2000), deep = body(2, 3000);
    writeFile(a->folder / "keep.txt", keep);
    writeFile(a->folder / "sub" / "deep.txt", deep);
    CHECK(startAndSettle(*a));
    const uint64_t pubs = a->st().publishPasses, pulls = a->st().pullPasses;
    const int puts = bucketPuts(*a);
    // The disk is unmounted: the mount point is an empty folder (the worst case: it looks like "all deleted").
    fs::remove_all(a->folder / "sub");
    fs::remove(a->folder / "keep.txt");
    a->manual->setLost(true);
    a->manual->push("keep.txt");
    a->manual->push("sub/deep.txt");
    a->runner->recheck();
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderMissing));
    CHECK(a->st().state == RunState::NeedsAttention);
    for (int i = 0; i < 4; ++i) CHECK(a->clock->advance(31000));
    CHECK_EQ(a->st().publishPasses, pubs);
    CHECK_EQ(a->st().pullPasses, pulls);
    CHECK_EQ(bucketPuts(*a), puts);
    // Nothing was deleted from the drive: another computer still gets everything.
    CHECK(startAndSettle(*b));
    CHECK(readFile(b->folder / "keep.txt") == keep);
    CHECK(readFile(b->folder / "sub" / "deep.txt") == deep);
    // The disk is back, with what was on it and one more file: the runner notices by itself and rescans.
    writeFile(a->folder / "keep.txt", keep);
    writeFile(a->folder / "sub" / "deep.txt", deep);
    writeFile(a->folder / "added.txt", body(3, 500));
    a->manual->setLost(false);
    CHECK(a->clock->awaitIdle());
    CHECK(!a->has(ProblemKind::FolderMissing));
    CHECK(a->st().publishPasses > pubs);
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return fs::exists(b->folder / "added.txt"); }, 10000));
    CHECK(fs::exists(b->folder / "keep.txt"));
    a->runner->stop();
    b->runner->stop();
}

// An emptied folder (a mount point, or a blank disk) stops the sync, deletes nothing, pulls nothing, and asks.
TEST(runner_an_emptied_folder_asks_and_deletes_nothing_and_pulls_nothing) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_empty_a");
    auto b = makeComputer("Bravo", bucket, "runner_empty_b");
    const std::string keep = body(1, 2000), deep = body(2, 3000);
    writeFile(a->folder / "keep.txt", keep);
    writeFile(a->folder / "sub" / "deep.txt", deep);
    CHECK(startAndSettle(*a));
    const int puts = bucketPuts(*a);
    fs::remove_all(a->folder / "sub");
    fs::remove(a->folder / "keep.txt");
    a->manual->push("keep.txt");
    a->manual->push("sub/deep.txt");
    CHECK(a->clock->advance(2000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderEmpty));
    CHECK(a->st().state == RunState::NeedsAttention);
    uint64_t shown = 0;
    for (const Problem &p : a->st().problems)
        if (p.kind == ProblemKind::FolderEmpty) shown = p.count;
    CHECK_EQ(shown, uint64_t(2));
    // Another computer adds a file: a pull would put it into the empty folder. It must not.
    CHECK(startAndSettle(*b));
    writeFile(b->folder / "new.txt", body(3, 500));
    b->manual->push("new.txt");
    CHECK(b->clock->advance(2000));
    CHECK(b->clock->awaitIdle());
    const uint64_t pulls = a->st().pullPasses, polls = a->st().pollPasses;
    for (int i = 0; i < 6; ++i) CHECK(a->clock->advance(31000));
    CHECK_EQ(a->st().pullPasses, pulls);
    CHECK_EQ(a->st().pollPasses, polls);
    CHECK(!fs::exists(a->folder / "new.txt"));
    CHECK(a->has(ProblemKind::FolderEmpty));
    CHECK(a->st().state == RunState::NeedsAttention);
    CHECK_EQ(bucketPuts(*a), puts);
    // Nothing was deleted from the drive.
    CHECK(readFile(b->folder / "keep.txt") == keep);
    CHECK(readFile(b->folder / "sub" / "deep.txt") == deep);
    // A click that shows another number is a click on a notice that is gone: nothing happens.
    a->runner->deleteAll(99);
    CHECK(a->clock->advance(6000));
    CHECK(a->has(ProblemKind::FolderEmpty));
    // The disk comes back: the notice goes by itself and nothing is deleted.
    writeFile(a->folder / "keep.txt", keep);
    writeFile(a->folder / "sub" / "deep.txt", deep);
    a->manual->push("keep.txt");
    CHECK(a->clock->advance(6000));
    CHECK(a->clock->awaitIdle());
    CHECK(!a->has(ProblemKind::FolderEmpty));
    CHECK(untilTrue([&] { return a->st().state == RunState::UpToDate; }));
    CHECK(untilTrue([&] { return fs::exists(a->folder / "new.txt"); }));  // the pull is back
    CHECK(fs::exists(a->folder / "keep.txt"));
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_delete_all_deletes_the_drives_files_once_and_syncing_is_normal_again) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_delall_a");
    auto b = makeComputer("Bravo", bucket, "runner_delall_b");
    writeFile(a->folder / "one.txt", body(1, 1000));
    writeFile(a->folder / "two.txt", body(2, 1000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    fs::remove(a->folder / "one.txt");
    fs::remove(a->folder / "two.txt");
    a->manual->push("one.txt");
    CHECK(a->clock->advance(2000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderEmpty));
    a->runner->deleteAll(2);
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return !a->has(ProblemKind::FolderEmpty); }));
    CHECK(!fs::exists(a->state / "delete-all"));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return !fs::exists(b->folder / "one.txt") && !fs::exists(b->folder / "two.txt"); }));
    // Normal again: a new file goes out, and another computer's file comes in.
    writeFile(b->folder / "three.txt", body(3, 500));
    b->manual->push("three.txt");
    CHECK(b->clock->advance(2000));
    CHECK(a->clock->advance(30000));
    CHECK(untilTrue([&] { return fs::exists(a->folder / "three.txt"); }));
    CHECK(!a->has(ProblemKind::FolderEmpty));
    a->runner->stop();
    b->runner->stop();
}

// D3: a click on a notice that shows another number is not carried out and not forgotten: the notice is drawn again as it is now.
TEST(runner_a_click_on_a_notice_with_another_count_redraws_it_and_deletes_nothing) {
    MemStore bucket;
    MakeOptions mo;
    mo.heldReadMs = 1;
    auto a = makeComputer("Alpha", bucket, "runner_stale_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_stale_b");
    writeFile(a->folder / "one.txt", body(1, 1000));
    writeFile(a->folder / "two.txt", body(2, 1000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    fs::remove(a->folder / "one.txt");
    fs::remove(a->folder / "two.txt");
    a->manual->push("one.txt");
    CHECK(a->clock->advance(2000));
    CHECK(a->clock->awaitIdle());
    auto shownCount = [&] {
        uint64_t n = 0;
        for (const Problem &p : a->st().problems)
            if (p.kind == ProblemKind::FolderEmpty) n = p.count;
        return n;
    };
    CHECK_EQ(shownCount(), uint64_t(2));
    // Another computer takes one file off the drive: the next look at the drive shows one.
    fs::remove(b->folder / "one.txt");
    b->manual->push("one.txt");
    CHECK(b->clock->advance(2000));
    CHECK(b->clock->awaitIdle());
    // A click on the notice that said 2 (the person has not seen the new number): nothing is deleted, the notice is redrawn.
    auto emitted = [&] {
        std::lock_guard<std::mutex> lock(a->log.m);
        return a->log.all.size();
    };
    const size_t logged = emitted();
    for (int i = 0; i < 2; ++i) CHECK(a->clock->advance(5000));  // (a held look reads the drive)
    a->runner->deleteAll(2);
    CHECK(a->clock->awaitIdle());
    CHECK(emitted() > logged);
    CHECK(a->has(ProblemKind::FolderEmpty));
    CHECK_EQ(shownCount(), uint64_t(1));
    CHECK(fs::exists(b->folder / "two.txt"));
    // A click on the number now shown is carried out.
    a->runner->deleteAll(1);
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return !a->has(ProblemKind::FolderEmpty); }));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return !fs::exists(b->folder / "two.txt"); }));
    a->runner->stop();
    b->runner->stop();
}

// D3: another computer takes every file off the drive while this one is held: nothing is in question, and the notice goes.
TEST(runner_a_notice_goes_when_a_delete_all_would_delete_nothing) {
    MemStore bucket;
    MakeOptions mo;
    mo.heldReadMs = 1;
    auto a = makeComputer("Alpha", bucket, "runner_zero_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_zero_b");
    writeFile(a->folder / "one.txt", body(1, 1000));
    writeFile(a->folder / "two.txt", body(2, 1000));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    fs::remove(a->folder / "one.txt");
    fs::remove(a->folder / "two.txt");
    a->manual->push("one.txt");
    CHECK(a->clock->advance(2000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderEmpty));
    fs::remove(b->folder / "one.txt");
    fs::remove(b->folder / "two.txt");
    b->manual->push("one.txt");
    CHECK(b->clock->advance(2000));
    CHECK(b->clock->awaitIdle());
    CHECK(b->has(ProblemKind::FolderEmpty));
    b->runner->deleteAll(2);
    CHECK(b->clock->awaitIdle());
    CHECK(untilTrue([&] { return !b->has(ProblemKind::FolderEmpty); }));
    for (int i = 0; i < 8; ++i) CHECK(a->clock->advance(5000));
    CHECK(untilTrue([&] { return !a->has(ProblemKind::FolderEmpty); }));
    CHECK(untilTrue([&] { return a->st().state == RunState::UpToDate; }));
    a->runner->stop();
    b->runner->stop();
}

// D5: a click that waited (the drive was backing off) is not carried out on a later hold that began after the folder was gone.
TEST(runner_a_click_that_waited_does_not_answer_a_later_hold) {
    MemStore bucket;
    MakeOptions mo;
    mo.heldReadMs = 1;
    auto a = makeComputer("Alpha", bucket, "runner_replay_a", mo);
    auto b = makeComputer("Bravo", bucket, "runner_replay_b");
    const std::string keep = body(1, 2000), deep = body(2, 3000);
    writeFile(a->folder / "keep.txt", keep);
    writeFile(a->folder / "sub" / "deep.txt", deep);
    CHECK(startAndSettle(*a));
    fs::remove_all(a->folder / "sub");
    fs::remove(a->folder / "keep.txt");
    a->manual->push("keep.txt");
    CHECK(a->clock->advance(2000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderEmpty));
    // The network goes: the next look at the drive fails, and the drive backs off.
    a->mode->mode = ModeStore::Offline;
    for (int i = 0; i < 7; ++i) CHECK(a->clock->advance(5000));
    CHECK(a->st().state == RunState::NotConnected);
    CHECK(a->has(ProblemKind::FolderEmpty));
    a->runner->deleteAll(2);  // the person clicks; the click waits for the drive
    // The disk is unmounted (the folder is gone), the network is back, and later the mount point shows up empty: a new hold.
    fs::remove_all(a->folder);
    a->manual->setLost(true);
    a->mode->mode = ModeStore::Online;
    a->runner->networkBack();
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderMissing));
    fs::create_directories(a->folder);
    a->manual->setLost(false);
    CHECK(a->clock->awaitIdle());
    for (int i = 0; i < 3; ++i) CHECK(a->clock->advance(6000));
    CHECK(a->has(ProblemKind::FolderEmpty));  // asked again: the old click was not the answer
    CHECK(startAndSettle(*b));
    CHECK(readFile(b->folder / "keep.txt") == keep);  // nothing was deleted from the drive
    CHECK(readFile(b->folder / "sub" / "deep.txt") == deep);
    a->runner->stop();
    b->runner->stop();
}

// A publish that writes a batch is followed by a pull in the same cycle: from outside it is one pass, never "up to date" in between.
TEST(runner_a_publish_and_the_pull_after_it_are_one_pass_from_outside) {
    if (!jdtest::canMakeName(runnerDir("name_probe"), "bad:name.txt")) return jdtest::skip("runner_a_publish_and_the_pull_after_it_are_one_pass_from_outside", "this system cannot hold a file named bad:name.txt");
    MemStore bucket;
    std::atomic<int> gapLooks{0};
    std::atomic<int> gapUpToDate{0};
    std::atomic<bool> counting{false};
    std::atomic<SyncRunner *> runner{nullptr};
    MakeOptions mo;
    // The walk for refused names runs in the gap (the publish has ended, its pull has not begun): look at the status there.
    mo.badNameStep = [&] {
        SyncRunner *r = runner;
        if (!counting || !r) return;
        ++gapLooks;
        const RunState st = r->status().state;
        if (st == RunState::UpToDate || st == RunState::Starting) ++gapUpToDate;
    };
    auto a = makeComputer("Alpha", bucket, "runner_one_pass", mo);
    runner = a->runner.get();
    writeFile(a->folder / "first.txt", body(1, 2000));
    CHECK(startAndSettle(*a));
    const uint64_t pubs0 = a->st().publishPasses, pulls0 = a->st().pullPasses;
    const size_t logged = a->log.count();
    counting = true;
    writeFile(a->folder / "n.txt", body(8, 3000));
    writeFile(a->folder / "bad:name.txt", body(9, 100));
    a->manual->push("n.txt");
    a->manual->push("bad:name.txt");
    CHECK(a->clock->advance(1000));
    counting = false;
    CHECK(gapLooks > 0);
    CHECK_EQ(gapUpToDate.load(), 0);
    // Both passes are counted.
    CHECK_EQ(a->st().publishPasses, pubs0 + 1);
    CHECK_EQ(a->st().pullPasses, pulls0 + 1);
    // And no status the runner delivered between the two said up to date (or starting).
    {
        std::lock_guard<std::mutex> lock(a->log.m);
        for (size_t i = logged; i < a->log.all.size(); ++i) {
            const RunnerStatus &r = a->log.all[i];
            if (r.publishPasses == pubs0 + 1 && r.pullPasses == pulls0) CHECK(r.state != RunState::UpToDate);
        }
    }
    a->runner->stop();
}

// A publish that wrote no batch has no pull after it: it says up to date at once, and counts only itself.
TEST(runner_a_publish_with_no_pull_after_it_is_up_to_date_at_once) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_no_pull");
    writeFile(a->folder / "same.txt", body(1, 2000));
    CHECK(startAndSettle(*a));
    const uint64_t pubs0 = a->st().publishPasses, pulls0 = a->st().pullPasses;
    // The file is touched (same bytes): the publish looks at it and finds nothing to write.
    fs::last_write_time(a->folder / "same.txt", fs::last_write_time(a->folder / "same.txt") + std::chrono::seconds(5));
    a->manual->push("same.txt");
    CHECK(a->clock->advance(1000));
    CHECK_EQ(a->st().publishPasses, pubs0 + 1);
    CHECK_EQ(a->st().pullPasses, pulls0);
    CHECK(a->st().state == RunState::UpToDate);
    {
        std::lock_guard<std::mutex> lock(a->log.m);
        CHECK(a->log.all.back().state == RunState::UpToDate);
        CHECK_EQ(a->log.all.back().publishPasses, pubs0 + 1);
    }
    a->runner->stop();
}

// Try Again while the drive's folder is missing: the folder is looked at at once, and a folder still missing is reported again at once.
TEST(runner_try_again_with_the_folder_missing_looks_at_once_and_says_so) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_try_again_root");
    writeFile(a->folder / "keep.txt", body(1, 2000));
    CHECK(startAndSettle(*a));
    a->manual->setLost(true);
    a->runner->recheck();
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderMissing));
    CHECK(a->st().state == RunState::NeedsAttention);
    for (int round = 0; round < 2; ++round) {
        const int64_t at = a->clock->nowMs();
        const size_t before = a->log.count();
        a->runner->networkBack();
        a->runner->recheck();
        CHECK(a->clock->awaitIdle());
        CHECK(a->log.count() > before);
        CHECK_EQ(a->clock->nowMs(), at);
        CHECK(a->has(ProblemKind::FolderMissing));
        std::lock_guard<std::mutex> lock(a->log.m);
        bool said = false;
        for (size_t i = before; i < a->log.all.size(); ++i)
            for (const Problem &p : a->log.all[i].problems) said = said || p.kind == ProblemKind::FolderMissing;
        CHECK(said);
    }
    // The folder is back, with nobody telling the runner: the same request finds it at once.
    a->manual->setLostQuietly(false);
    a->runner->networkBack();
    a->runner->recheck();
    CHECK(a->clock->awaitIdle());
    CHECK(!a->has(ProblemKind::FolderMissing));
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_stop_from_two_threads_at_once_is_safe) {
    PollRig rig("runner_stop_twice");
    Computer &a = *rig.a;
    ReadGate gate;
    gate.arm(a);
    const uint64_t kicks0 = a.clock->kicks();
    a.clock->jumpTo(rig.pollAt);
    CHECK(gate.waitEntered());
    std::atomic<int> threw{0};
    auto stopIt = [&] {
        try {
            a.runner->stop();
        } catch (...) {
            ++threw;
        }
    };
    std::thread t1(stopIt), t2(stopIt);
    CHECK(untilTrue([&] { return a.clock->kicks() >= kicks0 + 2; }));  // both are inside stop()
    gate.let();
    t1.join();
    t2.join();
    CHECK_EQ(int(threw), 0);
    // And once more, and the runner can be started again.
    a.runner->stop();
    CHECK(startAndSettle(a));
    a.runner->stop();
}

TEST(runner_stop_called_from_the_status_callback_returns_without_joining_itself) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_stop_in_callback");
    writeFile(a->folder / "x.txt", body(12, 800));
    std::atomic<int> threw{0}, called{0};
    std::atomic<bool> finished{false};
    a->log.extra = [&](const RunnerStatus &st) {
        if (st.state != RunState::UpToDate || called++ != 0) return;  // once the thread has long been handed to start()
        try {
            a->runner->stop();  // on the runner's own thread: asks, and returns
        } catch (...) {
            ++threw;
        }
        finished = true;
    };
    a->runner->start();
    CHECK(untilTrue([&] { return finished.load(); }));
    CHECK_EQ(int(threw), 0);
    // The thread ends by itself; a stop() from another thread then joins it, and the runner can be started again.
    a->runner->stop();
    a->log.extra = nullptr;
    CHECK(startAndSettle(*a));
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_asks_may_i_sync_now_at_most_once_a_second_and_not_on_every_turn) {
    MemStore bucket;
    std::atomic<int> asked{0};
    MakeOptions mo;
    mo.maySyncNow = [&] {
        ++asked;
        return true;
    };
    auto a = makeComputer("Alpha", bucket, "runner_ask_rarely", mo);
    writeFile(a->folder / "x.txt", body(13, 800));
    CHECK(startAndSettle(*a));
    const int asked0 = asked;
    const uint64_t wakes0 = a->runner->wakeUps();
    // An idle minute of pretend time, a second at a time.
    for (int i = 0; i < 60; ++i) CHECK(a->clock->advance(1000));
    const int calls = asked - asked0;
    const uint64_t wakes = a->runner->wakeUps() - wakes0;
    CHECK(calls <= 60);                  // never more than one a second
    CHECK(uint64_t(calls) <= wakes + 1);  // and not one per turn of the loop
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_drive_generation_moves_with_publishes_and_pulls_and_a_quiet_pass_adds_none) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_changes_a");
    auto b = makeComputer("Bravo", bucket, "runner_changes_b");
    writeFile(a->folder / "one.txt", body(21, 1500));
    CHECK(startAndSettle(*a));
    CHECK(startAndSettle(*b));
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    const uint64_t a0 = a->st().driveGeneration, b0 = b->st().driveGeneration;
    CHECK(a0 >= 1);  // the first publish
    CHECK(b0 >= 1);  // the first pull
    // Polls that find nothing are passes, and change nothing.
    const uint64_t polls0 = b->st().pollPasses;
    for (int i = 0; i < 5; ++i) {
        CHECK(a->clock->advance(30000));
        CHECK(b->clock->advance(30000));
    }
    CHECK(b->st().pollPasses > polls0);
    CHECK_EQ(a->st().driveGeneration, a0);
    CHECK_EQ(b->st().driveGeneration, b0);
    // A publish moves the publisher's, and the pull on the other computer moves that one's.
    writeFile(a->folder / "two.txt", body(22, 1500));
    a->manual->push("two.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    const uint64_t a1 = a->st().driveGeneration;
    CHECK(a1 > a0);
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    const uint64_t b1 = b->st().driveGeneration;
    CHECK(b1 > b0);
    // A delete is a change on both sides.
    std::error_code ec;
    std::filesystem::remove(a->folder / "two.txt", ec);
    a->manual->push("two.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().driveGeneration > a1);
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    CHECK(b->st().driveGeneration > b1);
    // A restart does not take it back.
    const uint64_t a2 = a->st().driveGeneration;
    a->runner->stop();
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().driveGeneration >= a2);
    a->runner->stop();
    b->runner->stop();
}

// ---- restores run through the runner's own thread (history.h)

TEST(runner_a_restore_runs_between_passes_and_syncing_goes_on) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_restore_a");
    auto b = makeComputer("Bravo", bucket, "runner_restore_b");
    const std::string v1 = "first version of the file", v2 = "second version, longer than the first";
    writeFile(a->folder / "f.txt", v1);
    CHECK(startAndSettle(*a));
    writeFile(a->folder / "f.txt", v2);
    a->manual->push("f.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    RestoreOutcome out;
    CHECK(a->runner->runExclusive([&](Device &d) {
        History h(d);
        auto v = h.versions("f.txt", 0, 10);
        CHECK(v.ok() && v.value.items.size() == 2);
        if (v.ok() && v.value.items.size() == 2) out = h.restoreVersion("f.txt", v.value.items[1].id);
    }));
    CHECK(out.result == RestoreResult::Restored);
    // The restored file is an ordinary change: the runner publishes it, and another computer gets it.
    a->manual->push("f.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    CHECK(startAndSettle(*b));
    CHECK(b->clock->advance(30000));
    CHECK(untilTrue([&] { return imageOf(b->folder) == imageOf(a->folder); }, 5000));
    CHECK(imageOf(b->folder).count("f.txt") == 1);
    a->runner->stop();
    b->runner->stop();
}

TEST(runner_a_restore_works_while_paused_and_not_after_stop) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_restore_paused");
    const std::string v1 = "one", v2 = "two two two";
    writeFile(a->folder / "f.txt", v1);
    CHECK(startAndSettle(*a));
    writeFile(a->folder / "f.txt", v2);
    a->manual->push("f.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    a->runner->pause();
    CHECK(untilTrue([&] { return a->st().state == RunState::Paused; }));
    RestoreOutcome out;
    CHECK(a->runner->runExclusive([&](Device &d) {
        History h(d);
        auto v = h.versions("f.txt", 0, 10);
        if (v.ok() && v.value.items.size() == 2) out = h.restoreVersion("f.txt", v.value.items[1].id);
    }));
    CHECK(out.result == RestoreResult::Restored);
    CHECK(a->st().state == RunState::Paused);   // still paused: nothing was published
    a->runner->stop();
    CHECK(!a->runner->runExclusive([](Device &) {}));
}

TEST(runner_a_restore_waits_for_a_running_pass_to_reach_a_safe_point) {
    MemStore bucket;
    MakeOptions mo;
    mo.packTarget = 4096;
    auto a = makeComputer("Alpha", bucket, "runner_restore_mid");
    for (int i = 0; i < 30; ++i) writeFile(a->folder / ("f" + std::to_string(i) + ".bin"), body(300 + i, 6000));
    a->mode->putDelayMs = 20;
    a->runner->start();
    CHECK(untilTrue([&] { return a->mode->putsSeen >= 3; }));
    bool ran = false;
    CHECK(a->runner->runExclusive([&](Device &) { ran = true; }));
    CHECK(ran);
    a->mode->putDelayMs = 0;
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return a->st().state == RunState::UpToDate; }));
    CHECK(a->st().problems.empty());
    a->runner->stop();
}

TEST(runner_a_pause_left_over_from_earlier_work_does_not_cancel_a_restore) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_restore_stale");
    writeFile(a->folder / "f.txt", "one");
    CHECK(startAndSettle(*a));
    writeFile(a->folder / "f.txt", "two two two");
    a->manual->push("f.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    // A request to stop that nothing answered (a pause or stop that came as a pass was ending).
    a->device->requestPause();
    RestoreOutcome out;
    CHECK(a->runner->runExclusive([&](Device &d) {
        History h(d);
        auto v = h.versions("f.txt", 0, 10);
        if (v.ok() && v.value.items.size() == 2) out = h.restoreVersion("f.txt", v.value.items[1].id);
    }));
    CHECK(out.result == RestoreResult::Restored);
    CHECK_EQ(readFile(a->folder / "f.txt"), std::string("one"));
    a->runner->stop();
}

TEST(runner_a_throwing_task_does_not_end_the_runner) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_task_throws");
    writeFile(a->folder / "f.txt", body(1, 3000));
    CHECK(startAndSettle(*a));
    CHECK(!a->runner->runExclusive([](Device &) { throw std::runtime_error("boom"); }));
    CHECK(!a->runner->runExclusive([](Device &) { throw 7; }));
    // The runner is alive: another task runs, and syncing goes on.
    bool ran = false;
    CHECK(a->runner->runExclusive([&](Device &) { ran = true; }));
    CHECK(ran);
    const int puts = bucketPuts(*a);
    writeFile(a->folder / "g.txt", body(2, 3000));
    a->manual->push("g.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    CHECK(bucketPuts(*a) > puts);
    a->runner->stop();
}

TEST(runner_says_why_a_task_did_not_run) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_task_result");
    writeFile(a->folder / "f.txt", body(1, 3000));
    CHECK(startAndSettle(*a));
    std::string why;
    CHECK(a->runner->runTask([](Device &) {}) == TaskResult::Done);
    CHECK(a->runner->runTask([](Device &) { throw std::runtime_error("boom"); }, &why) == TaskResult::Failed);
    CHECK(why.find("boom") != std::string::npos);
    CHECK(a->runner->runTask([](Device &) { throw 7; }, &why) == TaskResult::Failed);
    CHECK(!why.empty());
    CHECK(a->runner->runTask([](Device &) {}) == TaskResult::Done);   // still alive
    a->runner->stop();
    CHECK(a->runner->runTask([](Device &) {}) == TaskResult::NotRun);
}

TEST(runner_a_task_queued_behind_another_runs_after_it_and_stop_releases_the_queue) {
    for (int stopping = 0; stopping < 2; ++stopping) {
        MemStore bucket;
        auto a = makeComputer("Alpha", bucket, "runner_task_queue" + std::to_string(stopping));
        writeFile(a->folder / "f.txt", body(1, 3000));
        CHECK(startAndSettle(*a));
        std::atomic<bool> inFirst{false}, release{false};
        std::vector<int> order;
        std::mutex om;
        TaskResult r1 = TaskResult::NotRun, r2 = TaskResult::NotRun;
        std::thread t1([&] {
            r1 = a->runner->runTask([&](Device &) {
                inFirst = true;
                for (int i = 0; i < 20000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                std::lock_guard<std::mutex> lock(om);
                order.push_back(1);
            });
        });
        CHECK(untilTrue([&] { return inFirst.load(); }));
        std::thread t2([&] {
            r2 = a->runner->runTask([&](Device &) {
                std::lock_guard<std::mutex> lock(om);
                order.push_back(2);
            });
        });
        std::thread stopper;
        if (stopping) stopper = std::thread([&] { a->runner->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));   // the second is queued, and stop() has been called
        release = true;
        t1.join();
        t2.join();
        if (stopper.joinable()) stopper.join();
        CHECK(r1 == TaskResult::Done);
        if (stopping) {
            CHECK(r2 == TaskResult::NotRun);
            CHECK(order == std::vector<int>({1}));
        } else {
            CHECK(r2 == TaskResult::Done);
            CHECK(order == std::vector<int>({1, 2}));
        }
        a->runner->stop();
    }
}

TEST(runner_pause_and_stop_reach_a_restore_that_is_running) {
    for (int how = 0; how < 2; ++how) {   // 0: pause(), 1: stop()
        MemStore bucket;
        auto a = makeComputer("Alpha", bucket, "runner_restore_cancel" + std::to_string(how));
        for (int i = 0; i < 5; ++i) writeFile(a->folder / ("f" + std::to_string(i) + ".txt"), body(600 + i, 3000));
        writeFile(a->folder / "zz-keep.txt", body(95, 300));  // (a folder that loses its last file is asked about)
        CHECK(startAndSettle(*a));
        for (int i = 0; i < 5; ++i) {
            fs::remove(a->folder / ("f" + std::to_string(i) + ".txt"));
            a->manual->push("f" + std::to_string(i) + ".txt");
        }
        CHECK(a->clock->advance(3000));
        CHECK(a->clock->awaitIdle());
        std::atomic<bool> inFirst{false}, release{false};
        FolderRestore fr;
        TaskResult tr = TaskResult::NotRun;
        std::thread t([&] {
            tr = a->runner->runTask([&](Device &d) {
                History h(d);
                RestoreControl rc;
                rc.onFile = [&](const RestoreOutcome &) {
                    inFirst = true;
                    for (int i = 0; i < 20000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                };
                fr = h.restoreDeletedFolder("", rc);
            });
        });
        CHECK(untilTrue([&] { return inFirst.load(); }));
        std::thread stopper;
        if (how == 0) a->runner->pause();
        else stopper = std::thread([&] { a->runner->stop(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));   // stop() has been called
        release = true;
        t.join();
        if (stopper.joinable()) stopper.join();
        CHECK(tr == TaskResult::Done);
        CHECK(fr.cancelled);
        CHECK_EQ(fr.restored, uint64_t(1));   // it stopped at the next file
        size_t there = 0;
        for (int i = 0; i < 5; ++i) there += fs::exists(a->folder / ("f" + std::to_string(i) + ".txt"));
        CHECK_EQ(there, size_t(1));
        a->runner->stop();
    }
}

TEST(runner_status_says_restoring_and_names_the_file) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_restore_status");
    writeFile(a->folder / "f.txt", "one");
    CHECK(startAndSettle(*a));
    writeFile(a->folder / "f.txt", "two two two");
    a->manual->push("f.txt");
    CHECK(a->clock->advance(3000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::UpToDate);
    RunState during = RunState::UpToDate;
    std::string file;
    RestoreOutcome out;
    CHECK(a->runner->runTask([&](Device &d) {
        History h(d);
        h.killAt = [&](const std::string &where, const std::string &) {
            if (where == "staged") {
                const RunnerStatus s = a->runner->status();
                during = s.state;
                file = s.currentFile;
            }
            return false;
        };
        auto v = h.versions("f.txt", 0, 10);
        if (v.ok() && v.value.items.size() == 2) out = h.restoreVersion("f.txt", v.value.items[1].id);
    }) == TaskResult::Done);
    CHECK(out.result == RestoreResult::Restored);
    CHECK(during == RunState::Restoring);
    CHECK_EQ(file, std::string("f.txt"));
    CHECK(a->st().currentFile.empty());
    CHECK(a->st().state != RunState::Restoring);
    a->runner->stop();
}

TEST(runner_a_changed_leave_out_list_takes_effect_at_the_next_sync_without_a_restart) {
    MemStore bucket;
    MakeOptions mo;
    mo.leaveOut = {"*.tmp"};
    auto a = makeComputer("Alpha", bucket, "runner_leaveout", mo);
    writeFile(a->folder / "keep.txt", body(90, 800));
    writeFile(a->folder / "n.tmp", body(91, 800));
    CHECK(startAndSettle(*a));
    CHECK_EQ(a->st().filesKnown, uint64_t(1));
    // The name comes off the list while the program runs: the next sync takes the file like any other new file.
    a->runner->setLeaveOut({});
    CHECK(untilTrue([&] { return a->st().filesKnown == 2; }));
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().state == RunState::UpToDate);
    CHECK(a->device->knownDriveState().files.count("n.tmp") == 1);
    // And back on it: the file stays where it is, and nothing is deleted from the drive.
    a->runner->setLeaveOut({"*.tmp"});
    CHECK(a->clock->awaitIdle());
    // A pass has to run for the deletion below to be looked at at all: count it, so the check cannot pass by a pass that never came.
    const uint64_t passesBefore = a->st().publishPasses;
    fs::remove(a->folder / "n.tmp");
    a->manual->push("n.tmp");
    CHECK(a->clock->advance(1000));
    CHECK(untilTrue([&] { return a->st().publishPasses > passesBefore; }));
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().publishPasses > passesBefore);
    CHECK(a->device->knownDriveState().files.count("n.tmp") == 1);
    a->runner->stop();
}

TEST(runner_a_drive_file_blocked_by_a_folder_of_left_out_files_is_a_problem_to_fix) {
    MemStore bucket;
    MakeOptions mo;
    mo.leaveOut = {"*.tmp"};
    auto a = makeComputer("Alpha", bucket, "runner_leaveout_block", mo);
    auto b = makeComputer("Bravo", bucket, "runner_leaveout_block");
    writeFile(b->folder / "x", body(92, 600));   // a file named x in the drive
    CHECK(b->device->sync().ok());
    writeFile(a->folder / "x/scratch.tmp", body(93, 600));   // a folder named x that holds only a left-out file
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return a->has(ProblemKind::Other); }));
    CHECK(a->st().state == RunState::NeedsAttention);
    CHECK(readFile(a->folder / "x/scratch.tmp") == body(93, 600));
    bool said = false;
    for (const Problem &p : a->st().problems)
        if (p.kind == ProblemKind::Other && p.path == "x") {
            said = true;
            CHECK(p.message == "A folder with this name holds files on the Leave Out list, so the file from your drive cannot be put here.");
        }
    CHECK(said);
    a->runner->stop();
}

// G4: a held folder is looked at every 5 s at first, then less often while nothing changes (a look reads every recorded file); a change
// in the folder, a click, or Try Again makes the next look soon.
TEST(runner_a_held_look_backs_off_and_starts_over_on_news) {
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_backoff_a");
    writeFile(a->folder / "one.txt", body(1, 1000));
    writeFile(a->folder / "two.txt", body(2, 1000));
    CHECK(startAndSettle(*a));
    fs::remove(a->folder / "one.txt");
    fs::remove(a->folder / "two.txt");
    a->manual->push("one.txt");
    CHECK(a->clock->advance(2000));
    CHECK(a->clock->awaitIdle());
    CHECK(a->has(ProblemKind::FolderEmpty));
    uint64_t before = a->st().publishPasses;
    CHECK(a->clock->advance(600000));  // ten minutes: 120 looks at one every 5 s
    uint64_t looks = a->st().publishPasses - before;
    CHECK(looks >= 8);
    CHECK(looks <= 20);
    CHECK(a->has(ProblemKind::FolderEmpty));
    // Quiet: a look is not due within the first 6 s (the wait is a minute by now).
    before = a->st().publishPasses;
    CHECK(a->clock->advance(6000));
    CHECK_EQ(a->st().publishPasses, before);
    // News in the folder: the next look is within 5 s.
    writeFile(a->folder / "new.txt", body(3, 400));
    a->manual->push("new.txt");
    CHECK(a->clock->advance(6000));
    CHECK(untilTrue([&] { return a->st().publishPasses > before; }));
    // A click on a notice that shows another number, and the network coming back, are asked for: a look at once.
    CHECK(a->clock->advance(600000));
    before = a->st().publishPasses;
    a->runner->deleteAll(99);
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return a->st().publishPasses > before; }));
    CHECK(a->clock->advance(600000));
    before = a->st().publishPasses;
    a->runner->networkBack();
    CHECK(a->clock->awaitIdle());
    CHECK(untilTrue([&] { return a->st().publishPasses > before; }));
    a->runner->stop();
}

namespace {
// A drive whose setting is 30 days, read by a computer whose clock is a month on: cleanup is in effect.
void cleanupRig(MemStore &bucket, Computer &c, int64_t &svc) {
    bucket.serviceClock = [&svc] { return svc; };
    DeviceId d{};
    d[0] = 9;
    CHECK(writePolicy(bucket, nullptr, d, 30).ok());
    svc += 30 * 86400;
    c.device->hooks.clock = [&svc] { return svc * 1000; };
    c.device->setListAfterWriteProven(true);
}
int64_t lastCleanupRun(Computer &c) {
    int64_t at = -1;
    CHECK(c.runner->runTask([&](Device &dev) {
        auto rep = dev.cleanupReport(true);
        if (rep.ok()) at = rep.value.lastRunAt;
    }) == TaskResult::Done);
    return at;
}
}  // namespace

TEST(runner_runs_the_cleanup_between_passes) {
    MemStore bucket;
    int64_t svc = 1800000000;
    auto a = makeComputer("Alpha", bucket, "runner_cleanup");
    cleanupRig(bucket, *a, svc);
    writeFile(a->folder / "one.txt", body(1, 3000));
    CHECK(startAndSettle(*a));
    // (the runner looks at everything again after a pass, and the clock is idle only when it has: the cleanup has had its turn)
    CHECK(lastCleanupRun(*a) > 0);
    a->runner->stop();
}

TEST(runner_does_not_run_the_cleanup_while_it_may_not_sync) {
    MemStore bucket;
    int64_t svc = 1800000000;
    MakeOptions mo;
    mo.maySyncNow = [] { return false; };   // metered or on battery
    auto a = makeComputer("Alpha", bucket, "runner_cleanup_held", mo);
    cleanupRig(bucket, *a, svc);
    writeFile(a->folder / "one.txt", body(1, 3000));
    a->runner->start();
    CHECK(a->clock->awaitIdle());
    CHECK_EQ(lastCleanupRun(*a), int64_t(0));
    a->runner->stop();
}

namespace {
// A bucket that counts the listings of packs/ (the cleanup's first reads).
class PackSpy : public MemStore {
public:
    std::atomic<int> packLists{0};
    Result<std::vector<ListedObject>> listTimed(const std::string &prefix, const std::string &after, size_t limit) override {
        if (prefix == "packs/") ++packLists;
        return MemStore::listTimed(prefix, after, limit);
    }
    Result<std::vector<std::string>> list(const std::string &prefix, const std::string &after, size_t limit) override {
        if (prefix == "packs/") ++packLists;
        return MemStore::list(prefix, after, limit);
    }
};
}  // namespace

TEST(runner_a_task_queued_before_the_cleanup_begins_goes_first) {
    PackSpy bucket;
    int64_t svc = 1800000000;
    auto a = makeComputer("Alpha", bucket, "runner_task_before_cleanup");
    cleanupRig(bucket, *a, svc);
    std::atomic<int64_t> mono{0};
    a->device->hooks.monotonicMs = [&] { return mono.load(); };
    writeFile(a->folder / "one.txt", body(1, 3000));
    CHECK(startAndSettle(*a));   // (the first cleanup has had its turn)
    // The next is due. The runner's thread is held where the device is not entered: a task queued now makes no request to stop, and
    // the cleanup would begin.
    mono = 7 * 3600 * 1000;
    std::atomic<bool> held{false}, release{false}, once{true};
    a->manual->onTake = [&] {
        if (!once.exchange(false)) return;
        held = true;
        for (int i = 0; i < 20000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    a->manual->push("one.txt");
    CHECK(untilTrue([&] { return held.load(); }));
    const int listsBefore = bucket.packLists;
    int listsAtTask = -1;
    std::thread t([&] { CHECK(a->runner->runTask([&](Device &) { listsAtTask = bucket.packLists; }) == TaskResult::Done); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // the task is queued (as the tests above wait for a queued one)
    release = true;
    t.join();
    CHECK_EQ(listsAtTask, listsBefore);   // the cleanup has not read the drive: the task came first
    a->manual->onTake = nullptr;
    CHECK(a->clock->awaitIdle());
    a->runner->stop();
}
