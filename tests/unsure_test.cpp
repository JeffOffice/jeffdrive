// Online-only files, the unsure rule (design 8): the gap test, U1 (the marker written by a retire), the sweep that never deletes while the marker
// stands, the blocked-path intersection, and the lost Free that is found again from the drive's view.
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "freedindex.h"
#include "memstore.h"
#include "platform.h"

namespace jd {
// Tests only: the snapshot's entries and the sweep queue.
struct DeviceUnsureAccess {
    static bool hasEntry(Device &d, const std::string &p) { return d.snap_.files.count(p) != 0; }
    static size_t queued(Device &d) { return d.sweepFree_.size(); }
    static size_t retiredReads(Device &d) { return d.retiredReads_; }
    static void reconcile(Device &d) { (void)d.reconcileIndex(); }
    // The state a stop between "entry erased, snapshot saved" and "Free batch written" leaves.
    static void eraseAndSave(Device &d, const std::string &p) {
        d.snap_.files.erase(p);
        d.dirty_ = true;
        (void)d.saveSnapshot();
        d.dirty_ = false;
    }
};
}  // namespace jd

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::permissions(p, fs::perms::all, ec);
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

void writeFile(const fs::path &p, const std::string &text) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o << text;
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

// A memory store with three faults a test can switch on: a refused read of one key, a failing read or list, and the failing of one journal write.
struct FaultStore : MemStore {
    std::string refuseKey, failReadKey, failListAfter;
    int failJournalPut = 0;  // the nth journal write from now fails (0: none)
    int journalPuts = 0;
    Result<Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) override {
        if (!refuseKey.empty() && key == refuseKey) {
            Result<Bytes> r;
            r.status = Status::error(Status::AccessRefused, "refused (test)");
            return r;
        }
        if (!failReadKey.empty() && key == failReadKey) {
            Result<Bytes> r;
            r.status = Status::error(Status::IoError, "cannot read (test)");
            return r;
        }
        return MemStore::getRange(key, offset, length);
    }
    Result<std::vector<std::string>> list(const std::string &prefix, const std::string &startAfter, size_t limit) override {
        if (!failListAfter.empty() && startAfter == failListAfter) {
            Result<std::vector<std::string>> r;
            r.status = Status::error(Status::IoError, "cannot list (test)");
            return r;
        }
        return MemStore::list(prefix, startAfter, limit);
    }
    Status putIfAbsent(const std::string &key, const Bytes &data) override {
        if (failJournalPut > 0 && key.compare(0, 8, "journal/") == 0 && --failJournalPut == 0) return Status::error(Status::IoError, "cannot write (test)");
        return MemStore::putIfAbsent(key, data);
    }
};

struct Node {
    fs::path root, state;
    ObjectStore *store;
    bool folderChoice;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, ObjectStore &s, bool choice) : root(base / "folder"), state(base / "state"), store(&s), folderChoice(choice) {
        fs::create_directories(root);
        restart();
    }
    void restart() {
        Device::Options o;
        o.displayName = "A";
        o.reserveBytes = 1 << 20;
        o.folderChoice = folderChoice;
        dev.reset(new Device(*store, root, state, o));
    }
};

