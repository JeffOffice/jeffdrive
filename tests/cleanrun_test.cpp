// The product's run of the cleaner (Device::runCleanup, called by the sync runner beside refreshPolicy): the 6 hour cadence on the
// suspend-inclusive clock, no request at all while the feature is off, the idle precheck, the pack index cache, a stop during a run, what
// reaches the report, and two computers that both clean one drive.
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <set>
#include <thread>
#include "check.h"
#include "cleanread.h"
#include "device.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"
#include "policy.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

constexpr int64_t kDay = 86400;
constexpr int64_t kT0 = 1800000000;
constexpr int64_t kHour = 3600;

DeviceId dev9() {
    DeviceId d{};
    d[0] = 9;
    d[15] = 46;
    return d;
}

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A bucket a test can act on at the moments the cleaner copies, and that counts what each listing asked for.
class Spy : public MemStore {
public:
    std::function<void()> onCopy;
    std::function<void(const std::string &prefix)> onList;
    std::function<void()> onTail;
    bool failLists = false;   // the bucket does not answer a listing
    bool failPlainLists = false;   // ... a plain key listing (what the list check uses)
    bool lagPlainLists = false;    // a plain listing leaves out the newest key (a service that does not list a new file right away)
    Result<std::vector<std::string>> list(const std::string &prefix, const std::string &after, size_t limit) override {
        auto r = MemStore::list(prefix, after, limit);
        if (failPlainLists) {
            r.status = Status::error(Status::Unavailable, "no answer");
            r.value.clear();
        } else if (lagPlainLists && prefix.find("jeffdrive-test-") != std::string::npos && !r.value.empty()) {
            r.value.pop_back();
        }
        return r;
    }
    Status copy(const std::string &from, const std::string &to) override {
        if (onCopy) onCopy();
        return MemStore::copy(from, to);
    }
    Result<std::vector<ListedObject>> listTimed(const std::string &prefix, const std::string &after, size_t limit) override {
        if (onList) onList(prefix);
        if (failLists) {
            Result<std::vector<ListedObject>> r;
            r.status = Status::error(Status::Unavailable, "no answer");
            return r;
        }
        return MemStore::listTimed(prefix, after, limit);
    }
    Result<Tail> getTail(const std::string &key, uint64_t length) override {
        if (onTail) onTail();
        return MemStore::getTail(key, length);
    }
};

constexpr int kFiles = 24;   // (the newest 20 packs are never planned: the first versions fill many more)

// `n` computers on one memory bucket, each behind its own request counter; one service clock, one local clock, one suspend-inclusive clock.
struct Rig {
    fs::path base;
    Spy mem;
    int64_t svc = kT0, mono = 0;   // seconds on the service's clock; ms of the suspend-inclusive clock
    struct Pc {
        fs::path root, state;
        std::unique_ptr<CountingStore> store;
        std::unique_ptr<Device> d;
    };
    std::vector<Pc> pcs;
    // `days`: the drive's setting (0: no policy at all).
    // `answered`: the bucket test's list-after-write result is saved (the app's setup did it); false: a drive from before, with no answer.
    Rig(const std::string &name, int n, uint64_t days, bool answered = true) : base(fs::path(JD_TEST_TMP) / name) {
        std::error_code ec;
        fs::remove_all(base, ec);
        mem.serviceClock = [this] { return svc; };
        if (days != 0) CHECK(writePolicy(mem, nullptr, dev9(), days).ok());
        pcs.resize(size_t(n));
        for (int i = 0; i < n; ++i) {
            Pc &p = pcs[size_t(i)];
            p.root = base / ("pc" + std::to_string(i)) / "folder";
            p.state = base / ("pc" + std::to_string(i)) / "state";
            fs::create_directories(p.root);
            p.store.reset(new CountingStore(mem));
            Device::Options o;
            o.displayName = "pc" + std::to_string(i);
            o.reserveBytes = 1 << 20;
            o.packTarget = 16 << 10;
            p.d.reset(new Device(*p.store, p.root, p.state, o));
            p.d->hooks.clock = [this] { return svc * 1000; };
            p.d->hooks.monotonicMs = [this] { return mono; };
            if (answered) p.d->setListAfterWriteProven(true);
        }
    }
    ~Rig() {
        pcs.clear();
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    Device &d(int i) { return *pcs[size_t(i)].d; }
    void advance(int64_t seconds) {
        svc += seconds;
        mono += seconds * 1000;
    }
    void files(int i, uint64_t seed) {
        for (int f = 0; f < kFiles; ++f) writeFile(pcs[size_t(i)].root / ("f" + std::to_string(f) + ".bin"), randomBytes(seed * 1000 + uint64_t(f), 6000));
    }
    void syncAll() {
        for (int round = 0; round < 2; ++round)
            for (Pc &p : pcs) CHECK(p.d->sync().ok());
    }
    // A drive with two versions of every file where the first is far past the retention: the first version's packs are dead.
    void aged() {
        for (Pc &p : pcs) CHECK(p.d->retention().ok());
        files(0, 1);
        syncAll();
        advance(kHour);
        // Files that never change: most of the drive is live, so the dead packs are under the share one cleanup may remove.
        for (int f = 0; f < 150; ++f) writeFile(pcs[0].root / "static" / ("s" + std::to_string(f) + ".bin"), randomBytes(9000 + uint64_t(f), 6000));
        syncAll();
        advance(kDay);
        files(0, 2);
        syncAll();
        advance(40 * kDay);
        for (Pc &p : pcs) writeFile(p.root / "heartbeat.txt", randomBytes(77 + uint64_t(&p - &pcs[0]), 100));
        syncAll();
    }
    size_t count(const std::string &prefix) {
        size_t n = 0;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, prefix.size(), prefix) == 0) ++n;
        return n;
    }
    std::set<std::string> keys(const std::string &prefix) {
        std::set<std::string> out;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, prefix.size(), prefix) == 0) out.insert(kv.first);
        return out;
    }
};

}  // namespace

