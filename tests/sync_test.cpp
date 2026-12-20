// Two or more devices on one shared bucket: what the second one's folder
// becomes, and what it must never do on the way.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include "asidename.h"
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "gcguard.h"
#include "memstore.h"
#include "platform.h"
#include "policy.h"

using namespace jd;
using jdtest::FailingStore;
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

// Every call gives the file a time no other call gave, so an edit never hides
// behind an unchanged size and time.
void stamp(const fs::path &p) {
    static int counter = 0;
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

void writeFile(const fs::path &p, const Bytes &b, bool exec = false) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setExecutable(p, exec);
    stamp(p);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct FileImage {
    Bytes bytes;
    int64_t mtimeMs = 0;
    bool exec = false;
};
struct Image {
    std::map<std::string, FileImage> files;
    std::set<std::string> dirs;
};
Image imageOf(const fs::path &root) {
    Image im;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        std::string rel = fs::relative(it->path(), root).generic_string();
        FileFacts f = fileFacts(it->path());
        if (f.kind == FileFacts::Folder) im.dirs.insert(rel);
        else if (f.kind == FileFacts::File) im.files[rel] = {readFile(it->path()), f.mtimeMs, f.executable};
    }
    return im;
}

// True if the two images are the same; says the first difference if not.
bool same(const Image &a, const Image &b, bool times, const char *what) {
    auto fail = [&](const std::string &why) {
        std::printf("  %s: %s\n", what, why.c_str());
        return false;
    };
    if (a.dirs != b.dirs) {
        for (const auto &d : a.dirs) if (!b.dirs.count(d)) return fail("folder only in the first: " + d);
        for (const auto &d : b.dirs) if (!a.dirs.count(d)) return fail("folder only in the second: " + d);
    }
    for (const auto &kv : a.files) {
        auto o = b.files.find(kv.first);
        if (o == b.files.end()) return fail("file only in the first: " + kv.first);
        if (o->second.bytes != kv.second.bytes) return fail("bytes differ: " + kv.first);
        if (o->second.exec != kv.second.exec) return fail("executable flag differs: " + kv.first);
        if (times && o->second.mtimeMs != kv.second.mtimeMs) return fail("time differs: " + kv.first);
    }
    for (const auto &kv : b.files)
        if (!a.files.count(kv.first)) return fail("file only in the second: " + kv.first);
    return true;
}

bool leftoverTemp(const fs::path &root) {
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->path().filename().string().compare(0, 4, ".jd-") == 0) return true;
    return false;
}

size_t journalObjects(MemStore &mem) {
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, 8, "journal/") == 0;
    return n;
}

State stateOf(ObjectStore &store, DriveState *keep = nullptr) {
    DriveState local;
    DriveState &ds = keep ? *keep : local;
    JournalReader reader(store);
    auto devs = reader.devices();
    CHECK(devs.ok());
    for (const DeviceId &d : devs.value) {
        auto got = reader.readAfter(d, 0);
        CHECK(got.ok());
        for (Batch &b : got.value) ds.addBatch(std::move(b));
    }
    return ds.state();
}

// How many changes one device ever journaled.
size_t changesOf(ObjectStore &store, const DeviceId &d) {
    JournalReader reader(store);
    auto got = reader.readAfter(d, 0);
    size_t n = 0;
    for (const Batch &b : got.value) n += b.changes.size();
    return n;
}

struct Node {
    fs::path root, state;
    ObjectStore *store;
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, Device::Options o = Device::Options())
        : root(base / name / "folder"), state(base / name / "state"), store(&s), options(std::move(o)) {
        options.displayName = name;
        if (options.reserveBytes == 0) options.reserveBytes = 1 << 20;  // not this machine's free space
        fs::create_directories(root);
        restart();
    }
    void hooksOff() { dev->hooks = Device::TestHooks(); }
    void restart() { dev.reset(new Device(*store, root, state, options)); }  // as if the program were started again
    Result<SyncSummary> sync() {
        auto r = dev->sync();
        CHECK(r.ok());
        if (!r.ok()) std::printf("  sync: %s\n", r.status.message.c_str());
        return r;
    }
    Image image() const { return imageOf(root); }
};

struct World {
    fs::path base;
    MemStore mem;
    explicit World(const std::string &name) : base(freshDir(name)) {}
    ~World() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
};

void makeTree(const fs::path &root, uint64_t seed, int files) {
    std::mt19937_64 g(seed);
    for (int i = 0; i < files; ++i) {
        std::string dir;
        for (uint64_t d = g() % 3; d > 0; --d) dir += "d" + std::to_string(g() % 4) + "/";
        size_t size = i % 11 == 0 ? 0 : size_t(1 + g() % 5000);
        if (i == 5) size = 300000;  // several pieces
        writeFile(root / (dir + "f" + std::to_string(i) + ".dat"), randomBytes(seed * 100 + uint64_t(i), size), i % 7 == 3);
    }
    fs::create_directories(root / "empty/inner");
}

// One round of changes: edits, a delete, a rename, new and removed folders, a file turned into a folder.
void changeTree(const fs::path &root, uint64_t salt = 0) {
    Image im = imageOf(root);
    std::vector<std::string> names;
    for (const auto &kv : im.files) names.push_back(kv.first);
    writeFile(root / "new/a.txt", randomBytes(1 + salt, 3000));
    writeFile(root / "new/e.txt", salt ? randomBytes(5, 10) : Bytes());
    writeFile(root / names[1], randomBytes(3 + salt, 4000), true);
    writeFile(root / names[2], randomBytes(4 + salt, 100));
    fs::remove(root / names[4]);
    fs::create_directories(root / "moved");
    fs::rename(root / names[6], root / "moved/r.bin");
    fs::create_directories(root / "fresh/empty");
    fs::remove_all(root / "empty");
    fs::remove(root / names[8]);
    fs::create_directories(root / names[8]);  // a file that became a folder
    writeFile(root / names[8] / "inside.txt", randomBytes(9, 700));
}

Device::Options smallOptions() {
    Device::Options o;
    o.changesPerBatch = 5;
    o.packTarget = 40 * 1024;
    o.saveEvery = 2;
    o.transfers = 4;  // four workers, as in a real run: the stop tests below stop requests made side by side
    return o;
}

std::vector<std::string> copiesIn(const fs::path &root) {
    std::vector<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->path().filename().string().find(" (changed on ") != std::string::npos)
            out.push_back(fs::relative(it->path(), root).generic_string());
    return out;
}

// The drive's state is exactly the folder: same paths, same bytes, same folders.
void checkStateIsFolder(MemStore &mem, const fs::path &root, const char *what) {
    State s = stateOf(mem);
    Image im = imageOf(root);
    CHECK(s.folders == im.dirs);
    CHECK_EQ(s.files.size(), im.files.size());
    for (const auto &kv : s.files) {
        auto f = im.files.find(kv.first);
        if (f == im.files.end()) { std::printf("  %s: state has %s, folder has not\n", what, kv.first.c_str()); CHECK(false); continue; }
        CHECK_EQ(kv.second.size, uint64_t(f->second.bytes.size()));
        Fingerprint fp = fingerprint(f->second.bytes.data(), f->second.bytes.size());
        if (!f->second.bytes.empty()) CHECK(kv.second.recipe().pieces.size() == 1 && kv.second.recipe().pieces[0].fp == fp);
    }
}

}  // namespace

TEST(sync_second_device_gets_the_tree_byte_for_byte_with_times_and_flags) {
    World w("sync_tree");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    makeTree(a.root, 11, 60);
    auto ra = a.sync();
    CHECK(ra.value.published.putsJournaled == 60);
    auto rb = b.sync();
    CHECK_EQ(rb.value.pulled.fetched, uint64_t(60));
    CHECK_EQ(rb.value.pulled.waiting, uint64_t(0));
    CHECK(rb.value.pulled.bytesDownloaded > 300000);
    CHECK(same(a.image(), b.image(), true, "tree"));
    CHECK(imageOf(b.root).files.size() == 60);
    bool anyExec = false;
    for (const auto &kv : b.image().files) anyExec = anyExec || kv.second.exec;
    if (hasExecutableFlag()) CHECK(anyExec);   // (a drive with no executable flag, such as NTFS, has none to carry)
    // nothing more to do for anyone
    const size_t batches = journalObjects(w.mem);
    auto again = b.sync();
    CHECK_EQ(again.value.pulled.fetched + again.value.pulled.deleted + again.value.pulled.adopted, uint64_t(0));
    a.sync();
    CHECK_EQ(journalObjects(w.mem), batches);
    CHECK(!leftoverTemp(b.root));
}

TEST(sync_follows_edits_deletes_renames_and_folders_in_both_directions) {
    World w("sync_changes");
    Node a(w.base, "A", w.mem, smallOptions()), b(w.base, "B", w.mem, smallOptions());
    makeTree(a.root, 12, 50);
    a.sync();
    b.sync();
    changeTree(a.root);
    a.sync();
    auto rb = b.sync();
    CHECK(rb.value.pulled.deleted >= 3);
    CHECK(rb.value.pulled.foldersRemoved >= 1);
    CHECK(rb.value.pulled.foldersMade >= 1);
    CHECK_EQ(rb.value.pulled.waiting, uint64_t(0));
    CHECK(same(a.image(), b.image(), true, "A to B"));
    CHECK(b.image().dirs.count("fresh/empty") == 1);
    CHECK(b.image().dirs.count("empty") == 0);
    checkStateIsFolder(w.mem, b.root, "A to B");
    // and back: B changes, A follows
    changeTree(b.root, 1000);
    writeFile(b.root / "second/x.txt", randomBytes(5, 99));
    b.sync();
    auto ra = a.sync();
    CHECK_EQ(ra.value.pulled.waiting, uint64_t(0));
    CHECK(same(a.image(), b.image(), true, "B to A"));
    checkStateIsFolder(w.mem, a.root, "B to A");
    CHECK(copiesIn(a.root).empty());
}

TEST(sync_a_file_becomes_a_folder_and_back_in_both_directions) {
    World w("sync_filefolder");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "x", randomBytes(1, 500));
    writeFile(a.root / "y/z.txt", randomBytes(2, 500));
    writeFile(a.root / "keep.txt", randomBytes(3, 10));
    a.sync();
    b.sync();
    // A: file to folder, folder to file
    fs::remove(a.root / "x");
    writeFile(a.root / "x/inner.txt", randomBytes(4, 800));
    fs::remove_all(a.root / "y");
    writeFile(a.root / "y", randomBytes(5, 600));
    a.sync();
    b.sync();
    CHECK(same(a.image(), b.image(), true, "A turned them"));
    CHECK(fs::is_directory(b.root / "x") && fs::is_regular_file(b.root / "y"));
    // B turns them back
    fs::remove_all(b.root / "x");
    writeFile(b.root / "x", randomBytes(6, 100));
    fs::remove(b.root / "y");
    writeFile(b.root / "y/z.txt", randomBytes(7, 100));
    b.sync();
    a.sync();
    CHECK(same(a.image(), b.image(), true, "B turned them back"));
    CHECK(fs::is_regular_file(a.root / "x") && fs::is_directory(a.root / "y"));
    checkStateIsFolder(w.mem, a.root, "file and folder");
    CHECK(copiesIn(a.root).empty());
}

TEST(sync_a_computer_that_lost_its_state_does_not_make_a_later_edit_a_conflict) {
    World w("sync_lost_state_twin");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "keep.txt", randomBytes(1, 500));
    writeFile(a.root / "f.txt", randomBytes(2, 4000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(3, 4100));  // A's own edit, so the file has a base
    a.sync();
    b.sync();
    // A loses its state folder and joins again under a new identity. Its rescan runs before it can read its own old
    // journal (the listing is late), so it publishes the same bytes again with no base.
    const DeviceId oldId = a.dev->id();
    a.dev.reset();
    fs::remove_all(a.state);
    std::map<std::string, Bytes> hidden;
    for (uint64_t n = 1; n < 10; ++n) {
        auto it = w.mem.objects.find(journalKey(oldId, n));
        if (it == w.mem.objects.end()) continue;
        hidden[it->first] = it->second;
        w.mem.objects.erase(it);
    }
    CHECK(!hidden.empty());
    a.restart();
    CHECK(a.dev->publish().ok());
    w.mem.objects.insert(hidden.begin(), hidden.end());
    a.sync();
    {
        DriveState dd;
        stateOf(w.mem, &dd);
        CHECK_EQ(dd.history("f.txt").size(), size_t(3));  // A's two versions and the twin
    }
    CHECK(copiesIn(a.root).empty());
    // B edits the file it holds (A's second version) before it has read the twin; A and B must both end with
    // the edit as the file itself.
    const Bytes edit = randomBytes(4, 4200);
    writeFile(b.root / "f.txt", edit);
    CHECK(b.dev->publish().ok());
    a.sync();
    b.sync();
    CHECK(copiesIn(a.root).empty());
    CHECK(copiesIn(b.root).empty());
    CHECK(readFile(a.root / "f.txt") == edit);
    CHECK(readFile(b.root / "f.txt") == edit);
    CHECK(same(a.image(), b.image(), true, "after the edit"));
}

TEST(sync_never_destroys_a_local_edit_when_a_newer_version_arrives) {
    World w("sync_nd_edit");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    writeFile(a.root / "other.txt", randomBytes(2, 1000));
    a.sync();
    b.sync();
    const Bytes aBytes = randomBytes(10, 1200), bBytes = randomBytes(11, 1300);
    writeFile(a.root / "f.txt", aBytes);
    a.sync();
    writeFile(b.root / "f.txt", bBytes);  // not published
    auto pr = b.dev->pull();
    CHECK(pr.ok());
    CHECK_EQ(pr.value.waiting, uint64_t(1));
    CHECK_EQ(pr.value.fetched, uint64_t(0));
    CHECK(readFile(b.root / "f.txt") == bBytes);
    b.sync();
    a.sync();
    b.sync();
    CHECK(same(a.image(), b.image(), false, "after the conflict"));
    CHECK(readFile(a.root / "f.txt") == aBytes);  // the earlier change has the path
    auto copies = copiesIn(a.root);
    CHECK_EQ(copies.size(), size_t(1));
    if (copies.size() == 1) {
        CHECK(copies[0].compare(0, 5, "f (ch") == 0);
        CHECK(readFile(a.root / copies[0]) == bBytes);
        CHECK(readFile(b.root / copies[0]) == bBytes);
    }
    CHECK(copiesIn(b.root) == copies);
}