std::string readState(const fs::path &state, const std::string &name) {
    std::ifstream in(state / name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

size_t deletesOf(ObjectStore &store, const std::string &path) {
    JournalReader reader(store);
    size_t n = 0;
    for (const DeviceId &d : reader.devices().value)
        for (const Batch &b : reader.readAfter(d, 0).value)
            for (const Change &c : b.changes) n += c.kind == Change::Delete && c.path == path;
    return n;
}

std::vector<std::string> freesOf(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    std::vector<std::string> out;
    for (const Batch &b : reader.readAfter(id, 0).value)
        for (const FreeRecord &f : b.freed) out.push_back(f.path);
    return out;
}

bool driveHas(ObjectStore &store, const std::string &path) {
    DriveState ds;
    JournalReader reader(store);
    for (const DeviceId &d : reader.devices().value)
        for (Batch &b : reader.readAfter(d, 0).value) ds.addBatch(std::move(b));
    return ds.state().files.count(path) != 0;
}

// An own batch after the newest one, holding Free records (as a freeing computer writes it), at sequence `gap` beyond the next one.
uint64_t writeOwnBatch(ObjectStore &mem, const DeviceId &id, const std::vector<std::string> &frees, uint64_t skip = 0) {
    JournalReader reader(mem);
    auto got = reader.readAfter(id, 0);
    uint64_t lamport = 0;
    for (const Batch &b : got.value) lamport = std::max(lamport, b.lamport);
    const uint64_t seq = got.value.back().sequence + 1 + skip;
    JournalWriter w(mem, id, "A", seq, lamport);
    std::vector<FreeRecord> fr;
    for (const std::string &f : frees) fr.push_back(FreeRecord{f});
    auto r = w.append({}, 1700000100000, {}, fr);
    CHECK(r.ok());
    return seq;
}

// The feature in use (a policy, pin 2) with the files synced; the state folder is a copy taken now, the Free batch comes after it.
struct Rig {
    fs::path base;
    FaultStore mem;
    std::unique_ptr<Node> a;
    DeviceId id{};
    explicit Rig(const std::string &name, const std::vector<std::string> &files) : base(freshDir(name)) {
        a.reset(new Node(base, mem, true));
        for (const std::string &f : files) writeFile(a->root / f, "contents of " + f + "\n");
        FolderPolicy keep;
        CHECK(a->dev->setPolicy(keep).ok());
        CHECK(a->dev->sync().ok());
        id = a->dev->id();
        a->dev.reset();
    }
};

}  // namespace

// U1: the newest own batch holds a Free and is damaged; the snapshot never saw it. The retire writes the marker, and the freed file (no file, an
// entry below the lost sequence) is swept, never deleted. Without the marker this is a Delete: the entry is verified.
TEST(unsure_u1_a_damaged_last_batch_with_a_free_sweeps_and_never_deletes) {
    Rig r("unsure_u1", {"docs/x.txt", "y.txt"});
    const uint64_t seq = writeOwnBatch(r.mem, r.id, {"docs/x.txt"});
    CHECK(r.mem.put(journalKey(r.id, seq), Bytes{'j', 'u', 'n', 'k'}).ok());  // damaged
    fs::remove_all(r.a->root / "docs");
    r.a->restart();
    bool markerSeen = false;
    r.a->dev->hooks.afterUnsureMarker = [&] { markerSeen = true; };
    CHECK(r.a->dev->open().ok());
    CHECK(markerSeen);
    CHECK(r.a->dev->id() != r.id);
    CHECK_EQ(readState(r.a->state, "unsure"), std::string("JDUNSURE 1\nfirst\n"));
    auto p = r.a->dev->publish();
    CHECK(p.ok());
    CHECK(!p.value.held);
    CHECK_EQ(deletesOf(r.mem, "docs/x.txt"), size_t(0));
    CHECK(driveHas(r.mem, "docs/x.txt"));
    CHECK(!fs::exists(r.a->state / "unsure"));  // the first walk ran to its end, nothing was blocked
    const std::vector<std::string> frees = freesOf(r.mem, r.a->dev->id());
    CHECK_EQ(frees.size(), size_t(1));
    CHECK(!frees.empty() && frees[0] == "docs/x.txt");
    // Marker gone: a later delete is journaled at once.
    writeFile(r.a->root / "z.txt", "z\n");
    CHECK(r.a->dev->publish().ok());
    fs::remove(r.a->root / "z.txt");
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(deletesOf(r.mem, "z.txt"), size_t(1));
}

// A freed file under a folder that is Left Out while the identity is retired: the first walk never reads the folder. Once the Leave Out is
// removed, the file that is not there must not be taken for a person's delete. (Covered by retireIdentity: the entries of the lost part are
// rewritten unverified, and a gone unverified entry is erased, never deleted: goneFate.)
TEST(unsure_a_left_out_folder_keeps_the_freed_file_from_a_delete_when_it_is_read_again) {
    Rig r("unsure_leftout", {"docs/x.txt", "y.txt"});
    const uint64_t seq = writeOwnBatch(r.mem, r.id, {"docs/x.txt"});
    CHECK(r.mem.put(journalKey(r.id, seq), Bytes{'j', 'u', 'n', 'k'}).ok());
    fs::remove_all(r.a->root / "docs");
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    r.a->dev->setLeaveOut({"docs"});
    CHECK(r.a->dev->publish().ok());
    CHECK(r.a->dev->publish().ok());
    const bool markerStands = fs::exists(r.a->state / "unsure");
    r.a->dev->setLeaveOut({});
    CHECK(r.a->dev->publish().ok());
    CHECK(r.a->dev->publish().ok());
    CHECK(!markerStands);  // (the walks never read the folder, and it was not blocked: the marker is gone, the entry is not swept)
    CHECK_EQ(deletesOf(r.mem, "docs/x.txt"), size_t(0));
    CHECK(driveHas(r.mem, "docs/x.txt"));
}

// A wholly freed folder: not held (not taken for an emptied disk), not deleted, and a pull is not refused.
TEST(unsure_a_wholly_freed_folder_is_neither_held_nor_deleted_and_pull_is_not_refused) {
    Rig r("unsure_empty", {"docs/x.txt"});
    const uint64_t seq = writeOwnBatch(r.mem, r.id, {"docs/x.txt"});
    CHECK(r.mem.put(journalKey(r.id, seq), Bytes{'j', 'u', 'n', 'k'}).ok());
    fs::remove_all(r.a->root / "docs");
    r.a->restart();
    auto pulled = r.a->dev->pull();  // (before any walk: the marker is there, so the empty folder is not the question)
    CHECK(pulled.ok());
    CHECK(!pulled.value.held);
    auto p = r.a->dev->publish();
    CHECK(p.ok());
    CHECK(!p.value.held);
    CHECK_EQ(deletesOf(r.mem, "docs/x.txt"), size_t(0));
    CHECK(driveHas(r.mem, "docs/x.txt"));
}

// The gap test: an own batch is missing in the middle (a later key is listed, batch M+1 is not there). With the feature on it is a retire and U1;
// without the feature it is as today (nothing).
TEST(unsure_gap_test_retires_only_with_the_feature_on) {
    Rig on("unsure_gap_on", {"x.txt"});
    writeOwnBatch(on.mem, on.id, {"other.txt"}, 1);  // sequence M+2: batch M+1 is missing
    on.a->restart();
    CHECK(on.a->dev->open().ok());
    CHECK(on.a->dev->id() != on.id);
    CHECK(fs::exists(on.a->state / "unsure"));

    const fs::path base = freshDir("unsure_gap_off");
    MemStore mem;
    Node off(base, mem, false);
    writeFile(off.root / "x.txt", "x\n");
    CHECK(off.dev->sync().ok());
    const DeviceId id = off.dev->id();
    off.dev.reset();
    writeOwnBatch(mem, id, {"other.txt"}, 1);
    off.restart();
    CHECK(off.dev->open().ok());
    CHECK(!off.dev->oo());
    CHECK(off.dev->id() == id);
    CHECK(!fs::exists(off.state / "unsure"));
}

// A snapshot that saw every own batch (and a list that finds nothing after it) fires nothing.
TEST(unsure_nothing_fires_when_the_journal_has_no_gap) {
    Rig r("unsure_quiet", {"x.txt"});
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK(r.a->dev->id() == r.id);
    CHECK(!fs::exists(r.a->state / "unsure"));
}

// A freed file under a folder that cannot be read: the marker becomes "pending" on that folder, the file is swept in the walk that can read it, and
// a file deleted elsewhere in the meantime is deleted at once.
TEST(unsure_a_blocked_folder_stays_pending_and_is_swept_when_it_can_be_read) {
    Rig r("unsure_blocked", {"d/x.txt", "d/w.txt", "e/f.txt", "y.txt"});
    const uint64_t seq = writeOwnBatch(r.mem, r.id, {"d/x.txt"});
    CHECK(r.mem.put(journalKey(r.id, seq), Bytes{'j', 'u', 'n', 'k'}).ok());
    fs::remove(r.a->root / "d/x.txt");
    fs::remove(r.a->root / "d/w.txt");
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    fs::permissions(r.a->root / "d", fs::perms::none);
    if (::access((r.a->root / "d" / "w.txt").c_str(), F_OK) == 0) {  // (running as a user who ignores permissions: nothing to test)
        fs::permissions(r.a->root / "d", fs::perms::all);
        return;
    }
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(readState(r.a->state, "unsure"), std::string("JDUNSURE 1\npending\npath d\n"));
    CHECK_EQ(deletesOf(r.mem, "d/x.txt"), size_t(0));
    CHECK_EQ(deletesOf(r.mem, "d/w.txt"), size_t(0));
    // Elsewhere a missing file is deleted at once (the marker is pending, and it is not under d).
    fs::remove(r.a->root / "e/f.txt");
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(deletesOf(r.mem, "e/f.txt"), size_t(1));
    CHECK(fs::exists(r.a->state / "unsure"));  // d is still not readable
    fs::permissions(r.a->root / "d", fs::perms::all);
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(deletesOf(r.mem, "d/x.txt"), size_t(0));  // swept: the folder is readable, the files are not there
    CHECK_EQ(deletesOf(r.mem, "d/w.txt"), size_t(0));
    CHECK(driveHas(r.mem, "d/x.txt"));
    CHECK(!fs::exists(r.a->state / "unsure"));
    CHECK_EQ(freesOf(r.mem, r.a->dev->id()).size(), size_t(2));
}

// A retire while a "pending" marker stands widens it back to "first" (the new lost part may hold Frees the pending walks never read past).
TEST(unsure_a_second_retire_widens_a_pending_marker_to_first) {
    Rig r("unsure_keep", {"d/x.txt", "y.txt"});
    {
        std::ofstream o(r.a->state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\npending\npath d\n";
    }
    const uint64_t seq = writeOwnBatch(r.mem, r.id, {"other.txt"});
    CHECK(r.mem.put(journalKey(r.id, seq), Bytes{'j', 'u', 'n', 'k'}).ok());
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK(r.a->dev->id() != r.id);
    CHECK_EQ(readState(r.a->state, "unsure"), std::string("JDUNSURE 1\nfirst\n"));
}

// The S4d residual: the entry was erased and the snapshot saved, and the Free batch never written. The drive still lists the file: it is swept
// again (re-derived from the drive's view and the index), written, and not swept a third time.
TEST(unsure_a_free_lost_after_the_snapshot_was_saved_is_swept_again) {
    Rig r("unsure_residual", {"x.txt", "y.txt"});
    std::vector<SpareLine> lines;
    for (char k : {'F', 'M'}) {
        SpareLine l;
        l.kind = k;
        l.atMs = 1700000100000 + (k == 'F' ? 1000 : 2000);
        l.path = "x.txt";
        l.version.device = r.id;
        l.version.sequence = 1;
        l.spare = "s01020304-1.x";
        l.recipeKey = std::string(64, 'c');
        l.size = 10;
        l.mtimeMs = 1700000000000;
        l.changeNs = 5;
        l.inode = 77;
        lines.push_back(l);
    }
    CHECK(appendFreedIndex(r.a->root, r.id, lines).ok());
    fs::remove(r.a->root / "x.txt");
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK_EQ(DeviceUnsureAccess::queued(*r.a->dev), size_t(1));
    DeviceUnsureAccess::eraseAndSave(*r.a->dev, "x.txt");  // (what a stop after the snapshot save leaves; the queue is memory only)
    r.a->dev.reset();
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK(!DeviceUnsureAccess::hasEntry(*r.a->dev, "x.txt"));
    CHECK_EQ(DeviceUnsureAccess::queued(*r.a->dev), size_t(1));  // no entry, and still found
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(deletesOf(r.mem, "x.txt"), size_t(0));
    CHECK(r.a->dev->id() == r.id);
    CHECK_EQ(freesOf(r.mem, r.id).size(), size_t(1));
    r.a->dev.reset();
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK_EQ(DeviceUnsureAccess::queued(*r.a->dev), size_t(0));  // the Free is in the journal now
}

// Index lines as a freeing writes them: the plan line, then the move's line (the Free batch comes between them).
void writeFreedLines(const fs::path &root, const DeviceId &id, const std::string &path, int64_t at, uint64_t seq = 1) {
    std::vector<SpareLine> lines;
    for (char k : {'F', 'M'}) {
        SpareLine l;
        l.kind = k;
        l.atMs = at + (k == 'F' ? 1000 : 2000);
        l.path = path;
        l.version.device = id;
        l.version.sequence = seq;
        l.spare = "s01020304-1.x";
        l.recipeKey = std::string(64, 'c');
        l.size = 10;
        l.mtimeMs = 1700000000000;
        l.changeNs = 5;
        l.inode = 77;
        lines.push_back(l);
    }
    CHECK(appendFreedIndex(root, id, lines).ok());
}

// MUST A: a hold that is already on when the marker is written. The freed file (a Free the lost part held) is swept before the hold is judged and
// is not in the count; the person's Delete All then deletes what the person deleted, and the freed file stays on the drive.
TEST(unsure_delete_all_under_a_marker_leaves_a_freed_file_on_the_drive) {
    Rig r("unsure_deleteall", {"x.txt", "y.txt", "z.txt"});
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    for (const char *f : {"x.txt", "y.txt", "z.txt"}) fs::remove(r.a->root / f);
    auto first = r.a->dev->publish();
    CHECK(first.ok());
    CHECK(first.value.held);  // the folder is empty and the marker is not there yet: held
    r.a->dev.reset();
    const uint64_t seq = writeOwnBatch(r.mem, r.id, {"x.txt"});
    CHECK(r.mem.put(journalKey(r.id, seq), Bytes{'j', 'u', 'n', 'k'}).ok());
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK(fs::exists(r.a->state / "unsure"));
    CHECK(r.a->dev->holdId() != 0);
    writeFreedLines(r.a->root, r.id, "x.txt", 1700000100000);  // (the entry is there: the index is read at the walk, as a retire hands entries back)
    uint64_t n = 0;
    CHECK(r.a->dev->emptyNow(n));
    CHECK_EQ(n, uint64_t(2));  // y.txt and z.txt: the freed file is not counted
    auto held = r.a->dev->publish();
    CHECK(held.ok());
    CHECK(held.value.held);
    CHECK_EQ(held.value.heldFiles, uint64_t(2));
    CHECK(r.a->dev->recordDeleteAll(held.value.heldFiles, held.value.holdId).ok());
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(deletesOf(r.mem, "x.txt"), size_t(0));
    CHECK(driveHas(r.mem, "x.txt"));
    CHECK_EQ(deletesOf(r.mem, "y.txt"), size_t(1));  // the person's own deletes go out
    CHECK_EQ(deletesOf(r.mem, "z.txt"), size_t(1));
}

// MUST B: the ordinary snapshot save of a walk comes before the sweep's Free batch. The batch cannot be written (a failing store): the saved snapshot
// still holds the swept entry, so the next start finds the file again and writes the Free. With the entry erased and saved, the Free was lost.
TEST(unsure_a_snapshot_saved_before_the_free_batch_keeps_the_swept_entry) {
    Rig r("unsure_order", {"x.txt", "y.txt"});
    {
        std::ofstream o(r.a->state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\nfirst\n";
    }
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    fs::remove(r.a->root / "x.txt");
    writeFile(r.a->root / "n.txt", "new\n");
    r.mem.failJournalPut = 2;  // the put of n.txt is the first batch, the sweep's Free batch the second
    CHECK(!r.a->dev->publish().ok());
    CHECK(fs::exists(r.a->state / "unsure"));
    r.mem.failJournalPut = 0;
    r.a->dev.reset();
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK(DeviceUnsureAccess::hasEntry(*r.a->dev, "x.txt") || DeviceUnsureAccess::queued(*r.a->dev) == 1);
    CHECK(r.a->dev->publish().ok());
    CHECK_EQ(deletesOf(r.mem, "x.txt"), size_t(0));
    CHECK(driveHas(r.mem, "x.txt"));
    size_t frees = 0;
    for (const std::string &p : freesOf(r.mem, r.a->dev->id())) frees += p == "x.txt";
    CHECK_EQ(frees, size_t(1));
    CHECK(!fs::exists(r.a->state / "unsure"));
}

// MUST B, the other order: a stop after the Free batch and the snapshot, before the marker is updated. The marker stands, and nothing is swept twice.
TEST(unsure_a_stop_after_the_sweep_batch_leaves_the_marker_and_no_second_free) {
    Rig r("unsure_afterbatch", {"x.txt", "y.txt"});
    {
        std::ofstream o(r.a->state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\nfirst\n";
    }
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    fs::remove(r.a->root / "x.txt");
    r.a->dev->hooks.afterSweepBatch = [] { throw std::runtime_error("power cut (test)"); };
    bool threw = false;
    try {
        (void)r.a->dev->publish();
    } catch (const std::runtime_error &) {
        threw = true;
    }
    CHECK(threw);
    CHECK(fs::exists(r.a->state / "unsure"));
    r.a->dev.reset();
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    CHECK(r.a->dev->publish().ok());
    CHECK(!fs::exists(r.a->state / "unsure"));
    CHECK_EQ(deletesOf(r.mem, "x.txt"), size_t(0));
    size_t frees = 0;
    for (const std::string &p : freesOf(r.mem, r.a->dev->id())) frees += p == "x.txt";
    CHECK_EQ(frees, size_t(1));
}

// MUST C: a read of batch M+1 that is refused is not "missing": no gap, no retire. A read or a list that fails fails the open, with its reason.
TEST(unsure_a_refused_read_is_not_a_gap_and_a_failed_one_fails_the_open) {
    {
        Rig r("unsure_refused", {"x.txt"});
        const uint64_t seq = writeOwnBatch(r.mem, r.id, {"other.txt"}, 1);  // M+2: batch M+1 is missing
        r.mem.refuseKey = journalKey(r.id, seq - 1);
        r.a->restart();
        CHECK(r.a->dev->open().ok());
        CHECK(r.a->dev->id() == r.id);
        CHECK(!fs::exists(r.a->state / "unsure"));
    }
    {
        Rig r("unsure_failread", {"x.txt"});
        const uint64_t seq = writeOwnBatch(r.mem, r.id, {"other.txt"}, 1);
        r.mem.failReadKey = journalKey(r.id, seq - 1);
        r.a->restart();
        const Status st = r.a->dev->open();
        CHECK(!st.ok());
        CHECK(st.message.find("cannot read") != std::string::npos);
        CHECK(r.a->dev->id() == r.id);
    }
    {
        Rig r("unsure_faillist", {"x.txt"});
        writeOwnBatch(r.mem, r.id, {"other.txt"}, 1);
        const uint64_t m = r.mem.list(journalPrefix(r.id), "", 1).value.size();
        (void)m;
        r.mem.failListAfter = journalKey(r.id, 1);
        r.a->restart();
        const Status st = r.a->dev->open();
        CHECK(!st.ok());
        CHECK(st.message.find("cannot list") != std::string::npos);
        CHECK(r.a->dev->id() == r.id);
    }
}

// MUST E: the re-derived Free set is built once per open: state/retired is read once however many freed paths and foreign Free batches there are.
TEST(unsure_the_free_set_is_built_once_per_open) {
    auto reads = [&](int paths, int foreignBatches, const std::string &name) {
        std::vector<std::string> files;
        for (int i = 0; i < paths; ++i) files.push_back("f" + std::to_string(i) + ".txt");
        Rig r(name, files);
        for (const std::string &f : files) {
            writeFreedLines(r.a->root, r.id, f, 1700000100000);
            fs::remove(r.a->root / f);
        }
        const DeviceId other = [] { DeviceId d{}; d[0] = 0x7e; d[1] = 0x11; return d; }();
        {
            JournalWriter w(r.mem, other, "B", 1, 5);
            for (int i = 0; i < foreignBatches; ++i) CHECK(w.append({}, 1700000100000 + i, {}, {FreeRecord{"zz" + std::to_string(i) + ".txt"}}).ok());
        }
        r.a->restart();
        CHECK(r.a->dev->open().ok());
        for (const std::string &f : files) DeviceUnsureAccess::eraseAndSave(*r.a->dev, f);
        const size_t before = DeviceUnsureAccess::retiredReads(*r.a->dev);
        DeviceUnsureAccess::reconcile(*r.a->dev);
        return DeviceUnsureAccess::retiredReads(*r.a->dev) - before;
    };
    const size_t small = reads(2, 1, "unsure_reads_small");
    const size_t large = reads(24, 12, "unsure_reads_large");
    CHECK_EQ(small, large);
    CHECK(large <= 2);
}

// MUST F: whether a Free is already written is not judged by clocks. The index says the file was freed in the year 2100 (a clock that stepped back
// since); the batch exists, and is not asked for again. A Free that was lost is re-derived once, and its own record then covers the line.
TEST(unsure_a_stepped_back_clock_does_not_ask_for_a_free_twice) {
    const int64_t future = 4102444800000LL;
    {
        Rig r("unsure_clock_covered", {"x.txt", "y.txt"});
        writeFreedLines(r.a->root, r.id, "x.txt", future);
        writeOwnBatch(r.mem, r.id, {"x.txt"});  // the Free batch, stamped long before the index line
        fs::remove(r.a->root / "x.txt");
        r.a->restart();
        CHECK(r.a->dev->open().ok());
        DeviceUnsureAccess::eraseAndSave(*r.a->dev, "x.txt");
        r.a->dev.reset();
        r.a->restart();
        CHECK(r.a->dev->open().ok());
        CHECK_EQ(DeviceUnsureAccess::queued(*r.a->dev), size_t(0));
    }
    {
        Rig r("unsure_clock_lost", {"x.txt", "y.txt"});
        writeFreedLines(r.a->root, r.id, "x.txt", future);
        fs::remove(r.a->root / "x.txt");
        r.a->restart();
        CHECK(r.a->dev->open().ok());
        DeviceUnsureAccess::eraseAndSave(*r.a->dev, "x.txt");
        r.a->dev.reset();
        for (int round = 0; round < 3; ++round) {
            r.a->restart();
            CHECK(r.a->dev->open().ok());
            CHECK(r.a->dev->publish().ok());
            r.a->dev.reset();
        }
        size_t frees = 0;
        for (const std::string &p : freesOf(r.mem, r.id)) frees += p == "x.txt";
        CHECK_EQ(frees, size_t(1));
    }
}

// A held walk does not move the marker on.
TEST(unsure_a_held_walk_does_not_advance_the_marker) {
    Rig r("unsure_heldwalk", {"x.txt", "y.txt"});
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    fs::remove(r.a->root / "x.txt");
    fs::remove(r.a->root / "y.txt");
    CHECK(r.a->dev->publish().value.held);
    r.a->dev.reset();
    {
        std::ofstream o(r.a->state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\nfirst\n";
    }
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    auto p = r.a->dev->publish();
    CHECK(p.ok());
    CHECK_EQ(readState(r.a->state, "unsure"), std::string("JDUNSURE 1\nfirst\n"));
    CHECK_EQ(deletesOf(r.mem, "x.txt"), size_t(0));
}

// emptyNow while the marker stands: a "first" marker means nothing is in question (the walk sweeps); a "pending" one leaves out the paths it covers
// and counts the rest.
TEST(unsure_empty_now_with_a_first_and_a_pending_marker) {
    Rig r("unsure_emptynow", {"d/x.txt", "e/f.txt"});
    auto setMarker = [&](const std::string &text) {
        std::ofstream o(r.a->state / "unsure", std::ios::binary | std::ios::trunc);
        o << text;
    };
    setMarker("JDUNSURE 1\nfirst\n");
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    fs::remove_all(r.a->root / "d");
    fs::remove_all(r.a->root / "e");
    uint64_t n = 7;
    CHECK(!r.a->dev->emptyNow(n));
    r.a->dev.reset();
    setMarker("JDUNSURE 1\npending\npath d\n");
    r.a->restart();
    CHECK(r.a->dev->open().ok());
    n = 0;
    CHECK(r.a->dev->emptyNow(n));
    CHECK_EQ(n, uint64_t(1));  // e/f.txt only
    Rig q("unsure_emptynow2", {"d/x.txt", "e/f.txt"});
    {
        std::ofstream o(q.a->state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\npending\npath d\npath e\n";
    }
    q.a->restart();
    CHECK(q.a->dev->open().ok());
    fs::remove_all(q.a->root / "d");
    fs::remove_all(q.a->root / "e");
    CHECK(!q.a->dev->emptyNow(n));  // every recorded file is under a path the marker leaves to the next walk
}