TEST(cleanrun_a_drive_with_no_policy_and_one_set_to_forever_make_no_request) {
    for (uint64_t days : {uint64_t(0), kForeverDays}) {
        Rig r("cleanrun_off_" + std::to_string(days == 0 ? 0 : 1), 1, days);
        CHECK(r.d(0).retention().ok());
        r.files(0, 1);
        r.syncAll();
        r.advance(60 * kDay);
        CountingStore &c = *r.pcs[0].store;
        const auto before = c.counts();
        const int totalBefore = c.total();
        for (int i = 0; i < 8; ++i) {
            CHECK(r.d(0).runCleanup().ok());
            r.advance(7 * kHour);
        }
        const auto d = c.counts() - before;
        CHECK_EQ(d.total(), uint64_t(0));
        CHECK_EQ(c.total() - totalBefore, 0);
        CHECK_EQ(r.count("gc/"), size_t(0));
        CHECK_EQ(r.count("trash/"), size_t(0));
        CHECK(!fs::exists(r.pcs[0].state / "cleanup-idle"));
        CHECK(!fs::exists(r.pcs[0].state / "trash-seen"));
        CHECK(!fs::exists(r.pcs[0].state / "cache" / "clean-packs"));
    }
}

TEST(cleanrun_a_drive_that_went_back_to_forever_makes_no_request_either) {
    Rig r("cleanrun_back_to_forever", 1, 30);
    CHECK(r.d(0).retention().ok());
    r.files(0, 1);
    r.syncAll();
    r.advance(10 * kDay);
    CHECK(writePolicy(r.mem, nullptr, dev9(), kForeverDays).ok());
    r.advance(10 * kDay);
    CHECK(r.d(0).refreshPolicy(0, 0).ok());   // (the runner's read)
    CHECK(r.d(0).refreshPolicy(10, 0).ok());
    CountingStore &c = *r.pcs[0].store;
    const int before = c.total();
    CHECK(r.d(0).runCleanup().ok());
    CHECK_EQ(c.total() - before, 0);
}

TEST(cleanrun_runs_at_most_every_six_hours_of_the_suspend_inclusive_clock) {
    Rig r("cleanrun_cadence", 1, 30);
    r.aged();
    CountingStore &c = *r.pcs[0].store;
    int before = c.total();
    CHECK(r.d(0).runCleanup().ok());
    const int first = c.total() - before;
    CHECK(first > 0);                 // the first run reads the drive
    CHECK_EQ(r.count("gc/intent/"), size_t(1));
    // Five hours and fifty-nine minutes later: nothing.
    r.mono += 6 * kHour * 1000 - 60000;
    before = c.total();
    CHECK(r.d(0).runCleanup().ok());
    CHECK_EQ(c.total() - before, 0);
    // A suspend: the computer sleeps for nine days; the clock that counts sleep (the one the device is given) jumps, and the next call
    // runs at once. The service's time moved too.
    r.svc += 9 * kDay;
    r.mono += 9 * kDay * 1000;
    before = c.total();
    CHECK(r.d(0).runCleanup().ok());
    CHECK(c.total() - before > 0);
    CHECK(r.count("trash/") > 0);     // the intent had waited, and the packs were moved
    // Six hours exactly is due again.
    const int64_t at = r.mono;
    r.mono = at + 6 * kHour * 1000 - 1;
    before = c.total();
    CHECK(r.d(0).runCleanup().ok());
    CHECK_EQ(c.total() - before, 0);
    r.mono = at + 6 * kHour * 1000;
    CHECK(r.d(0).runCleanup().ok());
    CHECK(c.total() - before > 0);
}

