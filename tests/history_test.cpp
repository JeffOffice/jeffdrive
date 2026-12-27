// Version history, deleted files, restore to a day: engine/history.h.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <atomic>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include "asidename.h"
#include "check.h"
#include "device.h"
#include "history.h"
#include "memstore.h"
#include "platform.h"
#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

constexpr int64_t kDay = 24ll * 3600 * 1000;
constexpr int64_t kStart = 1900000000000ll;

Bytes bytesOf(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (auto &x : b) x = uint8_t(g());
    return b;
}

Bytes slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void put(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(24) + std::chrono::seconds(++counter));
}

// A store that cannot be reached for one pack, while `downKey` is set (a lost connection: the pack is not gone).
class PackFlakyStore : public jd::ObjectStore {
public:
    explicit PackFlakyStore(jd::ObjectStore &inner) : inner_(inner) {}
    std::string downKey;
    std::atomic<int> lists{0};                  // list() calls
    std::mutex askedMutex;
    std::map<std::string, int> existsAsked;     // exists() calls by key
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_.put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return inner_.putIfAbsent(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { return down(k) ? bad<jd::Bytes>() : inner_.get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return down(k) ? bad<jd::Bytes>() : inner_.getRange(k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return down(k) ? bad<jd::Tail>() : inner_.getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override {
        { std::lock_guard<std::mutex> g(askedMutex); ++existsAsked[k]; }
        return down(k) ? bad<bool>() : inner_.exists(k);
    }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { ++lists; return inner_.list(p, a, n); }
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override { ++lists; return inner_.listTimed(p, a, n); }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    jd::Status remove(const std::string &k) override { return inner_.remove(k); }
    jd::Result<int64_t> serviceTime() override { return inner_.serviceTime(); }

private:
    bool down(const std::string &k) const { return !downKey.empty() && k == downKey; }
    template <class T> static jd::Result<T> bad() {
        jd::Result<T> r;
        r.status = jd::Status::error(jd::Status::Unavailable, "no connection");
        return r;
    }
    jd::ObjectStore &inner_;
};

// One drive with two computers, A and B, and a clock the test moves.
struct Pair {
    fs::path base;
    MemStore mem;
    PackFlakyStore flaky{mem};
    int64_t now = kStart;
    struct Comp {
        fs::path root, state;
        std::unique_ptr<Device> dev;
    } c[2];
    explicit Pair(const std::string &name) {
        base = fs::path(JD_TEST_TMP) / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        mem.modifiedClock = [this] { return now / 1000; };   // the service's own time of each object: the test clock's, in seconds
        for (int i = 0; i < 2; ++i) {
            c[i].root = base / (i ? "b-folder" : "a-folder");
            c[i].state = base / (i ? "b-state" : "a-state");
            fs::create_directories(c[i].root);
            start(i);
        }
    }
    ~Pair() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    void start(int i) {
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = i ? "Desktop" : "Laptop";
        o.packTarget = 64 * 1024;
        c[i].dev.reset(new Device(flaky, c[i].root, c[i].state, o));
        c[i].dev->hooks.clock = [this]() { return now; };
    }
    Device &dev(int i) { return *c[i].dev; }
    const fs::path &root(int i) const { return c[i].root; }
    void tick(int64_t ms = 1000) { now += ms; }
    void sync(int i) { CHECK(dev(i).sync().ok()); }
    void both() { sync(0); sync(1); sync(0); sync(1); }
};

std::vector<VersionInfo> allVersions(History &h, const std::string &path) {
    auto r = h.versions(path, 0, 1000);
    CHECK(r.ok());
    return r.value.items;
}

std::set<std::string> leftovers(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->path().filename().string().compare(0, 4, ".jd-") == 0) out.insert(it->path().filename().string());
    return out;
}

// Regular files under `root` (not the engine's own) other than `except` that hold exactly these bytes.
size_t copiesOf(const fs::path &root, const Bytes &b, const std::string &except) {
    size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        if (!it->is_regular_file()) continue;
        const std::string name = fs::relative(it->path(), root).generic_string();
        if (name == except || it->path().filename().string().compare(0, 4, ".jd-") == 0) continue;
        if (slurp(it->path()) == b) ++n;
    }
    return n;
}

// Two versions of f.txt synced to both computers; computer B then holds `mine`, not yet published.
struct KeptRig {
    Pair p;
    Bytes v1, v2, mine;
    VersionId first;
    explicit KeptRig(const std::string &name, size_t mineSize = 9200) : p(name) {
        v1 = bytesOf(300, 9000);
        v2 = bytesOf(301, 9100);
        mine = bytesOf(302, mineSize);
        put(p.root(0) / "f.txt", v1);
        p.sync(0);
        p.tick();
        put(p.root(0) / "f.txt", v2);
        p.both();
        History h(p.dev(1));
        auto v = allVersions(h, "f.txt");
        CHECK_EQ(v.size(), size_t(2));
        if (v.size() == 2) first = v[1].id;
        put(p.root(1) / "f.txt", mine);
    }
};

// The packs that hold a piece of the version of `path` that computer A has now.
std::set<std::string> packsHolding(Pair &p, const std::string &path) {
    std::set<std::string> keys;
    PieceIndex idx;
    CHECK(idx.rebuild(p.mem).ok());
    PieceLocation loc;
    for (const RecipePiece &rp : p.dev(0).knownDriveState().files.at(path).recipe().pieces)
        if (idx.find(rp.fp, loc)) keys.insert(loc.packKey);
    return keys;
}

void dropPacks(Pair &p, const std::set<std::string> &keys) {
    for (const std::string &k : keys) p.mem.objects.erase(k);
}

// f.txt with two versions, both synced to both computers; the packs of each are known, so a test can lose one.
struct SafeRig {
    Pair p;
    Bytes v1, v2;
    std::set<std::string> packs1, packs2;
    std::vector<VersionInfo> v;
    explicit SafeRig(const std::string &name) : p(name) {
        v1 = bytesOf(310, 9000);
        v2 = bytesOf(311, 9100);
        put(p.root(0) / "f.txt", v1);
        p.sync(0);
        packs1 = packsHolding(p, "f.txt");
        p.tick();
        put(p.root(0) / "f.txt", v2);
        p.both();
        packs2 = packsHolding(p, "f.txt");
        History h(p.dev(1));
        v = allVersions(h, "f.txt");
        CHECK_EQ(v.size(), size_t(2));
    }
};

// f.txt with a conflict copy on computer B: both computers changed it before either heard of the other. B holds the copy
// untouched since the sync. The copy's bytes are a version of f.txt, and the copy's own name has no version list of its own.
struct CopyRig {
    Pair p;
    Bytes c0, a, b;
    std::string copy;
    VersionId first;                   // f.txt's first version
    std::set<std::string> packsCopy, packsFirst;
    explicit CopyRig(const std::string &name) : p(name) {
        c0 = bytesOf(910, 9000);
        a = bytesOf(911, 9100);
        b = bytesOf(912, 9200);
        put(p.root(0) / "f.txt", c0);
        p.both();
        packsFirst = packsHolding(p, "f.txt");
        p.tick();
        put(p.root(0) / "f.txt", a);
        put(p.root(1) / "f.txt", b);
        p.sync(0);
        p.tick();
        p.both();
        for (auto it = fs::directory_iterator(p.root(1)); it != fs::directory_iterator(); ++it)
            if (it->path().filename().string().find("(changed on") != std::string::npos) copy = it->path().filename().string();
        CHECK(!copy.empty());
        History h(p.dev(1));
        auto v = allVersions(h, "f.txt");
        if (!v.empty()) first = v.back().id;
        packsCopy = packsHolding(p, copy);
        for (const std::string &k : packsFirst) packsCopy.erase(k);   // (the packs only the copy's bytes are in)
    }
    Bytes copyBytes() const { return slurp(p.root(1) / copy); }
};

}  // namespace

// ---- H1: versions of one path

TEST(history_lists_the_versions_of_a_path_newest_first) {
    Pair p("hist_versions");
    put(p.root(0) / "f.txt", bytesOf(1, 5000));
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
    p.sync(0);
    p.tick(5000);
    put(p.root(0) / "f.txt", bytesOf(2, 6000));
    p.sync(0);
    p.tick(5000);
    put(p.root(0) / "f.txt", bytesOf(3, 7000));
    p.sync(0);
    p.tick(5000);
    fs::remove(p.root(0) / "f.txt");
    p.sync(0);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(4));
    if (v.size() != 4) return;
    CHECK(v[0].isDelete);
    CHECK_EQ(v[1].size, uint64_t(7000));
    CHECK_EQ(v[2].size, uint64_t(6000));
    CHECK_EQ(v[3].size, uint64_t(5000));
    CHECK_EQ(v[3].computer, std::string("Laptop"));
    CHECK(v[3].timeMs < v[2].timeMs && v[2].timeMs < v[1].timeMs);
    for (const VersionInfo &x : v) {
        CHECK(!x.isCurrent);
        CHECK(x.available == Availability::Yes);
    }
    CHECK_EQ(v[3].replacedAtMs, v[2].timeMs);
    // A path nobody wrote has no versions.
    CHECK_EQ(allVersions(h, "nothing.txt").size(), size_t(0));
}

TEST(history_marks_the_current_version_and_pages_the_list) {
    Pair p("hist_paging");
    for (int i = 0; i < 7; ++i) {
        put(p.root(0) / "d/f.bin", bytesOf(10 + uint64_t(i), 3000 + size_t(i)));
        p.sync(0);
        p.tick();
    }
    p.both();
    History h(p.dev(1));
    auto page1 = h.versions("d/f.bin", 0, 3);
    auto page2 = h.versions("d/f.bin", 3, 3);
    auto page3 = h.versions("d/f.bin", 6, 3);
    CHECK(page1.ok() && page2.ok() && page3.ok());
    CHECK_EQ(page1.value.total, uint64_t(7));
    CHECK_EQ(page1.value.items.size(), size_t(3));
    CHECK_EQ(page2.value.items.size(), size_t(3));
    CHECK_EQ(page3.value.items.size(), size_t(1));
    CHECK(page1.value.items[0].isCurrent);
    CHECK(!page1.value.items[1].isCurrent);
    CHECK_EQ(page1.value.items[0].size, uint64_t(3006));
    CHECK_EQ(page3.value.items[0].size, uint64_t(3000));
    CHECK_EQ(page3.value.items[0].replacedAtMs, page2.value.items[2].timeMs);
}

TEST(history_queries_read_no_file_contents_and_say_what_they_cost) {
    Pair p("hist_cost");
    for (int i = 0; i < 6; ++i) {
        put(p.root(0) / ("f" + std::to_string(i) + ".bin"), bytesOf(20 + uint64_t(i), 20000));
        p.sync(0);
    }
    p.both();
    // A computer that starts from nothing but the journals: it has to read pack indexes to know what is there.
    p.c[1].dev.reset();
    fs::remove_all(p.c[1].state / "cache" / "packs");
    p.start(1);
    History h(p.dev(1));
    HistoryOptions o;
    o.packsExist = false;
    h.setOptions(o);
    auto first = h.versions("f2.bin", 0, 10);
    CHECK(first.ok());
    CHECK(first.value.items.size() == 1 && first.value.items[0].available == Availability::Yes);
    // Two requests per pack read (the trailer, then the index); no file bytes, so far fewer bytes than the file.
    CHECK(first.value.cost.requests > 0);
    CHECK(first.value.cost.requests % 2 == 0);
    CHECK(first.value.cost.bytesDownloaded < 20000);
    // Asked again: the indexes are known, so nothing is asked.
    auto again = h.versions("f2.bin", 0, 10);
    CHECK_EQ(again.value.cost.requests, uint64_t(0));
    // With "does the pack still exist", one request for each distinct pack, never more.
    o.packsExist = true;
    h.setOptions(o);
    auto checked = h.versions("f2.bin", 0, 10);
    CHECK(checked.value.cost.requests >= 1 && checked.value.cost.requests <= 3);
    CHECK_EQ(checked.value.cost.bytesDownloaded, uint64_t(0));
}

TEST(history_says_plainly_when_a_piece_is_gone) {
    Pair p("hist_gone");
    put(p.root(0) / "f.txt", bytesOf(31, 8000));
    p.sync(0);
    p.tick();
    put(p.root(0) / "f.txt", bytesOf(32, 8000));
    p.sync(0);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(2));
    // Take every pack that holds the first version's pieces out of the bucket (the second version's are in their own).
    auto lst = p.mem.list("packs/", "", 100);
    CHECK(lst.ok());
    for (const std::string &k : lst.value) p.mem.objects.erase(k);
    auto after = allVersions(h, "f.txt");
    CHECK_EQ(after.size(), size_t(2));
    for (const VersionInfo &x : after) {
        CHECK(x.available == Availability::No);
        CHECK(x.piecesMissing > 0);
    }
}

TEST(history_marks_versions_older_than_the_retention) {
    Pair p("hist_retention");
    put(p.root(0) / "f.txt", bytesOf(41, 4000));
    p.sync(0);
    p.tick(10 * kDay);
    put(p.root(0) / "f.txt", bytesOf(42, 4000));
    p.sync(0);
    p.tick(25 * kDay);   // the first version was replaced 25 days ago
    put(p.root(0) / "f.txt", bytesOf(43, 4000));
    p.sync(0);
    p.tick(10 * kDay);   // now: the first was replaced 35 days ago, the second 10
    HistoryOptions thirty;
    thirty.retentionMs = 30 * kDay;
    History h(p.dev(0), thirty);
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(3));
    if (v.size() != 3) return;
    CHECK(!v[0].mayNotBeAvailable && v[0].keptUntilMs == 0);             // the current one never ends
    CHECK(!v[1].mayNotBeAvailable && v[1].keptUntilMs == v[1].replacedAtMs + 30 * kDay);
    CHECK(v[2].mayNotBeAvailable && v[2].keptUntilMs == v[2].replacedAtMs + 30 * kDay);
    // Forever: nothing is marked. Seven days: both old ones are.
    HistoryOptions o;
    o.retentionMs = 0;
    h.setOptions(o);
    for (const VersionInfo &x : allVersions(h, "f.txt")) CHECK(!x.mayNotBeAvailable && x.keptUntilMs == 0);
    o.retentionMs = 7 * kDay;
    h.setOptions(o);
    auto w = allVersions(h, "f.txt");
    CHECK(w[1].mayNotBeAvailable && w[2].mayNotBeAvailable && !w[0].mayNotBeAvailable);
    // A mark is only a mark: the pieces really are still there, and a restore works.
    auto r = h.restoreVersion("f.txt", v[2].id);
    CHECK(r.result == RestoreResult::Restored);
}

// R3 / S5: "Kept until" counts from the SERVICE's LastModified of the journal object that replaced the version, not from the
// writer's clock; a History that was not told the drive's retention promises nothing.
TEST(history_kept_until_counts_from_the_service_time_of_the_replacing_object) {
    Pair p("hist_kept_service_time");
    put(p.root(0) / "f.txt", bytesOf(71, 4000));
    p.sync(0);
    p.tick(10 * kDay);
    put(p.root(0) / "f.txt", bytesOf(72, 4000));
    p.sync(0);
    p.tick(5 * kDay);
    HistoryOptions thirty;
    thirty.retentionMs = 30 * kDay;
    History h(p.dev(0), thirty);
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() != 2) return;
    CHECK(v[1].keptUntilMs == v[1].replacedAtMs + 30 * kDay);   // the clocks agree
    // the writer's clock was a year ahead of the service: the label follows the service
    for (const auto &kv : p.mem.objects)
        if (kv.first.compare(0, 8, kJournalPrefix) == 0) p.mem.setModified(kv.first, (p.now - 3 * kDay) / 1000);   // (every batch was stored "3 days ago")
    History h2(p.dev(0), thirty);
    auto w = allVersions(h2, "f.txt");
    CHECK_EQ(w.size(), size_t(2));
    if (w.size() != 2) return;
    CHECK_EQ(w[1].keptUntilMs, p.now - 3 * kDay + 30 * kDay);
    CHECK(!w[1].mayNotBeAvailable);
    // a store that lists no times: the writer's clock is the best there is
    p.mem.listsNoTimes = true;
    History h3(p.dev(0), thirty);
    auto x = allVersions(h3, "f.txt");
    CHECK_EQ(x.size(), size_t(2));
    if (x.size() == 2) CHECK_EQ(x[1].keptUntilMs, x[1].replacedAtMs + 30 * kDay);
    // a History nobody told: no promise at all
    History fresh(p.dev(0));
    for (const VersionInfo &y : allVersions(fresh, "f.txt")) CHECK(y.keptUntilMs == 0 && !y.mayNotBeAvailable);
    CHECK_EQ(HistoryOptions().retentionMs, int64_t(0));
}

// ---- H1: deleted files

