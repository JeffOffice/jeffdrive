// Online-only files, restore of a version over an online-only name (design 4.8, C12): adoptAsEdit. The restored file is recorded as an edit based on the
// drive's head (one new version, no conflict copy), the H line is written before the placement, and a stop at any point loses nothing.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "freedindex.h"
#include "history.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"

namespace jd {
struct DeviceAdoptAccess {
    static bool hasEntry(Device &d, const std::string &p) { return d.snap_.files.count(p) != 0; }
    static void park(Device &d, const std::string &p) { d.parked_[p] = d.folder_ / ".parked-by-the-test"; }
    static void lose(Device &d, const std::string &p) { d.snap_.files.erase(p); }
    static bool unverified(Device &d, const std::string &p) { auto it = d.snap_.files.find(p); return it != d.snap_.files.end() && it->second.unverified && it->second.recordedAtMs == 0; }
};
}  // namespace jd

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
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct Node {
    fs::path root, state;
    ObjectStore *store;
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, bool folderChoice = false)
        : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        options.displayName = name;
        options.reserveBytes = 1 << 20;
        options.packTarget = 1 << 20;
        options.folderChoice = folderChoice;
        fs::create_directories(root);
        restart();
    }
    void restart() { dev.reset(new Device(*store, root, state, options)); }
    PullSummary sync() {
        auto p = dev->publish();
        CHECK(p.ok());
        auto g = dev->pull();
        CHECK(g.ok());
        return g.value;
    }
};

std::vector<SpareLine> indexOf(Node &n) { return readFreedIndex(freedIndexPath(n.root, n.dev->id())).lines; }

// The newest line of the path (0: none).
char newestKind(Node &n, const std::string &path) {
    char k = 0;
    for (const SpareLine &l : indexOf(n))
        if (l.path == path && l.kind != 'R') k = l.kind;
    return k;
}

size_t ownPuts(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    size_t n = 0;
    for (const Batch &b : reader.readAfter(id, 0).value)
        for (const Change &c : b.changes) n += c.kind == Change::Put;
    return n;
}

const Bytes kPlan = randomBytes(1, 20000);
const Bytes kBig = randomBytes(2, 300000);
const Bytes kNew = randomBytes(3, 40000);
const Bytes kOther = randomBytes(4, 5000);

// A on a keep-everything computer with Work/plan.txt and Photos/big.bin; B chooses folders, keeps Work, and has pulled: Photos/big.bin is online-only.
struct Pair {
    fs::path base;
    MemStore mem;
    std::unique_ptr<Node> a, b;
    explicit Pair(const std::string &name) {
        base = freshDir(name);
        a.reset(new Node(base, "A", mem));
        writeFile(a->root / "Work" / "plan.txt", kPlan);
        writeFile(a->root / "Photos" / "big.bin", kBig);
        a->sync();
        b.reset(new Node(base, "B", mem, true));
        CHECK(b->dev->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
        b->sync();
        CHECK(!fs::exists(b->root / "Photos" / "big.bin"));
    }
};


}  // namespace

namespace {
const std::string kPath = "Photos/big.bin";

// B holds Photos/big.bin online-only, and the drive has two versions of it: kBig (old) and kNew (the head). B restores the old one.
struct Two {
    Pair p;
    VersionId oldV, headV;
    explicit Two(const std::string &name) : p(name) {
        writeFile(p.a->root / "Photos" / "big.bin", kNew);
        p.a->sync();
        p.b->sync();
        CHECK(!fs::exists(p.b->root / kPath));
        History h(*p.b->dev);
        auto page = h.versions(kPath, 0, 100);
        CHECK(page.ok());
        for (const VersionInfo &v : page.value.items) {
            if (v.isCurrent) headV = v.id;
            else if (!v.isDelete) oldV = v.id;
        }
        CHECK(!oldV.none() && !headV.none());
    }
    RestoreOutcome restore(std::function<bool(const std::string &, const std::string &)> kill = nullptr) {
        History h(*p.b->dev);
        h.killAt = kill;
        return h.restoreVersion(kPath, oldV);
    }
    size_t conflictCopies() {
        size_t n = 0;
        for (Node *x : {p.a.get(), p.b.get()})
            for (auto &e : fs::recursive_directory_iterator(x->root))
                n += e.path().filename().string().find(" (changed on ") != std::string::npos;
        return n;
    }
    // This computer's own puts at the path, with each one's base.
    std::vector<VersionId> basesOfPuts(Node &n) {
        std::vector<VersionId> out;
        JournalReader reader(p.mem);
        for (const Batch &b : reader.readAfter(n.dev->id(), 0).value)
            for (const Change &c : b.changes)
                if (c.kind == Change::Put && c.path == kPath) out.push_back(c.base);
        return out;
    }
};
}  // namespace

