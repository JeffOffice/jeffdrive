// Holds (hold.h, design R8): the body, what a restore to a day, a deleted-folder restore, and an export write while they read, how they renew
// and remove it, and what a restore does when its hold is gone. A drive that has seen no retention policy writes and asks for nothing.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include "check.h"
#include "device.h"
#include "drivekey.h"
#include "export.h"
#include "history.h"
#include "hold.h"
#include "memstore.h"
#include "platform.h"
#include "policy.h"

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

const PassphraseParams kFast{1, 8192};
constexpr int64_t kStartMs = 1800000000000LL;

DeviceId dev(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    d[15] = uint8_t(n * 5 + 1);
    return d;
}

HoldBody sample() {
    HoldBody b;
    b.serviceTime = 1800000321;
    for (uint32_t i = 0; i < 5; ++i) b.versions.push_back(VersionId{dev(uint8_t(1 + i % 2)), 10 + i, i * 3});
    return b;
}

bool same(const HoldBody &a, const HoldBody &b) { return a.serviceTime == b.serviceTime && a.versions == b.versions; }

TEST(hold_the_body_round_trips_plain_and_sealed) {
    const HoldBody b = sample();
    const Bytes plain = encodeHold(b, dev(1), 3, nullptr);
    auto got = decodeHold(plain, dev(1), 3, nullptr);
    CHECK(got.ok());
    CHECK(same(got.value, b));
    CHECK(holdKey(dev(1), 3) == std::string("gc/hold/") + toHex(dev(1)) + "-00000003");
    DeviceId pd;
    uint64_t pn = 0;
    CHECK(parseHoldKey(holdKey(dev(1), 3), pd, pn) && pd == dev(1) && pn == 3);
    CHECK(!parseHoldKey("gc/hold/junk", pd, pn));
    CHECK(!parseHoldKey(holdKey(dev(1), 0), pd, pn));
    CHECK(!parseHoldKey(std::string("gc/intent/") + toHex(dev(1)) + "-00000003", pd, pn));

    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    const Bytes sealed = encodeHold(b, dev(1), 3, oc->crypto());
    CHECK(sealed != plain);
    auto open = decodeHold(sealed, dev(1), 3, oc->crypto());
    CHECK(open.ok());
    CHECK(same(open.value, b));
    CHECK(!decodeHold(sealed, dev(1), 4, oc->crypto()).ok());   // bound to its key
    CHECK(!decodeHold(sealed, dev(1), 3, nullptr).ok());
    CHECK(!decodeHold(plain, dev(1), 3, oc->crypto()).ok());
    HoldBody none;
    CHECK(decodeHold(encodeHold(none, dev(2), 1, nullptr), dev(2), 1, nullptr).ok());
}

TEST(hold_a_damaged_or_truncated_hold_is_corrupt_never_a_crash) {
    const Bytes plain = encodeHold(sample(), dev(1), 3, nullptr);
    for (size_t cut = 0; cut < plain.size(); ++cut) {
        auto r = decodeHold(Bytes(plain.begin(), plain.begin() + std::ptrdiff_t(cut)), dev(1), 3, nullptr);
        CHECK(!r.ok());
        CHECK(r.status.code == Status::Corrupt);
    }
    Bytes longer = plain;
    longer.push_back(0);
    CHECK(!decodeHold(longer, dev(1), 3, nullptr).ok());
    Bytes badMagic = plain;
    badMagic[0] ^= 1;
    CHECK(!decodeHold(badMagic, dev(1), 3, nullptr).ok());
    Bytes hugeCount = plain;
    hugeCount[17 + 3] = 0x7f;   // a version count far beyond the bytes
    CHECK(!decodeHold(hugeCount, dev(1), 3, nullptr).ok());

    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    const Bytes sealed = encodeHold(sample(), dev(1), 3, oc->crypto());
    for (size_t at : {size_t(0), sealed.size() / 2, sealed.size() - 1}) {
        Bytes d = sealed;
        d[at] ^= 0x40;
        CHECK(!decodeHold(d, dev(1), 3, oc->crypto()).ok());
    }
    for (size_t cut : {size_t(0), size_t(5), sealed.size() - 1}) CHECK(!decodeHold(Bytes(sealed.begin(), sealed.begin() + std::ptrdiff_t(cut)), dev(1), 3, oc->crypto()).ok());
}