TEST(history_lists_deleted_files_and_leaves_out_recreated_ones) {
    Pair p("hist_deleted");
    for (int i = 0; i < 5; ++i) put(p.root(0) / "docs" / ("n" + std::to_string(i) + ".txt"), bytesOf(50 + uint64_t(i), 1000 + size_t(i)));
    put(p.root(0) / "other.txt", bytesOf(60, 900));
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
    p.sync(0);
    p.tick(10000);
    for (int i = 0; i < 5; ++i) {
        fs::remove(p.root(0) / "docs" / ("n" + std::to_string(i) + ".txt"));
        p.sync(0);
        p.tick(10000);
    }
    fs::remove(p.root(0) / "other.txt");
    p.sync(0);
    // n4 comes back as a new file: not deleted any more.
    put(p.root(0) / "docs" / "n4.txt", bytesOf(70, 123));
    p.sync(0);
    p.both();
    History h(p.dev(1));
    auto all = h.deleted("", DeletedCursor(), 100);
    CHECK(all.ok());
    CHECK_EQ(all.value.total, uint64_t(5));
    CHECK_EQ(all.value.items.size(), size_t(5));
    if (all.value.items.size() != 5) return;
    CHECK_EQ(all.value.items[0].path, std::string("other.txt"));   // newest deletion first
    CHECK_EQ(all.value.items[1].path, std::string("docs/n3.txt"));
    CHECK_EQ(all.value.items[1].lastSize, uint64_t(1003));
    CHECK_EQ(all.value.items[1].computer, std::string("Laptop"));
    CHECK(all.value.items[0].deletedAtMs > all.value.items[1].deletedAtMs);
    // A folder box: only what was under it.
    auto docs = h.deleted("docs", DeletedCursor(), 100);
    CHECK_EQ(docs.value.total, uint64_t(4));
    // Pages: two at a time, every file once.
    std::vector<std::string> seen;
    DeletedCursor cur;
    for (int guard = 0; guard < 10; ++guard) {
        auto pg = h.deleted("", cur, 2);
        CHECK(pg.ok());
        for (const DeletedFile &f : pg.value.items) seen.push_back(f.path);
        CHECK(pg.value.items.size() <= 2);
        if (!pg.value.more) break;
        cur = pg.value.next;
    }
    CHECK_EQ(seen.size(), size_t(5));
    CHECK_EQ(std::set<std::string>(seen.begin(), seen.end()).size(), size_t(5));
}

// ---- H1: the drive at a moment

TEST(history_diff_as_of_lists_what_would_change) {
    Pair p("hist_diff");
    put(p.root(0) / "keep.txt", bytesOf(80, 1000));
    put(p.root(0) / "edit.txt", bytesOf(81, 2000));
    put(p.root(0) / "gone.txt", bytesOf(82, 3000));
    put(p.root(0) / "dir/deep.txt", bytesOf(83, 4000));
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "edit.txt", bytesOf(84, 2500));
    fs::remove(p.root(0) / "gone.txt");
    fs::remove(p.root(0) / "dir/deep.txt");
    put(p.root(0) / "new.txt", bytesOf(85, 700));
    p.sync(0);
    p.both();
    History h(p.dev(1));
    std::vector<DiffItem> items;
    auto r = h.diffAsOf(then, "", false, [&](const DiffItem &i) { items.push_back(i); return true; });
    CHECK(r.ok());
    CHECK_EQ(r.value.bringBackFiles, uint64_t(2));
    CHECK_EQ(r.value.bringBackBytes, uint64_t(7000));
    CHECK_EQ(r.value.goBackFiles, uint64_t(1));
    CHECK_EQ(r.value.goBackBytes, uint64_t(2000));
    CHECK_EQ(r.value.newerFiles, uint64_t(1));
    CHECK_EQ(r.value.newerBytes, uint64_t(700));
    CHECK_EQ(r.value.sameFiles, uint64_t(1));
    CHECK_EQ(r.value.unavailableFiles, uint64_t(0));
    CHECK_EQ(items.size(), size_t(4));
    // In path order.
    for (size_t i = 1; i < items.size(); ++i) CHECK(items[i - 1].path < items[i].path);
    CHECK_EQ(r.value.cost.bytesDownloaded, uint64_t(0));
    // A folder; and stopping early.
    auto sub = h.diffAsOf(then, "dir", false, nullptr);
    CHECK_EQ(sub.value.bringBackFiles, uint64_t(1));
    CHECK_EQ(sub.value.goBackFiles + sub.value.newerFiles, uint64_t(0));
    int seen = 0;
    auto stop = h.diffAsOf(then, "", false, [&](const DiffItem &) { return ++seen < 2; });
    CHECK(stop.value.stopped);
    CHECK_EQ(seen, 2);
    // Before anything existed: every file now is newer.
    auto none = h.diffAsOf(kStart - 1, "", false, nullptr);
    CHECK_EQ(none.value.newerFiles, uint64_t(3));
    CHECK_EQ(none.value.bringBackFiles + none.value.goBackFiles, uint64_t(0));
}

// ---- H2: one version

TEST(history_restores_an_old_version_and_publish_records_it) {
    Pair p("hist_restore_one");
    const Bytes v1 = bytesOf(90, 30000), v2 = bytesOf(91, 31000), v3 = bytesOf(92, 32000);
    put(p.root(0) / "w/f.bin", v1);
    p.sync(0);
    p.tick();
    put(p.root(0) / "w/f.bin", v2);
    p.sync(0);
    p.tick();
    put(p.root(0) / "w/f.bin", v3);
    p.both();
    History h(p.dev(1));
    const auto before = allVersions(h, "w/f.bin");
    CHECK_EQ(before.size(), size_t(3));
    auto r = h.restoreVersion("w/f.bin", before[2].id);
    CHECK(r.result == RestoreResult::Restored);
    CHECK(slurp(p.root(1) / "w/f.bin") == v1);
    CHECK(r.keptAs.empty());
    CHECK(leftovers(p.root(1)).empty());
    p.tick();
    p.both();
    CHECK(slurp(p.root(0) / "w/f.bin") == v1);
    CHECK(slurp(p.root(1) / "w/f.bin") == v1);
    // Nothing was removed: every earlier version is still listed, and one more was added.
    const auto after = allVersions(h, "w/f.bin");
    CHECK_EQ(after.size(), size_t(4));
    for (size_t i = 0; i < before.size() && i + 1 < after.size(); ++i) CHECK(after[i + 1].id == before[i].id);
    CHECK(after[0].isCurrent);
    // Restoring what is already there says so and changes nothing.
    auto same = h.restoreVersion("w/f.bin", after[0].id);
    CHECK(same.result == RestoreResult::AlreadyThere);
    // A version that is not a version of this path.
    VersionId nope;
    nope.sequence = 999;
    CHECK(h.restoreVersion("w/f.bin", nope).result == RestoreResult::NoSuchVersion);
    // A delete is not something to restore.
    CHECK(h.restoreVersion("w/f.bin", VersionId()).result == RestoreResult::NoSuchVersion);
}

TEST(history_restore_never_overwrites_unpublished_bytes) {
    Pair p("hist_restore_local");
    const Bytes v1 = bytesOf(100, 9000), v2 = bytesOf(101, 9100), mine = bytesOf(102, 9200);
    put(p.root(0) / "f.txt", v1);
    p.sync(0);
    p.tick();
    put(p.root(0) / "f.txt", v2);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.txt");
    // Computer B edits and has not published yet.
    put(p.root(1) / "f.txt", mine);
    auto r = h.restoreVersion("f.txt", v[1].id);
    CHECK(r.result == RestoreResult::Restored);
    CHECK(slurp(p.root(1) / "f.txt") == v1);
    CHECK(!r.keptAs.empty());
    CHECK(r.keptAs.find("f (changed on Desktop, ") == 0);
    CHECK(slurp(p.root(1) / r.keptAs) == mine);
    p.both();
    CHECK(slurp(p.root(0) / "f.txt") == v1);
    CHECK(slurp(p.root(0) / r.keptAs) == mine);   // the unpublished bytes reached the other computer too
    // Bytes that a version already holds are not "unpublished": no copy is made.
    put(p.root(1) / "f.txt", v2);
    auto again = h.restoreVersion("f.txt", v[1].id);
    CHECK(again.result == RestoreResult::Restored && again.keptAs.empty());
    p.both();
    CHECK(slurp(p.root(0) / "f.txt") == v1);
}

// A restore may replace bytes without a copy only when a version with those bytes has all its pieces in the bucket.
TEST(history_restore_does_not_take_another_files_conflict_copy_for_the_kept_copy) {
    KeptRig r("hist_restore_decoy");
    // A conflict copy of a different file that happens to hold the same bytes is not the kept copy of f.txt.
    const std::string decoy = "g (changed on Desktop, 2100-01-01).txt";
    put(r.p.root(1) / decoy, r.mine);
    History h(r.p.dev(1));
    auto o = h.restoreVersion("f.txt", r.first);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v1);
    CHECK(!o.keptAs.empty());
    CHECK(o.keptAs != decoy);
    CHECK(o.keptAs.find("f (changed on Desktop, ") == 0);
    if (!o.keptAs.empty()) CHECK(slurp(r.p.root(1) / o.keptAs) == r.mine);
}

TEST(history_restore_keeps_bytes_of_an_old_version_whose_pack_is_gone) {
    SafeRig r("hist_safe_old_gone");
    History h(r.p.dev(1));
    put(r.p.root(1) / "f.txt", r.v1);     // the bytes of version 1, not published
    dropPacks(r.p, r.packs1);
    auto o = h.restoreVersion("f.txt", r.v[0].id);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v2);
    CHECK(!o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / o.keptAs) == r.v1);
}

TEST(history_restore_keeps_the_synced_bytes_when_that_versions_pack_is_gone) {
    SafeRig r("hist_safe_synced_gone");
    History h(r.p.dev(1));
    put(r.p.root(1) / "f.txt", r.v2);     // the synced version's bytes, written again (so not trusted by time)
    dropPacks(r.p, r.packs2);
    auto o = h.restoreVersion("f.txt", r.v[1].id);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v1);
    CHECK(!o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / o.keptAs) == r.v2);
}

TEST(history_restore_replaces_bytes_without_a_copy_while_their_pieces_are_in_the_bucket) {
    SafeRig r("hist_safe_present");
    History h(r.p.dev(1));
    put(r.p.root(1) / "f.txt", r.v1);
    auto o = h.restoreVersion("f.txt", r.v[0].id);
    CHECK(o.result == RestoreResult::Restored && o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v2);
    put(r.p.root(1) / "f.txt", r.v2);
    auto o2 = h.restoreVersion("f.txt", r.v[1].id);
    CHECK(o2.result == RestoreResult::Restored && o2.keptAs.empty());
    CHECK_EQ(copiesOf(r.p.root(1), r.v1, "f.txt"), size_t(0));
    CHECK_EQ(copiesOf(r.p.root(1), r.v2, "f.txt"), size_t(0));
}

// When the bucket cannot be asked, nothing is known: the file's restore fails (it can be run again), and nothing on disk changes,
// least of all a copy of bytes that history may well hold already (a copy would be published as a new file everywhere).
TEST(history_restore_changes_nothing_when_the_bucket_cannot_be_asked_about_their_pack) {
    SafeRig r("hist_safe_cannot_tell");
    History h(r.p.dev(1));
    put(r.p.root(1) / "f.txt", r.v1);
    CHECK(!r.packs1.empty());
    r.p.flaky.downKey = *r.packs1.begin();     // the pack is there, but the check cannot reach it
    auto o = h.restoreVersion("f.txt", r.v[0].id);
    r.p.flaky.downKey.clear();
    CHECK(o.result == RestoreResult::Failed);
    CHECK(o.detail == "the bucket could not be searched for the pieces");
    CHECK(o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v1);
    CHECK_EQ(copiesOf(r.p.root(1), r.v1, "f.txt"), size_t(0));
    CHECK_EQ(copiesOf(r.p.root(1), r.v2, "f.txt"), size_t(0));
    CHECK(leftovers(r.p.root(1)).empty());
    auto again = h.restoreVersion("f.txt", r.v[0].id);    // the connection is back
    CHECK(again.result == RestoreResult::Restored && again.keptAs.empty());
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v2);
    CHECK_EQ(copiesOf(r.p.root(1), r.v1, "f.txt"), size_t(0));
    CHECK(leftovers(r.p.root(1)).empty());
}

// The same for a file that is the synced version, unchanged (the shortcut that does not read the file).
TEST(history_restore_changes_nothing_for_an_unchanged_synced_file_when_the_bucket_cannot_be_asked) {
    SafeRig r("hist_safe_unchanged_cannot_tell");
    History h(r.p.dev(1));
    CHECK(!r.packs2.empty());
    r.p.flaky.downKey = *r.packs2.begin();
    auto o = h.restoreVersion("f.txt", r.v[1].id);
    r.p.flaky.downKey.clear();
    CHECK(o.result == RestoreResult::Failed);
    CHECK(o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v2);
    CHECK_EQ(copiesOf(r.p.root(1), r.v2, "f.txt"), size_t(0));
    CHECK(leftovers(r.p.root(1)).empty());
    auto again = h.restoreVersion("f.txt", r.v[1].id);
    CHECK(again.result == RestoreResult::Restored && again.keptAs.empty());
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v1);
    CHECK_EQ(copiesOf(r.p.root(1), r.v2, "f.txt"), size_t(0));
    CHECK(leftovers(r.p.root(1)).empty());
}

// A file that is the synced version, unchanged, is no safer than any other bytes: its pieces must be in the bucket.
TEST(history_restore_keeps_an_unchanged_synced_file_when_its_pack_is_gone) {
    SafeRig r("hist_safe_unchanged_gone");
    History h(r.p.dev(1));
    dropPacks(r.p, r.packs2);                 // B's f.txt is still exactly the version synced; the bucket lost its pack
    auto o = h.restoreVersion("f.txt", r.v[1].id);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v1);
    CHECK(!o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / o.keptAs) == r.v2);
}

TEST(history_restore_replaces_an_unchanged_synced_file_without_a_copy_while_its_pieces_are_there) {
    SafeRig r("hist_safe_unchanged_present");
    History h(r.p.dev(1));
    auto o = h.restoreVersion("f.txt", r.v[1].id);
    CHECK(o.result == RestoreResult::Restored && o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / "f.txt") == r.v1);
}

// A conflict copy has no version list of its own: the bytes it holds are a version of the path it is a copy of. Left as synced, it is
// as safe as any synced file while that version's pieces are in the bucket.
TEST(history_restore_replaces_an_unchanged_conflict_copy_without_a_copy_while_its_pieces_are_there) {
    CopyRig r("hist_safe_copy_present");
    const Bytes mine = r.copyBytes();
    CHECK(mine == r.a || mine == r.b);
    History h(r.p.dev(1));
    auto o = h.restoreVersion("f.txt", r.first, r.copy);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / r.copy) == r.c0);
    CHECK_EQ(copiesOf(r.p.root(1), mine, r.copy), size_t(0));
    CHECK(leftovers(r.p.root(1)).empty());
}

TEST(history_restore_keeps_an_unchanged_conflict_copy_when_its_pack_is_gone) {
    CopyRig r("hist_safe_copy_gone");
    const Bytes mine = r.copyBytes();
    CHECK(!r.packsCopy.empty());
    dropPacks(r.p, r.packsCopy);
    History h(r.p.dev(1));
    auto o = h.restoreVersion("f.txt", r.first, r.copy);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(slurp(r.p.root(1) / r.copy) == r.c0);
    CHECK(!o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / o.keptAs) == mine);
}

TEST(history_restore_changes_nothing_for_an_unchanged_conflict_copy_when_the_bucket_cannot_be_asked) {
    CopyRig r("hist_safe_copy_cannot_tell");
    const Bytes mine = r.copyBytes();
    History h(r.p.dev(1));
    CHECK(!r.packsCopy.empty());
    r.p.flaky.downKey = *r.packsCopy.begin();
    auto o = h.restoreVersion("f.txt", r.first, r.copy);
    r.p.flaky.downKey.clear();
    CHECK(o.result == RestoreResult::Failed);
    CHECK(o.keptAs.empty());
    CHECK(r.copyBytes() == mine);
    CHECK(leftovers(r.p.root(1)).empty());
    auto again = h.restoreVersion("f.txt", r.first, r.copy);
    CHECK(again.result == RestoreResult::Restored && again.keptAs.empty());
    CHECK(slurp(r.p.root(1) / r.copy) == r.c0);
}

// Bytes written again into a conflict copy equal a version of the path it is a copy of: they are in history, with no copy made.
TEST(history_restore_replaces_changed_conflict_copy_bytes_that_the_original_has_as_a_version) {
    CopyRig r("hist_safe_copy_changed");
    const Bytes other = r.copyBytes() == r.a ? r.b : r.a;
    r.p.tick();
    put(r.p.root(1) / r.copy, other);
    History h(r.p.dev(1));
    auto o = h.restoreVersion("f.txt", r.first, r.copy);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(o.keptAs.empty());
    CHECK(slurp(r.p.root(1) / r.copy) == r.c0);
}

// A computer that began from a checkpoint knows the version it syncs as a version of the path (the checkpoint holds whole batches).
TEST(history_a_computer_started_from_a_checkpoint_replaces_its_synced_file_without_a_copy) {
    SafeRig r("hist_safe_checkpoint");
    fs::path root = r.p.base / "c-folder", state = r.p.base / "c-state";
    fs::create_directories(root);
    Device::Options o;
    o.reserveBytes = 1 << 20;
    o.displayName = "Checkpointer";
    o.packTarget = 64 * 1024;
    o.checkpointEveryBatches = 1;
    o.checkpointEveryMs = 0;
    {
        Device w(r.p.flaky, root, state, o);
        w.hooks.clock = [&r]() { return r.p.now; };
        CHECK(w.sync().ok());
        r.p.tick();
        put(root / "g.txt", bytesOf(330, 500));
        CHECK(w.sync().ok());
    }
    bool used = false;
    fs::path root2 = r.p.base / "d-folder", state2 = r.p.base / "d-state";
    fs::create_directories(root2);
    Device::Options o2 = o;
    o2.displayName = "Joiner";
    Device j(r.p.flaky, root2, state2, o2);
    j.hooks.clock = [&r]() { return r.p.now; };
    CHECK(j.sync().ok());
    used = j.openReport().checkpointUsed;
    CHECK(used);
    CHECK(slurp(root2 / "f.txt") == r.v2);
    History h(j);
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(2));
    auto res = h.restoreVersion("f.txt", v[1].id);
    CHECK(res.result == RestoreResult::Restored && res.keptAs.empty());
    CHECK(slurp(root2 / "f.txt") == r.v1);
}

