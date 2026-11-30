// Choosing the number of download connections by what a pull measures. The line is pretend: every reply moves the
// test clock by its size over what the line delivers at the count in use, so the bytes per second the tuner sees
// are exact at any count, in any order the threads finish, and no test waits for time to pass.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include "check.h"
#include "connectiontuner.h"
#include "device.h"
#include "filestore.h"
#include "memstore.h"

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g());
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    fs::create_directories(p.parent_path());
    std::ofstream o(p, std::ios::binary);
    if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
}

Bytes readFile(const fs::path &p) {
    std::ifstream i(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(i)), std::istreambuf_iterator<char>());
}

// Bytes of the reply the calling thread has just been given, not yet on the pretend clock.
thread_local uint64_t gPending = 0;

// A line that delivers `perConnection` bytes per second to each connection in use (the total grows with the
// count), or `total` bytes per second shared by all of them.
struct Line {
    bool perConnection = true;
    double rate = 100e3;
    std::function<size_t()> connections = [] { return size_t(1); };
    double at(size_t n) const { return perConnection ? rate * double(n) : rate; }
    // Seconds on the pretend clock: asking moves it by the reply this thread has just received.
    double now() {
        std::lock_guard<std::mutex> lock(m_);
        clock_ += double(gPending) / at(std::max<size_t>(1, connections()));
        gPending = 0;
        return clock_;
    }

private:
    std::mutex m_;
    double clock_ = 0;
};

// A store over memory whose replies are paid for on the line's clock. With `meet`, a request waits until as many
// requests as the count in use (or as many as can still come) are inside, so the connections are really full.
class LineStore : public ObjectStore {
public:
    LineStore(ObjectStore &inner, size_t packs) : inner_(inner), packs_(packs) {}
    std::atomic<int> active{0}, maxActive{0}, timeouts{0};
    std::function<size_t()> limit = [] { return size_t(1); };
    bool meet = false;
    std::function<void(size_t ordinal)> onRequest;  // called with 1, 2, ... as each request begins
    std::vector<std::pair<size_t, int>> insideAtStart;  // (ordinal, requests inside when it began)
    bool network = true, limited = false;
    void poke() { std::lock_guard<std::mutex> lock(m_); cv_.notify_all(); }
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { Enter in(*this, k); auto r = inner_.get(k); gPending = r.value.size(); return r; }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        Enter in(*this, k);
        auto r = inner_.getRange(k, o, l);
        gPending = r.value.size();
        return r;
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }
    bool isNetwork() const override { return network; }
    bool downloadLimited() const override { return limited; }

private:
    struct Enter {
        Enter(LineStore &s, const std::string &key) : s_(s) {
            const bool pack = key.compare(0, 6, "packs/") == 0;
            size_t ordinal = 0;
            std::function<void(size_t)> hook;
            {
                std::unique_lock<std::mutex> lock(s_.m_);
                counted_ = pack;
                if (pack) {
                    ordinal = ++s_.started_;
                    hook = s_.onRequest;
                }
            }
            if (hook) hook(ordinal);
            std::unique_lock<std::mutex> lock(s_.m_);
            const int now = ++s_.active;
            if (now > s_.maxActive) s_.maxActive = now;
            s_.cv_.notify_all();
            if (pack && s_.meet) {
                auto full = [&] {
                    const size_t want = s_.limit();
                    return size_t(s_.active) >= want || s_.started_ + (want - size_t(s_.active)) > s_.packs_;
                };
                if (!s_.cv_.wait_for(lock, std::chrono::seconds(5), full)) ++s_.timeouts;
            }
            if (pack) s_.insideAtStart.push_back({ordinal, s_.active});
        }
        ~Enter() {
            std::lock_guard<std::mutex> lock(s_.m_);
            --s_.active;
            s_.cv_.notify_all();
        }
        LineStore &s_;
        bool counted_ = false;
    };
    ObjectStore &inner_;
    const size_t packs_;
    std::mutex m_;
    std::condition_variable cv_;
    size_t started_ = 0;
};

