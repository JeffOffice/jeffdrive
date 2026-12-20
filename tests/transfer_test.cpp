// Packs carried by several workers at once, speed limits, and pause and resume.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include "check.h"
#include "device.h"
#include "memstore.h"
#include "platform.h"
#include "filestore.h"
#include "folderstore.h"
#include "ratelimit.h"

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
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    static const fs::file_time_type base = fs::file_time_type::clock::now() - std::chrono::hours(24);
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    fs::last_write_time(p, base + std::chrono::seconds(++counter));
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A bucket that takes its time and notes how many requests are in it at once, and
// which packs were put (and which put was last before any journal object).
class SlowStore : public ObjectStore {
public:
    explicit SlowStore(ObjectStore &inner, int millis = 4) : inner_(inner), millis_(millis) {}
    std::atomic<int> active{0}, maxActive{0}, packPutsDone{0}, packPutsStarted{0}, failPutAt{0}, putsSeen{0};
    std::atomic<int> journalPutsWithPackInFlight{0};
    // With `meet` set, a request that finds itself alone waits (3 s at most) until a second one is inside, as long
    // as no two have been seen together since maxActive was last cleared: "at least two at once" is then forced
    // by the order of events, not by how the threads happen to be scheduled.
    bool meet = false;
    std::mutex m;
    std::vector<std::string> packKeysPut;  // in order of success