// Several files over one lost pack: each pack is asked about once and the bucket's pack list is read once for the lot.
TEST(history_a_restore_of_several_files_over_one_lost_pack_asks_the_bucket_once) {
    Pair p("hist_safe_cost");
    const int kFiles = 4;
    std::map<std::string, Bytes> b1, b2, b3;
    for (int i = 0; i < kFiles; ++i) {
        const std::string n = "d" + std::to_string(i) + ".bin";
        b1[n] = bytesOf(400 + i, 3000);
        b2[n] = bytesOf(420 + i, 3100);
        b3[n] = bytesOf(440 + i, 3200);
        put(p.root(0) / n, b1[n]);
    }
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    for (const auto &kv : b2) put(p.root(0) / kv.first, kv.second);
    p.both();
    std::set<std::string> lost;
    for (const auto &kv : b2) for (const std::string &k : packsHolding(p, kv.first)) lost.insert(k);
    p.tick();
    for (const auto &kv : b3) put(p.root(0) / kv.first, kv.second);
    p.both();
    for (const auto &kv : b2) put(p.root(1) / kv.first, kv.second);   // B holds version 2's bytes again, unpublished
    dropPacks(p, lost);
    p.c[1].dev.reset();                                                // B starts without what it knew of the packs
    std::error_code ec;
    fs::remove(p.c[1].state / "cache" / "packs", ec);
    p.start(1);
    History h(p.dev(1));
    p.flaky.lists = 0;
    { std::lock_guard<std::mutex> g(p.flaky.askedMutex); p.flaky.existsAsked.clear(); }
    ApplyOptions ao;
    FolderRestore f = h.applyAsOf(then, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.restored, uint64_t(kFiles));
    for (const auto &kv : b1) CHECK(slurp(p.root(1) / kv.first) == kv.second);
    size_t copies = 0;
    for (const auto &kv : b2) copies += copiesOf(p.root(1), kv.second, kv.first);
    CHECK_EQ(copies, size_t(kFiles));                                  // every file's bytes were kept
    int lostAsks = 0;
    { std::lock_guard<std::mutex> g(p.flaky.askedMutex); for (const std::string &k : lost) lostAsks += p.flaky.existsAsked[k]; }
    CHECK(lostAsks <= int(lost.size()));                                // a lost pack is asked about at most once, however many files
    CHECK(p.flaky.lists.load() <= 2);                                  // one listing for the wanted pieces, one for the rest
}

TEST(history_save_a_copy_as_and_refused_places) {
    Pair p("hist_saveas");
    const Bytes v1 = bytesOf(110, 5000), v2 = bytesOf(111, 5100);
    put(p.root(0) / "a/f.txt", v1);
    p.sync(0);
    p.tick();
    put(p.root(0) / "a/f.txt", v2);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "a/f.txt");
    auto r = h.restoreVersion("a/f.txt", v[1].id, "copies/deep/f (old).txt");
    CHECK(r.result == RestoreResult::Restored);
    CHECK(slurp(p.root(1) / "a/f.txt") == v2);   // the file itself is untouched
    CHECK(slurp(p.root(1) / "copies/deep/f (old).txt") == v1);
    p.both();
    CHECK(slurp(p.root(0) / "copies/deep/f (old).txt") == v1);
    // Names this system or the drive refuses are reported, with the reason, and nothing is written.
    for (const char *bad : {"x/a:b.txt", "x/CON.txt", "x/end.", "x/../../out.txt", "/etc/out.txt", "x//y", ".jd-sneaky"}) {
        auto b = h.restoreVersion("a/f.txt", v[1].id, bad);
        CHECK(b.result == RestoreResult::NameNotAllowed);
        CHECK(b.fault != PathFault::None);
    }
    CHECK(!fs::exists(p.root(1) / "x"));
    // A link on the way would lead out of the folder.
    fs::create_directories(p.base / "outside");
    std::error_code ec;
    fs::create_directory_symlink(p.base / "outside", p.root(1) / "linked", ec);
    if (!ec) {
        auto b = h.restoreVersion("a/f.txt", v[1].id, "linked/f.txt");
        CHECK(b.result == RestoreResult::OutsideFolder);
        CHECK(!fs::exists(p.base / "outside" / "f.txt"));
    }
    // A file where a folder must go, and a folder where the file goes.
    put(p.root(1) / "blocker", bytesOf(1, 10));
    CHECK(h.restoreVersion("a/f.txt", v[1].id, "blocker/f.txt").result == RestoreResult::InTheWay);
    fs::create_directories(p.root(1) / "isdir");
    CHECK(h.restoreVersion("a/f.txt", v[1].id, "isdir").result == RestoreResult::InTheWay);
}

TEST(history_a_version_with_a_missing_piece_restores_nothing) {
    Pair p("hist_missing");
    const Bytes v1 = bytesOf(120, 70000), v2 = bytesOf(121, 70000);
    put(p.root(0) / "f.bin", v1);
    p.sync(0);
    p.tick();
    put(p.root(0) / "f.bin", v2);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.bin");
    // The first version's pieces are in their own packs; take away one pack that holds a piece of it.
    auto lst = p.mem.list("packs/", "", 1000);
    CHECK(lst.ok() && lst.value.size() >= 2);
    // Remove every pack but the newest one (the pack a1 writes last holds version 2).
    std::vector<std::string> keys = lst.value;
    std::set<std::string> keep;
    {
        PieceIndex idx;
        CHECK(idx.rebuild(p.mem).ok());
        PieceLocation loc;
        for (const RecipePiece &rp : p.dev(0).knownDriveState().files.at("f.bin").recipe().pieces)
            if (idx.find(rp.fp, loc)) keep.insert(loc.packKey);
    }
    for (const std::string &k : keys)
        if (!keep.count(k)) p.mem.objects.erase(k);
    put(p.root(1) / "f.bin", bytesOf(122, 100));   // an unpublished edit that must survive a failed restore
    const Bytes mine = slurp(p.root(1) / "f.bin");
    auto r = h.restoreVersion("f.bin", v[1].id);
    CHECK(r.result == RestoreResult::MissingPiece);
    CHECK(slurp(p.root(1) / "f.bin") == mine);
    CHECK(r.keptAs.empty());
    CHECK(leftovers(p.root(1)).empty());
    CHECK(!fs::exists(p.c[1].state / "restore"));
}

TEST(history_restore_checks_the_room_before_fetching) {
    Pair p("hist_space");
    put(p.root(0) / "f.bin", bytesOf(130, 50000));
    p.sync(0);
    p.tick();
    put(p.root(0) / "f.bin", bytesOf(131, 50000));
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.bin");
    p.dev(1).hooks.freeSpace = [](const fs::path &) {
        FreeSpace s;
        s.known = true;
        s.total = 100u << 20;
        s.available = (1u << 20) + 40000;   // the 1 MB reserve plus less than the file needs
        return s;
    };
    const uint64_t asked = p.dev(1).storeRequestCount();
    auto r = h.restoreVersion("f.bin", v[1].id);
    CHECK(r.result == RestoreResult::NoSpace);
    CHECK_EQ(p.dev(1).storeRequestCount(), asked);   // nothing was fetched
    p.dev(1).hooks.freeSpace = nullptr;
    CHECK(h.restoreVersion("f.bin", v[1].id).result == RestoreResult::Restored);
}

// ---- H3: deleted files and folders

TEST(history_restores_a_deleted_file_and_a_deleted_folder) {
    Pair p("hist_undelete");
    const Bytes a1 = bytesOf(140, 4000), a2 = bytesOf(141, 4100), b = bytesOf(142, 4200), c = bytesOf(143, 300);
    put(p.root(0) / "proj/a.txt", a1);
    put(p.root(0) / "proj/sub/b.txt", b);
    put(p.root(0) / "keep/c.txt", c);
    p.sync(0);
    p.tick();
    put(p.root(0) / "proj/a.txt", a2);   // the last version before the deletion is a2
    p.sync(0);
    p.tick();
    fs::remove_all(p.root(0) / "proj");
    p.sync(0);
    p.both();
    CHECK(!fs::exists(p.root(1) / "proj"));
    History h(p.dev(1));
    auto one = h.restoreDeleted("proj/sub/b.txt");
    CHECK(one.result == RestoreResult::Restored);
    CHECK(slurp(p.root(1) / "proj/sub/b.txt") == b);
    auto f = h.restoreDeletedFolder("proj");
    CHECK(f.status.ok());
    CHECK_EQ(f.restored, uint64_t(1));        // b.txt is already back
    CHECK_EQ(f.alreadyThere, uint64_t(1));
    CHECK(slurp(p.root(1) / "proj/a.txt") == a2);
    p.both();
    CHECK(slurp(p.root(0) / "proj/a.txt") == a2);
    CHECK(slurp(p.root(0) / "proj/sub/b.txt") == b);
    History h0(p.dev(0));
    CHECK_EQ(h0.deleted("", DeletedCursor(), 10).value.total, uint64_t(0));
    // A path that never held a file.
    CHECK(h.restoreDeleted("nope.txt").result == RestoreResult::NoSuchVersion);
}

// Review of Dec 1: a folder restore reads the drive's paths once, not once per 64 files.
TEST(history_restoring_a_deleted_folder_scans_the_drive_once_however_many_files) {
    for (int count : {10, 1000}) {
        Pair p("hist_undelete_scan" + std::to_string(count));
        for (int i = 0; i < count; ++i) put(p.root(0) / ("proj/d" + std::to_string(i % 7)) / ("f" + std::to_string(i) + ".txt"), bytesOf(1000 + uint64_t(i), 60 + size_t(i % 50)));
        put(p.root(0) / "keep.txt", bytesOf(5, 10));
        p.sync(0);
        p.tick();
        fs::remove_all(p.root(0) / "proj");
        p.sync(0);
        p.both();
        History h(p.dev(1));
        const uint64_t scans0 = h.pathScans();
        FolderRestore f = h.restoreDeletedFolder("proj");
        CHECK(f.status.ok());
        CHECK_EQ(f.restored, uint64_t(count));
        CHECK_EQ(h.pathScans() - scans0, uint64_t(1));   // before the fix: 1 + count / 64 (17 for 1,000)
        CHECK(!f.cancelled);
    }
}

// ---- H4: to a day

TEST(history_restores_the_drive_to_a_moment_and_leaves_newer_files_alone) {
    Pair p("hist_day");
    std::map<std::string, Bytes> was;
    for (int i = 0; i < 6; ++i) {
        const std::string n = "d" + std::to_string(i % 2) + "/f" + std::to_string(i) + ".bin";
        was[n] = bytesOf(150 + uint64_t(i), 6000 + size_t(i) * 100);
        put(p.root(0) / n, was[n]);
    }
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "d0/f0.bin", bytesOf(160, 777));
    put(p.root(0) / "d1/f1.bin", bytesOf(161, 778));
    fs::remove(p.root(0) / "d0/f2.bin");
    fs::remove(p.root(0) / "d1/f3.bin");
    put(p.root(0) / "d0/new.bin", bytesOf(162, 500));
    p.sync(0);
    p.both();
    History h(p.dev(1));
    DriveStamp stamp;
    DiffTotals plan;
    {
        auto r = h.diffAsOf(then, "", true, nullptr);
        CHECK(r.ok());
        plan = r.value;
        stamp = r.value.stamp;
    }
    CHECK_EQ(plan.goBackFiles, uint64_t(2));
    CHECK_EQ(plan.bringBackFiles, uint64_t(2));
    CHECK_EQ(plan.newerFiles, uint64_t(1));
    ApplyOptions ao;
    ao.checkStamp = true;
    ao.stamp = stamp;
    std::vector<std::string> done;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &o) { done.push_back(o.path); };
    FolderRestore r = h.applyAsOf(then, "", ao, rc);
    CHECK(r.status.ok());
    CHECK_EQ(r.restored, uint64_t(4));
    CHECK_EQ(done.size(), size_t(4));
    CHECK(!r.cancelled);
    for (const auto &kv : was) CHECK(slurp(p.root(1) / kv.first) == kv.second);
    CHECK(fs::exists(p.root(1) / "d0/new.bin"));   // newer files are left in place
    p.both();
    for (const auto &kv : was) CHECK(slurp(p.root(0) / kv.first) == kv.second);
    CHECK(fs::exists(p.root(0) / "d0/new.bin"));
    // The plan after the apply has nothing left to do except the newer file.
    auto after = h.diffAsOf(then, "", false, nullptr);
    CHECK_EQ(after.value.goBackFiles + after.value.bringBackFiles, uint64_t(0));
    CHECK_EQ(after.value.newerFiles, uint64_t(1));
    // A plan made for another drive state is refused.
    put(p.root(0) / "z.txt", bytesOf(1, 10));
    p.both();
    FolderRestore refused = h.applyAsOf(then, "", ao, RestoreControl());
    CHECK(!refused.status.ok());
    CHECK_EQ(refused.restored, uint64_t(0));
}

// ---- H4b: files that did not exist then move to Deleted Files (ApplyOptions::removeNewer)

namespace {

// Computer A has a.bin and d/b.bin at the moment `then`; later it changes both and adds five files (one in a folder of
// its own, one deeper, one in d). Both computers have everything; History runs on computer B.
struct NewerRig {
    Pair p;
    int64_t then = 0;
    Bytes a1, b1;
    std::map<std::string, Bytes> newer;
    explicit NewerRig(const std::string &name) : p(name) {
        a1 = bytesOf(700, 5000);
        b1 = bytesOf(701, 6000);
        put(p.root(0) / "a.bin", a1);
        put(p.root(0) / "d/b.bin", b1);
        p.sync(0);
        p.tick(1000);
        then = p.now;
        p.tick(60000);
        put(p.root(0) / "a.bin", bytesOf(702, 5100));
        put(p.root(0) / "d/b.bin", bytesOf(703, 6100));
        uint64_t i = 0;
        for (const char *n : {"n1.bin", "d/n4.bin", "newdir/n2.bin", "newdir/sub/n3.bin", "newdir/n5.bin"}) {
            newer[n] = bytesOf(710 + i, 4000 + size_t(i) * 10);
            put(p.root(0) / n, newer[n]);
            ++i;
        }
        p.both();
    }
    ApplyOptions options(const std::string &after = {}) const {
        ApplyOptions ao;
        ao.removeNewer = true;
        ao.after = after;
        return ao;
    }
    std::vector<std::string> deletedPaths(int i, const std::string &folder = {}) {
        History h(p.dev(i));
        std::vector<std::string> out;
        auto r = h.deleted(folder, DeletedCursor(), 1000);
        CHECK(r.ok());
        for (const DeletedFile &f : r.value.items) out.push_back(f.path);
        std::sort(out.begin(), out.end());
        return out;
    }
    std::vector<std::string> allNewer() const {
        std::vector<std::string> out;
        for (const auto &kv : newer) out.push_back(kv.first);
        return out;
    }
};

}  // namespace

// Red line: with removeNewer every Newer file that is what this computer last synced leaves the folder (before: 0 moved,
// all five still there), the next publish makes each a delete, and both computers list it and can restore it.
TEST(history_remove_newer_moves_the_files_that_did_not_exist_then_and_they_can_be_restored_on_both_computers) {
    NewerRig r("hist_newer_move");
    History h(r.p.dev(1));
    auto plan = h.diffAsOf(r.then, "", false, nullptr);
    CHECK(plan.ok());
    CHECK_EQ(plan.value.newerFiles, uint64_t(5));
    CHECK_EQ(plan.value.newerUnsavedFiles, uint64_t(0));
    ApplyOptions ao = r.options();
    ao.checkStamp = true;
    ao.stamp = plan.value.stamp;
    FolderRestore f = h.applyAsOf(r.then, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.restored, uint64_t(2));
    CHECK_EQ(f.movedToDeleted, uint64_t(5));
    CHECK_EQ(f.newerKept, uint64_t(0));
    CHECK(!f.cancelled);
    for (const auto &kv : r.newer) CHECK(!fs::exists(r.p.root(1) / kv.first));
    CHECK(slurp(r.p.root(1) / "a.bin") == r.a1);
    CHECK(slurp(r.p.root(1) / "d/b.bin") == r.b1);
    CHECK(!fs::exists(r.p.root(1) / "newdir"));    // the folders the removals emptied did not exist then
    CHECK(fs::exists(r.p.root(1) / "d"));          // this one did
    CHECK(leftovers(r.p.root(1)).empty());
    r.p.both();
    for (int i = 0; i < 2; ++i) {
        for (const auto &kv : r.newer) CHECK(!fs::exists(r.p.root(i) / kv.first));
        CHECK(r.deletedPaths(i) == r.allNewer());
        CHECK(!fs::exists(r.p.root(i) / "newdir"));
    }
    // Restoring one brings its bytes back on both computers, and its folders with it.
    History ha(r.p.dev(0));
    auto o = ha.restoreDeleted("newdir/sub/n3.bin");
    CHECK(o.result == RestoreResult::Restored);
    r.p.both();
    for (int i = 0; i < 2; ++i) {
        CHECK(slurp(r.p.root(i) / "newdir/sub/n3.bin") == r.newer["newdir/sub/n3.bin"]);
        CHECK(!fs::exists(r.p.root(i) / "n1.bin"));
    }
    // And a restore of the folder brings back the rest.
    History hb(r.p.dev(1));
    FolderRestore all = hb.restoreDeletedFolder("newdir");
    CHECK_EQ(all.restored, uint64_t(2));
    r.p.both();
    for (int i = 0; i < 2; ++i)
        for (const char *n : {"newdir/n2.bin", "newdir/n5.bin"}) CHECK(slurp(r.p.root(i) / n) == r.newer[n]);
}

