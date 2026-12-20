// The writer's half of cleanup (gcguard.h): the intent body, the readers of gc/intent/ and trash/, gcBlocked(), and what a put does
// with it: the packs a put reuses pieces from are written down, looked at before the batch, and a pack a cleaner named is not named by a
// batch (its pieces are stored again). A drive with no retention policy makes no gc/ request and writes no new object.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "drivekey.h"
#include "gcguard.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"
#include "policy.h"

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

const PassphraseParams kFast{1, 8192};

DeviceId dev(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    d[15] = uint8_t(n * 5 + 1);
    return d;
}

Fingerprint name(uint8_t n) {
    Fingerprint f{};
    for (size_t i = 0; i < f.size(); ++i) f[i] = uint8_t(n + i);
    return f;
}

IntentBody sample() {
    IntentBody b;
    b.serviceTime = 1800000000;
    b.localTime = 1800000123;
    b.packs = {name(1), name(77)};
    b.proofs = {4, 9, 12345678901ULL};
    return b;
}

bool same(const IntentBody &a, const IntentBody &b) {
    return a.serviceTime == b.serviceTime && a.localTime == b.localTime && a.packs == b.packs && a.proofs == b.proofs;
}

TEST(gcguard_the_intent_body_round_trips_plain_and_sealed) {
    const IntentBody b = sample();
    const Bytes plain = encodeIntent(b, dev(1), 3, nullptr);
    auto got = decodeIntent(plain, dev(1), 3, nullptr);
    CHECK(got.ok());
    CHECK(same(got.value, b));
    CHECK(intentKey(dev(1), 3) == std::string("gc/intent/") + toHex(dev(1)) + "-00000003");
    DeviceId pd;
    uint64_t pn = 0;
    CHECK(parseIntentKey(intentKey(dev(1), 3), pd, pn) && pd == dev(1) && pn == 3);

    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    const Bytes sealed = encodeIntent(b, dev(1), 3, oc->crypto());
    CHECK(sealed != plain);
    auto open = decodeIntent(sealed, dev(1), 3, oc->crypto());
    CHECK(open.ok());
    CHECK(same(open.value, b));
    CHECK(!decodeIntent(sealed, dev(1), 4, oc->crypto()).ok());   // bound to its key
    CHECK(!decodeIntent(sealed, dev(1), 3, nullptr).ok());        // a sealed body on a plain reader
    CHECK(!decodeIntent(plain, dev(1), 3, oc->crypto()).ok());    // a plain body on an encrypted drive
    IntentBody empty;
    CHECK(decodeIntent(encodeIntent(empty, dev(2), 1, nullptr), dev(2), 1, nullptr).ok());
}

TEST(gcguard_a_damaged_or_truncated_intent_is_corrupt_never_a_crash) {
    const Bytes plain = encodeIntent(sample(), dev(1), 3, nullptr);
    for (size_t cut = 0; cut < plain.size(); ++cut) {
        auto r = decodeIntent(Bytes(plain.begin(), plain.begin() + std::ptrdiff_t(cut)), dev(1), 3, nullptr);
        CHECK(!r.ok());
        CHECK(r.status.code == Status::Corrupt);
    }
    Bytes longer = plain;
    longer.push_back(0);
    CHECK(!decodeIntent(longer, dev(1), 3, nullptr).ok());
    Bytes badMagic = plain;
    badMagic[0] ^= 1;
    CHECK(!decodeIntent(badMagic, dev(1), 3, nullptr).ok());
    Bytes hugeCount = plain;
    hugeCount[25 + 3] = 0x7f;   // a pack count far beyond the bytes
    CHECK(!decodeIntent(hugeCount, dev(1), 3, nullptr).ok());

    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    const Bytes sealed = encodeIntent(sample(), dev(1), 3, oc->crypto());
    for (size_t at : {size_t(0), sealed.size() / 2, sealed.size() - 1}) {
        Bytes d = sealed;
        d[at] ^= 0x40;
        CHECK(!decodeIntent(d, dev(1), 3, oc->crypto()).ok());
    }
    for (size_t cut : {size_t(0), size_t(5), sealed.size() - 1}) CHECK(!decodeIntent(Bytes(sealed.begin(), sealed.begin() + std::ptrdiff_t(cut)), dev(1), 3, oc->crypto()).ok());
}