size_t packsIn(MemStore &mem) {
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, 6, "packs/") == 0;
    return n;
}

struct Rig {
    fs::path src, out;
    MemStore mem;
    PieceIndex index;
    std::vector<std::string> names;
    std::map<std::string, Recipe> recipes;
    size_t packs = 0;
    Rig(const std::string &tag, int count, size_t size) : src(freshDir("conn-src-" + tag)), out(freshDir("conn-out-" + tag)) {
        for (int i = 0; i < count; ++i) {
            names.push_back("f" + std::to_string(i));
            writeFile(src / names.back(), randomBytes(500 + uint64_t(i), size));
        }
        FileStore w(mem, index, 64 * 1024);
        for (const std::string &n : names) {
            auto r = w.storeFile(src / n);
            CHECK(r.ok());
            recipes[n] = r.value;
        }
        CHECK(w.flush().ok());
        packs = packsIn(mem);
    }
    std::vector<FileStore::RestoreJob> jobs() {
        std::vector<FileStore::RestoreJob> j;
        for (const std::string &n : names) j.push_back({&recipes[n], out / n});
        return j;
    }
    bool same() {
        for (const std::string &n : names)
            if (readFile(src / n) != readFile(out / n)) return false;
        return true;
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(src, ec);
        fs::remove_all(out, ec);
    }
};

// What a pull through a tuner did.
struct Pull {
    std::shared_ptr<ConnectionTuner> tuner;
    std::vector<Status> status;
    uint64_t peakHeld = 0;
    bool same = false;
    std::vector<size_t> counts() {
        std::vector<size_t> c;
        for (const auto &p : tuner->timeline()) c.push_back(p.first);
        return c;
    }
};

// A pull of every file in `rig` with `start` connections that may grow to `cap`, over `line`.
struct Run {
    size_t start = 4, cap = 12;
    bool perConnection = true;
    double rate = 100e3;
    bool mayGrow = true;
    std::function<void(LineStore &, ConnectionTuner &, size_t)> onRequest;
    bool meet = false;
    std::atomic<bool> *pause = nullptr;
    std::function<void(size_t, size_t)> replyHeld;
    std::function<void(LineStore &)> after;
};

Pull pullWith(Rig &rig, Run &run) {
    Pull out;
    Line line;
    ConnectionTuner::Config cfg;
    cfg.start = run.start;
    cfg.cap = run.cap;
    cfg.now = [&line] { return line.now(); };
    cfg.mayGrow = [&run] { return run.mayGrow; };
    out.tuner = std::make_shared<ConnectionTuner>(cfg);
    line.perConnection = run.perConnection;
    line.rate = run.rate;
    ConnectionTuner *t = out.tuner.get();
    line.connections = [t] { return t->current(); };
    LineStore store(rig.mem, rig.packs);
    std::atomic<size_t> applied{run.start};  // the count the engine has put into force (a change takes hold after a reply)
    store.limit = [&applied] { return applied.load(); };
    store.meet = run.meet;
    if (run.onRequest) store.onRequest = [&](size_t n) { run.onRequest(store, *t, n); };
    auto fetch = makeThreadPool(int(run.cap)), process = makeThreadPool(2);
    FileStore fsr(store, rig.index, 64 * 1024, nullptr, fetch.get());
    if (run.pause) fsr.setPause(run.pause);
    FileStore::Probe probe;
    probe.replyHeld = run.replyHeld;
    probe.connectionsChanged = [&applied, &store](size_t n) {
        applied = n;
        store.poke();
    };
    fsr.setProbe(probe);
    FileStore::RestoreOptions o;
    o.pool = fetch.get();
    o.process = process.get();
    o.connections = run.start;
    o.busy = 2;
    o.tuner = out.tuner;
    out.status = fsr.restoreStream(rig.jobs(), {}, o, nullptr);
    out.peakHeld = fsr.stats().peakHeld;
    out.same = rig.same();
    if (run.after) run.after(store);
    CHECK_EQ(store.active.load(), 0);
    CHECK_EQ(store.timeouts.load(), 0);
    return out;
}