// Red line: without removeNewer nothing changes (the old behavior stays the default).
TEST(history_without_remove_newer_the_newer_files_stay) {
    NewerRig r("hist_newer_default");
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK_EQ(f.movedToDeleted + f.newerKept, uint64_t(0));
    for (const auto &kv : r.newer) CHECK(slurp(r.p.root(1) / kv.first) == kv.second);
}

// Red line: a newer file whose bytes are not in the drive is never removed: changed since the last sync (before the preview,
// and in the moment between the preview and the apply). A file with the bytes of an older version of it is safe, and goes.
TEST(history_remove_newer_keeps_a_file_whose_bytes_are_not_safe_and_counts_it) {
    NewerRig r("hist_newer_unsaved");
    // n1.bin gets a second version; B holds the first bytes again, never published: they are history's, so they are safe.
    const Bytes first = r.newer["n1.bin"];
    put(r.p.root(0) / "n1.bin", bytesOf(799, 4100));
    r.p.both();
    put(r.p.root(1) / "n1.bin", first);
    put(r.p.root(1) / "d/n4.bin", bytesOf(798, 77));          // changed, unpublished: not safe
    History h(r.p.dev(1));
    auto plan = h.diffAsOf(r.then, "", false, [&](const DiffItem &it) {
        if (it.kind == DiffItem::Newer && it.path == "d/n4.bin") CHECK(it.unsaved);
        if (it.kind == DiffItem::Newer && it.path == "newdir/n2.bin") CHECK(!it.unsaved);
        return true;
    });
    CHECK(plan.ok());
    CHECK_EQ(plan.value.newerFiles, uint64_t(5));
    CHECK_EQ(plan.value.newerUnsavedFiles, uint64_t(2));      // d/n4.bin, and n1.bin (it differs from what was synced: the preview does not read it)
    // Edited between the preview and the apply.
    const Bytes late = bytesOf(797, 4400);
    put(r.p.root(1) / "newdir/n2.bin", late);
    std::vector<RestoreOutcome> kept;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &o) { if (o.result == RestoreResult::NewerKept) kept.push_back(o); };
    FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
    CHECK(f.status.ok());
    CHECK_EQ(f.movedToDeleted, uint64_t(3));                  // n1.bin (history's bytes), newdir/sub/n3.bin, newdir/n5.bin
    CHECK_EQ(f.newerKept, uint64_t(2));
    CHECK_EQ(kept.size(), size_t(2));
    CHECK_EQ(f.failures.size(), size_t(2));
    CHECK(f.failures[0].result == RestoreResult::NewerKept);
    CHECK(slurp(r.p.root(1) / "d/n4.bin") == bytesOf(798, 77));
    CHECK(slurp(r.p.root(1) / "newdir/n2.bin") == late);
    CHECK(!fs::exists(r.p.root(1) / "n1.bin"));
    CHECK(fs::exists(r.p.root(1) / "newdir"));                // it still holds a file, so it stays
    CHECK(!fs::exists(r.p.root(1) / "newdir/sub"));           // this one was emptied
    // Publishing keeps the kept files and deletes the rest.
    r.p.both();
    CHECK(slurp(r.p.root(0) / "d/n4.bin") == bytesOf(798, 77));
    const std::vector<std::string> want = {"n1.bin", "newdir/n5.bin", "newdir/sub/n3.bin"};
    CHECK(r.deletedPaths(0) == want);
    CHECK(r.deletedPaths(1) == want);
}

// Restore to a Day goes through the same rule: a newer file is moved only if a version with its bytes has all its pieces in the
// bucket, whether it was edited (history's bytes written again) or is the synced version, unchanged. Which files lose their
// pieces depends on how the files share packs, so the test asks the packs and counts the files that touch a lost one.
TEST(history_remove_newer_keeps_a_file_whose_matching_version_has_lost_its_pack) {
    NewerRig r("hist_newer_pack_gone");
    const Bytes first = r.newer["n1.bin"];
    std::map<std::string, std::set<std::string>> packsOf;
    for (const auto &kv : r.newer) packsOf[kv.first] = packsHolding(r.p, kv.first);
    const std::set<std::string> lost = packsOf["n1.bin"];
    put(r.p.root(0) / "n1.bin", bytesOf(799, 4100));
    r.p.both();
    put(r.p.root(1) / "n1.bin", first);                       // history's bytes, but that version's pack is gone
    dropPacks(r.p, lost);
    size_t touched = 0;
    for (const auto &kv : packsOf)
        for (const std::string &k : kv.second)
            if (lost.count(k)) { ++touched; break; }
    CHECK(touched >= 1);
    History h(r.p.dev(1));
    std::set<std::string> keptPaths;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &o) { if (o.result == RestoreResult::NewerKept) keptPaths.insert(o.path); };
    FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
    CHECK(f.status.ok());
    CHECK_EQ(f.newerKept, uint64_t(touched));
    CHECK_EQ(f.movedToDeleted, uint64_t(r.newer.size() - touched));
    CHECK(keptPaths.count("n1.bin") == 1);
    for (const auto &kv : packsOf) {
        bool hit = false;
        for (const std::string &k : kv.second) hit = hit || lost.count(k);
        CHECK_EQ(keptPaths.count(kv.first), size_t(hit ? 1 : 0));
        CHECK_EQ(fs::exists(r.p.root(1) / kv.first), hit);
    }
    CHECK(slurp(r.p.root(1) / "n1.bin") == first);
}

// The same for a file that was never touched here: it is the synced version, unchanged, and its pack is gone.
TEST(history_remove_newer_keeps_an_unchanged_file_whose_pack_is_gone) {
    NewerRig r("hist_newer_unchanged_gone");
    const std::set<std::string> lost = packsHolding(r.p, "newdir/n2.bin");
    dropPacks(r.p, lost);
    History h(r.p.dev(1));
    auto plan = h.diffAsOf(r.then, "", false, [&](const DiffItem &it) {
        if (it.kind == DiffItem::Newer && it.path == "newdir/n2.bin") CHECK(it.unsaved);
        return true;
    });
    CHECK(plan.ok());
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK(f.status.ok());
    CHECK(fs::exists(r.p.root(1) / "newdir/n2.bin"));
    CHECK(f.newerKept >= 1);
}

// A newer file whose pack cannot be asked about (no connection) stays untouched, and is not counted as moved; run again with the
// connection back, it goes like the others.
TEST(history_remove_newer_leaves_a_file_alone_when_the_bucket_cannot_be_asked) {
    NewerRig r("hist_newer_cannot_tell");
    const std::set<std::string> down = packsHolding(r.p, "newdir/n2.bin");
    CHECK(!down.empty());
    r.p.flaky.downKey = *down.begin();
    History h(r.p.dev(1));
    auto plan = h.diffAsOf(r.then, "", false, [&](const DiffItem &it) {
        if (it.kind == DiffItem::Newer && it.path == "newdir/n2.bin") CHECK(it.unsaved);
        return true;
    });
    CHECK(plan.ok());
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    r.p.flaky.downKey.clear();
    CHECK(f.status.ok());
    CHECK(f.newerKept >= 1);
    CHECK(slurp(r.p.root(1) / "newdir/n2.bin") == r.newer["newdir/n2.bin"]);
    CHECK(leftovers(r.p.root(1)).empty());
    for (const auto &kv : r.newer) CHECK_EQ(copiesOf(r.p.root(1), kv.second, kv.first), size_t(0));
    FolderRestore g = h.applyAsOf(r.then, "", r.options());
    CHECK(g.status.ok());
    CHECK_EQ(g.newerKept, uint64_t(0));
    CHECK(!fs::exists(r.p.root(1) / "newdir/n2.bin"));
}

// Red line: scope is one folder: nothing outside it is touched, and the scope folder, emptied, goes if it did not exist then.
TEST(history_remove_newer_with_a_folder_scope_removes_nothing_outside_it) {
    NewerRig r("hist_newer_scope");
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "newdir", r.options());
    CHECK_EQ(f.movedToDeleted, uint64_t(3));
    CHECK(!fs::exists(r.p.root(1) / "newdir"));
    CHECK(fs::exists(r.p.root(1) / "n1.bin"));
    CHECK(fs::exists(r.p.root(1) / "d/n4.bin"));
    CHECK(slurp(r.p.root(1) / "a.bin") != r.a1);              // a.bin is outside too: not restored
    FolderRestore g = h.applyAsOf(r.then, "d", r.options());
    CHECK_EQ(g.movedToDeleted, uint64_t(1));
    CHECK(fs::exists(r.p.root(1) / "d"));
    CHECK(fs::exists(r.p.root(1) / "n1.bin"));
}

// Red line: a folder is removed only when the removals emptied it and it did not exist then; one that holds anything else, a
// file the drive does not hold included, stays with that file; an empty folder of the person's own is not touched.
TEST(history_remove_newer_removes_emptied_folders_only_when_nothing_else_is_in_them) {
    NewerRig r("hist_newer_folders");
    put(r.p.root(1) / "newdir/sub/mine.tmp", bytesOf(1, 10));    // never published
    fs::create_directories(r.p.root(1) / "elsewhere/empty");
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK_EQ(f.movedToDeleted, uint64_t(5));
    CHECK(fs::exists(r.p.root(1) / "newdir/sub/mine.tmp"));
    CHECK(!fs::exists(r.p.root(1) / "newdir/n2.bin"));
    CHECK(fs::exists(r.p.root(1) / "elsewhere/empty"));
    CHECK(fs::exists(r.p.root(1) / "d"));
}

// Red line: a link or a special file at a newer path is not removed (and what it points at is not touched); a folder on the
// way that became a link is refused at the moment of the removal, never followed.
TEST(history_remove_newer_leaves_links_and_special_files_and_never_follows_a_parent_link) {
    NewerRig r("hist_newer_links");
    std::error_code ec;
    fs::create_directories(r.p.base / "outside");
    put(r.p.base / "outside" / "target.bin", bytesOf(3, 300));
    fs::remove(r.p.root(1) / "n1.bin");
    fs::create_symlink(r.p.base / "outside" / "target.bin", r.p.root(1) / "n1.bin", ec);
    if (ec) return;   // no links on this system
    History h(r.p.dev(1));
    bool swapped = false;
    h.killAt = [&](const std::string &where, const std::string &path) {
        if (where != "removing" || swapped || path.compare(0, 7, "newdir/") != 0) return false;
        swapped = true;
        put(r.p.base / "outside" / "n5.bin", bytesOf(4, 400));
        put(r.p.base / "outside" / "n2.bin", bytesOf(4, 400));
        put(r.p.base / "outside" / "sub" / "n3.bin", bytesOf(4, 400));
        fs::remove_all(r.p.root(1) / "newdir", ec);
        fs::create_directory_symlink(r.p.base / "outside", r.p.root(1) / "newdir", ec);
        return false;
    };
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK(swapped);
    CHECK(fs::is_symlink(r.p.root(1) / "n1.bin"));
    CHECK(fs::exists(r.p.base / "outside" / "target.bin"));
    CHECK(fs::exists(r.p.base / "outside" / "n2.bin") && fs::exists(r.p.base / "outside" / "n5.bin") && fs::exists(r.p.base / "outside" / "sub" / "n3.bin"));
    CHECK(fs::is_symlink(r.p.root(1) / "newdir"));
    CHECK_EQ(f.newerKept, uint64_t(4));       // the link, and the three below the link that was a folder
    CHECK_EQ(f.movedToDeleted, uint64_t(1));  // d/n4.bin
    CHECK(!fs::exists(r.p.root(1) / "d/n4.bin"));
#ifndef _WIN32
    NewerRig s("hist_newer_fifo");
    fs::remove(s.p.root(1) / "n1.bin");
    if (mkfifo((s.p.root(1) / "n1.bin").c_str(), 0600) == 0) {
        History g(s.p.dev(1));
        FolderRestore k = g.applyAsOf(s.then, "", s.options());
        CHECK(fs::is_fifo(s.p.root(1) / "n1.bin"));
        CHECK_EQ(k.newerKept, uint64_t(1));
        CHECK_EQ(k.movedToDeleted, uint64_t(4));
    }
#endif
}

// Red line: a newer file whose path has more than one live version (the file is a conflict copy, or has one, or both) stays and
// is counted in newerKept: taking it out retires one version only, and another takes the name. The preview counts the same
// files as unsaved. Before: the copy was moved (movedToDeleted 1), and the path could not be told apart in the preview.
TEST(history_remove_newer_keeps_a_file_whose_path_has_more_than_one_live_version) {
    Pair p("hist_newer_conflict");
    put(p.root(0) / "c.txt", bytesOf(720, 3000));
    p.sync(0);
    p.both();
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "c.txt", bytesOf(721, 3100));
    put(p.root(1) / "c.txt", bytesOf(722, 3200));
    put(p.root(0) / "new.txt", bytesOf(723, 1000));  // a path that did not exist then, made on both computers
    put(p.root(1) / "new.txt", bytesOf(724, 1100));
    put(p.root(0) / "solo.txt", bytesOf(725, 1200));  // and one made on one only
    put(p.root(0) / "twin.txt", bytesOf(726, 1300));  // and one made with the same bytes on both: two versions, one name, no copy
    put(p.root(1) / "twin.txt", bytesOf(726, 1300));
    p.tick();
    p.both();
    std::vector<std::string> copies;
    for (auto it = fs::directory_iterator(p.root(1)); it != fs::directory_iterator(); ++it) {
        const std::string n = it->path().filename().string();
        if (n != "c.txt" && n != "new.txt" && n != "solo.txt" && n != "twin.txt" && n.compare(0, 4, ".jd-") != 0) copies.push_back(n);
    }
    CHECK_EQ(copies.size(), size_t(2));
    if (copies.size() != 2) return;
    History h(p.dev(1));
    auto plan = h.diffAsOf(then, "", false, nullptr);
    CHECK(plan.ok());
    CHECK_EQ(plan.value.newerFiles, uint64_t(5));          // new.txt, its copy, c.txt's copy, twin.txt, solo.txt
    CHECK_EQ(plan.value.newerUnsavedFiles, uint64_t(4));   // all but solo.txt
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore f = h.applyAsOf(then, "", ao);
    CHECK_EQ(f.movedToDeleted, uint64_t(1));
    CHECK_EQ(f.newerKept, uint64_t(4));
    CHECK(fs::exists(p.root(1) / "twin.txt"));
    CHECK(!fs::exists(p.root(1) / "solo.txt"));
    CHECK(fs::exists(p.root(1) / "new.txt"));
    for (const std::string &c : copies) CHECK(fs::exists(p.root(1) / c));
    p.both();
    p.tick();
    p.both();
    for (const std::string &c : copies) CHECK(fs::exists(p.root(0) / c) && fs::exists(p.root(1) / c));
    CHECK(fs::exists(p.root(0) / "new.txt"));
    CHECK(!fs::exists(p.root(0) / "solo.txt"));
}

// Red line: a version that another version names in its replaces list is not live. Two computers make the same bytes at one
// path (two live versions, one name), and the removal of newer files keeps it. A third computer's change that names the
// other twin leaves one live version, and the file then goes like any other newer file. (Before: the list was ignored and the
// path stayed with two live versions.)
TEST(history_live_heads_count_replaced_twins) {
    Pair p("hist_newer_replaced_twin");
    put(p.root(0) / "c.txt", bytesOf(730, 3000));
    p.sync(0);
    p.both();
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "twin.txt", bytesOf(731, 1300));
    put(p.root(1) / "twin.txt", bytesOf(731, 1300));
    p.tick();
    p.both();
    {
        History h(p.dev(1));
        auto plan = h.diffAsOf(then, "", false, nullptr);
        CHECK(plan.ok());
        CHECK_EQ(plan.value.newerFiles, uint64_t(1));
        CHECK_EQ(plan.value.newerUnsavedFiles, uint64_t(1));  // two live versions of the path
    }
    // the two twins, as the drive has them
    DriveState ds;
    JournalReader reader(p.mem);
    for (const DeviceId &d : reader.devices().value)
        for (Batch &b : reader.readAfter(d, 0).value) ds.addBatch(std::move(b));
    CHECK_EQ(ds.liveHeads("twin.txt"), size_t(2));
    std::vector<VersionRef> refs = ds.versionRefs("twin.txt");
    CHECK_EQ(refs.size(), size_t(2));
    if (refs.size() != 2) return;
    // a third computer's journal: the same bytes again, based on the first twin and naming the second
    DeviceId other{};
    other[0] = 0x66;
    JournalWriter w(p.mem, other, "Third");
    w.observe(ds.maxLamport());
    Change c = refs[0].change();
    c.base = refs[0].version;
    c.replaces = {refs[1].version};
    CHECK(w.append({c}, p.now).ok());
    DriveState after;
    for (const DeviceId &d : reader.devices().value)
        for (Batch &b : reader.readAfter(d, 0).value) after.addBatch(std::move(b));
    CHECK_EQ(after.liveHeads("twin.txt"), size_t(1));
    p.tick();
    p.both();
    History h(p.dev(1));
    auto plan = h.diffAsOf(then, "", false, nullptr);
    CHECK(plan.ok());
    CHECK_EQ(plan.value.newerFiles, uint64_t(1));
    CHECK_EQ(plan.value.newerUnsavedFiles, uint64_t(0));
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore f = h.applyAsOf(then, "", ao);
    CHECK_EQ(f.newerKept, uint64_t(0));
    CHECK_EQ(f.movedToDeleted, uint64_t(1));
    CHECK(!fs::exists(p.root(1) / "twin.txt"));
}