    Status put(const std::string &k, const Bytes &d) override {
        const bool pack = k.compare(0, 6, "packs/") == 0;
        if (!pack && k.compare(0, 8, "journal/") == 0 && packPutsDone != packPutsStarted) ++journalPutsWithPackInFlight;
        if (pack) ++packPutsStarted;
        const int n = ++putsSeen;
        Enter in(*this);
        if (failPutAt != 0 && n == failPutAt) return Status::error(Status::IoError, "injected failure");
        Status s = inner_.put(k, d);
        if (pack) {
            ++packPutsDone;
            if (s.ok()) { std::lock_guard<std::mutex> lock(m); packKeysPut.push_back(k); }
        }
        return s;
    }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        Enter in(*this);
        return inner_.putIfAbsent(k, d);
    }
    Result<Bytes> get(const std::string &k) override { Enter in(*this); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { Enter in(*this); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { Enter in(*this); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    struct Enter {
        explicit Enter(SlowStore &s) : s_(s) {
            const int now = ++s_.active;
            int seen = s_.maxActive;
            while (seen < now && !s_.maxActive.compare_exchange_weak(seen, now)) {}
            if (s_.meet)
                for (int i = 0; i < 3000 && s_.maxActive.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(s_.millis_));
        }
        ~Enter() { --s_.active; }
        SlowStore &s_;
    };
    ObjectStore &inner_;
    int millis_;
};

// A bucket whose pack puts wait on a latch, by the order they came in (1, 2, ...): a put is let go when the test
// releases its number (or all), and may be made to fail. Counts by events only; the 30 s wait is only a way out
// for a test that is already failing.
class HoldStore : public ObjectStore {
public:
    explicit HoldStore(ObjectStore &inner) : inner_(inner) {}
    int entered = 0, inside = 0, maxInside = 0, returned = 0;
    bool all = false;
    std::set<int> released, failIds, holdIds;  // holdIds: let go only by release(id), not by releaseAll()
    bool waitEntered(int n) {
        std::unique_lock<std::mutex> lock(m_);
        return cv_.wait_for(lock, std::chrono::seconds(30), [&] { return entered >= n; });
    }
    bool waitReturned(int n) {
        std::unique_lock<std::mutex> lock(m_);
        return cv_.wait_for(lock, std::chrono::seconds(30), [&] { return returned >= n; });
    }
    void release(int id) { std::lock_guard<std::mutex> lock(m_); released.insert(id); cv_.notify_all(); }
    void releaseAll() { std::lock_guard<std::mutex> lock(m_); all = true; cv_.notify_all(); }
    int enteredNow() { std::lock_guard<std::mutex> lock(m_); return entered; }
    Status put(const std::string &k, const Bytes &d) override {
        if (k.compare(0, 6, "packs/") != 0) return inner_.put(k, d);
        std::unique_lock<std::mutex> lock(m_);
        const int id = ++entered;
        maxInside = std::max(maxInside, ++inside);
        cv_.notify_all();
        cv_.wait_for(lock, std::chrono::seconds(30), [&] { return (all && holdIds.count(id) == 0) || released.count(id) > 0; });
        --inside;
        const bool fail = failIds.count(id) > 0;
        lock.unlock();
        Status st = fail ? Status::error(Status::IoError, "injected failure") : inner_.put(k, d);
        lock.lock();
        ++returned;
        cv_.notify_all();
        return st;
    }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    ObjectStore &inner_;
    std::mutex m_;
    std::condition_variable cv_;
};

// A pool of threads that counts the jobs that are over (a job is over when its last line has run). A pack's job ends by
// noting a failed put and freeing its connection in one step, so a failed pack's job being over is the failure being noted.
class CountingPool : public TransferPool {
public:
    explicit CountingPool(int workers) : inner_(makeThreadPool(workers)) {}
    size_t workers() const override { return inner_->workers(); }
    Ticket submit(std::function<void()> job) override {
        return inner_->submit([this, job = std::move(job)] {
            job();
            std::lock_guard<std::mutex> lock(m_);
            ++finished_;
            cv_.notify_all();
        });
    }
    void wait(Ticket t) override { inner_->wait(t); }
    void discard(Ticket t) override { inner_->discard(t); }
    bool waitFinished(int n) {
        std::unique_lock<std::mutex> lock(m_);
        return cv_.wait_for(lock, std::chrono::seconds(30), [&] { return finished_ >= n; });
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    int finished_ = 0;
    std::shared_ptr<TransferPool> inner_;  // last: its threads end before the members above are gone
};

// `count` files of `size` bytes each, small packs: many packs.
void makeFiles(const fs::path &root, int count, size_t size, uint64_t seed = 1) {
    for (int i = 0; i < count; ++i) writeFile(root / ("d" + std::to_string(i % 5)) / ("f" + std::to_string(i)), randomBytes(seed * 1000 + uint64_t(i), size));
}

Device::Options smallPacks(int transfers) {
    Device::Options o;
    o.packTarget = 64 * 1024;
    o.transfers = transfers;
    o.fetchConnections = transfers;  // one fetch for each worker, as the tests below count
    o.saveEvery = 4;
    o.reserveBytes = 1 << 20;
    return o;
}

bool sameTree(const fs::path &a, const fs::path &b) {
    std::map<std::string, Bytes> x, y;
    for (auto it = fs::recursive_directory_iterator(a); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) x[fs::relative(it->path(), a).generic_string()] = readFile(it->path());
    for (auto it = fs::recursive_directory_iterator(b); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) y[fs::relative(it->path(), b).generic_string()] = readFile(it->path());
    return x == y && !x.empty();
}

size_t journalObjects(MemStore &mem) {
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, 8, "journal/") == 0;
    return n;
}

}  // namespace

// ---- the limiter, against a pretend clock

TEST(limiter_holds_the_rate_over_time_with_a_pretend_clock) {
    int64_t now = 0;
    int64_t slept = 0;
    RateLimiter lim([&] { return now; }, [&](int64_t ns) { slept += ns; now += ns; });
    lim.setRate(100000);  // 100 KB/s
    for (int i = 0; i < 1000; ++i) lim.take(1000);  // 1 MB in 1 KB pieces
    // 1 MB at 100 KB/s is 10 s, less what the first tenth of a second's bucket let through at once.
    CHECK(now >= 9800000000LL && now <= 10000000000LL);
    CHECK_EQ(slept, now);
}

TEST(limiter_is_shared_and_follows_a_new_rate) {
    int64_t now = 0;
    RateLimiter lim([&] { return now; }, [&](int64_t ns) { now += ns; });
    lim.setRate(1000000);
    for (int i = 0; i < 400; ++i) lim.take(5000);  // 2 MB
    CHECK(now >= 1900000000LL && now <= 2000000000LL);
    const int64_t t1 = now;
    lim.setRate(250000);  // slower now
    for (int i = 0; i < 100; ++i) lim.take(5000);  // 500 KB
    const double secs = double(now - t1) / 1e9;
    CHECK(secs >= 1.9 && secs <= 2.0);
    lim.setRate(0);  // no limit: no waiting
    const int64_t t2 = now;
    for (int i = 0; i < 100; ++i) lim.take(1 << 20);
    CHECK_EQ(now, t2);
}

TEST(limiter_does_not_save_up_a_long_idle_time) {
    int64_t now = 0;
    RateLimiter lim([&] { return now; }, [&](int64_t ns) { now += ns; });
    lim.setRate(100000);
    lim.take(1);
    now += 60000000000LL;  // a minute of nothing
    const int64_t t0 = now;
    for (int i = 0; i < 100; ++i) lim.take(1000);  
    CHECK(now - t0 >= 830000000LL);  // a second, less the bucket (16 KB at least)
}

// ---- parallel publish and pull

TEST(publish_sends_packs_in_parallel_and_pull_reads_them_in_parallel) {
    const fs::path root = freshDir("par_pub");
    MemStore mem;
    SlowStore store(mem);
    store.meet = true;
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    auto r = a.publish();
    CHECK(r.ok());
    CHECK(!r.value.paused);
    CHECK(store.maxActive >= 2);
    CHECK(store.maxActive <= 4);
    CHECK(r.value.peakPacksHeld <= 9);  // twice the workers plus the one being cut
    CHECK(r.value.peakPacksHeld >= 2);
    fs::create_directories(root / "b");
    store.maxActive = 0;
    Device b(store, root / "b", root / "sb", smallPacks(4));
    auto p = b.pull();
    CHECK(p.ok());
    CHECK(store.maxActive >= 2);
    CHECK(store.maxActive <= 4);
    CHECK(sameTree(root / "a", root / "b"));
}

TEST(one_worker_never_has_two_requests_at_once) {
    const fs::path root = freshDir("par_one");
    MemStore mem;
    SlowStore store(mem, 2);
    makeFiles(root / "a", 30, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(1));
    CHECK(a.publish().ok());
    CHECK_EQ(store.maxActive.load(), 1);
    fs::create_directories(root / "b");
    Device b(store, root / "b", root / "sb", smallPacks(1));
    CHECK(b.pull().ok());
    CHECK_EQ(store.maxActive.load(), 1);
    CHECK(sameTree(root / "a", root / "b"));
}

TEST(memory_in_flight_is_the_workers_plus_one_pack_however_many_packs) {
    const fs::path root = freshDir("par_mem");
    MemStore mem;
    SlowStore store(mem, 8);  // slow puts, fast cutting: the cutter must wait for the workers
    makeFiles(root / "a", 150, 40000);
    for (int w : {1, 2, 4}) {
        std::error_code ec;
        fs::remove_all(root / ("s" + std::to_string(w)), ec);
        Device a(store, root / "a", root / ("s" + std::to_string(w)), smallPacks(w));
        mem.objects.clear();
        auto r = a.publish();
        CHECK(r.ok());
        CHECK(r.value.peakPacksHeld <= uint64_t(2 * w) + 1);
        CHECK(r.value.peakPacksHeld >= uint64_t(w));  // and it really did fill every worker
    }
}

TEST(the_default_worker_count_is_half_the_cores_from_one_to_four) {
    const unsigned cores[] = {0, 1, 2, 3, 4, 5, 6, 8, 12, 64};
    const int want[] = {1, 1, 1, 1, 2, 2, 3, 4, 4, 4};
    for (size_t i = 0; i < 10; ++i) CHECK_EQ(defaultTransfers(cores[i]), want[i]);
}

TEST(the_default_fetch_connections_equal_the_worker_count) {
    for (size_t w = 1; w <= 16; ++w) CHECK_EQ(defaultFetchConnections(w), w);
}

TEST(while_the_caller_cuts_it_is_one_of_the_busy_threads_that_half_the_cores_allow) {
    // half the cores is the budget; the cutting thread takes one of it, the packs on their way the rest
    CHECK_EQ(cuttingWindow(4, 8), size_t(3));
    CHECK_EQ(cuttingWindow(2, 4), size_t(1));
    CHECK_EQ(cuttingWindow(1, 2), size_t(0));  // a budget of one: no workers, the caller sends each pack itself
    CHECK_EQ(cuttingWindow(1, 0), size_t(0));
    CHECK_EQ(cuttingWindow(4, 64), size_t(4));
    CHECK_EQ(cuttingWindow(3, 6), size_t(2));
}

TEST(a_device_on_a_few_cores_keeps_cutting_and_sending_inside_half_of_them) {
    const fs::path root = freshDir("par_cores");
    MemStore mem;
    SlowStore store(mem, 6);
    makeFiles(root / "a", 60, 30000);
    struct Row { unsigned cores; int transfers; int most; };
    for (Row r : {Row{2, 0, 1}, Row{4, 0, 1}, Row{8, 0, 3}, Row{2, 4, 4}}) {
        std::error_code ec;
        fs::remove_all(root / "s", ec);
        mem.objects.clear();
        store.maxActive = 0;
        store.meet = r.most > 1;
        Device::Options o = smallPacks(r.transfers);
        o.cores = r.cores;
        Device a(store, root / "a", root / "s", o);
        auto p = a.publish();
        CHECK(p.ok());
        CHECK(store.maxActive.load() <= r.most);  // the last row asks for four on two cores, and gets them
        CHECK(store.maxActive.load() >= 1);
        if (r.most > 1) CHECK(store.maxActive.load() >= 2);
    }
}

TEST(a_failed_upload_fails_the_publish_and_the_next_one_reuses_the_finished_packs) {
    const fs::path root = freshDir("par_fail");
    MemStore mem;
    SlowStore store(mem);
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    CHECK(a.publish().ok());  // learn how many packs and what the drive holds
    const size_t allPacks = store.packKeysPut.size();
    CHECK(allPacks >= 10);
    // Start again from nothing, and let the 6th put of the run fail.
    mem.objects.clear();
    fs::remove_all(root / "sa");
    store.packKeysPut.clear();
    Device b(store, root / "a", root / "sa", smallPacks(4));
    store.putsSeen = 0;
    store.failPutAt = 6;
    auto bad = b.publish();
    CHECK(!bad.ok());
    CHECK_EQ(bad.value.batchesWritten, uint64_t(0));
    CHECK_EQ(journalObjects(mem), size_t(0));  // no batch names packs that are not all there
    const std::set<std::string> done(store.packKeysPut.begin(), store.packKeysPut.end());
    CHECK(!done.empty());
    CHECK(done.size() < allPacks);
    store.failPutAt = 0;
    store.packKeysPut.clear();
    auto good = b.publish();
    CHECK(good.ok());
    for (const std::string &k : store.packKeysPut) CHECK(done.count(k) == 0);  // none sent again
    CHECK_EQ(store.packKeysPut.size() + done.size(), allPacks);
    fs::create_directories(root / "c");
    Device c(store, root / "c", root / "sc", smallPacks(4));
    CHECK(c.pull().ok());
    CHECK(sameTree(root / "a", root / "c"));
}

TEST(no_batch_is_written_while_a_pack_is_still_on_its_way) {
    const fs::path root = freshDir("par_order");
    MemStore mem;
    SlowStore store(mem, 6);
    makeFiles(root / "a", 50, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    CHECK(a.publish().ok());
    CHECK(store.packPutsStarted > 5);
    CHECK_EQ(store.packPutsDone.load(), store.packPutsStarted.load());
    CHECK_EQ(store.journalPutsWithPackInFlight.load(), 0);
}

// A connection that frees up takes the next finished pack at once, whichever of the four it was: the next packs are
// cut and sealed while the puts are in flight, so no slot sits empty waiting for the oldest put to be taken in.
TEST(a_freed_connection_takes_the_next_pack_at_once_even_when_it_was_not_the_oldest_put) {
    const fs::path root = freshDir("par_overlap");
    MemStore mem;
    HoldStore store(mem);
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    Result<PublishSummary> r;
    std::thread t([&] { r = a.publish(); });
    CHECK(store.waitEntered(4));  // four puts inside, none let go
    store.release(2);             // the second oldest finishes first
    CHECK(store.waitEntered(5));  // a fifth goes in with the other three still held
    store.releaseAll();
    t.join();
    CHECK(r.ok());
    CHECK_EQ(store.maxInside, 4);
    fs::create_directories(root / "b");
    Device b(mem, root / "b", root / "sb", smallPacks(4));
    CHECK(b.pull().ok());
    CHECK(sameTree(root / "a", root / "b"));
}

// With a pool that runs nothing until the caller waits (so the order is fixed), count the packs cut before the
// first put runs, and then how many are cut and not yet put at each put. A file of 70,000 bytes is one pack here.
// The bound: the workers' packs on their way, at most the workers' worth finished and waiting for a connection,
// and the one being cut: 2 x workers + 1.
TEST(packs_cut_ahead_of_the_puts_never_pass_twice_the_workers_plus_one) {
    for (int w : {1, 2, 4}) {
        const fs::path root = freshDir("par_ahead");
        MemStore mem;
        std::atomic<int> cut{0}, started{0}, firstSeen{0}, mostAhead{0};
        struct Probe : ObjectStore {
            ObjectStore &in; std::atomic<int> &cut, &started, &firstSeen, &mostAhead;
            Probe(ObjectStore &i, std::atomic<int> &c, std::atomic<int> &s, std::atomic<int> &f, std::atomic<int> &m) : in(i), cut(c), started(s), firstSeen(f), mostAhead(m) {}
            Status put(const std::string &k, const Bytes &d) override {
                if (k.compare(0, 6, "packs/") == 0) {
                    const int n = started++;  // puts begun before this one
                    if (n == 0) firstSeen = cut.load();
                    mostAhead = std::max(mostAhead.load(), cut.load() - n);
                }
                return in.put(k, d);
            }
            Status putIfAbsent(const std::string &k, const Bytes &d) override { return in.putIfAbsent(k, d); }
            Result<Bytes> get(const std::string &k) override { return in.get(k); }
            Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return in.getRange(k, o, l); }
            Result<Tail> getTail(const std::string &k, uint64_t l) override { return in.getTail(k, l); }
            Result<bool> exists(const std::string &k) override { return in.exists(k); }
            Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return in.list(p, a, n); }
            Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return in.listFolders(p, n); }
            Status remove(const std::string &k) override { return in.remove(k); }
        } store(mem, cut, started, firstSeen, mostAhead);
        makeFiles(root / "a", 40, 70000);
        Device::Options o = smallPacks(w);
        o.pool = makeDeferredPool(w);
        Device a(store, root / "a", root / "sa", o);
        a.hooks.afterStore = [&](const std::string &) { ++cut; };
        auto r = a.publish();
        CHECK(r.ok());
        CHECK_EQ(started.load(), 40);  // one pack for each file
        CHECK_EQ(firstSeen.load(), 2 * w);  // the first put waits until the 2w+1st pack is full (2w files done, the next in hand)
        CHECK(mostAhead.load() <= 2 * w);   // files done and not yet put, the one in hand makes 2w+1
        CHECK(r.value.peakPacksHeld <= uint64_t(2 * w + 1));
    }
}

