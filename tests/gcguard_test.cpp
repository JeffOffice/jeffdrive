// The writer's half of cleanup (gcguard.h): the intent body, the readers of gc/intent/ and trash/, gcBlocked(), and what a put does
// with it: the packs a put reuses pieces from are written down, looked at before the batch, and a pack a cleaner named is not named by a
// batch (its pieces are stored again). A drive with no retention policy makes no gc/ request and writes no new object.
#include <algorithm>
#include <filesystem>
#include <functional>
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
namespace {
const char kGcPendMagicForTest[8] = {'J', 'D', 'G', 'C', 'P', 'N', 0x01, '\n'};
}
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
    b.effectiveDays = 30;
    b.packs = {IntentPack(name(1), 1700000001, 4096), IntentPack(name(77), 1700000002, 77)};
    b.proofs = {{dev(1), 4}, {dev(2), 9}, {dev(3), 12345678901ULL}};
    return b;
}

bool same(const IntentBody &a, const IntentBody &b) {
    return a.serviceTime == b.serviceTime && a.localTime == b.localTime && a.effectiveDays == b.effectiveDays && a.packs == b.packs && a.proofs == b.proofs;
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
    hugeCount[33 + 3] = 0x7f;   // a pack count far beyond the bytes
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
    {
        GcGuard clean(mem, nullptr);
        CHECK(clean.gcBlocked(named).ok() && clean.gcBlocked(named).value);
        CHECK(clean.gcBlocked(trashed).value);
        CHECK(clean.gcBlocked(missing).value);   // not there
        CHECK(!clean.gcBlocked(healthy).value);
        CHECK_EQ(clean.unreadableIntents(), 0);
    }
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

    // An intent that cannot be read may name anything: every pack counts as blocked (R3); a new pack's name is still free.
    GcGuard g(mem, nullptr);
    CHECK(g.gcBlocked(healthy).ok() && g.gcBlocked(healthy).value);
    CHECK_EQ(g.unreadableIntents(), 1);
    CHECK(g.nameBlocked(named).value && !g.nameBlocked(healthy).value);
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
    bool refusePolicyList = false;   // listing policy/ fails
    bool refuseIntentList = false;   // listing gc/intent/ fails with a code that is not transient
    int svcCalls = 0;                // serviceTime() calls since armed (see armService)
    int svcJumpAt = 0;               // from this call on (1-based; 0: never) the service's time is `svcJump` seconds later, and onJump runs once
    int64_t svcJump = 0;
    bool failPackPuts = false;       // a put of a pack fails
    bool svcFail = false;            // serviceTime() answers an error
    int intentLists = 0;             // lists of gc/intent/
    std::function<void()> onJump;
    void armService(int at, int64_t jump, std::function<void()> then) { svcCalls = 0; svcJumpAt = at; svcJump = jump; onJump = std::move(then); }
    jd::Result<int64_t> serviceTime() override {
        ++svcCalls;
        jd::Result<int64_t> r;
        if (svcFail) {
            r.status = jd::Status::error(jd::Status::Unavailable, "no service time (test)");
            return r;
        }
        r.value = 1800000000;
        if (svcJumpAt > 0 && svcCalls >= svcJumpAt) {
            r.value += svcJump;
            if (svcCalls == svcJumpAt && onJump) onJump();
        }
        return r;
    }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        listed.push_back(p);
        if (p.compare(0, 10, "gc/intent/") == 0) ++intentLists;
        if (refusePolicyList && p.compare(0, 7, "policy/") == 0) {
            jd::Result<std::vector<std::string>> r;
            r.status = jd::Status::error(jd::Status::Unavailable, "no policy list (test)");
            return r;
        }
        if (refuseIntentList && p.compare(0, 10, "gc/intent/") == 0) {
            jd::Result<std::vector<std::string>> r;
            r.status = jd::Status::error(jd::Status::AccessRefused, "refused (test)");
            return r;
        }
        return MemStore::list(p, a, n);
    }
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override {
        listed.push_back(p);
        if (refusePolicyList && p.compare(0, 7, "policy/") == 0) {
            jd::Result<std::vector<jd::ListedObject>> r;
            r.status = jd::Status::error(jd::Status::Unavailable, "no policy list (test)");
            return r;
        }
        if (p.compare(0, 10, "gc/intent/") == 0) {   // (the intent readers list with times)
            ++intentLists;
            if (refuseIntentList) {
                jd::Result<std::vector<jd::ListedObject>> r;
                r.status = jd::Status::error(jd::Status::AccessRefused, "refused (test)");
                return r;
            }
        }
        return MemStore::listTimed(p, a, n);
    }
    jd::Status put(const std::string &k, const jd::Bytes &d) override {
        if (failPackPuts && k.compare(0, 6, "packs/") == 0) return jd::Status::error(jd::Status::IoError, "put refused (test)");
        written.push_back(k);
        return MemStore::put(k, d);
    }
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
    int64_t mono = 0;       // this computer's monotonic clock for the gap rule (ms)
    size_t perBatch = 0;    // changes per batch (0: the default)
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
        if (perBatch > 0) o.changesPerBatch = perBatch;
        d.reset(new Device(mem, root, state, o));
        d->hooks.monotonicMs = [this]() { return mono; };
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
    CHECK_EQ(r.packs().size(), size_t(4));           // the pieces of the named pack are in a pack of their own now, and the one piece no file stored again (x's last) is healed into another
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
    CHECK_EQ(r.packs().size(), size_t(4));           // (as above: every indexed piece of the held pack is healed)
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
    for (const std::string &k : r.packs()) {
        Fingerprint n;
        CHECK(packNameOfKey(k, n));
        if (k == old) {
            CHECK(r.mem.objects[k] == oldBytes);
            continue;
        }
        if (!sealed) CHECK(r.announced().count(n) == 1);   // (the plain reader cannot open sealed batches)
        CHECK(r.mem.objects[k] != oldBytes);               // the new pack is not the old bytes under another name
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

// ---- the guard's gaps (second review: R1, R2, R3, R7)

TEST(gcguard_an_intent_that_cannot_be_read_blocks_every_reuse) {
    Rig r("gcguard_unreadable");
    const Bytes x = randomBytes(31, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    CHECK(r.mem.put(intentKey(dev(8), 1), Bytes{1, 2, 3}).ok());   // names nothing it can say
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 32));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
}

