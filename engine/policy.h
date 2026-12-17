// The drive's retention policy: how long old versions and deleted files are to be kept. A setting of the whole
// drive, not of a computer, so it lives in the bucket as numbered objects, "policy/<computer>/<8 digits>": a
// computer that changes it writes its own next number (a write that refuses to replace), and no object is ever
// replaced or deleted. Each records the setting (days, or Forever) and the time the SERVICE gave when it was written
// (its Date header), never this computer's clock. Sealed on an encrypted drive, like the roster.
//
// The drive's setting is the newest policy by the service's LastModified of its object (newestPolicy: the one place
// that decides what "newest" means; the recorded time is only a fallback). Equal times go to the LONGER value (never to a
// computer's id), and of one computer's own policies at one time the higher number. A policy later than the service's time
// plus an hour is "in the future": it is neither the newest nor in force until the time reaches it, and meanwhile it can only
// LENGTHEN what is kept, never shorten it. A new policy is ordered after every policy its writer saw (writePolicy).
// What counts is the EFFECTIVE retention: the longest setting in force at any moment of the last 7 days. A longer setting therefore takes effect at once, a shorter one 7 days after it was chosen, and choosing the
// old value again within those 7 days means nothing ever went shorter. A drive with no policy keeps everything
// (Forever). Nothing here removes anything from a bucket.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "drivecrypto.h"
#include "journal.h"
#include "store.h"