TEST(restore_over_an_online_only_name_is_one_new_version_based_on_the_head) {
    Two t("adopt_basic");
    Node &b = *t.p.b;
    auto o = t.restore();
    CHECK(o.result == RestoreResult::Restored);
    CHECK(readFile(b.root / "Photos" / "big.bin") == kBig);  // (the old version downloaded, like a hydrate)
    CHECK(DeviceAdoptAccess::hasEntry(*b.dev, kPath));
    CHECK(DeviceAdoptAccess::unverified(*b.dev, kPath));
    CHECK_EQ(b.dev->onlineList().total, uint64_t(0));
    auto pub = b.dev->publish();
    CHECK(pub.ok());
    CHECK_EQ(pub.value.putsJournaled, uint64_t(1));
    const std::vector<VersionId> bases = t.basesOfPuts(b);
    CHECK_EQ(bases.size(), size_t(1));
    CHECK(bases[0] == t.headV);  // an edit of the head: not a no-base put, and no conflict
    t.p.a->sync();
    CHECK(readFile(t.p.a->root / "Photos" / "big.bin") == kBig);
    CHECK_EQ(t.conflictCopies(), size_t(0));
    // The file is the person's now: it stays on the disk and current.
    CHECK(readFile(b.root / "Photos" / "big.bin") == kBig);
}

TEST(restore_of_the_head_over_an_online_only_name_is_adopted_with_no_new_version) {
    Two t("adopt_head");
    Node &b = *t.p.b;
    History h(*b.dev);
    auto o = h.restoreVersion(kPath, t.headV);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(readFile(b.root / "Photos" / "big.bin") == kNew);
    auto pub = b.dev->publish();
    CHECK(pub.ok());
    CHECK_EQ(pub.value.putsJournaled, uint64_t(0));
    CHECK_EQ(t.basesOfPuts(b).size(), size_t(0));
    CHECK_EQ(t.conflictCopies(), size_t(0));
}

size_t conflictCopiesOf(Pair &p) {
    size_t n = 0;
    for (Node *x : {p.a.get(), p.b.get()})
        for (auto &e : fs::recursive_directory_iterator(x->root))
            n += e.path().filename().string().find(" (changed on ") != std::string::npos;
    return n;
}

// The drive has two versions with the same bytes: the old one without the executable flag, the head with it. B holds the name online-only.
struct Flag {
    Pair p;
    VersionId oldV, headV;
    explicit Flag(const std::string &name) : p(name) {
        setExecutable(p.a->root / "Photos" / "big.bin", true);  // (the same bytes: only the flag changes)
        p.a->sync();
        p.b->sync();
        CHECK(!fs::exists(p.b->root / kPath));
        History h(*p.b->dev);
        auto page = h.versions(kPath, 0, 100);
        CHECK(page.ok());
        for (const VersionInfo &v : page.value.items) {
            if (v.isCurrent) headV = v.id;
            else if (!v.isDelete) oldV = v.id;
        }
        CHECK(!oldV.none() && !headV.none());
    }
};

TEST(restore_of_the_same_bytes_with_the_other_flag_over_an_online_only_name_publishes_the_flag) {
    if (!hasExecutableFlag()) return;
    Flag t("adopt_flag");
    Node &b = *t.p.b;
    History h(*b.dev);
    auto o = h.restoreVersion(kPath, t.oldV);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(!fileFacts(b.root / "Photos" / "big.bin").executable);
    auto pub = b.dev->publish();
    CHECK(pub.ok());
    CHECK_EQ(pub.value.putsJournaled, uint64_t(1));
    t.p.a->sync();
    CHECK(readFile(t.p.a->root / "Photos" / "big.bin") == kBig);
    CHECK(!fileFacts(t.p.a->root / "Photos" / "big.bin").executable);
    CHECK(!fileFacts(b.root / "Photos" / "big.bin").executable);
    History ha(*t.p.a->dev);
    auto page = ha.versions(kPath, 0, 100);
    CHECK(page.ok());
    bool headChecked = false;
    for (const VersionInfo &v : page.value.items)
        if (v.isCurrent) {
            headChecked = true;
            CHECK(!(v.id == t.headV));
        }
    CHECK(headChecked);
    CHECK(!t.p.a->dev->knownDriveState().files.at(kPath).executable);
    CHECK_EQ(conflictCopiesOf(t.p), size_t(0));
}