// Red line: a stop during the removals (a kill before or after one file goes, or a cancel between two) never loses a file; the
// run again finishes; a file put back at a removed path in the meantime is not removed again; the resume works from both
// parts (a cancel in the first part goes on into the removals).
TEST(history_remove_newer_survives_a_kill_and_a_cancel_and_resumes_across_both_parts) {
    for (const char *point : {"removing", "removed"}) {
        NewerRig r(std::string("hist_newer_kill_") + point);
        std::string after;
        bool inRemovals = false;
        uint64_t first = 0;
        std::string killedPath;
        {
            History h(r.p.dev(1));
            int n = 0;
            h.killAt = [&](const std::string &where, const std::string &path) {
                if (where != point || ++n != 2) return false;
                killedPath = path;
                return true;
            };
            FolderRestore f = h.applyAsOf(r.then, "", r.options());
            CHECK(f.cancelled);
            first = f.movedToDeleted;
            after = f.resumeAfter;
            inRemovals = f.resumeInRemovals;
            CHECK(inRemovals);
            CHECK_EQ(first, uint64_t(1));
        }
        r.p.start(1);
        CHECK(r.p.dev(1).open().ok());
        const bool gone = !fs::exists(r.p.root(1) / killedPath);
        CHECK_EQ(gone, std::string(point) == "removed");
        Bytes again;
        if (gone) {   // the person made the file again before the run was repeated
            again = bytesOf(901, 123);
            put(r.p.root(1) / killedPath, again);
        }
        History h(r.p.dev(1));
        ApplyOptions resume = r.options(after);
        resume.afterInRemovals = inRemovals;
        FolderRestore g = h.applyAsOf(r.then, "", resume);
        CHECK(g.status.ok());
        CHECK(!g.cancelled);
        CHECK_EQ(g.restored + g.alreadyThere, uint64_t(0));   // the first part is not done again
        if (gone) {
            CHECK_EQ(g.movedToDeleted, uint64_t(3));          // the remade file has bytes nowhere else: kept
            CHECK_EQ(g.newerKept, uint64_t(1));
        } else {
            CHECK_EQ(first + g.movedToDeleted, uint64_t(5));
        }
        // Every file is either on disk (with its bytes) or in the drive's deleted list after a publish, and can be restored.
        r.p.both();
        std::set<std::string> deleted;
        for (const std::string &s : r.deletedPaths(1)) deleted.insert(s);
        for (const auto &kv : r.newer) {
            const bool there = fs::exists(r.p.root(1) / kv.first);
            CHECK(there != (deleted.count(kv.first) > 0));
            if (!there) {
                History hh(r.p.dev(1));
                CHECK(hh.restoreDeleted(kv.first).result == RestoreResult::Restored);
                CHECK(slurp(r.p.root(1) / kv.first) == kv.second);
            } else if (kv.first == killedPath && gone) {
                CHECK(slurp(r.p.root(1) / kv.first) == again);
            }
        }
        CHECK(leftovers(r.p.root(1)).empty());
    }
    // A cancel between two removals.
    {
        NewerRig r("hist_newer_cancel");
        History h(r.p.dev(1));
        int removed = 0;
        RestoreControl rc;
        rc.onFile = [&](const RestoreOutcome &o) { if (o.result == RestoreResult::MovedToDeleted) ++removed; };
        rc.cancelled = [&]() { return removed >= 2; };
        FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
        CHECK(f.cancelled);
        CHECK(f.resumeInRemovals);
        CHECK_EQ(f.movedToDeleted, uint64_t(2));
        ApplyOptions resume = r.options(f.resumeAfter);
        resume.afterInRemovals = f.resumeInRemovals;
        FolderRestore g = h.applyAsOf(r.then, "", resume);
        CHECK(!g.cancelled);
        CHECK_EQ(g.movedToDeleted, uint64_t(3));
        CHECK_EQ(g.restored + g.alreadyThere, uint64_t(0));
        for (const auto &kv : r.newer) CHECK(!fs::exists(r.p.root(1) / kv.first));
        CHECK(!fs::exists(r.p.root(1) / "newdir"));
    }
    // A cancel in the first part: the resume finishes it and goes on into the removals.
    {
        NewerRig r("hist_newer_cancel_first");
        History h(r.p.dev(1));
        RestoreControl rc;
        int files = 0;
        rc.onFile = [&](const RestoreOutcome &) { ++files; };
        rc.cancelled = [&]() { return files >= 1; };
        FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
        CHECK(f.cancelled);
        CHECK(!f.resumeInRemovals);
        CHECK_EQ(f.restored, uint64_t(1));
        CHECK_EQ(f.movedToDeleted, uint64_t(0));
        FolderRestore g = h.applyAsOf(r.then, "", r.options(f.resumeAfter));
        CHECK(!g.cancelled);
        CHECK_EQ(g.restored, uint64_t(1));
        CHECK_EQ(g.movedToDeleted, uint64_t(5));
        CHECK(slurp(r.p.root(1) / "a.bin") == r.a1);
        CHECK(slurp(r.p.root(1) / "d/b.bin") == r.b1);
    }
}

// Red line: a name that was a folder then and is a file now (its bytes safe in the drive): a run that removes the file and
// stops, then the run again, which puts the folder's files back. The second run finds a folder at the name, and says nothing
// of a newer file kept there (before: "it is not an ordinary file", counted as kept).
TEST(history_remove_newer_a_file_taken_out_by_a_stopped_run_is_not_reported_kept_when_its_folder_comes_back) {
    Pair p("hist_newer_folder_back");
    const Bytes x1 = bytesOf(910, 3000), x2 = bytesOf(911, 3100), asFile = bytesOf(912, 3200);
    put(p.root(0) / "d0/x1.bin", x1);
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
    put(p.root(0) / "d0/x2.bin", x2);
    p.sync(0);
    p.tick(1000);
    p.both();
    const int64_t then = p.now;
    p.tick(60000);
    fs::remove_all(p.root(0) / "d0");
    put(p.root(0) / "d0", asFile);
    p.both();
    CHECK(fs::is_regular_file(p.root(1) / "d0"));
    ApplyOptions ao;
    ao.removeNewer = true;
    {
        History h(p.dev(1));
        h.killAt = [&](const std::string &where, const std::string &path) { return where == "removed" && path == "d0"; };
        FolderRestore f = h.applyAsOf(then, "", ao);
        CHECK(f.cancelled);
        CHECK_EQ(f.restored, uint64_t(0));            // the folder's files are in the way of the file: none is placed
        CHECK_EQ(f.newerKept, uint64_t(0));
        CHECK_EQ(f.movedToDeleted, uint64_t(0));      // the stop falls between the removal and its count
    }
    CHECK(!fs::exists(p.root(1) / "d0"));
    p.start(1);
    CHECK(p.dev(1).open().ok());
    History h(p.dev(1));
    FolderRestore g = h.applyAsOf(then, "", ao);
    CHECK(g.status.ok());
    CHECK(!g.cancelled);
    CHECK_EQ(g.restored, uint64_t(2));
    CHECK_EQ(g.newerKept, uint64_t(0));
    CHECK_EQ(g.movedToDeleted, uint64_t(0));
    for (const RestoreOutcome &o : g.failures) CHECK(o.path != "d0");
    CHECK(slurp(p.root(1) / "d0/x1.bin") == x1);
    CHECK(slurp(p.root(1) / "d0/x2.bin") == x2);
    // The removed file's bytes are still a version of d0, and its delete reaches every computer.
    p.both();
    bool found = false;
    for (const VersionInfo &v : allVersions(h, "d0"))
        if (v.size == asFile.size()) found = true;
    CHECK(found);
    CHECK(slurp(p.root(0) / "d0/x1.bin") == x1);
}

// Red line: the user replaced a newer file by a folder here (nothing published yet), with a file of their own inside: the
// restore does not report a newer file kept (there is none on this disk), and never removes or empties the folder.
// A path that is simply missing stays "nothing to do", as before.
TEST(history_remove_newer_a_folder_where_a_newer_file_was_is_left_alone_and_not_reported) {
    Pair p("hist_newer_user_folder");
    put(p.root(0) / "a.bin", bytesOf(920, 2000));
    p.sync(0);
    p.tick(1000);
    p.both();
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "d0", bytesOf(921, 2100));
    put(p.root(0) / "gone.bin", bytesOf(922, 2200));
    p.both();
    fs::remove(p.root(1) / "d0");
    const Bytes mine = bytesOf(923, 2300);
    put(p.root(1) / "d0/mine.txt", mine);
    fs::remove(p.root(1) / "gone.bin");
    History h(p.dev(1));
    auto plan = h.diffAsOf(then, "", false, nullptr);
    CHECK(plan.ok());
    CHECK_EQ(plan.value.newerFiles, uint64_t(2));
    CHECK_EQ(plan.value.newerUnsavedFiles, uint64_t(0));
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore f = h.applyAsOf(then, "", ao);
    CHECK(f.status.ok());
    CHECK_EQ(f.newerKept, uint64_t(0));
    CHECK_EQ(f.movedToDeleted, uint64_t(0));
    for (const RestoreOutcome &o : f.failures) CHECK(o.result != RestoreResult::NewerKept);
    CHECK(fs::is_directory(p.root(1) / "d0"));
    CHECK(slurp(p.root(1) / "d0/mine.txt") == mine);
    size_t inside = 0;
    for (auto it = fs::directory_iterator(p.root(1) / "d0"); it != fs::directory_iterator(); ++it) ++inside;
    CHECK_EQ(inside, size_t(1));
}

// ---- A name that was a file at the moment and is now a folder holding only newer files: one restore puts the file back

namespace {

// At `then` the drive has the file s0. Later computer A deletes it and makes the folder s0 holding inner.bin; both computers
// have the folder, inner.bin is published. History runs on computer B.
struct FolderWhereFileWasRig {
    Pair p;
    int64_t then = 0;
    Bytes file, inner;
    explicit FolderWhereFileWasRig(const std::string &name) : p(name) {
        file = bytesOf(940, 3000);
        inner = bytesOf(941, 2500);
        put(p.root(0) / "s0", file);
        put(p.root(0) / "keep.bin", bytesOf(942, 1000));
        p.sync(0);
        p.tick(1000);
        p.both();
        then = p.now;
        p.tick(60000);
        fs::remove(p.root(0) / "s0");
        p.both();
        p.tick(1000);
        put(p.root(0) / "s0/inner.bin", inner);
        p.both();
        CHECK(fs::is_directory(p.root(1) / "s0"));
    }
    ApplyOptions options(bool removeNewer = true) const {
        ApplyOptions ao;
        ao.removeNewer = removeNewer;
        return ao;
    }
    bool failedInTheWay(const FolderRestore &f) const {
        for (const RestoreOutcome &o : f.failures)
            if (o.path == "s0" && o.result == RestoreResult::InTheWay) return true;
        return false;
    }
};

}  // namespace

// Red line: the folder that held only a newer, published file is emptied by the restore, so the file goes back in the same
// restore and is not reported. (Before: it was tried first, found a folder in the way, reported, and never tried again.)
TEST(history_remove_newer_puts_back_a_file_whose_name_was_a_folder_holding_only_newer_files) {
    FolderWhereFileWasRig r("hist_retry_basic");
    History h(r.p.dev(1));
    std::vector<std::string> done;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &o) { done.push_back(o.path + ":" + std::to_string(int(o.result))); };
    FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
    CHECK(f.status.ok());
    CHECK(!f.cancelled);
    CHECK(f.failures.empty());
    CHECK_EQ(f.otherFailures, uint64_t(0));
    CHECK_EQ(f.restored, uint64_t(1));
    CHECK_EQ(f.movedToDeleted, uint64_t(1));
    CHECK(fs::is_regular_file(r.p.root(1) / "s0"));
    CHECK(slurp(r.p.root(1) / "s0") == r.file);
    CHECK(!fs::exists(r.p.root(1) / "s0/inner.bin"));
    // each name is reported once, and s0 as placed
    size_t s0 = 0;
    for (const std::string &d : done)
        if (d == "s0:" + std::to_string(int(RestoreResult::Restored))) ++s0;
        else CHECK(d.compare(0, 3, "s0:") != 0);
    CHECK_EQ(s0, size_t(1));
    // the next sync publishes it, and nothing comes back as a copy
    r.p.tick();
    r.p.both();
    r.p.tick();
    r.p.both();
    CHECK(slurp(r.p.root(0) / "s0") == r.file);
    CHECK(slurp(r.p.root(1) / "s0") == r.file);
}

// Red line: a newer file that is not in the drive keeps the folder in the way: the file stays reported, nothing is forced.
TEST(history_remove_newer_retry_leaves_a_folder_with_an_unpublished_file_alone) {
    FolderWhereFileWasRig r("hist_retry_unsaved");
    const Bytes mine = bytesOf(943, 2600);
    put(r.p.root(1) / "s0/mine.bin", mine);
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK(f.status.ok());
    CHECK(r.failedInTheWay(f));
    CHECK_EQ(f.restored, uint64_t(0));
    CHECK(fs::is_directory(r.p.root(1) / "s0"));
    CHECK(slurp(r.p.root(1) / "s0/mine.bin") == mine);
    CHECK(!fs::exists(r.p.root(1) / "s0/inner.bin"));   // the published one still went
}

// Red line: a left-out file in the folder is never touched, and the folder stays in the way.
TEST(history_remove_newer_retry_leaves_a_folder_with_a_left_out_file_alone) {
    FolderWhereFileWasRig r("hist_retry_leftout");
    r.p.dev(1).setLeaveOut({"*.keepme"});
    const Bytes mine = bytesOf(944, 2700);
    put(r.p.root(1) / "s0/x.keepme", mine);
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK(f.status.ok());
    CHECK(r.failedInTheWay(f));
    CHECK_EQ(f.restored, uint64_t(0));
    CHECK(fs::is_directory(r.p.root(1) / "s0"));
    CHECK(slurp(r.p.root(1) / "s0/x.keepme") == mine);
}

// Red line: without removeNewer nothing is retried: the file is reported and the newer file stays.
TEST(history_without_remove_newer_a_file_under_a_folder_is_reported_and_not_retried) {
    FolderWhereFileWasRig r("hist_retry_off");
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", r.options(false));
    CHECK(f.status.ok());
    CHECK(r.failedInTheWay(f));
    CHECK_EQ(f.restored, uint64_t(0));
    CHECK(fs::is_directory(r.p.root(1) / "s0"));
    CHECK(slurp(r.p.root(1) / "s0/inner.bin") == r.inner);
}

// Red line: a restore cancelled just before the retry tries nothing again; the folder is as the removals left it. The stop is a
// counter (the number of times the restore asked, taken from a run that is not stopped), not a flag the removals set.
TEST(history_remove_newer_cancelled_between_the_parts_does_not_retry) {
    int asksBeforeRetry = 0;
    {
        FolderWhereFileWasRig r("hist_retry_cancel_calib");
        History h(r.p.dev(1));
        int asks = 0;
        RestoreControl rc;
        rc.onFile = [&](const RestoreOutcome &o) { if (o.result == RestoreResult::MovedToDeleted) asksBeforeRetry = asks; };
        rc.cancelled = [&]() { ++asks; return false; };
        FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
        CHECK(f.failures.empty());
        CHECK(asks > asksBeforeRetry);   // the retry asks too
    }
    FolderWhereFileWasRig r("hist_retry_cancel");
    History h(r.p.dev(1));
    int asks = 0;
    std::vector<std::string> placed;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &o) { if (o.result == RestoreResult::Restored) placed.push_back(o.path); };
    rc.cancelled = [&]() { return ++asks > asksBeforeRetry; };
    FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
    CHECK(f.cancelled);
    CHECK_EQ(f.restored, uint64_t(0));
    CHECK(placed.empty());
    CHECK(r.failedInTheWay(f));
    CHECK(!fs::exists(r.p.root(1) / "s0/inner.bin"));
    CHECK(!fs::is_regular_file(r.p.root(1) / "s0"));
    // after the next sync a second restore finishes it
    r.p.tick();
    r.p.both();
    FolderRestore g = h.applyAsOf(r.then, "", r.options());
    CHECK(!g.cancelled);
    CHECK(slurp(r.p.root(1) / "s0") == r.file);
}

// Red line: a newer file that the drive lists but whose bytes changed since the last sync is kept, so its folder stays in the
// way: nothing is moved, nothing is forced, and the file is reported.
TEST(history_remove_newer_retry_keeps_a_folder_whose_newer_file_changed_since_the_sync) {
    FolderWhereFileWasRig r("hist_retry_edited");
    r.p.tick(5000);
    const Bytes edited = bytesOf(945, 2500);
    put(r.p.root(1) / "s0/inner.bin", edited);
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK(f.status.ok());
    CHECK_EQ(f.newerKept, uint64_t(1));
    CHECK_EQ(f.movedToDeleted, uint64_t(0));
    CHECK_EQ(f.restored, uint64_t(0));
    bool kept = false;
    for (const RestoreOutcome &o : f.failures) kept = kept || (o.path == "s0/inner.bin" && o.result == RestoreResult::NewerKept);
    CHECK(kept);
    CHECK(r.failedInTheWay(f));
    CHECK(fs::is_directory(r.p.root(1) / "s0"));
    CHECK(slurp(r.p.root(1) / "s0/inner.bin") == edited);
}

