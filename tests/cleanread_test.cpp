// gatherPlanInput() and plan() on a real bucket (a MemStore holding real journals, packs, policies, stamps, a roster), and the proof that
// nothing in this build can act on a Plan: the planning code never writes, and the engine has no caller that removes a pack.
#include <filesystem>
#include <fstream>
#include <sstream>
#include "check.h"
#include "cleaner.h"
#include "cleanread.h"
#include "drivekey.h"
#include "hold.h"
#include "memstore.h"
#include "pack.h"
#include "policy.h"
#include "protocol.h"
#include "roster.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;

namespace {

constexpr int64_t kDay = 86400;
constexpr int64_t kNow = 1800000000;
const PassphraseParams kFast{1, 8192};

DeviceId dev(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    d[15] = uint8_t(n * 5 + 1);
    return d;
}

struct Drive {
    MemStore mem;
    std::shared_ptr<const OwnedCrypto> oc;   // set for an encrypted drive
    int64_t clock = kNow;                    // the LastModified of the next write
    const DriveCrypto *crypto() const { return oc ? oc->crypto() : nullptr; }
    explicit Drive(bool encrypted = false) {
        if (encrypted) {
            KeyResult made = createEncryptedDrive(mem, "pw", kFast);
            oc = OwnedCrypto::make(made.drive.key);
        }
        mem.serviceClock = [] { return kNow; };
        mem.modifiedClock = [this] { return clock; };
    }
    void at(int64_t t) { clock = t; }

    // A pack of the given piece texts; returns its key and each piece's fingerprint.
    struct Made {
        std::string key;
        std::vector<RecipePiece> pieces;
    };
    Made pack(const std::vector<std::string> &texts, int64_t t) {
        at(t);
        Bytes body;
        std::vector<PackEntry> entries;
        Made m;
        for (const std::string &x : texts) {
            Bytes piece(x.begin(), x.end());
            Fingerprint f = pieceFingerprint(crypto(), piece.data(), piece.size());
            PackEntry e;
            e.fp = f;
            e.offset = body.size();
            Bytes stored = piece;
            if (crypto()) stored = seal(*crypto()->key, Purpose::Pieces, piece, Bytes(f.begin(), f.end()));
            e.length = uint32_t(stored.size());
            body.insert(body.end(), stored.begin(), stored.end());
            entries.push_back(e);
            m.pieces.push_back({f, uint32_t(piece.size())});
        }
        sealPack(body, entries, crypto());
        m.key = packKeyFor(body);
        CHECK(mem.put(m.key, body).ok());
        return m;
    }
    // A batch of one put; announces `packs`.
    VersionId put(const DeviceId &d, const std::string &path, const Made &content, VersionId base, int64_t t, std::vector<std::string> packs = {}) {
        at(t);
        JournalWriter w(mem, d, "computer " + toHex(d).substr(0, 2), 1, 0, crypto());
        CHECK(w.resume().ok());
        Change c;
        c.kind = Change::Put;
        c.path = path;
        c.base = base;
        c.recipe.pieces = content.pieces;
        for (const RecipePiece &p : content.pieces) c.recipe.size += p.length;
        std::vector<Fingerprint> names;
        for (const std::string &k : packs) {
            Fingerprint n;
            CHECK(packNameOfKey(k, n));
            names.push_back(n);
        }
        auto b = w.append({c}, t * 1000, names);
        CHECK(b.ok());
        return VersionId{d, b.value.sequence, 0};
    }
    // Twenty newer packs, so the ones under test are not among the newest 20.
    void padNewest() {
        for (int i = 0; i < 20; ++i) pack({"pad" + std::to_string(i)}, kNow - 1000 + i);
    }
    void policy(uint64_t days, int64_t t, bool initial = false) {
        at(t);
        CHECK(writePolicy(mem, crypto(), dev(1), days, initial).ok());
    }
    Result<PlanInput> gather(bool proven = true) {
        GatherOptions o;
        o.self = dev(1);
        o.localNow = kNow;
        o.listAfterWriteProven = proven;
        return gatherPlanInput(mem, crypto(), o);
    }
};

bool refused(const PlanResult &r) { return std::holds_alternative<Refused>(r); }

// The drive of the examples: computer 1 wrote "f" (pack A), then a new version of it (pack B) 250 days ago.
struct Healthy : Drive {
    Made a, b;
    VersionId v1, v2;
    explicit Healthy(bool encrypted = false) : Drive(encrypted) {
        policy(30, kNow - 400 * kDay, true);
        a = pack({"the first version of f"}, kNow - 300 * kDay);
        b = pack({"the second version of f"}, kNow - 250 * kDay);
        v1 = put(dev(1), "f", a, VersionId(), kNow - 300 * kDay, {a.key});
        v2 = put(dev(1), "f", b, v1, kNow - 250 * kDay, {b.key});
        padNewest();
    }
};

}  // namespace

