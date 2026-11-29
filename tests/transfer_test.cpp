// Packs carried by several workers at once, speed limits, and pause and resume.
#include <atomic>
#include <chrono>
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
            std::this_thread::sleep_for(std::chrono::milliseconds(s_.millis_));
        }
        ~Enter() { --s_.active; }
        SlowStore &s_;
    };
    ObjectStore &inner_;
    int millis_;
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
    makeFiles(root / "a", 60, 30000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    auto r = a.publish();
    CHECK(r.ok());
    CHECK(!r.value.paused);
    CHECK(store.maxActive >= 2);
    CHECK(store.maxActive <= 4);
    CHECK(r.value.peakPacksHeld <= 5);  // the workers plus the one being built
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
        CHECK(r.value.peakPacksHeld <= uint64_t(w) + 1);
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

TEST(a_paused_pull_installs_what_it_finished_and_resumes) {
    const fs::path root = freshDir("pause_pull");
    MemStore mem;
    SlowStore store(mem, 1);
    makeFiles(root / "a", 40, 20000);
    Device a(store, root / "a", root / "sa", smallPacks(4));
    CHECK(a.publish().ok());
    fs::create_directories(root / "b");
    Device b(store, root / "b", root / "sb", smallPacks(4));
    int renamed = 0;
    b.hooks.beforeRename = [&](const std::string &) {
        if (++renamed == 3) b.requestPause();
    };
    auto first = b.pull();
    CHECK(first.ok());
    CHECK(first.value.paused);
    CHECK(first.value.fetched >= 3 && first.value.fetched < 40);
    b.hooks.beforeRename = nullptr;
    auto second = b.pull();
    CHECK(second.ok());
    CHECK(!second.value.paused);
    CHECK_EQ(first.value.fetched + second.value.fetched, uint64_t(40));  // nothing fetched twice
    CHECK(sameTree(root / "a", root / "b"));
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
    CHECK_EQ(r.value.storeRequests, uint64_t(packs) + 4);  // and the journal: its folders, the batch, and misses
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
// A store that runs `onPackRead` once, at the `n`th read of a pack.
class TripStore : public ObjectStore {
public:
    explicit TripStore(ObjectStore &inner) : inner_(inner) {}
    int n = 0;
    std::function<void()> onPackRead;
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { trip(k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { trip(k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t m) override { return inner_.list(p, a, m); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t m) override { return inner_.listFolders(p, m); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    void trip(const std::string &k) {
        if (k.compare(0, 6, "packs/") != 0) return;
        std::lock_guard<std::mutex> lock(m_);
        if (++n == target && onPackRead) onPackRead();
    }
    ObjectStore &inner_;
    std::mutex m_;

public:
    int target = 0;
};

size_t filesOnDisk(const fs::path &root) {
    size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file() && it->path().filename().string().compare(0, 4, ".jd-") != 0) ++n;
    return n;
}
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
        TripStore trip(mem);
        size_t total = 40, inPlace = 0;
        {
            Device b(trip, root / "b", root / "sb", o);
            int groupsRestored = 0, renamed = 0;
            if (ph == 0) {
                trip.target = 10;
                trip.onPackRead = [&] { b.requestPause(); };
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
            CHECK(inPlace > 0 && (ph == 3 || inPlace < total));
        }
        jdtest::CountingStore cs(mem);
        Device b2(cs, root / "b", root / "sb", o);
        auto r = b2.pull();
        CHECK(r.ok());
        CHECK(r.value.fetched + inPlace <= total);  // nothing in place is fetched again
        for (const auto &kv : cs.asked) CHECK(kv.second <= 1);
        // and none of its bytes: with every file in place, nothing at all is downloaded (a file refetched and then
        // not renamed over the one in place would still show here)
        CHECK_EQ(r.value.fetched, uint64_t(total - inPlace));
        if (ph == 3) CHECK_EQ(r.value.bytesDownloaded, uint64_t(0));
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
        if (ph == 3) CHECK_EQ(r.value.bytesDownloaded, uint64_t(0));  // all 40 are the user's now: nothing is fetched
        for (const auto &kv : mine) CHECK(readFile(root / "b" / kv.first) == kv.second);
    }
}