TEST(restore_of_the_other_flag_killed_after_the_placement_still_publishes_the_flag) {
    if (!hasExecutableFlag()) return;
    for (const char *point : {"placed", "adopted"}) {
        Flag t(std::string("adopt_flag_kill_") + point);
        Node &b = *t.p.b;
        History h(*b.dev);
        h.killAt = [&](const std::string &at, const std::string &) { return at == point; };
        CHECK(h.restoreVersion(kPath, t.oldV).result == RestoreResult::Killed);
        b.restart();
        CHECK(b.dev->open().ok());
        CHECK(b.dev->publish().ok());
        t.p.a->sync();
        CHECK(readFile(t.p.a->root / "Photos" / "big.bin") == kBig);
        CHECK(!fileFacts(t.p.a->root / "Photos" / "big.bin").executable);
        CHECK(!fileFacts(b.root / "Photos" / "big.bin").executable);
        CHECK(!t.p.a->dev->knownDriveState().files.at(kPath).executable);
        CHECK_EQ(conflictCopiesOf(t.p), size_t(0));
    }
}

TEST(restore_writes_the_h_line_before_the_placement_and_names_the_head) {
    Two t("adopt_hline");
    Node &b = *t.p.b;
    bool seen = false, lineThere = false, fileThere = true;
    auto o = t.restore([&](const std::string &point, const std::string &) {
        if (point != "hline") return false;
        seen = true;
        fileThere = fs::exists(b.root / "Photos" / "big.bin");
        for (const SpareLine &l : indexOf(b))
            if (l.kind == 'H' && l.path == kPath && l.version == t.headV && l.size == kBig.size()) lineThere = true;
        return false;
    });
    CHECK(o.result == RestoreResult::Restored);
    CHECK(seen);
    CHECK(lineThere);
    CHECK(!fileThere);
}

TEST(restore_killed_between_the_h_line_and_the_placement_loses_nothing) {
    Two t("adopt_kill_hline");
    Node &b = *t.p.b;
    auto o = t.restore([](const std::string &point, const std::string &) { return point == "hline"; });
    CHECK(o.result == RestoreResult::Killed);
    CHECK(!fs::exists(b.root / "Photos" / "big.bin"));
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(!fs::exists(b.root / "Photos" / "big.bin"));
    CHECK(b.dev->isOnlineOnly(kPath));  // (the line names a file that was never placed: dropped)
    CHECK(b.dev->publish().ok());
    CHECK_EQ(t.basesOfPuts(b).size(), size_t(0));
    CHECK(t.restore().result == RestoreResult::Restored);  // a new try works
    CHECK(b.dev->publish().ok());
    CHECK_EQ(t.basesOfPuts(b).size(), size_t(1));
    CHECK_EQ(t.conflictCopies(), size_t(0));
}

TEST(restore_killed_after_the_placement_makes_an_edit_of_the_head_and_no_conflict_copy) {
    for (const char *point : {"placed", "adopted"}) {
        Two t(std::string("adopt_kill_") + point);
        Node &b = *t.p.b;
        auto o = t.restore([&](const std::string &at, const std::string &) { return at == point; });
        CHECK(o.result == RestoreResult::Killed);
        CHECK(readFile(b.root / "Photos" / "big.bin") == kBig);  // (the file is in place, the record may not be)
        b.restart();
        CHECK(b.dev->open().ok());  // (the H line gives the entry back: the file has its facts)
        if (!DeviceAdoptAccess::hasEntry(*b.dev, kPath)) std::cerr << "no entry after the stop at " << point << std::endl;
        CHECK(DeviceAdoptAccess::hasEntry(*b.dev, kPath));
        auto pub = b.dev->publish();
        CHECK(pub.ok());
        const std::vector<VersionId> bases = t.basesOfPuts(b);
        CHECK_EQ(bases.size(), size_t(1));
        CHECK(bases[0] == t.headV);
        t.p.a->sync();
        CHECK(readFile(t.p.a->root / "Photos" / "big.bin") == kBig);
        CHECK_EQ(t.conflictCopies(), size_t(0));
    }
}

