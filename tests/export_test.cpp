// Export: engine/export.h. The drive's files written to an ordinary folder, from a running computer and from the bucket alone.
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivekey.h"
#include "export.h"
#include "gcguard.h"
#include "history.h"
#include "memstore.h"
#include "pack.h"
#include "portable.h"
#include "platform.h"
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

constexpr int64_t kDay = 24ll * 3600 * 1000;
constexpr int64_t kStart = 1900000000000ll;
const PassphraseParams kFastKey{1, 8192};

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

void put(const fs::path &p, const Bytes &b, int64_t mtimeMs = 0) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    if (mtimeMs) setModifiedTime(p, mtimeMs);
    else fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(24) + std::chrono::seconds(++counter));
}

// What a folder holds: each file's bytes, its executable flag and modification time, and each folder. The engine's own
// names (a pull's temporary files, the export's marker and temporary folder) are not counted.
struct Tree {
    std::map<std::string, Bytes> files;
    std::map<std::string, std::pair<bool, int64_t>> facts;
    std::set<std::string> folders;
    bool operator==(const Tree &o) const { return files == o.files && folders == o.folders; }
};

bool engineName(const std::string &rel) {
    return rel.compare(0, 4, ".jd-") == 0 || rel.find("/.jd-") != std::string::npos || rel == kExportMarker ||
           rel.compare(0, std::string(kExportTempFolder).size(), kExportTempFolder) == 0;
}

Tree treeOf(const fs::path &root, const std::string &under = "") {
    Tree t;
    const fs::path top = under.empty() ? root : root / under;
    if (!fs::is_directory(top)) return t;
    for (auto it = fs::recursive_directory_iterator(top); it != fs::recursive_directory_iterator(); ++it) {
        std::string rel = fs::relative(it->path(), top).generic_string();
        if (engineName(rel)) continue;
        if (it->is_directory()) t.folders.insert(rel);
        else if (it->is_regular_file()) {
            t.files[rel] = slurp(it->path());
            const FileFacts f = fileFacts(it->path());
            t.facts[rel] = {f.executable, f.mtimeMs};
        }
    }
    return t;
}

std::string leftovers(const fs::path &root) {
    std::string out;
    if (!fs::is_directory(root)) return out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        const std::string rel = fs::relative(it->path(), root).generic_string();
        if (rel == kExportMarker) continue;
        if (rel.compare(0, std::string(kExportTempFolder).size(), kExportTempFolder) == 0) out += rel + " ";
        else if (rel.find(".jd-") != std::string::npos) out += rel + " ";
    }
    return out;
}

// One drive with two computers A and B on a store that counts, and a clock the test moves. `secret` empty: no encryption.
struct Rig {
    fs::path base;
    MemStore mem;
    CountingStore store{mem};
    int64_t now = kStart;
    std::string driveId;
    std::shared_ptr<const OwnedCrypto> crypto;
    struct Comp {
        fs::path root, state;
        std::unique_ptr<Device> dev;
    } c[2];
    explicit Rig(const std::string &name, const std::string &secret = "", std::string *recovery = nullptr) {
        base = fs::path(JD_TEST_TMP) / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base);
        if (!secret.empty()) {
            KeyResult k = createEncryptedDrive(mem, secret, kFastKey);
            CHECK(k.ok());
            crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
            if (recovery) *recovery = k.recoveryText;
        }
        for (int i = 0; i < 2; ++i) {
            c[i].root = base / (i ? "b-folder" : "a-folder");
            c[i].state = base / (i ? "b-state" : "a-state");
            fs::create_directories(c[i].root);
            Device::Options o;
            o.reserveBytes = 1 << 20;
            o.displayName = i ? "Desktop" : "Laptop";
            o.packTarget = 64 * 1024;
            o.crypto = crypto;
            c[i].dev.reset(new Device(store, c[i].root, c[i].state, o));
            c[i].dev->hooks.clock = [this]() { return now; };
        }
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    Device &dev(int i) { return *c[i].dev; }
    const fs::path &root(int i) const { return c[i].root; }
    void tick(int64_t ms = 1000) { now += ms; }
    void sync(int i) { CHECK(dev(i).sync().ok()); }
    void both() { sync(0); sync(1); sync(0); sync(1); }
    fs::path dest(const std::string &n = "out") const { return base / n; }
    const std::string &secret() const { return secretText; }
    std::string secretText;
};

// The drive used by most tests: some files, an empty folder, an executable, and a conflict copy; the moment `then` is
// taken after the first state, and the drive then changes (a file replaced, one deleted, one added).
struct Story {
    Rig r;
    int64_t then = 0;
    Tree atThen;
    explicit Story(const std::string &name, const std::string &secret = "", std::string *recovery = nullptr) : r(name, secret, recovery) {
        r.secretText = secret;
        put(r.root(0) / "a.txt", bytesOf(1, 5000), kStart - 5 * kDay);
        put(r.root(0) / "big.bin", bytesOf(2, 300000), kStart - 4 * kDay);
        put(r.root(0) / "d" / "x.bin", bytesOf(3, 70000), kStart - 3 * kDay);
        put(r.root(0) / "d" / "run.sh", bytesOf(4, 900), kStart - 2 * kDay);
#ifndef _WIN32
        chmod((r.root(0) / "d" / "run.sh").c_str(), 0755);
#endif
        put(r.root(0) / "empty.dat", Bytes(), kStart - 1 * kDay);
        fs::create_directories(r.root(0) / "hollow" / "deeper");
        r.sync(0);
        r.both();
        r.tick(1000);
        then = r.now;
        atThen = treeOf(r.root(1));
        r.tick(kDay);
        put(r.root(0) / "a.txt", bytesOf(11, 6000), kStart - 1000);
        fs::remove(r.root(0) / "d" / "x.bin");
        put(r.root(0) / "late.txt", bytesOf(12, 800), kStart - 2000);
        r.sync(0);
        r.tick(1000);
        // A conflict: both edit big.bin before either hears of the other.
        put(r.root(0) / "big.bin", bytesOf(21, 300500), kStart - 3000);
        put(r.root(1) / "big.bin", bytesOf(22, 300700), kStart - 4000);
        r.sync(0);
        r.tick(1000);
        r.sync(1);
        r.both();
    }
};

ExportResult run(Device &d, const fs::path &dest, ExportOptions o = {}, ExportControl c = {}) {
    if (o.driveId.empty()) o.driveId = "test-drive";
    return exportDrive(d, dest, o, c);
}

}  // namespace

TEST(export_now_equals_the_folder) {
    Story s("exp_now");
    const Tree want = treeOf(s.r.root(0));
    CHECK(want.files.size() >= 6);
    bool hasCopy = false;
    for (const auto &kv : want.files) hasCopy = hasCopy || kv.first.find("changed on") != std::string::npos;
    CHECK(hasCopy);
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(x.status.ok());
    CHECK(x.ok());
    CHECK_EQ(x.written, uint64_t(want.files.size()));
    CHECK_EQ(x.filesTotal, uint64_t(want.files.size()));
    CHECK_EQ(x.failed, uint64_t(0));
    uint64_t bytes = 0;
    for (const auto &kv : want.files) bytes += kv.second.size();
    CHECK_EQ(x.bytesWritten, bytes);
    CHECK_EQ(x.bytesTotal, bytes);
    const Tree got = treeOf(s.r.dest());
    CHECK(got == want);
    CHECK(fs::exists(s.r.dest() / "hollow" / "deeper"));
    CHECK(leftovers(s.r.dest()).empty());
    CHECK(fs::exists(s.r.dest() / kExportMarker));
    CHECK(!fs::exists(s.r.dest() / kExportTempFolder));
    // The other computer, which read the same journals, gives the same folder.
    ExportResult y = run(s.r.dev(1), s.r.dest("out2"));
    CHECK(y.ok());
    CHECK(treeOf(s.r.dest("out2")) == want);
}

