// An oracle for plan() that shares nothing with it: build a real drive (three computers on a bucket, edits, deletes, a computer that is
// retired, a damaged batch), take plan(), REMOVE the planned packs from the bucket, then open a fresh computer and read back every head
// version, and every older version still inside the retention, byte for byte against what the drive gave before anything was removed.
// A temporary damage (a batch that cannot be read at the moment of the plan) is put back before the reading: the plan must not have
// planned anything that a batch it could not see needs.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "cleanplan.h"
#include "cleanread.h"
#include "device.h"
#include "history.h"
#include "journal.h"
#include "memstore.h"

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

constexpr int64_t kDay = 86400;
constexpr int64_t kStart = 1800000000;

Bytes slurp(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

struct World {
    fs::path base;
    MemStore mem;
    int64_t now = kStart;
    std::mt19937_64 rng;
    int tick = 0;
    std::set<std::string> paths;
    struct Comp {
        fs::path root, state;
        std::unique_ptr<Device> dev;
    };
    std::vector<std::unique_ptr<Comp>> comps;

    World(const std::string &name, uint64_t seed) : base(fs::path(JD_TEST_TMP) / name), rng(seed) {
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base);
        mem.serviceClock = [this] { return now; };
        mem.modifiedClock = [this] { return now; };
    }
    ~World() {
        comps.clear();
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    uint64_t r(uint64_t n) { return rng() % n; }
    Comp &add(const std::string &name) {
        auto c = std::make_unique<Comp>();
        c->root = base / name / "folder";
        c->state = base / name / "state";
        fs::create_directories(c->root);
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = name;
        c->dev = std::make_unique<Device>(mem, c->root, c->state, o);
        c->dev->hooks.clock = [this] { return now * 1000; };
        CHECK(c->dev->open().ok());
        comps.push_back(std::move(c));
        return *comps.back();
    }
    std::string body(size_t n) {
        std::string s(n, 'x');
        for (char &ch : s) ch = char('a' + r(26));
        return s;
    }
    void write(Comp &c, const std::string &path, const std::string &text) {
        const fs::path p = c.root / path;
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
        fs::last_write_time(p, fs::file_time_type::clock::now() + std::chrono::seconds(++tick));   // never the same stamp twice
        paths.insert(path);
    }
    void sync(Comp &c) {
        auto s = c.dev->sync();
        CHECK(s.ok());
    }
    void days(int64_t n) { now += n * kDay + int64_t(r(3000)); }
};

struct Witness {
    std::map<std::string, Bytes> heads;                                    // the files of a computer that read the whole drive
    std::map<std::pair<std::string, std::string>, Bytes> versions;         // (path, version) -> bytes, for the versions inside the retention
};

std::string vkey(const VersionId &v) { return toHex(v.device) + ":" + std::to_string(v.sequence) + ":" + std::to_string(v.index); }

std::map<std::string, Bytes> filesOf(const fs::path &root) {
    std::map<std::string, Bytes> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) {
            const std::string rel = fs::relative(it->path(), root).generic_string();
            if (rel.compare(0, 5, "keep_") == 0 || rel.compare(0, 8, "_oracle/") == 0) continue;
            out[rel] = slurp(it->path());
        }
    return out;
}

// What a computer that reads the drive now sees: its files, and every version of every path that is inside the retention (restored to
// a side name and read back).
Witness witnessOf(World &w, const std::string &name, bool whole) {
    World::Comp &c = w.add(name);
    auto pulled = c.dev->pull();
    CHECK(pulled.ok());
    if (pulled.ok()) CHECK_EQ(pulled.value.failed, uint64_t(0));
    Witness out;
    out.heads = filesOf(c.root);
    if (!whole) return out;
    History h(*c.dev);
    h.refreshRetention();
    uint64_t n = 0;
    for (const std::string &path : w.paths) {
        auto page = h.versions(path, 0, 1000);
        if (!page.ok()) { CHECK(page.ok()); continue; }
        for (const VersionInfo &v : page.value.items) {
            if (v.isDelete) continue;
            const bool inside = v.isCurrent || v.keptUntilMs == 0 || v.keptUntilMs > w.now * 1000;
            if (!inside) continue;
            const std::string side = "_oracle/" + std::to_string(++n);
            RestoreOutcome o = h.restoreVersion(path, v.id, side);
            if (o.result != RestoreResult::Restored) { jdtest::fail(__FILE__, __LINE__, "the witness could not restore " + path); continue; }
            out.versions[{path, vkey(v.id)}] = slurp(c.root / side);
        }
    }
    return out;
}

struct Outcome {
    bool refused = false;
    Why why = Why::DamagedBatch;
    size_t removed = 0;
};