TEST(sync_never_destroys_a_local_edit_when_the_file_is_deleted_elsewhere) {
    World w("sync_nd_delete");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    writeFile(a.root / "g.txt", randomBytes(2, 1000));
    a.sync();
    b.sync();
    fs::remove(a.root / "f.txt");
    a.sync();
    const Bytes bBytes = randomBytes(11, 1300);
    writeFile(b.root / "f.txt", bBytes);
    auto pr = b.dev->pull();
    CHECK(pr.ok());
    CHECK_EQ(pr.value.waiting, uint64_t(1));
    CHECK_EQ(pr.value.deleted, uint64_t(0));
    CHECK(readFile(b.root / "f.txt") == bBytes);
    b.sync();
    a.sync();
    b.sync();
    CHECK(same(a.image(), b.image(), false, "after delete against edit"));
    CHECK(fs::exists(a.root / "f.txt") && readFile(a.root / "f.txt") == bBytes);  // the file stays, everywhere
    CHECK(copiesIn(a.root).empty());
}

TEST(sync_never_destroys_a_new_local_file_where_a_remote_create_wants_the_path) {
    World w("sync_nd_new");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "keep.txt", randomBytes(1, 100));
    a.sync();
    b.sync();
    const Bytes aBytes = randomBytes(10, 400), bBytes = randomBytes(11, 500);
    writeFile(a.root / "n.txt", aBytes);
    a.sync();
    writeFile(b.root / "n.txt", bBytes);
    auto pr = b.dev->pull();
    CHECK(pr.ok());
    CHECK_EQ(pr.value.waiting, uint64_t(1));
    CHECK(readFile(b.root / "n.txt") == bBytes);
    b.sync();
    a.sync();
    b.sync();
    CHECK(same(a.image(), b.image(), false, "after two creates"));
    CHECK(readFile(a.root / "n.txt") == aBytes);
    auto copies = copiesIn(a.root);
    CHECK_EQ(copies.size(), size_t(1));
    if (copies.size() == 1) CHECK(readFile(b.root / copies[0]) == bBytes);
}

TEST(sync_never_overwrites_a_file_changed_between_the_check_and_the_rename) {
    World w("sync_nd_race");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    writeFile(a.root / "f.txt", randomBytes(2, 1100));
    writeFile(a.root / "fresh.txt", randomBytes(3, 900));
    a.sync();
    const Bytes late = randomBytes(77, 1500), lateNew = randomBytes(78, 1600);
    b.dev->hooks.beforeRename = [&](const std::string &path) {
        if (path == "f.txt") writeFile(b.root / "f.txt", late);        // an existing file edited
        if (path == "fresh.txt") writeFile(b.root / "fresh.txt", lateNew);  // a file made where there was none
    };
    auto pr = b.dev->pull();
    CHECK(pr.ok());
    CHECK_EQ(pr.value.waiting, uint64_t(2));
    CHECK_EQ(pr.value.fetched, uint64_t(0));
    CHECK(readFile(b.root / "f.txt") == late);
    CHECK(readFile(b.root / "fresh.txt") == lateNew);
    CHECK(!leftoverTemp(b.root));
    b.dev->hooks.beforeRename = nullptr;
    // and nothing is lost when they settle
    b.sync();
    a.sync();
    b.sync();
    CHECK(same(a.image(), b.image(), false, "after the race"));
    size_t seen = 0;
    for (const auto &kv : a.image().files) seen += kv.second.bytes == late || kv.second.bytes == lateNew;
    CHECK_EQ(seen, size_t(2));
}

namespace {

// A and B both changed f.txt; after they have synced, a copy of B's version exists on both.
struct Conflict {
    World w;
    Node a, b;
    Bytes aBytes = randomBytes(10, 1200), bBytes = randomBytes(11, 1300);
    explicit Conflict(const std::string &name) : w(name), a(w.base, "A", w.mem), b(w.base, "B", w.mem) {
        writeFile(a.root / "f.txt", randomBytes(1, 1000));
        writeFile(a.root / "g.txt", randomBytes(2, 100));
        a.sync();
        b.sync();
        writeFile(a.root / "f.txt", aBytes);
        writeFile(b.root / "f.txt", bBytes);
        a.sync();
        b.sync();
        a.sync();
    }
    std::string copy() {
        auto c = copiesIn(a.root);
        CHECK_EQ(c.size(), size_t(1));
        return c.empty() ? std::string() : c[0];
    }
};

}  // namespace

TEST(sync_conflict_copies_appear_on_both_with_the_same_name_and_bytes_and_are_never_journaled) {
    Conflict c("sync_copy_basic");
    std::string name = c.copy();
    CHECK(!name.empty());
    CHECK(copiesIn(c.b.root) == copiesIn(c.a.root));
    CHECK(readFile(c.a.root / name) == c.bBytes && readFile(c.b.root / name) == c.bBytes);
    CHECK(readFile(c.a.root / "f.txt") == c.aBytes && readFile(c.b.root / "f.txt") == c.aBytes);
    CHECK(same(c.a.image(), c.b.image(), true, "copies"));
    const size_t batches = journalObjects(c.w.mem);
    for (int i = 0; i < 2; ++i) {
        c.a.sync();
        c.b.sync();
    }
    c.a.restart();
    c.b.restart();
    c.a.sync();
    c.b.sync();
    CHECK_EQ(journalObjects(c.w.mem), batches);  // an untouched copy is never journaled
    State s = stateOf(c.w.mem);
    CHECK_EQ(s.files.size(), size_t(3));
}

TEST(sync_editing_or_deleting_a_conflict_copy_settles_it) {
    {
        Conflict c("sync_copy_edit");
        std::string name = c.copy();
        const Bytes edited = randomBytes(55, 777);
        writeFile(c.b.root / name, edited);
        c.b.sync();
        c.a.sync();
        c.b.sync();
        c.a.sync();
        CHECK(same(c.a.image(), c.b.image(), false, "edited copy"));
        CHECK(readFile(c.a.root / name) == edited);
        CHECK(readFile(c.a.root / "f.txt") == c.aBytes);
        CHECK_EQ(copiesIn(c.a.root).size(), size_t(1));  // the same one, no copy of a copy
        State s = stateOf(c.w.mem);
        CHECK_EQ(s.files.size(), size_t(3));
        for (const auto &kv : s.files) CHECK(!kv.second.conflictCopy);
    }
    {
        Conflict c("sync_copy_delete");
        std::string name = c.copy();
        fs::remove(c.a.root / name);  // deleted on the device that did not make it, too
        c.a.sync();
        c.b.sync();
        c.a.sync();
        CHECK(same(c.a.image(), c.b.image(), false, "deleted copy"));
        CHECK(!fs::exists(c.b.root / name));
        CHECK(readFile(c.b.root / "f.txt") == c.aBytes);
        State s = stateOf(c.w.mem);
        CHECK_EQ(s.files.size(), size_t(2));
        for (const auto &kv : s.files) CHECK(!kv.second.conflictCopy);
    }
}

namespace {
// A and B both have d3/x. A removes the folder and saves a FILE named d3;
// B adds d3/y. `aFirst` says whose change reaches the drive first.
struct Swap {
    World w;
    Node a, b;
    Bytes aBytes = randomBytes(20, 900), yBytes = randomBytes(21, 400);
    explicit Swap(const std::string &name, bool aFirst) : w(name), a(w.base, "A", w.mem), b(w.base, "B", w.mem) {
        writeFile(a.root / "d3/x", randomBytes(1, 300));
        writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
        a.sync();
        b.sync();
        fs::remove_all(a.root / "d3");
        writeFile(a.root / "d3", aBytes);
        writeFile(b.root / "d3/y", yBytes);
        if (aFirst) {
            a.sync();
            b.sync();
        } else {
            b.sync();
            a.sync();
        }
        for (int i = 0; i < 3; ++i) {
            a.sync();
            b.sync();
        }
    }
    std::string copy() {
        auto c = copiesIn(a.root);
        CHECK_EQ(c.size(), size_t(1));
        return c.empty() ? std::string() : c[0];
    }
};
}  // namespace

TEST(sync_a_file_and_a_folder_made_at_one_name_on_two_computers_end_the_same) {
    for (int aFirst = 0; aFirst < 2; ++aFirst) {
        Swap c(aFirst ? "sync_swap_a_first" : "sync_swap_b_first", aFirst != 0);
        CHECK(same(c.a.image(), c.b.image(), false, "swap"));
        CHECK(fs::is_directory(c.a.root / "d3") && fs::is_directory(c.b.root / "d3"));
        CHECK(readFile(c.a.root / "d3/y") == c.yBytes && readFile(c.b.root / "d3/y") == c.yBytes);
        CHECK(!fs::exists(c.a.root / "d3/x") && !fs::exists(c.b.root / "d3/x"));
        const std::string name = c.copy();
        CHECK(name.size() > 11 && name.compare(0, 18, "d3 (changed on A, ") == 0);
        CHECK(readFile(c.a.root / name) == c.aBytes && readFile(c.b.root / name) == c.aBytes);
        CHECK_EQ(c.a.image().files.size(), size_t(3));  // (the copy, d3/y, and the file that keeps the folder from being emptied)
        checkStateIsFolder(c.w.mem, c.a.root, "swap");
        // quiet: the untouched copy is never journaled
        const size_t batches = journalObjects(c.w.mem);
        c.a.restart();
        c.a.sync();
        c.b.sync();
        CHECK_EQ(journalObjects(c.w.mem), batches);
    }
}

TEST(sync_a_shadow_copy_can_be_edited_or_deleted_and_the_file_never_comes_back) {
    for (int del = 0; del < 2; ++del) {
        Swap c(del ? "sync_swap_delete" : "sync_swap_edit", true);
        const std::string name = c.copy();
        const Bytes edited = randomBytes(77, 555);
        if (del) fs::remove(c.b.root / name);
        else writeFile(c.b.root / name, edited);
        c.b.sync();
        c.a.sync();
        c.b.sync();
        // what is under d3 goes away: the file must not take the name back
        fs::remove(c.a.root / "d3/y");
        c.a.sync();
        c.b.sync();
        c.a.sync();
        CHECK(same(c.a.image(), c.b.image(), false, "settled swap"));
        CHECK(!fs::is_regular_file(c.a.root / "d3"));
        CHECK_EQ(fs::exists(c.a.root / name) ? 1 : 0, del ? 0 : 1);
        if (!del) CHECK(readFile(c.a.root / name) == edited);
        checkStateIsFolder(c.w.mem, c.a.root, "settled swap");
    }
}

TEST(sync_a_shadowed_file_comes_back_when_the_folder_under_it_empties) {
    Swap c("sync_swap_back", true);
    const std::string name = c.copy();
    fs::remove(c.b.root / "d3/y");
    c.b.sync();
    c.a.sync();
    c.b.sync();
    CHECK(same(c.a.image(), c.b.image(), false, "back"));
    CHECK(readFile(c.a.root / "d3") == c.aBytes);
    CHECK(!fs::exists(c.a.root / name));
}

TEST(sync_editing_the_main_file_while_a_copy_exists_keeps_the_newest_there) {
    for (int unheld = 0; unheld < 2; ++unheld) {
        World w(unheld ? "sync_keep_unheld" : "sync_keep");
        Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
        writeFile(a.root / "f.txt", randomBytes(1, 1000));
        a.sync();
        b.sync();
        const Bytes a1 = randomBytes(10, 1200), b1 = randomBytes(11, 1300), a2 = randomBytes(12, 1400);
        writeFile(a.root / "f.txt", a1);
        writeFile(b.root / "f.txt", b1);
        a.sync();
        b.sync();  // B's version is the copy
        if (!unheld) a.sync();  // A holds the copy on its disk, or has not even fetched it
        writeFile(a.root / "f.txt", a2);
        a.sync();
        b.sync();
        a.sync();
        CHECK(same(a.image(), b.image(), false, "keep"));
        CHECK(readFile(a.root / "f.txt") == a2 && readFile(b.root / "f.txt") == a2);
        auto copies = copiesIn(a.root);
        CHECK_EQ(copies.size(), size_t(1));
        if (copies.size() == 1) CHECK(readFile(b.root / copies[0]) == b1);  // an ordinary file now
        State s = stateOf(w.mem);
        CHECK_EQ(s.files.size(), size_t(2));
        for (const auto &kv : s.files) CHECK(!kv.second.conflictCopy);
        // and it stays that way
        const size_t batches = journalObjects(w.mem);
        b.sync();
        a.sync();
        CHECK_EQ(journalObjects(w.mem), batches);
    }
}

TEST(sync_a_stop_after_journaling_a_keep_of_a_copy_not_fetched_loses_nothing) {
    World w("sync_keep_stop");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f.txt", randomBytes(1, 1000));
    a.sync();
    b.sync();
    const Bytes a1 = randomBytes(10, 1200), b1 = randomBytes(11, 1300), a2 = randomBytes(12, 1400);
    writeFile(a.root / "f.txt", a1);
    writeFile(b.root / "f.txt", b1);
    a.sync();
    b.sync();  // B's version is the copy; A has not fetched it
    writeFile(a.root / "f.txt", a2);
    // A journals the edit and the keep of B's copy, and is killed before it saves its snapshot.
    a.dev->hooks.stopAfterBatch = [](size_t) { return true; };
    auto killed = a.dev->publish();
    CHECK(!killed.ok());
    a.restart();
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));  // the copy is not on A's disk, and that is not a delete
    a.sync();
    b.sync();
    a.sync();
    CHECK(same(a.image(), b.image(), false, "keep stop"));
    auto copies = copiesIn(a.root);
    CHECK_EQ(copies.size(), size_t(1));
    if (copies.size() == 1) CHECK(readFile(a.root / copies[0]) == b1 && readFile(b.root / copies[0]) == b1);
    CHECK(readFile(a.root / "f.txt") == a2 && readFile(b.root / "f.txt") == a2);
    State st = stateOf(w.mem);
    CHECK_EQ(st.files.size(), size_t(2));
}