TEST(export_keeps_the_modification_time_and_the_executable_flag) {
    Story s("exp_facts");
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(x.ok());
    const Tree want = treeOf(s.r.root(0));
    const Tree got = treeOf(s.r.dest());
    for (const auto &kv : want.facts) {
        auto it = got.facts.find(kv.first);
        CHECK(it != got.facts.end());
        if (it == got.facts.end()) continue;
        CHECK_EQ(it->second.second, kv.second.second);
        if (hasExecutableFlag()) CHECK_EQ(it->second.first, kv.second.first);
    }
    if (hasExecutableFlag()) CHECK(got.facts.at("d/run.sh").first);
    CHECK_EQ(got.facts.at("a.txt").second, kStart - 1000);
}

TEST(export_as_of_a_moment_equals_the_folder_at_that_moment) {
    Story s("exp_asof");
    ExportOptions o;
    o.asOf = true;
    o.asOfMs = s.then;
    ExportResult x = run(s.r.dev(0), s.r.dest(), o);
    CHECK(x.ok());
    const Tree got = treeOf(s.r.dest());
    CHECK(got == s.atThen);
    CHECK(got.files.count("late.txt") == 0);        // added later
    CHECK(got.files.count("d/x.bin") == 1);          // deleted later
    CHECK(got.files.at("a.txt") == bytesOf(1, 5000));  // the older version's bytes
    CHECK(got.files.at("big.bin") == bytesOf(2, 300000));
    for (const auto &kv : got.files) CHECK(kv.first.find("changed on") == std::string::npos);
    // A moment before the drive began is an empty export.
    ExportOptions before;
    before.asOf = true;
    before.asOfMs = kStart - kDay;
    ExportResult e = run(s.r.dev(0), s.r.dest("none"), before);
    CHECK(e.ok());
    CHECK_EQ(e.written, uint64_t(0));
    CHECK(treeOf(s.r.dest("none")).files.empty());
}

TEST(export_writes_nothing_to_the_bucket) {
    Story s("exp_nowrites", "pw");
    const std::map<std::string, Bytes> before = s.r.mem.objects;
    const auto counts = s.r.store.counts();
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(x.ok());
    ExportOptions o;
    o.asOf = true;
    o.asOfMs = s.then;
    CHECK(run(s.r.dev(1), s.r.dest("two"), o).ok());
    ExportOptions scratch;
    scratch.scratch = s.r.base / "scratch";
    ExportResult y = exportFromBucket(s.r.store, "pw", s.r.dest("three"), scratch);
    CHECK(y.ok());
    CHECK_EQ(y.writesRefused, uint64_t(0));
    const auto after = s.r.store.counts();
    CHECK_EQ(after.put, counts.put);
    CHECK_EQ(after.del, counts.del);
    CHECK(s.r.mem.objects == before);
    CHECK(after.get + after.range > counts.get + counts.range);  // it did read
}

TEST(export_from_the_bucket_alone_with_the_passphrase) {
    std::string recovery;
    Story s("exp_alone_pw", "pass phrase", &recovery);
    const Tree want = treeOf(s.r.root(0));
    ExportOptions o;
    o.scratch = s.r.base / "scratch";
    ExportResult x = exportFromBucket(s.r.store, "pass phrase", s.r.dest(), o);
    CHECK(x.status.ok());
    CHECK(x.ok());
    CHECK(treeOf(s.r.dest()) == want);
    CHECK(leftovers(s.r.dest()).empty());
    // The scratch folder is gone, and nothing of this computer's was used or made.
    CHECK(!fs::exists(o.scratch) || fs::is_empty(o.scratch));
    // The same drive with the recovery key.
    ExportResult y = exportFromBucket(s.r.store, recovery, s.r.dest("viakey"), o);
    CHECK(y.ok());
    CHECK(treeOf(s.r.dest("viakey")) == want);
    // As of a moment, from the bucket alone.
    ExportOptions t = o;
    t.asOf = true;
    t.asOfMs = s.then;
    ExportResult z = exportFromBucket(s.r.store, "pass phrase", s.r.dest("then"), t);
    CHECK(z.ok());
    CHECK(treeOf(s.r.dest("then")) == s.atThen);
}

TEST(export_from_the_bucket_alone_on_a_drive_without_encryption) {
    Story s("exp_alone_plain");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    ExportResult x = exportFromBucket(s.r.store, "", s.r.dest());
    CHECK(x.ok());
    CHECK(treeOf(s.r.dest()) == treeOf(s.r.root(0)));
    // A secret given to a plain drive does not open it by itself, and a missing one does not open an encrypted drive.
    Story e("exp_alone_enc_nosecret", "pw");
    ExportResult n = exportFromBucket(e.r.store, "", e.r.dest());
    CHECK(!n.status.ok());
    CHECK(!n.refused.empty());
    CHECK(!fs::exists(e.r.dest()));
}

TEST(export_with_the_wrong_passphrase_is_refused_and_writes_no_file) {
    Story s("exp_wrongpw", "right");
    ExportResult x = exportFromBucket(s.r.store, "wrong", s.r.dest());
    CHECK(!x.status.ok());
    CHECK(!x.refused.empty());
    CHECK_EQ(x.written, uint64_t(0));
    CHECK(!fs::exists(s.r.dest()));
    // Into a folder that exists: nothing is put in it, not even the marker.
    fs::create_directories(s.r.dest("there"));
    ExportResult y = exportFromBucket(s.r.store, "wrong", s.r.dest("there"));
    CHECK(!y.status.ok());
    CHECK(fs::is_empty(s.r.dest("there")));
}

TEST(export_refuses_a_destination_inside_the_sync_folder_or_around_it) {
    Story s("exp_inside");
    const Tree before = treeOf(s.r.root(0));
    ExportResult a = run(s.r.dev(0), s.r.root(0) / "export");
    CHECK(!a.status.ok());
    CHECK(!a.refused.empty());
    CHECK(!fs::exists(s.r.root(0) / "export"));
    ExportResult b = run(s.r.dev(0), s.r.root(0));
    CHECK(!b.status.ok());
    ExportResult c = run(s.r.dev(0), s.r.base);     // holds the sync folder
    CHECK(!c.status.ok());
    ExportResult d = run(s.r.dev(0), s.r.c[0].state / "x");    // inside the computer's own state
    CHECK(!d.status.ok());
    // A path that reaches the folder by ".." is the same place.
    ExportResult e = run(s.r.dev(0), s.r.root(0) / "d" / ".." / "viaup");
    CHECK(!e.status.ok());
    CHECK(treeOf(s.r.root(0)) == before);
    CHECK(leftovers(s.r.root(0)).empty());
}

