// The mover (engine/cleaner.h): a kill after every step of the crash table with a memory store, two cleaners, a pack put again between the
// plan and the copy or between the copy and the remove, the last look, the wait, the cap, the intent cache, the finished rule and pruning,
// and the grep that keeps one caller for each removal.
#include <filesystem>
#include <fstream>
#include <atomic>
#include <chrono>
#include <functional>
#include <sstream>
#include <thread>
#include "check.h"
#include "cleaner.h"
#include "cleanread.h"
#include "drivekey.h"
#include "gcguard.h"
#include "hold.h"
#include "memstore.h"
#include "pack.h"
#include "policy.h"
#include "protocol.h"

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

// A store that lets a test act at a precise moment: `onSingleList` is called for each listing of exactly one pack key (S7.1 and S7.4);
// `truncateCopies` makes every copy keep only half of the bytes (a half-written trash object).
class Racy : public MemStore {
public:
    std::function<void(const std::string &key, int count)> onSingleList;
    std::function<bool(const std::string &key, int count)> failSingleList;   // true: that listing of one pack key fails (Unavailable)
    std::function<void()> beforeIntentPut, beforeCopy;                       // each is called once, then cleared
    bool truncateCopies = false;
    bool flipCopyTail = false;                       // a copy with the right size and the last byte changed
    jd::Status::Code copyFailsWith = jd::Status::Ok;
    int serviceCalls = 0, failServiceAt = 0;         // the failServiceAt-th call to serviceTime() fails
    int holdLists = 0;
    std::function<void(int count)> afterHoldList;    // called after the count-th listing of gc/hold/ (the answer is already decided)
    std::vector<std::string> *readLog = nullptr;     // when set: "holds" for each listing of gc/hold/, "journals" for each listing of the computers
    std::map<std::string, int> singleLists;
    jd::Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) override {
        if (readLog && prefix == "journal/") readLog->push_back("journals");
        return MemStore::listFolders(prefix, limit);
    }
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &prefix, const std::string &after, size_t limit) override {
        if (prefix == "gc/hold/") {
            const int n = ++holdLists;
            if (readLog) readLog->push_back("holds");
            auto answer = MemStore::listTimed(prefix, after, limit);
            if (afterHoldList && after.empty()) afterHoldList(n);
            return answer;
        }
        if (limit == 1 && prefix.compare(0, 6, "packs/") == 0 && prefix.size() > 6) {
            const int n = ++singleLists[prefix];
            if (onSingleList) onSingleList(prefix, n);
            if (failSingleList && failSingleList(prefix, n)) {
                jd::Result<std::vector<jd::ListedObject>> r;
                r.status = jd::Status::error(jd::Status::Unavailable, "the listing failed");
                return r;
            }
        }
        return MemStore::listTimed(prefix, after, limit);
    }
    jd::Result<int64_t> serviceTime() override {
        if (failServiceAt != 0 && ++serviceCalls == failServiceAt) {
            jd::Result<int64_t> r;
            r.status = jd::Status::error(jd::Status::Unavailable, "no service time");
            return r;
        }
        if (failServiceAt == 0) ++serviceCalls;
        return MemStore::serviceTime();
    }
    jd::Status putIfAbsent(const std::string &key, const jd::Bytes &data) override {
        if (key.compare(0, 10, "gc/intent/") == 0 && beforeIntentPut) {
            auto f = std::move(beforeIntentPut);
            beforeIntentPut = nullptr;
            f();
        }
        return MemStore::putIfAbsent(key, data);
    }
    jd::Status copy(const std::string &from, const std::string &to) override {
        if (beforeCopy) {
            auto f = std::move(beforeCopy);
            beforeCopy = nullptr;
            f();
        }
        if (copyFailsWith != jd::Status::Ok) return jd::Status::error(copyFailsWith, "the copy failed");
        if (!truncateCopies && !flipCopyTail) return MemStore::copy(from, to);
        auto got = get(from);
        if (!got.ok()) return got.status;
        if (truncateCopies) got.value.resize(got.value.size() / 2);
        else got.value.back() ^= 0xFF;
        return put(to, got.value);
    }
};

struct World {
    Racy mem;
    std::shared_ptr<const OwnedCrypto> oc;
    int64_t svc = kNow, local = kNow, clock = kNow;
    struct Made {
        std::string key;
        std::vector<RecipePiece> pieces;
    };
    std::vector<std::string> dead, live;   // pack keys
    std::map<std::string, Bytes> original;
    std::map<std::string, Made> madeDead;
    std::vector<VersionId> v1s;
    DeviceId self = dev(1);

    const DriveCrypto *crypto() const { return oc ? oc->crypto() : nullptr; }
    explicit World(size_t nDead = 3, bool encrypted = false) {
        if (encrypted) {
            KeyResult made = createEncryptedDrive(mem, "pw", kFast);
            oc = OwnedCrypto::make(made.drive.key);
        }
        mem.serviceClock = [this] { return svc; };
        mem.modifiedClock = [this] { return clock; };
        clock = kNow - 400 * kDay;
        CHECK(writePolicy(mem, crypto(), dev(1), 30, true).ok());
        for (size_t i = 0; i < nDead; ++i) {
            Made a = pack("the first version of file " + std::to_string(i), kNow - 300 * kDay + int64_t(i));
            Made b = pack("the second version of file " + std::to_string(i), kNow - 250 * kDay + int64_t(i));
            VersionId v1 = put("f" + std::to_string(i), a, VersionId(), kNow - 300 * kDay, {a.key});
            put("f" + std::to_string(i), b, v1, kNow - 250 * kDay, {b.key});
            v1s.push_back(v1);
            dead.push_back(a.key);
            live.push_back(b.key);
            madeDead[a.key] = a;
        }
        Made big = pack(std::string(400000, 'x') + "big", kNow - 200 * kDay);   // keeps the dead packs under the 20 percent cap
        put("big", big, VersionId(), kNow - 200 * kDay, {big.key});
        live.push_back(big.key);
        for (int i = 0; i < 20; ++i) pack({"pad" + std::to_string(i)}, kNow - 1000 + i);   // the newest 20 are never planned
        std::sort(dead.begin(), dead.end());
        clock = kNow;
    }
    // One more file with an old first version in a pack of its own (the pack is a candidate again); the clock is put back.
    std::string addDeadPair(const std::string &name) {
        const int64_t keep = clock;
        Made a = pack("the first version of " + name, kNow - 290 * kDay);
        Made b = pack("the second version of " + name, kNow - 240 * kDay);
        VersionId v1 = put(name, a, VersionId(), kNow - 290 * kDay, {a.key});
        put(name, b, v1, kNow - 240 * kDay, {b.key});
        dead.push_back(a.key);
        live.push_back(b.key);
        madeDead[a.key] = a;
        std::sort(dead.begin(), dead.end());
        clock = keep;
        return a.key;
    }
    Made pack(const std::string &text, int64_t t) {
        clock = t;
        Bytes piece(text.begin(), text.end());
        Fingerprint f = pieceFingerprint(crypto(), piece.data(), piece.size());
        PackEntry e;
        e.fp = f;
        e.offset = 0;
        Bytes stored = piece;
        if (crypto()) stored = seal(*crypto()->key, Purpose::Pieces, piece, Bytes(f.begin(), f.end()));
        e.length = uint32_t(stored.size());
        Bytes body = stored;
        std::vector<PackEntry> entries{e};
        sealPack(body, entries, crypto());
        Made m;
        m.key = packKeyFor(body);
        m.pieces.push_back({f, uint32_t(piece.size())});
        CHECK(mem.put(m.key, body).ok());
        original[m.key] = body;
        return m;
    }
    VersionId put(const std::string &path, const Made &content, VersionId base, int64_t t, std::vector<std::string> packs = {}) {
        clock = t;
        JournalWriter w(mem, self, "computer one", 1, 0, crypto());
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
        return VersionId{self, b.value.sequence, 0};
    }
    void advance(int64_t seconds) {
        svc += seconds;
        local += seconds;
        clock = svc;
    }
    CleanerConfig config(const DeviceId &who) {
        CleanerConfig c;
        c.store = &mem;
        c.crypto = crypto();
        c.self = who;
        c.localClock = [this] { return local; };
        c.settleOwn = [] { return true; };
        return c;
    }
    bool inPacks(const std::string &k) { return mem.objects.count(k) != 0; }
    std::vector<std::string> trashOf(const std::string &packKey) {
        std::vector<std::string> out;
        const std::string pre = trashKeyFor(packKey) + ".";
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, pre.size(), pre) == 0) out.push_back(kv.first);
        return out;
    }
    size_t intents() {
        size_t n = 0;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 10, "gc/intent/") == 0) ++n;
        return n;
    }
    // Nothing is ever in neither place, whatever moment this is asked, and what is there is the bytes that were put.
    void expectNoneLost() {
        for (const auto &kv : original) {
            if (inPacks(kv.first)) {
                if (mem.objects[kv.first] != kv.second) jdtest::fail(__FILE__, __LINE__, "a pack in packs/ has other bytes: " + kv.first);
                continue;
            }
            bool good = false;
            for (const std::string &tk : trashOf(kv.first)) good = good || mem.objects[tk] == kv.second;
            if (!good) jdtest::fail(__FILE__, __LINE__, "a pack is in neither packs/ nor trash/ with its own bytes: " + kv.first);
        }
    }
    // The end of a sweep: each dead pack is out of packs/ with an identical copy in trash/, each live pack untouched.
    void expectSwept() {
        for (const std::string &k : dead) {
            CHECK(!inPacks(k));
            const auto t = trashOf(k);
            CHECK(!t.empty());
            for (const std::string &tk : t) CHECK(mem.objects[tk] == original[k]);
        }
        for (const std::string &k : live) CHECK(inPacks(k));
    }
    // Writes the intent, passes the wait.
    CleanerReport intentThenWait(Cleaner &c) {
        CleanerReport r = c.run();
        advance(8 * kDay);
        return r;
    }
};

using O = CleanerReport::Outcome;

}  // namespace

// ---- the whole sweep ----

TEST(cleaner_writes_an_intent_waits_then_moves_each_pack_through_trash) {
    for (bool encrypted : {false, true}) {
        World w(3, encrypted);
        Cleaner c(w.config(w.self));
        CleanerReport r = c.run();
        CHECK(r.outcome == O::IntentWritten);
        CHECK_EQ(r.intentsWritten, size_t(1));
        CHECK_EQ(w.intents(), size_t(1));
        for (const std::string &k : w.dead) CHECK(w.inPacks(k));   // S3 writes nothing else
        CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 1);
        CHECK(c.run().outcome == O::Waiting);   // nothing before the wait
        w.advance(6 * kDay);
        CHECK(c.run().outcome == O::Waiting);
        w.advance(2 * kDay);
        CleanerReport e = c.run();
        CHECK(e.outcome == O::Executed);
        CHECK_EQ(e.removed, size_t(3));
        CHECK_EQ(e.copied, size_t(3));
        CHECK_EQ(e.verified, size_t(3));
        w.expectSwept();
        for (const std::string &k : w.dead) CHECK_EQ(w.trashOf(k).size(), size_t(1));
        CHECK(c.run().outcome == O::Idle);   // the next run finds the intent finished and nothing to plan
    }
}

