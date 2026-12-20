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
#include "store.h"

namespace jd {

constexpr const char *kTrashPrefix = "trash/";
constexpr size_t kIntentDigits = 8;
constexpr uint64_t kMaxIntentBytes = 4 * 1024 * 1024;
constexpr size_t kMaxIntentPacks = 100000;
constexpr size_t kMaxIntentProofs = 1024;

// "gc/intent/<32 hex>-<8 digits>" (number >= 1); parseIntentKey() (cleanread.h) reads it back.
std::string intentKey(const DeviceId &device, uint64_t number);
// The key a pack has in trash/: "trash/" plus the pack's own name (the hex behind "packs/").
std::string trashKeyFor(const std::string &packKey);

struct IntentBody {
    int64_t serviceTime = 0;            // the service's time when the cleaner wrote it
    int64_t localTime = 0;              // the writing computer's own clock then
    std::vector<Fingerprint> packs;     // the packs it means to move to trash/ (the 32 bytes behind "packs/")
    std::vector<uint64_t> proofs;       // the numbers of the batches it proved its plan against (one per computer, in the cleaner's order)
};

// The object to store under intentKey(device, number): the body, sealed on an encrypted drive and bound to the key.
Bytes encodeIntent(const IntentBody &body, const DeviceId &device, uint64_t number, const DriveCrypto *crypto);
// Corrupt for bytes that are not an intent for exactly this key (damaged, cut short, from another key or drive).
Result<IntentBody> decodeIntent(const Bytes &bytes, const DeviceId &device, uint64_t number, const DriveCrypto *crypto);

struct ListedIntent {
    DeviceId device{};
    uint64_t number = 0;
    IntentBody body;
};
struct IntentList {
    std::vector<ListedIntent> intents;
    size_t unreadable = 0;   // intents that could not be read or opened: they name no pack here, a reader that must not guess says so
};
// The intents whose key sorts after `after` (empty: all), read and decoded. An error status: the listing itself failed.
Result<IntentList> listIntents(ObjectStore &store, const DriveCrypto *crypto, const std::string &after = std::string());
// The pack keys ("packs/<hex>") of the objects in trash/.
Result<std::set<std::string>> listTrash(ObjectStore &store);

// One walk's view of the drive: reads gc/intent/ and trash/ at most once and asks each pack's existence at most once.
class GcGuard {
public:
    GcGuard(ObjectStore &store, const DriveCrypto *crypto) : store_(store), crypto_(crypto) {}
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
    bool loaded_ = false;
    size_t unreadable_ = 0;
    std::set<std::string> named_, trash_;
    std::map<std::string, bool> exists_;
};

}  // namespace jd