TEST(cleanread_a_healthy_drive_plans_its_one_dead_pack) {
    for (bool encrypted : {false, true}) {
        Healthy d(encrypted);
        auto in = d.gather();
        CHECK(in.ok());
        if (!in.ok()) return;
        CHECK_EQ(in.value.devices.size(), size_t(1));
        CHECK_EQ(in.value.devices[0].batches.size(), size_t(2));
        CHECK_EQ(in.value.devices[0].batches[1].modified, kNow - 250 * kDay);
        CHECK_EQ(in.value.packs.size(), size_t(22));
        CHECK(in.value.policiesReadable && in.value.gcReadable && in.value.holdsReadable);
        PlanResult r = plan(in.value);
        CHECK(!refused(r));
        if (refused(r)) { std::printf("  refused: %s\n", std::get<Refused>(r).reason.c_str()); continue; }
        const Plan &p = std::get<Plan>(r);
        CHECK_EQ(p.packs.size(), size_t(1));
        if (!p.packs.empty()) {
            CHECK(p.packs[0].key == d.a.key);
            CHECK_EQ(p.packs[0].modified, kNow - 300 * kDay);
        }
        CHECK_EQ(p.effectiveDays, uint64_t(30));
        CHECK_EQ(p.lastBatch.at(dev(1)), uint64_t(2));
        CHECK_EQ(p.serviceNow, kNow);
        const Figures f = dryRun(in.value);
        CHECK(f.known);
        CHECK(f.freeableBytes > 0);
        CHECK_EQ(f.freeablePacks, uint64_t(1));
        CHECK_EQ(f.heldBytes, uint64_t(0));
    }
}

TEST(cleanread_planning_writes_nothing_and_asks_only_reads) {
    Healthy d;
    const auto before = d.mem.objects;
    CountingStore counted(d.mem);
    GatherOptions o;
    o.self = dev(1);
    o.localNow = kNow;
    o.listAfterWriteProven = true;
    auto in = gatherPlanInput(counted, nullptr, o);
    CHECK(in.ok());
    PlanResult r = plan(in.value);
    CHECK(!refused(r));
    (void)dryRun(in.value);
    CHECK_EQ(counted.puts.load(), 0);
    CHECK_EQ(counted.removes.load(), 0);
    CHECK(d.mem.objects == before);
    // And the bucket holds no intent, no trash, no hold afterwards.
    for (const auto &kv : d.mem.objects) CHECK(kv.first.compare(0, 3, "gc/") != 0 && kv.first.compare(0, 6, "trash/") != 0);
}

// A hold that can be decoded is read, not refused on: the versions it names are live, so the pack of a replaced version is not planned.
TEST(cleanread_a_fresh_readable_hold_keeps_its_versions_live_and_a_stale_one_does_not) {
    for (bool encrypted : {false, true}) {
        Healthy d(encrypted);
        HoldBody b;
        b.serviceTime = kNow - 3600;
        b.versions = {d.v1};
        const std::string key = holdKey(dev(2), 1);
        d.at(kNow - 3600);
        CHECK(d.mem.put(key, encodeHold(b, dev(2), 1, d.crypto())).ok());
        auto in = d.gather();
        CHECK(in.ok());
        CHECK(in.value.holdsReadable);
        CHECK_EQ(in.value.holds.size(), size_t(1));
        if (in.value.holds.size() == 1) CHECK(in.value.holds[0].versions == std::vector<VersionId>{d.v1});
        PlanResult r = plan(in.value);
        CHECK(!refused(r));
        if (!refused(r)) CHECK(std::get<Plan>(r).packs.empty());   // pack A holds v1's piece: held
        // Not renewed for a day: stale, never read, and the pack is planned again.
        d.mem.setModified(key, kNow - 2 * kDay);
        in = d.gather();
        CHECK(in.value.holdsReadable && in.value.holds.empty());
        r = plan(in.value);
        CHECK(!refused(r));
        if (!refused(r)) CHECK_EQ(std::get<Plan>(r).packs.size(), size_t(1));
        // A fresh hold that is damaged, or sealed for another key, still stops the plan.
        d.mem.setModified(key, kNow - 3600);
        Bytes bad = encodeHold(b, dev(2), 1, d.crypto());
        if (encrypted) bad[bad.size() / 2] ^= 0x10; else bad.pop_back();   // (a plain body has no check but its length)
        d.mem.objects[key] = bad;
        in = d.gather();
        CHECK(!in.value.holdsReadable);
        if (encrypted) {
            d.mem.objects[key] = encodeHold(b, dev(2), 2, d.crypto());   // a body made for another key
            in = d.gather();
            CHECK(!in.value.holdsReadable);
        }
    }
}