// One drive, one seed. `kind`: 0 nothing special, 1 the computer B is retired and then its newest batch cannot be read (it can again when
// the packs are gone), 2 the newest batch of B cannot be read and B is not retired, 3 B is retired and healthy, 4 like 0 with more noise.
Outcome runSeed(uint64_t seed, bool report) {
    const int kind = int(seed % 5);
    World w("oracle_" + std::to_string(seed), seed * 7919 + 13);
    World::Comp &A = w.add("A");
    World::Comp &B = w.add("B");
    World::Comp &C = w.add("C");
    const uint64_t keep = w.r(2) ? 7 : 30;
    CHECK(A.dev->setRetention(keep, kForeverDays).ok());
    const std::string shared = w.body(2000 + w.r(3000));
    auto noise = [&](size_t steps, bool withB) {
        World::Comp *who[3] = {&A, &C, &B};
        for (size_t i = 0; i < steps; ++i) {
            World::Comp &c = *who[w.r(withB ? 3 : 2)];
            const std::string path = "n" + std::to_string(w.r(5)) + (w.r(3) == 0 ? "/f.dat" : ".dat");
            if (w.r(5) == 0 && fs::exists(c.root / path)) {
                fs::remove(c.root / path);
                w.paths.insert(path);
            } else {
                w.write(c, path, w.body(200 + w.r(3000)));
            }
            w.sync(c);
            if (w.r(2)) w.sync(w.r(2) ? A : C);
            w.days(int64_t(w.r(4)));
        }
    };
    noise(4 + w.r(5), true);
    // The case of the review: B reuses pieces that only A's pack holds, and A then replaces its own file.
    w.write(A, "x.dat", shared);
    w.sync(A);
    w.sync(B);
    w.write(B, "g.dat", shared);   // the same bytes: B's batch names no pack of its own
    w.sync(B);
    w.days(1);
    w.write(A, "x.dat", w.body(1500 + w.r(500)));
    w.sync(A);
    w.days(2);
    w.write(A, "x.dat", w.body(900 + w.r(300)));
    w.sync(A);
    w.sync(C);
    noise(3 + w.r(kind == 4 ? 12 : 4), false);
    w.days(60);
    for (int i = 0; i < 22; ++i) {   // the 20 newest packs are never planned: these are they
        w.write(A, "pad" + std::to_string(i) + ".dat", w.body(30000 + size_t(i) * 7));
        w.sync(A);
        w.days(0);
    }
    w.sync(C);
    // The witness: a computer that reads the whole drive before anything happens.
    const Witness before = witnessOf(w, "W", true);
    CHECK(!before.heads.empty());
    // The damage.
    const DeviceId bId = B.dev->id();
    uint64_t bLast = 0;
    while (w.mem.objects.count(journalKey(bId, bLast + 1))) ++bLast;
    CHECK(bLast >= 1);
    Bytes saved;
    const std::string bKey = journalKey(bId, bLast);
    if (kind == 1 || kind == 3) CHECK(A.dev->retireComputer(bId).ok());
    if (kind == 1 || kind == 2) {
        saved = w.mem.objects[bKey];
        w.mem.objects[bKey] = Bytes{1, 2, 3, 4, 5, 6, 7, 8};
    }
    GatherOptions go;
    go.self = A.dev->id();
    go.localNow = w.now;
    go.listAfterWriteProven = true;
    auto in = gatherPlanInput(w.mem, nullptr, go);
    CHECK(in.ok());
    Outcome out;
    if (!in.ok()) return out;
    PlanResult p = plan(in.value);
    if (const Refused *x = std::get_if<Refused>(&p)) {
        out.refused = true;
        out.why = x->why;
    } else {
        for (const PlanPackProof &k : std::get<Plan>(p).packs) {
            CHECK_EQ(w.mem.objects.erase(k.key), size_t(1));   // REMOVE the planned packs
            ++out.removed;
        }
    }
    if (!saved.empty()) w.mem.objects[bKey] = saved;   // the batch can be read again
    // A fresh computer reads everything back.
    const Witness after = witnessOf(w, "Z", true);
    const std::string note = " (seed " + std::to_string(seed) + ", kind " + std::to_string(kind) + ", " + std::to_string(out.removed) + " packs removed)";
    if (after.heads != before.heads) jdtest::fail(__FILE__, __LINE__, "the files a fresh computer reads are not the ones the drive had" + note);
    for (const auto &kv : before.versions) {
        auto it = after.versions.find(kv.first);
        if (it == after.versions.end()) jdtest::fail(__FILE__, __LINE__, "a version inside the retention is gone: " + kv.first.first + note);
        else if (it->second != kv.second) jdtest::fail(__FILE__, __LINE__, "a version inside the retention reads back differently: " + kv.first.first + note);
    }
    if (report) std::cout << "  seed " << seed << " kind " << kind << ": " << (out.refused ? std::string("refused ") + whyName(out.why) : std::to_string(out.removed) + " packs removed")
                          << ", " << before.versions.size() << " versions read back\n";
    return out;
}

}  // namespace

TEST(cleanplan_oracle_a_real_drive_reads_back_byte_for_byte_after_the_planned_packs_are_removed) {
    size_t seeds = 0, removedSome = 0, refusedByShrink = 0, refusedByDamage = 0;
    const uint64_t n = 40;
    for (uint64_t seed = 1; seed <= n; ++seed) {
        Outcome o = runSeed(seed, false);
        ++seeds;
        if (o.removed > 0) ++removedSome;
        if (seed % 5 == 1 && o.refused && o.why == Why::Unreadable) ++refusedByShrink;
        if (seed % 5 == 2 && o.refused && o.why == Why::DamagedBatch) ++refusedByDamage;
    }
    std::cout << "  oracle: " << seeds << " drives, " << removedSome << " with packs removed, " << refusedByShrink << " retired-and-shrunk refused, "
              << refusedByDamage << " damaged refused\n";
    CHECK(removedSome >= 10);          // the run really removed packs
    CHECK_EQ(refusedByShrink, n / 5);  // M1: a retired computer's batch that cannot be read now: nothing is planned
    CHECK_EQ(refusedByDamage, n / 5);
}