TEST(cleaner_the_intent_records_every_pack_and_the_retention) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    auto got = listIntents(w.mem, nullptr);
    CHECK(got.ok());
    CHECK_EQ(got.value.intents.size(), size_t(1));
    const IntentBody &b = got.value.intents[0].body;
    CHECK_EQ(b.packs.size(), size_t(3));
    CHECK_EQ(b.effectiveDays, uint64_t(30));
    CHECK_EQ(b.serviceTime, kNow);
    CHECK(!b.proofs.empty() && b.proofs[0].device == w.self && b.proofs[0].lastBatch == 7);
    for (const IntentPack &p : b.packs) {
        CHECK(w.original.count(packKeyOfName(p.name)) == 1);
        CHECK_EQ(p.bytes, uint64_t(w.original[packKeyOfName(p.name)].size()));
        CHECK(p.modified != kNoTime && p.modified < kNow - 200 * kDay);
    }
}

TEST(cleaner_a_computer_that_has_not_settled_writes_no_intent) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    cfg.settleOwn = [] { return false; };
    Cleaner c(cfg);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::NotSettled);
    CHECK_EQ(w.intents(), size_t(0));
}

TEST(cleaner_a_refused_plan_writes_and_removes_nothing) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    cfg.listAfterWriteProven = false;
    Cleaner c(cfg);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Refused && r.isRefused && r.refused.why == Why::ListNotProven);
    CHECK_EQ(w.intents(), size_t(0));
}

// ---- the wait: both clocks ----

TEST(cleaner_waits_on_both_clocks) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.mem.serviceClock = [&w] { return w.svc + 8 * kDay; };   // the service jumped; this computer's own clock did not
    CHECK(c.run().outcome == O::Waiting);
    w.mem.serviceClock = [&w] { return w.svc; };
    w.local += 8 * kDay;   // this computer's clock jumped; the service's did not
    CHECK(c.run().outcome == O::Waiting);
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
    CHECK(w.trashOf(w.dead[0]).empty());
}

// ---- every kill point ----

namespace {
// Kills at the n-th call of a hook, then a fresh Cleaner (no local state) finishes the sweep.
void killAt(const char *which, int n, bool encrypted = false) {
    World w(3, encrypted);
    int calls = 0;
    CleanerConfig cfg = w.config(w.self);
    auto counter = [&] { return ++calls == n; };
    const std::string h = which;
    if (h == "intent") cfg.hooks.stopAfterIntent = counter;
    if (h == "copy") cfg.hooks.stopAfterCopy = counter;
    if (h == "verify") cfg.hooks.stopAfterVerify = counter;
    if (h == "remove") cfg.hooks.stopAfterRemove = counter;
    Cleaner first(cfg);
    CleanerReport r = first.run();
    if (h == "intent") {
        CHECK(r.outcome == O::Stopped);
        CHECK_EQ(w.intents(), size_t(1));
        for (const std::string &k : w.dead) CHECK(w.inPacks(k) && w.trashOf(k).empty());   // only the intent
        GcGuard g(w.mem, w.crypto());
        for (const std::string &k : w.dead) {
            auto b = g.nameBlocked(k);   // writers see the named packs and block them
            CHECK(b.ok() && b.value);
        }
    } else {
        w.advance(8 * kDay);
        r = first.run();
        CHECK(r.outcome == O::Stopped);
        w.expectNoneLost();
        const std::string &x = w.dead[size_t(n - 1)];
        if (h == "copy" || h == "verify") {
            CHECK(w.inPacks(x));            // pack in both
            CHECK_EQ(w.trashOf(x).size(), size_t(1));
            GcGuard g(w.mem, w.crypto());
            auto s = g.packState(x);
            CHECK(s.ok() && s.value == GcGuard::PackState::Held);   // absent for decisions, still readable
        }
        if (h == "remove") {
            CHECK(!w.inPacks(x));           // trash only
            CHECK_EQ(w.trashOf(x).size(), size_t(1));
        }
    }
    // The next run starts from the bucket alone.
    std::string firstTrashKey;
    int64_t firstTrashModified = 0;
    if (h == "copy" || h == "verify") {
        firstTrashKey = w.trashOf(w.dead[size_t(n - 1)])[0];
        firstTrashModified = w.mem.modified[firstTrashKey] = 12345;   // a mark: a rewrite of this key would move it
    }
    Cleaner second(w.config(w.self));
    CleanerReport e = second.run();
    if (h == "intent") {
        CHECK(e.outcome == O::Waiting);
        w.advance(8 * kDay);
        e = second.run();
    }
    CHECK(e.outcome == O::Executed || e.outcome == O::Idle);
    w.expectNoneLost();
    w.expectSwept();
    if (!firstTrashKey.empty()) {
        CHECK(w.mem.objects.count(firstTrashKey) == 1);
        CHECK_EQ(w.mem.modified[firstTrashKey], firstTrashModified);   // never written twice
        CHECK_EQ(w.trashOf(w.dead[size_t(n - 1)]).size(), size_t(2));   // the resumed copy has a key of its own
    }
    if (h == "remove")
        for (const std::string &k : w.dead) CHECK_EQ(w.trashOf(k).size(), size_t(1));   // a removed pack is not copied again
}
}  // namespace

TEST(cleaner_kill_after_the_intent) { killAt("intent", 1); }
TEST(cleaner_kill_after_each_copy) { for (int n = 1; n <= 3; ++n) killAt("copy", n); }
TEST(cleaner_kill_after_each_verify) { for (int n = 1; n <= 3; ++n) killAt("verify", n); }
TEST(cleaner_kill_after_each_remove) { for (int n = 1; n <= 3; ++n) killAt("remove", n); }
TEST(cleaner_kill_on_an_encrypted_drive) {
    killAt("copy", 2, true);
    killAt("remove", 1, true);
}

// ---- two cleaners ----

TEST(cleaner_two_cleaners_never_share_an_intent_or_a_trash_key) {
    World w(3);
    Cleaner a(w.config(dev(1))), b(w.config(dev(2)));
    CHECK(a.run().outcome == O::IntentWritten);
    CHECK(b.run().outcome == O::IntentWritten);
    CHECK_EQ(w.intents(), size_t(2));
    w.advance(8 * kDay);
    bool injected = false;
    CleanerConfig cfg = w.config(dev(1));
    CleanerReport inner;
    cfg.hooks.stopAfterCopy = [&] {
        if (!injected) {   // A has copied the first pack and not removed it: B runs its whole sweep now
            injected = true;
            inner = b.run();
        }
        return false;
    };
    Cleaner a2(cfg);
    CleanerReport r = a2.run();
    CHECK(inner.outcome == O::Executed && inner.removed == 3);
    CHECK(r.outcome == O::Executed || r.outcome == O::Idle);
    CHECK_EQ(r.removed, size_t(0));   // B removed everything first: A's S7.4 finds the first pack gone and its S7.1 the others
    CHECK(r.skipped >= 3);
    w.expectSwept();
    size_t twice = 0;
    for (const std::string &k : w.dead) {
        const auto t = w.trashOf(k);
        CHECK(!t.empty() && t.size() <= 2);
        if (t.size() == 2) {
            ++twice;
            CHECK(t[0] != t[1]);   // each cleaner's own key
            CHECK(t[0].find(toHex(dev(1))) != std::string::npos || t[1].find(toHex(dev(1))) != std::string::npos);
            CHECK(t[0].find(toHex(dev(2))) != std::string::npos || t[1].find(toHex(dev(2))) != std::string::npos);
        }
    }
    CHECK_EQ(twice, size_t(1));
}

TEST(cleaner_both_cleaners_pass_the_check_and_both_copy_and_remove) {
    World w(1);
    Cleaner a(w.config(dev(1))), b(w.config(dev(2)));
    CHECK(a.run().outcome == O::IntentWritten);
    CHECK(b.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    // B runs completely inside A's S7.2/S7.3 window: A's own re-list then finds the pack gone.
    CleanerConfig cfg = w.config(dev(1));
    bool done = false;
    cfg.hooks.stopAfterVerify = [&] {
        if (!done) { done = true; CHECK(b.run().outcome == O::Executed); }
        return false;
    };
    Cleaner a2(cfg);
    CleanerReport r = a2.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(w.trashOf(w.dead[0]).size(), size_t(2));
    w.expectSwept();
}

// ---- a pack put again ----

namespace {
// The pack is put again (same bytes, a new LastModified) at the n-th single-key listing of it (1: S7.1, 2: S7.4).
void rePutAt(int when) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    const std::string x = w.dead[0];
    w.mem.onSingleList = [&](const std::string &key, int count) {
        if (key == x && count == when) {
            w.clock = w.svc + 5;
            CHECK(w.mem.put(x, w.original[x]).ok());
        }
    };
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Executed);
    CHECK_EQ(r.removed, size_t(2));
    CHECK_EQ(r.skipped, size_t(1));
    CHECK(w.inPacks(x));   // left alone
    CHECK(w.inPacks(x) && w.mem.objects[x] == w.original[x]);
    if (when == 1) CHECK(w.trashOf(x).empty());     // between plan and copy: nothing was copied
    if (when == 2) CHECK_EQ(w.trashOf(x).size(), size_t(1));   // between copy and remove: the copy stays, the pack stays
    for (size_t i = 1; i < w.dead.size(); ++i) CHECK(!w.inPacks(w.dead[i]));
}
}  // namespace

TEST(cleaner_a_pack_put_again_between_plan_and_copy_is_skipped) { rePutAt(1); }
TEST(cleaner_a_pack_put_again_between_copy_and_remove_is_skipped) { rePutAt(2); }

TEST(cleaner_a_pack_put_again_before_the_new_plan_is_not_in_it) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CHECK(w.mem.put(w.dead[1], w.original[w.dead[1]]).ok());   // a new LastModified
    CleanerReport r = c.run();
    CHECK_EQ(r.removed, size_t(2));
    CHECK(w.inPacks(w.dead[1]) && w.trashOf(w.dead[1]).empty());
}