TEST(export_refuses_a_folder_that_holds_other_things_or_another_export) {
    Story s("exp_other");
    put(s.r.dest() / "mine.txt", bytesOf(7, 100));
    ExportResult a = run(s.r.dev(0), s.r.dest());
    CHECK(!a.status.ok());
    CHECK(!a.refused.empty());
    CHECK(slurp(s.r.dest() / "mine.txt") == bytesOf(7, 100));
    CHECK(treeOf(s.r.dest()).files.size() == 1);
    // A file where the folder must go.
    put(s.r.base / "afile", bytesOf(8, 10));
    CHECK(!run(s.r.dev(0), s.r.base / "afile").status.ok());
    // An export of another moment, of another folder, and of another drive.
    ExportOptions o;
    o.asOf = true;
    o.asOfMs = s.then;
    CHECK(run(s.r.dev(0), s.r.dest("e1"), o).ok());
    CHECK(!run(s.r.dev(0), s.r.dest("e1")).status.ok());
    ExportOptions o2 = o;
    o2.asOfMs = s.then + 1;
    CHECK(!run(s.r.dev(0), s.r.dest("e1"), o2).status.ok());
    ExportOptions o3 = o;
    o3.folder = "d";
    CHECK(!run(s.r.dev(0), s.r.dest("e1"), o3).status.ok());
    ExportOptions o4 = o;
    o4.driveId = "another-drive";
    CHECK(!exportDrive(s.r.dev(0), s.r.dest("e1"), o4).status.ok());
    // The first export is as it was.
    CHECK(treeOf(s.r.dest("e1")) == s.atThen);
    // A marker that is damaged is not trusted.
    fs::create_directories(s.r.dest("bad"));
    put(s.r.dest("bad") / kExportMarker, bytesOf(9, 40));
    CHECK(!run(s.r.dev(0), s.r.dest("bad")).status.ok());
}

#ifndef _WIN32
TEST(export_refuses_to_write_through_a_planted_link) {
    Story s("exp_link");
    // A first run stopped before it wrote the folder "d"; someone put a link there that leads out of the destination.
    ExportControl stop;
    stop.killAt = [](const std::string &point, const std::string &) { return point == "marked"; };
    ExportResult k = run(s.r.dev(0), s.r.dest(), {}, stop);
    CHECK(k.killed);
    const fs::path outside = s.r.base / "outside";
    fs::create_directories(outside);
    fs::create_symlink(outside, s.r.dest() / "d");
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(x.status.ok());
    CHECK(!x.ok());
    CHECK_EQ(x.failed, uint64_t(2));   // the folder d/ and d/run.sh (d/x.bin is gone from the drive)
    CHECK(fs::is_empty(outside));
    bool named = false;
    for (const ExportFailure &f : x.failures) named = named || f.path == "d/run.sh";
    CHECK(named);
    // The rest was exported.
    CHECK(fs::exists(s.r.dest() / "a.txt"));
    CHECK(fs::is_symlink(s.r.dest() / "d"));
    // A link where a file goes is not written through either.
    const fs::path target = s.r.base / "victim.txt";
    put(target, bytesOf(5, 10));
    fs::remove(s.r.dest() / "a.txt");
    fs::create_symlink(target, s.r.dest() / "a.txt");
    ExportResult y = run(s.r.dev(0), s.r.dest());
    CHECK(slurp(target) == bytesOf(5, 10));
    CHECK(y.failed >= 1);
    // The destination itself as a link.
    fs::create_directories(s.r.base / "real");
    fs::create_symlink(s.r.base / "real", s.r.base / "linked");
    CHECK(!run(s.r.dev(0), s.r.base / "linked").status.ok());
    CHECK(fs::is_empty(s.r.base / "real"));
}
#endif

// ---- review fixes ----

namespace {

std::vector<fs::path> scratchFolders(const fs::path &sysTmp) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(sysTmp, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename().string().compare(0, 17, "jeffdrive-export-") == 0) out.push_back(it->path());
    return out;
}

// Makes the system's temporary folder (TMPDIR) a folder of the test's own for the scope.
struct SysTmp {
    fs::path dir;
    std::string old;
    bool had = false;
    explicit SysTmp(const fs::path &d) : dir(d) {
        fs::create_directories(dir);
        if (const char *e = std::getenv("TMPDIR")) { had = true; old = e; }
        setEnv("TMPDIR", dir.string().c_str());
    }
    ~SysTmp() {
        setEnv("TMPDIR", had ? old.c_str() : nullptr);
    }
};

std::string journalKeyLast(MemStore &mem, const DeviceId &d) {
    std::string last;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, journalPrefix(d).size(), journalPrefix(d)) == 0) last = kv.first;
    return last;
}

}  // namespace

TEST(export_says_so_when_a_journal_object_cannot_be_read) {
    Story s("exp_damaged");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    const std::string key = journalKeyLast(s.r.mem, s.r.dev(0).id());
    CHECK(!key.empty());
    s.r.mem.objects[key].resize(10);   // truncated
    ExportResult x = exportFromBucket(s.r.store, "", s.r.dest(), {});
    CHECK(x.incomplete);
    CHECK(!x.status.ok());
    CHECK(!x.ok());
    CHECK(x.incompleteReason.find("1 record object") != std::string::npos);
    CHECK(x.written > 0);                                   // what is readable is still exported
    CHECK(fs::exists(s.r.dest() / "a.txt") || fs::exists(s.r.dest() / "empty.dat"));
    CHECK(x.refused.empty());
    // An undamaged drive is not incomplete.
    Story t("exp_undamaged");
    CHECK(createUnencryptedDrive(t.r.mem).ok());
    ExportResult y = exportFromBucket(t.r.store, "", t.r.dest(), {});
    CHECK(!y.incomplete);
    CHECK(y.ok());
}

TEST(export_says_so_when_a_journal_object_is_missing_in_the_middle) {
    Story s("exp_gap");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    std::vector<std::string> keys;
    const std::string prefix = journalPrefix(s.r.dev(0).id());
    for (const auto &kv : s.r.mem.objects)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) keys.push_back(kv.first);
    CHECK(keys.size() >= 3);
    // The objects after the hole are still listed, and each is a good one: only the reader's stop at the hole hides them.
    s.r.mem.objects.erase(keys[keys.size() - 3]);
    ExportResult x = exportFromBucket(s.r.store, "", s.r.dest(), {});
    CHECK(x.incomplete);
    CHECK(!x.status.ok());
    CHECK(!x.ok());
    CHECK(x.refused.empty());
    CHECK(x.incompleteReason.find("2 record objects") != std::string::npos);
    CHECK(x.written > 0);
    // The same drive with nothing missing is complete.
    Story t("exp_nogap");
    CHECK(createUnencryptedDrive(t.r.mem).ok());
    ExportResult y = exportFromBucket(t.r.store, "", t.r.dest(), {});
    CHECK(!y.incomplete);
    CHECK(y.ok());
    // A missing LAST object is not a gap (nothing after it is listed): it is a batch that has not arrived.
    Story u("exp_lastgone");
    CHECK(createUnencryptedDrive(u.r.mem).ok());
    u.r.mem.objects.erase(journalKeyLast(u.r.mem, u.r.dev(0).id()));
    CHECK(!exportFromBucket(u.r.store, "", u.r.dest(), {}).incomplete);
}

