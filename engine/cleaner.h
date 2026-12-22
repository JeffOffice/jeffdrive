// The mover (slice E; amendments R2 and R4): the ONLY code that writes gc/intent/, copies a pack to trash/, removes packs/<x>, removes a
// copy from trash/, or removes an intent. Nothing in the product calls it yet; it is a library with tests.
//
// One run() does the next step of a sweep and reads its state from the bucket (this computer's unfinished intents), never from a local file:
//   S1 gather and plan()                         S5 after the wait: gather and plan() again, the deletable set is the intersection of the
//   S2 settle this computer's own writer state      intent and the new plan (a longer retention voids the intent)
//   S3 write the intent(s), nothing else          S6 last look before each batch of packs: a new batch, a new or changed hold, a longer
//   S4 wait: service time AND this computer's        retention or an unreadable policy stops the batch (back to S5, at most 3 times)
//      clock, both 7 days past the intent        S7 per pack: re-list packs/x and compare it with the intent's record; copy it to
//                                                   trash/<x>.<intent>.<attempt>; verify the copy; re-list again; remove packs/x
//   S9 prune this computer's finished intents older than the longest retention plus 90 days
// Any computer may clean: each cleaner writes its own intents and its own trash keys (never one key twice), so two cleaners never share an
// object. A pack put again (a new LastModified) between the plan and the copy, or the copy and the remove, is left alone.
#pragma once
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "cleanplan.h"
#include "cleanread.h"
#include "drivecrypto.h"
#include "gcguard.h"
#include "policy.h"
#include "store.h"

