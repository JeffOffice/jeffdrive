// Version history, deleted files, restore to a day: engine/history.h.
#include <chrono>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "history.h"
#include "memstore.h"
#include "platform.h"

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
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_.put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return inner_.putIfAbsent(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { return down(k) ? bad<jd::Bytes>() : inner_.get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return down(k) ? bad<jd::Bytes>() : inner_.getRange(k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return down(k) ? bad<jd::Tail>() : inner_.getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override { return down(k) ? bad<bool>() : inner_.exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    jd::Status remove(const std::string &k) override { return inner_.remove(k); }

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

}  // namespace

// ---- H1: versions of one path

TEST(history_lists_the_versions_of_a_path_newest_first) {
    Pair p("hist_versions");
    put(p.root(0) / "f.txt", bytesOf(1, 5000));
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
    History h(p.dev(0));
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

// ---- H1: deleted files

TEST(history_lists_deleted_files_and_leaves_out_recreated_ones) {
    Pair p("hist_deleted");
    for (int i = 0; i < 5; ++i) put(p.root(0) / "docs" / ("n" + std::to_string(i) + ".txt"), bytesOf(50 + uint64_t(i), 1000 + size_t(i)));
    put(p.root(0) / "other.txt", bytesOf(60, 900));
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