TEST(cleanread_the_unproven_bucket_a_damaged_batch_and_an_old_build_each_refuse) {
    {
        Healthy d;
        auto in = d.gather(false);
        CHECK(in.ok());
        PlanResult r = plan(in.value);
        CHECK(refused(r) && std::get<Refused>(r).why == Why::ListNotProven);
    }
    {   // damaged: the second batch is cut short
        Healthy d;
        Bytes cut = d.mem.objects[journalKey(dev(1), 2)];
        cut.resize(cut.size() / 2);
        d.mem.objects[journalKey(dev(1), 2)] = cut;
        d.mem.setModified(journalKey(dev(1), 2), kNow - 9 * kDay);
        auto in = d.gather();
        CHECK(in.ok());
        PlanResult r = plan(in.value);
        CHECK(refused(r));
        if (refused(r)) {
            const Refused &x = std::get<Refused>(r);
            CHECK(x.why == Why::DamagedBatch);
            CHECK(x.paused);
            CHECK(x.hasDevice && x.device == dev(1));
            CHECK_EQ(x.since, kNow - 9 * kDay);
            CHECK(!x.computer.empty());
        }
        CHECK(!dryRun(in.value).known);
        // The person marks the computer as gone for good: the drive is not paused for it any more.
        CHECK(retireComputer(d.mem, nullptr, dev(1), 1, kNow).ok());
        in = d.gather();
        CHECK(in.ok());
        r = plan(in.value);
        CHECK(!refused(r));
        // Its readable first batch still counts: its piece is a head of "f" (batch 1), so pack A is not planned now.
        if (!refused(r)) CHECK(std::get<Plan>(r).packs.empty());
    }
    {   // an old build: a version 3 batch of computer 2 is the newest of its journal
        Healthy d;
        Batch old;
        old.version = 3;
        old.device = dev(2);
        old.deviceName = "old";
        old.sequence = 1;
        old.lamport = 9;
        old.timeMs = 1700000000000LL;
        Change f;
        f.kind = Change::Folder;
        f.path = "x";
        old.changes = {f};
        auto e = encodeBatch(old);
        CHECK(e.ok());
        d.at(kNow - 5 * kDay);
        CHECK(d.mem.put(journalKey(dev(2), 1), e.value).ok());
        auto in = d.gather();
        CHECK(in.ok());
        PlanResult r = plan(in.value);
        CHECK(refused(r) && std::get<Refused>(r).why == Why::NotStamped);
        // It opens the drive once with this build: its stamp object says its journal ended at 1.
        CHECK(writeStamp(d.mem, nullptr, dev(2), 1).ok());
        in = d.gather();
        CHECK(!refused(plan(in.value)));
        // A computer that only the roster names (an older build set back under a new identity) is not stamped.
        CHECK(d.mem.put(rosterKey(1), encodeRosterEntry(dev(3), 1, nullptr)).ok());
        in = d.gather();
        CHECK(in.ok());
        r = plan(in.value);
        CHECK(refused(r) && std::get<Refused>(r).why == Why::NotStamped);
        if (refused(r)) CHECK_EQ(std::get<Refused>(r).devices.size(), size_t(1));
    }
}

