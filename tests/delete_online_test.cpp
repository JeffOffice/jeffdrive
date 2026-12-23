// Online-only files, "remove from the drive" (design 4.8, C9): isOnlineOnly and deleteOnline. An ordinary journal Delete based on the listed
// version, refused while the empty-folder hold stands and under policy lost, allowed under the unsure marker, a changed head or a head whose pieces are
// gone is skipped, written in batches and stoppable between them.
#include <filesystem>
#include <fstream>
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
struct DeviceLostEntryAccess {
    static void lose(Device &d, const std::string &p) { d.snap_.files.erase(p); }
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
OnlineFile listed(Node &n, const std::string &path) {
    for (const OnlineFile &f : n.dev->onlineList().files)
        if (f.path == path) return f;
    CHECK(false);
    return OnlineFile();
}
OnlineDelete ask(Node &n, const std::string &path) { return {path, listed(n, path).version}; }
bool deletedListed(Node &n, const std::string &path) {
    History h(*n.dev);
    DeletedCursor cur;
    auto page = h.deleted("", cur, 500);
    CHECK(page.ok());
    for (const DeletedFile &f : page.value.items)
        if (f.path == path) return true;
    return false;
}
}  // namespace

TEST(is_online_only_is_the_list_s_predicate) {
    Pair p("delo_pred");
    CHECK(p.b->dev->isOnlineOnly("Photos/big.bin"));
    CHECK(!p.b->dev->isOnlineOnly("Work/plan.txt"));      // kept and resident
    CHECK(!p.b->dev->isOnlineOnly("Photos/nothing.bin"));  // not a drive file
    CHECK(!p.a->dev->isOnlineOnly("Photos/big.bin"));      // oo() is false there
    writeFile(p.a->root / "Photos" / "two.bin", kOther);
    p.a->sync();
    p.b->sync();
    CHECK(p.b->dev->isOnlineOnly("Photos/two.bin"));
    p.b->dev->setLeaveOut({"two.*"});
    CHECK(!p.b->dev->isOnlineOnly("Photos/two.bin"));      // left out
    CHECK(p.b->dev->hydrate({"Photos/big.bin"}).ok());
    CHECK(!p.b->dev->isOnlineOnly("Photos/big.bin"));      // it has an entry now
}

TEST(delete_online_removes_the_file_from_the_drive_and_lists_it_as_deleted) {
    Pair p("delo_basic");
    Node &b = *p.b;
    auto r = b.dev->deleteOnline({ask(b, "Photos/big.bin")});
    CHECK(r.ok());
    CHECK(r.value.refused.empty());
    CHECK(r.value.results[0] == OnlineDeleteResult::Deleted);
    CHECK_EQ(r.value.deleted, uint64_t(1));
    CHECK_EQ(r.value.deletedBytes, uint64_t(kBig.size()));
    CHECK_EQ(b.dev->onlineList().total, uint64_t(0));
    CHECK(deletedListed(b, "Photos/big.bin"));
    // A sees the delete, and Deleted Files brings the file back from the drive.
    p.a->sync();
    CHECK(!fs::exists(p.a->root / "Photos" / "big.bin"));
    CHECK(deletedListed(*p.a, "Photos/big.bin"));
    History h(*p.a->dev);
    auto back = h.restoreDeleted("Photos/big.bin");
    CHECK(back.result == RestoreResult::Restored);
    CHECK(readFile(p.a->root / "Photos" / "big.bin") == kBig);
    // The Delete has a base: the version that was listed.
    JournalReader reader(p.mem);
    size_t deletes = 0;
    for (const Batch &bt : reader.readAfter(b.dev->id(), 0).value)
        for (const Change &c : bt.changes)
            if (c.kind == Change::Delete) {
                ++deletes;
                CHECK(c.base.device == p.a->dev->id());
            }
    CHECK_EQ(deletes, size_t(1));
}

TEST(delete_online_skips_what_is_not_online_only_or_has_an_entry) {
    Pair p("delo_skips");
    Node &b = *p.b;
    const OnlineDelete big = ask(b, "Photos/big.bin");
    CHECK(b.dev->hydrate({"Photos/big.bin"}).ok());  // now it has an entry (and is resident)
    OnlineDelete resident{"Work/plan.txt", big.version};
    OnlineDelete nothing{"Photos/nothing.bin", big.version};
    auto r = b.dev->deleteOnline({big, resident, nothing});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::HasEntry);
    CHECK(r.value.results[1] == OnlineDeleteResult::HasEntry);
    CHECK(r.value.results[2] == OnlineDeleteResult::NotOnlineOnly);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK(fs::exists(b.root / "Photos" / "big.bin"));
    CHECK(!deletedListed(b, "Photos/big.bin"));
    p.a->sync();
    CHECK(fs::exists(p.a->root / "Photos" / "big.bin"));
    CHECK(fs::exists(p.a->root / "Work" / "plan.txt"));
}

