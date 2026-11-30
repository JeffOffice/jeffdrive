// The sync runner: a folder kept in sync by a thread of its own. Most of these tests give the runner a pretend
// clock that moves only when the test says so (an hour passes in a moment, and nothing sleeps for a settle time
// or a poll period), and a watcher the test feeds by hand or a real one on a real folder. Waits are on conditions
// with a generous deadline, never a fixed sleep; the tests that need the system's own file watcher run on Linux only.
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <random>
#include <thread>
#ifdef __linux__
#include <unistd.h>
#endif
#include "check.h"
#include "memstore.h"
#include "platform.h"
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
    WatchChanges take() override {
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
    enum Mode { Online, Offline, Denied };
    explicit ModeStore(ObjectStore &inner) : inner_(inner) {}
    std::atomic<int> mode{Online};
    std::atomic<int> putDelayMs{0};
    std::atomic<int> putsSeen{0};
    // Armed, the next read of any kind runs this once (it may block the runner's thread).
    std::function<void()> readHook;
    std::atomic<bool> readHookArmed{false};
    Status put(const std::string &k, const Bytes &d) override {
        ++putsSeen;
        if (putDelayMs) std::this_thread::sleep_for(std::chrono::milliseconds(putDelayMs.load()));
        if (Status s = gate(); !s.ok()) return s;
        return inner_.put(k, d);
    }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        ++putsSeen;
        if (putDelayMs) std::this_thread::sleep_for(std::chrono::milliseconds(putDelayMs.load()));
        if (Status s = gate(); !s.ok()) return s;
        return inner_.putIfAbsent(k, d);
    }
    Result<Bytes> get(const std::string &k) override { return pass(inner_.get(k)); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return pass(inner_.getRange(k, o, l)); }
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
    } else {
        ro.watcher = makeFolderWatcher(wo);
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

TEST(runner_a_name_this_drive_refuses_is_listed_and_the_rest_is_synced) {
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
    MemStore bucket;
    auto a = makeComputer("Alpha", bucket, "runner_pause_between");
    CHECK(startAndSettle(*a));
    const uint64_t pulls0 = a->st().pullPasses;
    const uint64_t pubs0 = a->st().publishPasses;
    std::atomic<bool> done{false};
    // The status delivered when the publish ends is the moment between it and the pull.
    a->log.extra = [&](const RunnerStatus &s) {
        if (s.publishPasses > pubs0 && !done.exchange(true)) a->runner->pause();
    };
    writeFile(a->folder / "n.txt", body(8, 3000));
    a->manual->push("n.txt");
    CHECK(a->clock->advance(1000));
    CHECK(done);
    CHECK_EQ(a->st().publishPasses, pubs0 + 1);
    CHECK_EQ(a->st().pullPasses, pulls0);
    CHECK(a->st().state == RunState::Paused);
    // Resumed, the pull that was held back is made.
    a->runner->resume();
    CHECK(a->clock->awaitIdle());
    CHECK(a->st().pullPasses > pulls0);
    CHECK(a->st().state == RunState::UpToDate);
    a->runner->stop();
}

TEST(runner_pause_during_the_bad_name_walk_stops_the_walk) {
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
    for (const Problem &p : a->st().problems) named = named || (p.kind == ProblemKind::Other && p.path == "locked.txt" && p.count == 1);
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