TEST(sync_deleting_the_main_file_while_a_copy_exists_keeps_the_copy) {
    for (int unheld = 0; unheld < 2; ++unheld) {
        World w(unheld ? "sync_keep_del_unheld" : "sync_keep_del");
        Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
        writeFile(a.root / "f.txt", randomBytes(1, 1000));
        writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
        a.sync();
        b.sync();
        const Bytes a1 = randomBytes(10, 1200), b1 = randomBytes(11, 1300);
        writeFile(a.root / "f.txt", a1);
        writeFile(b.root / "f.txt", b1);
        a.sync();
        b.sync();  // B's version is the copy
        if (!unheld) a.sync();  // A holds the copy on its disk, or has not even fetched it
        fs::remove(a.root / "f.txt");
        auto pa = a.dev->publish();
        CHECK(pa.ok());
        CHECK_EQ(pa.value.deletesJournaled, uint64_t(1));
        CHECK_EQ(pa.value.keepsJournaled, uint64_t(1));  // in the same batch as the delete
        CHECK_EQ(pa.value.batchesWritten, uint64_t(1));
        CHECK(a.dev->pull().ok());
        b.sync();
        a.sync();
        CHECK(same(a.image(), b.image(), false, "keep after delete"));
        CHECK(!fs::exists(a.root / "f.txt") && !fs::exists(b.root / "f.txt"));  // the main path is gone
        auto copies = copiesIn(a.root);
        CHECK_EQ(copies.size(), size_t(1));
        if (copies.size() == 1) CHECK(readFile(a.root / copies[0]) == b1 && readFile(b.root / copies[0]) == b1);
        State s = stateOf(w.mem);
        CHECK_EQ(s.files.size(), size_t(2));  // only the copy, an ordinary file now, and the file that keeps the folder from being emptied
        for (const auto &kv : s.files) CHECK(!kv.second.conflictCopy);
        const size_t batches = journalObjects(w.mem);
        b.sync();
        a.sync();
        CHECK_EQ(journalObjects(w.mem), batches);
    }
}

namespace {

// B has pulled nothing of A's second round yet; B also has a local edit that is not published.
struct StopWorld {
    World w;
    FailingStore failing;
    Node a, b;
    Bytes userEdit = randomBytes(99, 640);
    explicit StopWorld(const std::string &name, int files = 12)
        : w(name), failing(w.mem), a(w.base, "A", w.mem, smallOptions()), b(w.base, "B", failing, smallOptions()) {
        makeTree(a.root, 21, files);
        writeFile(a.root / "mine/keep.txt", randomBytes(5, 300));
        a.sync();
        b.sync();
        changeTree(a.root);
        a.sync();
        writeFile(b.root / "mine/keep.txt", userEdit);
    }
    // After a stop: a new program starts, everyone syncs, and everything is as it must be.
    void recover() {
        b.restart();
        CHECK(b.dev->sync().ok());
        CHECK(a.dev->sync().ok());
        CHECK(b.dev->sync().ok());
        CHECK(same(a.image(), b.image(), false, "after recovery"));
        CHECK(readFile(a.root / "mine/keep.txt") == userEdit);  // no user bytes lost
        CHECK(!leftoverTemp(b.root));
        CHECK(copiesIn(a.root).empty());
        // nothing was journaled that the dead run did not intend: B wrote its one edit
        CHECK_EQ(changesOf(w.mem, b.dev->id()), size_t(1));
        if (changesOf(w.mem, b.dev->id()) != 1) {
            JournalReader reader(w.mem);
            for (const Batch &bt : reader.readAfter(b.dev->id(), 0).value)
                for (const Change &c : bt.changes) std::printf("   B journaled kind %d %s\n", int(c.kind), c.path.c_str());
        }
        checkStateIsFolder(w.mem, b.root, "after recovery");
    }
};

}  // namespace

namespace {
void stopAtAnyRequestOfAPull(int files) {
    int covered = 0;
    for (int n = 1; n < 2000; ++n) {
        StopWorld s("sync_stop_request", files);
        s.failing.arm(n);
        auto r = s.b.dev->pull();
        if (!s.failing.failed) {
            CHECK(r.ok());
            CHECK(n > 6);  // (each pack is asked for once now, so a pull of this tree makes about 8 requests, not 10 or more)
            break;
        }
        CHECK(!r.ok() || s.failing.failedOnRoster);  // a failed roster request is no failure of the round
        ++covered;
        s.failing.arm(0);
        s.recover();
    }
    std::printf("  a pull stopped at each of %d requests\n", covered);
    CHECK(covered >= 6);
}
}  // namespace

TEST(sync_stopped_at_any_request_of_a_pull_loses_and_repeats_nothing) { stopAtAnyRequestOfAPull(12); }
SLOW_TEST(sync_slow_stopped_at_any_request_of_a_pull_with_a_bigger_tree) { stopAtAnyRequestOfAPull(40); }

// B publishes 24 new files (about 12 packs) with four workers, and the n-th request of the round fails.
// Whichever worker made it, nothing is lost, nothing is journaled twice, and a later round settles.
TEST(sync_stopped_at_any_request_of_a_parallel_publish_loses_and_repeats_nothing) {
    int covered = 0;
    for (int n = 1; n < 400; ++n) {
        StopWorld s("sync_stop_parallel");
        for (int i = 0; i < 24; ++i) writeFile(s.b.root / "bulk" / ("f" + std::to_string(i)), randomBytes(700 + uint64_t(i), 20000));
        s.failing.arm(n);
        auto r = s.b.dev->publish();
        if (!s.failing.failed) {
            CHECK(r.ok());
            CHECK(n > 10);
            break;
        }
        CHECK(!r.ok() || s.failing.failedOnRoster);  // a failed roster request is no failure of the round
        ++covered;
        s.failing.arm(0);
        s.b.restart();
        CHECK(s.b.dev->sync().ok());
        CHECK(s.a.dev->sync().ok());
        CHECK(s.b.dev->sync().ok());
        CHECK(same(s.a.image(), s.b.image(), false, "after a stopped parallel publish"));
        CHECK(readFile(s.a.root / "mine/keep.txt") == s.userEdit);
        CHECK(!leftoverTemp(s.b.root));
        checkStateIsFolder(s.w.mem, s.b.root, "after a stopped parallel publish");
        // 24 files and the user's edit, each journaled once
        CHECK_EQ(changesOf(s.w.mem, s.b.dev->id()), size_t(25));
    }
    std::printf("  a publish with four workers stopped at each of %d requests\n", covered);
    CHECK(covered >= 10);
}

namespace {
void stopAfterEachChangeOnDisk(int files) {
    int covered = 0;
    for (int k = 1; k < 500; ++k) {
        StopWorld s("sync_stop_disk", files);
        int count = 0;
        s.b.dev->hooks.afterDiskChange = [&](const std::string &) { return ++count == k; };
        auto r = s.b.dev->pull();
        if (count < k) {
            CHECK(r.ok());
            break;
        }
        CHECK(!r.ok() || s.failing.failedOnRoster);  // a failed roster request is no failure of the round
        ++covered;
        s.recover();
    }
    // and just before the last snapshot is saved
    {
        StopWorld s("sync_stop_snapshot", files);
        s.b.dev->hooks.stopBeforeSnapshot = [] { return true; };
        CHECK(!s.b.dev->pull().ok());
        ++covered;
        s.recover();
    }
    std::printf("  a pull stopped after each of %d changes on disk, and before its last snapshot\n", covered);
    CHECK(covered >= 10);
}
}  // namespace

TEST(sync_stopped_between_a_change_on_disk_and_the_snapshot_loses_and_repeats_nothing) { stopAfterEachChangeOnDisk(12); }
SLOW_TEST(sync_slow_stopped_between_a_change_on_disk_and_the_snapshot_with_a_bigger_tree) { stopAfterEachChangeOnDisk(40); }

// A pull restores a group of files, makes the group durable with one call, then renames each.
// Stopped just after the group is restored, or just after it is durable: nothing is lost or repeated.
TEST(sync_stopped_before_and_after_a_groups_durable_step_loses_and_repeats_nothing) {
    for (int stage = 0; stage < 2; ++stage) {
        StopWorld s("sync_stop_group");
        int renamedFiles = 0;
        s.b.dev->hooks.afterDiskChange = [&](const std::string &path) {
            if (fs::is_regular_file(s.b.root / path)) ++renamedFiles;
            return false;
        };
        if (stage == 0) s.b.dev->hooks.stopAfterGroupRestored = [] { return true; };
        else s.b.dev->hooks.stopAfterGroupDurable = [] { return true; };
        CHECK(!s.b.dev->pull().ok());
        CHECK_EQ(renamedFiles, 0);  // stopped before any rename
        s.b.dev->hooks = Device::TestHooks();
        s.recover();
    }
}

// If the disk refuses to make the group durable, no file of the group is renamed into place.
TEST(sync_a_group_whose_durable_step_fails_renames_nothing) {
    StopWorld s("sync_durable_fails");
    int renamedFiles = 0;
    s.b.dev->hooks.afterDiskChange = [&](const std::string &path) {
        if (fs::is_regular_file(s.b.root / path)) ++renamedFiles;
        return false;
    };
    s.b.dev->hooks.failGroupSync = [] { return true; };
    auto r = s.b.dev->pull();
    CHECK(!r.ok());
    CHECK_EQ(renamedFiles, 0);
    CHECK(!fs::exists(s.b.root / "new/a.txt"));  // a file the pull would have made
    CHECK(!leftoverTemp(s.b.root));
    s.b.dev->hooks = Device::TestHooks();
    s.recover();
}

TEST(sync_stopped_pull_adopts_what_it_did_and_journals_nothing_for_it) {
    StopWorld s("sync_stop_adopt");
    int count = 0;
    std::vector<std::string> placedByPull;
    // stop after the third file has been renamed into place
    s.b.dev->hooks.afterDiskChange = [&](const std::string &path) {
        if (fs::is_regular_file(s.b.root / path)) placedByPull.push_back(path);
        return fs::is_regular_file(s.b.root / path) && ++count == 3;
    };
    CHECK(!s.b.dev->pull().ok());
    CHECK(fs::exists(s.b.state / "placing"));
    CHECK_EQ(placedByPull.size(), size_t(3));
    s.b.restart();
    auto p = s.b.dev->publish();
    CHECK(p.ok());
    // The files the stopped pull placed were recorded in its placement record, so no scan has to adopt them: none was adopted,
    // none was put (the journal holds the user's edit and nothing else), and the record has done its work and is gone.
    CHECK_EQ(p.value.adopted, uint64_t(0));
    CHECK_EQ(changesOf(s.w.mem, s.b.dev->id()), size_t(1));
    CHECK(!fs::exists(s.b.state / "placing"));
    CHECK_EQ(p.value.putsJournaled, uint64_t(1));  // only the user's edit
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(p.value.foldersJournaled, uint64_t(0));
}

namespace {

struct Chaos {
    std::mt19937_64 g;
    uint64_t serial = 0;
    std::vector<std::string> pool;
    explicit Chaos(uint64_t seed) : g(seed) {
        for (int i = 0; i < 10; ++i) pool.push_back("t" + std::to_string(i));
        for (int d = 0; d < 3; ++d)
            for (int i = 0; i < 10; ++i) pool.push_back("d" + std::to_string(d) + "/f" + std::to_string(i));
        for (int d = 2; d < 4; ++d)
            for (int i = 0; i < 10; ++i) pool.push_back("d" + std::to_string(d) + "/s0/f" + std::to_string(i));
        for (const char *p : {"d0", "d1", "d2/s0", "d3/s0", "d3"}) pool.push_back(p);  // names that are folders elsewhere
    }
    // Makes the folders above `rel`, turning a file in the way into a folder; false if impossible.
    static bool prepare(const fs::path &root, const std::string &rel) {
        std::error_code ec;
        fs::path p = root;
        std::string cur;
        size_t at = 0;
        for (;;) {
            size_t slash = rel.find('/', at);
            if (slash == std::string::npos) break;
            p = root / rel.substr(0, slash);
            if (fs::is_regular_file(p, ec)) fs::remove(p, ec);
            if (!fs::exists(p, ec)) fs::create_directory(p, ec);
            at = slash + 1;
        }
        fs::path target = root / rel;
        if (fs::is_directory(target, ec)) {
            if (!fs::is_empty(target, ec)) return false;
            fs::remove(target, ec);
        }
        return true;
    }
    void step(const fs::path &root) {
        std::error_code ec;
        Image im = imageOf(root);
        std::vector<std::string> files, dirs;
        for (const auto &kv : im.files) files.push_back(kv.first);
        for (const auto &d : im.dirs) dirs.push_back(d);
        auto pick = [&](const std::vector<std::string> &v) { return v[size_t(g() % v.size())]; };
        switch (g() % 10) {
        case 0: case 1: case 2: case 3: {  // create or edit
            std::string p = pick(pool);
            if (prepare(root, p)) writeFile(root / p, randomBytes(++serial * 7919, size_t(g() % 5 == 0 ? 0 : 1 + g() % 2500)));
            break;
        }
        case 4: case 5:
            if (!files.empty()) fs::remove(root / pick(files), ec);
            break;
        case 6: case 7:
            if (!files.empty()) {  // rename
                std::string from = pick(files), to = pick(pool);
                if (to != from && prepare(root, to)) fs::rename(root / from, root / to, ec);
            }
            break;
        case 8: {  // an empty folder
            std::string p = "e" + std::to_string(g() % 4) + (g() % 2 ? "/n" + std::to_string(g() % 2) : "");
            if (prepare(root, p) && !fs::exists(root / p, ec)) fs::create_directory(root / p, ec);
            break;
        }
        default:
            if (!dirs.empty() && g() % 3 == 0) fs::remove_all(root / pick(dirs), ec);
            else if (!dirs.empty()) fs::remove(root / pick(dirs), ec);  // only if empty
        }
    }
};

std::string fpHex(const Bytes &b) { return toHex(fingerprint(b.data(), b.size())); }

}  // namespace