TEST(delete_online_skips_a_file_that_is_in_a_kept_folder_without_an_entry) {
    // A kept path not yet pulled (a name clash, waiting) has no entry either: it is not online-only, and a Delete would lose it (C14).
    Pair p("delo_kept_noentry");
    Node &b = *p.b;
    writeFile(p.a->root / "Work" / "late.txt", kOther);
    CHECK(p.a->dev->publish().ok());
    CHECK(b.dev->poll(false).ok());  // (read, not pulled: no entry here, and the folder is kept)
    const VersionId v = p.a->dev->knownDriveState().files.at("Work/late.txt").version;
    CHECK(!b.dev->isOnlineOnly("Work/late.txt"));
    auto r = b.dev->deleteOnline({{"Work/late.txt", v}});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::NotOnlineOnly);
    CHECK_EQ(r.value.deleted, uint64_t(0));
}

TEST(delete_online_skips_a_file_on_the_leave_out_list) {
    Pair p("delo_leftout");
    Node &b = *p.b;
    writeFile(p.a->root / "Photos" / "two.bin", kOther);
    p.a->sync();
    b.sync();
    const OnlineDelete two = ask(b, "Photos/two.bin");
    b.dev->setLeaveOut({"two.*"});
    auto r = b.dev->deleteOnline({two});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::LeftOut);
    CHECK(!deletedListed(b, "Photos/two.bin"));
}

TEST(delete_online_skips_a_head_that_moved) {
    Pair p("delo_moved");
    Node &b = *p.b;
    const OnlineDelete old = ask(b, "Photos/big.bin");
    writeFile(p.a->root / "Photos" / "big.bin", kNew);
    p.a->sync();
    auto r = b.dev->deleteOnline({old});  // (the call reads the drive again: it sees A's edit)
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::HeadMoved);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    p.a->sync();
    CHECK(readFile(p.a->root / "Photos" / "big.bin") == kNew);  // nothing was deleted
    CHECK(b.dev->isOnlineOnly("Photos/big.bin"));
}

TEST(delete_online_skips_a_name_with_a_conflict) {
    Pair p("delo_conflict");
    Node c(p.base, "C", p.mem);
    c.sync();
    writeFile(p.a->root / "Photos" / "big.bin", kNew);
    writeFile(c.root / "Photos" / "big.bin", kOther);
    CHECK(p.a->dev->publish().ok());
    CHECK(c.dev->publish().ok());  // (C's edit is based on the old head: an honest conflict)
    CHECK(p.b->dev->pull().ok());
    auto r = p.b->dev->deleteOnline({ask(*p.b, "Photos/big.bin")});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::Conflict);
    CHECK_EQ(r.value.deleted, uint64_t(0));
}

TEST(delete_online_skips_a_head_whose_pieces_are_gone) {
    Pair p("delo_pieces");
    Node &b = *p.b;
    const OnlineDelete big = ask(b, "Photos/big.bin");
    for (auto it = p.mem.objects.begin(); it != p.mem.objects.end();)
        it = it->first.compare(0, 6, "packs/") == 0 ? p.mem.objects.erase(it) : std::next(it);
    auto r = b.dev->deleteOnline({big});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::PiecesMissing);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK(b.dev->isOnlineOnly("Photos/big.bin"));
}

TEST(delete_online_is_refused_while_the_folder_is_held) {
    Pair p("delo_held");
    Node &b = *p.b;
    const OnlineDelete big = ask(b, "Photos/big.bin");
    fs::remove(b.root / "Work" / "plan.txt");
    uint64_t would = 0;
    CHECK(b.dev->emptyNow(would));
    CHECK(b.dev->held());
    auto r = b.dev->deleteOnline({big});
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    CHECK(r.value.results[0] == OnlineDeleteResult::NotReached);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK(!deletedListed(b, "Photos/big.bin"));
}

TEST(delete_online_is_refused_under_policy_lost) {
    Pair p("delo_lost");
    Node &b = *p.b;
    const OnlineDelete big = ask(b, "Photos/big.bin");
    b.dev.reset();
    fs::remove(b.state / "policy");
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(b.dev->policyLost());
    CHECK(!b.dev->isOnlineOnly("Photos/big.bin"));
    auto r = b.dev->deleteOnline({big});
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    CHECK_EQ(r.value.deleted, uint64_t(0));
    p.a->sync();
    CHECK(fs::exists(p.a->root / "Photos" / "big.bin"));
}

TEST(delete_online_is_refused_when_the_feature_is_off) {
    Pair p("delo_off");
    auto r = p.a->dev->deleteOnline({{"Photos/big.bin", VersionId()}});
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK_EQ(ownPuts(p.mem, p.a->dev->id()), size_t(2));
}

TEST(delete_online_is_allowed_while_the_unsure_marker_stands) {
    Pair p("delo_unsure");
    Node &b = *p.b;
    b.dev.reset();
    {
        std::ofstream o(b.state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\nfirst\n";
    }
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(fs::exists(b.state / "unsure"));
    auto r = b.dev->deleteOnline({ask(b, "Photos/big.bin")});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::Deleted);
}