// With the only connection held inside the first put, the pack queued behind it is sealed and named by the caller
// (which waits for a free slot) before the connection frees, so its put can start at once. The names are told by the
// writer's probe, counted by events; the held put is let go only after the second name is seen.
TEST(the_pack_queued_behind_a_held_put_is_sealed_and_named_before_the_connection_frees) {
    MemStore mem;
    HoldStore store(mem);
    PieceIndex idx;
    auto pool = makeThreadPool(1);
    PackWriter writer(store, idx, 64 * 1024, nullptr, pool.get());
    std::mutex m;
    std::condition_variable cv;
    std::set<std::string> named;
    writer.sealedProbe = [&](const std::string &k) {
        std::lock_guard<std::mutex> lock(m);
        named.insert(k);
        cv.notify_all();
    };
    Status flushed;
    std::thread t([&] {
        for (int i = 0; i < 6; ++i) {
            const Bytes b = randomBytes(900 + uint64_t(i), 70000);
            if (!writer.add(b.data(), b.size()).ok()) break;
        }
        flushed = writer.flush();
    });
    CHECK(store.waitEntered(1));  // the connection is inside the first put, held
    bool two;
    {
        std::unique_lock<std::mutex> lock(m);
        two = cv.wait_for(lock, std::chrono::seconds(10), [&] { return named.size() >= 2; });
    }
    CHECK(two);  // a second pack is sealed and named while the only connection is still held
    CHECK_EQ(store.enteredNow(), 1);
    store.releaseAll();
    t.join();
    CHECK(flushed.ok());
    CHECK_EQ(writer.packsPut(), size_t(6));
    CHECK_EQ(named.size(), size_t(6));
}

// The same pieces make the same packs with no pool, the deferred pool, and threads: the names (hashes of the sealed
// packs) are the same set, so a drive made before this change is not touched by it.
TEST(pack_names_do_not_depend_on_how_the_packs_are_sealed) {
    std::set<std::string> first;
    for (int mode = 0; mode < 3; ++mode) {
        MemStore mem;
        PieceIndex idx;
        std::shared_ptr<TransferPool> pool = mode == 1 ? makeDeferredPool(2) : mode == 2 ? makeThreadPool(2) : nullptr;
        PackWriter writer(mem, idx, 64 * 1024, nullptr, pool.get());
        for (int i = 0; i < 12; ++i) {
            const Bytes b = randomBytes(950 + uint64_t(i), 70000);
            CHECK(writer.add(b.data(), b.size()).ok());
        }
        CHECK(writer.flush().ok());
        std::set<std::string> names;
        for (const auto &kv : mem.objects) names.insert(kv.first);
        CHECK_EQ(names.size(), size_t(12));
        if (mode == 0) first = names;
        CHECK(names == first);
    }
}

// A put fails while the others are held and more packs wait for a connection: nothing more is put after the
// failure, no journal batch is written, and the next publish sends the rest and succeeds.
TEST(a_put_that_fails_with_packs_waiting_stops_the_rest_and_leaves_no_batch_behind) {
    const fs::path root = freshDir("par_failq");
    MemStore mem;
    HoldStore store(mem);
    store.failIds.insert(1);
    makeFiles(root / "a", 60, 30000);
    Device::Options opts = smallPacks(4);
    auto pool = std::make_shared<CountingPool>(4);
    opts.pool = pool;
    Device a(store, root / "a", root / "sa", opts);
    Result<PublishSummary> r;
    std::thread t([&] { r = a.publish(); });
    CHECK(store.waitEntered(4));
    store.release(1);  // the failure; the packs waiting for a connection find it when the connection frees
    CHECK(store.waitReturned(1));
    // The store counts the put as returned before the engine has it back and notes the failure (it does that, and frees the
    // connection, in one step under its own lock, as the last thing its job does). The other three are still held, so no job
    // but that one can be over: when one is, the failure is noted, and only then are the others let go. A connection that frees
    // before the failure is noted would rightly start a fifth put, which is not what this test is about.
    CHECK(pool->waitFinished(1));
    store.releaseAll();
    t.join();
    CHECK(!r.ok());
    CHECK_EQ(journalObjects(mem), size_t(0));  // no batch names a pack that is not stored
    CHECK_EQ(store.enteredNow(), 4);           // the four that were in flight; the packs waiting were not put
    store.failIds.clear();
    Device b(store, root / "a", root / "sa", smallPacks(4));
    auto good = b.publish();
    CHECK(good.ok());
    CHECK(journalObjects(mem) >= size_t(1));
    fs::create_directories(root / "c");
    Device c(mem, root / "c", root / "sc", smallPacks(4));
    CHECK(c.pull().ok());
    CHECK(sameTree(root / "a", root / "c"));
}

// A slow put delays only itself: pack 1's put is held for good while 39 more are cut and put on the other
// connections, far past the old window (the oldest put had to be taken in before the 2 x workers + 1st pack could
// be handed over). The memory bound holds the whole time, and when the slow put is let go the writer finishes.
TEST(a_held_put_does_not_stop_the_cutter_or_the_other_connections) {
    for (int w : {2, 4}) {
        MemStore mem;
        HoldStore store(mem);
        store.holdIds.insert(1);
        store.releaseAll();
        PieceIndex idx;
        auto pool = makeThreadPool(w);
        PackWriter writer(store, idx, 64 * 1024, nullptr, pool.get());
        std::atomic<int> added{0};
        Status flushed;
        std::thread t([&] {
            for (int i = 0; i < 40; ++i) {
                const Bytes b = randomBytes(700 + uint64_t(i), 70000);
                if (!writer.add(b.data(), b.size()).ok()) break;
                ++added;
            }
            flushed = writer.flush();
        });
        CHECK(store.waitReturned(39));  // all but the held one, which is 2 x workers or more past the old window
        CHECK(store.maxInside <= w);
        CHECK(writer.peakPacksHeld() <= size_t(2 * w + 1));
        store.release(1);
        t.join();
        CHECK(flushed.ok());
        CHECK_EQ(added.load(), 40);
        CHECK_EQ(writer.packsPut(), size_t(40));
        CHECK(writer.peakPacksHeld() <= size_t(2 * w + 1));
    }
}

// Every connection held: the cutter stops at the bound (2 x workers on their way, one in hand) and no further.
TEST(with_every_put_held_the_packs_held_stay_inside_twice_the_workers_plus_one) {
    for (int w : {1, 3, 4}) {
        MemStore mem;
        HoldStore store(mem);
        for (int i = 1; i <= w; ++i) store.holdIds.insert(i);
        store.releaseAll();
        PieceIndex idx;
        auto pool = makeThreadPool(w);
        PackWriter writer(store, idx, 64 * 1024, nullptr, pool.get());
        Status flushed;
        std::thread t([&] {
            for (int i = 0; i < 40; ++i) {
                const Bytes b = randomBytes(800 + uint64_t(i), 70000);
                if (!writer.add(b.data(), b.size()).ok()) break;
            }
            flushed = writer.flush();
        });
        CHECK(store.waitEntered(w));  // all the connections are inside held puts
        for (int i = 1; i <= w; ++i) store.release(i);
        t.join();
        CHECK(flushed.ok());
        CHECK_EQ(writer.packsPut(), size_t(40));
        CHECK(writer.peakPacksHeld() <= size_t(2 * w + 1));
    }
}