bool allOk(const std::vector<Status> &s) {
    for (const Status &x : s)
        if (!x.ok()) return false;
    return true;
}

}  // namespace

// ---- the rule alone, on a pretend clock

namespace {
// Feeds the tuner replies of `bytes` on a line that delivers total(n) bytes per second at the count n in use.
struct Feed {
    double clock = 0;
    std::shared_ptr<ConnectionTuner> t;
    size_t left;
    Feed(size_t start, size_t cap, size_t packs, std::function<bool()> mayGrow = nullptr) : left(packs) {
        ConnectionTuner::Config c;
        c.start = start;
        c.cap = cap;
        c.now = [this] { return clock; };
        c.mayGrow = std::move(mayGrow);
        t = std::make_shared<ConnectionTuner>(c);
        t->begin();
    }
    void reply(double totalRate, uint64_t bytes = 16u << 20) {
        clock += double(bytes) / totalRate;
        if (left > 0) --left;
        t->completed(bytes, left);
    }
};
}  // namespace

TEST(the_tuner_adds_two_connections_while_each_step_raises_the_total_and_stops_at_the_cap) {
    Feed f(4, 12, 400);
    std::vector<size_t> seen{4};
    while (f.left > 0 && !f.t->settled()) {
        f.reply(3e6 * double(f.t->current()));  // 3 MB/s for each connection
        if (f.t->current() != seen.back()) seen.push_back(f.t->current());
    }
    CHECK(f.t->settled());
    CHECK_EQ(f.t->current(), size_t(12));
    CHECK(seen == (std::vector<size_t>{4, 6, 8, 10, 12}));
}

TEST(the_tuner_steps_back_to_the_last_count_that_helped_and_does_not_probe_again) {
    Feed f(4, 12, 400);
    std::vector<size_t> seen{4};
    while (f.left > 0 && !f.t->settled()) {
        const size_t n = f.t->current();
        f.reply(3e6 * double(std::min<size_t>(n, 8)));  // the line is full at 8
        if (f.t->current() != seen.back()) seen.push_back(f.t->current());
    }
    CHECK(f.t->settled());
    CHECK(seen == (std::vector<size_t>{4, 6, 8, 10, 8}));
    CHECK_EQ(f.t->current(), size_t(8));
    CHECK_EQ(f.t->peak(), size_t(10));
    for (int i = 0; i < 50; ++i) f.reply(24e6);
    CHECK_EQ(f.t->current(), size_t(8));
}

TEST(a_step_that_gains_less_than_the_margin_does_not_count) {
    // 4 -> 6 raises the total by 10%: below kMinStepGain, so the count goes back to 4
    Feed f(4, 12, 400);
    while (f.left > 0 && !f.t->settled()) f.reply(f.t->current() == 4 ? 10e6 : 11e6);
    CHECK_EQ(f.t->current(), size_t(4));
    CHECK_EQ(f.t->peak(), size_t(6));
    // 4 -> 6 raises it by 20%: it counts
    Feed g(4, 6, 400);
    while (g.left > 0 && !g.t->settled()) g.reply(g.t->current() == 4 ? 10e6 : 12e6);
    CHECK_EQ(g.t->current(), size_t(6));
}

TEST(a_window_needs_both_enough_replies_and_enough_seconds) {
    // very fast replies: the replies of the window arrive in far less than kMinWindowSeconds, so no decision yet
    Feed f(4, 12, 400);
    for (int i = 0; i < 40; ++i) f.reply(1e12, 1000);
    CHECK(!f.t->settled());
    CHECK_EQ(f.t->current(), size_t(4));
    f.clock += kMinWindowSeconds;  // time passes: the next reply may close the window
    f.reply(1e6);
    CHECK_EQ(f.t->current(), size_t(6));
}