TEST(cleaner_a_pack_with_another_size_at_the_same_time_is_skipped) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    const std::string x = w.dead[0];
    const int64_t at = w.mem.modified[x];
    w.mem.onSingleList = [&](const std::string &key, int count) {
        if (key == x && count == 1) {
            Bytes longer = w.original[x];
            longer.push_back(0);
            w.mem.objects[x] = longer;   // another size, the very same LastModified
            w.mem.modified[x] = at;
        }
    };
    CleanerReport r = c.run();
    CHECK_EQ(r.removed, size_t(2));
    CHECK(w.inPacks(x) && w.trashOf(x).empty());
}

TEST(cleaner_a_copy_that_does_not_verify_leaves_the_pack) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    w.mem.truncateCopies = true;
    CleanerReport r = c.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.copied, size_t(3));
    CHECK_EQ(r.verified, size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k) && w.mem.objects[k] == w.original[k]);
}

TEST(cleaner_a_pack_newer_than_the_intent_is_skipped) {
    World w(3);
    // An intent by hand whose time is before the pack's LastModified.
    IntentBody b;
    b.serviceTime = kNow - 301 * kDay;
    b.localTime = kNow - 301 * kDay;
    b.effectiveDays = 30;
    const std::string x = w.dead[0];
    Fingerprint f;
    CHECK(packNameOfKey(x, f));
    b.packs.push_back({f, w.mem.modified[x], uint64_t(w.original[x].size())});
    CHECK(w.mem.put(intentKey(w.self, 1), encodeIntent(b, w.self, 1, w.crypto())).ok());
    Cleaner c(w.config(w.self));
    CleanerReport r = c.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK(w.inPacks(x) && w.trashOf(x).empty());
}

// ---- the retention, the journals, the last look ----

TEST(cleaner_a_retention_that_grew_voids_the_intent) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(1 * kDay);
    CHECK(writePolicy(w.mem, w.crypto(), dev(1), 365).ok());
    w.advance(7 * kDay);
    CleanerReport r = c.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.voided, size_t(1));
    CHECK(r.outcome == O::Idle);   // the same run plans again under the new retention: nothing is dead
    CHECK_EQ(r.intentsDropped, size_t(1));   // it never moved a pack: it is removed at once, so it blocks no name
    CHECK_EQ(w.intents(), size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k) && w.trashOf(k).empty());
}

TEST(cleaner_a_journal_that_grew_during_the_wait_does_not_void_the_intent) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(3 * kDay);
    World::Made z = w.pack("a new file", w.svc);
    w.put("z", z, VersionId(), w.svc, {z.key});
    w.advance(5 * kDay);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Executed);
    CHECK_EQ(r.removed, size_t(3));   // (R4 step 4: the intersection, not "any growth voids it")
}

TEST(cleaner_a_new_batch_between_two_batches_of_packs_is_looked_at_again) {
    World w(25);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig cfg = w.config(w.self);
    int removes = 0;
    bool wrote = false;
    cfg.hooks.stopAfterRemove = [&] {
        if (++removes == int(kCleanBatchPacks) && !wrote) {
            wrote = true;
            World::Made z = w.pack("a newer file", w.svc);
            w.put("z", z, VersionId(), w.svc, {z.key});
        }
        return false;
    };
    Cleaner c2(cfg);
    CleanerReport r = c2.run();
    CHECK(r.outcome == O::Executed);
    CHECK_EQ(r.removed, size_t(25));   // the second round re-planned and finished
    bool saw = false;
    for (const std::string &l : r.log) saw = saw || l.find("a new batch") != std::string::npos;
    CHECK(saw);
    w.expectSwept();
}

TEST(cleaner_a_hold_between_two_batches_protects_what_it_names) {
    World w(25);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig cfg = w.config(w.self);
    int removes = 0;
    bool wrote = false;
    cfg.hooks.stopAfterRemove = [&] {
        if (++removes == int(kCleanBatchPacks) && !wrote) {
            wrote = true;
            HoldBody hb;
            hb.serviceTime = w.svc;
            hb.versions = w.v1s;   // a restore that will read every first version
            w.clock = w.svc;
            CHECK(w.mem.put(holdKey(dev(3), 1), encodeHold(hb, dev(3), 1, w.crypto())).ok());
        }
        return false;
    };
    Cleaner c2(cfg);
    CleanerReport r = c2.run();
    CHECK_EQ(r.removed, size_t(20));   // the second batch was not taken: its packs hold pieces a hold names
    size_t left = 0;
    for (const std::string &k : w.dead) left += w.inPacks(k) ? 1 : 0;
    CHECK_EQ(left, size_t(5));
    bool saw = false;
    for (const std::string &l : r.log) saw = saw || l.find("hold") != std::string::npos;
    CHECK(saw);
    w.expectNoneLost();
}

// ---- the codec and the cap ----

namespace {
IntentBody sampleBody() {
    IntentBody b;
    b.serviceTime = 1800000000;
    b.localTime = 1800000123;
    b.effectiveDays = 30;
    for (uint8_t i = 1; i <= 3; ++i) {
        Fingerprint f{};
        for (size_t j = 0; j < f.size(); ++j) f[j] = uint8_t(i + j);
        b.packs.push_back({f, 1700000000 + i, uint64_t(1000) * i});
    }
    b.proofs = {{dev(1), 7}, {dev(2), 12345678901ULL}};
    return b;
}
bool sameBody(const IntentBody &a, const IntentBody &b) {
    return a.serviceTime == b.serviceTime && a.localTime == b.localTime && a.effectiveDays == b.effectiveDays && a.packs == b.packs && a.proofs == b.proofs;
}
}  // namespace

TEST(cleaner_codec_v2_round_trips_plain_and_sealed) {
    const IntentBody b = sampleBody();
    auto plain = decodeIntent(encodeIntent(b, dev(1), 3, nullptr), dev(1), 3, nullptr);
    CHECK(plain.ok() && sameBody(plain.value, b));
    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    const Bytes sealed = encodeIntent(b, dev(1), 3, oc->crypto());
    auto open = decodeIntent(sealed, dev(1), 3, oc->crypto());
    CHECK(open.ok() && sameBody(open.value, b));
    CHECK(!decodeIntent(sealed, dev(1), 4, oc->crypto()).ok());   // bound to its key
    IntentBody forever = b;
    forever.effectiveDays = kForeverDays;
    auto f = decodeIntent(encodeIntent(forever, dev(1), 3, nullptr), dev(1), 3, nullptr);
    CHECK(f.ok() && f.value.effectiveDays == kForeverDays);
}

TEST(cleaner_codec_v2_truncated_is_refused_at_every_length) {
    const Bytes plain = encodeIntent(sampleBody(), dev(1), 3, nullptr);
    for (size_t cut = 0; cut < plain.size(); ++cut) CHECK(!decodeIntent(Bytes(plain.begin(), plain.begin() + std::ptrdiff_t(cut)), dev(1), 3, nullptr).ok());
    Bytes longer = plain;
    longer.push_back(0);
    CHECK(!decodeIntent(longer, dev(1), 3, nullptr).ok());
}

TEST(cleaner_codec_version_1_bytes_are_unreadable) {
    // A version-1 body as the first build wrote it: bare 32-byte packs and bare batch numbers.
    Bytes v1 = {'J', 'D', 'I', 'N', 'T', 'N', 0x1A, '\n', 1};
    auto u64 = [&](uint64_t v) { for (int i = 0; i < 8; ++i) v1.push_back(uint8_t(v >> (8 * i))); };
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) v1.push_back(uint8_t(v >> (8 * i))); };
    u64(1800000000);
    u64(1800000000);
    u32(1);
    for (int i = 0; i < 32; ++i) v1.push_back(uint8_t(i));
    u32(1);
    u64(4);
    auto r = decodeIntent(v1, dev(1), 1, nullptr);
    CHECK(!r.ok());
    // ...so a drive holding one blocks every pack (the guard's safe side).
    MemStore mem;
    CHECK(mem.put(intentKey(dev(1), 1), v1).ok());
    auto listed = listIntents(mem, nullptr);
    CHECK(listed.ok() && listed.value.intents.empty() && listed.value.unreadable == 1);
    GcGuard g(mem, nullptr);
    mem.objects["packs/" + std::string(64, 'a')] = Bytes{1};
    auto st = g.packState("packs/" + std::string(64, 'a'));
    CHECK(st.ok() && st.value == GcGuard::PackState::Held);
}

TEST(cleaner_codec_an_intent_over_the_cap_is_refused_at_write) {
    IntentBody b;
    Fingerprint f{};
    b.packs.assign(kMaxIntentPacks, IntentPack(f, 1, 1));
    const Bytes ok = encodeIntent(b, dev(1), 1, nullptr);
    CHECK(!ok.empty());
    CHECK(ok.size() < kMaxIntentBytes);
    CHECK(decodeIntent(ok, dev(1), 1, nullptr).ok());
    b.packs.push_back(IntentPack(f, 1, 1));
    CHECK(encodeIntent(b, dev(1), 1, nullptr).empty());
    IntentBody p;
    p.proofs.assign(kMaxIntentProofs + 1, IntentProof());
    CHECK(encodeIntent(p, dev(1), 1, nullptr).empty());
}

TEST(cleaner_a_plan_of_45000_packs_is_three_intents_under_the_cap) {
    Plan plan;
    plan.serviceNow = kNow;
    plan.effectiveDays = 30;
    plan.lastBatch[dev(1)] = 9;
    for (size_t i = 0; i < 45000; ++i) {
        Fingerprint f{};
        f[0] = uint8_t(i);
        f[1] = uint8_t(i >> 8);
        f[2] = uint8_t(i >> 16);
        plan.packs.push_back({packKeyOfName(f), 1700000000, 100});
    }
    const auto bodies = intentBodies(plan, kNow);
    CHECK_EQ(bodies.size(), size_t(3));
    size_t total = 0;
    for (const IntentBody &b : bodies) {
        CHECK(b.packs.size() <= kMaxIntentPacks);
        CHECK(!encodeIntent(b, dev(1), 1, nullptr).empty());
        CHECK_EQ(b.effectiveDays, uint64_t(30));
        total += b.packs.size();
    }
    CHECK_EQ(total, size_t(45000));
}

TEST(cleaner_trash_keys_carry_the_intent_and_the_attempt) {
    const std::string pk = "packs/" + std::string(64, 'b');
    const std::string ik = intentKey(dev(1), 2);
    const std::string t = trashKeyFor(pk, ik, 3);
    CHECK(t == "trash/" + std::string(64, 'b') + "." + toHex(dev(1)) + "-00000002.3");
    CHECK(packKeyOfTrashKey(t) == pk);
    CHECK(packKeyOfTrashKey(trashKeyFor(pk)) == pk);
    CHECK(packKeyOfTrashKey("gc/x").empty());
    MemStore mem;
    CHECK(mem.put(t, Bytes{1}).ok());
    auto l = listTrash(mem);
    CHECK(l.ok() && l.value == std::set<std::string>({pk}));
}

// ---- the cache ----