// The held put fails after later packs have finished: the publish fails, no batch is written, and the next publish
// sends what is missing and the drive pulls whole.
TEST(a_held_put_that_fails_after_later_packs_finished_fails_the_publish_with_no_batch) {
    const fs::path root = freshDir("par_failheld");
    MemStore mem;
    HoldStore store(mem);
    store.holdIds.insert(1);
    store.failIds.insert(1);
    store.releaseAll();
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    Result<PublishSummary> r;
    std::thread t([&] { r = a.publish(); });
    CHECK(store.waitReturned(12));  // twelve later packs done while pack 1 is still held
    CHECK_EQ(journalObjects(mem), size_t(0));
    store.release(1);
    t.join();
    CHECK(!r.ok());
    CHECK_EQ(journalObjects(mem), size_t(0));
    store.failIds.clear();
    Device b(store, root / "a", root / "sa", smallPacks(4));
    CHECK(b.publish().ok());
    fs::create_directories(root / "c");
    Device c(mem, root / "c", root / "sc", smallPacks(4));
    CHECK(c.pull().ok());
    CHECK(sameTree(root / "a", root / "c"));
}

// Puts finish out of order (the first is last): no batch is written until it is in, and the batch then names
// only stored packs (a second device pulls everything).
TEST(the_batch_names_only_stored_packs_when_puts_finish_out_of_order) {
    const fs::path root = freshDir("par_ooo");
    MemStore mem;
    HoldStore store(mem);
    store.holdIds.insert(1);
    store.releaseAll();
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    Result<PublishSummary> r;
    std::thread t([&] { r = a.publish(); });
    CHECK(store.waitReturned(12));
    CHECK_EQ(journalObjects(mem), size_t(0));
    store.release(1);
    t.join();
    CHECK(r.ok());
    CHECK(journalObjects(mem) >= size_t(1));
    fs::create_directories(root / "b");
    Device b(mem, root / "b", root / "sb", smallPacks(4));
    CHECK(b.pull().ok());
    CHECK(sameTree(root / "a", root / "b"));
}

