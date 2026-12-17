// The drive's retention policy: how long old versions and deleted files are to be kept. A setting of the whole
// drive, not of a computer, so it lives in the bucket as numbered objects, "policy/<computer>/<8 digits>": a
// computer that changes it writes its own next number (a write that refuses to replace), and no object is ever
// replaced or deleted. Each records the setting (days, or Forever) and the time the SERVICE gave when it was written
// (its Date header), never this computer's clock. Sealed on an encrypted drive, like the roster.
//
// The drive's setting is the newest policy by the service's LastModified of its object (newestPolicy: the one place
// that decides what "newest" means; the recorded time is only a fallback). What counts is the EFFECTIVE retention: the longest setting in force at any moment of the last
// 7 days. A longer setting therefore takes effect at once, a shorter one 7 days after it was chosen, and choosing the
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

// Every policy of the drive. `unreadable` counts objects that could not be read or opened (a reader that needs the
// whole truth must refuse then). An error status: the listing itself failed.
struct PolicySet {
    std::vector<PolicyEntry> entries;
    size_t unreadable = 0;
};
Result<PolicySet> readPolicies(ObjectStore &store, const DriveCrypto *crypto);

// Writes the next policy of computer `d` and gives it back. `initial`: see PolicyEntry. The time is the store's
// serviceTime(); an error there, or in the write, is returned and nothing is written.
Result<PolicyEntry> writePolicy(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t days, bool initial = false);

// The drive's current policy: the newest by the service's LastModified of its object (then by computer, then
// number). Null when there is none. This is the one place that decides what "newest" means.
const PolicyEntry *newestPolicy(const std::vector<PolicyEntry> &entries);

// The setting in force at `atSeconds`: the newest policy written (by LastModified) at or before it; for a time before every policy,
// the first policy's own setting when it is an initial one, else Forever.
uint64_t retentionInForce(const std::vector<PolicyEntry> &entries, int64_t atSeconds);

// The longest setting in force at any moment of [now - 7 days, now]. Forever when there is no policy.
uint64_t effectiveRetention(const std::vector<PolicyEntry> &entries, int64_t nowSeconds);

struct RetentionState {
    uint64_t chosenDays = kForeverDays;     // the setting in force now (what the person chose last)
    uint64_t effectiveDays = kForeverDays;  // what the drive keeps by (never shorter than chosen)
    bool pending = false;                   // a shorter setting waits: effective is longer than chosen
    int64_t takesEffectAt = 0;              // when effective becomes chosen (service seconds); 0 when not pending
    uint64_t previousDays = kForeverDays;   // the setting before the newest policy (what Undo writes)
    bool canUndo = false;                   // pending (what Undo writes is previousDays)
};
RetentionState retentionState(const std::vector<PolicyEntry> &entries, int64_t nowSeconds);

}  // namespace jd