TEST(export_tells_when_the_key_is_no_longer_needed_and_where_its_scratch_is) {
    std::string recovery;
    Story s("exp_opened", "pass word", &recovery);
    const fs::path scratchBase = s.r.base / "scratch";
    ExportOptions o;
    o.scratch = scratchBase;
    int opened = 0, totals = 0, madeCalls = 0;
    fs::path made;
    bool madeExistedWhenTold = false;
    ExportControl c;
    c.opened = [&]() { ++opened; CHECK_EQ(totals, 0); };
    c.scratchMade = [&](const fs::path &p) { ++madeCalls; made = p; madeExistedWhenTold = fs::is_directory(p); };
    c.onTotal = [&](uint64_t, uint64_t) { ++totals; };
    ExportResult x = exportFromBucket(s.r.store, "pass word", s.r.dest(), o, c);
    CHECK(x.ok());
    CHECK_EQ(opened, 1);
    CHECK_EQ(madeCalls, 1);
    CHECK(madeExistedWhenTold);
    CHECK(!made.empty() && made.parent_path() == scratchBase);
    CHECK(!fs::exists(made));
    // A wrong passphrase: the key is just as finished with.
    opened = 0;
    totals = 0;
    ExportResult w = exportFromBucket(s.r.store, "nope", s.r.dest("w"), o, c);
    CHECK(!w.status.ok());
    CHECK_EQ(opened, 1);
    CHECK_EQ(totals, 0);
}

TEST(export_asks_for_the_key_in_plain_words_when_none_was_given) {
    Story s("exp_nokey", "pass word");
    ExportResult x = exportFromBucket(s.r.store, "", s.r.dest(), {});
    CHECK(!x.status.ok());
    CHECK_EQ(x.refused, std::string("This drive is encrypted. Type its passphrase or recovery key."));
}

TEST(export_own_names_can_never_be_drive_paths) {
    CHECK(std::string(kExportMarker).compare(0, 4, ".jd-") == 0);
    CHECK(std::string(kExportTempFolder).compare(0, 4, ".jd-") == 0);
    CHECK(pathFault(kExportMarker) != PathFault::None);
    CHECK(pathFault(kExportTempFolder) != PathFault::None);
    CHECK(pathFault(std::string(kExportTempFolder) + "/f1") != PathFault::None);
    CHECK(pathFault(std::string("sub/") + kExportMarker) != PathFault::None);
}

TEST(export_leaves_the_users_pause_flag_alone) {
    Story s("exp_pause");
    const Tree want = treeOf(s.r.root(0));
    s.r.dev(0).requestPause();
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(x.ok());
    CHECK(!x.cancelled);
    CHECK(treeOf(s.r.dest()) == want);
    auto p = s.r.dev(0).pull();   // the pause is still there: this pass stops at once
    CHECK(p.ok());
    CHECK(p.value.paused);
}

TEST(export_cancel_acts_between_the_pieces_of_a_large_file) {
    Rig r("exp_cancel_big");
    put(r.root(0) / "big.bin", bytesOf(5, 24 << 20), kStart - kDay);
    r.sync(0);
    std::atomic<int> calls{0};
    ExportControl c;
    c.cancelled = [&]() { return ++calls > 5; };
    ExportResult x = run(r.dev(0), r.dest(), {}, c);
    CHECK(x.cancelled);
    CHECK(x.status.ok());
    CHECK_EQ(x.written, uint64_t(0));
    CHECK(!fs::exists(r.dest() / "big.bin"));
    CHECK(calls > 5);
    CHECK(leftovers(r.dest()).empty());
    // A second run finishes it.
    ExportResult y = run(r.dev(0), r.dest());
    CHECK(y.ok());
    CHECK(slurp(r.dest() / "big.bin") == bytesOf(5, 24 << 20));
}

TEST(export_from_the_bucket_stops_while_the_drive_opens) {
    Story s("exp_cancel_open");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    const int before = s.r.store.total();
    ExportControl c;
    c.cancelled = []() { return true; };
    ExportResult x = exportFromBucket(s.r.store, "", s.r.dest(), {}, c);
    CHECK(x.cancelled);
    CHECK(x.status.ok());
    CHECK(!fs::exists(s.r.dest()));
    CHECK(s.r.store.total() - before <= 2);
}

TEST(export_refuses_when_the_destination_cannot_hold_the_files) {
    Story s("exp_space");
    s.r.dev(0).hooks.freeSpace = [](const fs::path &) {
        FreeSpace f;
        f.known = true;
        f.available = 1000;
        f.total = uint64_t(1) << 30;
        return f;
    };
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(!x.status.ok());
    CHECK(x.bytesTotal > 1000);
    CHECK(x.refused.find(std::to_string(x.bytesTotal)) != std::string::npos);
    CHECK(x.refused.find("1000") != std::string::npos);
    CHECK(!fs::exists(s.r.dest()));
    // Once it is all there, a resume needs nothing more, however little room is left.
    s.r.dev(0).hooks.freeSpace = nullptr;
    CHECK(run(s.r.dev(0), s.r.dest()).ok());
    s.r.dev(0).hooks.freeSpace = [](const fs::path &) { FreeSpace f; f.known = true; f.available = 0; f.total = 1; return f; };
    ExportResult y = run(s.r.dev(0), s.r.dest());
    CHECK(y.ok());
    CHECK_EQ(y.written, uint64_t(0));
}

TEST(export_resumes_across_the_two_entry_points_on_a_plain_drive) {
    Story s("exp_across");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    const Tree want = treeOf(s.r.root(0));
    ExportControl stop;
    stop.killAt = [](const std::string &point, const std::string &) { return point == "staged"; };
    ExportResult k = exportFromBucket(s.r.store, "", s.r.dest(), {}, stop);
    CHECK(k.killed);
    ExportResult x = exportDrive(s.r.dev(0), s.r.dest());   // no driveId given by the caller
    CHECK(x.status.ok());
    CHECK(x.ok());
    CHECK(treeOf(s.r.dest()) == want);
}

TEST(export_never_deletes_a_scratch_base_it_did_not_make_and_refuses_one_inside_the_destination) {
    Story s("exp_base");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    const fs::path mine = s.r.base / "mytmp";
    fs::create_directories(mine);
    ExportOptions o;
    o.scratch = mine;
    CHECK(exportFromBucket(s.r.store, "", s.r.dest(), o).ok());
    CHECK(fs::is_directory(mine));
    CHECK(scratchFolders(mine).empty());
    o.scratch = s.r.dest("out2") / "inside";
    ExportResult x = exportFromBucket(s.r.store, "", s.r.dest("out2"), o);
    CHECK(!x.status.ok());
    CHECK(!fs::exists(s.r.dest("out2") / "inside"));
}

#ifndef _WIN32
TEST(export_never_writes_through_a_folder_swapped_after_the_checks) {
    Story s("exp_swap");
    const fs::path outside = s.r.base / "outside";
    fs::create_directories(outside);
    bool swapped = false;
    ExportControl c;
    c.killAt = [&](const std::string &point, const std::string &path) {
        if (point == "staged" && path == "d/run.sh" && !swapped) {
            swapped = true;
            fs::rename(s.r.dest() / "d", s.r.dest() / "d.moved");
            fs::create_symlink(outside, s.r.dest() / "d");
        }
        return false;
    };
    ExportResult x = run(s.r.dev(0), s.r.dest(), {}, c);
    CHECK(swapped);
    CHECK(fs::is_empty(outside));
    CHECK(x.status.ok());
    bool named = false;
    for (const ExportFailure &f : x.failures) named = named || f.path == "d/run.sh";
    CHECK(named);
    CHECK(leftovers(s.r.dest()).empty());
}