TEST(cleanrun_an_unchanged_drive_after_an_empty_plan_is_only_the_lists_and_nothing_is_read) {
    Rig r("cleanrun_idle", 1, 30);
    r.aged();
    // Move everything that is dead out of the way first, then sweep it, so that the next plan is empty.
    CHECK(r.d(0).runCleanup().ok());
    r.advance(8 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());   // the trash is old enough on both clocks only after it was seen once: this run sees it
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());   // ... this one empties it
    CHECK_EQ(r.count("trash/"), size_t(0));
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());   // an empty plan: the mark is written
    CHECK(fs::exists(r.pcs[0].state / "cleanup-idle"));
    CountingStore &c = *r.pcs[0].store;
    r.advance(7 * kHour);
    const auto before = c.counts();
    c.asked.clear();
    CHECK(r.d(0).runCleanup().ok());
    const auto d = c.counts() - before;
    // journal/, packs/ and policy/: a list and the empty page that ends it each. Nothing else.
    CHECK_EQ(d.total(), uint64_t(6));
    CHECK_EQ(d.list, uint64_t(6));
    CHECK_EQ(d.get + d.range + d.head + d.put + d.del, uint64_t(0));
    CHECK(c.asked.empty());
    CHECK(r.d(0).cleanupReport(true).value.lastUnchanged);
    // A change to the drive (a new pack) ends the skip: the next run reads.
    writeFile(r.pcs[0].root / "new.bin", randomBytes(5, 5000));
    CHECK(r.d(0).sync().ok());
    r.advance(7 * kHour);
    const auto before2 = c.counts();
    CHECK(r.d(0).runCleanup().ok());
    const auto d2 = c.counts() - before2;
    CHECK(d2.total() > uint64_t(6));
    CHECK(d2.get + d2.range > uint64_t(0));
}