TEST(cleaner_the_intent_cache_reads_each_key_once) {
    MemStore mem;
    mem.serviceClock = [] { return kNow; };
    CountingStore counted(mem);
    for (uint64_t n = 1; n <= 3; ++n) CHECK(mem.put(intentKey(dev(1), n), encodeIntent(sampleBody(), dev(1), n, nullptr)).ok());
    IntentCache cache;
    auto first = listIntents(counted, nullptr, std::string(), &cache);
    CHECK(first.ok() && first.value.intents.size() == 3);
    CHECK_EQ(counted.ranges.load(), 3);
    auto second = listIntents(counted, nullptr, std::string(), &cache);
    CHECK(second.ok() && second.value.intents.size() == 3);
    CHECK_EQ(counted.ranges.load(), 3);   // no second read
    CHECK(second.value.intents[1].body.packs == sampleBody().packs);
    CHECK(second.value.intents[1].modified != kNoTime);
    // A new key is the only one read; a key gone from the bucket leaves the cache.
    CHECK(mem.put(intentKey(dev(1), 4), encodeIntent(sampleBody(), dev(1), 4, nullptr)).ok());
    mem.remove(intentKey(dev(1), 1));
    auto third = listIntents(counted, nullptr, std::string(), &cache);
    CHECK(third.ok() && third.value.intents.size() == 3);
    CHECK_EQ(counted.ranges.load(), 4);
    CHECK_EQ(cache.size(), size_t(3));
    // Without a cache every call reads every key.
    auto plain = listIntents(counted, nullptr);
    CHECK(plain.ok());
    CHECK_EQ(counted.ranges.load(), 7);
    // The guard shares it.
    GcGuard g(counted, nullptr, &cache);
    CHECK(g.nameBlocked("packs/" + std::string(64, 'c')).ok());
    CHECK_EQ(counted.ranges.load(), 7);
}

TEST(cleaner_an_unreadable_intent_is_not_cached_so_a_repair_is_seen) {
    MemStore mem;
    CHECK(mem.put(intentKey(dev(1), 1), Bytes{1, 2, 3}).ok());
    IntentCache cache;
    auto a = listIntents(mem, nullptr, std::string(), &cache);
    CHECK(a.ok() && a.value.unreadable == 1 && cache.size() == 0);
    CHECK(mem.put(intentKey(dev(1), 1), encodeIntent(sampleBody(), dev(1), 1, nullptr)).ok());
    auto b = listIntents(mem, nullptr, std::string(), &cache);
    CHECK(b.ok() && b.value.unreadable == 0 && b.value.intents.size() == 1);
}

// ---- finished, and pruning ----

TEST(cleaner_an_intent_is_finished_when_no_named_pack_is_there_with_its_time) {
    IntentBody b = sampleBody();
    std::map<std::string, int64_t> now;
    CHECK(intentFinished(b, now));   // all gone
    now[packKeyOfName(b.packs[1].name)] = b.packs[1].modified;
    CHECK(!intentFinished(b, now));   // one is still there as recorded
    now[packKeyOfName(b.packs[1].name)] = b.packs[1].modified + 1;
    CHECK(intentFinished(b, now));    // put again: void
}

TEST(cleaner_finished_intents_are_pruned_after_the_retention_plus_90_days_by_their_author) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    // A second computer's intent, finished too (it names a pack that is not there).
    IntentBody other;
    other.serviceTime = kNow - 1000 * kDay;
    other.localTime = other.serviceTime;
    other.effectiveDays = 30;
    Fingerprint gone{};
    gone[0] = 9;
    other.packs.push_back({gone, 5, 5});
    CHECK(w.mem.put(intentKey(dev(2), 1), encodeIntent(other, dev(2), 1, w.crypto())).ok());
    w.mem.setModified(intentKey(dev(2), 1), kNow - 1000 * kDay);
    w.advance(8 * kDay);
    CHECK(c.run().outcome == O::Executed);
    const int64_t written = kNow;
    // 30 days of retention plus 90 days after the intent was written: not one second earlier.
    w.advance(written + 120 * kDay - w.svc);
    CleanerReport early = c.run();
    CHECK_EQ(early.pruned, size_t(0));
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 1);
    w.advance(1);
    CleanerReport r = c.run();
    CHECK_EQ(r.pruned, size_t(1));
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 0);
    CHECK(w.mem.objects.count(intentKey(dev(2), 1)) == 1);   // not this computer's: left to its author
}

TEST(cleaner_an_unfinished_intent_is_never_pruned) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    w.mem.copyFailsWith = Status::AccessRefused;   // every pack is skipped: the intent stays unfinished
    CHECK(c.run().outcome == O::Idle);
    w.advance(600 * kDay);
    CleanerReport r = c.run();
    CHECK_EQ(r.pruned, size_t(0));
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 1);
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
}

TEST(cleaner_a_forever_drive_never_prunes) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CHECK(c.run().outcome == O::Executed);
    CHECK(writePolicy(w.mem, w.crypto(), dev(1), kForeverDays).ok());
    w.advance(2000 * kDay);
    CHECK_EQ(c.run().pruned, size_t(0));
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 1);
}

// ---- trash removal, for the sweep ----

TEST(cleaner_a_trash_copy_is_removed_only_as_judged) {
    MemStore mem;
    const std::string k = "trash/" + std::string(64, 'd') + ".x.1";
    mem.serviceClock = [] { return kNow; };
    CHECK(mem.put(k, Bytes{1}).ok());
    mem.setModified(k, 100);
    auto changed = removeTrashCopy(mem, k, 99);   // a sweep judged an older object under this key
    CHECK(changed.ok() && !changed.value);
    CHECK(mem.objects.count(k) == 1);
    auto none = removeTrashCopy(mem, k, kNoTime);
    CHECK(none.ok() && !none.value && mem.objects.count(k) == 1);
    auto done = removeTrashCopy(mem, k, 100);
    CHECK(done.ok() && done.value && mem.objects.count(k) == 0);
    auto absent = removeTrashCopy(mem, k, 100);
    CHECK(absent.ok() && !absent.value);
}

// ---- the review's fixes ----

// MUST 1: an intent that could move nothing blocks a new intent; the next run tries it again.
TEST(cleaner_no_new_intent_while_an_unfinished_one_moved_nothing) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    w.mem.copyFailsWith = Status::AccessRefused;
    for (int i = 0; i < 3; ++i) {
        CleanerReport r = c.run();
        CHECK(r.outcome == O::Idle);
        CHECK_EQ(r.removed, size_t(0));
        CHECK_EQ(r.intentsWritten, size_t(0));
        CHECK_EQ(w.intents(), size_t(1));
        bool said = false;
        for (const std::string &l : r.log) said = said || l.find("tried again on the next run") != std::string::npos;
        CHECK(said);
    }
    w.mem.copyFailsWith = Status::Ok;
    CleanerReport e = c.run();   // the old intent is the one that runs
    CHECK(e.outcome == O::Executed);
    CHECK_EQ(e.removed, size_t(3));
    CHECK_EQ(w.intents(), size_t(1));
    w.expectSwept();
}

// MUST 2: nothing deletable left and nothing moved: removed at once. (The retention test above checks the void case.)
TEST(cleaner_an_intent_whose_packs_became_live_and_moved_nothing_is_removed_at_once) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(1 * kDay);
    int i = 0;
    for (const std::string &k : w.dead) w.put("again" + std::to_string(i++), w.madeDead[k], VersionId(), w.svc, {k});   // a new batch uses the old pieces
    w.advance(7 * kDay);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Idle);
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.intentsDropped, size_t(1));
    CHECK_EQ(w.intents(), size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k) && w.trashOf(k).empty());
}

// MUST 2: a partly moved intent whose rest left the plan is finished: it blocks no new intent, and it is pruned at the normal age.
TEST(cleaner_a_partly_moved_intent_whose_rest_left_the_plan_is_finished_then_pruned) {
    World w(25);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig cfg = w.config(w.self);
    int removes = 0;
    cfg.hooks.stopAfterRemove = [&] { return ++removes == int(kCleanBatchPacks); };
    Cleaner killed(cfg);
    CHECK(killed.run().outcome == O::Stopped);
    int i = 0;
    for (const std::string &k : w.dead)
        if (w.inPacks(k)) w.put("again" + std::to_string(i++), w.madeDead[k], VersionId(), w.svc, {k});   // the five that are left are used again
    CHECK_EQ(i, 5);
    const std::string fresh = w.addDeadPair("brand new");
    w.advance(1 * kDay);
    Cleaner c2(w.config(w.self));
    CleanerReport r = c2.run();
    CHECK(r.outcome == O::IntentWritten);   // the old intent did not block it
    CHECK_EQ(w.intents(), size_t(2));
    CHECK(w.mem.objects.count(intentKey(w.self, 2)) == 1);
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 1);   // it moved packs, so it stays as a record
    w.advance(8 * kDay);
    CHECK(c2.run().outcome == O::Executed);   // the new one runs
    CHECK(!w.inPacks(fresh));
    w.advance(121 * kDay);
    CleanerReport p = c2.run();
    CHECK(p.pruned >= size_t(1));
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 0);
    w.expectNoneLost();
}

// MUST 3: the wait counts from the intent object's LastModified and from this computer's clock at the put, not from the gather.
TEST(cleaner_the_wait_counts_from_the_put_on_the_service_clock) {
    World w(3);
    w.mem.beforeIntentPut = [&] { w.svc += 1800; w.clock = w.svc; };   // the service's clock is half an hour on when the put lands
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.local = kNow + 1800;
    w.svc = w.local + 7 * kDay - 1800;   // 7 days after the gather, 7 days less half an hour after the put
    w.local = w.svc;
    w.clock = w.svc;
    CHECK(c.run().outcome == O::Waiting);
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
    w.svc += 1799;
    w.local = w.svc;
    CHECK(c.run().outcome == O::Waiting);
    w.svc += 1;
    w.local = w.svc;
    CHECK(c.run().outcome == O::Executed);
}

TEST(cleaner_the_wait_counts_from_the_put_on_this_computers_clock) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    cfg.settleOwn = [&] { w.local += 1800; return true; };   // this computer's clock is half an hour on by the time it puts
    Cleaner c(cfg);
    CHECK(c.run().outcome == O::IntentWritten);
    w.svc = kNow + 7 * kDay;   // 7 days after the gather and the put on the service's clock
    w.clock = w.svc;
    w.local = kNow + 7 * kDay;   // 7 days after the gather, 7 days less half an hour after the put
    CHECK(c.run().outcome == O::Waiting);
    w.local += 1799;
    CHECK(c.run().outcome == O::Waiting);
    w.local += 1;
    CHECK(c.run().outcome == O::Executed);
}

