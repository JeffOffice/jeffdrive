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
#include <string>
#include <vector>
#include "cleanplan.h"
#include "drivecrypto.h"
#include "gcguard.h"
#include "store.h"

namespace jd {

// Packs per batch between two last looks (S6).
constexpr size_t kCleanBatchPacks = 20;
// S5 is redone at most this many times when the last look finds something new.
constexpr int kCleanReplans = 3;
// A finished intent is kept this long beyond the longest retention seen.
constexpr int64_t kIntentKeepExtraSeconds = int64_t(90) * 24 * 3600;

// Each hook is asked after the step it is named for (after each pack's copy, verify, remove; after each intent put); true: stop here, as if
// this computer died, and run() returns Stopped. A kill test counts the calls.
struct CleanerHooks {
    std::function<bool()> stopAfterIntent, stopAfterCopy, stopAfterVerify, stopAfterRemove;
};

struct CleanerConfig {
    ObjectStore *store = nullptr;
    const DriveCrypto *crypto = nullptr;
    DeviceId self{};
    std::function<int64_t()> localClock;     // this computer's own clock, seconds since 1970
    bool listAfterWriteProven = true;
    std::function<bool()> settleOwn;         // S2: true when this computer's own writer state is settled (none: nothing to settle)
    CleanerHooks hooks;
};

struct CleanerReport {
    enum class Outcome {
        Idle,           // nothing to do (no plan, or an empty one)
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
    std::vector<std::string> log;
};

// The bodies of the intents for a plan: at most `cap` packs each. The caller writes them under plan.intentNumber, +1, ...
std::vector<IntentBody> intentBodies(const Plan &plan, int64_t localNow, size_t cap = kMaxIntentPacks);

// An intent is FINISHED when no pack it names is still in packs/ with the LastModified it recorded (each is gone, or was put again).
bool intentFinished(const IntentBody &body, const std::map<std::string, int64_t> &packsNow);

// R4 step 4: the packs of the intent that the fresh plan also names, with the same LastModified and size, when the retention did not
// grow. A journal that grew is NOT a reason by itself (the writers' own checks and the last look cover it).
std::vector<IntentPack> intersectIntent(const IntentBody &intent, const Plan &fresh);

// Removes one copy from trash/ (the one remover of trash/, for the sweep): the key is listed again first; absent: nothing to do (false);
// a LastModified other than the one the caller judged (a copy that is not the one it looked at): left alone (false).
Result<bool> removeTrashCopy(ObjectStore &store, const std::string &trashKey, int64_t judgedModified);

class Cleaner {
public:
    explicit Cleaner(CleanerConfig config) : c_(std::move(config)) {}
    CleanerReport run();
    IntentCache &intentCache() { return cache_; }

private:
    enum class Exec { Moved, Spent, Refused, Changed, Stopped, Failed };
    Exec execute(const ListedIntent &li, CleanerReport &r);
    Exec movePacks(const ListedIntent &li, const std::vector<IntentPack> &packs, CleanerReport &r);
    // S6: true when nothing new was seen (go on); `failed`: the bucket did not answer (r.status set).
    bool lastLook(const ListedIntent &li, const Plan &plan, const PlanInput &in, CleanerReport &r, bool &failed);
    Exec writeIntents(CleanerReport &r);
    void prune(const std::map<std::string, int64_t> &packsNow, const std::vector<ListedIntent> &own, CleanerReport &r);
    int64_t localNow() const { return c_.localClock ? c_.localClock() : 0; }

    CleanerConfig c_;
    IntentCache cache_;
};

}  // namespace jd