TEST(hold_a_long_list_is_written_as_several_objects_and_all_are_checked_and_removed) {
    MemStore mem;
    uint64_t n = 0;
    int64_t clock = 0;
    HoldKeeper k(mem, nullptr, dev(1), [&] { return ++n; }, [&] { return clock; });
    std::vector<VersionId> v;
    for (size_t i = 0; i < kMaxHoldVersions + 5; ++i) v.push_back(VersionId{dev(1), 1 + i, 0});
    CHECK(k.begin(v).ok());
    CHECK_EQ(k.objects(), size_t(2));
    CHECK_EQ(mem.objects.size(), size_t(2));
    CHECK(k.stillHeld());
    mem.objects.erase(k.keys()[1]);
    CHECK(!k.stillHeld());
    k.finish();
    CHECK(mem.objects.empty());
}

// ---- the writers

class Probe : public MemStore {
public:
    std::vector<std::string> gcTouched;   // every call that named a key or prefix under gc/
    std::map<std::string, int> holdPuts;
    void note(const std::string &k) {
        if (k.compare(0, 3, "gc/") == 0) gcTouched.push_back(k);
    }
    Status put(const std::string &k, const Bytes &d) override {
        note(k);
        if (k.compare(0, 8, "gc/hold/") == 0) ++holdPuts[k];
        return MemStore::put(k, d);
    }
    Result<bool> exists(const std::string &k) override { note(k); return MemStore::exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { note(p); return MemStore::list(p, a, n); }
    Result<std::vector<ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override { note(p); return MemStore::listTimed(p, a, n); }
    Status remove(const std::string &k) override { note(k); return MemStore::remove(k); }
    std::vector<std::string> holds() {
        std::vector<std::string> out;
        for (const auto &kv : objects)
            if (kv.first.compare(0, 8, "gc/hold/") == 0) out.push_back(kv.first);
        return out;
    }
};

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
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

constexpr int kFiles = 130;

// One computer with kFiles files, then every file replaced: a restore to `then` brings all of them back.
struct Rig {
    fs::path base, root, state;
    Probe mem;
    std::unique_ptr<Device> d;
    std::shared_ptr<const OwnedCrypto> crypto;
    int64_t now = kStartMs, then = 0;
    const DriveCrypto *dc() const { return crypto ? crypto->crypto() : nullptr; }
    Rig(const std::string &n, bool policy, bool sealed = false) : base(fs::path(JD_TEST_TMP) / n), root(base / "folder"), state(base / "state") {
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(root);
        if (sealed) {
            KeyResult made = createEncryptedDrive(mem, "pw", kFast);
            CHECK(made.ok());
            crypto = OwnedCrypto::make(made.drive.key);
        }
        Device::Options o;
        o.displayName = "A";
        o.reserveBytes = 1 << 20;
        o.crypto = crypto;
        d.reset(new Device(mem, root, state, o));
        d->hooks.clock = [this]() { return now; };
        if (policy) CHECK(writePolicy(mem, dc(), dev(9), 30).ok());
        if (policy) CHECK(d->retention().ok());
        for (int i = 0; i < kFiles; ++i) writeFile(root / ("f" + std::to_string(i) + ".bin"), randomBytes(100 + uint64_t(i), 3000));
        CHECK(d->publish().ok());
        now += 1000;
        then = now;
        now += 60000;
        for (int i = 0; i < kFiles; ++i) writeFile(root / ("f" + std::to_string(i) + ".bin"), randomBytes(500 + uint64_t(i), 3100));
        CHECK(d->publish().ok());
        now += 1000;
        mem.gcTouched.clear();
        mem.holdPuts.clear();
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    std::vector<VersionId> heldNow() {
        std::vector<VersionId> out;
        for (const std::string &k : mem.holds()) {
            DeviceId who;
            uint64_t num = 0;
            CHECK(parseHoldKey(k, who, num));
            auto body = decodeHold(mem.objects[k], who, num, dc());
            CHECK(body.ok());
            out.insert(out.end(), body.value.versions.begin(), body.value.versions.end());
        }
        return out;
    }
};

TEST(hold_a_restore_to_a_day_writes_a_hold_naming_its_versions_and_removes_it_at_the_end) {
    for (bool sealed : {false, true}) {
        Rig r(sealed ? "hold_restore_sealed" : "hold_restore", true, sealed);
        History h(*r.d);
        std::vector<VersionId> during;
        size_t holdsDuring = 0;
        RestoreControl rc;
        rc.onFile = [&](const RestoreOutcome &) {
            if (!during.empty()) return;
            holdsDuring = r.mem.holds().size();
            during = r.heldNow();
        };
        FolderRestore f = h.applyAsOf(r.then, "", ApplyOptions(), rc);
        CHECK(f.status.ok());
        CHECK_EQ(f.restored, uint64_t(kFiles));
        CHECK_EQ(holdsDuring, size_t(1));
        CHECK_EQ(during.size(), size_t(kFiles));
        CHECK_EQ(std::set<VersionId>(during.begin(), during.end()).size(), size_t(kFiles));
        CHECK(r.mem.holds().empty());   // removed on finish
    }
}

TEST(hold_a_restore_of_a_deleted_folder_holds_and_lets_go) {
    Rig r("hold_deleted", true);
    for (int i = 1; i < kFiles; ++i) fs::remove(r.root / ("f" + std::to_string(i) + ".bin"));   // (one stays: an emptied folder is held, not deleted)
    CHECK(r.d->publish().ok());
    History h(*r.d);
    size_t during = 0;
    RestoreControl rc;
    rc.onFile = [&](const RestoreOutcome &) { if (!during) during = r.heldNow().size(); };
    FolderRestore f = h.restoreDeletedFolder("", rc);
    CHECK(f.status.ok());
    CHECK_EQ(f.restored, uint64_t(kFiles - 1));
    CHECK_EQ(during, size_t(kFiles - 1));
    CHECK(r.mem.holds().empty());
}

TEST(hold_an_export_writes_a_hold_naming_its_versions_and_removes_it_at_the_end) {
    Rig r("hold_export", true);
    ExportOptions o;
    o.driveId = "test-drive";
    o.filesPerRound = 10;
    ExportControl c;
    size_t during = 0;
    c.onFile = [&](const std::string &, int) { if (!during) during = r.heldNow().size(); };
    ExportResult x = exportDrive(*r.d, r.base / "out", o, c);
    CHECK(x.status.ok());
    CHECK_EQ(x.written, uint64_t(kFiles));
    CHECK_EQ(during, size_t(kFiles));
    CHECK(r.mem.holds().empty());
}

TEST(hold_a_drive_that_has_seen_no_policy_writes_no_hold_and_asks_for_nothing_under_gc) {
    Rig r("hold_off", false);
    History h(*r.d);
    FolderRestore f = h.applyAsOf(r.then, "", ApplyOptions());
    CHECK(f.status.ok());
    CHECK_EQ(f.restored, uint64_t(kFiles));
    ExportOptions o;
    o.driveId = "test-drive";
    CHECK(exportDrive(*r.d, r.base / "out", o).status.ok());
    CHECK(r.mem.gcTouched.empty());
    CHECK(r.mem.holdPuts.empty());
}

TEST(hold_a_hold_is_renewed_every_hour_by_writing_the_same_key_again) {
    Rig r("hold_renew", true);
    History h(*r.d);
    RestoreControl rc;
    int calls = 0;
    rc.onFile = [&](const RestoreOutcome &) {
        if (++calls == 1) r.now += 2 * 3600 * 1000;   // a slow restore: two hours pass
    };
    FolderRestore f = h.applyAsOf(r.then, "", ApplyOptions(), rc);
    CHECK(f.status.ok());
    CHECK_EQ(r.mem.holdPuts.size(), size_t(1));       // one key, ever
    CHECK(r.mem.holdPuts.begin()->second >= 2);       // written at the start and again after the hour
    // And not renewed while it is young.
    Rig q("hold_renew_young", true);
    History hq(*q.d);
    CHECK(hq.applyAsOf(q.then, "", ApplyOptions()).status.ok());
    CHECK_EQ(q.mem.holdPuts.begin()->second, 1);
}

TEST(hold_a_restore_stops_when_its_hold_vanishes_and_says_so_per_file) {
    Rig r("hold_vanish", true);
    History h(*r.d);
    RestoreControl rc;
    int calls = 0;
    rc.onFile = [&](const RestoreOutcome &) {
        if (++calls == 1)
            for (const std::string &k : r.mem.holds()) r.mem.objects.erase(k);   // dropped by someone else, after the first batch began
    };
    FolderRestore f = h.applyAsOf(r.then, "", ApplyOptions(), rc);
    CHECK(!f.status.ok());
    CHECK_EQ(f.restored, uint64_t(64));        // the first batch of 64 was checked before the hold went
    CHECK_EQ(f.missingPiece, uint64_t(64));    // the second was refused whole
    CHECK(f.restored + f.missingPiece < uint64_t(kFiles));   // and the rest was never tried
    CHECK(r.mem.holds().empty());
}

TEST(hold_an_export_stops_when_its_hold_vanishes) {
    Rig r("hold_export_vanish", true);
    ExportOptions o;
    o.driveId = "test-drive";
    o.filesPerRound = 10;
    ExportControl c;
    int calls = 0;
    c.onFile = [&](const std::string &, int) {
        if (++calls == 1)
            for (const std::string &k : r.mem.holds()) r.mem.objects.erase(k);
    };
    ExportResult x = exportDrive(*r.d, r.base / "out", o, c);
    CHECK(!x.status.ok());
    CHECK(x.written < uint64_t(kFiles));
}

// ---- the one function that removes a hold

TEST(hold_only_one_function_removes_under_gc_hold) {
    // The tests run from the source folder or from a build folder inside it.
    fs::path engine;
    for (const fs::path &root : {fs::path(__FILE__).parent_path().parent_path(), fs::path("."), fs::path("../.."), fs::path("../../..")}) {
        std::error_code ec;
        if (fs::exists(root / "engine" / "hold.cpp", ec)) { engine = root / "engine"; break; }
    }
    CHECK(!engine.empty());
    if (engine.empty()) return;
    size_t inHold = 0;
    for (const auto &e : fs::directory_iterator(engine)) {
        const std::string ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".h") continue;
        std::ifstream in(e.path());
        std::string line;
        int n = 0;
        while (std::getline(in, line)) {
            ++n;
            const bool removes = line.find("remove(") != std::string::npos && line.find("fs::remove") == std::string::npos &&
                                 line.find("std::remove") == std::string::npos && line.find("ec)") == std::string::npos;
            if (!removes) continue;
            const bool names = line.find("old") != std::string::npos && (line.find("Hold") != std::string::npos || line.find("hold") != std::string::npos);
            if (e.path().filename() == "hold.cpp") {
                if (line.find("store.remove(key)") != std::string::npos) ++inHold;
                continue;
            }
            if (names) jdtest::fail(__FILE__, __LINE__, e.path().filename().string() + ":" + std::to_string(n) + " removes a hold outside hold.cpp: " + line);
        }
    }
    CHECK_EQ(inHold, size_t(1));
    // The keeper removes through it, and nothing else in hold.cpp calls remove.
    std::ifstream in(engine / "hold.cpp");
    std::ostringstream all;
    all << in.rdbuf();
    const std::string src = all.str();
    size_t calls = 0;
    for (size_t at = src.find("removeHold("); at != std::string::npos; at = src.find("removeHold(", at + 1)) ++calls;
    CHECK(calls >= 2);   // its definition and the keeper's use
}

}  // namespace