TEST(cleaner_seven_days_exactly_on_each_clock) {
    {
        World w(3);
        Cleaner c(w.config(w.self));
        CHECK(c.run().outcome == O::IntentWritten);
        w.svc += 7 * kDay - 1;
        w.local += 7 * kDay;
        CHECK(c.run().outcome == O::Waiting);
        w.svc += 1;
        CHECK(c.run().outcome == O::Executed);
    }
    {
        World w(3);
        Cleaner c(w.config(w.self));
        CHECK(c.run().outcome == O::IntentWritten);
        w.svc += 7 * kDay;
        w.local += 7 * kDay - 1;
        CHECK(c.run().outcome == O::Waiting);
        w.local += 1;
        CHECK(c.run().outcome == O::Executed);
    }
}

// MUST 5
TEST(cleaner_removeTrashCopy_refuses_a_key_outside_trash) {
    MemStore mem;
    mem.serviceClock = [] { return kNow; };
    for (const std::string &k : {"packs/" + std::string(64, 'a'), std::string("gc/intent/x"), std::string("gc/hold/y"), std::string("trashy/z"), std::string("trash")}) {
        CHECK(mem.put(k, Bytes{1}).ok());
        mem.setModified(k, 100);
        auto r = removeTrashCopy(mem, k, 100);
        CHECK(!r.ok() && r.status.code == Status::BadArgument);
        CHECK(mem.objects.count(k) == 1);
    }
    CHECK(mem.put("trash/", Bytes{1}).ok());
    CHECK(!removeTrashCopy(mem, "trash/", kNoTime).ok());
}

// MUST 6
TEST(cleaner_a_copy_with_the_right_size_and_other_bytes_is_not_trusted) {
    World w(3);
    w.mem.flipCopyTail = true;
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerReport r = c.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.skipped, size_t(3));
    CHECK_EQ(r.verified, size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
    w.expectNoneLost();
}

// MUST 7: one lookup per pack, never a pack against a pack.
TEST(cleaner_intersecting_and_leaving_out_look_each_pack_up_once) {
    constexpr size_t n = kMaxIntentPacks;
    Plan plan;
    plan.effectiveDays = 30;
    IntentBody b;
    b.effectiveDays = 30;
    std::map<std::string, int64_t> inPacks;
    for (size_t i = 0; i < n; ++i) {
        Fingerprint f{};
        f[0] = uint8_t(i);
        f[1] = uint8_t(i >> 8);
        f[2] = uint8_t(i >> 16);
        if (i % 2 == 0) plan.packs.push_back({packKeyOfName(f), 5, 7});
        b.packs.push_back({f, 5, 7});
        inPacks[packKeyOfName(f)] = 5;
    }
    size_t probes = 0;
    const std::vector<IntentPack> kept = intersectIntent(b, plan, &probes);
    CHECK_EQ(kept.size(), n / 2);
    CHECK(probes <= 2 * n);
    probes = 0;
    const std::vector<std::string> left = intentPacksLeftOut(b, kept, inPacks, &probes);
    CHECK_EQ(left.size(), n / 2);
    CHECK(probes <= 2 * n);
}

// MUST 8
TEST(cleaner_an_intent_number_is_not_used_again_after_the_intent_was_removed) {
    World w(3);
    uint64_t counter = 0;
    int writes = 0;
    auto cfg = [&] {
        CleanerConfig c = w.config(w.self);
        c.readIntentCounter = [&] { return counter; };
        c.writeIntentCounter = [&](uint64_t n) { counter = n; ++writes; return true; };
        return c;
    };
    Cleaner a(cfg());
    CHECK(a.run().outcome == O::IntentWritten);
    CHECK_EQ(counter, uint64_t(1));
    w.advance(1 * kDay);
    int i = 0;
    for (const std::string &k : w.dead) w.put("again" + std::to_string(i++), w.madeDead[k], VersionId(), w.svc, {k});
    w.advance(7 * kDay);
    CHECK_EQ(a.run().intentsDropped, size_t(1));
    CHECK_EQ(w.intents(), size_t(0));
    w.addDeadPair("a later file");
    Cleaner b(cfg());   // a new object: only the counter remembers
    CHECK(b.run().outcome == O::IntentWritten);
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 0);
    CHECK(w.mem.objects.count(intentKey(w.self, 2)) == 1);
    CHECK_EQ(counter, uint64_t(2));
}

TEST(cleaner_an_intent_number_is_not_used_again_while_its_trash_copies_exist) {
    World w(3);
    Cleaner a(w.config(w.self));
    CHECK(a.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CHECK(a.run().outcome == O::Executed);
    w.mem.objects.erase(intentKey(w.self, 1));   // gone, as if pruned
    w.mem.modified.erase(intentKey(w.self, 1));
    w.addDeadPair("a later file");
    Cleaner b(w.config(w.self));
    CHECK(b.run().outcome == O::IntentWritten);
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 0);
    CHECK(w.mem.objects.count(intentKey(w.self, 2)) == 1);
}

TEST(cleaner_a_counter_that_cannot_be_written_stops_the_put) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    cfg.writeIntentCounter = [](uint64_t) { return false; };
    Cleaner c(cfg);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Failed);
    CHECK_EQ(w.intents(), size_t(0));
}

TEST(cleaner_two_runs_of_one_computer_that_copy_at_once_write_two_keys) {
    World w(1);
    Cleaner a(w.config(w.self));
    CHECK(a.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig other = w.config(w.self);
    other.hooks.stopAfterCopy = [] { return true; };
    Cleaner b(other);
    w.mem.beforeCopy = [&] { CHECK(b.run().outcome == O::Stopped); };   // B copies the same pack for the same intent while A is about to
    CleanerReport r = a.run();
    CHECK(r.outcome == O::Executed);
    const auto t = w.trashOf(w.dead[0]);
    CHECK_EQ(t.size(), size_t(2));
    if (t.size() == 2) CHECK(t[0] != t[1]);
    for (const std::string &k : t) {
        const std::string tail = k.substr(k.rfind('.') + 1);   // "<attempt>-<16 hex>"
        CHECK_EQ(tail.size(), size_t(18));
        CHECK(tail[1] == '-');
    }
    w.expectSwept();
}

TEST(cleaner_the_intent_cache_holds_up_under_several_threads) {
    IntentCache cache;
    ListedIntent li;
    li.number = 1;
    std::vector<std::thread> threads;
    std::atomic<int> found{0};
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 4000; ++i) {
                const std::string key = intentKey(dev(uint8_t(t + 1)), uint64_t(i % 50 + 1));
                cache.put(key, li);
                ListedIntent got;
                if (cache.find(key, got)) ++found;
                if (i % 7 == 0) cache.retainOnly({key});
                (void)cache.size();
            }
        });
    for (std::thread &t : threads) t.join();
    CHECK(found.load() > 0);
}

// MUST 9
TEST(cleaner_with_no_settle_answer_no_intent_is_written) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    cfg.settleOwn = nullptr;
    Cleaner c(cfg);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::NotSettled);
    CHECK_EQ(w.intents(), size_t(0));
}

// SHOULD 4: the holds are listed before EACH removal, and a hook sits between S7.4 and S7.5.
TEST(cleaner_a_hold_that_appears_between_two_removals_of_one_batch_stops_the_batch) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig cfg = w.config(w.self);
    int removes = 0;
    cfg.hooks.stopAfterRemove = [&] {
        if (++removes == 1) {
            HoldBody hb;
            hb.serviceTime = w.svc;
            hb.versions = w.v1s;
            w.clock = w.svc;
            CHECK(w.mem.put(holdKey(dev(3), 1), encodeHold(hb, dev(3), 1, w.crypto())).ok());
        }
        return false;
    };
    Cleaner c2(cfg);
    CleanerReport r = c2.run();
    CHECK_EQ(r.removed, size_t(1));   // the other two are in the same batch of 20: only the check before each removal saw the hold
    size_t left = 0;
    for (const std::string &k : w.dead) left += w.inPacks(k) ? 1 : 0;
    CHECK_EQ(left, size_t(2));
    w.expectNoneLost();
}

TEST(cleaner_the_holds_are_listed_before_each_removal) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    const int before = w.mem.holdLists;
    CHECK(c.run().outcome == O::Executed);
    CHECK_EQ(w.mem.holdLists - before, 1 + 1 + 3);   // S5, S6 once for the batch, and one for each of the three removals
}

TEST(cleaner_a_kill_between_the_second_look_and_the_removal_loses_nothing) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig cfg = w.config(w.self);
    int calls = 0;
    cfg.hooks.stopAfterRecheck = [&] { return ++calls == 2; };
    Cleaner killed(cfg);
    CleanerReport r = killed.run();
    CHECK(r.outcome == O::Stopped);
    CHECK_EQ(r.removed, size_t(1));
    size_t left = 0;
    for (const std::string &k : w.dead) left += w.inPacks(k) ? 1 : 0;
    CHECK_EQ(left, size_t(2));   // the second pack: copied, verified, looked at again, not removed
    w.expectNoneLost();
    Cleaner again(w.config(w.self));
    CHECK(again.run().outcome == O::Executed);
    w.expectSwept();
    w.expectNoneLost();
}

TEST(cleaner_a_kill_in_the_last_look_copies_nothing) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CleanerConfig cfg = w.config(w.self);
    cfg.hooks.stopAfterLook = [] { return true; };
    Cleaner killed(cfg);
    CHECK(killed.run().outcome == O::Stopped);
    for (const std::string &k : w.dead) CHECK(w.inPacks(k) && w.trashOf(k).empty());
    Cleaner again(w.config(w.self));
    CHECK(again.run().outcome == O::Executed);
    w.expectSwept();
}

// ---- a store that fails at each step ----

namespace {
// Runs the sweep with `arm` applied to the store just before the executing run; expects Failed with nothing removed and nothing lost, and
// that the next run, with the store well again, finishes.
void failsThenRecovers(const std::function<void(World &)> &arm, const std::function<void(World &)> &heal, size_t copied, size_t left) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    arm(w);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Failed);
    CHECK(r.status.code == Status::Unavailable);
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.copied, copied);
    size_t there = 0;
    for (const std::string &k : w.dead) there += w.inPacks(k) ? 1 : 0;
    CHECK_EQ(there, left);
    w.expectNoneLost();
    heal(w);
    CleanerReport e = c.run();
    CHECK(e.outcome == O::Executed);
    w.expectSwept();
    w.expectNoneLost();
}
}  // namespace

TEST(cleaner_a_copy_that_is_unavailable_stops_the_run_and_loses_nothing) {
    failsThenRecovers([](World &w) { w.mem.copyFailsWith = Status::Unavailable; }, [](World &w) { w.mem.copyFailsWith = Status::Ok; }, 0, 3);
}