// A failure that is only noticed at the end (few packs, none waiting on a full queue) must stop the publish before
// any journal batch; and after any failure the writer holds no pack bytes.
TEST(a_failure_found_in_the_final_flush_writes_no_batch_and_a_failed_writer_holds_no_packs) {
    const fs::path root = freshDir("par_failflush");
    MemStore mem;
    HoldStore store(mem);
    store.failIds.insert(1);
    store.releaseAll();
    makeFiles(root / "a", 12, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    auto bad = a.publish();
    CHECK(!bad.ok());
    CHECK_EQ(journalObjects(mem), size_t(0));
    store.failIds.clear();
    CHECK(a.publish().ok());
    CHECK(journalObjects(mem) >= size_t(1));
    // the writer itself, after a failure with packs queued behind it
    MemStore mem2;
    HoldStore store2(mem2);
    store2.failIds.insert(1);
    store2.releaseAll();
    PieceIndex idx;
    auto pool = makeThreadPool(4);
    {
        PackWriter w(store2, idx, 64 * 1024, nullptr, pool.get());
        for (int i = 0; i < 40; ++i) {
            const Bytes b = randomBytes(900 + uint64_t(i), 70000);
            if (!w.add(b.data(), b.size()).ok()) break;
        }
        CHECK(!w.flush().ok());
        CHECK(w.packsHeld() <= 1);  // none queued or on the way; only the half-built pack stays, until the writer goes
        CHECK(w.peakPacksHeld() <= 9);
    }
}

// ---- pause and resume

TEST(a_paused_publish_keeps_its_finished_packs_and_resumes_with_the_rest) {
    const fs::path root = freshDir("pause_pub");
    MemStore mem;
    SlowStore store(mem, 1);
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    int stored = 0;
    a.hooks.afterStore = [&](const std::string &) {
        if (++stored == 25) a.requestPause();
    };
    auto first = a.publish();
    CHECK(first.ok());
    CHECK(first.value.paused);
    CHECK_EQ(first.value.batchesWritten, uint64_t(0));
    CHECK_EQ(journalObjects(mem), size_t(0));
    CHECK(first.value.filesStored >= 25 && first.value.filesStored < 60);
    const std::set<std::string> before(store.packKeysPut.begin(), store.packKeysPut.end());
    CHECK(!before.empty());
    a.hooks.afterStore = nullptr;
    store.packKeysPut.clear();
    auto second = a.publish();
    CHECK(second.ok());
    CHECK(!second.value.paused);
    CHECK(second.value.batchesWritten > 0);
    for (const std::string &k : store.packKeysPut) CHECK(before.count(k) == 0);  // only the unfinished packs
    CHECK(!store.packKeysPut.empty());
    fs::create_directories(root / "b");
    Device b(store, root / "b", root / "sb", smallPacks(4));
    CHECK(b.pull().ok());
    CHECK(sameTree(root / "a", root / "b"));
}

namespace {
size_t filesOnDisk(const fs::path &root) {
    size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file() && it->path().filename().string().compare(0, 4, ".jd-") != 0) ++n;
    return n;
}
// A bucket that counts the requests made for each pack, and calls `onNth` as the request for the `nth` distinct pack
// begins (a pause asked for at that event: the packs after it are not asked for yet).
class PauseAtPackStore : public ObjectStore {
public:
    explicit PauseAtPackStore(ObjectStore &inner) : inner_(inner) {}
    size_t nth = 0;
    std::function<void()> onNth;
    std::mutex m;
    std::map<std::string, int> requests;
    std::set<std::string> keys() {
        std::lock_guard<std::mutex> lock(m);
        std::set<std::string> k;
        for (const auto &kv : requests) k.insert(kv.first);
        return k;
    }
    void note(const std::string &k) {
        if (k.compare(0, 6, "packs/") != 0) return;
        bool fire = false;
        {
            std::lock_guard<std::mutex> lock(m);
            if (requests.count(k) == 0 && requests.size() + 1 == nth) fire = true;
            ++requests[k];
        }
        if (fire && onNth) onNth();
    }
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { note(k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { note(k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    ObjectStore &inner_;
};
}  // namespace

// One fetch connection: the pause comes as the request for the third pack begins, so the packs after it are not asked
// for. The pull returns Paused, the files of the later packs are not in place, and the resumed pull asks for none of
// the packs already read.
TEST(a_paused_pull_installs_what_it_finished_and_resumes) {
    const fs::path root = freshDir("pause_pull");
    MemStore mem;
    makeFiles(root / "a", 40, 20000);
    Device a(mem, root / "a", root / "sa", smallPacks(1));
    CHECK(a.publish().ok());
    fs::create_directories(root / "b");
    PauseAtPackStore ps(mem);
    Device b(ps, root / "b", root / "sb", smallPacks(1));
    ps.nth = 3;
    ps.onNth = [&] { b.requestPause(); };
    auto first = b.pull();
    CHECK(first.ok());
    CHECK(first.value.paused);
    CHECK(first.value.fetched >= 8 && first.value.fetched < 40);  // (packs hold about four files each)
    CHECK(filesOnDisk(root / "b") == first.value.fetched);
    const std::set<std::string> read = ps.keys();
    CHECK(read.size() <= 4);  // the packs after the pause were not asked for
    ps.onNth = nullptr;
    auto second = b.pull();
    CHECK(second.ok());
    CHECK(!second.value.paused);
    CHECK_EQ(first.value.fetched + second.value.fetched, uint64_t(40));  // nothing fetched twice
    CHECK(sameTree(root / "a", root / "b"));
    for (const std::string &k : read) CHECK_EQ(ps.requests[k], 1);  // no pack read in the first call is asked for again
}

namespace {
// A bucket whose pack reads let the first `free` distinct packs through and hold every other pack until the test
// releases them (10 s at most, a way out for a failing test). Counts the requests made for each pack.
class HoldReadsStore : public ObjectStore {
public:
    explicit HoldReadsStore(ObjectStore &inner) : inner_(inner) {}
    size_t freeCount = 0;
    std::mutex m;
    std::condition_variable cv;
    bool released = false;
    std::set<std::string> allowed;
    std::map<std::string, int> requests;
    void release() { std::lock_guard<std::mutex> lock(m); released = true; cv.notify_all(); }
    void reset() { std::lock_guard<std::mutex> lock(m); requests.clear(); allowed.clear(); released = false; }
    void gate(const std::string &k) {
        if (k.compare(0, 6, "packs/") != 0) return;
        std::unique_lock<std::mutex> lock(m);
        ++requests[k];
        if (allowed.count(k) == 0 && allowed.size() < freeCount) allowed.insert(k);
        if (allowed.count(k) != 0) return;
        cv.wait_for(lock, std::chrono::seconds(10), [&] { return released; });
    }
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { gate(k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { gate(k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { gate(k); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    ObjectStore &inner_;
};

size_t tempFiles(const fs::path &root) {
    size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        n += it->path().filename().string().compare(0, 4, ".jd-") == 0;
    return n;
}

// Ten files, each in a pack of its own, synced to b; then all ten change. b pulls the new versions and is paused
// when `kDone` files are finished while the other packs are still being read (held). The held reads are let go
// only once a file has been handed over, so a hand-over that waits for them never comes. `edit` runs just before
// the file `editPath` is checked for the last time.
struct PausedPull {
    fs::path root = freshDir("pause_handover");
    MemStore mem;
    HoldReadsStore held{mem};
    int renamed = 0, released = 0;
    PullSummary first, second;
    std::map<std::string, int> firstRequests, secondRequests;
    std::string edited;
    Bytes mine;
    void run(size_t kDone, bool editOne) {
        const int n = 10;
        makeFiles(root / "a", n, 20000);
        Device::Options o = smallPacks(4);
        o.fetchConnections = 4;  // explicit: with 4 connections 8 fetches are asked for at most, so fewer than all 10 packs
        o.packTarget = 4096;
        o.saveEvery = 64;
        Device a(mem, root / "a", root / "sa", o);
        CHECK(a.publish().ok());
        fs::create_directories(root / "b");
        Device b(held, root / "b", root / "sb", o);
        CHECK(b.pull().ok());
        CHECK(sameTree(root / "a", root / "b"));
        makeFiles(root / "a", n, 20000, 2);
        CHECK(a.publish().ok());
        held.reset();
        held.freeCount = kDone;
        std::atomic<size_t> opened{0};
        b.hooks.pieceOpened = [&] {
            if (++opened == kDone) b.requestPause();
        };
        b.hooks.beforeRename = [&](const std::string &path) {
            if (editOne && edited.empty()) {
                edited = path;
                mine = randomBytes(77, 5000);
                writeFile(root / "b" / path, mine);
            }
            if (++renamed == int(kDone)) { released = renamed; held.release(); }
        };
        auto f = b.pull();
        CHECK(f.ok());
        first = f.value;
        {
            std::lock_guard<std::mutex> lock(held.m);
            firstRequests = held.requests;
        }
        CHECK_EQ(tempFiles(root / "b"), size_t(0));
        b.hooks.pieceOpened = nullptr;
        b.hooks.beforeRename = nullptr;
        held.reset();
        held.freeCount = 1000;
        auto s = b.pull();
        CHECK(s.ok());
        second = s.value;
        {
            std::lock_guard<std::mutex> lock(held.m);
            secondRequests = held.requests;
        }
    }
};
}  // namespace

TEST(a_pause_hands_over_the_finished_files_without_waiting_for_the_reads_still_going) {
    PausedPull p;
    p.run(3, false);
    CHECK(p.first.paused);
    CHECK_EQ(p.released, 3);  // three files were handed over while the other packs were still held
    CHECK(p.first.fetched >= 3 && p.first.fetched < 10);
    CHECK_EQ(p.first.fetched + p.second.fetched, uint64_t(10));  // none of them was fetched again
    CHECK_EQ(p.secondRequests.size(), size_t(10) - size_t(p.first.fetched));
    for (const auto &kv : p.secondRequests) CHECK(p.firstRequests.count(kv.first) == 0);
    CHECK(sameTree(p.root / "a", p.root / "b"));
}

TEST(a_local_edit_before_the_hand_over_after_a_pause_is_still_protected) {
    PausedPull p;
    p.run(3, true);
    CHECK(p.first.paused);
    CHECK(!p.edited.empty());
    CHECK_EQ(p.first.waiting, uint64_t(1));
    CHECK_EQ(p.released, 3);
    CHECK(!p.edited.empty() && readFile(p.root / "b" / p.edited) == p.mine);  // the edit is still there, not replaced
    CHECK_EQ(tempFiles(p.root / "b"), size_t(0));
}

// ---- how many requests a pull makes

namespace {
size_t packObjects(MemStore &mem) {
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, 6, "packs/") == 0;
    return n;
}
uint64_t packBytes(MemStore &mem) {
    uint64_t n = 0;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) n += kv.second.size();
    return n;
}
// Requests made for packs, as the keys asked count them.
int packRequests(jdtest::CountingStore &c) {
    int n = 0;
    for (const auto &kv : c.asked) n += kv.first.compare(0, 6, "packs/") == 0 ? kv.second : 0;
    return n;
}
// One pack of `count` files of 100 KB, published by one device and pulled by another.
struct BigPackRig {
    fs::path root;
    MemStore mem;
    Device::Options opts = smallPacks(2);
    explicit BigPackRig(const std::string &name, int count = 40) : root(freshDir(name)) {
        opts.packTarget = kPackTarget;
        opts.saveEvery = 1000;
        makeFiles(root / "a", count, 100000);
        Device a(mem, root / "a", root / "sa", opts);
        CHECK(a.publish().ok());
        CHECK_EQ(packObjects(mem), size_t(1));
        fs::create_directories(root / "b");
    }
    // Another publish: `n` new files with the bytes of files 0 to n-1 (no new piece, so no new pack).
    void copies(int n) {
        for (int i = 0; i < n; ++i)
            writeFile(root / "a" / "extra" / ("c" + std::to_string(i)), randomBytes(1000 + uint64_t(i), 100000));
        Device a(mem, root / "a", root / "sa", opts);
        CHECK(a.publish().ok());
        CHECK_EQ(packObjects(mem), size_t(1));
    }
};
}  // namespace

TEST(a_full_pull_of_many_small_files_asks_for_each_pack_once_and_reads_no_pack_index) {
    const fs::path root = freshDir("req_many");
    MemStore mem;
    makeFiles(root / "a", 60, 30000);
    Device::Options o = smallPacks(4);
    o.saveEvery = 1000;  // one group: a pack is not asked for again by the next group
    Device a(mem, root / "a", root / "sa", o);
    CHECK(a.publish().ok());
    const size_t packs = packObjects(mem);
    CHECK(packs >= 15);
    jdtest::CountingStore cs(mem);
    fs::create_directories(root / "b");
    Device b(cs, root / "b", root / "sb", o);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(60));
    CHECK(sameTree(root / "a", root / "b"));
    CHECK_EQ(cs.tails.load(), 0);
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) CHECK_EQ(cs.asked[kv.first], 1);
    CHECK_EQ(packRequests(cs), int(packs));
    CHECK_EQ(r.value.storeRequests, uint64_t(packs) + 8);  // policy/ (read at open), and the journal: its folders, the batch, and misses, and the roster: its entry and the next number, and the stamp object the open leaves
    CHECK(cs.bytesGot < packBytes(mem) + 100000);          // each pack once, nothing twice
}

TEST(one_small_file_out_of_a_big_pack_is_a_range_not_the_whole_pack) {
    BigPackRig rig("req_one");
    {
        Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts);
        CHECK(b.pull().ok());
    }
    rig.copies(1);
    fs::remove(rig.root / "sb" / "cache" / "packs");  // this device no longer knows the pack's index
    jdtest::CountingStore cs(rig.mem);
    Device b(cs, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(1));
    CHECK_EQ(cs.tails.load(), 1);                   // the pack's trailer, then its index, then the piece
    CHECK_EQ(packRequests(cs), 3);
    CHECK(cs.bytesGot < packBytes(rig.mem) / 4);  // never the whole pack
    CHECK(sameTree(rig.root / "a", rig.root / "b"));
}

TEST(a_pack_whose_index_is_known_is_not_asked_for_its_index_again) {
    BigPackRig rig("req_known");
    jdtest::CountingStore cs(rig.mem);
    Device b(cs, rig.root / "b", rig.root / "sb", rig.opts);
    CHECK(b.pull().ok());
    CHECK_EQ(packRequests(cs), 1);  // first pull: the whole pack, index and pieces from the same bytes
    CHECK_EQ(cs.tails.load(), 0);
    rig.copies(1);
    const uint64_t before = cs.bytesGot;
    cs.asked.clear();
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(1));
    CHECK_EQ(cs.tails.load(), 0);   // the index is known from the first pull
    CHECK_EQ(packRequests(cs), 1);  // one range for the piece, nothing else of the pack
    CHECK(cs.bytesGot - before < packBytes(rig.mem) / 4);
    CHECK(sameTree(rig.root / "a", rig.root / "b"));
}

// ---- a pull takes the pieces this computer already holds in its old copy of the same path

namespace {
// Two devices on one bucket; a publishes `big` (a 40 MB file) and `small` files, b pulls it all.
struct EditRig {
    fs::path root;
    MemStore mem;
    Device::Options opts = smallPacks(3);
    Bytes content;
    explicit EditRig(const std::string &name, size_t size = 40u << 20) : root(freshDir(name)) {
        opts.packTarget = kPackTarget;
        opts.saveEvery = 1000;
        content = randomBytes(41, size);
        writeFile(root / "a" / "big.bin", content);
        publishA();
        fs::create_directories(root / "b");
        Device b(mem, root / "b", root / "sb", opts);
        CHECK(b.pull().ok());
        CHECK(readFile(root / "b" / "big.bin") == content);
    }
    void publishA() {
        Device a(mem, root / "a", root / "sa", opts);
        CHECK(a.publish().ok());
    }
    void editMiddle(size_t n) {
        const Bytes mid = randomBytes(99, n);
        std::copy(mid.begin(), mid.end(), content.begin() + std::ptrdiff_t(content.size() / 2));
        writeFile(root / "a" / "big.bin", content);
        publishA();
    }
};
}  // namespace

TEST(a_pull_after_an_edit_in_the_middle_downloads_only_the_new_pieces) {
    EditRig rig("reuse_mid");
    rig.editMiddle(100 * 1024);
    jdtest::CountingStore cs(rig.mem);
    Device b(cs, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(1));
    CHECK(readFile(rig.root / "b" / "big.bin") == rig.content);
    CHECK(r.value.reusedPieces > 0);
    CHECK(r.value.reusedBytes > 30u << 20);
    CHECK_EQ(r.value.reuseFailed, uint64_t(0));
    std::cout << "  middle edit: downloaded " << cs.bytesGot << " of " << rig.content.size() << "\n";
    CHECK(cs.bytesGot < 3u << 20);
}

TEST(a_pull_after_an_insert_near_the_start_still_reuses_the_pieces_that_moved) {
    EditRig rig("reuse_insert");
    const Bytes ins = randomBytes(5, 1024);
    rig.content.insert(rig.content.begin() + 1000, ins.begin(), ins.end());
    writeFile(rig.root / "a" / "big.bin", rig.content);
    rig.publishA();
    jdtest::CountingStore cs(rig.mem);
    Device b(cs, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK(readFile(rig.root / "b" / "big.bin") == rig.content);
    CHECK(r.value.reusedPieces > 0);
    std::cout << "  insert near start: downloaded " << cs.bytesGot << " of " << rig.content.size() << "\n";
    CHECK(cs.bytesGot < 3u << 20);
}

// The local old copy is changed without a change of size or time in a stretch the new version would reuse: the
// pull never builds from it. Its fingerprint check at the pull's own start (size, time, and a read of the file when
// the change time is not trusted) finds it changed, so the file is left alone as an unpublished edit.
TEST(a_silently_altered_local_file_is_left_as_an_edit_and_never_feeds_the_new_version) {
    EditRig rig("reuse_altered");
    rig.editMiddle(100 * 1024);
    const fs::path p = rig.root / "b" / "big.bin";
    const auto when = fs::last_write_time(p);
    Bytes mine = readFile(p);
    mine[5u << 20] ^= 0x55;  // inside a piece the new version shares
    {
        std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(std::streamoff(5u << 20));
        f.write(reinterpret_cast<const char *>(&mine[5u << 20]), 1);
    }
    fs::last_write_time(p, when);
    Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(0));
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK(readFile(p) == mine);
    CHECK_EQ(r.value.reusedPieces, uint64_t(0));  // the file was not a source: the pull stopped at the first check
}

// The same, on a system that gives neither a change time nor a file identity (the facts say 0, "unknown"): the record
// then proves nothing about a quiet edit, so the file is read, never trusted. (Without that, the edit was overwritten.)
TEST(a_quiet_edit_is_found_even_where_the_system_gives_no_change_time_or_identity) {
    struct NoIdentity {
        NoIdentity() { setNoIdentityForTest(true); }
        ~NoIdentity() { setNoIdentityForTest(false); }
    } noIdentity;
    EditRig rig("reuse_altered_noid");
    rig.editMiddle(100 * 1024);
    const fs::path p = rig.root / "b" / "big.bin";
    const auto when = fs::last_write_time(p);
    Bytes mine = readFile(p);
    mine[5u << 20] ^= 0x55;
    {
        IOFile f(p, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(std::streamoff(5u << 20));
        f.write(reinterpret_cast<const char *>(&mine[5u << 20]), 1);
    }
    fs::last_write_time(p, when);
    Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(0));
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK(readFile(p) == mine);
}

// A local file truncated, or gone, since this computer's record: nothing is reused, and the pull does what it did
// before (leaves the file as an edit that is not published yet).
TEST(a_truncated_or_deleted_local_file_gets_no_reuse_and_the_pull_is_as_before) {
    for (int gone = 0; gone < 2; ++gone) {
        EditRig rig(gone ? "reuse_gone" : "reuse_trunc");
        rig.editMiddle(100 * 1024);
        const fs::path p = rig.root / "b" / "big.bin";
        if (gone) fs::remove(p);
        else fs::resize_file(p, 10u << 20);
        jdtest::CountingStore cs(rig.mem);
        Device b(cs, rig.root / "b", rig.root / "sb", rig.opts);
        auto r = b.pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.fetched, uint64_t(0));
        CHECK_EQ(r.value.waiting, uint64_t(1));
        CHECK(r.value.bytesDownloaded < 64 * 1024);  // only the journal
        CHECK_EQ(r.value.reusedPieces, uint64_t(0));
    }
}

// The user edits the file after the pieces were taken and before the rename: the existing check refuses the
// replace, and the edit stays.
TEST(a_local_file_edited_after_the_reuse_and_before_the_rename_is_not_replaced) {
    EditRig rig("reuse_late");
    rig.editMiddle(100 * 1024);
    const fs::path p = rig.root / "b" / "big.bin";
    const Bytes mine = randomBytes(1234, 3u << 20);
    Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts);
    b.hooks.beforeRename = [&](const std::string &) { writeFile(p, mine); };
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(0));
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK(readFile(p) == mine);
    for (auto it = fs::directory_iterator(rig.root / "b"); it != fs::directory_iterator(); ++it)
        CHECK(it->path().filename().string().compare(0, 4, ".jd-") != 0);  // no temporary file left
}