TEST(gcguard_a_gc_intent_list_that_is_refused_blocks_every_reuse) {
    Rig r("gcguard_list_refused");
    const Bytes x = randomBytes(33, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    r.mem.refuseIntentList = true;
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 34));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
}

Bytes withSum(Bytes body) {
    const Fingerprint f = fingerprint(body.data(), body.size());
    body.insert(body.end(), f.begin(), f.end());
    return body;
}
Bytes u64le(uint64_t v) {
    Bytes b(8);
    for (size_t i = 0; i < 8; ++i) b[i] = uint8_t(v >> (8 * i));
    return b;
}
Bytes cat(Bytes a, const Bytes &b) {
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

// A gc-pending file that cannot be trusted turns the guard on (it may have held the flag): the next walk guards its reuse, though the
// drive has no policy and this computer has seen none.
void damagedPendingCase(const char *dir, const Bytes &file) {
    Rig r(dir);
    const Bytes x = randomBytes(35, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.intentNaming(*r.packs().begin());
    fs::create_directories(r.state);
    {
        std::ofstream o(r.state / "gc-pending", std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(file.data()), std::streamsize(file.size()));
    }
    r.restart();
    CHECK(r.d->open().ok());
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 36));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
}

TEST(gcguard_a_gc_pending_file_cut_after_the_magic_is_damaged) {
    damagedPendingCase("gcguard_pend40", withSum(Bytes(kGcPendMagicForTest, kGcPendMagicForTest + 8)));   // 40 bytes in all
}
TEST(gcguard_a_gc_pending_file_with_no_count_is_damaged) {
    damagedPendingCase("gcguard_pend48", withSum(cat(Bytes(kGcPendMagicForTest, kGcPendMagicForTest + 8), u64le(1))));   // 48 bytes in all
}
TEST(gcguard_a_gc_pending_file_with_a_count_past_its_body_is_damaged) {
    damagedPendingCase("gcguard_pend_count", withSum(cat(cat(Bytes(kGcPendMagicForTest, kGcPendMagicForTest + 8), u64le(0)), u64le(1000000))));
}
TEST(gcguard_a_gc_pending_file_with_trailing_bytes_is_damaged) {
    damagedPendingCase("gcguard_pend_tail", withSum(cat(cat(cat(Bytes(kGcPendMagicForTest, kGcPendMagicForTest + 8), u64le(0)), u64le(0)), Bytes{9, 9, 9, 9, 9})));
}
TEST(gcguard_a_gc_pending_file_that_is_not_a_file_is_damaged_not_forgotten) {
    damagedPendingCase("gcguard_pend_junk", Bytes{1, 2, 3});
}

TEST(gcguard_a_damaged_policy_object_turns_the_guard_on) {
    Rig r("gcguard_bad_policy");
    const Bytes x = randomBytes(37, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    CHECK(r.mem.put(policyKey(dev(9), 1), Bytes{1, 2, 3}).ok());
    r.intentNaming(*r.packs().begin());
    r.restart();
    CHECK(r.d->open().ok());
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 38));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
}

// A pack with the same bytes as one a cleaner named, when the index knows nothing of the old one (it was never announced here): the
// new pack's own name is checked, and padded until it is free.
TEST(gcguard_a_new_pack_that_would_take_a_blocked_name_is_padded_to_a_free_one) {
    Bytes stray;
    std::string blockedKey;
    const Bytes x = randomBytes(39, 3000000);
    {
        Rig a("gcguard_pad_a");
        writeFile(a.root / "x.bin", x);
        CHECK(a.d->publish().ok());
        CHECK_EQ(a.packs().size(), size_t(1));
        blockedKey = *a.packs().begin();
        stray = a.mem.objects[blockedKey];
    }
    Rig r("gcguard_pad_b");
    CHECK(r.mem.put(blockedKey, stray).ok());   // on the drive, announced by nobody, unknown to the index
    r.intentNaming(blockedKey);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->open().ok());
    CHECK(r.d->retention().ok());
    r.policy();
    const size_t putsBefore = std::count(r.mem.written.begin(), r.mem.written.end(), blockedKey);
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(r.packs().size(), size_t(2));
    CHECK(r.mem.objects[blockedKey] == stray);
    CHECK_EQ(size_t(std::count(r.mem.written.begin(), r.mem.written.end(), blockedKey)), putsBefore);
    for (const std::string &k : r.packs()) {
        if (k == blockedKey) continue;
        CHECK(r.mem.objects[k].size() > stray.size() && r.mem.objects[k].size() < stray.size() + 64);   // a few bytes of padding
        Fingerprint n;
        CHECK(packNameOfKey(k, n) && r.announced().count(n) == 1);
    }
    r.restart();
    CHECK(r.d->sync().ok());
    CHECK(readWholeFile(r.root / "x.bin") == x);
}

}  // namespace


// ---- slice D2: the after-check and the gap rule

namespace {

// The fingerprints a pack holds.
std::set<Fingerprint> piecesOf(ObjectStore &store, const std::string &key, const DriveCrypto *c) {
    std::set<Fingerprint> out;
    auto e = readPackIndex(store, key, c);
    CHECK(e.ok());
    for (const PackEntry &x : e.value) out.insert(x.fp);
    return out;
}

// x.bin synced, the policy seen, then y.bin with the same bytes: all its pieces are reused from the one announced pack `old`.
struct ReuseRig {
    Rig r;
    Bytes x;
    std::string old;
    explicit ReuseRig(const std::string &n, bool sealed = false) : r(n, sealed), x(randomBytes(21, 3000000)) {
        writeFile(r.root / "x.bin", x);
        CHECK(r.d->publish().ok());
        r.policy();
        CHECK_EQ(r.packs().size(), size_t(1));
        old = *r.packs().begin();
        writeFile(r.root / "y.bin", x);
    }
};

// Every piece of the old pack is readable from a pack that no intent names and that is not the old one.
void checkHealed(ReuseRig &q, const std::set<Fingerprint> &want) {
    std::set<std::string> others = q.r.packs();
    others.erase(q.old);
    CHECK_EQ(others.size(), size_t(1));
    if (others.size() != 1) return;
    const std::string fresh = *others.begin();
    CHECK(fresh != q.old);
    CHECK(piecesOf(q.r.mem, fresh, q.r.dc()) == want);
}

}  // namespace