namespace jd {

// Packs per batch between two last looks (S6).
constexpr size_t kCleanBatchPacks = 20;
// S5 is redone at most this many times when the last look finds something new.
constexpr int kCleanReplans = 3;
// No intent and no removal while the newest policy/ object is younger than this on service time (3.7): a person who just changed the setting
// has time to change it back. Checked at S1, S5 and S6; plan() and the dry run do not know it.
constexpr int64_t kPolicyWaitSeconds = int64_t(24) * 3600;
// A finished intent is kept this long beyond the longest retention seen.
constexpr int64_t kIntentKeepExtraSeconds = int64_t(90) * 24 * 3600;

// How many bytes at the end of a pack (its trailer and index) a copy must repeat exactly before the pack is removed.
constexpr uint64_t kCleanVerifyTailBytes = 64 * 1024;

// Each hook is asked after the step it is named for (after each pack's copy, verify, second look, remove; after each intent put; after the
// last look of a batch); true: stop here, as if this computer died, and run() returns Stopped. A kill test counts the calls.
struct CleanerHooks {
    std::function<bool()> stopAfterIntent, stopAfterCopy, stopAfterVerify, stopAfterRemove;
    std::function<bool()> stopAfterLook;      // S6 passed, before the batch's first pack
    std::function<bool()> stopAfterRecheck;   // between S7.4 and S7.5: the second look at packs/x is done, the removal is not
    // A test of the simulator's checks, never set by a product: true turns the named rule off. "hold-recheck": the holds are not listed again
    // after the gather (S6, and before each removal); "policy-wait": the 24 hour rule; "trash-copy": a pack is removed with no copy in trash/;
    // "hold-order": the holds are read after the journals and a held version the journals do not show is dropped.
    std::function<bool(const char *rule)> dropRule;
    std::function<void()> afterJournals;   // a test of the simulator's checks (GatherOptions::afterJournals), null in a product
};

struct CleanerConfig {
    ObjectStore *store = nullptr;
    const DriveCrypto *crypto = nullptr;
    DeviceId self{};
    std::function<int64_t()> localClock;     // this computer's own clock, seconds since 1970
    bool listAfterWriteProven = true;
    std::function<bool()> settleOwn;         // S2: true when this computer's own writer state is settled. NONE: not settled (fails closed)
    // The highest intent number this computer ever used, kept on this computer (none: only the bucket is asked). The number is written
    // BEFORE the intent is put; a write that fails stops the put.
    std::function<uint64_t()> readIntentCounter;
    std::function<bool(uint64_t)> writeIntentCounter;
    size_t maxPacksPerIntent = kMaxIntentPacks;
    PackIndexCache *packCache = nullptr;     // the gathers read an index only for a pack this has not seen (cleanread.h); none: every index
    std::function<bool()> stop;              // true: the gathers end at once (their status is Paused); the program is stopping
    CleanerHooks hooks;
};

struct CleanerReport {
    enum class Outcome {
        Idle,           // nothing to do (no plan, or an empty one)
        PolicyWait,     // the newest policy/ object is under 24 hours old (kPolicyWaitSeconds): no intent, no removal
        Refused,        // plan() refused: `refused` says why; nothing was written
        NotSettled,     // S2 did not settle: no intent was written
        IntentWritten,  // S3: `intentsWritten` intents are in the bucket, the wait runs
        Waiting,        // an intent of this computer has not waited long enough on both clocks
        Executed,       // an intent was worked through (see the counts)
        Changed,        // S6 found something new three times: nothing more this run
        Stopped,        // a hook said stop
        Failed,         // the bucket did not answer: `status`
    };
    Outcome outcome = Outcome::Idle;
    Status status;
    bool isRefused = false;
    Refused refused;
    size_t intentsWritten = 0;
    size_t copied = 0, verified = 0, removed = 0;
    size_t skipped = 0;     // a pack left alone: changed, absent, not in the new plan, or its copy did not verify
    size_t voided = 0;      // intents void by a longer retention
    size_t pruned = 0;
    size_t intentsDropped = 0;   // intents removed at once: nothing in them was still deletable and nothing of them was ever moved
    std::vector<std::string> log;
};

// The bodies of the intents for a plan: at most `cap` packs each. The caller writes them under plan.intentNumber, +1, ...
std::vector<IntentBody> intentBodies(const Plan &plan, int64_t localNow, size_t cap = kMaxIntentPacks);

// An intent is FINISHED when no pack it names is still in packs/ with the LastModified it recorded (each is gone, or was put again).
bool intentFinished(const IntentBody &body, const std::map<std::string, int64_t> &packsNow);

// R4 step 4: the packs of the intent that the fresh plan also names, with the same LastModified and size, when the retention did not
// grow. A journal that grew is NOT a reason by itself (the writers' own checks and the last look cover it).
// `probes` (a test's counter): how many keys were looked up; the work is one lookup per pack of the intent, never a pack against a pack.
std::vector<IntentPack> intersectIntent(const IntentBody &intent, const Plan &fresh, size_t *probes = nullptr);

// The packs of the intent that are still in the bucket (`inPacks`, with the LastModified they have now) as recorded and are not in `kept`.
// Also one lookup per pack.
std::vector<std::string> intentPacksLeftOut(const IntentBody &intent, const std::vector<IntentPack> &kept, const std::map<std::string, int64_t> &inPacks,
                                            size_t *probes = nullptr);

// Removes one copy from trash/ (the one remover of trash/, for the sweep): the key is listed again first; absent: nothing to do (false);
// a LastModified other than the one the caller judged (a copy that is not the one it looked at): left alone (false). A key that is not
// under trash/ is refused (BadArgument) and nothing is removed.
Result<bool> removeTrashCopy(ObjectStore &store, const std::string &trashKey, int64_t judgedModified);

// True when the newest of `policies` was written less than kPolicyWaitSeconds before `serviceNow` (a later one: also true).
bool policyTooYoung(const std::vector<PolicyEntry> &policies, int64_t serviceNow);

class Cleaner {
public:
    explicit Cleaner(CleanerConfig config) : c_(std::move(config)) {}
    CleanerReport run();
    IntentCache &intentCache() { return cache_; }

private:
    enum class Exec { Moved, Spent, Refused, Changed, Stopped, Failed, PolicyWait };
    Exec execute(const ListedIntent &li, CleanerReport &r);
    Exec movePacks(const ListedIntent &li, const std::vector<IntentPack> &packs, const PlanInput &in, CleanerReport &r);
    // S6: true when nothing new was seen (go on); `failed`: the bucket did not answer (r.status set).
    bool lastLook(const ListedIntent &li, const Plan &plan, const PlanInput &in, CleanerReport &r, bool &failed);
    // One LIST of gc/hold/: true when every fresh hold is one the plan read (same key, same LastModified).
    bool holdsUnchanged(const PlanInput &in, int64_t serviceNow, CleanerReport &r, bool &failed);
    bool dropped(const char *rule) const { return c_.hooks.dropRule && c_.hooks.dropRule(rule); }
    bool policyWait(const std::vector<PolicyEntry> &policies, int64_t serviceNow) const { return !dropped("policy-wait") && policyTooYoung(policies, serviceNow); }
    // An intent whose S5 intersection is empty: removed at once when it moved nothing, else it counts as finished.
    Exec emptyIntersection(const ListedIntent &li, CleanerReport &r);
    Exec writeIntents(CleanerReport &r);
    void prune(const std::map<std::string, int64_t> &packsNow, const std::vector<ListedIntent> &own, CleanerReport &r);
    int64_t localNow() const { return c_.localClock ? c_.localClock() : 0; }