TEST(restore_killed_before_the_placement_leaves_the_name_online_only) {
    for (const char *point : {"fetched", "staged", "settled"}) {
        Two t(std::string("adopt_kill_") + point);
        Node &b = *t.p.b;
        auto o = t.restore([&](const std::string &at, const std::string &) { return at == point; });
        CHECK(o.result == RestoreResult::Killed);
        CHECK(!fs::exists(b.root / "Photos" / "big.bin"));
        b.restart();
        CHECK(b.dev->open().ok());
        CHECK(b.dev->publish().ok());
        CHECK_EQ(t.basesOfPuts(b).size(), size_t(0));
        CHECK(b.dev->isOnlineOnly(kPath));
        CHECK(t.restore().result == RestoreResult::Restored);
        CHECK(b.dev->publish().ok());
        CHECK_EQ(t.basesOfPuts(b).size(), size_t(1));
        CHECK_EQ(t.conflictCopies(), size_t(0));
    }
}

TEST(restore_over_a_resident_file_writes_no_h_line_and_adopts_nothing) {
    Pair p("adopt_resident");
    writeFile(p.a->root / "Work" / "plan.txt", kNew);
    p.a->sync();
    p.b->sync();
    History h(*p.b->dev);
    auto page = h.versions("Work/plan.txt", 0, 100);
    VersionId old;
    for (const VersionInfo &v : page.value.items)
        if (!v.isCurrent && !v.isDelete) old = v.id;
    CHECK(!old.none());
    auto countH = [&]() {
        size_t n = 0;
        for (const SpareLine &l : indexOf(*p.b))
            if (l.kind == 'H' && l.path == "Work/plan.txt") ++n;
        return n;
    };
    const size_t before = countH();  // (the pull's own lines)
    auto o = h.restoreVersion("Work/plan.txt", old);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(readFile(p.b->root / "Work" / "plan.txt") == kPlan);
    CHECK_EQ(countH(), before);
    CHECK(!DeviceAdoptAccess::unverified(*p.b->dev, "Work/plan.txt"));
}

TEST(restore_on_a_computer_with_the_feature_off_is_as_it_was) {
    Pair p("adopt_off");
    writeFile(p.a->root / "Photos" / "big.bin", kNew);
    p.a->sync();
    Node c(p.base, "C", p.mem);
    c.sync();
    History h(*c.dev);
    auto page = h.versions(kPath, 0, 100);
    VersionId old;
    for (const VersionInfo &v : page.value.items)
        if (!v.isCurrent && !v.isDelete) old = v.id;
    CHECK(!old.none());
    fs::remove(c.root / "Photos" / "big.bin");
    CHECK(c.dev->publish().ok());  // (a person deleted it: no entry, and the drive has no file)
    auto o = h.restoreVersion(kPath, old);
    CHECK(o.result == RestoreResult::Restored);
    CHECK(!fs::exists(freedIndexPath(c.root, c.dev->id())));
    CHECK(!c.dev->oo());
    CHECK(!DeviceAdoptAccess::unverified(*c.dev, kPath));
    CHECK(!c.dev->adoptAsEdit(kPath));
}

// MUST 1 (C14: isOnlineOnly is the only predicate): a parked name in a kept folder has no entry and the drive has a head, but it is not online-only:
// the restore takes the old path (no H line, no adoption).
TEST(restore_over_a_parked_name_in_a_kept_folder_adopts_nothing) {
    Pair p("adopt_parked");
    const std::string path = "Work/new.txt";
    writeFile(p.a->root / path, kPlan);
    p.a->sync();
    writeFile(p.a->root / path, kNew);
    p.a->sync();
    p.b->sync();
    CHECK(DeviceAdoptAccess::hasEntry(*p.b->dev, path));
    DeviceAdoptAccess::lose(*p.b->dev, path);
    fs::remove(p.b->root / path);
    DeviceAdoptAccess::park(*p.b->dev, path);
    CHECK(!DeviceAdoptAccess::hasEntry(*p.b->dev, path));
    CHECK(!p.b->dev->isOnlineOnly(path));
    History h(*p.b->dev);
    auto page = h.versions(path, 0, 100);
    CHECK(page.ok());
    VersionId old;
    for (const VersionInfo &v : page.value.items)
        if (!v.isCurrent && !v.isDelete) old = v.id;
    CHECK(!old.none());
    auto countH = [&]() {
        size_t n = 0;
        for (const SpareLine &l : indexOf(*p.b))
            if (l.kind == 'H' && l.path == path) ++n;
        return n;
    };
    const size_t before = countH();
    auto o = h.restoreVersion(path, old);
    CHECK(o.result == RestoreResult::Restored);
    CHECK_EQ(countH(), before);
    CHECK(!DeviceAdoptAccess::unverified(*p.b->dev, path));
}