TEST(gcguard_after_check_an_intent_between_append_and_check_is_healed_from_packs) {
    ReuseRig q("gcguard_after_packs");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); return false; };   // the cleaner names the pack right after the batch
    auto p = q.r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));   // the batch stands
    CHECK(p.value.piecesHealed >= want.size());
    CHECK_EQ(p.value.piecesUnhealed, uint64_t(0));
    checkHealed(q, want);
    CHECK_EQ(q.r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));   // cleared: the flag only
    // The healed pack is announced by the next batch.
    writeFile(q.r.root / "z.txt", Bytes(100, 3));
    CHECK(q.r.d->publish().ok());
    for (const std::string &k : q.r.packs()) {
        Fingerprint n;
        CHECK(packNameOfKey(k, n));
        CHECK(q.r.announced().count(n) == 1);
    }
}

TEST(gcguard_after_check_heals_from_trash_when_packs_is_gone) {
    ReuseRig q("gcguard_after_trash");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        CHECK(q.r.mem.put(trashKeyFor(q.old), q.r.mem.objects[q.old]).ok());   // E copies to trash/, then removes from packs/
        CHECK(q.r.mem.remove(q.old).ok());
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK(p.value.piecesHealed >= want.size());
    checkHealed(q, want);
    CHECK_EQ(q.r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));
}

TEST(gcguard_after_check_sealed_drive_heals_from_trash) {
    ReuseRig q("gcguard_after_sealed", true);
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        CHECK(q.r.mem.put(trashKeyFor(q.old), q.r.mem.objects[q.old]).ok());
        CHECK(q.r.mem.remove(q.old).ok());
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(p.ok());
    CHECK(p.value.piecesHealed >= want.size());
    checkHealed(q, want);
}

// E3: a cleaner's copy has a key per intent and per attempt, so the heal lists trash/ by pack instead of asking for one key.
namespace {
void healFromCopies(const char *dir, bool sealed, bool damagedFirst) {
    ReuseRig q(dir, sealed);
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        const Bytes whole = q.r.mem.objects[q.old];
        if (damagedFirst) {   // a half-written copy that sorts first: passed over
            Bytes half(whole.begin(), whole.begin() + std::ptrdiff_t(whole.size() / 2));
            CHECK(q.r.mem.put(trashKeyFor(q.old, intentKey(dev(8), 1), 1, 0x1111), half).ok());
        }
        CHECK(q.r.mem.put(trashKeyFor(q.old, intentKey(dev(8), 2), 1, 0xabcdef), whole).ok());
        CHECK(q.r.mem.remove(q.old).ok());
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(p.value.piecesUnhealed, uint64_t(0));
    CHECK(p.value.piecesHealed >= want.size());
    checkHealed(q, want);
}
}  // namespace

TEST(gcguard_after_check_heals_from_a_per_attempt_copy) { healFromCopies("gcguard_after_attempt", false, false); }
TEST(gcguard_after_check_heals_from_a_per_attempt_copy_sealed) { healFromCopies("gcguard_after_attempt_s", true, false); }
TEST(gcguard_after_check_passes_over_a_damaged_copy_and_takes_the_next) { healFromCopies("gcguard_after_attempt_d", false, true); }

// The heal tries packs/x first: a pack that is still there (or read fine) makes no request into trash/, and a drive no cleaner has touched
// sees the requests it always saw.
TEST(gcguard_after_check_heals_from_packs_without_listing_trash) {
    for (bool sealed : {false, true}) {
        ReuseRig q(sealed ? "gcguard_after_notrash_s" : "gcguard_after_notrash", sealed);
        const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
        q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); return false; };
        q.r.mem.listed.clear();
        auto p = q.r.d->publish();
        CHECK(p.ok());
        CHECK(p.value.piecesHealed >= want.size());
        checkHealed(q, want);
        for (const std::string &l : q.r.mem.listed) CHECK(!(l.size() > 6 && l.compare(0, 6, "trash/") == 0));   // (the guard's own listing of trash/ is the whole prefix; a listing of one pack's copies is not)
    }
}

TEST(gcguard_after_check_falls_back_to_trash_when_the_pack_in_packs_is_damaged) {
    ReuseRig q("gcguard_after_damaged");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        CHECK(q.r.mem.put(trashKeyFor(q.old, intentKey(dev(8), 1), 1, 0xabc), q.r.mem.objects[q.old]).ok());
        q.r.mem.objects[q.old][0] ^= 0x55;   // the index still reads, the bytes of the first piece do not hash to its name
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.piecesUnhealed, uint64_t(0));
    CHECK(p.value.piecesHealed >= want.size());
    checkHealed(q, want);
}

TEST(gcguard_after_check_with_bytes_nowhere_is_an_error_and_gc_pending_stays) {
    ReuseRig q("gcguard_after_lost");
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        CHECK(q.r.mem.remove(q.old).ok());   // gone, and no copy in trash/
        writeFile(q.r.root / "x.bin", randomBytes(77, 3000000));   // and no file here holds the bytes any more
        writeFile(q.r.root / "y.bin", randomBytes(78, 3000000));
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(!p.ok());                                  // said loudly
    CHECK(p.value.piecesUnhealed > 0);
    CHECK(q.r.gcPendingSize() > uint64_t(8 + 8 + 8 + 32));   // the pack stays written down
    CHECK_EQ(q.r.packs().size(), size_t(0));         // nothing was stored from nowhere
}