// Red line: the drive lists a file under the name but this computer does not have it, and the restore removed nothing: the
// name is still blocked by the drive's folder (only files this restore itself took out stop counting).
TEST(history_remove_newer_retry_does_not_ignore_a_drive_folder_this_computer_lacks) {
    FolderWhereFileWasRig r("hist_retry_driveonly");
    fs::remove_all(r.p.root(1) / "s0");
    History h(r.p.dev(1));
    FolderRestore f = h.applyAsOf(r.then, "", r.options());
    CHECK(f.status.ok());
    CHECK_EQ(f.restored, uint64_t(0));
    CHECK_EQ(f.movedToDeleted, uint64_t(0));
    bool driveFolder = false;
    for (const RestoreOutcome &o : f.failures) driveFolder = driveFolder || (o.path == "s0" && o.result == RestoreResult::InTheWay && o.driveFolder);
    CHECK(driveFolder);
    CHECK(!fs::exists(r.p.root(1) / "s0"));
}

// Red line: onStart is called before each file is fetched, placed, or removed (before: no such call), in the order the files
// are dealt with, and before that file's onFile; the stale-plan refusal is typed; restoreDeletedFolder says its total first.
TEST(history_reports_the_file_about_to_start_a_typed_stale_plan_and_the_total_of_a_folder_restore) {
    NewerRig r("hist_newer_progress");
    History h(r.p.dev(1));
    std::vector<std::string> log;
    RestoreControl rc;
    rc.onStart = [&](const std::string &path, uint64_t bytes) { log.push_back("start " + path + " " + std::to_string(bytes)); };
    rc.onFile = [&](const RestoreOutcome &o) { log.push_back("done " + o.path); };
    FolderRestore f = h.applyAsOf(r.then, "", r.options(), rc);
    CHECK(f.status.ok());
    CHECK_EQ(log.size(), size_t(14));
    if (log.size() == 14) {
        for (size_t i = 0; i < log.size(); i += 2) {
            CHECK(log[i].compare(0, 6, "start ") == 0);
            CHECK(log[i + 1].compare(0, 5, "done ") == 0);
            CHECK(log[i].find(log[i + 1].substr(5) + " ") == size_t(6));
        }
        CHECK_EQ(log[0], std::string("start a.bin ") + std::to_string(r.a1.size()));
        CHECK_EQ(log[2], std::string("start d/b.bin ") + std::to_string(r.b1.size()));
        CHECK_EQ(log[4], "start d/n4.bin " + std::to_string(r.newer["d/n4.bin"].size()));
    }
    // Stale: a typed flag, whatever the words.
    NewerRig s("hist_newer_stale");
    History g(s.p.dev(1));
    auto plan = g.diffAsOf(s.then, "", false, nullptr);
    put(s.p.root(0) / "late.txt", bytesOf(5, 50));
    s.p.both();
    ApplyOptions ao;
    ao.checkStamp = true;
    ao.stamp = plan.value.stamp;
    FolderRestore stale = g.applyAsOf(s.then, "", ao);
    CHECK(!stale.status.ok());
    CHECK(stale.driveChanged);
    CHECK_EQ(stale.restored, uint64_t(0));
    FolderRestore other = g.applyAsOf(s.then + 1, "", ao);
    CHECK(!other.status.ok());
    CHECK(other.driveChanged);    // a plan for another moment does not fit either
    FolderRestore fine = g.applyAsOf(s.then, "", ApplyOptions());
    CHECK(!fine.driveChanged);
    // The folder restore reports what it will restore before the first file.
    Pair p("hist_total");
    uint64_t bytes = 0;
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
    for (int i = 0; i < 7; ++i) {
        put(p.root(0) / ("proj/f" + std::to_string(i)), bytesOf(40 + uint64_t(i), 100 + size_t(i) * 50));
        bytes += 100 + uint64_t(i) * 50;
    }
    p.sync(0);
    p.tick();
    fs::remove_all(p.root(0) / "proj");
    p.both();
    History hp(p.dev(1));
    uint64_t tf = 0, tb = 0;
    size_t donesAtTotal = 99, dones = 0;
    RestoreControl rc2;
    rc2.onTotal = [&](uint64_t files, uint64_t b) { tf = files; tb = b; donesAtTotal = dones; };
    rc2.onFile = [&](const RestoreOutcome &) { ++dones; };
    FolderRestore all = hp.restoreDeletedFolder("proj", rc2);
    CHECK_EQ(tf, uint64_t(7));
    CHECK_EQ(tb, bytes);
    CHECK_EQ(donesAtTotal, size_t(0));
    CHECK_EQ(all.filesTotal, uint64_t(7));
    CHECK_EQ(all.bytesTotal, bytes);
}

// Review of Dec 1: the as-of view is built once for a restore (the plan and the apply share it), and what it holds is measured.
TEST(history_the_as_of_view_is_built_once_per_restore_and_its_peak_is_measured) {
    Pair p("hist_asof_once");
    for (int i = 0; i < 4; ++i) put(p.root(0) / ("f" + std::to_string(i) + ".bin"), bytesOf(300 + uint64_t(i), 5000));
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    for (int i = 0; i < 4; ++i) put(p.root(0) / ("f" + std::to_string(i) + ".bin"), bytesOf(310 + uint64_t(i), 5100));
    p.both();
    History h(p.dev(1));
    auto plan = h.diffAsOf(then, "", false, nullptr);
    CHECK(plan.ok());
    CHECK_EQ(plan.value.goBackFiles, uint64_t(4));
    ApplyOptions ao;
    ao.checkStamp = true;
    ao.stamp = plan.value.stamp;
    FolderRestore r = h.applyAsOf(then, "", ao);
    CHECK_EQ(r.restored, uint64_t(4));
    CHECK_EQ(h.asOfBuilds(), uint64_t(1));   // before the fix: 2 (the plan, then the apply)
    // Another moment is another view; an apply alone builds its own.
    FolderRestore r2 = h.applyAsOf(then + 1, "", ApplyOptions());
    CHECK_EQ(r2.alreadyThere, uint64_t(4));
    CHECK_EQ(h.asOfBuilds(), uint64_t(2));
    // A drive that changed since the plan gets a new view (the old one would be stale).
    auto plan2 = h.diffAsOf(then, "", false, nullptr);
    put(p.root(0) / "late.bin", bytesOf(9, 10));
    p.both();
    h.applyAsOf(then, "", ApplyOptions());
    CHECK_EQ(h.asOfBuilds(), uint64_t(4));
    (void)plan2;
}

// What building the drive as of a moment holds at its peak, on a drive whose paths each have many versions. The target
// is a peak that depends on the number of paths; today it grows with every version ever written (the state is rebuilt
// from all batches before the moment), and the second check says so honestly. A per-path bound needs the resolve rule to
// work from the newest versions only: see the report of Dec 1.
TEST(history_the_as_of_view_peak_is_measured_by_versions_and_paths) {
    const int kPaths = 8;
    uint64_t peak[2] = {0, 0}, bytes[2] = {0, 0}, built[2] = {0, 0};
    const int rounds[2] = {10, 40};
    for (int k = 0; k < 2; ++k) {
        Pair p("hist_asof_peak" + std::to_string(k));
        for (int r = 0; r < rounds[k]; ++r) {
            for (int i = 0; i < kPaths; ++i) put(p.root(0) / ("f" + std::to_string(i) + ".bin"), bytesOf(400 + uint64_t(r * 100 + i), 300));
            p.sync(0);
            p.tick(1000);
        }
        p.both();
        History h(p.dev(1));
        auto d = h.diffAsOf(p.now + kDay, "", false, nullptr);
        CHECK(d.ok());
        peak[k] = d.value.peakEntries;
        bytes[k] = d.value.peakIndexBytes;
        built[k] = h.asOfBuilds();
        CHECK_EQ(d.value.sameFiles, uint64_t(kPaths));
        std::printf("  PEAK as-of view, %d paths x %d versions: %llu entries, %llu bytes\n", kPaths, rounds[k], (unsigned long long)peak[k], (unsigned long long)bytes[k]);
    }
    // Entries are counted for real: one per version and one per path.
    CHECK_EQ(peak[0], uint64_t(kPaths * rounds[0] + kPaths));
    CHECK_EQ(peak[1], uint64_t(kPaths * rounds[1] + kPaths));
    // Honest bound today: in proportion to the versions (about 4x the history gives about 4x the memory).
    CHECK(bytes[1] <= bytes[0] * 5);
    CHECK(bytes[1] >= bytes[0] * 2);   // NOT per path: this line is to be reversed when the redesign lands
    CHECK_EQ(built[0], uint64_t(1));
}

TEST(history_apply_can_be_cancelled_between_files_and_resumed) {
    Pair p("hist_cancel");
    std::map<std::string, Bytes> was;
    for (int i = 0; i < 5; ++i) {
        const std::string n = "f" + std::to_string(i) + ".bin";
        was[n] = bytesOf(170 + uint64_t(i), 9000);
        put(p.root(0) / n, was[n]);
    }
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    for (const auto &kv : was) put(p.root(0) / kv.first, bytesOf(180, 9500));
    p.both();
    History h(p.dev(1));
    int placed = 0;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &) { ++placed; };
    rc.cancelled = [&]() { return placed >= 2; };
    FolderRestore first = h.applyAsOf(then, "", ApplyOptions(), rc);
    CHECK(first.cancelled);
    CHECK_EQ(first.restored, uint64_t(2));
    CHECK(!first.resumeAfter.empty());
    // Every file is whole: old or new, never half; and no temporary file is left.
    int old = 0, fresh = 0;
    for (const auto &kv : was) {
        const Bytes b = slurp(p.root(1) / kv.first);
        if (b == kv.second) ++old;
        else if (b.size() == 9500) ++fresh;
    }
    CHECK_EQ(old, 2);
    CHECK_EQ(fresh, 3);
    CHECK(leftovers(p.root(1)).empty());
    ApplyOptions resume;
    resume.after = first.resumeAfter;
    FolderRestore second = h.applyAsOf(then, "", resume, RestoreControl());
    CHECK(!second.cancelled);
    CHECK_EQ(second.restored, uint64_t(3));
    for (const auto &kv : was) CHECK(slurp(p.root(1) / kv.first) == kv.second);
    // Starting again from the top (nothing remembered) finds every file already there.
    FolderRestore third = h.applyAsOf(then, "", ApplyOptions(), RestoreControl());
    CHECK_EQ(third.restored, uint64_t(0));
    CHECK_EQ(third.alreadyThere, uint64_t(5));
}

// ---- review of Dec 1: resuming a restore that stopped part-way

namespace {

uint64_t packBytes(MemStore &mem) {
    uint64_t n = 0;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) n += kv.second.size();
    return n;
}

// Five files, each saved alone (so each has a pack of its own), then all changed; computer B holds the new ones.
struct ApplyRig {
    Pair p;
    std::map<std::string, Bytes> was;
    std::map<std::string, std::string> packOf;   // the pack that holds the old bytes of each file
    int64_t then = 0;
    explicit ApplyRig(const std::string &name) : p(name) {
        std::set<std::string> known;
        for (int i = 0; i < 5; ++i) {
            const std::string n = "f" + std::to_string(i) + ".bin";
            was[n] = bytesOf(170 + uint64_t(i), 9000);
            put(p.root(0) / n, was[n]);
            p.sync(0);
            for (const std::string &k : p.mem.list("packs/", "", 100).value)
                if (known.insert(k).second) packOf[n] = k;
        }
        p.tick(1000);
        then = p.now;
        p.tick(60000);
        for (const auto &kv : was) put(p.root(0) / kv.first, bytesOf(180, 9500));
        p.both();
    }
};

}  // namespace

TEST(history_a_resumed_apply_downloads_only_what_is_left) {
    ApplyRig r("hist_resume_bytes");
    History h(r.p.dev(1));
    int placed = 0;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &) { ++placed; };
    rc.cancelled = [&]() { return placed >= 2; };
    FolderRestore first = h.applyAsOf(r.then, "", ApplyOptions(), rc);
    CHECK(first.cancelled);
    CHECK_EQ(first.restored, uint64_t(2));
    ApplyOptions resume;
    resume.after = first.resumeAfter;
    FolderRestore second = h.applyAsOf(r.then, "", resume);
    CHECK_EQ(second.restored, uint64_t(3));
    CHECK(second.cost.bytesDownloaded >= 3 * 9000);
    CHECK(second.cost.bytesDownloaded < 4 * 9000);   // not a fourth file's bytes: the two done are not fetched again
    // Start again from the top: every file is there, and nothing is downloaded.
    FolderRestore third = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK_EQ(third.alreadyThere, uint64_t(5));
    CHECK_EQ(third.cost.bytesDownloaded, uint64_t(0));
}

TEST(history_an_apply_killed_part_way_and_run_again_finishes_the_rest) {
    ApplyRig r("hist_resume_kill");
    std::string resumeAfter;
    {
        History h(r.p.dev(1));
        int n = 0;
        h.killAt = [&](const std::string &where, const std::string &) { return where == "placed" && ++n == 3; };
        FolderRestore first = h.applyAsOf(r.then, "", ApplyOptions());
        CHECK(first.cancelled);
        CHECK_EQ(first.restored, uint64_t(2));
        resumeAfter = first.resumeAfter;
    }
    r.p.start(1);   // the program starts again on the same folder and state
    CHECK(r.p.dev(1).open().ok());
    History h(r.p.dev(1));
    ApplyOptions resume;
    resume.after = resumeAfter;
    FolderRestore second = h.applyAsOf(r.then, "", resume);
    CHECK(second.status.ok());
    CHECK_EQ(second.restored, uint64_t(2));
    CHECK_EQ(second.alreadyThere, uint64_t(1));   // the one killed after it was in place
    CHECK(second.cost.bytesDownloaded >= 2 * 9000 && second.cost.bytesDownloaded < 3 * 9000);
    for (const auto &kv : r.was) CHECK(slurp(r.p.root(1) / kv.first) == kv.second);
    CHECK(leftovers(r.p.root(1)).empty());
}

TEST(history_a_file_that_failed_the_first_time_is_tried_again) {
    ApplyRig r("hist_resume_failed");
    History h(r.p.dev(1));
    r.p.flaky.downKey = r.packOf["f2.bin"];   // the connection to that one pack is lost
    FolderRestore first = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK_EQ(first.restored, uint64_t(4));
    CHECK_EQ(first.otherFailures, uint64_t(1));
    CHECK_EQ(first.missingPiece, uint64_t(0));   // not "gone": the store could not be asked
    CHECK(first.failures.size() == 1 && first.failures[0].path == "f2.bin");
    CHECK(slurp(r.p.root(1) / "f2.bin") != r.was["f2.bin"]);
    r.p.flaky.downKey.clear();
    FolderRestore second = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK_EQ(second.restored, uint64_t(1));
    CHECK_EQ(second.alreadyThere, uint64_t(4));
    CHECK(slurp(r.p.root(1) / "f2.bin") == r.was["f2.bin"]);
}

TEST(history_a_pack_that_comes_back_after_a_restore_found_it_gone_is_used_again) {
    ApplyRig r("hist_resume_packback");
    History h(r.p.dev(1));
    HistoryOptions ho;
    ho.searchPacks = true;
    h.setOptions(ho);
    CHECK(allVersions(h, "f2.bin").size() == 2);   // this computer reads the index of the old pack
    const std::string key = r.packOf["f2.bin"];
    const Bytes saved = r.p.mem.objects[key];
    r.p.mem.objects.erase(key);
    FolderRestore first = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK_EQ(first.restored, uint64_t(4));
    CHECK_EQ(first.missingPiece, uint64_t(1));
    r.p.mem.objects[key] = saved;   // restored from a copy of the bucket
    FolderRestore second = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK_EQ(second.restored, uint64_t(1));   // before the fix: still "not in the bucket", from the bad list
    CHECK(slurp(r.p.root(1) / "f2.bin") == r.was["f2.bin"]);
}

TEST(history_a_resume_is_refused_for_another_moment_than_the_plan) {
    ApplyRig r("hist_resume_stamp");
    History h(r.p.dev(1));
    auto plan = h.diffAsOf(r.then, "", false, nullptr);
    CHECK(plan.ok());
    ApplyOptions ao;
    ao.checkStamp = true;
    ao.stamp = plan.value.stamp;
    FolderRestore other = h.applyAsOf(r.then + 1, "", ao);   // the same drive, another moment
    CHECK(!other.status.ok());
    CHECK_EQ(other.restored, uint64_t(0));
    for (const auto &kv : r.was) CHECK(slurp(r.p.root(1) / kv.first) != kv.second);
    FolderRestore same = h.applyAsOf(r.then, "", ao);
    CHECK(same.status.ok());
    CHECK_EQ(same.restored, uint64_t(5));
}

// ---- review of Dec 1: a restored file is not uploaded again