TEST(gcguard_the_readers_and_the_one_predicate) {
    MemStore mem;
    const Bytes data(10, 7);
    const std::string healthy = packKeyOfName(name(10)), named = packKeyOfName(name(1)), trashed = packKeyOfName(name(20)), missing = packKeyOfName(name(30));
    for (const std::string &k : {healthy, named, trashed}) CHECK(mem.put(k, data).ok());
    CHECK(mem.put(trashKeyFor(trashed), data).ok());
    CHECK(trashKeyFor(trashed) == std::string("trash/") + trashed.substr(6));
    IntentBody b = sample();
    CHECK(mem.put(intentKey(dev(2), 1), encodeIntent(b, dev(2), 1, nullptr)).ok());
    CHECK(mem.put(intentKey(dev(2), 2), Bytes{1, 2, 3}).ok());   // damaged: names nothing, is counted
    auto all = listIntents(mem, nullptr);
    CHECK(all.ok());
    CHECK_EQ(all.value.intents.size(), size_t(1));
    CHECK_EQ(all.value.unreadable, size_t(1));
    CHECK(all.value.intents[0].device == dev(2) && all.value.intents[0].number == 1 && same(all.value.intents[0].body, b));
    auto later = listIntents(mem, nullptr, intentKey(dev(2), 1));
    CHECK(later.ok() && later.value.intents.empty() && later.value.unreadable == 1);
    auto trash = listTrash(mem);
    CHECK(trash.ok() && trash.value == std::set<std::string>{trashed});

    GcGuard g(mem, nullptr);
    CHECK(g.gcBlocked(named).ok() && g.gcBlocked(named).value);
    CHECK(g.gcBlocked(trashed).value);
    CHECK(g.gcBlocked(missing).value);   // not there
    CHECK(!g.gcBlocked(healthy).value);
    CHECK_EQ(g.unreadableIntents(), 1);
}

// ---- what a put does

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

Bytes readWholeFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void writeFile(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

// A store that remembers what was listed and written, to see that a drive with no policy never touches gc/ or trash/.
class Watching : public MemStore {
public:
    std::vector<std::string> listed, written;
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        listed.push_back(p);
        return MemStore::list(p, a, n);
    }
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override {
        listed.push_back(p);
        return MemStore::listTimed(p, a, n);
    }
    jd::Status put(const std::string &k, const jd::Bytes &d) override { written.push_back(k); return MemStore::put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { written.push_back(k); return MemStore::putIfAbsent(k, d); }
    bool touchedGc() const {
        for (const auto *v : {&listed, &written})
            for (const std::string &k : *v)
                if (k.compare(0, 3, "gc/") == 0 || k.compare(0, 6, "trash/") == 0) return true;
        return false;
    }
};

struct Rig {
    fs::path base, root, state;
    Watching mem;
    std::unique_ptr<Device> d;
    std::shared_ptr<const OwnedCrypto> crypto;
    const DriveCrypto *dc() const { return crypto ? crypto->crypto() : nullptr; }
    explicit Rig(const std::string &n, bool sealed = false) : base(fs::path(JD_TEST_TMP) / n), root(base / "folder"), state(base / "state") {
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(root);
        if (sealed) {
            KeyResult made = createEncryptedDrive(mem, "pw", kFast);
            CHECK(made.ok());
            crypto = OwnedCrypto::make(made.drive.key);
        }
        restart();
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    void restart() {
        Device::Options o;
        o.displayName = "A";
        o.reserveBytes = 1 << 20;
        o.crypto = crypto;
        d.reset(new Device(mem, root, state, o));
    }
    // The drive gets a policy shorter than Forever, and this computer reads it.
    void policy() {
        writePolicyOnly();
        CHECK(d->retention().ok());
    }
    void writePolicyOnly() { CHECK(writePolicy(mem, dc(), dev(9), 30).ok()); }
    size_t policyLists() const {
        size_t n = 0;
        for (const std::string &k : mem.listed) n += k.compare(0, 7, "policy/") == 0 ? 1 : 0;
        return n;
    }
    std::set<std::string> packs() {
        std::set<std::string> out;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 6, "packs/") == 0) out.insert(kv.first);
        return out;
    }
    std::set<Fingerprint> announced() {
        std::set<Fingerprint> out;
        JournalReader reader(mem);
        auto devs = reader.devices();
        for (const DeviceId &id : devs.value)
            for (const Batch &b : reader.readAfter(id, 0).value)
                for (const Fingerprint &p : b.packs) out.insert(p);
        return out;
    }
    size_t batches() {
        size_t n = 0;
        JournalReader reader(mem);
        for (const DeviceId &id : reader.devices().value) n += reader.readAfter(id, 0).value.size();
        return n;
    }
    uint64_t gcPendingSize() {
        std::error_code ec;
        const auto n = fs::file_size(state / "gc-pending", ec);
        return ec ? 0 : uint64_t(n);
    }
    void intentNaming(const std::string &packKey) {
        Fingerprint f;
        CHECK(packNameOfKey(packKey, f));
        IntentBody b;
        b.packs = {f};
        CHECK(mem.put(intentKey(dev(8), 1), encodeIntent(b, dev(8), 1, dc())).ok());
    }
};