// A link at the place of the file (to a file outside the synced folder, with the same bytes as the old version):
// the pull's first look (lstat) sees a link, not the recorded file, and leaves it alone as an edit not published
// yet. Nothing is read through it, and the file outside is untouched.
TEST(a_link_in_the_place_of_the_local_file_is_left_alone_and_never_a_source) {
    EditRig rig("reuse_link", 8u << 20);
    rig.editMiddle(100 * 1024);
    const fs::path p = rig.root / "b" / "big.bin";
    const fs::path outside = freshDir("reuse_link_outside") / "elsewhere.bin";
    fs::copy_file(p, outside);
    const Bytes outsideBytes = readFile(outside);
    fs::remove(p);
    std::error_code ec;
    fs::create_symlink(outside, p, ec);
    if (ec) return;  // no links here
    Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(0));
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK_EQ(r.value.reusedPieces, uint64_t(0));
    CHECK(fs::is_symlink(p));
    CHECK(readFile(outside) == outsideBytes);
}

// Many small files, a third of them edited: the pull's result is what it was, and the files open at once stay
// inside the bound.
TEST(a_pull_of_many_edited_small_files_stays_inside_the_open_file_bound_and_comes_out_right) {
    const fs::path root = freshDir("reuse_many");
    MemStore mem;
    Device::Options o = smallPacks(4);
    o.saveEvery = 1000;
    makeFiles(root / "a", 300, 100000);
    { Device a(mem, root / "a", root / "sa", o); CHECK(a.publish().ok()); }
    fs::create_directories(root / "b");
    { Device b(mem, root / "b", root / "sb", o); CHECK(b.pull().ok()); }
    for (int i = 0; i < 300; i += 3) {
        const fs::path p = root / "a" / ("d" + std::to_string(i % 5)) / ("f" + std::to_string(i));
        Bytes bytes = readFile(p);
        const Bytes mid = randomBytes(500 + uint64_t(i), 4096);
        std::copy(mid.begin(), mid.end(), bytes.begin() + 40000);
        writeFile(p, bytes);
    }
    { Device a(mem, root / "a", root / "sa", o); CHECK(a.publish().ok()); }
    Device b(mem, root / "b", root / "sb", o);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(100));
    CHECK_EQ(r.value.failed, uint64_t(0));
    CHECK(r.value.peakOpen <= kMaxOpenFiles);
    CHECK_EQ(r.value.reuseFailed, uint64_t(0));
    CHECK(sameTree(root / "a", root / "b"));
}

// ---- a pull whose files reuse pieces from the packs of earlier batches

namespace {
// A counting store that also keeps which bytes of each pack were asked for (a whole get is 0 to its size).
class SpanStore : public jdtest::CountingStore {
public:
    using jdtest::CountingStore::CountingStore;
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> spans;
    Result<Bytes> get(const std::string &k) override {
        auto r = CountingStore::get(k);
        note(k, 0, r.value.size());
        return r;
    }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        auto r = CountingStore::getRange(k, o, l);
        note(k, o, o + r.value.size());
        return r;
    }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override {
        {
            std::unique_lock<std::mutex> lock(m2_);
            tailed.insert(k);
            peakTails = std::max(peakTails, ++tailsInside);
            cv_.notify_all();
            // With `meetTails`, an index read that finds itself alone waits until a second one is inside (events, not
            // timing; the 5 s is only a way out for a test that is already failing).
            if (meetTails && !metOrGaveUp_) {
                cv_.wait_for(lock, std::chrono::seconds(5), [&] { return peakTails >= 2; });
                metOrGaveUp_ = true;  // (a store that never gets a second read together is made to wait once, not for every read)
            }
        }
        auto r = CountingStore::getTail(k, l);
        std::lock_guard<std::mutex> lock(m2_);
        --tailsInside;
        return r;
    }
    bool meetTails = false;
    int tailsInside = 0, peakTails = 0;
    std::set<std::string> tailed;  // packs whose index was read by a request of its own
    // Packs whose index was read separately although most of the pack was asked for anyway (its bytes came with
    // the index, had the pack been fetched whole).
    int indexReadsOfFetchedPacks(MemStore &mem) {
        int n = 0;
        for (const std::string &k : tailed) {
            uint64_t asked = 0;
            for (auto &sp : spans[k]) asked += sp.second - sp.first;
            if (asked * 2 >= mem.objects[k].size()) ++n;
        }
        return n;
    }
    // Packs with some byte asked for twice.
    int packsAskedTwice() {
        int n = 0;
        for (auto &kv : spans) {
            if (kv.first.compare(0, 6, "packs/") != 0) continue;
            auto v = kv.second;
            std::sort(v.begin(), v.end());
            for (size_t i = 1; i < v.size(); ++i)
                if (v[i].first < v[i - 1].second) { ++n; break; }
        }
        return n;
    }
    int packsTouched() {
        int n = 0;
        for (auto &kv : spans) n += kv.first.compare(0, 6, "packs/") == 0 && !kv.second.empty();
        return n;
    }
private:
    void note(const std::string &k, uint64_t a, uint64_t b) {
        std::lock_guard<std::mutex> lock(m2_);
        spans[k].push_back({a, b});
    }
    std::mutex m2_;
    std::condition_variable cv_;
    bool metOrGaveUp_ = false;
};