TEST(export_temporary_folder_is_private_and_a_planted_one_is_not_followed) {
    Story s("exp_tmpdir");
    const fs::path outside = s.r.base / "outside2";
    fs::create_directories(outside);
    put(outside / "keep.txt", bytesOf(7, 10));
    // A stopped run's folder of the same name is a link to somewhere else.
    ExportControl stop;
    stop.killAt = [](const std::string &point, const std::string &) { return point == "marked"; };
    CHECK(run(s.r.dev(0), s.r.dest(), {}, stop).killed);
    fs::remove_all(s.r.dest() / kExportTempFolder);
    fs::create_symlink(outside, s.r.dest() / kExportTempFolder);
    bool checked = false;
    ExportControl c;
    c.killAt = [&](const std::string &point, const std::string &) {
        if (point != "fetched" || checked) return false;
        checked = true;
        struct stat st;
        CHECK(::lstat((s.r.dest() / kExportTempFolder).c_str(), &st) == 0);
        CHECK(S_ISDIR(st.st_mode));
        CHECK_EQ(int(st.st_mode & 0777), 0700);
        CHECK_EQ(uint64_t(st.st_uid), uint64_t(::geteuid()));
        for (fs::directory_iterator it(s.r.dest() / kExportTempFolder); it != fs::directory_iterator(); ++it) {
            struct stat f;
            CHECK(::lstat(it->path().c_str(), &f) == 0);
            CHECK_EQ(int(f.st_mode & 0777), 0600);
        }
        return false;
    };
    ExportResult x = run(s.r.dev(0), s.r.dest(), {}, c);
    CHECK(checked);
    CHECK(x.ok());
    CHECK(fs::exists(outside / "keep.txt"));
    CHECK_EQ(std::distance(fs::directory_iterator(outside), fs::directory_iterator()), 1);
    CHECK(leftovers(s.r.dest()).empty());
}

TEST(export_scratch_is_private_and_removed_on_every_path) {
    Story s("exp_scratch");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    SysTmp tmp(s.r.base / "systmp");
    // While it runs: the folder is private, and so is everything in it.
    bool checked = false;
    ExportControl c;
    c.killAt = [&](const std::string &point, const std::string &) {
        if (point != "fetched" || checked) return false;
        checked = true;
        const std::vector<fs::path> found = scratchFolders(tmp.dir);
        CHECK_EQ(found.size(), size_t(1));
        for (const fs::path &f : found) {
            struct stat st;
            CHECK(::stat(f.c_str(), &st) == 0);
            CHECK_EQ(int(st.st_mode & 0777), 0700);
            for (auto it = fs::recursive_directory_iterator(f); it != fs::recursive_directory_iterator(); ++it) {
                struct stat e;
                CHECK(::lstat(it->path().c_str(), &e) == 0);
                CHECK_EQ(int(e.st_mode & 0777), S_ISDIR(e.st_mode) ? 0700 : 0600);
            }
        }
        return false;
    };
    CHECK(exportFromBucket(s.r.store, "", s.r.dest("a"), {}, c).ok());
    CHECK(checked);
    CHECK(scratchFolders(tmp.dir).empty());
    // Killed at a kill point, and cancelled.
    ExportControl k;
    k.killAt = [](const std::string &point, const std::string &) { return point == "staged"; };
    CHECK(exportFromBucket(s.r.store, "", s.r.dest("b"), {}, k).killed);
    CHECK(scratchFolders(tmp.dir).empty());
    int n = 0;
    ExportControl cc;
    cc.onStart = [&](const std::string &, uint64_t) { ++n; };
    cc.cancelled = [&]() { return n >= 1; };
    ExportOptions one;
    one.filesPerRound = 1;
    CHECK(exportFromBucket(s.r.store, "", s.r.dest("c"), one, cc).cancelled);
    CHECK(scratchFolders(tmp.dir).empty());
    // A refused run (a destination that holds something else).
    put(s.r.dest("d") / "foreign.txt", bytesOf(1, 3));
    CHECK(!exportFromBucket(s.r.store, "", s.r.dest("d"), {}).status.ok());
    CHECK(scratchFolders(tmp.dir).empty());
}

TEST(export_removes_stale_scratch_folders_of_earlier_runs) {
    Story s("exp_stale");
    CHECK(createUnencryptedDrive(s.r.mem).ok());
    SysTmp tmp(s.r.base / "systmp2");
    const fs::path outside = s.r.base / "outside3";
    put(outside / "keep.txt", bytesOf(3, 10));
    const int64_t old = int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()) - 3 * kDay;
    auto make = [&](const std::string &name, bool aged) {
        const fs::path p = tmp.dir / name;
        fs::create_directories(p / "state");
        put(p / "state" / "x", bytesOf(1, 5));
        if (aged) setModifiedTime(p, old);
        return p;
    };
    const fs::path stale = make("jeffdrive-export-0123456789abcdef", true);
    const fs::path fresh = make("jeffdrive-export-fedcba9876543210", false);
    const fs::path odd = make("jeffdrive-export-short", true);
    const fs::path other = make("notours-0123456789abcdef", true);
    fs::create_symlink(outside, tmp.dir / "jeffdrive-export-aaaaaaaaaaaaaaaa");
    setModifiedTime(tmp.dir / "jeffdrive-export-aaaaaaaaaaaaaaaa", old);
    CHECK(exportFromBucket(s.r.store, "", s.r.dest(), {}).ok());
    CHECK(!fs::exists(stale));
    CHECK(fs::exists(fresh));
    CHECK(fs::exists(odd));
    CHECK(fs::exists(other));
    CHECK(!fs::is_symlink(tmp.dir / "jeffdrive-export-aaaaaaaaaaaaaaaa") && !fs::exists(fs::symlink_status(tmp.dir / "jeffdrive-export-aaaaaaaaaaaaaaaa")));
    CHECK(fs::exists(outside / "keep.txt"));
}

struct FoldGuard {
    FoldGuard() { setFoldNamesForTest(true); }
    ~FoldGuard() { setFoldNamesForTest(false); }
};

// Does the disk the tests write on treat "a" and "A" as one name (a Mac's usual disk, and a Windows one)?
static bool testDiskFolds() {
    const fs::path dir = fs::path(JD_TEST_TMP) / "folds_probe";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    put(dir / "a", bytesOf(9, 3));
    const bool folds = fs::exists(dir / "A", ec);
    fs::remove_all(dir, ec);
    return folds;
}

TEST(export_never_lets_a_name_that_folds_replace_another_file) {
    if (testDiskFolds()) return;   // (this test builds its drive from two names on one disk; export_names_that_fold_on_this_disk covers a real one)
    Rig r("exp_fold");
    put(r.root(0) / "Case.txt", bytesOf(1, 3000), kStart - kDay);
    put(r.root(0) / "case.txt", bytesOf(2, 4000), kStart - kDay);
    put(r.root(0) / "other.txt", bytesOf(3, 100), kStart - kDay);
    r.sync(0);
    FoldGuard fold;
    const char *reason = "Another file in the drive has the same name on this disk (names differ only by letter case or accents).";
    for (int round = 0; round < 3; ++round) {   // the same answer every time: no flip-flop
        ExportResult x = run(r.dev(0), r.dest());
        CHECK(x.status.ok());
        CHECK_EQ(x.failed, uint64_t(1));
        CHECK_EQ(x.written, uint64_t(round == 0 ? 2 : 0));
        CHECK_EQ(x.alreadyThere, uint64_t(round == 0 ? 0 : 2));
        if (x.failures.size() == 1) {
            CHECK(x.failures[0].path == "case.txt");
            CHECK(x.failures[0].reason == reason);
        }
        CHECK(slurp(r.dest() / "case.txt") == bytesOf(1, 3000));   // the first in name order keeps the name
        CHECK(slurp(r.dest() / "other.txt") == bytesOf(3, 100));
    }
}