// FIX R6a: only what this computer needs from a held pack must be readable.
namespace {
// Flips a byte inside the piece `fp` of pack `key`.
void rotPiece(Rig &r, const std::string &key, const Fingerprint &fp) {
    auto e = readPackIndex(r.mem, key, r.dc());
    CHECK(e.ok());
    for (const PackEntry &x : e.value)
        if (x.fp == fp) { r.mem.objects[key][size_t(x.offset)] ^= 0x55; return; }
    CHECK(false);
}
}  // namespace

TEST(gcguard_after_check_a_rotted_dead_piece_with_an_intent_does_not_refuse_the_publish) {
    for (bool sealed : {false, true}) {
        ReuseRig q(sealed ? "gcguard_after_dead_s" : "gcguard_after_dead", sealed);
        // y.bin is only the start of x.bin, and x.bin is removed: what y does not use of the old pack is dead.
        Bytes head(q.x.begin(), q.x.begin() + 1000000);
        writeFile(q.r.root / "y.bin", head);
        std::error_code ec;
        fs::remove(q.r.root / "x.bin", ec);
        Result<Recipe> yr = cutRecipe(q.r.root / "y.bin", q.r.dc());
        CHECK(yr.ok());
        std::set<Fingerprint> used;
        for (const RecipePiece &pc : yr.value.pieces) used.insert(pc.fp);
        Fingerprint dead{};
        bool found = false;
        for (const Fingerprint &fp : piecesOf(q.r.mem, q.old, q.r.dc()))
            if (!used.count(fp)) { dead = fp; found = true; break; }
        CHECK(found);
        q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); rotPiece(q.r, q.old, dead); return false; };
        auto p = q.r.d->publish();
        CHECK(p.ok());
        CHECK_EQ(p.value.batchesWritten, uint64_t(1));
        CHECK_EQ(p.value.piecesUnhealed, uint64_t(0));
        CHECK(p.value.piecesDamaged >= 1);   // the damage is reported
        CHECK_EQ(q.r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));   // the pack is let go
        CHECK(q.r.d->publish().ok());
    }
}

TEST(gcguard_after_check_a_rotted_needed_piece_is_healed_from_the_unchanged_local_file) {
    for (bool sealed : {false, true}) {
        ReuseRig q(sealed ? "gcguard_after_disk_s" : "gcguard_after_disk", sealed);
        Result<Recipe> xr = cutRecipe(q.r.root / "x.bin", q.r.dc());
        CHECK(xr.ok());
        const Fingerprint first = xr.value.pieces[0].fp;
        q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); rotPiece(q.r, q.old, first); return false; };
        auto p = q.r.d->publish();
        CHECK(p.ok());
        CHECK_EQ(p.value.piecesUnhealed, uint64_t(0));
        CHECK(p.value.piecesHealed >= 1);
        std::set<std::string> others = q.r.packs();
        others.erase(q.old);
        bool inNew = false;
        for (const std::string &k : others) inNew = inNew || piecesOf(q.r.mem, k, q.r.dc()).count(first) != 0;
        CHECK(inNew);
        CHECK_EQ(q.r.gcPendingSize(), uint64_t(8 + 8 + 8 + 32));
    }
}

TEST(gcguard_after_check_a_rotted_needed_piece_and_a_changed_local_file_is_refused_naming_the_file) {
    ReuseRig q("gcguard_after_changed");
    Result<Recipe> xr = cutRecipe(q.r.root / "x.bin", q.r.dc());
    CHECK(xr.ok());
    const Fingerprint first = xr.value.pieces[0].fp;
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        rotPiece(q.r, q.old, first);
        Bytes changed = q.x;
        for (size_t i = 0; i < 64; ++i) changed[i] ^= 0xff;   // the first piece's bytes on the disk are not what was published
        writeFile(q.r.root / "x.bin", changed);
        writeFile(q.r.root / "y.bin", changed);
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(!p.ok());
    CHECK_EQ(int(p.status.code), int(Status::Corrupt));
    CHECK(p.status.message.find("x.bin") != std::string::npos || p.status.message.find("y.bin") != std::string::npos);
    CHECK(p.value.piecesUnhealed > 0);
    CHECK(q.r.gcPendingSize() > uint64_t(8 + 8 + 8 + 32));   // the pack stays written down
}

// R6a review: the record of what is needed.
namespace {
// Two packs on the drive (x.bin in `old`, w.bin in `other`), the policy seen. y.bin is the start of x.bin, and x.bin is removed on the
// disk: what y does not use of `old` is dead. `dead` is one such piece.
struct DeadRig {
    Rig r;
    Bytes x, w;
    std::string old, other;
    Fingerprint dead{};
    explicit DeadRig(const std::string &n) : r(n), x(randomBytes(21, 3000000)), w(randomBytes(24, 1500000)) {
        writeFile(r.root / "x.bin", x);
        CHECK(r.d->publish().ok());
        old = *r.packs().begin();
        writeFile(r.root / "w.bin", w);
        CHECK(r.d->publish().ok());
        for (const std::string &k : r.packs()) if (k != old) other = k;
        CHECK(!other.empty());
        r.policy();
        writeFile(r.root / "y.bin", Bytes(x.begin(), x.begin() + 1000000));
        std::error_code ec;
        fs::remove(r.root / "x.bin", ec);
        Result<Recipe> yr = cutRecipe(r.root / "y.bin", r.dc());
        CHECK(yr.ok());
        std::set<Fingerprint> used;
        for (const RecipePiece &pc : yr.value.pieces) used.insert(pc.fp);
        bool found = false;
        for (const Fingerprint &fp : piecesOf(r.mem, old, r.dc()))
            if (!used.count(fp)) { dead = fp; found = true; break; }
        CHECK(found);
    }
};
}  // namespace