TEST(the_tuner_does_not_step_up_for_a_small_pull_a_limit_or_a_cap_at_the_start) {
    Feed small(4, 12, 20);  // not enough packs left to fill 6 connections for a window
    while (small.left > 0) small.reply(3e6 * double(small.t->current()));
    CHECK_EQ(small.t->peak(), size_t(4));
    CHECK(small.t->settled());
    bool limited = false;
    Feed lim(4, 12, 400, [&] { return !limited; });
    limited = true;
    while (lim.left > 0) lim.reply(3e6 * double(lim.t->current()));
    CHECK_EQ(lim.t->peak(), size_t(4));
    Feed capped(4, 4, 400);
    while (capped.left > 0) capped.reply(3e6 * double(capped.t->current()));
    CHECK_EQ(capped.t->peak(), size_t(4));
}

TEST(the_tuner_reports_how_long_each_count_was_in_use) {
    Feed f(4, 12, 400);
    while (f.left > 0 && !f.t->settled()) f.reply(f.t->current() == 4 ? 10e6 : 10.2e6);
    const auto line = f.t->timeline();
    CHECK_EQ(line.size(), size_t(3));  // 4, then 6, then 4 again
    CHECK(line[0].first == 4 && line[1].first == 6 && line[2].first == 4);
    double sum = 0;
    for (const auto &p : line) sum += p.second;
    CHECK(sum > 0);
    CHECK(sum <= f.clock + 1e-9);
}

TEST(the_memory_budget_allows_at_most_connections_plus_two_packs) {
    const size_t mb = 1u << 20;
    CHECK_EQ(connectionsInBudget(16 * mb, kDefaultFetchMemoryBudget), kMaxAutoConnections);
    CHECK_EQ(kDefaultFetchMemoryBudget, size_t(14) * 16 * mb);
    CHECK_EQ(connectionsInBudget(16 * mb, 10 * 16 * mb), size_t(8));
    CHECK_EQ(connectionsInBudget(64 * mb, kDefaultFetchMemoryBudget), size_t(1));  // 3 packs of 64 MB fit: room for 1
    CHECK_EQ(connectionsInBudget(16 * mb, 0), size_t(1));
    CHECK_EQ(connectionsInBudget(1 * mb, 1000 * mb), kMaxAutoConnections);
}

// ---- inside a pull

TEST(a_pull_whose_line_gives_each_connection_its_own_rate_grows_to_the_cap_and_stays) {
    Rig rig("a", 400, 50000);
    CHECK(rig.packs >= 200);
    Run run;
    Pull p = pullWith(rig, run);
    CHECK(allOk(p.status));
    CHECK(p.same);
    CHECK(p.counts() == (std::vector<size_t>{4, 6, 8, 10, 12}));
    CHECK_EQ(p.tuner->current(), size_t(12));
    CHECK(p.tuner->settled());
    CHECK(p.peakHeld <= 14);
}

TEST(a_pull_whose_line_is_shared_probes_once_sees_no_gain_and_goes_back) {
    Rig rig("b", 400, 50000);
    Run run;
    run.perConnection = false;
    run.rate = 400e3;
    Pull p = pullWith(rig, run);
    CHECK(allOk(p.status));
    CHECK(p.same);
    CHECK(p.counts() == (std::vector<size_t>{4, 6, 4}));
    CHECK_EQ(p.tuner->peak(), size_t(6));
    CHECK_EQ(p.tuner->current(), size_t(4));
    CHECK(p.tuner->settled());
}

TEST(a_small_pull_never_grows) {
    Rig rig("c", 50, 50000);  // few packs
    CHECK(rig.packs < 36);
    CHECK(rig.packs > 20);
    Run run;
    Pull p = pullWith(rig, run);
    CHECK(allOk(p.status));
    CHECK(p.same);
    CHECK_EQ(p.tuner->peak(), size_t(4));
}