// Two computers put two names that differ only by case into one drive (each had only its own file when it published, so a
// disk that folds names was no obstacle). Exported on THIS machine's disk: where the disk folds names (a Mac's, whatever the
// simulated hook), the second name must fail and the first file must stay; where it does not, both files are written.
TEST(export_names_that_fold_on_this_disk) {
    const bool real = testDiskFolds();
    for (int mode = 0; mode < (real ? 1 : 2); ++mode) {   // mode 1: a disk that does not fold, made to by the test hook
        const bool folds = real || mode == 1;
        Rig r(std::string("exp_fold_real") + char('0' + mode));
        put(r.root(0) / "Case.txt", bytesOf(1, 3000), kStart - kDay);
        put(r.root(1) / "case.txt", bytesOf(2, 4000), kStart - kDay);
        CHECK(r.dev(0).publish().ok());
        CHECK(r.dev(1).publish().ok());
        CHECK(createUnencryptedDrive(r.mem).ok());
        std::optional<FoldGuard> hook;
        if (mode == 1) hook.emplace();
        const char *reason = "Another file in the drive has the same name on this disk (names differ only by letter case or accents).";
        for (int round = 0; round < 3; ++round) {   // the same answer every time: no flip-flop
            ExportResult x = exportFromBucket(r.store, "", r.dest(), {});
            CHECK(x.status.ok());
            if (folds) {
                CHECK_EQ(x.failed, uint64_t(1));
                CHECK_EQ(x.written, uint64_t(round == 0 ? 1 : 0));
                CHECK_EQ(x.alreadyThere, uint64_t(round == 0 ? 0 : 1));
                if (x.failures.size() == 1) {
                    CHECK(x.failures[0].path == "case.txt");
                    CHECK(x.failures[0].reason == reason);
                }
                CHECK(slurp(r.dest() / "case.txt") == bytesOf(1, 3000));   // the first in name order keeps the name, whole
                // (the simulated disk keeps the folded spelling; a real one, the first's own: one file either way)
            } else {
                CHECK_EQ(x.failed, uint64_t(0));
                CHECK_EQ(x.written, uint64_t(round == 0 ? 2 : 0));
                CHECK(slurp(r.dest() / "Case.txt") == bytesOf(1, 3000));
                CHECK(slurp(r.dest() / "case.txt") == bytesOf(2, 4000));
            }
        }
    }
}
#endif

TEST(export_resumes_after_a_stop_at_each_point) {
    for (const char *point : {"marked", "fetched", "staged", "placed"}) {
        Story s(std::string("exp_resume_") + point);
        const Tree want = treeOf(s.r.root(0));
        ExportOptions o;
        o.filesPerRound = 2;
        int seen = 0;
        ExportControl c;
        c.killAt = [&](const std::string &p, const std::string &) { return p == point && ++seen == (std::string(point) == "marked" ? 1 : 3); };
        ExportResult k = run(s.r.dev(0), s.r.dest(), o, c);
        CHECK(k.killed);
        CHECK(!k.ok());
        CHECK(k.written < want.files.size());
        // A second run into the same folder finishes it, and does not write again what was finished.
        ExportResult x = run(s.r.dev(0), s.r.dest(), o);
        CHECK(x.status.ok());
        CHECK(x.ok());
        CHECK_EQ(x.written + x.alreadyThere, uint64_t(want.files.size()));
        if (std::string(point) != "marked") CHECK(x.alreadyThere >= 1);
        CHECK(treeOf(s.r.dest()) == want);
        CHECK(leftovers(s.r.dest()).empty());
        // And a third finds everything there.
        ExportResult y = run(s.r.dev(0), s.r.dest(), o);
        CHECK(y.ok());
        CHECK_EQ(y.alreadyThere, uint64_t(want.files.size()));
        CHECK_EQ(y.written, uint64_t(0));
        CHECK_EQ(y.bytesWritten, uint64_t(0));
    }
}

// A system that cannot say which file is which (Windows, when a file's information cannot be had) must not make one
// unknown identity stand for every file: two files would look like one name, and a resume would call its own files collisions.
// What the export cannot tell is left alone and reported, never written over.
TEST(export_leaves_a_file_whose_identity_the_system_will_not_give) {
    Story s("exp_no_identity");
    CHECK(run(s.r.dev(0), s.r.dest()).ok());
    const Tree want = treeOf(s.r.root(0));
    setNoIdentityForTest(true);
    ExportResult y = run(s.r.dev(0), s.r.dest());
    setNoIdentityForTest(false);
    CHECK(!y.ok());
    CHECK_EQ(y.written, uint64_t(0));
    CHECK(y.failed > 0);
    CHECK(!y.failures.empty() && y.failures[0].reason.find("which file") != std::string::npos);
    CHECK(treeOf(s.r.dest()) == want);
    CHECK(run(s.r.dev(0), s.r.dest()).ok());  // and with identities again, the resume is clean
}

TEST(export_resume_rewrites_a_file_that_is_there_but_wrong) {
    Story s("exp_resume_wrong");
    CHECK(run(s.r.dev(0), s.r.dest()).ok());
    const Tree want = treeOf(s.r.root(0));
    // Damaged in place (same size, other bytes), cut short, and one gone.
    Bytes bad = bytesOf(99, 6000);
    put(s.r.dest() / "a.txt", bad);
    put(s.r.dest() / "d" / "run.sh", bytesOf(98, 100));
    fs::remove(s.r.dest() / "empty.dat");
    ExportResult x = run(s.r.dev(0), s.r.dest());
    CHECK(x.ok());
    CHECK_EQ(x.written, uint64_t(3));
    CHECK_EQ(x.alreadyThere, uint64_t(want.files.size() - 3));
    CHECK(treeOf(s.r.dest()) == want);
}

TEST(export_skips_a_file_whose_pieces_are_missing_and_does_on_with_the_rest) {
    for (int alone = 0; alone < 2; ++alone) {
        Story s(std::string("exp_missing") + (alone ? "_alone" : "_dev"), "pw");
        std::set<std::string> known;
        for (const auto &kv : s.r.mem.objects) known.insert(kv.first);
        put(s.r.root(0) / "lonely.bin", bytesOf(77, 200000), kStart - 7000);
        s.r.tick(1000);
        s.r.both();
        std::vector<std::string> mine;
        for (const auto &kv : s.r.mem.objects)
            if (!known.count(kv.first) && kv.first.compare(0, 6, "packs/") == 0) mine.push_back(kv.first);
        CHECK(!mine.empty());
        for (const std::string &k : mine) s.r.mem.objects.erase(k);
        const Tree all = treeOf(s.r.root(0));
        ExportResult x = alone ? exportFromBucket(s.r.store, "pw", s.r.dest()) : run(s.r.dev(0), s.r.dest());
        CHECK(x.status.ok());
        CHECK(!x.ok());
        CHECK_EQ(x.failed, uint64_t(1));
        CHECK_EQ(x.failures.size(), size_t(1));
        if (x.failures.size() == 1) {
            CHECK_EQ(x.failures[0].path, std::string("lonely.bin"));
            CHECK(!x.failures[0].reason.empty());
        }
        CHECK_EQ(x.written, uint64_t(all.files.size() - 1));
        Tree got = treeOf(s.r.dest());
        CHECK(got.files.count("lonely.bin") == 0);
        got.files["lonely.bin"] = all.files.at("lonely.bin");
        CHECK(got.files == all.files);
        CHECK(leftovers(s.r.dest()).empty());
    }
}