// The bytes of `x` and some more (the cutter cuts the same pieces from the start).
Bytes withTail(Bytes x, uint64_t seed) {
    const Bytes t = randomBytes(seed, 600000);
    x.insert(x.end(), t.begin(), t.end());
    return x;
}

// A file synced, then a second file with the same bytes: its pieces are reused from the announced pack.
TEST(gcguard_a_reused_piece_of_a_named_pack_is_stored_again_and_no_batch_names_the_old_pack) {
    Rig r("gcguard_before_check");
    const Bytes x = randomBytes(1, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    const std::set<std::string> before = r.packs();
    CHECK_EQ(before.size(), size_t(1));
    const std::string old = *before.begin();
    r.intentNaming(old);
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 11));   // the same pieces and a tail: stored again, the pack has another name
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));   // the before-check hit: nothing is journaled
    CHECK(p.value.skipped >= 1);
    CHECK_EQ(r.batches(), batchesBefore);
    CHECK_EQ(r.packs().size(), size_t(2));           // (the tail was stored before the check: it waits, unannounced)
    p = r.d->publish();                              // the next walk stores the pieces in a new pack and announces it
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(r.packs().size(), size_t(3));           // the pieces of the named pack are in a pack of their own now
    for (const std::string &k : r.packs()) {
        Fingerprint n;
        CHECK(packNameOfKey(k, n));
        CHECK(r.announced().count(n) == 1);          // every pack is announced, the new ones by the batch that went out
    }
    CHECK_EQ(r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));   // the flag, no pack left to look at
}