TEST(gcguard_after_check_the_all_needed_marker_survives_a_damaged_record_and_a_new_reuse) {
    DeadRig q("gcguard_after_marker");
    q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); rotPiece(q.r, q.old, q.dead); return true; };   // the program is stopped here
    CHECK(!q.r.d->publish().ok());
    {   // the record cannot be trusted any more
        std::ofstream o(q.r.state / "gc-needed", std::ios::binary | std::ios::trunc);
        o << "garbage";
    }
    q.r.restart();
    CHECK(q.r.d->open().ok());   // (the after-check at open says Corrupt for the dead piece, as every piece now counts)
    writeFile(q.r.root / "v.bin", q.w);   // a new reuse, from another pack: it must not turn the record into a partial set
    (void)q.r.d->publish();
    q.r.restart();
    auto p = q.r.d->publish();
    CHECK(!p.ok());
    CHECK_EQ(int(p.status.code), int(Status::Corrupt));
    CHECK(q.r.gcPendingSize() > uint64_t(8 + 8 + 8 + 32));
}

TEST(gcguard_after_check_a_failed_save_of_the_record_is_made_again_by_the_next_walk) {
    ReuseRig q("gcguard_after_retry");
    Result<Recipe> xr = cutRecipe(q.r.root / "x.bin", q.r.dc());
    CHECK(xr.ok());
    std::error_code ec;
    fs::permissions(q.r.state, fs::perms::owner_read | fs::perms::owner_exec, ec);   // nothing can be written in the state folder
    CHECK(!q.r.d->publish().ok());   // the walk reused the pieces of the old pack, and the record could not be saved
    fs::permissions(q.r.state, fs::perms::owner_all, ec);
    q.r.intentNaming(q.old);   // a cleaner takes the pack; no copy of the first piece can be read, and no file here holds it
    rotPiece(q.r, q.old, xr.value.pieces[0].fp);
    writeFile(q.r.root / "x.bin", randomBytes(77, 2000000));
    writeFile(q.r.root / "y.bin", randomBytes(78, 2000000));
    (void)q.r.d->publish();   // new bytes only: nothing is reused, so nothing is newly recorded; the old save is still owed
    CHECK(fs::exists(q.r.state / "gc-needed", ec));
    CHECK(fs::file_size(q.r.state / "gc-needed", ec) > uint64_t(8 + 8 + 8 + 32));   // the reused pieces are in it
    CHECK(q.r.gcPendingSize() > uint64_t(8 + 8 + 8 + 32));                          // and the pack is written down
}

TEST(gcguard_after_check_a_head_under_a_retired_id_is_still_needed) {
    Rig r("gcguard_after_retired_head");
    const Bytes x = randomBytes(21, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    const std::string old = *r.packs().begin();
    {   // this computer's id is given up: x.bin's head stays under the old id
        const std::string hex = toHex(r.d->id()) + "\n";
        std::ofstream o(r.state / "retired", std::ios::binary | std::ios::trunc);
        o << hex;
    }
    r.restart();
    CHECK(r.d->open().ok());
    writeFile(r.root / "y.bin", Bytes(x.begin(), x.begin() + 1000000));
    Result<Recipe> yr = cutRecipe(r.root / "y.bin", r.dc());
    CHECK(yr.ok());
    std::set<Fingerprint> used;
    for (const RecipePiece &pc : yr.value.pieces) used.insert(pc.fp);
    Fingerprint tail{};
    bool found = false;
    for (const Fingerprint &fp : piecesOf(r.mem, old, r.dc()))
        if (!used.count(fp)) { tail = fp; found = true; break; }
    CHECK(found);
    r.d->hooks.stopAfterAppend = [&]() {
        r.intentNaming(old);
        auto e = readPackIndex(r.mem, old, r.dc());
        for (const PackEntry &pe : e.value)
            if (pe.fp == tail) r.mem.objects[old][size_t(pe.offset)] ^= 0x55;
        return false;
    };
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.piecesDamaged, uint64_t(0));   // x.bin's piece is needed, so it is healed from the disk, not logged as dead
    CHECK(p.value.piecesHealed >= 1);
}

TEST(gcguard_after_check_a_link_in_place_of_the_file_is_not_read_to_heal) {
    ReuseRig q("gcguard_after_link");
    Result<Recipe> xr = cutRecipe(q.r.root / "x.bin", q.r.dc());
    CHECK(xr.ok());
    const Fingerprint first = xr.value.pieces[0].fp;
    const fs::path copy = q.r.base / "copy.bin";
    writeFile(copy, q.x);
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        rotPiece(q.r, q.old, first);
        std::error_code ec;
        for (const char *n : {"x.bin", "y.bin"}) {   // the right bytes, but not as a plain file here
            fs::remove(q.r.root / n, ec);
            fs::create_symlink(copy, q.r.root / n, ec);
            CHECK(!ec);
        }
        return false;
    };
    auto p = q.r.d->publish();
    CHECK(!p.ok());
    CHECK_EQ(int(p.status.code), int(Status::Corrupt));
}

TEST(gcguard_after_check_a_pack_that_stays_free_heals_nothing) {
    ReuseRig q("gcguard_after_free");
    auto p = q.r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(p.value.piecesHealed, uint64_t(0));
    CHECK_EQ(q.r.packs().size(), size_t(1));
}

TEST(gcguard_gap_rule_a_jump_of_11_minutes_redoes_the_before_check) {
    ReuseRig q("gcguard_gap_jump");
    const size_t batchesBefore = q.r.batches();
    // The intent appears during the walk, and the service's time is 11 minutes later at the next request (the computer slept).
    q.r.mem.armService(2, 11 * 60, [&]() { q.r.intentNaming(q.old); });
    q.r.d->hooks.stopAfterPacks = [&]() { q.r.mono += 61000; return false; };   // 61 s of this computer's own time pass
    auto p = q.r.d->publish();
    q.r.mem.armService(0, 0, nullptr);
    CHECK(p.ok());
    CHECK(p.value.guardHit);
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));   // no batch names the pack
    CHECK_EQ(q.r.batches(), batchesBefore);
    p = q.r.d->publish();                            // the next walk stores the pieces again
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK_EQ(p.value.piecesHealed, uint64_t(0));
}