TEST(a_pull_with_a_speed_limit_set_never_grows) {
    Rig rig("d", 400, 50000);
    Run run;
    run.mayGrow = false;
    Pull p = pullWith(rig, run);
    CHECK(allOk(p.status));
    CHECK_EQ(p.tuner->peak(), size_t(4));
    CHECK(p.same);
}

TEST(a_memory_budget_below_the_cap_limits_growth) {
    Rig rig("e", 400, 50000);
    Run run;
    run.cap = connectionsInBudget(64 * 1024, (8 + 2) * 64 * 1024);  // room for 8
    CHECK_EQ(run.cap, size_t(8));
    Pull p = pullWith(rig, run);
    CHECK(allOk(p.status));
    CHECK(p.same);
    CHECK_EQ(p.tuner->peak(), size_t(8));
    CHECK(p.peakHeld <= 10);
}

TEST(replies_held_stay_within_the_count_in_use_through_a_grow_and_a_shrink) {
    Rig rig("f", 400, 50000);
    Run run;
    run.meet = true;
    std::mutex m;
    std::map<size_t, size_t> places;  // the places there were when a reply took one
    size_t over = 0;
    run.replyHeld = [&](size_t taken, size_t has) {
        std::lock_guard<std::mutex> lock(m);
        ++places[has];
        if (taken > has) ++over;
    };
    // 4 -> 10 at the 15th request, -> 3 at the 80th, -> 8 at the 140th
    run.onRequest = [](LineStore &s, ConnectionTuner &t, size_t n) {
        if (n == 15) t.force(10);
        if (n == 80) t.force(3);
        if (n == 140) t.force(8);
        if (n == 15 || n == 80 || n == 140) s.poke();
    };
    std::vector<std::pair<size_t, int>> inside;
    run.after = [&](LineStore &s) { inside = s.insideAtStart; };
    Pull p = pullWith(rig, run);
    CHECK(allOk(p.status));
    CHECK(p.same);
    CHECK_EQ(over, size_t(0));
    CHECK(places.count(12) == 1);  // 10 + 2: the grow
    CHECK(places.count(5) == 1);   // 3 + 2: the shrink
    CHECK(p.peakHeld <= 12);
    int mostAfterShrink = 0;
    for (const auto &e : inside)
        if (e.first >= 95 && e.first < 140) mostAfterShrink = std::max(mostAfterShrink, e.second);
    CHECK(mostAfterShrink <= 3);  // once the old requests had ended, no more than the new count ran together
    CHECK_EQ(p.tuner->current(), size_t(8));
}

TEST(a_pause_during_a_probe_leaves_nothing_running) {
    Rig rig("g", 400, 50000);
    Run run;
    std::atomic<bool> pause{false};
    run.pause = &pause;
    bool stopped = false;
    std::atomic<int> wasProbing{0};
    run.onRequest = [&](LineStore &, ConnectionTuner &t, size_t) {
        if (t.probing() && !pause.exchange(true)) { stopped = true; ++wasProbing; }
    };
    Pull p = pullWith(rig, run);  // (CHECKs inside: no request left in the store)
    CHECK(stopped);
    CHECK_EQ(wasProbing.load(), 1);
    size_t finished = 0, paused = 0;
    for (size_t i = 0; i < p.status.size(); ++i) {
        if (p.status[i].ok()) {
            ++finished;
            CHECK(readFile(rig.src / rig.names[i]) == readFile(rig.out / rig.names[i]));
        } else {
            CHECK_EQ(int(p.status[i].code), int(Status::Paused));
            ++paused;
            CHECK(!fs::exists(rig.out / rig.names[i]));
        }
    }
    CHECK(paused > 0);
    CHECK_EQ(finished + paused, p.status.size());
}

// ---- through the device