TEST(delete_online_writes_in_batches_and_stops_between_them) {
    Pair p("delo_batches");
    writeFile(p.a->root / "Photos" / "two.bin", kOther);
    writeFile(p.a->root / "Photos" / "three.bin", kNew);
    p.a->sync();
    Node &b = *p.b;
    b.options.changesPerBatch = 1;
    b.restart();
    b.sync();
    std::vector<OnlineDelete> all = {ask(b, "Photos/big.bin"), ask(b, "Photos/three.bin"), ask(b, "Photos/two.bin")};
    int asked = 0;
    auto r = b.dev->deleteOnline(all, [&] { return ++asked == 3; });  // (asked before each path: the third is not reached)
    CHECK(r.ok());
    CHECK(r.value.stopped);
    CHECK(r.value.results[0] == OnlineDeleteResult::Deleted);
    CHECK(r.value.results[1] == OnlineDeleteResult::Deleted);
    CHECK(r.value.results[2] == OnlineDeleteResult::NotReached);
    JournalReader reader(p.mem);
    size_t deletes = 0;
    for (const Batch &bt : reader.readAfter(b.dev->id(), 0).value) {
        size_t n = 0;
        for (const Change &c : bt.changes) n += c.kind == Change::Delete;
        CHECK(n <= 1);
        deletes += n;
    }
    CHECK_EQ(deletes, size_t(2));
    CHECK_EQ(b.dev->onlineList().total, uint64_t(1));
}

TEST(delete_online_killed_before_the_batch_writes_nothing_and_after_it_loses_nothing) {
    Pair p("delo_kill");
    Node &b = *p.b;
    const OnlineDelete big = ask(b, "Photos/big.bin");
    b.dev->hooks.beforeDeleteOnlineBatch = [] { return true; };
    auto r = b.dev->deleteOnline({big});
    CHECK(!r.ok());
    b.restart();
    CHECK(b.dev->open().ok());
    CHECK(b.dev->isOnlineOnly("Photos/big.bin"));
    CHECK(!deletedListed(b, "Photos/big.bin"));
    b.dev->hooks.afterDeleteOnlineBatch = [] { return true; };
    r = b.dev->deleteOnline({ask(b, "Photos/big.bin")});
    CHECK(!r.ok());
    b.restart();  // (the Delete is durable; the snapshot was not saved: the journal replays)
    CHECK(b.dev->open().ok());
    CHECK(!b.dev->isOnlineOnly("Photos/big.bin"));
    CHECK(deletedListed(b, "Photos/big.bin"));
    CHECK_EQ(b.dev->onlineList().total, uint64_t(0));
    p.a->sync();
    CHECK(!fs::exists(p.a->root / "Photos" / "big.bin"));
}

// MUST 2: a file on this computer's disk is never removed from the drive as "online-only": a dropped snapshot (or the unsure marker's start-up) leaves a
// held file with no entry, and it looks online-only. deleteOnline looks at the disk itself.
TEST(delete_online_refuses_a_name_that_has_a_file_on_this_computer) {
    Pair p("delo_ondisk");
    Node &b = *p.b;
    CHECK(b.dev->hydrate({"Photos/big.bin"}).ok());
    CHECK(fs::exists(b.root / "Photos" / "big.bin"));
    DeviceLostEntryAccess::lose(*b.dev, "Photos/big.bin");  // (what a dropped snapshot leaves: a held file, no record of it)
    CHECK(fs::exists(b.root / "Photos" / "big.bin"));
    CHECK(b.dev->isOnlineOnly("Photos/big.bin"));  // (it looks online-only: no entry, the folder is off)
    auto asked = b.dev->onlineList();
    OnlineDelete d{"Photos/big.bin", VersionId()};
    for (const OnlineFile &f : asked.files)
        if (f.path == d.path) d.version = f.version;
    CHECK(!d.version.none());
    auto r = b.dev->deleteOnline({d});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::OnThisComputer);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK_EQ(ownPuts(p.mem, p.a->dev->id()), size_t(2));
    p.a->sync();
    CHECK(fs::exists(p.a->root / "Photos" / "big.bin"));  // (nothing was deleted on the drive)
}

// SHOULD 4: the recent-changes list is told of every file removed from the drive here.
TEST(delete_online_tells_the_observer_what_it_removed) {
    Pair p("delo_observer");
    Node &b = *p.b;
    std::vector<std::pair<std::string, Device::Note>> notes;
    b.dev->observer.published = [&](const std::string &path, Device::Note n) { notes.push_back({path, n}); };
    auto r = b.dev->deleteOnline({ask(b, "Photos/big.bin")});
    CHECK(r.ok());
    CHECK(r.value.results[0] == OnlineDeleteResult::Deleted);
    CHECK_EQ(notes.size(), size_t(1));
    if (notes.size() == 1) {
        CHECK(notes[0].first == "Photos/big.bin");
        CHECK(notes[0].second == Device::Note::Deleted);
    }
}