// A drive that has been through rounds of editing: each round edits a third of the files in the middle (most
// pieces stay as they were, in the packs of earlier batches) and adds new ones.
struct ReuseRig {
    fs::path root;
    MemStore mem;
    Device::Options opts = smallPacks(4);
    int files, rounds = 0, editEvery = 3;
    ReuseRig(const std::string &name, int count) : root(freshDir(name)), files(count) {
        opts.packTarget = 4u << 20;
        opts.saveEvery = 200;
        makeFiles(root / "a", count, 700000);
        publish();
    }
    void publish() {
        Device a(mem, root / "a", root / "sa", opts);
        CHECK(a.publish().ok());
    }
    void round() {
        ++rounds;
        for (int i = 0; i < files; i += editEvery) {
            const fs::path p = root / "a" / ("d" + std::to_string(i % 5)) / ("f" + std::to_string(i));
            Bytes b = readFile(p);
            const Bytes mid = randomBytes(uint64_t(rounds) * 100000 + uint64_t(i), 8192);
            std::copy(mid.begin(), mid.end(), b.begin() + std::ptrdiff_t(b.size() / 2));
            writeFile(p, b);
        }
        for (int k = 0; k < files / 6; ++k)
            writeFile(root / "a" / "new" / ("r" + std::to_string(rounds) + "n" + std::to_string(k)), randomBytes(uint64_t(rounds) * 7777 + uint64_t(k), 700000));
        publish();
    }
    // Bytes of the files that b does not have as they are: what a pull has to bring.
    uint64_t needed(const fs::path &b) {
        uint64_t n = 0;
        for (auto it = fs::recursive_directory_iterator(root / "a"); it != fs::recursive_directory_iterator(); ++it) {
            if (!it->is_regular_file()) continue;
            const fs::path q = b / fs::relative(it->path(), root / "a");
            if (!fs::exists(q) || readFile(q) != readFile(it->path())) n += fs::file_size(it->path());
        }
        return n;
    }
};
struct PullReport {
    int packRequests, packsTouched, packsTwice, tails, heavyIndexReads, peakTails;
    uint64_t bytes, needed, packBytes;
    PullSummary s;
};
PullReport pullAndCount(ReuseRig &rig, const char *label, bool meetTails = false) {
    PullReport rp{};
    rp.needed = rig.needed(rig.root / "b");
    SpanStore cs(rig.mem);
    cs.meetTails = meetTails;
    Device b(cs, rig.root / "b", rig.root / "sb", rig.opts);
    auto r = b.pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.failed, uint64_t(0));
    CHECK(sameTree(rig.root / "a", rig.root / "b"));
    rp.s = r.value;
    rp.packRequests = packRequests(cs);
    rp.packsTouched = cs.packsTouched();
    rp.packsTwice = cs.packsAskedTwice();
    rp.tails = cs.tails.load();
    rp.heavyIndexReads = cs.indexReadsOfFetchedPacks(rig.mem);
    rp.peakTails = cs.peakTails;
    rp.bytes = cs.bytesGot;
    rp.packBytes = packBytes(rig.mem);
    std::cout << "  [" << label << "] pack requests " << rp.packRequests << " over " << rp.packsTouched << " packs of "
              << packObjects(rig.mem) << ", asked twice " << rp.packsTwice << ", pack index reads " << rp.tails << " (of packs mostly fetched " << rp.heavyIndexReads << ", most at once " << rp.peakTails << "), bytes "
              << rp.bytes << " for " << rp.needed << " needed (drive packs " << rp.packBytes << "), fetched " << r.value.fetched
              << "\n";
    return rp;
}
// What one pull may download: what it needs, up to the whole-pack rule (a pack comes whole when half of it is
// wanted), and a range gap for each request.
void checkWithinBounds(const PullReport &rp) {
    CHECK(rp.bytes <= rp.needed * kWholePackShare + uint64_t(rp.packRequests) * 256 * 1024);
}
}  // namespace

TEST(a_pull_of_edited_files_asks_each_pack_once_and_reads_no_pack_index) {
    ReuseRig rig("reuse_a", 60);
    fs::create_directories(rig.root / "b");
    { Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts); CHECK(b.pull().ok()); }
    rig.round();
    const PullReport rp = pullAndCount(rig, "A: second pull");
    CHECK_EQ(rp.packsTwice, 0);
    CHECK_EQ(rp.tails, 0);
    checkWithinBounds(rp);
}

TEST(a_fresh_pull_after_ten_rounds_asks_each_pack_once_and_reads_indexes_together) {
    ReuseRig rig("reuse_b", 60);
    for (int i = 0; i < 10; ++i) rig.round();
    fs::create_directories(rig.root / "b");
    const PullReport rp = pullAndCount(rig, "B: fresh joiner", true);
    CHECK_EQ(rp.packsTwice, 0);
    // (An index is still read on its own for packs of batches that are mostly not wanted, some of which turn out to
    // be wanted by half: the number of those is printed above, not asserted.)
    CHECK(rp.tails > 0);
    CHECK(rp.peakTails > 1);          // and those reads go out together
    checkWithinBounds(rp);
}

// ---- the stores the workers share

TEST(a_folder_store_takes_requests_from_four_threads_at_once) {
    const fs::path root = freshDir("par_folder");
    FolderStore store(root);
    std::vector<std::thread> threads;
    std::atomic<int> bad{0};
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 25; ++i) {
                const std::string own = "packs/own" + std::to_string(t) + "_" + std::to_string(i);
                const Bytes data = randomBytes(uint64_t(t * 100 + i), 5000);
                if (!store.put(own, data).ok()) ++bad;
                auto got = store.get(own);
                if (!got.ok() || got.value != data) ++bad;
                // everyone writes the same key: whichever lands, the object is whole
                if (!store.put("packs/shared", randomBytes(uint64_t(t), 7000)).ok()) ++bad;
            }
        });
    for (auto &th : threads) th.join();
    CHECK_EQ(bad.load(), 0);
    auto shared = store.get("packs/shared");
    CHECK(shared.ok());
    bool whole = false;
    for (int t = 0; t < 4; ++t) whole = whole || shared.value == randomBytes(uint64_t(t), 7000);
    CHECK(whole);
}

namespace {
}  // namespace