namespace jd {

constexpr const char *kPolicyPrefix = "policy/";
constexpr size_t kPolicyDigits = 8;
// The setting "Forever" (never a number of days a person can choose).
constexpr uint64_t kForeverDays = UINT64_MAX;
// How long a shorter setting waits before it takes effect.
constexpr int64_t kRetentionWaitSeconds = int64_t(7) * 24 * 3600;
// The setting of a drive made by the setup.
constexpr uint64_t kNewDriveRetentionDays = 30;
// A reader never fetches more than this of one policy object; a longer one is damaged.
constexpr uint64_t kMaxPolicyObjectBytes = 256;
// A reader takes at most this many policy objects (real drives: a handful; one per change of the setting).
constexpr size_t kMaxPolicyObjects = 10000;
// The most days a setting can be (100 years); more is refused as unreadable, except Forever's own encoding.
constexpr uint64_t kMaxPolicyDays = 36500;
// The times a policy may carry: 2020-01-01 up to (not including) 2200-01-01, in seconds since 1970. Anything else is unreadable.
constexpr int64_t kEarliestPolicySeconds = 1577836800;
constexpr int64_t kLatestPolicySeconds = 7258118400;
// A policy later than the service's time by more than this is in the future (see above).
constexpr int64_t kPolicyFutureSlackSeconds = 3600;
// Days as seconds, saturating at INT64_MAX (Forever and anything beyond a hundred years too). The one place that multiplies
// days: nothing converts a number of days with a raw "* 86400".
int64_t daysToSeconds(uint64_t days);

struct PolicyEntry {
    DeviceId device{};
    uint64_t number = 0;       // 1, 2, ... of this computer
    uint64_t days = kForeverDays;
    int64_t atSeconds = 0;     // the service's time when it was written
    bool initial = false;      // the first setting of a new drive: it holds for all time before it, too
    // The service's LastModified of the policy object (kNoTime when the store did not give one). This is the time
    // everything below is ordered and measured by (when()): the service wrote it, so no computer's clock, and no
    // time a writer put in the object, can reorder policies or shorten the wait. atSeconds is only the fallback
    // for a store that lists no times.
    int64_t modified = kNoTime;
    int64_t when() const { return modified != kNoTime ? modified : atSeconds; }
};

// "policy/<computer>/" and "policy/<computer>/<8 digits>" (number >= 1).
std::string policyPrefix(const DeviceId &d);
std::string policyKey(const DeviceId &d, uint64_t number);
bool parsePolicyKey(const std::string &key, DeviceId &d, uint64_t &number);

// The object to store under policyKey(e.device, e.number), sealed on an encrypted drive and bound to its key.
Bytes encodePolicy(const PolicyEntry &e, const DriveCrypto *crypto);
// Corrupt if the bytes are not a policy for exactly this key.
Result<PolicyEntry> decodePolicy(const Bytes &bytes, const DeviceId &d, uint64_t number, const DriveCrypto *crypto);

// Every policy of the drive. `unreadable` counts policy objects that could not be read or opened, and those past
// kMaxPolicyObjects: a reader that must not shorten anything treats the drive as Forever then (retentionState does).
// `stray` counts keys under policy/ that are no policy's key at all (a placeholder some services make, a leftover): skipped,
// they say nothing about any computer's setting. An error status: the listing itself failed.
struct PolicySet {
    std::vector<PolicyEntry> entries;
    size_t unreadable = 0;
    size_t stray = 0;
};
Result<PolicySet> readPolicies(ObjectStore &store, const DriveCrypto *crypto);

// Writes the next policy of computer `d` and gives it back. `initial`: see PolicyEntry. It reads every policy first, so the new
// one is ordered after all it saw: the recorded time is max(the store's serviceTime(), the newest seen + 1 second). On a store
// that lists LastModified the service orders by its own time, which cannot be moved: a write while the service's time is
// before the newest policy's (a clock that stepped back) is refused with Unavailable and writes nothing. An error in the time
// or the write is returned and nothing is written; so is a time no policy may carry (kEarliestPolicySeconds...).
Result<PolicyEntry> writePolicy(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t days, bool initial = false);

// The newest policy by the service's LastModified of its object (the recorded time when the store gave none). Equal times: of
// the computers' last policies at that time the one with the LONGEST days, then the larger id; one computer's own: the higher
// number. Null when there is none. This is the one place that decides what "newest" means.
const PolicyEntry *newestPolicy(const std::vector<PolicyEntry> &entries);
// The same among the policies not in the future at `nowSeconds` (see above).
const PolicyEntry *newestPolicy(const std::vector<PolicyEntry> &entries, int64_t nowSeconds);

// The setting in force at `atSeconds`: the newest policy written (by LastModified) at or before it; for a time before every policy,
// the first policy's own setting when it is an initial one, else Forever.
uint64_t retentionInForce(const std::vector<PolicyEntry> &entries, int64_t atSeconds);

// The longest setting in force at any moment of [now - 7 days, now], and any policy in the future that is longer (it lengthens
// at once, it never shortens). Forever when there is no policy.
uint64_t effectiveRetention(const std::vector<PolicyEntry> &entries, int64_t nowSeconds);

struct RetentionState {
    uint64_t chosenDays = kForeverDays;     // the setting in force now (what the person chose last)
    uint64_t effectiveDays = kForeverDays;  // what the drive keeps by (never shorter than chosen)
    bool pending = false;                   // a shorter setting waits: effective is longer than chosen
    int64_t takesEffectAt = 0;              // when effective becomes chosen (service seconds); 0 when not pending
    // What Undo writes: the longest setting in force at any moment of the 7 days before the newest policy was written (so
    // 365 -> 30 -> 7 gives 365, not 30). Meaningful only while canUndo.
    uint64_t previousDays = kForeverDays;
    // A shorter setting waits, the newest policy is not in the future, and Undo would restore something longer than the
    // setting in force. False after an Undo (it makes the old value the newest).
    bool canUndo = false;
    DeviceId newestDevice{};                // the newest policy (not in the future): an Undo names it, and is refused when it is no longer the newest
    uint64_t newestNumber = 0;              // 0: there is none
    int64_t nowSeconds = 0;                 // the service's time this was worked out at
    size_t unreadable = 0;                  // policy objects that could not be read: effective is Forever then, pending and canUndo are off
    size_t ignoredFuture = 0;               // policies in the future (they only lengthen)
};
RetentionState retentionState(const std::vector<PolicyEntry> &entries, int64_t nowSeconds, size_t unreadable = 0);

}  // namespace jd