TEST(gcguard_gap_rule_a_jump_of_9_minutes_does_not_and_the_after_check_still_heals) {
    ReuseRig q("gcguard_gap_small");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.mem.armService(2, 9 * 60, [&]() { q.r.intentNaming(q.old); });
    q.r.d->hooks.stopAfterPacks = [&]() { q.r.mono += 61000; return false; };
    auto p = q.r.d->publish();
    q.r.mem.armService(0, 0, nullptr);
    CHECK(p.ok());
    CHECK(!p.value.guardHit);
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
    CHECK(p.value.piecesHealed >= want.size());
}

TEST(gcguard_gap_rule_asks_the_service_time_only_when_a_pack_is_reused) {
    Rig r("gcguard_gap_calls");
    writeFile(r.root / "x.bin", randomBytes(22, 3000000));
    CHECK(r.d->publish().ok());
    r.policy();
    r.mem.armService(0, 0, nullptr);
    r.mem.svcCalls = 0;
    writeFile(r.root / "n.bin", randomBytes(23, 500000));   // new bytes: nothing is reused
    CHECK(r.d->publish().ok());
    CHECK_EQ(r.mem.svcCalls, 0);
    writeFile(r.root / "y.bin", readWholeFile(r.root / "x.bin"));
    CHECK(r.d->publish().ok());
    CHECK(r.mem.svcCalls >= 1 && r.mem.svcCalls <= 2);      // one at the before-check, one before the one batch
}

// ---- suspend: the clock these rules use runs through a sleep (the fake one here stands for CLOCK_BOOTTIME; the system's own clock the
// engine used before did not move while the machine slept).

namespace {
int64_t g_bootMs = 5000000;
int64_t fakeBootMs() { return g_bootMs; }
struct SuspendClock {
    SuspendClock() { g_bootMs = 5000000; setAwakeClockForTest(&fakeBootMs); }
    ~SuspendClock() { setAwakeClockForTest(nullptr); }
    void sleepFor(int64_t ms) { g_bootMs += ms; }
};
}  // namespace

// (a) A computer that slept 8 days never ran the runner's 6-hour read; the first walk reads policy/ before it reuses a piece.
TEST(gcguard_suspend_a_walk_after_an_8_day_sleep_reads_the_policy_before_it_reuses) {
    SuspendClock clk;
    Rig r("gcguard_suspend_policy");
    const Bytes x = randomBytes(41, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.restart();
    r.d->hooks.monotonicMs = nullptr;   // the system's clock (here the fake)
    CHECK(r.d->open().ok());
    r.writePolicyOnly();                // a cleaner's drive, written after this computer last looked
    r.intentNaming(*r.packs().begin());
    clk.sleepFor(int64_t(8) * 24 * 3600 * 1000);
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 42));
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));   // the before-check hit: no batch names the removed pack
    CHECK(p.value.guardHit);
    CHECK_EQ(r.batches(), batchesBefore);
}

// A failed read after a long sleep does not let the walk go on unguarded: it fails, writes nothing, and the next try reads again.
TEST(gcguard_suspend_a_failed_policy_read_after_a_sleep_stops_the_walk_before_any_put) {
    SuspendClock clk;
    Rig r("gcguard_suspend_failed");
    const Bytes x = randomBytes(43, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.restart();
    r.d->hooks.monotonicMs = nullptr;
    CHECK(r.d->open().ok());
    r.writePolicyOnly();
    r.intentNaming(*r.packs().begin());
    clk.sleepFor(int64_t(8) * 24 * 3600 * 1000);
    const size_t batchesBefore = r.batches(), packsBefore = r.packs().size();
    writeFile(r.root / "y.bin", withTail(x, 44));
    r.mem.refusePolicyList = true;
    CHECK(!r.d->publish().ok());
    CHECK_EQ(r.batches(), batchesBefore);
    CHECK_EQ(r.packs().size(), packsBefore);
    r.mem.refusePolicyList = false;
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
}

// Feature off: steady running adds no read of policy/; one read follows a real gap (6 hours) and no more.
TEST(gcguard_suspend_a_drive_with_no_policy_sees_one_read_after_a_gap_and_none_while_running) {
    SuspendClock clk;
    Rig r("gcguard_suspend_off");
    writeFile(r.root / "x.bin", randomBytes(45, 400000));
    r.d->hooks.monotonicMs = nullptr;
    CHECK(r.d->publish().ok());
    const size_t base = r.policyLists();
    for (int i = 0; i < 5; ++i) {
        clk.sleepFor(3600 * 1000);
        writeFile(r.root / ("f" + std::to_string(i)), randomBytes(50 + uint64_t(i), 300000));
        CHECK(r.d->publish().ok());
    }
    CHECK_EQ(r.policyLists(), base);
    clk.sleepFor(int64_t(2) * 3600 * 1000);
    writeFile(r.root / "g", randomBytes(60, 300000));
    CHECK(r.d->publish().ok());
    const size_t after = r.policyLists();
    CHECK_EQ(after, base + 1);   // the one read: one LIST of policy/ on a drive with no policy
    clk.sleepFor(3600 * 1000);
    writeFile(r.root / "h", randomBytes(61, 300000));
    CHECK(r.d->publish().ok());
    CHECK_EQ(r.policyLists(), after);
}

// A sleep in the middle of a walk (after the packs, before the first append) while another computer writes a policy: nothing is
// appended, and the next walk runs guarded.
TEST(gcguard_suspend_a_sleep_in_the_middle_of_a_walk_appends_nothing_when_a_policy_appeared) {
    SuspendClock clk;
    Rig r("gcguard_suspend_mid");
    const Bytes x = randomBytes(46, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.restart();
    r.d->hooks.monotonicMs = nullptr;
    CHECK(r.d->open().ok());
    const std::string old = *r.packs().begin();
    const size_t batchesBefore = r.batches();
    writeFile(r.root / "y.bin", withTail(x, 47));
    r.d->hooks.stopAfterPacks = [&]() {
        clk.sleepFor(int64_t(8) * 24 * 3600 * 1000);
        r.writePolicyOnly();
        r.intentNaming(old);   // and the cleaner has taken the pack
        return false;
    };
    auto p = r.d->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK(p.value.guardHit);
    CHECK_EQ(r.batches(), batchesBefore);
    r.d->hooks.stopAfterPacks = nullptr;
    p = r.d->publish();                              // guarded now: the before-check holds the pack back
    CHECK(p.ok());
    CHECK(p.value.guardHit);
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(r.batches(), batchesBefore);
    p = r.d->publish();                              // and the pieces are stored again
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));
}