namespace {
void threeDevicesOverRandomRounds(int totalRounds) {
    World w("sync_random");
    Device::Options o;
    o.changesPerBatch = 7;
    o.packTarget = 64 * 1024;
    std::vector<std::unique_ptr<Node>> nodes;
    for (const char *name : {"A", "B", "C"}) nodes.emplace_back(new Node(w.base, name, w.mem, o));
    Chaos chaos(20261127);
    uint64_t keeps = 0, waitingSeen = 0;
    std::set<std::pair<std::string, std::string>> published;  // (path, fingerprint of the bytes)
    auto record = [&](Node &n) {
        for (const auto &kv : n.image().files)
            if (kv.first.find(" (changed on ") == std::string::npos) published.insert({kv.first, fpHex(kv.second.bytes)});
    };
    auto syncOne = [&](Node &n) {
        auto p = n.dev->publish();
        CHECK(p.ok());
        if (!p.ok()) std::printf("  publish: %s\n", p.status.message.c_str());
        record(n);  // everything on the disk is in the journal now
        keeps += p.value.keepsJournaled;
        auto g = n.dev->pull();
        CHECK(g.ok());
        if (!g.ok()) std::printf("  pull: %s\n", g.status.message.c_str());
        waitingSeen += g.value.waiting;
        return p.value.batchesWritten + g.value.fetched + g.value.deleted + g.value.adopted + g.value.foldersMade +
               g.value.foldersRemoved + p.value.adopted;
    };
    for (int round = 0; round < totalRounds; ++round) {
        for (auto &n : nodes)
            for (uint64_t k = 1 + chaos.g() % 4; k > 0; --k) chaos.step(n->root);
        for (auto &n : nodes)
            if (chaos.g() % 3 != 0) syncOne(*n);
    }
    int rounds = 0, quiet = 0;
    while (quiet < 2 && rounds < 6) {
        uint64_t changed = 0;
        for (auto &n : nodes) changed += syncOne(*n);
        ++rounds;
        quiet = changed ? 0 : quiet + 1;
    }
    std::printf("  settled after %d final rounds\n", rounds);
    CHECK(quiet >= 2);
    Image first = nodes[0]->image();
    for (size_t i = 1; i < nodes.size(); ++i) CHECK(same(first, nodes[i]->image(), false, "converged"));
    DriveState ds;
    State s = stateOf(w.mem, &ds);
    CHECK(s.folders == first.dirs);
    CHECK_EQ(s.files.size(), first.files.size());
    for (const auto &kv : s.files) {
        auto f = first.files.find(kv.first);
        CHECK(f != first.files.end());
        if (f == first.files.end()) continue;
        CHECK_EQ(kv.second.size, uint64_t(f->second.bytes.size()));
        if (!f->second.bytes.empty())
            CHECK(kv.second.recipe().pieces.size() == 1 && toHex(kv.second.recipe().pieces[0].fp) == fpHex(f->second.bytes));
    }
    // every version any device finished publishing is in the folders or in the history of its path
    size_t missing = 0;
    for (const auto &pv : published) {
        auto f = first.files.find(pv.first);
        if (f != first.files.end() && fpHex(f->second.bytes) == pv.second) continue;
        bool found = false;
        for (const HistoryEntry &h : ds.history(pv.first))
            if (h.kind == Change::Put) {
                std::string fp = h.recipe.pieces.empty() ? fpHex(Bytes()) : toHex(h.recipe.pieces[0].fp);
                found = found || fp == pv.second;
            }
        if (!found) ++missing;
    }
    CHECK_EQ(missing, size_t(0));
    // The run must have met the case it is for: a put at a path that has a copy. (It used to need a pull that
    // had to wait too, but the waits came only from a file and a folder at one name, which the state now settles;
    // waiting for an unpublished local change is tested above.)
    CHECK(keeps >= 1);
    size_t copies = copiesIn(nodes[0]->root).size();
    std::printf("  %zu published versions checked, %zu conflict copies at the end, %llu copies kept, %llu waits, %zu batches\n",
                published.size(), copies, (unsigned long long)keeps, (unsigned long long)waitingSeen, journalObjects(w.mem));
}
}  // namespace

TEST(sync_three_devices_converge_over_60_random_rounds) { threeDevicesOverRandomRounds(60); }
SLOW_TEST(sync_slow_three_devices_converge_over_150_random_rounds) { threeDevicesOverRandomRounds(150); }

namespace {
// A device pulls `count` small files from nothing; returns what the pull did and its seconds.
double pullSmallFilesFromNothing(int count, PullSummary &out) {
    World w("sync_speed");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    for (int i = 0; i < count; ++i) {
        fs::path p = a.root / ("d" + std::to_string(i % 50)) / ("f" + std::to_string(i));
        fs::create_directories(p.parent_path());
        std::ofstream o(p, std::ios::binary);
        o << "file number " << i << " " << (i * 7919 % 1000);
    }
    CHECK(a.dev->publish().ok());
    auto t0 = std::chrono::steady_clock::now();
    auto r = b.dev->pull();
    auto t1 = std::chrono::steady_clock::now();
    CHECK(r.ok());
    out = r.value;
    CHECK(same(a.image(), b.image(), false, "small files"));
    return std::chrono::duration<double>(t1 - t0).count();
}
}  // namespace

// Requests are what a storage company charges for: the count must not grow with the number of files.
TEST(sync_pull_of_1000_small_files_makes_under_40_requests) {
    PullSummary p;
    pullSmallFilesFromNothing(1000, p);
    CHECK_EQ(p.fetched, uint64_t(1000));
    CHECK(p.storeRequests < 40);
}

SLOW_TEST(sync_speed_pull_5000_small_files_from_nothing) {
    PullSummary p;
    double secs = pullSmallFilesFromNothing(5000, p);
    CHECK_EQ(p.fetched, uint64_t(5000));
    CHECK(p.storeRequests < 40);
    std::printf("  speed: a device pulled 5000 small files from nothing in %.2f s (%llu requests; Release build only means anything)\n",
                secs, (unsigned long long)p.storeRequests);
}

// ---- a pack that lies or rots: the file's bytes must get back into the bucket

namespace {
size_t packCount(MemStore &mem) {
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, 6, "packs/") == 0;
    return n;
}
}  // namespace

// A pack whose index claims a fingerprint over garbage must not make publish skip the upload for good.
TEST(sync_a_pack_that_lies_about_a_piece_is_repaired_by_verify) {
    World w("sync_lying_pack");
    const std::string content = "the user's precious file contents";
    const Fingerprint fp = fingerprint(reinterpret_cast<const uint8_t *>(content.data()), content.size());
    Bytes pack(content.size(), 'X');  // garbage where the piece should be
    PackEntry e;
    e.fp = fp;
    e.offset = 0;
    e.length = uint32_t(content.size());
    sealPack(pack, {e});
    w.mem.put(std::string(kPackPrefix) + std::string(64, '0'), pack);  // the name is not checked
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    // A has listed the packs (verify does), so it knows the lying one and does not store the piece again.
    CHECK(a.dev->verify().ok());
    writeFile(a.root / "doc.txt", Bytes(content.begin(), content.end()));
    CHECK(a.dev->publish().ok());
    const size_t journals = journalObjects(w.mem);
    auto g = b.dev->pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.failed, uint64_t(1));
    CHECK(!fs::exists(b.root / "doc.txt"));
    CHECK_EQ(journalObjects(w.mem), journals);  // a failed pull journals nothing
    // The computer that has the file finds out when it checks, and uploads the piece again.
    auto v = a.dev->verify();
    CHECK(v.ok());
    CHECK_EQ(v.value.piecesBad, uint64_t(1));
    CHECK_EQ(v.value.filesRestored, uint64_t(1));
    CHECK_EQ(journalObjects(w.mem), journals);  // the recipe is the same: nothing to journal
    b.restart();  // the bad list is kept on disk
    auto g2 = b.dev->pull();
    CHECK(g2.ok());
    CHECK_EQ(g2.value.failed, uint64_t(0));
    CHECK(fs::exists(b.root / "doc.txt"));
    CHECK(readFile(b.root / "doc.txt") == Bytes(content.begin(), content.end()));
}

// Plain decay: a byte of a stored pack changes after the file was published.
TEST(sync_a_rotted_pack_is_repaired_from_a_computer_that_has_the_file) {
    World w("sync_rotted_pack");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes data = randomBytes(77, 300000);
    writeFile(a.root / "big.bin", data);
    writeFile(a.root / "small.txt", Bytes{'h', 'i'});
    CHECK(a.dev->publish().ok());
    const size_t journals = journalObjects(w.mem);
    CHECK_EQ(packCount(w.mem), size_t(1));
    for (auto &kv : w.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) kv.second[100] ^= 0x55;  // inside the first piece
    auto g = b.dev->pull();
    CHECK(g.ok());
    CHECK(g.value.failed >= 1);
    CHECK(!g.value.failures.empty());
    CHECK(fs::exists(b.state / "badpieces"));
    // Asking again without a repair fails the same way, and costs the bucket nothing new.
    CHECK(b.dev->pull().value.failed >= 1);
    CHECK_EQ(journalObjects(w.mem), journals);
    auto s = a.dev->sync();  // sync does not check pieces by itself
    CHECK(s.ok());
    CHECK_EQ(packCount(w.mem), size_t(1));
    auto v = a.dev->verify();
    CHECK(v.ok());
    CHECK(v.value.piecesBad >= 1);
    CHECK_EQ(v.value.filesRestored, uint64_t(1));
    CHECK_EQ(packCount(w.mem), size_t(2));  // the piece went up again, in a new pack
    CHECK_EQ(journalObjects(w.mem), journals);
    // Checking again finds a healthy drive and uploads nothing.
    auto v2 = a.dev->verify();
    CHECK(v2.ok());
    CHECK_EQ(v2.value.filesRestored, uint64_t(0));
    CHECK_EQ(packCount(w.mem), size_t(2));
    auto g2 = b.dev->pull();
    CHECK(g2.ok());
    CHECK_EQ(g2.value.failed, uint64_t(0));
    CHECK(readFile(b.root / "big.bin") == data);
    CHECK(readFile(b.root / "small.txt") == (Bytes{'h', 'i'}));
}

// A file that changed on the disk since is left to publish; verify never journals or guesses.
TEST(sync_verify_leaves_a_changed_file_to_publish) {
    World w("sync_verify_changed");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "f.bin", randomBytes(5, 50000));
    CHECK(a.dev->publish().ok());
    for (auto &kv : w.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) kv.second[10] ^= 1;
    writeFile(a.root / "f.bin", randomBytes(6, 50000));  // edited, not published yet
    const size_t journals = journalObjects(w.mem);
    auto v = a.dev->verify();
    CHECK(v.ok());
    CHECK_EQ(v.value.filesRestored, uint64_t(0));
    CHECK_EQ(v.value.unrepaired, uint64_t(1));
    CHECK_EQ(journalObjects(w.mem), journals);
    CHECK(readFile(a.root / "f.bin") == randomBytes(6, 50000));
}

// ---- a device whose own journal is damaged

namespace {
size_t objectsOf(MemStore &mem, const DeviceId &id) {
    const std::string prefix = std::string(kJournalPrefix) + toHex(id) + "/";
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, prefix.size(), prefix) == 0;
    return n;
}
bool anyConflictCopy(const fs::path &root) {
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->path().filename().string().find(" (changed on ") != std::string::npos) return true;
    return false;
}
}  // namespace

TEST(sync_a_damaged_batch_in_its_own_journal_moves_the_device_to_a_new_id) {
    World w("sync_own_damage");
    Device::Options o;
    o.changesPerBatch = 1;  // a batch for every change
    Node a(w.base, "A", w.mem, o), b(w.base, "B", w.mem);
    writeFile(a.root / "f1", randomBytes(1, 400));
    CHECK(a.dev->publish().ok());
    writeFile(a.root / "f2", randomBytes(2, 400));
    CHECK(a.dev->publish().ok());
    writeFile(a.root / "f3", randomBytes(3, 400));
    CHECK(a.dev->publish().ok());
    const DeviceId oldId = a.dev->id();
    w.mem.objects[journalKey(oldId, 2)] = Bytes{1, 2, 3, 4};  // the middle of the journal rots
    writeFile(a.root / "f1", randomBytes(11, 400));           // edits after the damage
    writeFile(a.root / "f4", randomBytes(4, 400));
    CHECK(a.dev->publish().ok());  // still under the old id: this run has not looked back
    const size_t oldObjects = objectsOf(w.mem, oldId);
    a.restart();
    // A restart trusts its cache of batches it has read and checked; the check of the drive reads them all again.
    CHECK(a.dev->verify().ok());
    writeFile(a.root / "f5", randomBytes(5, 400));
    CHECK(a.sync().ok());
    CHECK(a.dev->id() != oldId);
    CHECK(a.dev->name() == "A");
    CHECK_EQ(objectsOf(w.mem, oldId), oldObjects);  // nothing more under the old id
    CHECK(b.sync().ok());
    CHECK(same(a.image(), b.image(), false, "after the move"));
    CHECK(readFile(b.root / "f1") == randomBytes(11, 400));
    for (const char *f : {"f2", "f3", "f4", "f5"}) CHECK(fs::exists(b.root / f));
    CHECK(!anyConflictCopy(b.root));
    CHECK(!anyConflictCopy(a.root));
    // The new id stays through restarts, and the old one is never taken back.
    const DeviceId fresh = a.dev->id();
    a.restart();
    writeFile(a.root / "f6", randomBytes(6, 400));
    CHECK(a.sync().ok());
    CHECK(a.dev->id() == fresh);
    CHECK_EQ(objectsOf(w.mem, oldId), oldObjects);
    CHECK(b.sync().ok());
    CHECK(fs::exists(b.root / "f6"));
    CHECK(!anyConflictCopy(b.root));
}

// The damage hides A's later batches from A only (B read them before): A puts its file again under the new
// id, and what it puts must build on the version the file was edited from, or the two same-bytes versions
// part ways the moment anyone edits the file, and that edit becomes a conflict copy.
TEST(sync_a_file_put_again_under_a_new_id_builds_on_the_version_it_was_edited_from) {
    World w("sync_own_damage_base");
    Device::Options o;
    o.changesPerBatch = 1;
    Node a(w.base, "A", w.mem, o), b(w.base, "B", w.mem);
    writeFile(b.root / "f", randomBytes(1, 400));
    CHECK(b.dev->publish().ok());
    CHECK(a.sync().ok());
    writeFile(a.root / "g", randomBytes(2, 400));
    CHECK(a.dev->publish().ok());  // A's batch 1
    writeFile(a.root / "f", randomBytes(3, 400));
    CHECK(a.dev->publish().ok());  // A's batch 2: the edit of B's file
    CHECK(b.sync().ok());
    const DeviceId oldId = a.dev->id();
    const Bytes whole = w.mem.objects[journalKey(oldId, 1)];
    w.mem.objects[journalKey(oldId, 1)] = Bytes{1, 2, 3, 4};  // batch 1 is unreadable for a while: A cannot read past it
    a.restart();
    CHECK(a.dev->verify().ok());
    CHECK(a.sync().ok());
    CHECK(a.dev->id() != oldId);
    w.mem.objects[journalKey(oldId, 1)] = whole;  // and readable again
    CHECK(a.sync().ok());
    CHECK(b.sync().ok());
    writeFile(b.root / "f", randomBytes(4, 400));  // an ordinary edit, based on the version B holds
    CHECK(b.sync().ok());
    CHECK(a.sync().ok());
    CHECK(b.sync().ok());
    CHECK(!anyConflictCopy(a.root));
    CHECK(!anyConflictCopy(b.root));
    CHECK(readFile(a.root / "f") == randomBytes(4, 400));
    CHECK(readFile(b.root / "f") == randomBytes(4, 400));
    CHECK(same(a.image(), b.image(), false, "after the edit"));
}