TEST(cleanrun_the_idle_mark_is_not_trusted_past_a_day) {
    Rig r("cleanrun_idle_old", 1, 30);
    r.aged();
    CHECK(r.d(0).runCleanup().ok());
    r.advance(8 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    r.advance(40 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    r.advance(40 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(fs::exists(r.pcs[0].state / "cleanup-idle"));
    CountingStore &c = *r.pcs[0].store;
    r.advance(25 * kHour);   // (a day: the plan can change by time alone)
    const auto before = c.counts();
    CHECK(r.d(0).runCleanup().ok());
    CHECK((c.counts() - before).total() > uint64_t(6));
}

TEST(cleanrun_the_pack_index_cache_hits_and_a_changed_last_modified_is_read_again) {
    Rig r("cleanrun_cache", 1, 30);
    r.aged();
    const std::string path = (r.pcs[0].state / "cache" / "clean-packs").string();
    std::error_code ec;
    fs::remove(path, ec);
    GatherOptions go;
    go.self = r.d(0).id();
    go.localNow = r.svc;
    go.listAfterWriteProven = true;
    PackIndexCache cache(path);
    go.packCache = &cache;
    CountingStore c(r.mem);
    auto first = gatherPlanInput(c, nullptr, go);
    CHECK(first.ok());
    const size_t packs = first.value.packs.size();
    CHECK(packs > 2);
    CHECK_EQ(cache.hits(), uint64_t(0));
    CHECK_EQ(cache.misses(), uint64_t(packs));
    const int rangesFirst = c.ranges;
    CHECK(rangesFirst >= int(packs));   // every index read, and the journals
    CHECK(fs::exists(path));
    // A second gather, with the cache read back from its file: every pack hits, and no index is read.
    PackIndexCache again(path);
    go.packCache = &again;
    c.ranges = 0;
    auto second = gatherPlanInput(c, nullptr, go);
    CHECK(second.ok());
    CHECK_EQ(again.hits(), uint64_t(packs));
    CHECK_EQ(again.misses(), uint64_t(0));
    CHECK(c.ranges <= rangesFirst - int(packs));
    CHECK_EQ(second.value.packs.size(), packs);
    for (size_t i = 0; i < packs; ++i) {
        CHECK(second.value.packs[i].indexReadable);
        CHECK(second.value.packs[i].pieces == first.value.packs[i].pieces);
    }
    // One pack put again (a new LastModified): only it is read again.
    const std::string key = first.value.packs[0].key;
    const Bytes bytes = r.mem.objects[key];
    r.svc += 5;
    CHECK(r.mem.put(key, bytes).ok());
    PackIndexCache third(path);
    go.packCache = &third;
    auto got = gatherPlanInput(c, nullptr, go);
    CHECK(got.ok());
    CHECK_EQ(third.hits(), uint64_t(packs - 1));
    CHECK_EQ(third.misses(), uint64_t(1));
    // A damaged cache file is an empty cache, never a wrong one.
    {
        Bytes raw = readFile(path);
        raw[raw.size() / 2] ^= 0x40;
        std::ofstream o(path, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(raw.data()), std::streamsize(raw.size()));
    }
    PackIndexCache damaged(path);
    CHECK_EQ(damaged.bytesKept(), uint64_t(0));
    // The size cap: nothing past it is kept.
    PackIndexCache tiny((r.base / "tiny").string(), 200);
    go.packCache = &tiny;
    CHECK(gatherPlanInput(c, nullptr, go).ok());
    CHECK(tiny.bytesKept() <= 200);
}

TEST(cleanrun_a_stop_during_a_run_leaves_every_pack_in_a_place_and_the_next_run_goes_on) {
    Rig r("cleanrun_stop", 1, 30);
    r.aged();
    CHECK(r.d(0).runCleanup().ok());   // the intent
    r.advance(8 * kDay);
    const size_t packsBefore = r.count("packs/");
    bool asked = false;
    r.mem.onCopy = [&] {
        if (asked) return;
        asked = true;
        r.d(0).requestPause();   // the runner's stop reaches the device like this
    };
    CHECK(r.d(0).runCleanup().ok());
    CHECK(asked);
    // Stopped after the first copy: it is in trash/, the pack is still in packs/ (the removal did not come), nothing else was touched.
    CHECK_EQ(r.count("trash/"), size_t(1));
    CHECK_EQ(r.count("packs/"), packsBefore);
    // Stopped: the run did not count as done, so it goes on at once. The pause flag is not left set (runCleanup clears what it found set).
    CHECK(!r.d(0).pauseRequested());
    r.mem.onCopy = nullptr;
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.count("packs/") < packsBefore);
    CHECK(r.count("trash/") > 1);
    // Nothing a version needs was lost: a new computer reads the current files back.
    Rig::Pc fresh;
    fresh.root = r.base / "fresh" / "folder";
    fresh.state = r.base / "fresh" / "state";
    fs::create_directories(fresh.root);
    Device::Options o;
    o.displayName = "fresh";
    o.reserveBytes = 1 << 20;
    Device nd(r.mem, fresh.root, fresh.state, o);
    CHECK(nd.sync().ok());
    for (int f = 0; f < kFiles; ++f) CHECK(readFile(fresh.root / ("f" + std::to_string(f) + ".bin")) == randomBytes(2000 + uint64_t(f), 6000));
}

TEST(cleanrun_the_report_has_the_last_run_its_counts_and_a_policy_wait) {
    Rig r("cleanrun_report", 1, 30);
    r.aged();
    auto rep0 = r.d(0).cleanupReport(true);
    CHECK(rep0.ok());
    CHECK_EQ(rep0.value.lastRunAt, int64_t(0));   // never run
    CHECK(rep0.value.planPacks > 0);
    // A policy written a few hours ago: the mover waits, and the report says so.
    CHECK(writePolicy(r.mem, nullptr, dev9(), 30).ok());
    r.advance(2 * kHour);
    CHECK(r.d(0).refreshPolicy(0, 0).ok());
    CHECK(r.d(0).refreshPolicy(10, 0).ok());
    CHECK(r.d(0).runCleanup().ok());
    auto rep = r.d(0).cleanupReport(true);
    CHECK(rep.ok());
    CHECK(rep.value.lastRunAt != 0);
    CHECK(rep.value.lastPolicyWait);
    CHECK(!rep.value.lastRefused);
    CHECK_EQ(r.count("gc/intent/"), size_t(0));
    // A day later the wait is over: an intent; then the seven days, and the removal is counted.
    r.advance(25 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK_EQ(r.count("gc/intent/"), size_t(1));
    CHECK(!r.d(0).cleanupReport(true).value.lastPolicyWait);
    r.advance(8 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    rep = r.d(0).cleanupReport(true);
    CHECK(rep.value.lastMoved > 0);
    CHECK_EQ(rep.value.lastMoved, r.count("trash/"));
    CHECK_EQ(rep.value.lastEmptied, size_t(0));
    // Fifteen days on (the trash was seen by the run that moved the packs): emptied, counted.
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    rep = r.d(0).cleanupReport(true);
    CHECK(rep.value.lastEmptied > 0);
    CHECK_EQ(r.count("trash/"), size_t(0));
}

TEST(cleanrun_a_refusal_reaches_the_report) {
    Rig r("cleanrun_refusal", 2, 30);
    r.aged();
    // A computer that has not stamped (its journal is damaged beyond reading): the plan is refused and the run says why.
    std::string damaged;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 8, "journal/") == 0 && kv.first.find(toHex(r.d(1).id())) != std::string::npos) damaged = kv.first;
    CHECK(!damaged.empty());
    r.mem.objects[damaged] = randomBytes(3, 200);
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    auto rep = r.d(0).cleanupReport(true);
    CHECK(rep.ok());
    CHECK(rep.value.refused);
    CHECK(rep.value.lastRefused);
    CHECK_EQ(int(rep.value.lastRefusal.why), int(rep.value.refusal.why));
    CHECK_EQ(r.count("gc/intent/"), size_t(0));
}

TEST(cleanrun_two_computers_that_both_clean_one_drive_lose_nothing) {
    Rig r("cleanrun_two", 2, 30);
    r.aged();
    // Both write an intent (each its own), both wait, both move.
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(1).runCleanup().ok());
    CHECK_EQ(r.count("gc/intent/"), size_t(2));
    r.advance(8 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(1).runCleanup().ok());
    CHECK(r.count("trash/") > 0);
    // The packs of the first versions are gone from packs/ and are in trash/ (one copy for each computer that moved one).
    std::set<std::string> inTrash;
    for (const std::string &k : r.keys("trash/")) inTrash.insert(k.substr(0, k.find('.')));
    CHECK(!inTrash.empty());
    for (const std::string &t : inTrash) CHECK_EQ(r.mem.objects.count("packs/" + t.substr(6)), size_t(0));
    // Nothing a head needs was lost: each computer still has its files, and a new computer reads the same.
    r.syncAll();
    for (int f = 0; f < kFiles; ++f) {
        const Bytes want = randomBytes(2000 + uint64_t(f), 6000);
        CHECK(readFile(r.pcs[0].root / ("f" + std::to_string(f) + ".bin")) == want);
        CHECK(readFile(r.pcs[1].root / ("f" + std::to_string(f) + ".bin")) == want);
    }
    Rig::Pc fresh;
    fresh.root = r.base / "fresh" / "folder";
    fresh.state = r.base / "fresh" / "state";
    fs::create_directories(fresh.root);
    Device::Options o;
    o.displayName = "fresh";
    o.reserveBytes = 1 << 20;
    Device nd(r.mem, fresh.root, fresh.state, o);
    CHECK(nd.sync().ok());
    for (int f = 0; f < kFiles; ++f) CHECK(readFile(fresh.root / ("f" + std::to_string(f) + ".bin")) == randomBytes(2000 + uint64_t(f), 6000));
    // Both sweep, later: the trash empties and the drive is still whole.
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(1).runCleanup().ok());
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(1).runCleanup().ok());
    CHECK_EQ(r.count("trash/"), size_t(0));
    fs::create_directories(r.base / "fresh2" / "folder");
    Device again(r.mem, r.base / "fresh2" / "folder", r.base / "fresh2" / "state", o);
    CHECK(again.sync().ok());
    for (int f = 0; f < kFiles; ++f) CHECK(readFile(r.base / "fresh2" / "folder" / ("f" + std::to_string(f) + ".bin")) == randomBytes(2000 + uint64_t(f), 6000));
}