TEST(cleaner_a_listing_of_one_pack_that_fails_stops_the_run_at_the_first_look) {
    failsThenRecovers([](World &w) { w.mem.failSingleList = [](const std::string &, int n) { return n == 1; }; }, [](World &w) { w.mem.failSingleList = nullptr; }, 0, 3);
}

TEST(cleaner_a_listing_of_one_pack_that_fails_stops_the_run_at_the_second_look) {
    failsThenRecovers([](World &w) { w.mem.failSingleList = [](const std::string &, int n) { return n == 2; }; }, [](World &w) { w.mem.failSingleList = nullptr; }, 1, 3);
}

TEST(cleaner_a_service_time_that_fails_at_the_last_look_stops_the_run) {
    int upToLook = 0;   // how many calls to serviceTime() came before the first single-key listing: the last of them is S6
    {
        World w(3);
        Cleaner c(w.config(w.self));
        CHECK(c.run().outcome == O::IntentWritten);
        w.advance(8 * kDay);
        const int base = w.mem.serviceCalls;
        w.mem.onSingleList = [&](const std::string &, int) { if (upToLook == 0) upToLook = w.mem.serviceCalls - base; };
        CHECK(c.run().outcome == O::Executed);
    }
    CHECK(upToLook > 0);
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    w.mem.failServiceAt = w.mem.serviceCalls + upToLook;
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Failed);
    CHECK_EQ(r.copied, size_t(0));
    CHECK_EQ(r.removed, size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
    w.mem.failServiceAt = 0;
    CHECK(c.run().outcome == O::Executed);
    w.expectSwept();
}

// ---- the last look between two batches ----

namespace {
// 25 dead packs: the first batch of 20 is removed; `between` runs after the 20th removal; the report and the world are returned.
CleanerReport betweenBatches(World &w, const std::function<void()> &before, const std::function<void()> &between) {
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    if (before) before();
    CleanerConfig cfg = w.config(w.self);
    int removes = 0;
    bool done = false;
    cfg.hooks.stopAfterRemove = [&] {
        if (++removes == int(kCleanBatchPacks) && !done) {
            done = true;
            w.clock = w.svc;
            between();
        }
        return false;
    };
    Cleaner c2(cfg);
    return c2.run();
}
size_t leftIn(World &w) {
    size_t n = 0;
    for (const std::string &k : w.dead) n += w.inPacks(k) ? 1 : 0;
    return n;
}
}  // namespace

TEST(cleaner_a_policy_that_grew_between_batches_stops_the_sweep) {
    World w(25);
    CleanerReport r = betweenBatches(w, nullptr, [&] { CHECK(writePolicy(w.mem, w.crypto(), dev(1), 365).ok()); });
    CHECK_EQ(r.removed, size_t(20));
    CHECK_EQ(leftIn(w), size_t(5));
    w.expectNoneLost();
}

TEST(cleaner_a_policy_that_cannot_be_read_between_batches_stops_the_sweep) {
    World w(25);
    CleanerReport r = betweenBatches(w, nullptr, [&] { CHECK(w.mem.put(policyKey(dev(2), 1), Bytes{1, 2, 3}).ok()); });
    CHECK_EQ(r.removed, size_t(20));
    CHECK_EQ(leftIn(w), size_t(5));
    w.expectNoneLost();
}

TEST(cleaner_a_stale_hold_between_batches_does_not_stop_the_sweep) {
    World w(25);
    CleanerReport r = betweenBatches(w, nullptr, [&] {
        HoldBody hb;
        hb.serviceTime = w.svc - 3 * kDay;
        hb.versions = w.v1s;
        CHECK(w.mem.put(holdKey(dev(3), 1), encodeHold(hb, dev(3), 1, w.crypto())).ok());
        w.mem.setModified(holdKey(dev(3), 1), w.svc - 3 * kDay);   // older than kHoldStaleSeconds: ignored, as plan() ignores it
    });
    CHECK_EQ(r.removed, size_t(25));
    w.expectSwept();
}

TEST(cleaner_a_hold_that_changed_between_batches_stops_the_sweep) {
    World w(25);
    auto holdOf = [&](std::vector<VersionId> v) {
        HoldBody hb;
        hb.serviceTime = w.svc;
        hb.versions = std::move(v);
        w.clock = w.svc;
        CHECK(w.mem.put(holdKey(dev(3), 1), encodeHold(hb, dev(3), 1, w.crypto())).ok());
    };
    CleanerReport r = betweenBatches(
        w, [&] { holdOf({w.v1s[0]}); },   // known to the plan: names one version
        [&] { w.advance(1); holdOf(w.v1s); });   // the same key, written again, now naming all of them
    CHECK_EQ(r.removed, size_t(20));
    CHECK_EQ(leftIn(w), size_t(5));
    bool saw = false;
    for (const std::string &l : r.log) saw = saw || l.find("changed hold") != std::string::npos;
    CHECK(saw);
    w.expectNoneLost();
}

TEST(cleaner_a_hold_that_is_known_and_unchanged_does_not_stop_the_sweep) {
    World w(25);
    CleanerReport r = betweenBatches(
        w,
        [&] {
            HoldBody hb;
            hb.serviceTime = w.svc;
            hb.versions = {w.v1s[0]};
            w.clock = w.svc;
            CHECK(w.mem.put(holdKey(dev(3), 1), encodeHold(hb, dev(3), 1, w.crypto())).ok());
        },
        [] {});
    CHECK_EQ(r.removed, size_t(24));   // the one pack a hold names stays; the rest go
    CHECK_EQ(leftIn(w), size_t(1));
    w.expectNoneLost();
}

// ---- two intents through run() ----

TEST(cleaner_a_plan_over_the_cap_is_two_intents_that_each_run) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    cfg.maxPacksPerIntent = 2;
    Cleaner c(cfg);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::IntentWritten);
    CHECK_EQ(r.intentsWritten, size_t(2));
    CHECK(w.mem.objects.count(intentKey(w.self, 1)) == 1 && w.mem.objects.count(intentKey(w.self, 2)) == 1);
    w.advance(8 * kDay);
    CleanerReport a = c.run();
    CHECK(a.outcome == O::Executed);
    CHECK_EQ(a.removed, size_t(2));
    CleanerReport b = c.run();
    CHECK(b.outcome == O::Executed);
    CHECK_EQ(b.removed, size_t(1));
    w.expectSwept();
    w.expectNoneLost();
    CHECK(c.run().outcome == O::Idle);
}

// ---- one caller for each removal ----


namespace {
std::string readEngine(const std::filesystem::path &p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream o;
    o << in.rdbuf();
    return o.str();
}
bool mentions(const std::string &line, const char *word) {
    std::string l = line, w = word;
    for (char &c : l) c = char(std::tolower(static_cast<unsigned char>(c)));
    return l.find(w) != std::string::npos;
}
}  // namespace

TEST(cleaner_each_removal_of_packs_trash_and_intents_has_one_caller) {
    const std::filesystem::path engine = std::filesystem::path(__FILE__).parent_path().parent_path() / "engine";
    int packs = 0, trash = 0, intents = 0, trashCopies = 0, files = 0;
    for (const auto &entry : std::filesystem::directory_iterator(engine)) {
        if (entry.path().extension() != ".cpp") continue;
        ++files;
        std::istringstream in(readEngine(entry.path()));
        std::string line;
        int n = 0;
        const std::string name = entry.path().filename().string();
        while (std::getline(in, line)) {
            ++n;
            const bool removes = line.find("remove(") != std::string::npos && line.find("fs::remove") == std::string::npos &&
                                 line.find("std::remove") == std::string::npos && line.find("ec)") == std::string::npos && line.find("Status remove(") == std::string::npos;
            const bool copies = (line.find(".copy(") != std::string::npos || line.find("->copy(") != std::string::npos) && line.find("copy()") == std::string::npos &&
                                line.find("inner_.copy(from, to)") == std::string::npos && line.find("ObjectStore::copy") == std::string::npos;
            const std::string where = name + ":" + std::to_string(n) + ": " + line;
            if (name == "cleaner.cpp" && line.find("remove(") != std::string::npos && line.find("//") == std::string::npos) {
                const bool allowed = line.find("store.remove(packKey)") != std::string::npos || line.find("store.remove(trashKey)") != std::string::npos ||
                                     line.find("store.remove(intentKey)") != std::string::npos;
                if (!allowed) jdtest::fail(__FILE__, __LINE__, "a removal in cleaner.cpp that is not one of the three: " + where);
            }
            if (removes && (mentions(line, "pack"))) { ++packs; if (name != "cleaner.cpp") jdtest::fail(__FILE__, __LINE__, "removes a pack outside the cleaner: " + where); }
            if (removes && (mentions(line, "trash"))) { ++trash; if (name != "cleaner.cpp") jdtest::fail(__FILE__, __LINE__, "removes from trash outside the cleaner: " + where); }
            if (removes && (mentions(line, "intent"))) { ++intents; if (name != "cleaner.cpp") jdtest::fail(__FILE__, __LINE__, "removes an intent outside the cleaner: " + where); }
            if (copies && name != "buckettest.cpp") {
                ++trashCopies;
                if (name != "cleaner.cpp") jdtest::fail(__FILE__, __LINE__, "copies an object outside the cleaner: " + where);
            }
        }
    }
    CHECK(files > 20);
    CHECK_EQ(packs, 1);
    CHECK_EQ(trash, 1);
    CHECK_EQ(intents, 1);
    CHECK_EQ(trashCopies, 2);   // the mover's copy to trash/, and the sweep's copy back to packs/ (restore-before-empty)
}

// ---- E2: holds first, a hold that names an unread version, and the 24 hour policy wait ----

namespace {
void writeHold(World &w, const DeviceId &who, std::vector<VersionId> versions, int64_t ago = 0) {
    HoldBody hb;
    hb.serviceTime = w.svc - ago;
    hb.versions = std::move(versions);
    w.clock = w.svc - ago;
    CHECK(w.mem.put(holdKey(who, 1), encodeHold(hb, who, 1, w.crypto())).ok());
    w.clock = w.svc;
}
VersionId ghostVersion(const World &w) {
    VersionId g = w.v1s[0];
    g.sequence += 1000;   // a batch no journal has
    return g;
}
// A policy of the same length written `ago` seconds before the service's now.
void writePolicyAgo(World &w, int64_t ago, uint64_t days = 30) {
    w.clock = w.svc - ago;
    CHECK(writePolicy(w.mem, w.crypto(), dev(1), days).ok());
    w.clock = w.svc;
}
}  // namespace