// The version the path has in A's view is not the version A edited from: B's later edit X2 of the file is in
// A's view (A read B's batch) but was never applied to A's disk. A's edit, put again under the new id, must
// build on V1 (what A edited from), so X2 and A's edit are two edits of V1: a conflict copy, nothing lost.
TEST(sync_a_file_put_again_under_a_new_id_does_not_replace_an_edit_it_never_saw) {
    World w("sync_own_damage_unseen_edit");
    Device::Options o;
    o.changesPerBatch = 1;
    Node a(w.base, "A", w.mem, o), b(w.base, "B", w.mem);
    writeFile(b.root / "f", randomBytes(1, 400));
    CHECK(b.dev->publish().ok());  // V1
    CHECK(a.sync().ok());
    writeFile(a.root / "g", randomBytes(2, 400));
    CHECK(a.dev->publish().ok());  // A's batch 1
    writeFile(a.root / "f", randomBytes(3, 400));
    CHECK(a.dev->publish().ok());  // A's batch 2: the edit of V1
    writeFile(b.root / "f", randomBytes(4, 400));  // B never read A's batches
    CHECK(b.dev->publish().ok());  // X2, based on V1
    const DeviceId oldId = a.dev->id();
    const Bytes whole = w.mem.objects[journalKey(oldId, 1)];
    w.mem.objects[journalKey(oldId, 1)] = Bytes{1, 2, 3, 4};
    a.restart();
    CHECK(a.dev->verify().ok());
    CHECK(a.sync().ok());
    CHECK(a.dev->id() != oldId);
    w.mem.objects[journalKey(oldId, 1)] = whole;
    for (int i = 0; i < 3; ++i) {
        CHECK(a.sync().ok());
        CHECK(b.sync().ok());
    }
    for (Node *n : {&a, &b}) {
        bool mine = false, theirs = false;
        for (const auto &kv : n->image().files) {
            mine = mine || kv.second.bytes == randomBytes(3, 400);
            theirs = theirs || kv.second.bytes == randomBytes(4, 400);
        }
        CHECK(mine);
        CHECK(theirs);
        CHECK(anyConflictCopy(n->root));
    }
    CHECK(same(a.image(), b.image(), false, "after the unseen edit"));
}

// A snapshot written before the base was recorded still loads; the entry of a lost put is not guessed at
// (no base is known, so the file is put as new), and an edit of B's that A never applied is still not replaced.
TEST(sync_an_old_snapshot_without_a_base_loads_and_the_entry_is_put_as_new) {
    World w("sync_own_damage_old_snapshot");
    Device::Options o;
    o.changesPerBatch = 1;
    Node a(w.base, "A", w.mem, o), b(w.base, "B", w.mem);
    a.dev->hooks.oldSnapshotFormat = true;
    writeFile(b.root / "f", randomBytes(1, 400));
    CHECK(b.dev->publish().ok());  // V1
    CHECK(a.sync().ok());
    writeFile(a.root / "g", randomBytes(2, 400));
    CHECK(a.dev->publish().ok());  // A's batch 1
    writeFile(a.root / "f", randomBytes(3, 400));
    CHECK(a.dev->publish().ok());  // A's batch 2: the edit of V1
    writeFile(b.root / "f", randomBytes(4, 400));  // B never read A's batches
    CHECK(b.dev->publish().ok());  // X2, based on V1
    const DeviceId oldId = a.dev->id();
    const Bytes whole = w.mem.objects[journalKey(oldId, 1)];
    w.mem.objects[journalKey(oldId, 1)] = Bytes{1, 2, 3, 4};
    a.restart();
    CHECK(a.dev->verify().ok());
    CHECK(a.sync().ok());
    CHECK(a.dev->id() != oldId);
    w.mem.objects[journalKey(oldId, 1)] = whole;
    for (int i = 0; i < 3; ++i) {
        CHECK(a.sync().ok());
        CHECK(b.sync().ok());
    }
    for (Node *n : {&a, &b}) {
        bool mine = false, theirs = false;
        for (const auto &kv : n->image().files) {
            mine = mine || kv.second.bytes == randomBytes(3, 400);
            theirs = theirs || kv.second.bytes == randomBytes(4, 400);
        }
        CHECK(mine);
        CHECK(theirs);
        CHECK(anyConflictCopy(n->root));
    }
    CHECK(same(a.image(), b.image(), false, "after the old snapshot"));
}

// A stop between writing the retired id and the new device file must not bring the old id back.
TEST(sync_a_retired_id_in_the_state_folder_is_never_used_again) {
    World w("sync_retired_id");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "f1", randomBytes(1, 400));
    CHECK(a.dev->publish().ok());
    const DeviceId oldId = a.dev->id();
    {
        std::ofstream r(a.state / "retired", std::ios::binary);
        r << toHex(oldId) << "\n";
    }
    a.restart();
    CHECK(a.dev->publish().ok());
    CHECK(a.dev->id() != oldId);
    CHECK(a.dev->name() == "A");
}

// ---- the gap between the last look and the rename

namespace {
bool someFileHolds(const fs::path &root, const Bytes &bytes) {
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file() && readFile(it->path()) == bytes) return true;
    return false;
}
size_t jdNames(const fs::path &root) {
    size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        n += it->path().filename().string().compare(0, 4, ".jd-") == 0;
    return n;
}
// B has "f" at the first version, A has made a second and published it.
struct GapWorld {
    World w;
    Node a, b;
    Bytes v1 = randomBytes(1, 2000), v2 = randomBytes(2, 3000);
    explicit GapWorld(const std::string &name, bool bHasIt = true) : w(name), a(w.base, "A", w.mem), b(w.base, "B", w.mem) {
        writeFile(a.root / "f", v1);
        writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
        a.sync();
        if (bHasIt) b.sync();
    }
};
}  // namespace

TEST(sync_an_edit_between_the_last_check_and_the_replace_is_not_lost) {
    GapWorld g("sync_gap_replace");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    int fired = 0;
    g.b.dev->hooks.afterLastCheck = [&](const std::string &p) {
        if (p == "f" && fired++ == 0) writeFile(g.b.root / "f", user);
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(fired, 1);
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    g.b.hooksOff();
    CHECK(g.b.sync().ok());  // the edit is published, the drive settles it, and nothing is lost
    CHECK(someFileHolds(g.b.root, user));
}

// ---- a file another program has open: the move waits a moment, and a longer hold is tried again later

namespace {
// What a removal says when another program holds the file or folder.
std::error_code busyErrorCode() {
#ifdef _WIN32
    return std::error_code(ERROR_SHARING_VIOLATION, std::system_category());
#else
    return std::make_error_code(std::errc::device_or_resource_busy);
#endif
}
// The pretend "another program has it open": the first `n` tries to move `path` find it busy.
struct BusyFor {
    std::string path;
    int n;
    int calls = 0;
    void on(Device &d) {
        d.hooks.moveAsideBusy = [this](const std::string &p) { return p == path && calls++ < n; };
        d.hooks.busyPause = [](int) {};  // (no real waiting)
    }
};
}  // namespace

TEST(sync_a_file_busy_for_a_moment_is_replaced_in_the_same_pull) {
    GapWorld g("sync_busy_short");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    BusyFor busy{"f", 10};
    busy.on(*g.b.dev);
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK(busy.calls > 10);
    CHECK(readFile(g.b.root / "f") == g.v2);
    CHECK_EQ(r.value.waiting, uint64_t(0));
    CHECK_EQ(r.value.busyTotal, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_new_file_busy_for_a_moment_is_placed_in_the_same_pull) {
    GapWorld g("sync_busy_new", false);  // B has no "f" yet
    BusyFor busy{"f", 10};
    busy.on(*g.b.dev);
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK(busy.calls > 10);
    CHECK(readFile(g.b.root / "f") == g.v1);
    CHECK_EQ(r.value.waiting, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_file_held_longer_is_untouched_listed_and_placed_by_a_later_pull) {
    GapWorld g("sync_busy_long");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const FileFacts before = fileFacts(g.b.root / "f");
    BusyFor busy{"f", 2 * kBusyTries + 20};  // held through two pulls' whole short waits, and 20 tries of the third
    busy.on(*g.b.dev);
    for (int round = 0; round < 2; ++round) {
        auto r = g.b.dev->pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.waiting, uint64_t(1));
        CHECK_EQ(r.value.busyTotal, uint64_t(1));
        CHECK_EQ(r.value.busy.size(), size_t(1));
        if (!r.value.busy.empty()) CHECK(r.value.busy[0] == "f");
        // Never deleted, truncated, or replaced; no temporary file stays.
        CHECK(readFile(g.b.root / "f") == g.v1);
        CHECK_EQ(fileFacts(g.b.root / "f").mtimeMs, before.mtimeMs);
        CHECK_EQ(jdNames(g.b.root), size_t(0));
    }
    auto r = g.b.dev->pull();  // the hold ends within this one
    CHECK(r.ok());
    CHECK(readFile(g.b.root / "f") == g.v2);
    CHECK_EQ(r.value.waiting, uint64_t(0));
    CHECK_EQ(r.value.busyTotal, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    // Nothing is left to do: the next pull has nothing to place.
    auto q = g.b.dev->pull();
    CHECK(q.ok());
    CHECK_EQ(q.value.fetched, uint64_t(0));
}

TEST(sync_while_one_file_waits_the_others_in_the_pull_are_placed) {
    World w("sync_busy_others");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "f", randomBytes(1, 2000));
    writeFile(a.root / "h", randomBytes(2, 2000));
    a.sync();
    b.sync();
    const Bytes f2 = randomBytes(3, 3000), h2 = randomBytes(4, 3000), gnew = randomBytes(5, 2500);
    writeFile(a.root / "f", f2);
    writeFile(a.root / "h", h2);
    writeFile(a.root / "g", gnew);
    CHECK(a.dev->publish().ok());
    BusyFor busy{"f", 1000000};
    busy.on(*b.dev);
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK(readFile(b.root / "h") == h2);
    CHECK(readFile(b.root / "g") == gnew);
    CHECK(readFile(b.root / "f") == randomBytes(1, 2000));
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK_EQ(jdNames(b.root), size_t(0));
}

TEST(sync_a_delete_of_a_file_held_open_is_tried_again) {
    GapWorld g("sync_busy_delete");
    fs::remove(g.a.root / "f");
    CHECK(g.a.dev->publish().ok());
    BusyFor busy{"f", 2 * kBusyTries + 20};  // as above
    busy.on(*g.b.dev);
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK(readFile(g.b.root / "f") == g.v1);
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(g.b.dev->pull().ok());
    auto last = g.b.dev->pull();
    CHECK(last.ok());
    CHECK(!fs::exists(g.b.root / "f"));
    CHECK_EQ(last.value.busyTotal, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_an_edit_made_while_a_file_waits_is_settled_by_the_edit_rule_and_nothing_is_lost) {
    GapWorld g("sync_busy_edit");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    BusyFor busy{"f", 1000000};
    busy.on(*g.b.dev);
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    // The user saves from the program that holds the file: an unpublished edit of the version this computer has.
    const Bytes user = randomBytes(9, 2500);
    writeFile(g.b.root / "f", user);
    auto again = g.b.dev->pull();
    CHECK(again.ok());
    CHECK_EQ(again.value.busyTotal, uint64_t(0));  // not busy now: a local edit, which the pull never overwrites
    CHECK_EQ(again.value.waiting, uint64_t(1));
    CHECK(readFile(g.b.root / "f") == user);
    g.b.hooksOff();
    CHECK(g.b.sync().ok());  // the edit is published, the drive's rules settle it
    CHECK(g.a.sync().ok());
    CHECK(someFileHolds(g.b.root, user));
    CHECK(someFileHolds(g.b.root, g.v2));
    CHECK(someFileHolds(g.a.root, user));
    CHECK(someFileHolds(g.a.root, g.v2));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

namespace {
// Every path in `paths` is held, always. Counts the waits the pull makes (none really sleeps); `onFirst` runs at the first.
struct HeldAlways {
    std::set<std::string> paths;
    std::atomic<int> sleeps{0};
    std::function<void()> onFirst;
    void on(Device &d) {
        d.hooks.moveAsideBusy = [this](const std::string &p) { return paths.count(p) != 0; };
        d.hooks.busyPause = [this](int) {
            if (sleeps++ == 0 && onFirst) onFirst();
        };
    }
};
// What the drive's pack objects were asked for (a piece of a file is read from one).
int packReads(const jdtest::CountingStore &c) {
    int n = 0;
    for (const auto &kv : c.asked)
        if (kv.first.compare(0, 6, "packs/") == 0) n += kv.second;
    return n;
}
// A held file's own name for the user's edit: the content of a file the pull moved aside is replaced before it is looked at again.
void editWhenLastChecked(Device &d, const fs::path &file, const Bytes &user) {
    int fired = 0;
    d.hooks.afterLastCheck = [file, user, fired](const std::string &) mutable {
        if (fired++ == 0) writeFile(file, user);
    };
}
}  // namespace

TEST(sync_a_file_held_open_is_not_fetched_by_any_pull) {
    World w("sync_busy_nofetch");
    jdtest::CountingStore counted(w.mem);
    Node a(w.base, "A", w.mem), b(w.base, "B", counted);
    const Bytes v1 = randomBytes(1, 200000), v2 = randomBytes(2, 300000);
    writeFile(a.root / "f", v1);
    a.sync();
    b.sync();
    writeFile(a.root / "f", v2);
    CHECK(a.dev->publish().ok());
    HeldAlways held;
    held.paths = {"f"};
    held.on(*b.dev);
    CHECK(b.dev->pull().ok());  // (this one reads the drive's journal)
    const int reads = packReads(counted);
    for (int round = 0; round < 4; ++round) {
        auto r = b.dev->pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.busyTotal, uint64_t(1));
        CHECK_EQ(r.value.fetched, uint64_t(0));
        CHECK(readFile(b.root / "f") == v1);
        CHECK_EQ(jdNames(b.root), size_t(0));
    }
    CHECK_EQ(packReads(counted), reads);  // not one piece of the held file was read in any of them
    held.paths.clear();
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK(packReads(counted) > reads);
    CHECK(readFile(b.root / "f") == v2);
    CHECK_EQ(r.value.busyTotal, uint64_t(0));
}

TEST(sync_many_held_files_cost_a_bounded_number_of_waits) {
    World w("sync_busy_budget");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const int n = 300;
    HeldAlways held;
    for (int i = 0; i < n; ++i) {
        writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i + 1), 100));
        held.paths.insert("f" + std::to_string(i));
    }
    a.sync();
    b.sync();
    for (int i = 0; i < n; ++i) writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i + 1000), 120));
    CHECK(a.dev->publish().ok());
    held.on(*b.dev);
    for (int round = 0; round < 2; ++round) {  // (the budget is each pull's own)
        held.sleeps = 0;
        auto r = b.dev->pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.busyTotal, uint64_t(n));
        CHECK_EQ(r.value.waiting, uint64_t(n));
        CHECK_EQ(held.sleeps.load(), kBusyBudgetMs / kBusyPauseMs);  // not 300 files times kBusyTries
        for (int i = 0; i < n; ++i) CHECK(readFile(b.root / ("f" + std::to_string(i))) == randomBytes(uint64_t(i + 1), 100));
    }
    held.paths.clear();
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(0));
    CHECK_EQ(r.value.fetched, uint64_t(n));
}