TEST(gcguard_the_file_changed_after_a_hit_writes_the_new_bytes_and_never_the_old_pack) {
    Rig r("gcguard_changed");
    const Bytes x = randomBytes(2, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    const std::string old = *r.packs().begin();
    r.intentNaming(old);
    writeFile(r.root / "y.bin", withTail(x, 12));
    const size_t batchesBefore = r.batches();
    CHECK_EQ(r.d->publish().value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
    writeFile(r.root / "y.bin", randomBytes(3, 900000));   // the file changed meanwhile
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(r.packs().size(), size_t(3));
}

TEST(gcguard_a_pack_not_named_and_present_is_reused_as_before) {
    Rig r("gcguard_clear");
    const Bytes x = randomBytes(4, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    writeFile(r.root / "y.bin", x);
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(r.packs().size(), size_t(1));   // nothing stored again
    CHECK_EQ(r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));
}

TEST(gcguard_gc_pending_is_written_before_the_batch_and_redone_at_open_after_a_kill) {
    Rig r("gcguard_kill");
    const Bytes x = randomBytes(5, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    const std::string old = *r.packs().begin();
    writeFile(r.root / "y.bin", x);
    r.d->hooks.stopBeforeCacheWrite = [] { return true; };
    CHECK(!r.d->publish().ok());   // killed after the batch, before the cache
    CHECK_EQ(r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32 + 32));   // the flag and the pack, on disk
    r.intentNaming(old);           // a cleaner names the pack while this computer is down
    r.restart();
    CHECK(r.d->open().ok());
    CHECK_EQ(r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));        // the guard ran at open: the named pack was dealt with
}

TEST(gcguard_open_drops_an_unannounced_pack_that_is_gone_and_stores_its_pieces_again) {
    Rig r("gcguard_open_gone");
    const Bytes x = randomBytes(6, 3000000);
    writeFile(r.root / "x.bin", x);
    r.d->hooks.stopAfterPacks = [] { return true; };
    CHECK(!r.d->publish().ok());   // the pack is put, no batch announces it
    const std::set<std::string> first = r.packs();
    CHECK_EQ(first.size(), size_t(1));
    CHECK(r.mem.remove(*first.begin()).ok());   // it is gone from the bucket
    CHECK(r.packs().empty());
    r.restart();
    CHECK(r.d->open().ok());
    std::error_code ec;
    CHECK_EQ(fs::file_size(r.state / "unannounced", ec), uintmax_t(8 + 8 + 32));   // the name is dropped
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    // The same bytes make the same pack: it is put again, and only then announced.
    CHECK(r.packs() == first);
    Fingerprint name;
    CHECK(packNameOfKey(*first.begin(), name));
    CHECK(r.announced().count(name) == 1);
}

TEST(gcguard_a_drive_with_no_policy_lists_no_gc_or_trash_and_writes_no_new_object) {
    Rig r("gcguard_off");
    const Bytes x = randomBytes(7, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    writeFile(r.root / "y.bin", x);   // reuses the announced pack
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    r.restart();
    CHECK(r.d->sync().ok());
    CHECK(!r.mem.touchedGc());
    CHECK_EQ(r.gcPendingSize(), uint64_t(0));
    for (const auto &kv : r.mem.objects) CHECK(kv.first.compare(0, 3, "gc/") != 0);
}


// ---- the policy is seen without the retention page

// A drive whose policy another computer wrote, and a computer that never calls retention(): open() reads policy/ once, so it guards.
TEST(gcguard_a_computer_that_never_opens_the_retention_page_still_guards_a_reuse) {
    Rig r("gcguard_policy_seen");
    const Bytes x = randomBytes(21, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.writePolicyOnly();   // another computer's policy; this one is restarted and never asks
    r.restart();
    const size_t before = r.policyLists();
    CHECK(r.d->open().ok());
    CHECK_EQ(r.policyLists(), before + 2);   // one read of policy/ at open (a listing is two calls: the page, then the empty end)
    r.intentNaming(*r.packs().begin());
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 22));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));   // the before-check hit
    CHECK_EQ(r.batches(), batchesBefore);
    CHECK_EQ(r.policyLists(), before + 2);           // and no other read of policy/
}

// The runner's call: the read made at open counts, a fresh read costs nothing, a read older than 6 hours is made again.
TEST(gcguard_the_runners_refresh_reads_the_policy_only_when_the_last_read_is_old) {
    Rig r("gcguard_refresh");
    const Bytes x = randomBytes(23, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());           // (no policy: nothing guards)
    r.restart();
    CHECK(r.d->open().ok());
    const int64_t hour = 3600 * 1000, six = 6 * hour;
    r.writePolicyOnly();                  // written by another computer after this one opened
    const size_t lists = r.policyLists();
    CHECK(r.d->refreshPolicy(1000, six).ok());                // takes the time of the read at open
    CHECK(r.d->refreshPolicy(1000 + 5 * hour, six).ok());
    CHECK(r.d->refreshPolicy(1000 + six, six).ok());          // (not more than 6 hours old)
    CHECK_EQ(r.policyLists(), lists);
    r.intentNaming(*r.packs().begin());
    writeFile(r.root / "y.bin", withTail(x, 24));
    CHECK_EQ(r.d->publish().value.batchesWritten, uint64_t(1));   // not guarding yet: the batch names the old pack
    Rig q("gcguard_refresh2");
    writeFile(q.root / "x.bin", x);
    CHECK(q.d->publish().ok());
    q.restart();
    CHECK(q.d->open().ok());
    CHECK(q.d->refreshPolicy(1000, six).ok());
    q.writePolicyOnly();
    const size_t qLists = q.policyLists();
    CHECK(q.d->refreshPolicy(1000 + six + 1, six).ok());
    CHECK_EQ(q.policyLists(), qLists + 2);
    CHECK(q.d->refreshPolicy(1000 + six + 2, six).ok());      // fresh again
    CHECK_EQ(q.policyLists(), qLists + 2);
    q.intentNaming(*q.packs().begin());
    writeFile(q.root / "y.bin", withTail(x, 25));
    CHECK_EQ(q.d->publish().value.batchesWritten, uint64_t(0));
}