namespace {
struct DevicePull {
    PullSummary sum;
    bool same = false;
    int maxActive = 0;
    bool ok = false;
};

// A pull of a drive made of many small packs from a store whose replies are paid for on the pretend line. The
// count in use is what the device last said it changed to.
DevicePull devicePull(const std::string &tag, bool network, bool limited, const std::function<void(Device::Options &)> &adjust) {
    DevicePull out;
    const fs::path root = freshDir("conn-dev-" + tag);
    MemStore mem;
    for (int i = 0; i < 400; ++i) writeFile(root / "a" / ("d" + std::to_string(i % 5)) / ("f" + std::to_string(i)), randomBytes(7000 + uint64_t(i), 40000));
    Device::Options o;
    o.packTarget = 64 * 1024;
    o.transfers = 4;
    o.saveEvery = 1000;
    o.reserveBytes = 1 << 20;
    {
        Device a(mem, root / "a", root / "sa", o);
        CHECK(a.publish().ok());
    }
    adjust(o);
    LineStore store(mem, packsIn(mem));
    store.network = network;
    store.limited = limited;
    std::atomic<size_t> count{o.fetchConnections > 0 ? size_t(o.fetchConnections) : 4};
    Line line;
    line.connections = [&count] { return count.load(); };
    fs::create_directories(root / "b");
    Device b(store, root / "b", root / "sb", o);
    b.hooks.steadyNow = [&line] { return line.now(); };
    b.hooks.connectionsChanged = [&count](size_t n) { count = n; };
    auto r = b.pull();
    out.ok = r.ok();
    if (r.ok()) out.sum = r.value;
    out.maxActive = store.maxActive.load();
    out.same = true;
    for (auto it = fs::recursive_directory_iterator(root / "a"); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file() && readFile(it->path()) != readFile(root / "b" / fs::relative(it->path(), root / "a"))) out.same = false;
    return out;
}

size_t peakOf(const PullSummary &s) {
    size_t m = 0;
    for (const auto &p : s.connectionSeconds) m = std::max(m, p.first);
    return m;
}
}  // namespace

TEST(an_automatic_pull_from_a_network_store_grows_within_the_memory_budget) {
    DevicePull p = devicePull("auto", true, false, [](Device::Options &o) { o.fetchMemoryBudget = (8 + 2) * o.packTarget; });
    CHECK(p.ok);
    CHECK(p.same);
    CHECK_EQ(peakOf(p.sum), size_t(8));
    CHECK(p.sum.peakHeld <= 10);
    CHECK(p.sum.peakFetching <= 8);
}

TEST(the_default_budget_allows_twelve_connections_of_sixteen_megabyte_packs) {
    DevicePull p = devicePull("auto12", true, false, [](Device::Options &) {});
    // the packs here are 64 KB, so 224 MB holds far more than the cap: the cap of 12 is what stops it
    CHECK(p.ok);
    CHECK(p.same);
    CHECK_EQ(peakOf(p.sum), kMaxAutoConnections);
    CHECK(p.sum.peakHeld <= kMaxAutoConnections + 2);
}

TEST(an_explicit_connection_count_is_never_changed) {
    DevicePull p = devicePull("fixed", true, false, [](Device::Options &o) { o.fetchConnections = 3; });
    CHECK(p.ok);
    CHECK(p.same);
    CHECK(p.sum.connectionSeconds.empty());
    CHECK(p.sum.peakFetching <= 3);
}

TEST(a_store_that_is_not_a_network_never_grows) {
    DevicePull p = devicePull("local", false, false, [](Device::Options &) {});
    CHECK(p.ok);
    CHECK(p.same);
    CHECK(p.sum.connectionSeconds.empty());
    CHECK(p.sum.peakFetching <= 4);
}

TEST(a_download_speed_limit_set_by_the_user_stops_growth) {
    DevicePull p = devicePull("limited", true, true, [](Device::Options &) {});
    CHECK(p.ok);
    CHECK(p.same);
    CHECK(peakOf(p.sum) <= 4);
    CHECK(p.sum.peakFetching <= 4);
}