// A pull stopped in each phase (while fetching, after a file is finished but before its group is renamed, in the
// middle of the renames, and before the last snapshot) goes on from where it was: a file already in place is not
// fetched again, no pack is asked for twice, and the tree comes out right.
TEST(a_pull_stopped_in_any_phase_resumes_without_fetching_a_file_in_place_again) {
    const char *phase[] = {"mid-fetch", "finished-not-renamed", "mid-rename", "before-snapshot"};
    for (int ph = 0; ph < 4; ++ph) {
        const fs::path root = freshDir(std::string("stopphase") + std::to_string(ph));
        MemStore mem;
        makeFiles(root / "a", 40, 30000);
        Device::Options o = smallPacks(3);
        o.saveEvery = 6;
        Device a(mem, root / "a", root / "sa", o);
        CHECK(a.publish().ok());
        fs::create_directories(root / "b");
        size_t total = 40, inPlace = 0;
        PauseAtPackStore ps(mem);
        {
            Device b(ps, root / "b", root / "sb", o);
            int groupsRestored = 0, renamed = 0;
            size_t started = 0;
            if (ph == 0) {
                // The pause is asked for as the request for the fifth pack begins, so the packs after it are not
                // asked for: counted in events, whatever the speed of the fetches.
                ps.nth = 5;
                ps.onNth = [&] { b.requestPause(); };
            } else if (ph == 1) {
                b.hooks.stopAfterGroupRestored = [&] { return ++groupsRestored == 3; };
            } else if (ph == 2) {
                b.hooks.afterDiskChange = [&](const std::string &p) { return fs::is_regular_file(root / "b" / p) && ++renamed == 14; };
            } else {
                b.hooks.stopBeforeSnapshot = [] { return true; };
            }
            auto r = b.pull();
            if (ph == 0) CHECK(r.ok() && r.value.paused);
            else CHECK(!r.ok());
            inPlace = filesOnDisk(root / "b");
            std::printf("  stopped %s with %zu of %zu files in place\n", phase[ph], inPlace, total);
            // In place at each stop (groups are 6 files, as saveEvery):
            //   mid-fetch: every file finished by the pause (a few packs' worth), the packs after it are not asked for
            //   finished-not-renamed: groups 1 and 2 (12), group 3 is restored to temporary names only
            //   mid-rename: groups 1 and 2, and the first 2 files of group 3 (14)
            //   before-snapshot: all 40
            const size_t expected[] = {12, 12, 14, 40};
            if (ph == 0) CHECK(inPlace >= 6 && inPlace < total);  // finished files are kept; later packs were not read
            else CHECK_EQ(inPlace, expected[ph]);
        }
        jdtest::CountingStore cs(mem);
        Device b2(cs, root / "b", root / "sb", o);
        auto r = b2.pull();
        CHECK(r.ok());
        CHECK(r.value.fetched + inPlace <= total);  // nothing in place is fetched again
        for (const auto &kv : cs.asked) CHECK(kv.second <= 1);
        if (ph == 0)  // no pack read before the pause is asked for again
            for (const std::string &k : ps.keys()) CHECK(cs.asked.count(k) == 0);
        // and none of its bytes: with every file in place, nothing at all is downloaded (a file refetched and then
        // not renamed over the one in place would still show here)
        CHECK_EQ(r.value.fetched, uint64_t(total - inPlace));
        if (ph == 3) CHECK_EQ(r.value.bytesDownloaded, uint64_t(24));  // only the roster's one entry
        CHECK(b2.publish().ok());  // adopts what the stopped run left unrecorded
        CHECK(b2.pull().ok());
        CHECK(sameTree(root / "a", root / "b"));
    }
}

// A file the user edits after a pull was stopped (it is on disk, and the snapshot may not hold it yet) is never
// replaced by the next pull, in any phase, and only the files still missing are fetched.
TEST(a_file_edited_after_a_stopped_pull_is_not_replaced_by_the_next_pull) {
    for (int ph = 1; ph < 4; ph += 2) {  // finished-not-renamed, and before-snapshot
        const fs::path root = freshDir(std::string("stopedit") + std::to_string(ph));
        MemStore mem;
        makeFiles(root / "a", 40, 30000);
        Device::Options o = smallPacks(3);
        o.saveEvery = 6;
        Device a(mem, root / "a", root / "sa", o);
        CHECK(a.publish().ok());
        fs::create_directories(root / "b");
        {
            Device b(mem, root / "b", root / "sb", o);
            int groupsRestored = 0;
            if (ph == 1) b.hooks.stopAfterGroupRestored = [&] { return ++groupsRestored == 3; };
            else b.hooks.stopBeforeSnapshot = [] { return true; };
            CHECK(!b.pull().ok());
        }
        std::map<std::string, Bytes> mine;
        for (auto it = fs::recursive_directory_iterator(root / "b"); it != fs::recursive_directory_iterator(); ++it) {
            if (!it->is_regular_file() || it->path().filename().string().compare(0, 4, ".jd-") == 0) continue;
            const std::string rel = fs::relative(it->path(), root / "b").generic_string();
            mine[rel] = randomBytes(5000 + mine.size(), 777 + mine.size());
            writeFile(it->path(), mine[rel]);
        }
        CHECK(!mine.empty());
        jdtest::CountingStore cs(mem);
        Device b2(cs, root / "b", root / "sb", o);
        auto r = b2.pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.fetched, uint64_t(40 - mine.size()));
        if (ph == 3) CHECK_EQ(r.value.bytesDownloaded, uint64_t(24));  // all 40 are the user's now: nothing is fetched but the roster's one entry
        for (const auto &kv : mine) CHECK(readFile(root / "b" / kv.first) == kv.second);
    }
}

TEST(a_fresh_pull_of_a_drive_edited_everywhere_in_one_round_asks_each_pack_once) {
    ReuseRig rig("reuse_c", 60);
    rig.editEvery = 1;
    rig.round();
    fs::create_directories(rig.root / "b");
    const PullReport rp = pullAndCount(rig, "C: fresh joiner, all edited");
    CHECK_EQ(rp.packsTwice, 0);
    CHECK_EQ(rp.heavyIndexReads, 0);
    checkWithinBounds(rp);
}

// The estimate of which batches a pull wants most of counts the distinct pieces of the whole history: over a limit it
// is not made (no set of every piece in memory) and the batches are judged by the sizes of the versions, as before.
// The pull is right either way.
TEST(a_pull_of_a_drive_with_more_pieces_than_the_estimate_may_count_judges_batches_by_version_sizes) {
    for (uint64_t cap : {uint64_t(0), uint64_t(1)}) {
        ReuseRig rig("reuse_d" + std::to_string(cap), 60);
        for (int i = 0; i < 3; ++i) rig.round();
        fs::create_directories(rig.root / "b");
        rig.opts.batchEstimateMaxPieces = cap;
        int capped = 0;
        Device b(rig.mem, rig.root / "b", rig.root / "sb", rig.opts);
        b.hooks.batchEstimateCapped = [&] { ++capped; };
        auto r = b.pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.failed, uint64_t(0));
        CHECK(sameTree(rig.root / "a", rig.root / "b"));
        CHECK_EQ(capped, cap == 0 ? 0 : 1);
    }
}

// ---- a connection that has its reply asks again at once: opening the reply is another thread's work

namespace {
// A pull of 60 small files in many packs with `workers` workers and as many connections, every opener held
// until `until` pack requests have begun (or a way out of three seconds). Returns the requests begun by then.
// Counts the reads of packs (a get, a range, or a tail), atomically.
class PackReadCounter : public ObjectStore {
public:
    explicit PackReadCounter(ObjectStore &inner) : inner_(inner) {}
    std::atomic<int> packReads{0};
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { note(k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { note(k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { note(k); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    void note(const std::string &k) { if (k.compare(0, 6, "packs/") == 0) ++packReads; }
    ObjectStore &inner_;
};

struct HeldOpeners {
    int begun = 0;
    uint64_t peakHeld = 0, peakBusy = 0, peakFetching = 0;
    bool same = false;
    size_t packs = 0;
};
HeldOpeners pullWithOpenersHeld(const std::string &name, int workers, int until) {
    HeldOpeners out;
    const fs::path root = freshDir(name);
    MemStore mem;
    makeFiles(root / "a", 60, 30000);
    Device::Options o = smallPacks(workers);
    o.saveEvery = 1000;
    {
        Device a(mem, root / "a", root / "sa", o);
        CHECK(a.publish().ok());
    }
    out.packs = packObjects(mem);
    PackReadCounter cs(mem);
    fs::create_directories(root / "b");
    std::mutex m;
    std::condition_variable cv;
    bool release = false;
    Device b(cs, root / "b", root / "sb", o);
    b.hooks.pieceOpened = [&] {
        std::unique_lock<std::mutex> lock(m);
        if (!release) {
            cv.notify_all();
            cv.wait_for(lock, std::chrono::seconds(4), [&] { return release; });
        }
    };
    // A helper thread reaches "until requests begun" by watching the store's own counters through the openers' wait:
    // each opener, when it is held, wakes the releaser, which is the thread that called pull() waiting in the test below.
    std::thread releaser([&] {
        std::unique_lock<std::mutex> lock(m);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (cs.packReads.load() < until && std::chrono::steady_clock::now() < deadline) cv.wait_for(lock, std::chrono::milliseconds(1));
        out.begun = cs.packReads.load();
        release = true;
        cv.notify_all();
    });
    auto r = b.pull();
    releaser.join();
    CHECK(r.ok());
    out.peakHeld = r.value.peakHeld;
    out.peakBusy = r.value.peakBusy;
    out.peakFetching = r.value.peakFetching;
    out.same = sameTree(root / "a", root / "b");
    return out;
}
}  // namespace

TEST(with_as_many_connections_as_workers_a_reply_being_opened_does_not_stop_its_connection_asking_again) {
    // Both openers are held: the two connections must still ask for a third and a fourth pack.
    const HeldOpeners h = pullWithOpenersHeld("open_free", 2, 3);
    CHECK(h.packs >= 15);
    CHECK(h.begun >= 3);
    CHECK(h.same);
}

TEST(replies_held_never_pass_connections_plus_two_while_every_opener_is_held) {
    const HeldOpeners h = pullWithOpenersHeld("open_held", 2, 4);
    CHECK(h.begun >= 4);
    CHECK(h.begun <= 4 + 2);  // asked for but never taken in: at most connections + 2 replies exist
    CHECK(h.peakHeld <= 4);
    CHECK(h.peakBusy <= 2);   // never more than the workers opening at once
    CHECK(h.same);
}
