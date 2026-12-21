// The writer's half of cleanup (design 2, amendments R6): what a computer that reuses a piece from a pack already on the drive must
// know before it names that piece in a batch. A cleaner (a later slice) writes an intent naming the packs it means to move to trash/
// and then removes them; a put that reuses a piece of such a pack would point at bytes about to vanish. This file holds the intent
// body (the cleaner writes with encodeIntent, the writer reads with decodeIntent), the readers of gc/intent/ and trash/, and the one
// predicate, gcBlocked(). Nothing here writes, copies, or removes an object.
#pragma once
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "cleanread.h"
#include "drivecrypto.h"
#include "journal.h"
#include "policy.h"
#include "store.h"

namespace jd {

constexpr const char *kTrashPrefix = "trash/";
constexpr size_t kIntentDigits = 8;
constexpr uint64_t kMaxIntentBytes = 4 * 1024 * 1024;
// At most this many packs in one intent (20,000 x 48 bytes is under a megabyte, far under kMaxIntentBytes); a bigger plan is several intents.
constexpr size_t kMaxIntentPacks = 20000;
constexpr size_t kMaxIntentProofs = 1024;

// "gc/intent/<32 hex>-<8 digits>" (number >= 1); parseIntentKey() (cleanread.h) reads it back.
std::string intentKey(const DeviceId &device, uint64_t number);
// The key a pack has in trash/: "trash/" plus the pack's own name (the hex behind "packs/").
std::string trashKeyFor(const std::string &packKey);
// The key of one copy a cleaner makes: "trash/<hex>.<intent tail>.<attempt>" (the intent tail is "<32 hex>-<8 digits>", what follows
// "gc/intent/"). Per intent AND per attempt, so a copy is never written under a key twice and a sweep working from an old list can
// never remove a copy made after it. A nonzero `nonce` (random, 64 bits) is added as "<attempt>-<16 hex>", so two runs of one computer
// that both think they are on attempt n still never write one key.
std::string trashKeyFor(const std::string &packKey, const std::string &intentKey, uint32_t attempt, uint64_t nonce = 0);
// "packs/<hex>" for a key in trash/, with or without the suffix a copy carries; empty for any other key.
std::string packKeyOfTrashKey(const std::string &trashKey);

// One pack an intent names: the name, and the LastModified and size the plan saw (a pack put again later has another LastModified).
struct IntentPack {
    IntentPack() = default;
    IntentPack(const Fingerprint &n, int64_t m = kNoTime, uint64_t b = 0) : name(n), modified(m), bytes(b) {}
    Fingerprint name{};
    int64_t modified = kNoTime;
    uint64_t bytes = 0;
    bool operator==(const IntentPack &o) const { return name == o.name && modified == o.modified && bytes == o.bytes; }
};
// The last batch number the plan read for one computer.
struct IntentProof {
    DeviceId device{};
    uint64_t lastBatch = 0;
    bool operator==(const IntentProof &o) const { return device == o.device && lastBatch == o.lastBatch; }
};

struct IntentBody {
    int64_t serviceTime = 0;            // the service's time when the cleaner wrote it
    int64_t localTime = 0;              // the writing computer's own clock then
    uint64_t effectiveDays = kForeverDays;   // the effective retention the plan was made under (a longer one voids the intent)
    std::vector<IntentPack> packs;      // the packs it means to move to trash/ (at most kMaxIntentPacks)
    std::vector<IntentProof> proofs;    // every computer's last batch number the plan read (at most kMaxIntentProofs)
};

// The object to store under intentKey(device, number): the body (version 2), sealed on an encrypted drive and bound to the key. EMPTY when
// the body is over the cap (more than kMaxIntentPacks packs or kMaxIntentProofs proofs): nothing is ever written that a reader refuses.
Bytes encodeIntent(const IntentBody &body, const DeviceId &device, uint64_t number, const DriveCrypto *crypto);
// Corrupt for bytes that are not an intent for exactly this key (damaged, cut short, from another key or drive, or of another version:
// version 1 is not read).
Result<IntentBody> decodeIntent(const Bytes &bytes, const DeviceId &device, uint64_t number, const DriveCrypto *crypto);

struct ListedIntent {
    DeviceId device{};
    uint64_t number = 0;
    int64_t modified = kNoTime;   // the service's LastModified of the object
    IntentBody body;
};
// Decoded intents by key. An intent never changes (a key is written once), so a key already read is not fetched again. Only an intent that
// was read and decoded is kept: an unreadable one is asked for again every time, so a later repair is seen.
// Safe to use from several threads (guards on one drive share it).
class IntentCache {
public:
    bool find(const std::string &key, ListedIntent &out) const;
    void put(const std::string &key, const ListedIntent &li) {
        std::lock_guard<std::mutex> lock(m_);
        items_[key] = li;
    }
    // Forget every key not in `listed` (an intent pruned from the bucket).
    void retainOnly(const std::set<std::string> &listed);
    size_t size() const {
        std::lock_guard<std::mutex> lock(m_);
        return items_.size();
    }

private:
    mutable std::mutex m_;
    std::map<std::string, ListedIntent> items_;
};
struct IntentList {
    std::vector<ListedIntent> intents;
    size_t unreadable = 0;   // intents that could not be read or opened: they name no pack here, a reader that must not guess says so
};
// The intents whose key sorts after `after` (empty: all), read and decoded; with a cache, only keys it does not hold are read. An error
// status: the listing itself failed.
Result<IntentList> listIntents(ObjectStore &store, const DriveCrypto *crypto, const std::string &after = std::string(), IntentCache *cache = nullptr);
// Every copy of one pack in trash/ ("packs/<hex>" in, the keys out, in key order): the unsuffixed key and each "<hex>.<intent>.<attempt>". One LIST.
Result<std::vector<std::string>> trashCopiesOf(ObjectStore &store, const std::string &packKey);
// The pack keys ("packs/<hex>") of the objects in trash/ (a copy's suffix is cut off).
Result<std::set<std::string>> listTrash(ObjectStore &store);

// One walk's view of the drive: reads gc/intent/ and trash/ at most once and asks each pack's existence at most once.
class GcGuard {
public:
    GcGuard(ObjectStore &store, const DriveCrypto *crypto, IntentCache *cache = nullptr) : store_(store), crypto_(crypto), cache_(cache) {}
    // True when a reused piece of this pack must not be named: an intent names it, it is in trash/, or it is not there; or an intent
    // cannot be read (or gc/intent/ cannot be listed, not just for now), so any pack may be named. An error when the bucket cannot say.
    Result<bool> gcBlocked(const std::string &packKey);
    // Why a pack may not be counted on: Free (there, and no cleaner has it), Held (a cleaner has it: an intent names it, it is in trash/, or an
    // intent cannot be read, so it may be there still), Gone (not in the bucket and not held). An error when the bucket cannot say.
    enum class PackState { Free, Held, Gone };
    Result<PackState> packState(const std::string &packKey);
    // True when a NEW pack with this name must not be put: an intent names it, or it is in trash/. (Not "it is there": the same bytes put
    // again are harmless unless the name is taken by a cleaner.) An error when the bucket cannot say. Safe to call from several threads.
    Result<bool> nameBlocked(const std::string &packKey);
    int unreadableIntents() const { return int(unreadable_); }

private:
    Status load();
    std::mutex m_;
    ObjectStore &store_;
    const DriveCrypto *crypto_;
    IntentCache *cache_;
    bool loaded_ = false;
    size_t unreadable_ = 0;
    std::set<std::string> named_, trash_;
    std::map<std::string, bool> exists_;
};

}  // namespace jd