// (b) A sleep between the before-check and the append (seconds on the system's old clock, 61+ s on this one) redoes the before-check.
TEST(gcguard_suspend_a_sleep_between_the_before_check_and_the_append_is_caught) {
    SuspendClock clk;
    ReuseRig q("gcguard_suspend_gap");
    q.r.d->hooks.monotonicMs = nullptr;
    const size_t batchesBefore = q.r.batches();
    q.r.mem.armService(2, 11 * 60, [&]() { q.r.intentNaming(q.old); });
    q.r.d->hooks.stopAfterPacks = [&]() { clk.sleepFor(11 * 60 * 1000); return false; };
    auto p = q.r.d->publish();
    q.r.mem.armService(0, 0, nullptr);
    CHECK(p.ok());
    CHECK(p.value.guardHit);
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));
    CHECK_EQ(q.r.batches(), batchesBefore);
}

// ---- review fixes R1 to R5

namespace {
const uint64_t kFlagOnly = 8 + 8 + 8 + 32;   // gc-pending with the flag and no pack
bool isAnnounced(Rig &r, const std::string &packKey) {
    Fingerprint n;
    return packNameOfKey(packKey, n) && r.announced().count(n) == 1;
}
}  // namespace

TEST(gcguard_r1_a_kill_between_append_and_heal_is_healed_and_announced_at_open) {
    ReuseRig q("gcguard_r1_kill");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); return true; };   // the cleaner names the pack, the program is killed
    CHECK(!q.r.d->publish().ok());
    CHECK_EQ(q.r.packs().size(), size_t(1));              // nothing healed yet
    CHECK(q.r.gcPendingSize() > kFlagOnly);               // the pack is written down
    q.r.restart();                                        // a new process
    CHECK(q.r.d->open().ok());
    checkHealed(q, want);
    std::set<std::string> others = q.r.packs();
    others.erase(q.old);
    CHECK(isAnnounced(q.r, *others.begin()));             // announced at once, no batch of a later walk needed
    CHECK_EQ(q.r.gcPendingSize(), kFlagOnly);             // and only then cleared
}

TEST(gcguard_r1_a_failed_heal_put_keeps_the_pack_pending_until_a_later_publish_heals) {
    ReuseRig q("gcguard_r1_putfail");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        q.r.mem.failPackPuts = true;   // the heal pack's put fails
        return false;
    };
    CHECK(!q.r.d->publish().ok());
    q.r.mem.failPackPuts = false;
    q.r.d->hooks.stopAfterAppend = nullptr;
    CHECK(q.r.gcPendingSize() > kFlagOnly);
    CHECK(q.r.d->publish().ok());                         // the next publish redoes it from the written-down set
    checkHealed(q, want);
    CHECK_EQ(q.r.gcPendingSize(), kFlagOnly);
}

TEST(gcguard_r2_a_kill_between_heal_and_announce_announces_at_open_and_clears_only_after) {
    ReuseRig q("gcguard_r2_kill");
    const std::set<Fingerprint> want = piecesOf(q.r.mem, q.old, q.r.dc());
    q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); return false; };
    q.r.d->hooks.stopAfterHeal = []() { return true; };   // killed with the heal pack on the bucket and not announced
    CHECK(!q.r.d->publish().ok());
    std::set<std::string> others = q.r.packs();
    others.erase(q.old);
    CHECK_EQ(others.size(), size_t(1));
    CHECK(!isAnnounced(q.r, *others.begin()));
    CHECK(q.r.gcPendingSize() > kFlagOnly);               // still pending: the announce is not on the bucket
    q.r.restart();
    CHECK(q.r.d->open().ok());
    CHECK(isAnnounced(q.r, *others.begin()));
    CHECK_EQ(q.r.gcPendingSize(), kFlagOnly);
    checkHealed(q, want);
}

TEST(gcguard_r2_a_heal_is_announced_at_once_by_its_own_batch) {
    ReuseRig q("gcguard_r2_now");
    q.r.d->hooks.stopAfterAppend = [&]() { q.r.intentNaming(q.old); return false; };
    CHECK(q.r.d->publish().ok());                         // no later batch is written
    std::set<std::string> others = q.r.packs();
    others.erase(q.old);
    CHECK_EQ(others.size(), size_t(1));
    CHECK(isAnnounced(q.r, *others.begin()));
    CHECK_EQ(q.r.gcPendingSize(), kFlagOnly);
}

TEST(gcguard_r3_verify_repair_reuse_of_a_pack_that_becomes_held_is_healed) {
    Rig r("gcguard_r3_verify");
    const Bytes x = randomBytes(31, 3000000);
    writeFile(r.root / "x.bin", x);
    CHECK(r.d->publish().ok());
    r.policy();
    const std::string p1 = *r.packs().begin();
    writeFile(r.root / "y.bin", withTail(x, 32));         // reuses x's pieces from p1, stores its tail in p2
    CHECK(r.d->publish().ok());
    std::string p2;
    for (const std::string &k : r.packs()) if (k != p1) p2 = k;
    CHECK(!p2.empty());
    const std::set<Fingerprint> want = piecesOf(r.mem, p1, r.dc());
    CHECK(r.mem.remove(p2).ok());                         // y's tail is gone: verify stores it again
    r.restart();
    auto v = r.d->verify();
    CHECK(v.ok());
    CHECK(r.gcPendingSize() > kFlagOnly);                 // verify recorded the pack it reused from
    r.intentNaming(p1);                                   // and a cleaner takes that pack
    CHECK(r.d->publish().ok());
    CHECK_EQ(r.gcPendingSize(), kFlagOnly);
    // every piece of p1 stands in a pack that is not p1 and is announced
    std::set<Fingerprint> have;
    for (const std::string &k : r.packs()) {
        if (k == p1 || !isAnnounced(r, k)) continue;
        for (const Fingerprint &f : piecesOf(r.mem, k, r.dc())) have.insert(f);
    }
    for (const Fingerprint &f : want) CHECK(have.count(f) == 1);
}