TEST(export_stops_when_cancelled_and_a_second_run_finishes) {
    Story s("exp_cancel");
    const Tree want = treeOf(s.r.root(0));
    ExportOptions o;
    o.filesPerRound = 2;
    int started = 0;
    ExportControl c;
    uint64_t total = 0, totalBytes = 0;
    std::vector<std::string> names;
    c.onTotal = [&](uint64_t f, uint64_t b) { total = f; totalBytes = b; CHECK_EQ(started, 0); };
    c.onStart = [&](const std::string &p, uint64_t) { ++started; names.push_back(p); };
    c.cancelled = [&]() { return started >= 3; };
    ExportResult x = run(s.r.dev(0), s.r.dest(), o, c);
    CHECK(x.cancelled);
    CHECK(x.status.ok());
    CHECK(!x.ok());
    CHECK_EQ(total, uint64_t(want.files.size()));
    CHECK(totalBytes > 0);
    CHECK(x.written >= 2 && x.written < want.files.size());
    CHECK(std::is_sorted(names.begin(), names.end()));
    ExportResult y = run(s.r.dev(0), s.r.dest(), o);
    CHECK(y.ok());
    CHECK_EQ(y.written + y.alreadyThere, uint64_t(want.files.size()));
    CHECK(y.alreadyThere >= x.written);
    CHECK(treeOf(s.r.dest()) == want);
}

TEST(export_of_a_sub_folder_puts_its_contents_in_the_destination) {
    Story s("exp_sub");
    fs::create_directories(s.r.root(0) / "d" / "inner" / "hollow2");
    s.r.tick(1000);
    s.r.both();
    ExportOptions o;
    o.folder = "d";
    ExportResult x = run(s.r.dev(0), s.r.dest(), o);
    CHECK(x.ok());
    const Tree got = treeOf(s.r.dest());
    CHECK(got == treeOf(s.r.root(0), "d"));
    CHECK(got.files.count("run.sh") == 1);
    CHECK(got.files.count("a.txt") == 0);
    CHECK(fs::exists(s.r.dest() / "inner" / "hollow2"));
    // As of a moment.
    ExportOptions t = o;
    t.asOf = true;
    t.asOfMs = s.then;
    ExportResult z = run(s.r.dev(0), s.r.dest("then"), t);
    CHECK(z.ok());
    CHECK(z.written == 2 && z.written == z.filesTotal);   // d/x.bin and d/run.sh then
    CHECK(treeOf(s.r.dest("then")).files.count("x.bin") == 1);
    // A folder the drive does not have is an empty export, not an error.
    ExportOptions none;
    none.folder = "nothing/here";
    ExportResult n = run(s.r.dev(0), s.r.dest("n"), none);
    CHECK(n.ok());
    CHECK_EQ(n.filesTotal, uint64_t(0));
    // A folder name that is not allowed is refused.
    ExportOptions up;
    up.folder = "../d";
    CHECK(!run(s.r.dev(0), s.r.dest("up"), up).status.ok());
    CHECK(!fs::exists(s.r.dest("up")));
}

// A file much larger than the bytes held in memory at once: the pieces are fetched, checked, and written as they come.
SLOW_TEST(export_streams_a_large_file_in_bounded_memory) {
    Rig r("exp_big");
    const size_t size = size_t(192) << 20;
    {
        std::ofstream o(r.root(0) / "huge.bin", std::ios::binary);
        std::mt19937_64 g(5);
        std::vector<uint64_t> chunk(1 << 17);
        for (size_t done = 0; done < size; done += chunk.size() * 8) {
            for (auto &x : chunk) x = g();
            o.write(reinterpret_cast<const char *>(chunk.data()), std::streamsize(chunk.size() * 8));
        }
    }
    put(r.root(0) / "small.txt", bytesOf(3, 1000));
    r.sync(0);
    r.both();
    ExportResult x = run(r.dev(1), r.dest());
    CHECK(x.ok());
    CHECK_EQ(x.bytesWritten, uint64_t(size + 1000));
    CHECK(x.peakHeldBytes > 0);
    CHECK(x.peakHeldBytes < size / 2);
    CHECK_EQ(fs::file_size(r.dest() / "huge.bin"), uint64_t(size));
    CHECK(slurp(r.dest() / "small.txt") == bytesOf(3, 1000));
    // The same bytes: compare by pieces, so as not to hold both files.
    std::ifstream a(r.root(0) / "huge.bin", std::ios::binary), b(r.dest() / "huge.bin", std::ios::binary);
    std::vector<char> p(1 << 20), q(1 << 20);
    bool same = true;
    while (same && a && b) {
        a.read(p.data(), std::streamsize(p.size()));
        b.read(q.data(), std::streamsize(q.size()));
        same = a.gcount() == b.gcount() && std::equal(p.begin(), p.begin() + a.gcount(), q.begin());
    }
    CHECK(same);
}

// A computer that wrote a batch of Free records (version 4) between two ordinary batches changes nothing anyone sees:
// not the folders, Export, Version History, Deleted Files, or "the drive as it was".
TEST(export_history_and_deleted_files_ignore_free_records) {
    Story s("exp_free_records");
    const DeviceId ghost = randomDeviceId();
    JournalWriter w(s.r.mem, ghost, "Ghost");
    CHECK(w.append({[] { Change c; c.kind = Change::Folder; c.path = "ghost-one"; return c; }()}, kStart).ok());
    s.r.both();
    auto view = [&](Device &d, const std::string &out) {
        History h(d);
        std::string v = "tree:";
        for (const auto &kv : treeOf(s.r.root(0)).files) v += kv.first + ";";
        for (const char *p : {"a.txt", "big.bin", "d/x.bin", "late.txt", "nothing"}) {
            auto r = h.versions(p, 0, 100);
            CHECK(r.ok());
            v += std::string(p) + ":" + std::to_string(r.value.total);
            for (const auto &i : r.value.items) v += "," + std::to_string(i.size) + (i.isDelete ? "d" : "") + (i.isCurrent ? "c" : "");
            v += ";";
        }
        auto del = h.deleted("", DeletedCursor{}, 100);
        CHECK(del.ok());
        v += "deleted:" + std::to_string(del.value.total);
        for (const auto &i : del.value.items) v += "," + i.path;
        ExportResult x = run(d, s.r.dest(out));
        CHECK(x.ok());
        v += "|export:" + std::to_string(x.written) + "/" + std::to_string(x.bytesWritten);
        for (const auto &kv : treeOf(s.r.dest(out)).files) v += kv.first + ";";
        return v;
    };
    const std::string before = view(s.r.dev(1), "before");
    // Records alone, naming live files, a deleted one, a folder, and a path nobody wrote.
    CHECK(w.append({}, kStart + 1, {}, {{"a.txt"}, {"big.bin"}, {"d/x.bin"}, {"ghost-one"}, {"nothing"}}).ok());
    s.r.both();
    CHECK_EQ(view(s.r.dev(1), "mid"), before);  // the batch was read (no damage), and nothing shows
    CHECK(fs::exists(s.r.root(1) / "a.txt") && fs::exists(s.r.root(0) / "big.bin"));
    JournalReader rd(s.r.mem);
    auto got = rd.readAfter(ghost, 0);
    CHECK(got.ok());
    CHECK_EQ(got.value.size(), size_t(2));
    // An ordinary batch after it is read: the sequence went on.
    CHECK(w.append({[] { Change c; c.kind = Change::Folder; c.path = "ghost-two"; return c; }()}, kStart + 2).ok());
    s.r.both();
    CHECK(fs::exists(s.r.root(0) / "ghost-two") && fs::exists(s.r.root(1) / "ghost-two"));
    CHECK(fs::exists(s.r.root(1) / "a.txt"));
}