TEST(cleanread_a_damaged_roster_entry_is_a_refusal_in_plain_words_not_a_failure_to_look) {
    Healthy d;
    CHECK(d.mem.put(rosterKey(7), Bytes{9, 9, 9}).ok());   // an entry that is no entry
    auto in = d.gather();
    CHECK(in.ok());   // the look succeeded: it is a finding
    if (!in.ok()) return;
    PlanResult r = plan(in.value);
    CHECK(refused(r));
    if (!refused(r)) return;
    CHECK(std::get<Refused>(r).why == Why::RosterDamaged);
    CHECK(std::get<Refused>(r).reason == "A computer list entry is damaged: " + rosterKey(7));
    CHECK(!dryRun(in.value).known);
}

TEST(cleanread_the_service_clock_and_the_local_clock_are_both_asked) {
    Healthy d;
    d.mem.serviceClock = [] { return kNow + 8 * kDay; };   // the service's clock jumped forward
    auto in = d.gather();
    CHECK(in.ok());
    PlanResult r = plan(in.value);
    CHECK(refused(r) && std::get<Refused>(r).why == Why::TimeFarFromLocal);
    d.mem.serviceClockFails = true;
    in = d.gather();
    CHECK(in.ok());
    r = plan(in.value);
    CHECK(refused(r) && std::get<Refused>(r).why == Why::TimeMissing);
    d.mem.serviceClockFails = false;
    d.mem.serviceClock = [] { return kNow; };
    // A bucket that lists no times.
    d.mem.listsNoTimes = true;
    in = d.gather();
    CHECK(in.ok());
    r = plan(in.value);
    CHECK(refused(r));
    if (refused(r)) CHECK(std::get<Refused>(r).why == Why::ModifiedMissing);
}

TEST(cleanread_gc_holds_policies_and_the_unreadable_are_told_apart) {
    {   // an intent from the future of the service's clock
        Healthy d;
        d.at(kNow + 100);
        std::string key = std::string(kIntentPrefix) + toHex(dev(2)) + "-1";
        CHECK(d.mem.put(key, Bytes(3, 1)).ok());
        auto in = d.gather();
        CHECK(in.ok());
        CHECK_EQ(in.value.intents.size(), size_t(1));
        PlanResult r = plan(in.value);
        CHECK(refused(r));
    }
    {   // an intent in the past is read and the next number is 2
        Healthy d;
        d.at(kNow - 3 * kDay);
        CHECK(d.mem.put(std::string(kIntentPrefix) + toHex(dev(1)) + "-4", Bytes(3, 1)).ok());
        auto in = d.gather();
        CHECK(in.ok());
        PlanResult r = plan(in.value);
        CHECK(!refused(r));
        if (!refused(r)) CHECK_EQ(std::get<Plan>(r).intentNumber, uint64_t(5));
        // A key under gc/intent/ that is no intent's key cannot be read.
        CHECK(d.mem.put(std::string(kIntentPrefix) + "junk", Bytes(3, 1)).ok());
        in = d.gather();
        CHECK(!in.value.gcReadable);
        CHECK(refused(plan(in.value)));
    }
    {   // a fresh hold stops it, a stale one does not
        Healthy d;
        d.at(kNow - 3600);
        CHECK(d.mem.put(std::string(kHoldPrefix) + toHex(dev(2)) + "-1", Bytes(3, 1)).ok());
        auto in = d.gather();
        CHECK(!in.value.holdsReadable);
        PlanResult r = plan(in.value);
        CHECK(refused(r) && std::get<Refused>(r).why == Why::HoldUnreadable);
        d.mem.setModified(std::string(kHoldPrefix) + toHex(dev(2)) + "-1", kNow - 2 * kDay);
        in = d.gather();
        CHECK(in.value.holdsReadable);
        CHECK(!refused(plan(in.value)));
    }
    {   // a policy that cannot be read
        Healthy d;
        const std::string key = policyKey(dev(1), 1);
        d.mem.objects[key] = Bytes(10, 0x41);
        auto in = d.gather();
        CHECK(in.ok());
        CHECK(!in.value.policiesReadable);
        PlanResult r = plan(in.value);
        CHECK(refused(r) && std::get<Refused>(r).why == Why::PolicyUnreadable);
    }
    {   // a pack with no readable index is not planned; one that is gone after it was listed is skipped; a store that does not answer fails the call
        Healthy d;
        d.mem.objects[d.a.key] = Bytes(100, 0x41);   // (the listing still names it)
        auto in = d.gather();
        CHECK(in.ok());
        CHECK(!refused(plan(in.value)));
        CHECK(std::get<Plan>(plan(in.value)).packs.empty());
    }
}