TEST(gcguard_r1_bytes_nowhere_keeps_erroring_and_the_pack_stays_pending) {
    ReuseRig q("gcguard_r1_nowhere");
    q.r.d->hooks.stopAfterAppend = [&]() {
        q.r.intentNaming(q.old);
        CHECK(q.r.mem.remove(q.old).ok());
        writeFile(q.r.root / "x.bin", randomBytes(77, 3000000));   // and no file here holds the bytes any more
        writeFile(q.r.root / "y.bin", randomBytes(78, 3000000));
        return false;
    };
    CHECK(!q.r.d->publish().ok());
    q.r.d->hooks.stopAfterAppend = nullptr;
    const uint64_t pending = q.r.gcPendingSize();
    CHECK(pending > kFlagOnly);
    for (int i = 0; i < 2; ++i) {
        auto p = q.r.d->publish();                        // again: the same error, nothing cleared silently
        CHECK(!p.ok());
        CHECK(p.status.code == Status::Corrupt);
        CHECK_EQ(q.r.gcPendingSize(), pending);
    }
    q.r.restart();
    CHECK(!q.r.d->publish().ok());
    CHECK_EQ(q.r.gcPendingSize(), pending);
}

namespace {
// x.bin, a.txt, b.txt are on the drive; the policy is seen; the folder is emptied (a hold begins) and the person answers Delete All; then y.bin
// and z.bin (the bytes of x.bin) are made: one chunk per change, so the walk has several chunks.
struct HoldRig {
    Rig r;
    Bytes x;
    std::string old;
    explicit HoldRig(const std::string &n) : r(n), x(randomBytes(41, 3000000)) {
        r.perBatch = 1;
        r.restart();
        writeFile(r.root / "x.bin", x);
        writeFile(r.root / "a.txt", randomBytes(42, 700));
        writeFile(r.root / "b.txt", randomBytes(43, 800));
        CHECK(r.d->publish().ok());
        r.policy();
        CHECK_EQ(r.packs().size(), size_t(1));
        old = *r.packs().begin();
        for (const char *f : {"x.bin", "a.txt", "b.txt"}) fs::remove(r.root / f);
        auto p = r.d->publish();
        CHECK(p.ok() && p.value.held);
        CHECK(r.d->recordDeleteAll(3).ok());
        writeFile(r.root / "y.bin", x);
        writeFile(r.root / "z.bin", x);
    }
};
}  // namespace

TEST(gcguard_r4_a_gap_hit_in_the_middle_of_the_chunk_loop_keeps_the_delete_all_answer_and_the_hold) {
    HoldRig q("gcguard_r4_hold");
    q.r.d->hooks.stopAfterBatch = [&](size_t n) {         // after the first batch the computer sleeps and a cleaner names the pack
        if (n == 1) q.r.mono += 61000;
        return false;
    };
    q.r.mem.armService(2, 11 * 60, [&]() { q.r.intentNaming(q.old); });
    auto p = q.r.d->publish();
    q.r.mem.armService(0, 0, nullptr);
    q.r.d->hooks.stopAfterBatch = nullptr;
    CHECK(p.ok());
    CHECK(p.value.guardHit);
    CHECK_EQ(p.value.batchesWritten, uint64_t(1));        // more units were left
    CHECK(q.r.d->deleteAllRecorded());                    // the answer is not dropped
    CHECK(q.r.d->held());                                 // and the hold is not ended
    p = q.r.d->publish();                                 // the next walk finishes it
    CHECK(p.ok());
    CHECK(!p.value.guardHit);
    CHECK(!q.r.d->deleteAllRecorded());
    CHECK(!q.r.d->held());
    CHECK_EQ(q.r.gcPendingSize(), kFlagOnly);
}

TEST(gcguard_r5_the_service_time_is_asked_once_per_60_seconds_of_local_time_over_a_long_walk) {
    HoldRig q("gcguard_r5_calls");
    q.r.mem.armService(0, 0, nullptr);
    q.r.mem.svcCalls = 0;
    CHECK(q.r.d->publish().ok());                         // five chunks, no local time passes
    CHECK(q.r.mem.svcCalls <= 1);                         // (the one after the packs)
    q.r.mem.svcCalls = 0;
    // the same with 61 s between chunks: one more request each time and no more
    HoldRig w("gcguard_r5_calls2");
    w.r.d->hooks.stopAfterBatch = [&](size_t) { w.r.mono += 61000; return false; };
    w.r.mem.armService(0, 0, nullptr);
    CHECK(w.r.d->publish().ok());
    CHECK(w.r.mem.svcCalls >= 3 && w.r.mem.svcCalls <= 6);
}

TEST(gcguard_r5_a_failed_service_time_redoes_the_before_check_once_then_waits_60_seconds) {
    HoldRig q("gcguard_r5_fail");
    q.r.mem.intentLists = 0;
    CHECK(q.r.d->publish().ok());
    const int quiet = q.r.mem.intentLists;                // the lists the guard itself makes when every ask answers
    HoldRig w("gcguard_r5_fail2");
    w.r.mem.svcFail = true;
    w.r.d->hooks.stopAfterBatch = [&](size_t n) { if (n == 1) w.r.mono += 61000; return false; };   // one 61 s wait in the middle
    w.r.mem.intentLists = 0;
    CHECK(w.r.d->publish().ok());
    CHECK(w.r.mem.intentLists <= quiet + 2);              // the before-check redone once, not at every chunk
}