// ---- trash/

TEST(gcguard_a_pack_in_trash_blocks_a_reuse) {
    Rig r("gcguard_trash");
    const Bytes x = randomBytes(26, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    const std::string old = *r.packs().begin();
    CHECK(r.mem.put(trashKeyFor(old), r.mem.objects[old]).ok());   // a mover copied it; no intent is needed
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 27));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
    p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK(r.packs().size() >= 3);
}

// ---- a re-store never writes to a blocked key

// A file with no tail: the pieces stored again are the same pieces in the same order, and a pack is named by its bytes.
void sameNameCase(const char *dir, bool sealed, bool trash) {
    Rig r(dir, sealed);
    const Bytes x = randomBytes(28, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    CHECK_EQ(r.packs().size(), size_t(1));
    const std::string old = *r.packs().begin();
    const Bytes oldBytes = r.mem.objects[old];
    if (trash) CHECK(r.mem.put(trashKeyFor(old), oldBytes).ok());
    else r.intentNaming(old);
    const size_t putsBefore = std::count(r.mem.written.begin(), r.mem.written.end(), old);
    writeFile(r.root / "y.bin", x);
    CHECK_EQ(r.d->publish().value.batchesWritten, uint64_t(0));   // the hit
    auto p = r.d->publish();                                       // the pieces are stored again
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(r.packs().size(), size_t(2));                         // a new pack, not the old one again
    CHECK(r.mem.objects[old] == oldBytes);
    CHECK_EQ(size_t(std::count(r.mem.written.begin(), r.mem.written.end(), old)), putsBefore);
    GcGuard g(r.mem, r.dc());
    for (const std::string &k : r.packs()) {
        if (k == old) continue;
        Fingerprint n;
        CHECK(packNameOfKey(k, n));
        if (!sealed) CHECK(r.announced().count(n) == 1);   // (the plain reader cannot open sealed batches)
        CHECK(k != old);
    }
    // The drive reads back: the new pack serves the pieces of y.bin.
    r.restart();
    CHECK(r.d->sync().ok());
    CHECK(readWholeFile(r.root / "y.bin") == x);
    // And a second round: the new pack is named too, the pieces are stored a third time, under a name that is neither.
    std::string second;
    for (const std::string &k : r.packs()) if (k != old) second = k;
    const Bytes secondBytes = r.mem.objects[second];
    if (trash) CHECK(r.mem.put(trashKeyFor(second), secondBytes).ok());
    else {
        Fingerprint f1, f2;
        CHECK(packNameOfKey(old, f1) && packNameOfKey(second, f2));
        IntentBody b;
        b.packs = {f1, f2};
        CHECK(r.mem.put(intentKey(dev(8), 2), encodeIntent(b, dev(8), 2, r.dc())).ok());
    }
    writeFile(r.root / "z.bin", x);
    CHECK_EQ(r.d->publish().value.batchesWritten, uint64_t(0));
    CHECK(r.d->publish().ok());
    CHECK_EQ(r.packs().size(), size_t(3));
    CHECK(r.mem.objects[second] == secondBytes);
    CHECK(r.mem.objects[old] == oldBytes);
}

TEST(gcguard_a_restore_of_pieces_never_writes_to_a_key_an_intent_names_plain) { sameNameCase("gcguard_same_plain", false, false); }
TEST(gcguard_a_restore_of_pieces_never_writes_to_a_key_an_intent_names_sealed) { sameNameCase("gcguard_same_sealed", true, false); }
TEST(gcguard_a_restore_of_pieces_never_writes_to_a_key_in_trash_plain) { sameNameCase("gcguard_same_trash", false, true); }

}  // namespace