TEST(cleaner_reads_the_holds_before_the_journals) {
    World w(3);
    std::vector<std::string> log;
    w.mem.readLog = &log;
    GatherOptions go;
    go.self = w.self;
    go.localNow = w.local;
    go.listAfterWriteProven = true;
    CHECK(gatherPlanInput(w.mem, w.crypto(), go).ok());
    w.mem.readLog = nullptr;
    size_t firstHold = log.size(), firstJournal = log.size();
    for (size_t i = log.size(); i-- > 0;) {
        if (log[i] == "holds") firstHold = i;
        if (log[i] == "journals") firstJournal = i;
    }
    CHECK(firstHold < log.size() && firstJournal < log.size());
    CHECK(firstHold < firstJournal);
}

TEST(cleaner_a_fresh_hold_that_names_a_version_it_did_not_read_refuses_and_stays) {
    World w(3);
    writeHold(w, dev(3), {w.v1s[0], ghostVersion(w)});
    Cleaner c(w.config(w.self));
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Refused);
    CHECK(r.refused.why == Why::HoldNamesUnread);
    CHECK(r.refused.holdKey == holdKey(dev(3), 1));
    CHECK_EQ(w.intents(), size_t(0));
    CHECK(w.mem.objects.count(holdKey(dev(3), 1)) == 1);   // never dropped
    w.expectNoneLost();
    // The same hold, once it is not fresh, is ignored (a stale hold names nothing).
    w.mem.setModified(holdKey(dev(3), 1), w.svc - 3 * kDay);
    CHECK(c.run().outcome == O::IntentWritten);
}

TEST(cleaner_a_stale_hold_that_names_an_unread_version_is_ignored) {
    World w(3);
    writeHold(w, dev(3), {ghostVersion(w)}, 3 * kDay);
    w.mem.setModified(holdKey(dev(3), 1), w.svc - 3 * kDay);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    writeHold(w, dev(3), {ghostVersion(w)}, 25 * 3600);   // still older than a day
    w.mem.setModified(holdKey(dev(3), 1), w.svc - 25 * 3600);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::Executed);
    CHECK_EQ(r.removed, size_t(3));
    w.expectSwept();
}

TEST(cleaner_a_hold_that_appears_between_s5_and_s6_stops_the_sweep_before_any_copy) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    const int base = w.mem.holdLists;
    bool wrote = false;
    w.mem.afterHoldList = [&](int n) {
        if (n == base + 1 && !wrote) { wrote = true; writeHold(w, dev(3), w.v1s); }   // S5's listing is done; S6 is next
    };
    CleanerConfig cfg = w.config(w.self);
    Cleaner c2(cfg);
    CleanerReport r = c2.run();
    CHECK(wrote);
    CHECK_EQ(r.copied, size_t(0));   // stopped at S6, not later at the check before a removal
    CHECK_EQ(r.removed, size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
    bool saw = false;
    for (const std::string &l : r.log) saw = saw || l.find("last look: a new or changed hold") != std::string::npos;
    CHECK(saw);
}

TEST(cleaner_a_policy_23_hours_old_blocks_and_one_25_hours_old_allows) {
    {
        World w(3);
        writePolicyAgo(w, 23 * 3600);
        Cleaner c(w.config(w.self));
        CleanerReport r = c.run();
        CHECK(r.outcome == O::PolicyWait);
        CHECK_EQ(w.intents(), size_t(0));
        w.advance(2 * 3600);   // now 25 hours old
        CHECK(c.run().outcome == O::IntentWritten);
    }
    {
        World w(3);
        writePolicyAgo(w, 25 * 3600);
        Cleaner c(w.config(w.self));
        CHECK(c.run().outcome == O::IntentWritten);
    }
}

TEST(cleaner_a_newer_policy_during_the_seven_day_wait_blocks_at_s5) {
    World w(3);
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    writePolicyAgo(w, 3600);
    CleanerReport r = c.run();
    CHECK(r.outcome == O::PolicyWait);   // not Changed: S5 itself said so, before any last look
    CHECK_EQ(r.copied, size_t(0));
    CHECK_EQ(r.removed, size_t(0));
    for (const std::string &k : w.dead) CHECK(w.inPacks(k));
    w.advance(24 * 3600);
    CleanerReport again = c.run();
    CHECK(again.outcome == O::Executed);
    CHECK_EQ(again.removed, size_t(3));
}

TEST(cleaner_a_policy_that_appears_between_batches_blocks_at_s6) {
    World w(25);
    CleanerReport r = betweenBatches(w, nullptr, [&] { writePolicyAgo(w, 0); });   // the same length: only its age matters
    CHECK_EQ(r.removed, size_t(20));
    CHECK_EQ(leftIn(w), size_t(5));
    CHECK(r.outcome == O::PolicyWait);
    bool saw = false;
    for (const std::string &l : r.log) saw = saw || l.find("last look: a policy is less than 24 hours old") != std::string::npos;
    CHECK(saw);
    w.expectNoneLost();
}

TEST(cleaner_the_dry_run_still_shows_figures_under_a_young_policy) {
    World w(3);
    writePolicyAgo(w, 3600);
    GatherOptions go;
    go.self = w.self;
    go.localNow = w.local;
    go.listAfterWriteProven = true;
    auto in = gatherPlanInput(w.mem, w.crypto(), go);
    CHECK(in.ok());
    const Figures f = dryRun(in.value);
    CHECK(f.known);
    CHECK_EQ(f.freeablePacks, uint64_t(3));
    CHECK(std::holds_alternative<Plan>(plan(in.value)));   // plan() does not know the wait either
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::PolicyWait);
}

// ---- E3: the trash sweep (3.4) ----

namespace {
using SO = SweepReport::Outcome;

SweepConfig sweepConfig(World &w, const DeviceId &who, const std::string &seenPath = std::string()) {
    SweepConfig c;
    c.store = &w.mem;
    c.crypto = w.crypto();
    c.self = who;
    c.localClock = [&w] { return w.local; };
    c.seenPath = seenPath;
    return c;
}

// A whole sweep by the cleaner: every dead pack is in trash/ (one copy each) and out of packs/, and the intent is finished.
void trashAll(World &w) {
    Cleaner c(w.config(w.self));
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CHECK(c.run().outcome == O::Executed);
    w.expectSwept();
}

size_t trashCount(World &w) {
    size_t n = 0;
    for (const auto &kv : w.mem.objects)
        if (kv.first.compare(0, 6, "trash/") == 0) ++n;
    return n;
}

void thirteenAndFourteenDays(bool encrypted) {
    World w(3, encrypted);
    trashAll(w);
    Sweeper s(sweepConfig(w, dev(1)));
    SweepReport r = s.run();   // first sight of each key
    CHECK(r.outcome == SO::Done && r.seen == 3 && r.removed == 0);
    w.advance(13 * kDay);
    r = s.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.young, size_t(3));
    CHECK_EQ(trashCount(w), size_t(3));
    w.advance(kDay - 1);
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(1);
    r = s.run();
    CHECK_EQ(r.removed, size_t(3));
    CHECK_EQ(trashCount(w), size_t(0));
    for (const std::string &k : w.live) CHECK(w.inPacks(k));
    CHECK(s.run().outcome == SO::Idle);
    for (const std::string &k : w.dead) CHECK(!w.inPacks(k));   // nothing was restored: no piece of them is live
}
}  // namespace

TEST(sweep_13_days_no_and_14_days_yes) { thirteenAndFourteenDays(false); }
TEST(sweep_on_an_encrypted_drive) { thirteenAndFourteenDays(true); }

// (The two clocks differ by under an hour in these: a service whose time is further from this computer's is refused by the plan anyway.)
TEST(sweep_a_slow_local_clock_does_not_sweep) {
    World w(3);
    trashAll(w);
    Sweeper s(sweepConfig(w, dev(1)));
    CHECK_EQ(s.run().removed, size_t(0));
    w.svc += 14 * kDay;           // the service says 14 days
    w.local += 14 * kDay - 1800;  // this computer's own clock is half an hour short of 14
    w.clock = w.svc;
    CHECK_EQ(s.run().removed, size_t(0));
    w.local += 1799;
    CHECK_EQ(s.run().removed, size_t(0));
    w.local += 1;
    CHECK_EQ(s.run().removed, size_t(3));
}

TEST(sweep_a_service_one_second_short_of_14_days_does_not_sweep) {
    World w(3);
    trashAll(w);
    Sweeper s(sweepConfig(w, dev(1)));
    CHECK_EQ(s.run().removed, size_t(0));
    w.svc += 14 * kDay - 1;
    w.local += 14 * kDay;   // this computer's clock is past 14 days; the service's is not
    w.clock = w.svc;
    CHECK_EQ(s.run().removed, size_t(0));
    w.svc += 1;
    w.clock = w.svc;
    CHECK_EQ(s.run().removed, size_t(3));
}

TEST(sweep_a_key_seen_later_starts_its_own_14_days) {
    World w(3);
    trashAll(w);
    Sweeper s(sweepConfig(w, dev(1)));
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(13 * kDay);
    // A new key for the first pack (an old object, as a service that stored it long ago would say): its first sight is now.
    const std::string later = trashKeyFor(w.dead[0], intentKey(w.self, 1), 7, 0x77);
    CHECK(w.mem.put(later, w.original[w.dead[0]]).ok());
    w.mem.setModified(later, kNow - 100 * kDay);
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(kDay);
    SweepReport r = s.run();
    CHECK_EQ(r.removed, size_t(3));            // the three first keys
    CHECK(w.mem.objects.count(later) == 1);    // the new key has been seen for one day
    w.advance(13 * kDay);
    CHECK_EQ(s.run().removed, size_t(1));
    CHECK_EQ(trashCount(w), size_t(0));
}