// SHOULD 3: when the record of the restored file cannot be made (the file went just after it was put in place), the restore says it did not finish.
TEST(restore_reports_a_file_it_could_not_record_as_not_finished) {
    Two t("adopt_unrecorded");
    Node &b = *t.p.b;
    auto o = t.restore([&](const std::string &point, const std::string &) {
        if (point == "inplace") fs::remove(b.root / "Photos" / "big.bin");
        return false;
    });
    CHECK(o.result == RestoreResult::Failed);
    CHECK(!o.detail.empty());
    CHECK(!DeviceAdoptAccess::hasEntry(*b.dev, kPath));
}

// SHOULD 5: another computer changes the name between the H line and the start-up reconcile: the restored file is an edit of the OLD head, so the
// publish finds a conflict and keeps both files.
TEST(restore_killed_at_placed_then_the_head_moves_keeps_both_as_a_conflict_copy) {
    Two t("adopt_headmoves");
    Node &b = *t.p.b;
    auto o = t.restore([](const std::string &point, const std::string &) { return point == "placed"; });
    CHECK(o.result == RestoreResult::Killed);
    writeFile(t.p.a->root / "Photos" / "big.bin", kOther);
    t.p.a->sync();  // (the head moves)
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(DeviceAdoptAccess::hasEntry(*b.dev, kPath));
    t.p.b->sync();
    t.p.a->sync();
    t.p.b->sync();
    CHECK_EQ(t.conflictCopies(), size_t(2));  // (one copy on each computer's folder)
    auto has = [&](Node &n, const Bytes &want) {
        for (auto &e : fs::recursive_directory_iterator(n.root))
            if (e.is_regular_file() && e.path().parent_path().filename() == "Photos" && readFile(e.path()) == want) return true;
        return false;
    };
    for (Node *n : {t.p.a.get(), t.p.b.get()}) {
        CHECK(has(*n, kBig));
        CHECK(has(*n, kOther));
    }
}

// SHOULD 5: after a stop at "placed" the person writes other bytes of the same size and sets the same time: the file is published as an edit.
TEST(restore_killed_at_placed_then_same_size_and_time_but_other_bytes_is_published_as_an_edit) {
    Two t("adopt_sametime");
    Node &b = *t.p.b;
    auto o = t.restore([](const std::string &point, const std::string &) { return point == "placed"; });
    CHECK(o.result == RestoreResult::Killed);
    const fs::path f = b.root / "Photos" / "big.bin";
    const FileFacts facts = fileFacts(f);
    Bytes other = randomBytes(99, kBig.size());
    CHECK(other != kBig);
    {
        std::ofstream out(f, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(other.data()), std::streamsize(other.size()));
    }
    setModifiedTime(f, facts.mtimeMs);
    CHECK_EQ(fileFacts(f).size, facts.size);
    CHECK_EQ(fileFacts(f).mtimeMs, facts.mtimeMs);
    b.restart();
    CHECK(b.dev->open().ok());
    auto pub = b.dev->publish();
    CHECK(pub.ok());
    CHECK_EQ(pub.value.putsJournaled, uint64_t(1));
    const std::vector<VersionId> bases = t.basesOfPuts(b);
    CHECK_EQ(bases.size(), size_t(1));
    CHECK(bases[0] == t.headV);
    t.p.a->sync();
    CHECK(readFile(t.p.a->root / "Photos" / "big.bin") == other);
    CHECK_EQ(t.conflictCopies(), size_t(0));
}
