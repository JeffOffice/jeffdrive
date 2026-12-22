// Online-only files, the unsure rule (design 8): the gap test, U1 (the marker written by a retire), the sweep that never deletes while the marker
// stands, the blocked-path intersection, and the lost Free that is found again from the drive's view.
#include <filesystem>
#include <fstream>
#include <memory>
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
    MemStore mem;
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

// An existing marker is never put back to "first": a second retire keeps the pending list.
TEST(unsure_an_existing_marker_is_kept_by_a_second_retire) {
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
    CHECK_EQ(readState(r.a->state, "unsure"), std::string("JDUNSURE 1\npending\npath d\n"));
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