// ---- the review's musts

TEST(cleanrun_a_cache_hit_still_reads_the_trailer_and_a_trailer_that_differs_is_a_miss) {
    Rig r("cleanrun_cache_trailer", 1, 30);
    r.aged();
    GatherOptions go;
    go.self = r.d(0).id();
    go.localNow = r.svc;
    go.listAfterWriteProven = true;
    PackIndexCache cache((r.base / "cache-trailer").string());
    go.packCache = &cache;
    auto first = gatherPlanInput(r.mem, nullptr, go);
    CHECK(first.ok());
    const size_t packs = first.value.packs.size();
    CHECK(packs > 2);
    // A pack whose trailer is damaged in place (same key, same size, same LastModified): the entry matches by key, time and size, and
    // only the trailer shows it. It must not be taken from the cache.
    const std::string key = first.value.packs[0].key;
    r.mem.objects[key][r.mem.objects[key].size() - 1] ^= 0x55;   // the last byte of the magic
    PackIndexCache again((r.base / "cache-trailer").string());
    go.packCache = &again;
    auto second = gatherPlanInput(r.mem, nullptr, go);
    CHECK(second.ok());
    CHECK_EQ(second.value.packs.size(), packs);
    CHECK(!second.value.packs[0].indexReadable);
    CHECK_EQ(again.hits(), uint64_t(packs - 1));
    for (size_t i = 1; i < packs; ++i) CHECK(second.value.packs[i].indexReadable);
    // An entry that says the index lies elsewhere, or whose pieces were changed after they were kept, is a miss too.
    const auto &pk = first.value.packs[1];
    PackIndexCache hand;
    PackIndexCache::Pieces got;
    hand.add(pk.key, pk.modified, pk.bytes, 100, 200, pk.pieces);
    CHECK(hand.lookup(pk.key, pk.modified, pk.bytes, 100, 200, got));
    CHECK(got == pk.pieces);
    CHECK(!hand.lookup(pk.key, pk.modified, pk.bytes, 101, 200, got));
    CHECK(!hand.lookup(pk.key, pk.modified, pk.bytes, 100, 201, got));
}