    CleanerConfig c_;
    IntentCache cache_;
    uint64_t lastNumber_ = 0;                // the highest intent number this object used
    int64_t lookNow_ = 0;                    // the service time of the last look (S6)
    std::set<std::string> finishedNow_;      // intents this run found finished by the S5 rule (they name no pack worth moving)
    std::set<std::string> droppedNow_;       // intents this run removed because they moved nothing
};

// ---- The trash sweep (3.4): any computer, no intent ----

// A copy in trash/ stays this long on the service's clock (from its LastModified) AND on this computer's own clock (from the moment this
// computer first saw its key).
constexpr int64_t kTrashKeepSeconds = int64_t(14) * 24 * 3600;

// The intent key ("gc/intent/<32 hex>-<8 digits>") a trash key carries; empty for a key with no intent (an unsuffixed copy) or any other key.
std::string intentKeyOfTrashKey(const std::string &trashKey);

struct SweepConfig {
    ObjectStore *store = nullptr;
    const DriveCrypto *crypto = nullptr;
    DeviceId self{};
    std::function<int64_t()> localClock;     // this computer's own clock, seconds since 1970
    bool listAfterWriteProven = true;
    // `state/trash-seen` of this computer: when it first saw each trash key. Empty: kept in the Sweeper only (a test). A file that is
    // missing or cannot be read means every key is new (the safe way: another 14 days).
    std::string seenPath;
    PackIndexCache *packCache = nullptr;     // as CleanerConfig::packCache
    std::function<bool()> stop;              // true: stop before the next copy is removed (the program is stopping)
    // A test's hook, called right before a copy is removed (after the sweep judged it).
    std::function<void(const std::string &trashKey)> beforeRemove;
    // A test of the simulator's checks, never set by a product: true for "liveness" turns off the restore-before-empty check.
    std::function<bool(const char *rule)> dropRule;
};

struct SweepReport {
    enum class Outcome {
        Idle,       // trash/ is empty
        Done,       // the sweep ran (see the counts)
        Refused,    // the fresh gather was refused (`refused`): nothing was removed
        Failed,     // the bucket did not answer: `status`
    };
    Outcome outcome = Outcome::Idle;
    Status status;
    bool isRefused = false;
    Refused refused;
    size_t seen = 0;           // copies in trash/
    size_t young = 0;          // kept: not 14 days old on both clocks
    size_t unfinished = 0;     // kept: the intent that made it is not finished (or an intent cannot be read)
    size_t kept = 0;           // kept for another reason (a restored pack, an index that cannot be read, a changed key)
    size_t restored = 0;       // packs copied back to packs/
    size_t removed = 0;
    bool stopped = false;      // `stop` said so
    std::vector<std::string> log;
};

class Sweeper {
public:
    explicit Sweeper(SweepConfig config) : c_(std::move(config)) {}
    SweepReport run();

private:
    SweepConfig c_;
    std::map<std::string, int64_t> seenMemory_;
};

}  // namespace jd