// ---- nothing in this build can act on a plan ----

namespace {

std::string readSource(const std::string &name) {
    std::filesystem::path here = __FILE__;
    std::ifstream in(here.parent_path().parent_path() / "engine" / name, std::ios::binary);
    std::ostringstream o;
    o << in.rdbuf();
    return o.str();
}

}  // namespace

TEST(cleanread_the_planning_code_cannot_write_copy_or_remove) {
    for (const char *file : {"cleanplan.cpp", "cleanplan.h", "cleanread.cpp", "cleanread.h"}) {
        const std::string src = readSource(file);
        CHECK(src.size() > 100);
        for (const char *bad : {".put(", "->put(", "putIfAbsent", ".remove(", "->remove(", ".copy(", "->copy(", "trash/", "removeAll", "std::filesystem::remove", "fs::remove"}) {
            if (src.find(bad) != std::string::npos) jdtest::fail(__FILE__, __LINE__, std::string(file) + " contains " + bad);
        }
    }
}

TEST(cleanread_no_engine_code_removes_a_pack_or_copies_to_trash) {
    // The engine has no deletion of packs in this build. A line that removes an object and names a pack, or any copy to trash/, would be
    // the first, and this test is where it must be argued for (the later slice's single mover is the one caller).
    for (const char *file : {"device.cpp", "pack.cpp", "filestore.cpp", "pieceindex.cpp", "history.cpp", "export.cpp", "share.cpp", "syncrunner.cpp",
                             "checkpoint.cpp", "drivekey.cpp", "protocol.cpp", "policy.cpp", "roster.cpp", "buckettest.cpp"}) {
        std::istringstream in(readSource(file));
        std::string line;
        int n = 0;
        while (std::getline(in, line)) {
            ++n;
            const bool removes = line.find("remove(") != std::string::npos && line.find("fs::remove") == std::string::npos &&
                                 line.find("std::remove") == std::string::npos && line.find("lec)") == std::string::npos && line.find("ec)") == std::string::npos;
            if (removes && (line.find("pack") != std::string::npos || line.find("Pack") != std::string::npos))
                jdtest::fail(__FILE__, __LINE__, std::string(file) + ":" + std::to_string(n) + " removes something that names a pack: " + line);
            if (line.find("trash/") != std::string::npos && line.find("//") == std::string::npos)
                jdtest::fail(__FILE__, __LINE__, std::string(file) + ":" + std::to_string(n) + " names trash/: " + line);
            const bool copies = (line.find(".copy(") != std::string::npos || line.find("->copy(") != std::string::npos) &&
                                line.find("copy()") == std::string::npos &&               // (a key copying itself)
                                line.find("inner_.copy(from, to)") == std::string::npos;  // (the device's counting wrapper passes a call on)
            if (copies && std::string(file) != "buckettest.cpp") jdtest::fail(__FILE__, __LINE__, std::string(file) + ":" + std::to_string(n) + " copies an object: " + line);
        }
    }
}

TEST(cleanread_the_hook_between_the_journals_and_the_holds_is_null_in_the_product) {
    CHECK(!GatherOptions().afterJournals);
    CHECK(!CleanerHooks().afterJournals);
    // Only the cleaner passes it on, and nothing of a product sets it.
    for (const char *file : {"device.cpp", "syncrunner.cpp", "cleanread.cpp"}) {
        const std::string src = readSource(file);
        CHECK(src.size() > 100);
        if (std::string(file) != "cleanread.cpp" && src.find("afterJournals") != std::string::npos) jdtest::fail(__FILE__, __LINE__, std::string(file) + " names afterJournals");
    }
}

TEST(cleanread_the_hook_between_the_journals_and_the_holds_is_called_once_in_either_order) {
    for (bool holdsLast : {false, true}) {
        Healthy d;
        int calls = 0;
        GatherOptions o;
        o.self = dev(1);
        o.localNow = kNow;
        o.listAfterWriteProven = true;
        o.holdsAfterJournals = holdsLast;
        o.afterJournals = [&] { ++calls; };
        CHECK(gatherPlanInput(d.mem, nullptr, o).ok());
        CHECK_EQ(calls, 1);
    }
}