TEST(sweep_remembers_when_it_first_saw_a_key_in_state_trash_seen) {
    World w(3);
    trashAll(w);
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("jd_sweep_seen_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const std::string file = (dir / "state" / "trash-seen").string();
    {
        Sweeper s(sweepConfig(w, dev(1), file));
        CHECK_EQ(s.run().removed, size_t(0));
    }
    w.advance(14 * kDay);
    {
        Sweeper restarted(sweepConfig(w, dev(1), file));   // a new run of the program reads what the old one wrote
        CHECK_EQ(restarted.run().removed, size_t(3));
    }
    // A file that is damaged, or missing, means every key is new again.
    World v(3);
    trashAll(v);
    {
        Sweeper s(sweepConfig(v, dev(1), file));
        CHECK_EQ(s.run().removed, size_t(0));
    }
    { std::ofstream f(file, std::ios::trunc); f << "garbage\n\xff\x01"; }
    v.advance(14 * kDay);
    {
        Sweeper s(sweepConfig(v, dev(1), file));
        CHECK_EQ(s.run().removed, size_t(0));
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(sweep_with_nothing_in_trash_makes_one_listing) {
    World w(3);
    CountingStore counted(w.mem);
    SweepConfig c = sweepConfig(w, dev(1));
    c.store = &counted;
    Sweeper s(c);
    CHECK(s.run().outcome == SO::Idle);
    CHECK_EQ(counted.total(), 1);
}

TEST(sweep_a_live_piece_without_a_copy_restores_the_pack_and_keeps_its_copies) {
    for (bool encrypted : {false, true}) {
        World w(3, encrypted);
        trashAll(w);
        // A file now names a piece of the first dead pack: the pack is gone from packs/, and nothing else holds that piece.
        const std::string x = w.dead[0];
        w.put("revived", w.madeDead[x], VersionId(), w.svc, {});
        Sweeper s(sweepConfig(w, dev(1)));
        CHECK_EQ(s.run().removed, size_t(0));
        w.advance(14 * kDay);
        const SweepReport r = s.run();
        CHECK_EQ(r.restored, size_t(1));
        CHECK_EQ(r.removed, size_t(2));        // the other two packs have no live piece
        CHECK(w.inPacks(x));
        CHECK(w.mem.objects[x] == w.original[x]);
        CHECK_EQ(w.trashOf(x).size(), size_t(1));   // never swept in this run
        bool logged = false;
        for (const std::string &l : r.log) logged = logged || l.find("restored " + x) != std::string::npos;
        CHECK(logged);
        CHECK(!w.inPacks(w.dead[1]) && !w.inPacks(w.dead[2]));
        // The restored pack keeps its name blocked for a writer while its intent exists (and so does the copy in trash/).
        {
            GcGuard g(w.mem, w.crypto());
            auto b = g.nameBlocked(x);
            CHECK(b.ok() && b.value);
        }
        for (const std::string &k : w.trashOf(x)) w.mem.objects.erase(k);   // the intent alone
        {
            GcGuard g(w.mem, w.crypto());
            auto b = g.nameBlocked(x);
            CHECK(b.ok() && b.value);
        }
        CHECK(w.intents() >= 1);
    }
}

// A pack whose index reads but whose one piece has a flipped byte: only reading the piece (the fingerprint) shows it.
namespace {
Bytes bodyDamaged(Bytes whole) {
    whole[0] ^= 0x55;
    return whole;
}
}  // namespace

TEST(sweep_a_pack_in_packs_with_a_readable_index_but_a_damaged_body_is_no_copy) {
    for (bool encrypted : {false, true}) {
        World w(3, encrypted);
        trashAll(w);
        const std::string x = w.dead[0];
        w.put("revived", w.madeDead[x], VersionId(), w.svc, {});
        CHECK(w.mem.put(x, bodyDamaged(w.original[x])).ok());
        const Bytes damaged = w.mem.objects[x];
        Sweeper s(sweepConfig(w, dev(1)));
        CHECK_EQ(s.run().removed, size_t(0));
        w.advance(14 * kDay);
        const SweepReport r = s.run();
        CHECK_EQ(r.removed, size_t(2));                 // the other two packs have no live piece
        CHECK_EQ(w.trashOf(x).size(), size_t(1));       // the copy is kept: packs/x is no copy of the live piece
        CHECK(w.mem.objects[x] == damaged);             // and nothing is written over what is there
    }
}

TEST(sweep_restores_from_the_copy_that_reads_and_a_second_run_keeps_it) {
    for (bool encrypted : {false, true}) {
        World w(3, encrypted);
        trashAll(w);
        const std::string x = w.dead[0];
        w.put("revived", w.madeDead[x], VersionId(), w.svc, {});
        for (const std::string &k : w.trashOf(x)) w.mem.objects.erase(k);
        const std::string ik = intentKey(dev(8), 1);
        CHECK(w.mem.put(trashKeyFor(x, ik, 1, 0x1111), bodyDamaged(w.original[x])).ok());   // sorts first, its index reads
        CHECK(w.mem.put(trashKeyFor(x, ik, 1, 0x2222), w.original[x]).ok());
        Sweeper s(sweepConfig(w, dev(1)));
        CHECK_EQ(s.run().removed, size_t(0));
        w.advance(14 * kDay);
        SweepReport r = s.run();
        CHECK_EQ(r.restored, size_t(1));
        CHECK(w.mem.objects[x] == w.original[x]);       // the copy that verified, not the first one
        r = s.run();                                    // now packs/x reads: both copies are spare
        CHECK_EQ(r.restored, size_t(0));
        CHECK_EQ(w.trashOf(x).size(), size_t(0));
        CHECK(w.mem.objects[x] == w.original[x]);
    }
}

TEST(sweep_a_hold_written_after_the_gather_stops_the_removals) {
    World w(3);
    trashAll(w);
    Sweeper s(sweepConfig(w, dev(1)));
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(14 * kDay);
    const int base = w.mem.holdLists;
    bool wrote = false;
    w.mem.afterHoldList = [&](int n) {
        if (n == base + 1 && !wrote) { wrote = true; writeHold(w, dev(3), w.v1s); }   // the gather's listing is done; the removals are next
    };
    const SweepReport r = s.run();
    CHECK(wrote);
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(trashCount(w), size_t(3));
    bool logged = false;
    for (const std::string &l : r.log) logged = logged || l.find("a new or changed hold") != std::string::npos;
    CHECK(logged);
}

TEST(sweep_a_trash_seen_file_of_another_computer_counts_as_empty) {
    World w(3);
    trashAll(w);
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("jd_sweep_other_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(dir);
    const std::string file = (dir / "state" / "trash-seen").string();
    {
        Sweeper s(sweepConfig(w, dev(1), file));
        CHECK_EQ(s.run().removed, size_t(0));
    }
    w.advance(14 * kDay);
    {
        Sweeper copied(sweepConfig(w, dev(2), file));   // the profile was copied to another computer: the first sight was not its own
        CHECK_EQ(copied.run().removed, size_t(0));
    }
    w.advance(14 * kDay);
    {
        Sweeper later(sweepConfig(w, dev(2), file));
        CHECK_EQ(later.run().removed, size_t(3));
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST(sweep_a_copy_of_an_unfinished_intent_is_never_swept) {
    World w(3);
    CleanerConfig cfg = w.config(w.self);
    int removes = 0;
    cfg.hooks.stopAfterRemove = [&] { return ++removes == 1; };
    Cleaner c(cfg);
    CHECK(c.run().outcome == O::IntentWritten);
    w.advance(8 * kDay);
    CHECK(c.run().outcome == O::Stopped);   // one pack is in trash/ only; the other two are in packs/ and named by the intent
    CHECK_EQ(trashCount(w), size_t(1));
    Sweeper s(sweepConfig(w, dev(1)));
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(20 * kDay);
    SweepReport r = s.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(r.unfinished, size_t(1));
    CHECK_EQ(trashCount(w), size_t(1));
    // The intent is finished when the cleaner has moved the rest: then the copy may go.
    Cleaner again(w.config(w.self));
    CHECK(again.run().outcome == O::Executed);
    CHECK_EQ(trashCount(w), size_t(3));
    r = s.run();
    CHECK_EQ(r.removed, size_t(1));            // the old copy only: the two new ones have been seen for no time
    CHECK_EQ(trashCount(w), size_t(2));
}

TEST(sweep_nothing_is_swept_while_an_intent_cannot_be_read) {
    World w(3);
    trashAll(w);
    Sweeper s(sweepConfig(w, dev(1)));
    CHECK_EQ(s.run().removed, size_t(0));
    CHECK(w.mem.put(intentKey(dev(9), 1), Bytes{1, 2, 3}).ok());
    w.advance(14 * kDay);
    SweepReport r = s.run();
    CHECK_EQ(r.removed, size_t(0));
    CHECK_EQ(trashCount(w), size_t(3));
}

TEST(sweep_two_computers_each_wait_on_their_own_clock) {
    World w(3);
    trashAll(w);
    Sweeper a(sweepConfig(w, dev(1)));
    CHECK_EQ(a.run().removed, size_t(0));
    w.advance(10 * kDay);
    Sweeper b(sweepConfig(w, dev(2)));   // another computer: it first sees the keys now
    CHECK_EQ(b.run().removed, size_t(0));
    w.advance(4 * kDay);
    CHECK_EQ(b.run().removed, size_t(0));   // 14 days on the service, only 4 on this computer
    CHECK_EQ(a.run().removed, size_t(3));
    SweepReport rb = b.run();               // nothing is left: no error, nothing to do
    CHECK(rb.outcome == SO::Idle && rb.removed == 0);
}

TEST(sweep_two_computers_at_once_the_second_finds_each_key_gone) {
    World w(3);
    trashAll(w);
    SweepReport rd;
    int calls = 0;
    Sweeper d(sweepConfig(w, dev(2)));
    SweepConfig cc = sweepConfig(w, dev(1));
    cc.beforeRemove = [&](const std::string &) {
        if (++calls == 1) rd = d.run();   // d sweeps everything between c's judgement and c's first removal
    };
    Sweeper c(cc);
    CHECK_EQ(c.run().removed + d.run().removed, size_t(0));
    w.advance(14 * kDay);
    const SweepReport rc = c.run();
    CHECK_EQ(rd.removed, size_t(3));
    CHECK_EQ(rc.removed, size_t(0));
    CHECK(rc.outcome == SO::Done);
    CHECK_EQ(trashCount(w), size_t(0));
}

TEST(sweep_a_copy_put_again_after_the_listing_is_caught_by_the_relist) {
    World w(3);
    trashAll(w);
    const std::string target = w.trashOf(w.dead[0])[0];
    bool armed = false;
    SweepConfig cfg = sweepConfig(w, dev(1));
    cfg.beforeRemove = [&](const std::string &key) {
        if (armed && key == target) CHECK(w.mem.put(target, w.original[w.dead[0]]).ok());   // the same key, written again: a new LastModified
    };
    Sweeper s(cfg);
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(14 * kDay);
    armed = true;
    const SweepReport r = s.run();
    CHECK(w.mem.objects.count(target) == 1);   // changed after it was judged: left alone
    CHECK_EQ(r.removed, size_t(2));
    CHECK_EQ(r.kept, size_t(1));
}

TEST(sweep_a_copy_made_after_the_listing_is_never_named) {
    World w(3);
    trashAll(w);
    const std::string fresh = trashKeyFor(w.dead[1], intentKey(dev(2), 5), 1, 0x99);
    bool armed = false;
    SweepConfig cfg = sweepConfig(w, dev(1));
    cfg.beforeRemove = [&](const std::string &) {
        if (armed) { armed = false; CHECK(w.mem.put(fresh, w.original[w.dead[1]]).ok()); }   // another cleaner's copy, a key no listing had
    };
    Sweeper s(cfg);
    CHECK_EQ(s.run().removed, size_t(0));
    w.advance(14 * kDay);
    armed = true;
    const SweepReport r = s.run();
    CHECK_EQ(r.removed, size_t(3));
    CHECK(w.mem.objects.count(fresh) == 1);
}