TEST(history_a_restored_file_is_journaled_but_its_bytes_are_not_uploaded_again) {
    Pair p("hist_no_reupload");
    const Bytes v1 = bytesOf(500, 30000), v2 = bytesOf(501, 30000);
    put(p.root(0) / "f.txt", v1);
    put(p.root(0) / "g.txt", bytesOf(503, 30000));
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "f.txt", v2);
    put(p.root(0) / "g.txt", bytesOf(504, 30000));
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(2));
    const uint64_t before = packBytes(p.mem);
    CHECK(h.restoreVersion("f.txt", v[1].id).result == RestoreResult::Restored);
    p.tick();
    auto pub = p.dev(1).publish();
    CHECK(pub.ok());
    CHECK_EQ(pub.value.putsJournaled, uint64_t(1));
    CHECK_EQ(packBytes(p.mem), before);   // no new pack bytes for content history already has
    CHECK(pub.value.bytesUploaded < 2000);   // only the journal entry
    // The same after a restore to a moment.
    p.both();
    FolderRestore r = h.applyAsOf(then, "", ApplyOptions());
    CHECK_EQ(r.restored, uint64_t(1));   // g.txt (f.txt is back already)
    p.tick();
    auto pub2 = p.dev(1).publish();
    CHECK(pub2.ok());
    CHECK_EQ(pub2.value.putsJournaled, uint64_t(1));
    CHECK_EQ(packBytes(p.mem), before);
    CHECK(pub2.value.bytesUploaded < 2000);
}

TEST(history_a_restore_stopped_anywhere_leaves_the_folder_sound_and_can_be_tried_again) {
    for (const char *point : {"fetched", "staged", "aside", "placed"}) {
        Pair p(std::string("hist_kill_") + point);
        const Bytes v1 = bytesOf(190, 12000), v2 = bytesOf(191, 12100), mine = bytesOf(192, 100);
        put(p.root(0) / "f.txt", v1);
        p.sync(0);
        p.tick();
        put(p.root(0) / "f.txt", v2);
        p.both();
        History h0(p.dev(1));
        auto v = allVersions(h0, "f.txt");
        const bool unpublished = std::string(point) == "aside";
        if (unpublished) put(p.root(1) / "f.txt", mine);
        {
            History h(p.dev(1));
            h.killAt = [&](const std::string &where, const std::string &) { return where == point; };
            auto r = h.restoreVersion("f.txt", v[1].id);
            CHECK(r.result == RestoreResult::Killed);
        }
        // The program starts again on the same folder and state.
        p.start(1);
        CHECK(p.dev(1).open().ok());
        {
            const Bytes now = slurp(p.root(1) / "f.txt");
            CHECK(now == v2 || now == v1 || now == mine);   // whole, whichever it is
        }
        History h(p.dev(1));
        auto again = h.restoreVersion("f.txt", v[1].id);
        CHECK(again.result == RestoreResult::Restored || again.result == RestoreResult::AlreadyThere);
        p.both();
        CHECK(slurp(p.root(0) / "f.txt") == v1);
        CHECK(slurp(p.root(1) / "f.txt") == v1);
        CHECK(leftovers(p.root(0)).empty() && leftovers(p.root(1)).empty());
        if (unpublished) {
            // The unpublished bytes are still somewhere in the folder.
            bool found = false;
            for (auto it = fs::directory_iterator(p.root(1)); it != fs::directory_iterator(); ++it)
                if (it->is_regular_file() && slurp(it->path()) == mine) found = true;
            CHECK(found);
        }
    }
}

// ---- restore safety (review of Dec 1): the name is never empty, the checks are made again at apply time

TEST(history_a_kill_while_unpublished_bytes_are_kept_never_empties_the_name) {
    for (const char *point : {"kept", "placed"}) {
        KeptRig r(std::string("hist_keptkill_") + point);
        Pair &p = r.p;
        {
            History h(p.dev(1));
            bool emptyEver = false;
            h.killAt = [&](const std::string &where, const std::string &) {
                const FileFacts f = fileFacts(p.root(1) / "f.txt");
                if (where != "fetched" && (f.kind != FileFacts::File || f.size == 0)) emptyEver = true;
                return where == point;
            };
            auto o = h.restoreVersion("f.txt", r.first);
            CHECK(o.result == RestoreResult::Killed);
            CHECK(!emptyEver);
        }
        p.start(1);
        CHECK(p.dev(1).open().ok());
        auto s = p.dev(1).publish();
        CHECK(s.ok());
        CHECK_EQ(s.value.deletesJournaled, uint64_t(0));
        CHECK_EQ(copiesOf(p.root(1), r.mine, "f.txt"), size_t(1));
        History h(p.dev(1));
        auto again = h.restoreVersion("f.txt", r.first);
        CHECK(again.result == RestoreResult::Restored || again.result == RestoreResult::AlreadyThere);
        CHECK(slurp(p.root(1) / "f.txt") == r.v1);
        CHECK_EQ(copiesOf(p.root(1), r.mine, "f.txt"), size_t(1));
        p.both();
        CHECK(slurp(p.root(0) / "f.txt") == r.v1);
        CHECK_EQ(copiesOf(p.root(0), r.mine, "f.txt"), size_t(1));
        CHECK(leftovers(p.root(0)).empty() && leftovers(p.root(1)).empty());
    }
}

TEST(history_a_retry_finds_the_kept_copy_the_killed_attempt_made) {
    KeptRig r("hist_keptretry");
    Pair &p = r.p;
    {
        History h(p.dev(1));
        h.killAt = [&](const std::string &where, const std::string &) { return where == "kept"; };
        CHECK(h.restoreVersion("f.txt", r.first).result == RestoreResult::Killed);
    }
    p.start(1);
    CHECK(p.dev(1).open().ok());
    History h(p.dev(1));
    auto again = h.restoreVersion("f.txt", r.first);   // nothing was published in between
    CHECK(again.result == RestoreResult::Restored);
    CHECK(slurp(p.root(1) / "f.txt") == r.v1);
    CHECK_EQ(copiesOf(p.root(1), r.mine, "f.txt"), size_t(1));   // no second copy
    CHECK(!again.keptAs.empty());
    if (!again.keptAs.empty()) CHECK(slurp(p.root(1) / again.keptAs) == r.mine);
}

TEST(history_a_name_that_stays_taken_is_a_failure_not_a_success_by_size) {
    KeptRig r("hist_taken", 9000);   // the unpublished file has the restored file's size
    Pair &p = r.p;
    std::vector<fs::path> made;
    History h(p.dev(1));
    h.killAt = [&](const std::string &where, const std::string &) {
        if (where != "staged") return false;
        for (auto it = fs::directory_iterator(p.root(1)); it != fs::directory_iterator(); ++it) {
            const std::string n = it->path().filename().string();
            if (n.compare(0, 4, ".jd-") != 0 || n.find(".jdq.") != std::string::npos) continue;
            const uint64_t stage = std::stoull(n.substr(n.rfind('-') + 1));
            // The next three names the move-aside would use are already taken.
            for (uint64_t k = 1; k <= 3; ++k) {
                made.push_back(p.root(1) / (n.substr(0, n.rfind('-') + 1) + std::to_string(stage + k) + ".jdq.f.txt"));
                put(made.back(), bytesOf(900 + k, 10));
            }
        }
        return false;
    };
    auto o = h.restoreVersion("f.txt", r.first);
    CHECK_EQ(made.size(), size_t(3));
    CHECK(o.result == RestoreResult::Failed);
    CHECK(slurp(p.root(1) / "f.txt") == r.mine);
    size_t extra = 0;
    for (const auto &e : leftovers(p.root(1))) extra += e.find(".jdq.") == std::string::npos;
    CHECK_EQ(extra, size_t(0));   // the stage file is gone
}

TEST(history_a_parent_changed_after_the_plan_is_refused_at_apply) {
    for (int how = 0; how < 3; ++how) {   // 0: folder replaced by a link, 1: by a file, 2: removed
        Pair p("hist_swap" + std::to_string(how));
        put(p.root(0) / "d/f.txt", bytesOf(310, 5000));
        p.sync(0);
        p.tick();
        put(p.root(0) / "d/f.txt", bytesOf(311, 5100));
        p.both();
        History h(p.dev(1));
        auto v = allVersions(h, "d/f.txt");
        fs::create_directories(p.base / "outside");
        std::error_code ec;
        bool swapped = false;
        h.killAt = [&](const std::string &where, const std::string &) {
            if (where != "fetched" || swapped) return false;
            swapped = true;
            fs::remove_all(p.root(1) / "d", ec);
            if (how == 0) fs::create_directory_symlink(p.base / "outside", p.root(1) / "d", ec);
            else if (how == 1) put(p.root(1) / "d", bytesOf(1, 10));
            return false;
        };
        auto o = h.restoreVersion("d/f.txt", v[1].id);
        CHECK(swapped);
        if (how == 0 && ec) continue;   // no links on this system
        CHECK(!fs::exists(p.base / "outside" / "f.txt"));
        if (how == 0) CHECK(o.result == RestoreResult::OutsideFolder);
        if (how == 1) CHECK(o.result == RestoreResult::InTheWay);
        if (how == 2) CHECK(o.result == RestoreResult::Restored);   // a folder that is gone is made again
        CHECK(leftovers(p.root(1)).empty());
        CHECK(fs::is_empty(p.base / "outside"));
    }
}

TEST(history_places_by_the_state_of_the_parent_and_the_name_at_the_time) {
    Pair p("hist_names");
    const Bytes v1 = bytesOf(320, 4000), v2 = bytesOf(321, 4100);
    put(p.root(0) / "a/f.txt", v1);
    p.sync(0);
    p.tick();
    put(p.root(0) / "a/f.txt", v2);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "a/f.txt");
    // The parent is missing: it is made.
    fs::remove_all(p.root(1) / "m");
    CHECK(h.restoreVersion("a/f.txt", v[1].id, "m/n/f.txt").result == RestoreResult::Restored);
    CHECK(slurp(p.root(1) / "m/n/f.txt") == v1);
    // The parent is a file.
    put(p.root(1) / "pf", bytesOf(5, 10));
    CHECK(h.restoreVersion("a/f.txt", v[1].id, "pf/f.txt").result == RestoreResult::InTheWay);
    CHECK(slurp(p.root(1) / "pf") == bytesOf(5, 10));
    // The target is a folder.
    fs::create_directories(p.root(1) / "tf/inner");
    CHECK(h.restoreVersion("a/f.txt", v[1].id, "tf").result == RestoreResult::InTheWay);
    CHECK(fs::is_directory(p.root(1) / "tf"));
    // The parent and the target are links.
    fs::create_directories(p.base / "elsewhere");
    put(p.base / "elsewhere/keep.txt", bytesOf(6, 20));
    std::error_code ec;
    fs::create_directory_symlink(p.base / "elsewhere", p.root(1) / "pl", ec);
    if (!ec) {
        CHECK(h.restoreVersion("a/f.txt", v[1].id, "pl/f.txt").result == RestoreResult::OutsideFolder);
        CHECK(!fs::exists(p.base / "elsewhere/f.txt"));
    }
    fs::create_symlink(p.base / "elsewhere/keep.txt", p.root(1) / "tl.txt", ec);
    if (!ec) {
        CHECK(h.restoreVersion("a/f.txt", v[1].id, "tl.txt").result == RestoreResult::InTheWay);
        CHECK(slurp(p.base / "elsewhere/keep.txt") == bytesOf(6, 20));
    }
    // A name that differs only in letter case from an existing one: the existing file's bytes are never lost.
    const Bytes other = bytesOf(7, 3000);
    put(p.root(1) / "a/F.TXT", other);
    auto o = h.restoreVersion("a/f.txt", v[1].id);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(copiesOf(p.root(1), other, "") >= size_t(1));
    CHECK(slurp(p.root(1) / "a/f.txt") == v1);
}

TEST(history_a_version_that_differs_only_in_the_executable_flag_sets_it) {
    if (!hasExecutableFlag()) return;
    Pair p("hist_exec");
    const Bytes b = bytesOf(330, 3000);
    put(p.root(0) / "run.sh", b);
    p.sync(0);
    p.tick();
    const int64_t then = p.now;
    p.tick(60000);
    setExecutable(p.root(0) / "run.sh", true);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "run.sh");
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() != 2) return;
    CHECK(fileFacts(p.root(1) / "run.sh").executable);
    // Back to the version without the flag: same bytes, the flag must go.
    auto o = h.restoreVersion("run.sh", v[1].id);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(!fileFacts(p.root(1) / "run.sh").executable);
    CHECK(slurp(p.root(1) / "run.sh") == b);
    // And forward again.
    CHECK(h.restoreVersion("run.sh", v[0].id).result == RestoreResult::Restored);
    CHECK(fileFacts(p.root(1) / "run.sh").executable);
    // The whole drive as of a moment sees the flag too.
    CHECK(h.restoreVersion("run.sh", v[0].id).result == RestoreResult::AlreadyThere);
    auto d = h.diffAsOf(then, "", false, nullptr);
    CHECK(d.ok());
    CHECK_EQ(d.value.goBackFiles, uint64_t(1));
    FolderRestore f = h.applyAsOf(then, "", ApplyOptions(), RestoreControl());
    CHECK_EQ(f.restored, uint64_t(1));
    CHECK(!fileFacts(p.root(1) / "run.sh").executable);
}

TEST(history_a_taken_kept_name_is_never_overwritten) {
    KeptRig r("hist_keptname");
    Pair &p = r.p;
    // The first two names the engine would try are taken by other files (same size, other bytes).
    std::vector<std::string> taken;
    for (int n = 1; n <= 2; ++n) {
        std::string name;
        CHECK(conflictNameFor("f.txt", "Desktop", p.now, n, name));
        taken.push_back(name);
        put(p.root(1) / name, bytesOf(400 + uint64_t(n), r.mine.size()));
    }
    History h(p.dev(1));
    auto o = h.restoreVersion("f.txt", r.first);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(!o.keptAs.empty());
    CHECK(o.keptAs != taken[0] && o.keptAs != taken[1]);
    CHECK(slurp(p.root(1) / o.keptAs) == r.mine);
    for (int n = 1; n <= 2; ++n) CHECK(slurp(p.root(1) / taken[size_t(n - 1)]) == bytesOf(400 + uint64_t(n), r.mine.size()));
    CHECK(slurp(p.root(1) / "f.txt") == r.v1);
}

TEST(history_checks_the_room_for_the_temporary_copy_when_the_state_is_on_another_disk) {
    Pair p("hist_space2");
    put(p.root(0) / "f.bin", bytesOf(340, 50000));
    p.sync(0);
    p.tick();
    put(p.root(0) / "f.bin", bytesOf(341, 50000));
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.bin");
    const fs::path folder = p.root(1), state = p.c[1].state;
    uint64_t stateAvailable = 1u << 20;   // far less than the file plus the 64 MB margin
    p.dev(1).hooks.freeSpace = [&](const fs::path &at) {
        FreeSpace s;
        s.known = true;
        if (at == state) {
            s.total = 300u << 20;
            s.available = stateAvailable;
        } else {
            s.total = 100u << 20;
            s.available = 50u << 20;
        }
        return s;
    };
    const uint64_t asked = p.dev(1).storeRequestCount();
    auto r = h.restoreVersion("f.bin", v[1].id);
    CHECK(r.result == RestoreResult::NoSpace);
    CHECK_EQ(p.dev(1).storeRequestCount(), asked);
    stateAvailable = 200u << 20;
    CHECK(h.restoreVersion("f.bin", v[1].id).result == RestoreResult::Restored);
    (void)folder;
}

// ---- review of Dec 1: what the queries say in the odd cases

TEST(history_a_renamed_file_shows_its_old_name_deleted_and_its_new_name_alive) {
    Pair p("hist_rename");
    const Bytes x = bytesOf(600, 7000);
    put(p.root(0) / "a.txt", x);
    p.sync(0);
    p.both();
    p.tick();
    fs::rename(p.root(0) / "a.txt", p.root(0) / "b.txt");
    p.sync(0);
    p.both();
    History h(p.dev(1));
    auto a = allVersions(h, "a.txt");
    auto b = allVersions(h, "b.txt");
    CHECK_EQ(a.size(), size_t(2));
    CHECK_EQ(b.size(), size_t(1));
    if (a.size() != 2 || b.size() != 1) return;
    CHECK(a[0].isDelete && !a[0].isCurrent);
    CHECK(!a[1].isDelete && a[1].size == 7000);
    CHECK(!b[0].isDelete && b[0].isCurrent && b[0].size == 7000);
    auto del = h.deleted("", DeletedCursor(), 10);
    CHECK(del.ok());
    CHECK_EQ(del.value.total, uint64_t(1));
    CHECK(del.value.items.size() == 1 && del.value.items[0].path == "a.txt");
}

TEST(history_a_conflict_copy_has_its_own_versions_and_the_original_keeps_its_own) {
    Pair p("hist_conflict");
    put(p.root(0) / "f.txt", bytesOf(610, 6000));
    p.both();
    p.tick();
    put(p.root(0) / "f.txt", bytesOf(611, 6100));   // both change it before either hears of the other
    put(p.root(1) / "f.txt", bytesOf(612, 6200));
    p.sync(0);
    p.tick();
    p.both();
    std::string copy;
    for (auto it = fs::directory_iterator(p.root(1)); it != fs::directory_iterator(); ++it)
        if (it->path().filename().string().find("(changed on") != std::string::npos) copy = it->path().filename().string();
    CHECK(!copy.empty());
    History h(p.dev(1));
    auto orig = allVersions(h, "f.txt");
    auto cp = allVersions(h, copy);
    CHECK(cp.size() == 1 && !cp[0].isDelete && cp[0].isCurrent);
    size_t current = 0;
    for (const VersionInfo &x : orig) current += x.isCurrent;
    CHECK_EQ(current, size_t(1));
    CHECK(orig.size() >= 2);
    for (const VersionInfo &x : orig) CHECK(x.id.sequence != 0);
        // The copy holds the version that lost the path: the original lists that version too, not as the current one.
    bool listed = false;
    for (const VersionInfo &x : orig)
        if (x.id == cp[0].id) listed = !x.isCurrent;
    CHECK(listed);
    CHECK(h.deleted("", DeletedCursor(), 10).value.total == 0);
}