// ---- E3: an export reads what a cleaner moved to trash/ (3.6) ----

namespace {
// A cleaner's copy of every pack, under a key of its own (per intent and per attempt); `keep` false: packs/ no longer has it.
void moveToTrash(Rig &r, bool keep, const char *intentOf = "x") {
    DeviceId d{};
    d[0] = uint8_t(intentOf[0]);
    uint64_t nonce = 0x1000;
    std::vector<std::string> packs;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) packs.push_back(kv.first);
    CHECK(!packs.empty());
    for (const std::string &k : packs) {
        const Bytes whole = r.mem.objects[k];
        r.mem.objects[trashKeyFor(k, intentKey(d, 1), 1, ++nonce)] = whole;
        if (!keep) r.mem.objects.erase(k);
    }
}

// Two small files that share a pack.
struct SmallDrive {
    Rig r;
    Tree want;
    explicit SmallDrive(const std::string &name, const std::string &secret = "") : r(name, secret) {
        r.secretText = secret;
        put(r.root(0) / "a.txt", bytesOf(41, 3000), kStart - 3 * kDay);
        put(r.root(0) / "b.txt", bytesOf(42, 4000), kStart - 2 * kDay);
        r.sync(0);
        r.both();
        if (secret.empty()) CHECK(createUnencryptedDrive(r.mem).ok());   // (the key object an export from the bucket alone opens)
        want = treeOf(r.root(0));
        CHECK_EQ(want.files.size(), size_t(2));
    }
    ExportResult exportIt(const std::string &name, ExportOptions o = {}, ExportControl c = {}) {
        o.scratch = r.base / ("scratch-" + name);
        return exportFromBucket(r.store, r.secretText, r.dest(name), o, c);
    }
};

size_t trashReads(Rig &r) {
    size_t n = 0;
    for (const auto &kv : r.store.asked)
        if (kv.first.compare(0, 6, "trash/") == 0) n += size_t(kv.second);
    return n;
}

void exportOnlyInTrash(const char *name, const char *secret) {
    SmallDrive s(name, secret);
    moveToTrash(s.r, false);
    for (const auto &kv : s.r.mem.objects) CHECK(kv.first.compare(0, 6, "packs/") != 0);
    ExportResult x = s.exportIt("out");
    CHECK(x.ok());
    CHECK_EQ(x.failed, uint64_t(0));
    CHECK_EQ(x.writesRefused, uint64_t(0));
    CHECK(treeOf(s.r.dest("out")) == s.want);
    CHECK(trashReads(s.r) > 0);
}
}  // namespace

TEST(export_reads_a_pack_that_is_only_in_trash) { exportOnlyInTrash("exp_trash_only", ""); }
TEST(export_reads_a_pack_that_is_only_in_trash_on_an_encrypted_drive) { exportOnlyInTrash("exp_trash_only_enc", "pw"); }

TEST(export_prefers_packs_when_a_pack_is_in_both_and_never_reads_trash) {
    SmallDrive s("exp_trash_both");
    moveToTrash(s.r, true);
    ExportResult x = s.exportIt("out");
    CHECK(x.ok());
    CHECK_EQ(x.writesRefused, uint64_t(0));
    CHECK(treeOf(s.r.dest("out")) == s.want);
    CHECK_EQ(trashReads(s.r), size_t(0));   // nothing was missing: trash/ was not even looked into
}

// When both hold a pack, packs/ is read first and trash/ is not looked into: a trash copy whose bytes are damaged changes nothing, and is not asked for.
TEST(export_reads_packs_before_trash_when_both_hold_a_pack_even_if_the_copy_is_damaged) {
    for (const char *secret : {"", "pw"}) {
        SmallDrive s(std::string("exp_trash_first") + (*secret ? "_enc" : ""), secret);
        moveToTrash(s.r, true);
        size_t damaged = 0;
        for (auto &kv : s.r.mem.objects)
            if (kv.first.compare(0, 6, "trash/") == 0) { kv.second[0] ^= 0x55; ++damaged; }
        CHECK(damaged > 0);
        ExportResult x = s.exportIt("out");
        CHECK(x.ok());
        CHECK_EQ(x.failed, uint64_t(0));
        CHECK_EQ(x.writesRefused, uint64_t(0));
        CHECK(treeOf(s.r.dest("out")) == s.want);
        CHECK_EQ(trashReads(s.r), size_t(0));
    }
}

TEST(export_retries_a_known_piece_from_trash_when_its_pack_is_moved_mid_export) {
    for (const char *secret : {"", "pw"}) {
        SmallDrive s(std::string("exp_trash_mid") + (*secret ? "_enc" : ""), secret);
        ExportOptions o;
        o.filesPerRound = 1;   // a.txt in the first round, b.txt in the second
        bool moved = false;
        ExportControl c;
        c.onFile = [&](const std::string &, int) {
            if (moved) return;
            moved = true;   // the cleaner moves the packs now: the pack of b.txt's pieces was read in round one, and is gone
            moveToTrash(s.r, false);
        };
        ExportResult x = s.exportIt("out", o, c);
        CHECK(moved);
        CHECK(x.ok());
        CHECK_EQ(x.failed, uint64_t(0));
        CHECK_EQ(x.writesRefused, uint64_t(0));
        CHECK(treeOf(s.r.dest("out")) == s.want);
    }
}

TEST(export_names_a_trash_copy_whose_index_is_damaged) {
    SmallDrive s("exp_trash_damaged");
    moveToTrash(s.r, false);
    std::string damagedKey;
    for (auto &kv : s.r.mem.objects)
        if (kv.first.compare(0, 6, "trash/") == 0) {
            kv.second.resize(kv.second.size() - 40);   // the trailer is cut: the index cannot be found
            damagedKey = kv.first;
        }
    CHECK(!damagedKey.empty());
    ExportResult x = s.exportIt("out");
    CHECK(!x.ok());
    CHECK(x.failed > 0);
    CHECK_EQ(x.writesRefused, uint64_t(0));
    bool named = false;
    for (const auto &f : x.failures) named = named || f.reason.find(damagedKey) != std::string::npos;
    CHECK(named);
    // Another copy of the same pack that reads is used instead.
    SmallDrive t("exp_trash_damaged_two");
    moveToTrash(t.r, false);
    std::map<std::string, Bytes> good;
    for (auto &kv : t.r.mem.objects)
        if (kv.first.compare(0, 6, "trash/") == 0) good[kv.first] = kv.second;
    for (auto &kv : good) {
        Bytes cut = kv.second;
        cut.resize(cut.size() - 40);
        t.r.mem.objects[kv.first.substr(0, kv.first.find('.')) + ".00000000000000000000000000000000-00000001.1"] = cut;   // sorts first
    }
    ExportResult y = t.exportIt("out");
    CHECK(y.ok());
    CHECK_EQ(y.writesRefused, uint64_t(0));
    CHECK(treeOf(t.r.dest("out")) == t.want);
}