TEST(sync_a_pause_ends_the_waiting_for_held_files_at_once) {
    World w("sync_busy_pause");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const int n = 300;
    HeldAlways held;
    for (int i = 0; i < n; ++i) {
        writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i + 1), 100));
        held.paths.insert("f" + std::to_string(i));
    }
    a.sync();
    b.sync();
    // replaces
    for (int i = 0; i < n; ++i) writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i + 1000), 120));
    CHECK(a.dev->publish().ok());
    held.on(*b.dev);
    held.onFirst = [&] { b.dev->requestPause(); };
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK(r.value.paused);
    CHECK_EQ(held.sleeps.load(), 1);  // the pause was seen at the next look: no more waits, however many are held
    CHECK(r.value.busyTotal <= uint64_t(2));
    held.onFirst = nullptr;
    held.sleeps = 0;
    held.paths.clear();
    auto again = b.dev->pull();  // (a pause lasts one call)
    CHECK(again.ok());
    CHECK(!again.value.paused);
    CHECK_EQ(again.value.busyTotal, uint64_t(0));
    for (int i = 0; i < n; ++i) CHECK(readFile(b.root / ("f" + std::to_string(i))) == randomBytes(uint64_t(i + 1000), 120));
}

TEST(sync_a_pause_ends_the_waiting_for_held_deletes_at_once) {
    World w("sync_busy_pause_del");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    const int n = 300;
    HeldAlways held;
    for (int i = 0; i < n; ++i) {
        writeFile(a.root / ("f" + std::to_string(i)), randomBytes(uint64_t(i + 1), 100));
        held.paths.insert("f" + std::to_string(i));
    }
    a.sync();
    b.sync();
    for (int i = 0; i < n; ++i) fs::remove(a.root / ("f" + std::to_string(i)));
    CHECK(a.dev->publish().ok());
    held.on(*b.dev);
    held.onFirst = [&] { b.dev->requestPause(); };
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK(r.value.paused);
    CHECK_EQ(held.sleeps.load(), 1);
    CHECK(r.value.busyTotal <= uint64_t(2));
    held.onFirst = nullptr;
    held.paths.clear();
    CHECK(b.dev->pull().ok());
    for (int i = 0; i < n; ++i) CHECK(!fs::exists(b.root / ("f" + std::to_string(i))));
}

TEST(sync_a_delete_that_a_removal_refuses_as_held_puts_the_file_back_and_is_tried_again) {
    GapWorld g("sync_busy_remove");
    fs::remove(g.a.root / "f");
    CHECK(g.a.dev->publish().ok());
    int fails = 2;
    g.b.dev->hooks.removeFails = [&](const std::string &p) { return p == "f" && fails-- > 0 ? busyErrorCode() : std::error_code(); };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK(readFile(g.b.root / "f") == g.v1);  // put back whole, under its own name
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(g.b.dev->pull().ok());
    auto last = g.b.dev->pull();
    CHECK(last.ok());
    CHECK(!fs::exists(g.b.root / "f"));
    CHECK_EQ(last.value.busyTotal, uint64_t(0));
}

TEST(sync_a_folder_that_a_removal_refuses_as_held_stays_and_is_tried_again) {
    World w("sync_busy_folder");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    fs::create_directories(a.root / "d" / "e");
    a.sync();
    b.sync();
    CHECK(fs::exists(b.root / "d" / "e"));
    fs::remove_all(a.root / "d");
    CHECK(a.dev->publish().ok());
    bool held = true;
    b.dev->hooks.removeFails = [&](const std::string &p) { return held && p == "d/e" ? busyErrorCode() : std::error_code(); };
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK(fs::exists(b.root / "d" / "e"));
    held = false;
    auto later = b.dev->pull();
    CHECK(later.ok());
    CHECK_EQ(later.value.busyTotal, uint64_t(0));
    CHECK(!fs::exists(b.root / "d"));
}

