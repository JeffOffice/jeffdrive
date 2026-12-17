// Reads everything plan() needs from a bucket (cleanplan.h): every computer's journal to its end with the service's LastModified of each
// batch object, the packs with their LastModified, size and index, the policies, the intents under gc/intent/, the holds under gc/hold/,
// the roster, the stamp objects and the retired records, and the service's time. It only reads: nothing here writes, copies, or removes an
// object (a test reads the source to see that this stays so). A store that does not answer makes the whole call fail (Unavailable and the
// like); anything that is readable but wrong (a damaged batch, a pack with no index) is recorded in the input for plan() to refuse on.
#pragma once
#include "cleanplan.h"
#include "drivecrypto.h"
#include "store.h"

namespace jd {

constexpr const char *kIntentPrefix = "gc/intent/";
constexpr const char *kHoldPrefix = "gc/hold/";

struct GatherOptions {
    DeviceId self{};                    // this computer
    int64_t localNow = 0;               // its own clock, seconds since 1970
    bool listAfterWriteProven = false;  // what the bucket test showed for this bucket (R10); nothing is planned unless true
};

// "gc/intent/<32 hex>-<number>": false for any other key.
bool parseIntentKey(const std::string &key, DeviceId &device, uint64_t &number);

Result<PlanInput> gatherPlanInput(ObjectStore &store, const DriveCrypto *crypto, const GatherOptions &options);

}  // namespace jd