TEST(cleanrun_a_failure_is_tried_again_after_1_2_4_minutes_up_to_the_interval) {
    Rig r("cleanrun_backoff", 1, 30);
    r.aged();
    CountingStore &c = *r.pcs[0].store;
    r.mem.failLists = true;
    auto ran = [&] {
        const int before = c.total();
        (void)r.d(0).runCleanup();
        return c.total() > before;
    };
    CHECK(ran());
    CHECK_EQ(r.d(0).cleanupRetries(), 1);
    for (int wait : {1, 2, 4, 8}) {   // minutes
        r.advance(wait * 60 - 1);
        CHECK(!ran());
        r.advance(1);
        CHECK(ran());
    }
    CHECK_EQ(r.d(0).cleanupRetries(), 5);
    // Never longer than the interval between runs.
    for (int i = 0; i < 12; ++i) {
        r.advance(6 * kHour);
        CHECK(ran());
    }
    // The bucket answers again: a run, and the count starts over.
    r.mem.failLists = false;
    r.advance(6 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK_EQ(r.d(0).cleanupRetries(), 0);
}

TEST(cleanrun_a_stop_ends_the_idle_lists_the_gather_and_the_sweep_at_once) {
    // The idle precheck: a stop asked during the listing of packs/ means policy/ is not listed.
    {
        Rig r("cleanrun_stop_idle", 1, 30);
        r.aged();
        int policyLists = 0;
        bool asked = false;
        r.mem.onList = [&](const std::string &prefix) {
            if (prefix == "packs/" && !asked) { asked = true; r.d(0).requestPause(); }
            if (prefix == "policy/" && asked) ++policyLists;
        };
        CHECK(r.d(0).runCleanup().ok());
        CHECK(asked);
        CHECK_EQ(policyLists, 0);
        CHECK(!r.d(0).pauseRequested());
        r.mem.onList = nullptr;
        r.advance(1);
        CHECK(r.d(0).runCleanup().ok());   // went on at once
        CHECK_EQ(r.count("gc/intent/"), size_t(1));
    }
    // The gather: a stop asked at the first pack's tail means no other pack is read.
    {
        Rig r("cleanrun_stop_gather", 1, 30);
        r.aged();
        int tails = 0;
        bool asked = false;
        r.mem.onTail = [&] {
            ++tails;
            if (!asked) { asked = true; r.d(0).requestPause(); }
        };
        CHECK(r.d(0).runCleanup().ok());
        CHECK(asked);
        CHECK(tails <= 1);
        CHECK_EQ(r.count("gc/intent/"), size_t(0));
    }
    // gatherPlanInput itself: a stop that is already asked ends it with Paused before anything is read.
    {
        Rig r("cleanrun_stop_unit", 1, 30);
        r.aged();
        GatherOptions go;
        go.self = r.d(0).id();
        go.localNow = r.svc;
        go.listAfterWriteProven = true;
        int asked = 0;
        go.stop = [&] { return ++asked > 3; };
        CountingStore c(r.mem);
        auto got = gatherPlanInput(c, nullptr, go);
        CHECK(!got.ok());
        CHECK_EQ(int(got.status.code), int(Status::Paused));
        CHECK_EQ(c.tails, 0);
    }
}

TEST(cleanrun_the_pause_flag_is_left_as_found_so_the_next_pass_is_not_wasted) {
    Rig r("cleanrun_pause_flag", 1, 30);
    r.aged();
    CHECK(r.d(0).runCleanup().ok());
    r.advance(8 * kDay);
    r.mem.onCopy = [&] { r.d(0).requestPause(); };
    CHECK(r.d(0).runCleanup().ok());
    r.mem.onCopy = nullptr;
    CHECK(!r.d(0).pauseRequested());
    writeFile(r.pcs[0].root / "after.bin", randomBytes(31, 4000));
    auto sum = r.d(0).sync();
    CHECK(sum.ok());
    CHECK(!sum.value.published.paused);   // a stale flag would have stopped this pass before it began
    // A flag that was set before the call is not this call's to clear.
    r.d(0).requestPause();
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(0).pauseRequested());
    r.d(0).clearPause();
}

TEST(cleanrun_the_last_run_is_kept_across_restarts_and_a_look_that_finds_no_change_is_not_a_run) {
    Rig r("cleanrun_last_kept", 1, 30);
    r.aged();
    CHECK(r.d(0).runCleanup().ok());
    r.advance(8 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    auto rep = r.d(0).cleanupReport(true);
    CHECK(rep.value.lastMoved > 0);
    CHECK(rep.value.lastOutcome == Device::CleanupReport::LastRun::Done);
    const int64_t at = rep.value.lastRunAt;
    const size_t moved = rep.value.lastMoved;
    // A new Device on the same state folder (the program started again) reports the same run.
    {
        Device::Options o;
        o.displayName = "pc0";
        Device again(r.mem, r.pcs[0].root, r.pcs[0].state, o);
        again.hooks.clock = [&] { return r.svc * 1000; };
        auto got = again.cleanupReport(true);
        CHECK(got.ok());
        CHECK_EQ(got.value.lastRunAt, at);
        CHECK_EQ(got.value.lastMoved, moved);
        CHECK(got.value.lastOutcome == Device::CleanupReport::LastRun::Done);
    }
    // To an empty plan, then a look that finds nothing changed: the run's numbers stay, only "checked at" moves.
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    r.advance(15 * kDay);
    CHECK(r.d(0).runCleanup().ok());
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());   // the empty plan: the mark
    const auto idle = r.d(0).cleanupReport(true).value;
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());   // the look
    const auto look = r.d(0).cleanupReport(true).value;
    CHECK(look.lastUnchanged);
    CHECK_EQ(look.lastRunAt, idle.lastRunAt);
    CHECK(look.lastRunAt > 0);
    CHECK(look.lastCheckedAt > idle.lastCheckedAt);
    CHECK_EQ(look.lastEmptied, idle.lastEmptied);
    CHECK(look.lastOutcome == Device::CleanupReport::LastRun::Done);
}