TEST(sync_a_users_file_that_cannot_be_put_back_stays_unpublished_as_deleted_and_comes_back) {
    GapWorld g("sync_busy_park_replace");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    editWhenLastChecked(*g.b.dev, g.b.root / "f", user);
    bool armed = false, holding = true;  // held from the moment the file is moved aside
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { armed = true; return false; };
    g.b.dev->hooks.moveAsideBusy = [&](const std::string &) { return armed && holding; };
    g.b.dev->hooks.busyPause = [](int) {};
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK(!fs::exists(g.b.root / "f"));
    CHECK_EQ(jdNames(g.b.root), size_t(1));  // the user's file waits under its hidden name
    CHECK(someFileHolds(g.b.root, user));
    // Nothing is published for the missing name: the path is not deleted.
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK(g.a.dev->pull().ok());
    CHECK(readFile(g.a.root / "f") == g.v2);
    // Pulled again while still held: still parked, still counted.
    auto still = g.b.dev->pull();
    CHECK(still.ok());
    CHECK_EQ(still.value.busyTotal, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    holding = false;
    auto back = g.b.dev->pull();
    CHECK(back.ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK_EQ(back.value.busyTotal, uint64_t(0));
    g.b.hooksOff();
    CHECK(g.b.sync().ok());  // the edit is published, the drive's rules settle it
    CHECK(g.a.sync().ok());
    CHECK(someFileHolds(g.a.root, user));
    CHECK(someFileHolds(g.b.root, g.v2));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_users_file_of_a_deleted_name_that_cannot_be_put_back_does_not_come_back_as_new) {
    GapWorld g("sync_busy_park_delete");
    fs::remove(g.a.root / "f");
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    editWhenLastChecked(*g.b.dev, g.b.root / "f", user);
    bool armed = false, holding = true;
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { armed = true; return false; };
    g.b.dev->hooks.moveAsideBusy = [&](const std::string &) { return armed && holding; };
    g.b.dev->hooks.busyPause = [](int) {};
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    // The drive has no such file: a publish used to forget it, and the file then came back as a new one at the next start.
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    holding = false;
    auto back = g.b.dev->pull();
    CHECK(back.ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK_EQ(back.value.busyTotal, uint64_t(0));
    // The user's change is a change like any other now: the next publish takes it.
    g.b.hooksOff();
    CHECK(g.b.sync().ok());
    CHECK(g.a.sync().ok());
    CHECK(someFileHolds(g.a.root, user));
}

TEST(sync_a_deleted_file_that_cannot_be_removed_or_put_back_is_not_made_new_by_a_restart) {
    GapWorld g("sync_busy_park_pristine");
    fs::remove(g.a.root / "f");
    CHECK(g.a.dev->publish().ok());
    bool armed = false;
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { armed = true; return false; };
    g.b.dev->hooks.moveAsideBusy = [&](const std::string &) { return armed; };
    g.b.dev->hooks.removeFails = [&](const std::string &p) { return p == "f" ? busyErrorCode() : std::error_code(); };
    g.b.dev->hooks.busyPause = [](int) {};
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    CHECK(g.b.dev->publish().ok());  // the drive has no such file: this used to forget the record of it
    g.b.restart();  // the program is started again before the file is free
    CHECK(g.b.dev->open().ok());
    CHECK(readFile(g.b.root / "f") == g.v1);
    auto later = g.b.dev->pull();
    CHECK(later.ok());
    CHECK(!fs::exists(g.b.root / "f"));  // still the deleted file it was, not a new one
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(g.b.sync().ok());
    CHECK(g.a.sync().ok());
    CHECK(!fs::exists(g.a.root / "f"));
}

TEST(sync_a_users_file_that_cannot_be_put_back_before_a_restart_is_put_back_by_the_restart) {
    GapWorld g("sync_busy_park_restart");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    editWhenLastChecked(*g.b.dev, g.b.root / "f", user);
    bool armed = false;
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { armed = true; return false; };
    g.b.dev->hooks.moveAsideBusy = [&](const std::string &) { return armed; };
    g.b.dev->hooks.busyPause = [](int) {};
    CHECK(g.b.dev->pull().ok());
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    g.b.restart();
    CHECK(g.b.dev->open().ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_users_file_still_held_after_a_restart_is_not_published_as_deleted) {
    GapWorld g("sync_busy_park_restart_held");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    editWhenLastChecked(*g.b.dev, g.b.root / "f", user);
    bool armed = false;
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { armed = true; return false; };
    g.b.dev->hooks.moveAsideBusy = [&](const std::string &) { return armed; };
    g.b.dev->hooks.busyPause = [](int) {};
    CHECK(g.b.dev->pull().ok());
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    g.b.restart();  // started again while the other program still holds the file
    g.b.dev->hooks.probeHold = [](const std::string &) { return Hold::Open; };
    CHECK(g.b.dev->open().ok());
    CHECK(!fs::exists(g.b.root / "f"));
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    CHECK(someFileHolds(g.b.root, user));
    CHECK(g.a.dev->pull().ok());
    CHECK(readFile(g.a.root / "f") == g.v2);
    // Let go: the next pull puts it back, and it is the user's edit like any other.
    g.b.hooksOff();
    CHECK(g.b.dev->pull().ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(g.b.sync().ok());
    CHECK(g.a.sync().ok());
    CHECK(someFileHolds(g.a.root, user));
}

TEST(sync_a_file_moved_aside_by_a_pull_that_was_killed_comes_back_at_the_next_start) {
    GapWorld g("sync_busy_killed_aside");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    editWhenLastChecked(*g.b.dev, g.b.root / "f", user);
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { return true; };
    (void)g.b.dev->pull();
    CHECK(someFileHolds(g.b.root, user));
    CHECK(!fs::exists(g.b.root / "f"));
    g.b.restart();
    CHECK(g.b.dev->open().ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
}

TEST(sync_a_refused_look_at_a_file_is_not_waited_for) {
    GapWorld g("sync_busy_refused_probe");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    int looks = 0, pauses = 0;
    g.b.dev->hooks.probeHold = [&](const std::string &) { ++looks; return Hold::Refused; };
    g.b.dev->hooks.busyPause = [&](int) { ++pauses; };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(looks, 1);
    CHECK_EQ(pauses, 0);
    CHECK_EQ(r.value.busyTotal, uint64_t(0));
}

#ifndef _WIN32
TEST(sync_a_file_this_account_may_not_replace_is_never_called_held) {
    if (::geteuid() == 0) return jdtest::skip("sync_a_file_this_account_may_not_replace_is_never_called_held", "root may change anything");
    World w("sync_busy_noperm");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes v1 = randomBytes(1, 2000), v2 = randomBytes(2, 3000);
    writeFile(a.root / "d" / "f", v1);
    writeFile(a.root / "g", v1);
    a.sync();
    b.sync();
    writeFile(a.root / "d" / "f", v2);
    writeFile(a.root / "g", v2);
    CHECK(a.dev->publish().ok());
    // A read-only file is replaced like any other here (the folder decides, not the file); a read-only folder is not.
    fs::permissions(b.root / "g", fs::perms::owner_read);
    fs::permissions(b.root / "d", fs::perms::owner_read | fs::perms::owner_exec);
    auto r = b.dev->pull();
    fs::permissions(b.root / "d", fs::perms::owner_all);
    CHECK(r.ok());
    CHECK(readFile(b.root / "g") == v2);
    CHECK(readFile(b.root / "d" / "f") == v1);
    // (What the pull says of the read-only folder is its own business: a failed file, as for any file it could not build.)
    CHECK_EQ(r.value.busyTotal, uint64_t(0));  // nothing is "open in another program", and nothing is tried on a timer
    CHECK(r.value.busy.empty());
    CHECK_EQ(jdNames(b.root), size_t(0));
}
#endif

#ifndef _WIN32
TEST(sync_a_users_file_that_cannot_be_put_back_for_another_reason_is_kept_and_not_called_held) {
    if (::geteuid() == 0) return jdtest::skip("sync_a_users_file_that_cannot_be_put_back_for_another_reason_is_kept_and_not_called_held", "root may change anything");
    GapWorld g("sync_busy_park_denied");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    editWhenLastChecked(*g.b.dev, g.b.root / "f", user);
    bool armed = false;
    g.b.dev->hooks.afterQuarantine = [&](const std::string &) { armed = true; return false; };
    g.b.dev->hooks.moveAsideBusy = [&](const std::string &) { return armed; };
    g.b.dev->hooks.busyPause = [](int) {};
    CHECK(g.b.dev->pull().ok());
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    // Not held now, but the folder refuses the move.
    g.b.hooksOff();
    g.b.dev->hooks.busyPause = [](int) {};
    fs::permissions(g.b.root, fs::perms::owner_read | fs::perms::owner_exec);
    auto r = g.b.dev->pull();
    auto p = g.b.dev->publish();
    fs::permissions(g.b.root, fs::perms::owner_all);
    CHECK(r.ok());
    CHECK_EQ(r.value.busyTotal, uint64_t(0));  // nothing "open in another program" is raised
    CHECK(r.value.busy.empty());
    CHECK(p.ok());
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));  // and the file is still never taken for deleted
    CHECK_EQ(jdNames(g.b.root), size_t(1));
    CHECK(someFileHolds(g.b.root, user));
    auto back = g.b.dev->pull();
    CHECK(back.ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}
#endif

#ifdef _WIN32
// The real thing: a second handle in the test holds the file with no delete sharing, as an editor or a scanner does.
namespace {
HANDLE holdOpen(const fs::path &p) {
    return CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}
Bytes readThrough(HANDLE h) {
    Bytes out(1 << 20);
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    DWORD got = 0;
    if (!ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr)) got = 0;
    out.resize(got);
    return out;
}
}  // namespace

// A handle that is closed when the test ends, whatever failed in it.
struct HeldHandle {
    HANDLE h;
    explicit HeldHandle(const fs::path &p) : h(holdOpen(p)) {}
    ~HeldHandle() { release(); }
    HeldHandle(const HeldHandle &) = delete;
    HeldHandle &operator=(const HeldHandle &) = delete;
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
    void release() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
};

TEST(sync_windows_a_file_another_handle_has_open_for_a_moment_is_replaced_in_the_same_pull) {
    GapWorld g("sync_busy_win_short");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    HeldHandle held(g.b.root / "f");
    CHECK(held.ok());
    int waits = 0;
    g.b.dev->hooks.busyPause = [&](int) {  // the other program lets go at the third wait, and no sooner
        if (++waits == 3) held.release();
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(waits, 3);  // it did wait, and no more than that
    CHECK(readFile(g.b.root / "f") == g.v2);
    CHECK_EQ(r.value.waiting, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_windows_a_file_held_only_after_the_last_look_is_waited_for_at_the_move) {
    GapWorld g("sync_busy_win_race");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    HeldHandle held(fs::path{});
    g.b.dev->hooks.afterLastCheck = [&](const std::string &) {  // the look at whether it can be replaced is past
        held.h = holdOpen(g.b.root / "f");
    };
    int waits = 0;
    g.b.dev->hooks.busyPause = [&](int) {
        if (++waits == 3) held.release();
    };
    auto r = g.b.dev->pull();
    CHECK(held.h == INVALID_HANDLE_VALUE);  // (it was held, and let go at the third wait)
    CHECK(r.ok());
    CHECK_EQ(waits, 3);
    CHECK(readFile(g.b.root / "f") == g.v2);
    CHECK_EQ(r.value.waiting, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_windows_the_probe_calls_a_file_held_only_when_another_handle_has_no_delete_sharing) {
    World w("sync_busy_win_probe");
    fs::create_directories(w.base);
    const fs::path f = w.base / "f";
    writeFile(f, randomBytes(1, 100));
    CHECK(holdOnFile(f) == Hold::None);
    {
        HeldHandle held(f);
        CHECK(held.ok());
        CHECK(holdOnFile(f) == Hold::Open);
        CHECK_EQ(fileFacts(f).size, uint64_t(100));  // (looking at it did not change it)
    }
    CHECK(holdOnFile(f) == Hold::None);
    CHECK(holdOnFile(w.base / "missing") == Hold::None);
    // The read-only mark is not another program: the file can be moved aside, and the probe says so.
    SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_READONLY);
    const Hold ro = holdOnFile(f);
    SetFileAttributesW(f.c_str(), FILE_ATTRIBUTE_NORMAL);
    CHECK(ro == Hold::None);
}

TEST(sync_windows_a_read_only_file_is_never_called_held) {
    for (int del = 0; del < 2; ++del) {
        GapWorld g(del ? "sync_busy_win_ro_del" : "sync_busy_win_ro_rep");
        if (del) fs::remove(g.a.root / "f");
        else writeFile(g.a.root / "f", g.v2);
        CHECK(g.a.dev->publish().ok());
        SetFileAttributesW((g.b.root / "f").c_str(), FILE_ATTRIBUTE_READONLY);
        auto r = g.b.dev->pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.busyTotal, uint64_t(0));  // nothing is "open in another program", and no timer is started
        CHECK(r.value.busy.empty());
        if (!del) CHECK(readFile(g.b.root / "f") == g.v2);
        else CHECK(readFile(g.b.root / "f") == g.v1);  // (today a delete of a read-only file waits, whole)
        for (auto it = fs::recursive_directory_iterator(g.b.root); it != fs::recursive_directory_iterator(); ++it)
            SetFileAttributesW(it->path().c_str(), FILE_ATTRIBUTE_NORMAL);
    }
}

TEST(sync_windows_a_file_another_handle_keeps_open_is_untouched_then_replaced_when_let_go) {
    World w("sync_busy_win_long");
    jdtest::CountingStore counted(w.mem);
    Node a(w.base, "A", w.mem), b(w.base, "B", counted);
    const Bytes v1 = randomBytes(1, 200000), v2 = randomBytes(2, 300000);
    writeFile(a.root / "f", v1);
    a.sync();
    b.sync();
    writeFile(a.root / "f", v2);
    CHECK(a.dev->publish().ok());
    b.dev->hooks.busyPause = [](int) {};  // (no real waiting)
    HeldHandle held(b.root / "f");
    CHECK(held.ok());
    CHECK(b.dev->pull().ok());
    const int reads = packReads(counted);
    for (int round = 0; round < 2; ++round) {
        auto r = b.dev->pull();
        CHECK(r.ok());
        CHECK_EQ(r.value.busyTotal, uint64_t(1));
        CHECK_EQ(r.value.waiting, uint64_t(1));
        CHECK(readThrough(held.h) == v1);  // the held file is whole
        CHECK(readFile(b.root / "f") == v1);
        CHECK_EQ(jdNames(b.root), size_t(0));
    }
    CHECK_EQ(packReads(counted), reads);  // and none of the new version was fetched for a file that could not take it
    held.release();
    auto later = b.dev->pull();
    CHECK(later.ok());
    CHECK(readFile(b.root / "f") == v2);
    CHECK_EQ(later.value.busyTotal, uint64_t(0));
    CHECK_EQ(jdNames(b.root), size_t(0));
}
#endif

TEST(sync_a_file_made_between_the_last_check_and_the_swap_keeps_its_name) {
    GapWorld g("sync_gap_new", false);  // B has no "f" yet
    const Bytes user = randomBytes(9, 2500);
    g.b.dev->hooks.afterLastCheck = [&](const std::string &p) {
        if (p == "f") writeFile(g.b.root / "f", user);
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK(readFile(g.b.root / "f") == user);
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_an_edit_between_the_last_check_and_the_delete_is_not_lost) {
    GapWorld g("sync_gap_delete");
    fs::remove(g.a.root / "f");
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    g.b.dev->hooks.afterLastCheck = [&](const std::string &p) {
        if (p == "f") writeFile(g.b.root / "f", user);
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK(fs::exists(g.b.root / "f") && readFile(g.b.root / "f") == user);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_stop_after_moving_a_file_aside_puts_it_back_at_open) {
    GapWorld g("sync_gap_stop_replace");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    g.b.dev->hooks.afterQuarantine = [](const std::string &) { return true; };
    CHECK(!g.b.dev->pull().ok());
    CHECK(!fs::exists(g.b.root / "f"));  // moved aside, as if killed right there
    CHECK_EQ(jdNames(g.b.root) >= 1, true);
    g.b.restart();
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(g.b.dev->openReport().quarantineMovedBack, uint64_t(1));
    CHECK(readFile(g.b.root / "f") == g.v1);
    CHECK_EQ(p.value.putsJournaled + p.value.deletesJournaled, uint64_t(0));  // not a user change
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(g.b.sync().ok());
    CHECK(readFile(g.b.root / "f") == g.v2);
}

TEST(sync_a_stop_after_the_swap_removes_the_old_file_at_open) {
    GapWorld g("sync_gap_stop_swap");
    writeFile(g.a.root / "f", g.v2);
    CHECK(g.a.dev->publish().ok());
    g.b.dev->hooks.afterDiskChange = [](const std::string &p) { return p == "f"; };
    CHECK(!g.b.dev->pull().ok());
    CHECK(readFile(g.b.root / "f") == g.v2);
    g.b.restart();
    CHECK(g.b.sync().ok());
    CHECK_EQ(g.b.dev->openReport().quarantineRemoved, uint64_t(1));
    CHECK_EQ(g.b.dev->openReport().quarantineKeptAside, uint64_t(0));
    CHECK(readFile(g.b.root / "f") == g.v2);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(same(g.a.image(), g.b.image(), false, "after the stop"));
}

TEST(sync_a_stop_after_moving_a_file_aside_for_a_delete_puts_it_back) {
    GapWorld g("sync_gap_stop_delete");
    fs::remove(g.a.root / "f");
    CHECK(g.a.dev->publish().ok());
    g.b.dev->hooks.afterQuarantine = [](const std::string &) { return true; };
    CHECK(!g.b.dev->pull().ok());
    g.b.restart();
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(g.b.dev->openReport().quarantineMovedBack, uint64_t(1));
    CHECK(readFile(g.b.root / "f") == g.v1);
    CHECK_EQ(p.value.deletesJournaled, uint64_t(0));
    CHECK(g.b.sync().ok());
    CHECK(!fs::exists(g.b.root / "f"));
}

TEST(sync_a_moved_aside_file_that_is_not_what_was_synced_is_kept_beside_the_new_one) {
    World w("sync_gap_keep_aside");
    Node a(w.base, "A", w.mem);
    writeFile(a.root / "f", randomBytes(1, 800));
    CHECK(a.dev->publish().ok());
    const std::string prefix = toHex(a.dev->id()).substr(0, 8);
    const Bytes other = randomBytes(5, 900), lonely = randomBytes(6, 700);
    writeFile(a.root / (".jd-" + prefix + "-7.jdq.f"), other);       // the name f is taken, by something else
    writeFile(a.root / (".jd-" + prefix + "-9.jdq.g"), lonely);      // g is not there at all
    a.restart();
    auto p = a.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(a.dev->openReport().quarantineKeptAside, uint64_t(1));
    CHECK_EQ(a.dev->openReport().quarantineMovedBack, uint64_t(1));
    CHECK(readFile(a.root / "f") == randomBytes(1, 800));
    CHECK(readFile(a.root / "g") == lonely);
    CHECK(someFileHolds(a.root, other));
    CHECK_EQ(jdNames(a.root), size_t(0));
    CHECK_EQ(p.value.putsJournaled, uint64_t(2));  // g and the kept copy are the user's files now
}

TEST(platform_a_move_that_refuses_to_replace_does_not_replace) {
    fs::path d = freshDir("platform_noreplace");
    writeFile(d / "a", Bytes{1});
    writeFile(d / "b", Bytes{2});
    MoveResult r = renameNoReplace(d / "a", d / "b");
    if (r == MoveResult::NotSupported) return;
    CHECK(r == MoveResult::Exists);
    CHECK(readFile(d / "b") == Bytes{2} && readFile(d / "a") == Bytes{1});
    CHECK(renameNoReplace(d / "a", d / "c") == MoveResult::Moved);
    CHECK(!fs::exists(d / "a") && readFile(d / "c") == Bytes{1});
    CHECK(renameNoReplace(d / "missing", d / "e") == MoveResult::Failed);
}

// A keep is a put whose base is a version at another path. A user's file whose NAME looks like a copy is not one.
TEST(sync_a_file_named_like_a_conflict_copy_is_not_taken_for_a_kept_one) {
    World w("sync_copy_looking_name");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const std::string name = "report (changed on Monday).txt";
    writeFile(a.root / name, randomBytes(1, 600));
    writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));  // (a folder that loses its last file is asked about)
    CHECK(a.sync().ok());
    CHECK(b.sync().ok());
    writeFile(b.root / name, randomBytes(2, 650));
    b.dev->hooks.stopBeforeSnapshot = []() { return true; };
    CHECK(!b.dev->publish().ok());  // the edit is journaled, the snapshot not saved
    fs::remove(b.root / name);
    b.restart();
    CHECK(b.sync().ok());
    CHECK(a.sync().ok());
    // The put was replayed from the journal (the snapshot lacked it), so no scan had seen the file: the delete made before
    // the restart is not journaled, and the file comes back once (stale-delete rule 2). Deleting it again sticks.
    CHECK(fs::exists(b.root / name) && fs::exists(a.root / name));
    CHECK(readFile(b.root / name) == randomBytes(2, 650) && readFile(a.root / name) == randomBytes(2, 650));
    fs::remove(b.root / name);
    CHECK(b.sync().ok());
    CHECK(a.sync().ok());
    CHECK(!fs::exists(b.root / name));
    CHECK(!fs::exists(a.root / name));
}

// A pack another computer wrote after this one listed the bucket: a failed piece is looked for again in the pull itself.
TEST(sync_a_pull_looks_again_at_the_packs_when_a_piece_fails_its_check) {
    World w("sync_pull_relist");
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes data = randomBytes(31, 2500);
    writeFile(a.root / "f", data);
    CHECK(a.dev->publish().ok());
    CHECK(b.sync().ok());  // B's list of packs now has the first one only
    for (auto &kv : w.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) kv.second[20] ^= 0x21;
    CHECK(a.dev->verify().ok());  // A has the file: the piece goes up again, in a second pack
    writeFile(a.root / "g", data);  // a second file with the same piece
    CHECK(a.dev->publish().ok());
    auto r = b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.failed, uint64_t(0));
    CHECK(readFile(b.root / "g") == data);
}

// ---- names over 200 bytes (seed 30547): a long name is moved aside in a folder of its own

namespace {
// B has the file at the first version, A has made a second and published it.
struct LongWorld {
    World w;
    Node a, b;
    std::string leaf;
    Bytes v1 = randomBytes(1, 2000), v2 = randomBytes(2, 3000);
    explicit LongWorld(const std::string &name, size_t leafBytes) : LongWorld(name, std::string(leafBytes - 4, 'q') + ".dat", 0) {}
    LongWorld(const std::string &name, const std::string &leafName, int) : w(name), a(w.base, "A", w.mem), b(w.base, "B", w.mem) {
        leaf = leafName;
        writeFile(a.root / leaf, v1);
        writeFile(a.root / "zz-keep.txt", randomBytes(99, 100));
        a.sync();
        b.sync();
        writeFile(a.root / leaf, v2);
        CHECK(a.dev->publish().ok());
    }
};
}  // namespace

TEST(sync_a_pull_replaces_a_file_whose_name_is_255_bytes) {
    LongWorld g("sync_long255_pull", 255);
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.waiting, uint64_t(0));
    CHECK_EQ(r.value.fetched, uint64_t(1));
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_an_edit_between_the_last_check_and_the_replace_of_a_255_byte_name_is_not_lost) {
    LongWorld g("sync_long255_edit", 255);
    const Bytes user = randomBytes(9, 2500);
    int fired = 0;
    g.b.dev->hooks.afterLastCheck = [&](const std::string &p) {
        if (p == g.leaf && fired++ == 0) writeFile(g.b.root / g.leaf, user);
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(fired, 1);
    CHECK(readFile(g.b.root / g.leaf) == user);
    CHECK_EQ(r.value.waiting, uint64_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_stop_after_moving_a_255_byte_file_aside_puts_it_back_at_open) {
    LongWorld g("sync_long255_stop", 255);
    g.b.dev->hooks.afterQuarantine = [](const std::string &) { return true; };
    CHECK(!g.b.dev->pull().ok());
    CHECK(!fs::exists(g.b.root / g.leaf));
    size_t folders = 0;
    for (const auto &e : fs::directory_iterator(g.b.root))
        folders += asideFolder(e.path().filename().string(), toHex(g.b.dev->id()).substr(0, 8)) && fs::is_directory(e.path());
    CHECK_EQ(folders, size_t(1));
    g.b.restart();
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(g.b.dev->openReport().quarantineMovedBack, uint64_t(1));
    CHECK(readFile(g.b.root / g.leaf) == g.v1);
    CHECK_EQ(p.value.putsJournaled + p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    CHECK(g.b.sync().ok());
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_stop_before_the_file_enters_its_aside_folder_leaves_nothing_behind) {
    LongWorld g("sync_long255_emptyfolder", 255);
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    fs::create_directory(g.b.root / asideFolderName(id8, 7));
    g.b.restart();
    CHECK(g.b.sync().ok());
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_long_aside_file_whose_name_was_taken_is_kept_under_a_name_that_fits) {
    LongWorld g("sync_long250_keep", 250);
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    const Bytes other = randomBytes(5, 900), mine = randomBytes(6, 700);
    // the pull stopped after the aside; then another program put a file at the name
    fs::remove(g.b.root / g.leaf);
    fs::create_directory(g.b.root / asideFolderName(id8, 7));
    writeFile(g.b.root / asideFolderName(id8, 7) / g.leaf, mine);
    writeFile(g.b.root / g.leaf, other);
    g.b.restart();
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(g.b.dev->openReport().quarantineKeptAside, uint64_t(1));
    CHECK(readFile(g.b.root / g.leaf) == other);
    CHECK(someFileHolds(g.b.root, mine));
    size_t kept = 0;
    for (const auto &e : fs::directory_iterator(g.b.root)) {
        const std::string n = e.path().filename().string();
        if (n.find(" (kept copy ") != std::string::npos) {
            ++kept;
            CHECK(n.size() <= 255);
            CHECK(n.size() > 200);
            CHECK(n.substr(n.size() - 4) == ".dat");
        }
    }
    CHECK_EQ(kept, size_t(1));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_kept_copy_name_is_cut_in_the_stem_and_never_inside_a_character) {
    const std::string ext = ".dat";
    const std::string stem(250, 'z');
    for (const int n : {1, 9, 10, 999}) {
        const std::string leaf = keptCopyLeaf(stem, ext, n);
        CHECK(!leaf.empty());
        CHECK(leaf.size() <= 255);
        CHECK(leaf.substr(leaf.size() - 4) == ext);
        CHECK(leaf.find(" (kept copy " + std::to_string(n) + ")") != std::string::npos);
    }
    CHECK_EQ(keptCopyLeaf("short", ".txt", 2), std::string("short (kept copy 2).txt"));
    // a stem of two-byte characters is cut between them
    std::string two;
    for (int i = 0; i < 150; ++i) two += "\xC3\xA9";
    const std::string cut = keptCopyStem(two, ext);
    CHECK(cut.size() % 2 == 0 && cut.size() <= 255 - 16 - 4);
    CHECK(two.compare(0, cut.size(), cut) == 0);
    CHECK(keptCopyLeaf(two, ext, 999).size() <= 255);
    // an extension that leaves no room for a stem is cut too, the same way each time
    const std::string longExt = "." + std::string(250, 'x');
    for (const int n : {1, 999}) {
        const std::string leaf = keptCopyLeaf("a", longExt, n);
        CHECK(!leaf.empty());
        CHECK(leaf.size() <= 255);
        CHECK(leaf.compare(0, 2, "a ") == 0);
        CHECK(leaf.find(" (kept copy " + std::to_string(n) + ")." + std::string(10, 'x')) != std::string::npos);
        CHECK_EQ(leaf, keptCopyLeaf("a", longExt, n));
    }
    std::string wide = ".";
    for (int i = 0; i < 125; ++i) wide += "\xC3\xA9";  // an extension of two-byte characters, 251 bytes
    const std::string cutExt = keptCopyExt("a", wide);
    CHECK(cutExt.size() % 2 == 1 && cutExt.size() < wide.size());
    CHECK(keptCopyLeaf("a", wide, 5).size() <= 255);
}

TEST(sync_a_pull_deletes_a_file_whose_name_is_255_bytes_through_an_aside_name) {
    LongWorld g("sync_long255_delete", 255);
    CHECK(g.b.dev->pull().ok());  // (B has the second version now)
    fs::remove(g.a.root / g.leaf);
    CHECK(g.a.dev->publish().ok());
    int asides = 0;
    g.b.dev->hooks.afterQuarantine = [&](const std::string &p) {
        asides += p == g.leaf;
        return false;
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(asides, 1);  // the file was moved aside and looked at again before it was removed
    CHECK_EQ(r.value.deleted, uint64_t(1));
    CHECK(!fs::exists(g.b.root / g.leaf));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_an_edit_in_the_instant_before_a_255_byte_file_is_deleted_by_a_pull_is_not_lost) {
    LongWorld g("sync_long255_deleteedit", 255);
    CHECK(g.b.dev->pull().ok());
    fs::remove(g.a.root / g.leaf);
    CHECK(g.a.dev->publish().ok());
    const Bytes user = randomBytes(9, 2500);
    int fired = 0;
    g.b.dev->hooks.afterLastCheck = [&](const std::string &p) {
        if (p == g.leaf && fired++ == 0) writeFile(g.b.root / g.leaf, user);
    };
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(fired, 1);
    CHECK(readFile(g.b.root / g.leaf) == user);
    CHECK_EQ(r.value.deleted, uint64_t(0));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_kept_copy_of_a_name_with_a_250_byte_extension_is_made_and_open_does_not_leave_it_hidden) {
    const std::string leaf = "s." + std::string(249, 'e');  // 251 bytes: a stem of one byte, an extension of 250
    LongWorld g("sync_longext_keep", leaf, 0);
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    const Bytes other = randomBytes(5, 900), mine = randomBytes(6, 700);
    fs::remove(g.b.root / g.leaf);
    fs::create_directory(g.b.root / asideFolderName(id8, 7));
    writeFile(g.b.root / asideFolderName(id8, 7) / g.leaf, mine);
    writeFile(g.b.root / g.leaf, other);
    g.b.restart();
    CHECK(g.b.dev->publish().ok());
    CHECK_EQ(g.b.dev->openReport().quarantineKeptAside, uint64_t(1));
    CHECK_EQ(g.b.dev->openReport().quarantineStuck, uint64_t(0));
    CHECK(readFile(g.b.root / g.leaf) == other);
    CHECK(someFileHolds(g.b.root, mine));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
    for (const auto &e : fs::directory_iterator(g.b.root)) CHECK(e.path().filename().string().size() <= 255);
}

TEST(sync_a_file_that_no_kept_name_can_be_made_for_stays_hidden_and_the_next_pull_says_so) {
    LongWorld g("sync_long250_stuck", 250);
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    const Bytes other = randomBytes(5, 900), mine = randomBytes(6, 700);
    fs::remove(g.b.root / g.leaf);
    fs::create_directory(g.b.root / asideFolderName(id8, 7));
    writeFile(g.b.root / asideFolderName(id8, 7) / g.leaf, mine);
    writeFile(g.b.root / g.leaf, other);
    const std::string stem = g.leaf.substr(0, g.leaf.size() - 4);
    for (int n = 1; n < 1000; ++n) writeFile(g.b.root / keptCopyLeaf(stem, ".dat", n), randomBytes(1000 + uint64_t(n), 10));
    g.b.restart();
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(g.b.dev->openReport().quarantineKeptAside, uint64_t(0));
    CHECK_EQ(g.b.dev->openReport().quarantineStuck, uint64_t(1));
    CHECK(readFile(g.b.root / asideFolderName(id8, 7) / g.leaf) == mine);  // still saved
    CHECK_EQ(r.value.failed, uint64_t(1));
    CHECK_EQ(r.value.failures.size(), size_t(1));
    if (!r.value.failures.empty()) {
        CHECK_EQ(r.value.failures[0].path, g.leaf);
        CHECK(r.value.failures[0].reason.find("still saved") != std::string::npos);
    }
    CHECK(readFile(g.b.root / g.leaf) == other);
}

TEST(sync_open_puts_back_a_file_in_an_aside_folder_that_also_holds_a_stray_file) {
    LongWorld g("sync_long255_stray", 255);
    g.b.dev->hooks.afterQuarantine = [](const std::string &) { return true; };
    CHECK(!g.b.dev->pull().ok());
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    fs::path folder;
    for (const auto &e : fs::directory_iterator(g.b.root))
        if (asideFolder(e.path().filename().string(), id8)) folder = e.path();
    CHECK(!folder.empty());
    const Bytes stray = randomBytes(8, 333);
    writeFile(folder / "stray.bin", stray);
    g.b.restart();
    CHECK(g.b.dev->publish().ok());
    CHECK(readFile(g.b.root / g.leaf) == g.v1);        // the file the pull set aside is back
    CHECK(someFileHolds(g.b.root, stray));              // and nothing a person may have put there is lost
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_open_puts_back_a_file_in_an_aside_folder_that_also_holds_a_folder) {
    LongWorld g("sync_long255_nonfile", 255);
    g.b.dev->hooks.afterQuarantine = [](const std::string &) { return true; };
    CHECK(!g.b.dev->pull().ok());
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    fs::path folder;
    for (const auto &e : fs::directory_iterator(g.b.root))
        if (asideFolder(e.path().filename().string(), id8)) folder = e.path();
    CHECK(!folder.empty());
    const Bytes inner = randomBytes(8, 333);
    writeFile(folder / "sub" / "inner.bin", inner);
    g.b.restart();
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK(readFile(g.b.root / g.leaf) == g.v1);
    CHECK(readFile(folder / "sub" / "inner.bin") == inner);  // not touched, and not taken for a user file
    CHECK_EQ(p.value.putsJournaled + p.value.deletesJournaled, uint64_t(0));
    CHECK(g.b.sync().ok());
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
    CHECK(readFile(folder / "sub" / "inner.bin") == inner);
}

TEST(sync_a_pull_that_meets_an_aside_folder_of_an_earlier_process_with_another_leaf_loses_nothing) {
    LongWorld g("sync_long255_earlier", 255);
    CHECK(g.b.dev->publish().ok());  // (opened: the counter of the aside names starts at 0 and the first one is 1)
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    const Bytes older = randomBytes(8, 444);
    fs::create_directory(g.b.root / asideFolderName(id8, 1));
    writeFile(g.b.root / asideFolderName(id8, 1) / "older.bin", older);
    auto r = g.b.dev->pull();
    CHECK(r.ok());
    CHECK_EQ(r.value.fetched, uint64_t(1));
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
    CHECK(readFile(g.b.root / asideFolderName(id8, 1) / "older.bin") == older);  // the folder was not emptied or taken for its own
    g.b.restart();
    CHECK(g.b.sync().ok());
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
    CHECK(someFileHolds(g.b.root, older));
    CHECK_EQ(jdNames(g.b.root), size_t(0));
}

TEST(sync_a_publish_ignores_a_populated_aside_folder) {
    LongWorld g("sync_asidefolder_ignored", 255);
    CHECK(g.b.sync().ok());
    const std::string id8 = toHex(g.b.dev->id()).substr(0, 8);
    const Bytes inside = randomBytes(8, 444);
    for (const std::string &folder : {asideFolderName(id8, 5), asideFolderName("ffffffff", 3)}) {
        writeFile(g.b.root / folder / "inside.bin", inside);
        writeFile(g.b.root / folder / g.leaf, inside);
    }
    const size_t before = changesOf(g.w.mem, g.b.dev->id());
    auto p = g.b.dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.putsJournaled + p.value.deletesJournaled, uint64_t(0));
    CHECK_EQ(changesOf(g.w.mem, g.b.dev->id()), before);
    CHECK(g.b.sync().ok());
    CHECK(readFile(g.b.root / asideFolderName(id8, 5) / "inside.bin") == inside);
    CHECK(readFile(g.b.root / asideFolderName("ffffffff", 3) / g.leaf) == inside);
    CHECK(readFile(g.b.root / g.leaf) == g.v2);
}

// A drive with a retention policy: a second computer's put reuses the pieces of a pack a cleaner has named. Nothing names that pack, and
// both computers end with the same files.
TEST(sync_a_put_that_reuses_a_pack_a_cleaner_named_stores_the_pieces_again_and_both_computers_agree) {
    World w("sync_gc_guard");
    DeviceId cleaner{};
    cleaner[0] = 9;
    CHECK(writePolicy(w.mem, nullptr, cleaner, 30).ok());   // (written before either computer opens: both read it at open)
    Node a(w.base, "A", w.mem), b(w.base, "B", w.mem);
    const Bytes x = randomBytes(31, 2500000);
    writeFile(a.root / "x.bin", x);
    a.sync();
    b.sync();
    std::set<std::string> named;
    IntentBody body;
    for (const auto &kv : w.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) {
            named.insert(kv.first);
            Fingerprint n;
            CHECK(packNameOfKey(kv.first, n));
            body.packs.push_back(n);
        }
    CHECK(!named.empty());
    std::map<std::string, Bytes> before;
    for (const std::string &k : named) before[k] = w.mem.objects[k];
    CHECK(w.mem.put(intentKey(cleaner, 1), encodeIntent(body, cleaner, 1, nullptr)).ok());
    writeFile(b.root / "y.bin", x);   // the same bytes under another name: every piece is reused
    for (int i = 0; i < 3; ++i) {
        b.sync();
        a.sync();
    }
    CHECK(readFile(a.root / "y.bin") == x);
    CHECK(readFile(b.root / "y.bin") == x);
    CHECK(same(a.image(), b.image(), true, "gc guard"));
    for (const std::string &k : named) CHECK(w.mem.objects[k] == before[k]);   // untouched
    // Every pack a batch of B names after the intent is a new one.
    JournalReader reader(w.mem);
    size_t fresh = 0;
    for (const DeviceId &id : reader.devices().value)
        for (const Batch &bt : reader.readAfter(id, 0).value)
            for (const Fingerprint &n : bt.packs) {
                if (named.count(packKeyOfName(n)) == 0) ++fresh;
                CHECK(w.mem.objects.count(packKeyOfName(n)) == 1);
            }
    CHECK(fresh >= 1);
}
