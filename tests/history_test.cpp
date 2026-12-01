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

// One drive with two computers, A and B, and a clock the test moves.
struct Pair {
    fs::path base;
    MemStore mem;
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
        c[i].dev.reset(new Device(mem, c[i].root, c[i].state, o));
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
        (void)afterOpen;
        const uint64_t packs = mem.list("packs/", "", 100000).value.size();
        CHECK(d.value.cost.requests <= 2 * packs);   // two per pack at the very most
        CHECK_EQ(d.value.cost.bytesDownloaded < (uint64_t(8) << 20), true);
        std::printf("  COST packs on this drive: %zu\n", mem.list("packs/", "", 100000).value.size());
    }
    fs::remove_all(base, ec);
}