TEST(history_a_deleted_then_recreated_path_lists_both_lines_in_time_order_and_is_not_deleted) {
    Pair p("hist_recreate");
    put(p.root(0) / "f.txt", bytesOf(620, 5000));
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
    p.sync(0);
    p.tick(2000);
    fs::remove(p.root(0) / "f.txt");
    p.sync(0);
    p.tick(2000);
    put(p.root(0) / "f.txt", bytesOf(621, 5500));
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(3));
    if (v.size() != 3) return;
    CHECK(!v[0].isDelete && v[0].isCurrent && v[0].size == 5500);
    CHECK(v[1].isDelete && !v[1].isCurrent);
    CHECK(!v[2].isDelete && v[2].size == 5000);
    CHECK(v[0].timeMs > v[1].timeMs && v[1].timeMs > v[2].timeMs);
    CHECK_EQ(v[2].replacedAtMs, v[1].timeMs);
    auto del = h.deleted("", DeletedCursor(), 10);
    CHECK_EQ(del.value.total, uint64_t(0));
    CHECK(del.value.items.empty());
}

TEST(history_equal_timestamps_keep_a_stable_order_and_paging_skips_and_repeats_nothing) {
    Pair p("hist_equal_time");
    for (int i = 0; i < 4; ++i) {
        put(p.root(0) / "f.txt", bytesOf(630 + uint64_t(i), 4000 + size_t(i) * 10));
        p.sync(0);   // the clock does not move: four versions with one timestamp
    }
    for (int i = 0; i < 5; ++i) put(p.root(0) / ("gone/g" + std::to_string(i) + ".txt"), bytesOf(640 + uint64_t(i), 100));
    p.sync(0);
    p.tick();
    fs::remove_all(p.root(0) / "gone");
    p.sync(0);
    p.both();
    History h(p.dev(1));
    auto all = allVersions(h, "f.txt");
    CHECK_EQ(all.size(), size_t(4));
    if (all.size() != 4) return;
    for (const VersionInfo &x : all) CHECK_EQ(x.timeMs, all[0].timeMs);
    for (int i = 0; i < 4; ++i) CHECK_EQ(all[size_t(i)].size, uint64_t(4030 - i * 10));   // newest write first
    auto again = allVersions(h, "f.txt");
    for (size_t i = 0; i < 4; ++i) CHECK(again[i].id == all[i].id);
    std::vector<VersionId> paged;
    for (uint64_t off = 0; off < 4; off += 3) {
        auto pg = h.versions("f.txt", off, 3);
        for (const VersionInfo &x : pg.value.items) paged.push_back(x.id);
    }
    CHECK_EQ(paged.size(), size_t(4));
    for (size_t i = 0; i < paged.size() && i < 4; ++i) CHECK(paged[i] == all[i].id);
    // Five files deleted in one batch: one deletion time, paged two at a time.
    std::set<std::string> seen;
    DeletedCursor cur;
    size_t pages = 0;
    for (;;) {
        auto pg = h.deleted("", cur, 2);
        CHECK(pg.ok());
        for (const DeletedFile &f : pg.value.items) CHECK(seen.insert(f.path).second);
        ++pages;
        if (!pg.value.more || pages > 10) break;
        cur = pg.value.next;
    }
    CHECK_EQ(seen.size(), size_t(5));
    CHECK_EQ(pages, size_t(3));
}

TEST(history_as_of_before_the_first_change_is_an_empty_drive_and_in_the_future_is_now) {
    Pair p("hist_asof_edges");
    put(p.root(0) / "a.txt", bytesOf(650, 3000));
    put(p.root(0) / "d/b.txt", bytesOf(651, 3100));
    p.sync(0);
    p.tick(5000);
    fs::remove(p.root(0) / "a.txt");
    put(p.root(0) / "d/c.txt", bytesOf(652, 200));
    p.both();
    History h(p.dev(1));
    auto before = h.diffAsOf(kStart - 1000, "", true, nullptr);
    CHECK(before.ok());
    CHECK_EQ(before.value.batchesAsOf, uint64_t(0));
    CHECK_EQ(before.value.sameFiles + before.value.goBackFiles + before.value.bringBackFiles, uint64_t(0));
    CHECK_EQ(before.value.newerFiles, uint64_t(2));   // everything now is newer than the empty drive: left alone
    FolderRestore none = h.applyAsOf(kStart - 1000, "", ApplyOptions());
    CHECK(none.status.ok());
    CHECK_EQ(none.restored + none.alreadyThere + none.otherFailures, uint64_t(0));
    CHECK(fs::exists(p.root(1) / "d/b.txt") && fs::exists(p.root(1) / "d/c.txt"));
    auto future = h.diffAsOf(p.now + 1000 * kDay, "", true, nullptr);
    CHECK(future.ok());
    CHECK_EQ(future.value.sameFiles, uint64_t(2));
    CHECK_EQ(future.value.goBackFiles + future.value.bringBackFiles + future.value.newerFiles, uint64_t(0));
    FolderRestore noop = h.applyAsOf(p.now + 1000 * kDay, "", ApplyOptions());
    CHECK_EQ(noop.restored, uint64_t(0));
    CHECK(!fs::exists(p.root(1) / "a.txt"));
}

TEST(history_says_may_not_be_available_never_that_it_is_when_this_computers_index_does_not_know) {
    Pair p("hist_stale_index");
    put(p.root(0) / "f.txt", bytesOf(660, 9000));
    p.sync(0);
    const std::string gone = p.mem.list("packs/", "", 100).value.front();   // the pack of the first version
    p.tick();
    put(p.root(0) / "f.txt", bytesOf(661, 9000));
    p.both();
    // This computer has no pack cache, and the pack of the first version is not in the bucket either: what it can
    // know of that version is that it cannot find its pieces; it must not say they are there.
    p.c[1].dev.reset();
    fs::remove_all(p.c[1].state / "cache" / "packs");
    p.mem.objects.erase(gone);
    p.start(1);
    History h(p.dev(1));
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() != 2) return;
    CHECK(v[1].available != Availability::Yes);
    CHECK(v[1].piecesMissing > 0);
    CHECK(v[0].available == Availability::Yes);
    auto del = h.deleted("", DeletedCursor(), 10);
    CHECK(del.ok());
    // With the packs checked, a pack this computer's index lists but the bucket lost is "No", not "Yes".
    p.both();
    History h0(p.dev(0));
    auto w = allVersions(h0, "f.txt");
    CHECK(w.size() == 2 && w[1].available == Availability::No);
}

// ---- review of Dec 1: a computer whose clock is hours behind

TEST(history_orders_versions_by_the_drive_clock_and_picks_as_of_by_wall_time) {
    Pair p("hist_skew");
    const int64_t kBehind = 5 * 3600 * 1000;
    put(p.root(0) / "f.txt", bytesOf(670, 4000));
    p.both();
    p.tick(60000);
    // Computer B's clock is five hours behind; it reads A's version, then publishes its own after it.
    p.dev(1).hooks.clock = [&p, kBehind]() { return p.now - kBehind; };
    put(p.root(1) / "f.txt", bytesOf(671, 4100));
    p.sync(1);
    p.sync(0);
    History h(p.dev(0));
    auto v = allVersions(h, "f.txt");
    CHECK_EQ(v.size(), size_t(2));
    if (v.size() != 2) return;
    // The newest version is the one written last in the drive's own order, though its timestamp is earlier.
    CHECK_EQ(v[0].size, uint64_t(4100));
    CHECK(v[0].isCurrent);
    CHECK(v[0].timeMs < v[1].timeMs);
    // "As of" goes by the wall-clock time stored in each batch: a moment between the two stamps holds B's version only.
    const int64_t between = v[0].timeMs + 1000;
    auto d = h.diffAsOf(between, "", false, nullptr);
    CHECK(d.ok());
    CHECK_EQ(d.value.batchesAsOf, uint64_t(1));
    CHECK_EQ(d.value.sameFiles, uint64_t(1));   // B's version is the file now
    auto early = h.diffAsOf(v[0].timeMs - 1000, "", false, nullptr);
    CHECK_EQ(early.value.batchesAsOf, uint64_t(0));
}

// ---- what the queries cost on a big drive

SLOW_TEST(history_query_costs_on_a_100000_file_drive) {
    const fs::path base = fs::path(JD_TEST_TMP) / "hist_big";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base / "a");
    MemStore mem;
    int64_t now = kStart;
    Device::Options o;
    o.reserveBytes = 1 << 20;
    o.packTarget = 64 * 1024;   // about 300 packs for 100,000 files of 200 bytes
    o.displayName = "Laptop";
    const size_t kFiles = 100000;
    {
        for (size_t i = 0; i < kFiles; ++i) {
            const fs::path f = base / "a" / ("d" + std::to_string(i / 1000)) / ("f" + std::to_string(i) + ".txt");
            if (i % 1000 == 0) fs::create_directories(f.parent_path());
            std::ofstream out(f, std::ios::binary);
            const Bytes b = bytesOf(i + 1, 150 + i % 100);
            out.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
        }
        Device a(mem, base / "a", base / "a-state", o);
        a.hooks.clock = [&]() { return now; };
        auto p = a.publish();
        CHECK(p.ok());
        CHECK_EQ(p.value.putsJournaled, uint64_t(kFiles));
        now += 1000;
        for (size_t i = 0; i < 2000; ++i) fs::remove(base / "a" / ("d" + std::to_string(i / 1000)) / ("f" + std::to_string(i) + ".txt"));
        CHECK(a.publish().ok());
        // Another computer that has the journals and no pack indexes: the worst case for a first question.
        Device::Options ob = o;
        ob.displayName = "Desktop";
        fs::create_directories(base / "b");
        CountingStore counted(mem);
        Device b(counted, base / "b", base / "b-state", ob);
        b.hooks.clock = [&]() { return now; };
        CHECK(b.open().ok());
        const uint64_t afterOpen = b.storeRequestCount();
        History h(b);
        HistoryOptions ho;
        ho.packsExist = false;
        h.setOptions(ho);
        auto v = h.versions("d50/f50500.txt", 0, 25);
        CHECK(v.ok() && v.value.items.size() == 1);
        std::printf("  COST versions of one file, indexes unread: %llu requests (%llu bytes)\n", (unsigned long long)v.value.cost.requests, (unsigned long long)v.value.cost.bytesDownloaded);
        // A computer with no pack cache reads the index of each pack the file's batch announced until it finds the pieces (two requests each).
        CHECK(v.value.cost.requests <= 2 * mem.list("packs/", "", 100000).value.size());
        CHECK(v.value.cost.requests % 2 == 0);
        auto v2 = h.versions("d50/f50500.txt", 0, 25);
        std::printf("  COST the same again: %llu requests\n", (unsigned long long)v2.value.cost.requests);
        CHECK_EQ(v2.value.cost.requests, uint64_t(0));
        auto del = h.deleted("", DeletedCursor(), 25);
        CHECK(del.ok());
        CHECK_EQ(del.value.total, uint64_t(2000));
        CHECK_EQ(del.value.items.size(), size_t(25));
        std::printf("  COST first page of 25 deleted files (of 2,000): %llu requests (%llu bytes)\n", (unsigned long long)del.value.cost.requests, (unsigned long long)del.value.cost.bytesDownloaded);
        CHECK(del.value.cost.requests <= 2 * 25);
        ho.packsExist = true;
        h.setOptions(ho);
        auto del2 = h.deleted("", del.value.next, 25);
        std::printf("  COST next page with the packs checked: %llu requests\n", (unsigned long long)del2.value.cost.requests);
        CHECK(del2.value.cost.requests <= 4 * 25);
        ho.packsExist = false;
        h.setOptions(ho);
        uint64_t items = 0;
        auto d = h.diffAsOf(kStart + 500, "", false, [&](const DiffItem &) { ++items; return true; });
        CHECK(d.ok());
        CHECK_EQ(d.value.sameFiles, uint64_t(kFiles - 2000));
        CHECK_EQ(d.value.bringBackFiles, uint64_t(2000));   // the files deleted since come back
        std::printf("  COST the drive as of a moment against now (%llu files as of then, 2,000 deleted since): %llu requests (%llu bytes), view about %llu MB\n",
                    (unsigned long long)(d.value.sameFiles + d.value.bringBackFiles), (unsigned long long)d.value.cost.requests, (unsigned long long)d.value.cost.bytesDownloaded,
                    (unsigned long long)(d.value.peakIndexBytes >> 20));
        std::printf("  COST that view held %llu entries at its peak (%llu bytes)\n", (unsigned long long)d.value.peakEntries, (unsigned long long)d.value.peakIndexBytes);
        CHECK(d.value.peakEntries <= 3 * uint64_t(kFiles));   // a version and a path each: grows with the history, see the Dec 1 report
        CHECK(d.value.peakIndexBytes < (uint64_t(512) << 20));
        (void)afterOpen;
        const uint64_t packs = mem.list("packs/", "", 100000).value.size();
        CHECK(d.value.cost.requests <= 2 * packs);   // two per pack at the very most
        CHECK_EQ(d.value.cost.bytesDownloaded < (uint64_t(8) << 20), true);
        std::printf("  COST packs on this drive: %zu\n", mem.list("packs/", "", 100000).value.size());
    }
    fs::remove_all(base, ec);
}

// ---- names over 200 bytes (seed 30547): the second name of a long file is a folder, and nothing refuses

TEST(history_a_restore_over_a_file_with_a_255_byte_name_gives_the_old_file_a_second_name) {
    const std::string leaf = std::string(251, 'a') + ".txt";
    for (const bool changed : {false, true}) {
        Pair p(std::string("hist_long255_") + (changed ? "changed" : "same"));
        const Bytes v1 = bytesOf(200, 9000), v2 = bytesOf(201, 9100), mine = bytesOf(202, 300);
        put(p.root(0) / leaf, v1);
        p.sync(0);
        p.tick();
        put(p.root(0) / leaf, v2);
        p.both();
        History h(p.dev(1));
        auto v = allVersions(h, leaf);
        CHECK_EQ(v.size(), size_t(2));
        if (changed) put(p.root(1) / leaf, mine);
        auto o = h.restoreVersion(leaf, v[1].id);
        CHECK(o.result == RestoreResult::Restored);
        CHECK(slurp(p.root(1) / leaf) == v1);
        CHECK(leftovers(p.root(1)).empty());
        if (changed) {
            CHECK(!o.keptAs.empty());
            CHECK(o.keptAs.size() <= 255 + 0);
            CHECK(validPath(o.keptAs));
            CHECK(slurp(p.root(1) / fs::u8path(o.keptAs)) == mine);
        } else {
            CHECK(o.keptAs.empty());
        }
    }
}

TEST(history_the_second_name_keeps_the_plain_form_up_to_217_bytes_and_uses_a_folder_beyond) {
    const std::string id8 = "0123abcd";
    const uint64_t big = ~uint64_t(0);
    for (const size_t n : {size_t(200), size_t(217), size_t(218), size_t(255)}) {
        const fs::path dest = fs::path("/x") / fs::u8path(std::string(n, 'a'));
        const fs::path q = asidePath(dest, id8, big, 4096);
        CHECK(!q.empty());
        const std::string name = q.filename().u8string();
        CHECK(name.size() <= 255);
        if (n <= 217) {
            CHECK(q.parent_path() == dest.parent_path());
            std::string leaf;
            CHECK(asideLeaf(name, id8, leaf) && leaf == dest.filename().u8string());
        } else {
            CHECK(asideFolder(q.parent_path().filename().u8string(), id8));
            CHECK(q.parent_path().filename().u8string().size() <= 255);
            CHECK(name == dest.filename().u8string());
        }
    }
    // A path too near the limit has no room for the folder: nothing is made, and the caller says so.
    const std::string deep = "/" + std::string(3810, 'd') + "/" + std::string(255, 'a');  // 4067 bytes: valid, but no room for 39 more
    CHECK(asidePath(fs::u8path(deep), id8, 1, kMaxPathBytes).empty());
    const std::string nearly = "/" + std::string(3790, 'd') + "/" + std::string(255, 'a');  // 4047: the folder form still fits
    CHECK(!asidePath(fs::u8path(nearly), id8, 1, kMaxPathBytes).empty());
}

TEST(history_a_restore_that_cannot_make_room_for_the_second_name_says_so_in_plain_words) {
    const std::string leaf = std::string(251, 'a') + ".txt";
    Pair p("hist_long_toodeep");
    const Bytes v1 = bytesOf(210, 5000), v2 = bytesOf(211, 5100);
    put(p.root(0) / leaf, v1);
    p.sync(0);
    p.tick();
    put(p.root(0) / leaf, v2);
    p.both();
    History h(p.dev(1));
    auto v = allVersions(h, leaf);
    h.testPathLimit = 100;  // as if the folder were already deep
    auto o = h.restoreVersion(leaf, v[1].id);
    CHECK(o.result == RestoreResult::Failed);
    CHECK_EQ(o.detail, std::string("the path is too long to give the old file a second name"));
    CHECK(slurp(p.root(1) / leaf) == v2);
    CHECK(leftovers(p.root(1)).empty());
}
