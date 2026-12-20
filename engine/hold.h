// Holds (design R8): a restore to a day or an export names the versions it will read in gc/hold/<computer>-<number>, renews the object
// every hour, and removes it when it is done. A cleanup reads a hold that has not gone 24 hours of service time without renewal and counts
// the pieces of the versions it names as live (cleanplan.h). This file is the hold's body (encode, decode), its key, and the one object
// that writes, renews, checks and removes a hold; it is the only code that removes anything under gc/hold/.
#pragma once
#include <functional>
#include <string>
#include <vector>
#include "drivecrypto.h"
#include "journal.h"
#include "store.h"

namespace jd {

constexpr size_t kHoldDigits = 8;
// One object names at most this many versions (28 bytes each, 28 MB); a longer list is written as several objects.
constexpr size_t kMaxHoldVersions = 1000000;
constexpr uint64_t kMaxHoldBytes = uint64_t(32) << 20;
// A hold is renewed when this long (this computer's clock, ms) has passed since it was last written.
constexpr int64_t kHoldRenewMs = int64_t(3600) * 1000;

struct HoldBody {
    int64_t serviceTime = 0;           // the service's time when it was written (informational: a hold's age is its LastModified)
    std::vector<VersionId> versions;   // the versions the restore or export will read
};

// "gc/hold/<32 hex>-<8 digits>" (number >= 1); parseHoldKey() reads it back, false for any other key.
std::string holdKey(const DeviceId &device, uint64_t number);
bool parseHoldKey(const std::string &key, DeviceId &device, uint64_t &number);

// The object to store under holdKey(device, number): the body, sealed on an encrypted drive and bound to the key.
Bytes encodeHold(const HoldBody &body, const DeviceId &device, uint64_t number, const DriveCrypto *crypto);
// Corrupt for bytes that are not a hold for exactly this key (damaged, cut short, from another key or drive).
Result<HoldBody> decodeHold(const Bytes &bytes, const DeviceId &device, uint64_t number, const DriveCrypto *crypto);

// Removes one hold object. The only call in the engine that removes under gc/hold/.
Status removeHold(ObjectStore &store, const std::string &key);

class HoldKeeper {
public:
    // nextNumber gives a number for each object; clockMs is this computer's clock (renewal is by it, so a test can move it).
    HoldKeeper(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &device, std::function<uint64_t()> nextNumber,
               std::function<int64_t()> clockMs);
    ~HoldKeeper() { finish(); }
    HoldKeeper(const HoldKeeper &) = delete;
    HoldKeeper &operator=(const HoldKeeper &) = delete;

    // Writes the hold for these versions (none: nothing is written). Nothing may be read from the versions before it succeeds.
    Status begin(std::vector<VersionId> versions);
    // False only when an object of the hold is known to be gone. A bucket that cannot answer says "held": the hold is not known lost.
    bool stillHeld();
    // Writes every object again (the same keys, so the service's LastModified moves) when an hour has passed since the last write.
    Status renewIfDue();
    // Removes the hold; safe to call again.
    void finish();
    size_t objects() const { return keys_.size(); }
    const std::vector<std::string> &keys() const { return keys_; }

private:
    Status writeAll();
    ObjectStore &store_;
    const DriveCrypto *crypto_;
    DeviceId device_;
    std::function<uint64_t()> next_;
    std::function<int64_t()> clock_;
    std::vector<std::vector<VersionId>> parts_;
    std::vector<uint64_t> numbers_;
    std::vector<std::string> keys_;
    int64_t wroteAt_ = 0;
};

}  // namespace jd