TEST(cleanrun_a_failed_waiting_or_refused_run_says_which_it_was) {
    using LR = Device::CleanupReport::LastRun;
    {   // waiting: an intent was written and the days have not passed
        Rig r("cleanrun_outcome_waiting", 1, 30);
        r.aged();
        CHECK(r.d(0).runCleanup().ok());
        r.advance(7 * kHour);
        CHECK(r.d(0).runCleanup().ok());
        CHECK(r.d(0).cleanupReport(true).value.lastOutcome == LR::Waiting);
    }
    {   // failed
        Rig r("cleanrun_outcome_failed", 1, 30);
        r.aged();
        r.mem.failLists = true;
        CHECK(!r.d(0).runCleanup().ok());
        auto rep = r.d(0).cleanupReport(true);
        r.mem.failLists = false;
        rep = r.d(0).cleanupReport(true);
        CHECK(rep.value.lastOutcome == LR::Failed);
        CHECK(rep.value.lastRunAt != 0);
    }
}

TEST(cleanrun_the_report_reads_the_pack_cache) {
    Rig r("cleanrun_report_cache", 1, 30);
    r.aged();
    CountingStore &c = *r.pcs[0].store;
    const size_t packs = r.count("packs/");
    CHECK(packs > 2);
    c.ranges = 0;
    CHECK(r.d(0).cleanupReport(true).ok());   // reads every index, and keeps them
    const int first = c.ranges;
    CHECK(first >= int(packs));
    CHECK(fs::exists(r.pcs[0].state / "cache" / "clean-packs"));
    c.ranges = 0;
    CHECK(r.d(0).cleanupReport(true).ok());
    CHECK(c.ranges <= first - int(packs));   // no pack's index again
}

TEST(cleanrun_the_bucket_tests_result_is_kept_across_restarts_and_set_from_another_thread) {
    Rig r("cleanrun_proven", 1, 30);
    r.aged();
    r.d(0).setListAfterWriteProven(false);
    CHECK(!r.d(0).cleanupReport().value.listProven);
    {
        Device::Options o;
        o.displayName = "pc0";
        Device nd(r.mem, r.pcs[0].root, r.pcs[0].state, o);
        CHECK(!nd.cleanupReport().value.listProven);
        std::thread t([&] { nd.setListAfterWriteProven(true); });   // (the app's thread)
        t.join();
        CHECK(nd.cleanupReport().value.listProven);
    }
    Device::Options o;
    o.displayName = "pc0";
    Device later(r.mem, r.pcs[0].root, r.pcs[0].state, o);
    CHECK(later.cleanupReport().value.listProven);   // kept
    CHECK(saveListAfterWriteProven(r.pcs[0].state, false));
    Device off(r.mem, r.pcs[0].root, r.pcs[0].state, o);
    CHECK(!off.cleanupReport().value.listProven);
}

// ---- E4c: a drive with no saved list-after-write answer gets one without setup

namespace {
size_t testObjects(Rig &r) { return r.count("jeffdrive-test-"); }
}  // namespace

TEST(cleanrun_a_drive_with_no_answer_and_a_shorter_retention_gets_one_once_and_it_is_kept) {
    Rig r("cleanrun_probe_once", 1, 30, false);
    r.files(0, 1);
    r.syncAll();
    CHECK(r.d(0).retention().ok());
    CHECK(!r.d(0).listAfterWriteAnswered());
    CHECK(!fs::exists(r.pcs[0].state / "list-proven"));
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(0).listAfterWriteAnswered());
    CHECK(r.d(0).cleanupReport().value.listProven);
    CHECK(fs::exists(r.pcs[0].state / "list-proven"));
    CHECK_EQ(testObjects(r), size_t(0));   // removed again, where it was written
    // once: no further test objects are written
    CountingStore &c = *r.pcs[0].store;
    const int puts = c.puts;
    for (int i = 0; i < 3; ++i) {
        r.advance(7 * kHour);
        CHECK(r.d(0).runCleanup().ok());
    }
    CHECK_EQ(int(c.puts), puts);
    Device::Options o;
    o.displayName = "pc0";
    Device later(r.mem, r.pcs[0].root, r.pcs[0].state, o);   // kept across a restart
    CHECK(later.listAfterWriteAnswered());
    CHECK(later.cleanupReport().value.listProven);
}

TEST(cleanrun_a_retention_chosen_later_triggers_the_probe_even_while_it_waits_its_days) {
    Rig r("cleanrun_probe_chosen", 1, 0, false);
    r.files(0, 1);
    r.syncAll();
    CHECK(r.d(0).retention().ok());
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(!r.d(0).listAfterWriteAnswered());   // no policy: nothing asked
    CHECK(r.d(0).setRetention(30, kForeverDays).ok());   // (it takes effect in 7 days)
    CHECK(r.d(0).retention().ok());   // (the app reads it back at once)
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(0).listAfterWriteAnswered());
    CHECK(r.d(0).cleanupReport().value.listProven);
}

TEST(cleanrun_with_retention_forever_the_probe_makes_no_request) {
    for (uint64_t days : {uint64_t(0), kForeverDays}) {
        Rig r("cleanrun_probe_forever_" + std::to_string(days == 0 ? 0 : 1), 1, days, false);
        CHECK(r.d(0).retention().ok());
        r.files(0, 1);
        r.syncAll();
        CountingStore &c = *r.pcs[0].store;
        const int before = c.total();
        for (int i = 0; i < 4; ++i) {
            r.advance(7 * kHour);
            CHECK(r.d(0).runCleanup().ok());
            CHECK(r.d(0).probeListIfNeeded().ok());
        }
        CHECK_EQ(c.total() - before, 0);
        CHECK(!r.d(0).listAfterWriteAnswered());
        CHECK(!fs::exists(r.pcs[0].state / "list-proven"));
    }
}

TEST(cleanrun_a_probe_that_fails_on_the_network_saves_nothing_and_backs_off_1_2_4_minutes) {
    Rig r("cleanrun_probe_backoff", 1, 30, false);
    r.files(0, 1);
    r.syncAll();
    CHECK(r.d(0).retention().ok());
    CountingStore &c = *r.pcs[0].store;
    r.mem.failPlainLists = true;
    auto ran = [&] {
        const int before = c.puts;
        CHECK(r.d(0).probeListIfNeeded().ok());
        return c.puts > before;
    };
    CHECK(ran());
    for (int wait : {1, 2, 4, 8}) {   // minutes
        r.advance(wait * 60 - 1);
        CHECK(!ran());
        r.advance(1);
        CHECK(ran());
    }
    for (int i = 0; i < 12; ++i) {   // never longer than 6 hours
        r.advance(6 * kHour);
        CHECK(ran());
    }
    CHECK(!r.d(0).listAfterWriteAnswered());   // a network error is never an answer
    CHECK(!fs::exists(r.pcs[0].state / "list-proven"));
    r.mem.failPlainLists = false;
    r.advance(6 * kHour);
    CHECK(ran());
    CHECK(r.d(0).listAfterWriteAnswered());
    CHECK(r.d(0).cleanupReport().value.listProven);
    CHECK_EQ(testObjects(r), size_t(0));
}

TEST(cleanrun_a_listing_that_lagged_is_saved_as_not_proven_and_not_tried_again) {
    Rig r("cleanrun_probe_lagged", 1, 30, false);
    r.files(0, 1);
    r.syncAll();
    CHECK(r.d(0).retention().ok());
    r.mem.lagPlainLists = true;
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    CHECK(r.d(0).listAfterWriteAnswered());
    auto rep = r.d(0).cleanupReport();
    CHECK(!rep.value.listProven);
    CHECK(rep.value.listAnswered);
    CHECK(fs::exists(r.pcs[0].state / "list-proven"));
    CHECK_EQ(testObjects(r), size_t(0));
    CountingStore &c = *r.pcs[0].store;
    const int puts = c.puts;
    r.mem.lagPlainLists = false;
    for (int i = 0; i < 3; ++i) {
        r.advance(7 * kHour);
        CHECK(r.d(0).runCleanup().ok());
    }
    CHECK_EQ(int(c.puts), puts);
    CHECK(!r.d(0).cleanupReport().value.listProven);
}

TEST(cleanrun_the_refusal_sentence_is_kept_across_restarts) {
    Rig r("cleanrun_refusal_reason", 2, 30);
    r.aged();
    std::string damaged;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 8, "journal/") == 0 && kv.first.find(toHex(r.d(1).id())) != std::string::npos) damaged = kv.first;
    CHECK(!damaged.empty());
    r.mem.objects[damaged] = randomBytes(3, 200);
    r.advance(7 * kHour);
    CHECK(r.d(0).runCleanup().ok());
    const std::string said = r.d(0).cleanupReport(true).value.refusal.reason;
    CHECK(!said.empty());
    CHECK_EQ(r.d(0).cleanupReport(true).value.lastRefusal.reason, said);
    Device::Options o;
    o.displayName = "pc0";
    Device later(r.mem, r.pcs[0].root, r.pcs[0].state, o);
    r.mem.objects.erase(damaged);   // (the plan is not refused any more: only the kept sentence is left)
    CHECK_EQ(later.cleanupReport(true).value.lastRefusal.reason, said);
}
