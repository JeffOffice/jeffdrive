// Reads everything plan() needs from a bucket (cleanplan.h): every computer's journal to its end with the service's LastModified of each
// batch object, the packs with their LastModified, size and index, the policies, the intents under gc/intent/, the holds under gc/hold/,
// the roster, the stamp objects and the retired records, and the service's time. It only reads: nothing here writes, copies, or removes an
// object (a test reads the source to see that this stays so). A store that does not answer makes the whole call fail (Unavailable and the
// like); anything that is readable but wrong (a damaged batch, a pack with no index) is recorded in the input for plan() to refuse on.
#pragma once
#include <functional>
#include <map>
#include <mutex>
#include "cleanplan.h"
#include "drivecrypto.h"
#include "store.h"

namespace jd {

// The pieces of each pack's index kept on this computer (state/cache/clean-packs), so a cleanup run reads the index of a pack it has not seen
// before and no other. An entry is keyed by the pack's key, its LastModified and its size: a pack put again under the same key (another
// LastModified or size) is read again. The trailer is still read and checked on every run (the tail is fetched for the size anyway), and an
// entry also holds where the index lies and a hash of its pieces: a trailer that says anything else, or an entry whose pieces do not match
// their hash, is a miss. The file ends in a checksum, and a file that does not check, or is not this format, is empty.
// A pack put under a key with no LastModified is never kept. Real drives: a pack holds a few hundred pieces and a drive some thousands of
// packs, so under a tenth of the cap; past the cap the excess is simply read each time (the file only ever holds what fits).
constexpr uint64_t kPackIndexCacheMaxBytes = 64ull << 20;

class PackIndexCache {
public:
    using Pieces = std::vector<std::pair<Fingerprint, uint32_t>>;
    // `path` empty: kept in memory only (a test).
    explicit PackIndexCache(std::string path = std::string(), uint64_t maxBytes = kPackIndexCacheMaxBytes);
    // True and `out` set when an entry matches key, modified and bytes exactly, the trailer's index offset and length too, and the pieces
    // still match the hash taken when they were kept.
    bool lookup(const std::string &key, int64_t modified, uint64_t bytes, uint64_t indexOffset, uint64_t indexBytes, Pieces &out);
    void add(const std::string &key, int64_t modified, uint64_t bytes, uint64_t indexOffset, uint64_t indexBytes, const Pieces &pieces);
    // The listing was complete: entries for keys not in `present` are dropped. Saves the file when anything changed. False: not saved.
    bool finish(const std::map<std::string, int64_t> &present);
    uint64_t hits() const { return hits_; }
    uint64_t misses() const { return misses_; }
    uint64_t bytesKept() const { return bytes_; }

private:
    struct Entry {
        int64_t modified = kNoTime;
        uint64_t bytes = 0;
        uint64_t indexOffset = 0, indexBytes = 0;
        Fingerprint hash{};   // of the pieces
        Pieces pieces;
    };
    static Fingerprint hashOf(const Pieces &pieces);
    static uint64_t cost(const std::string &key, const Entry &e) { return 128 + key.size() + e.pieces.size() * 36; }
    void load();
    std::mutex m_;
    std::string path_;
    uint64_t max_;
    std::map<std::string, Entry> entries_;
    uint64_t bytes_ = 0, hits_ = 0, misses_ = 0;
    bool dirty_ = false;
};

constexpr const char *kIntentPrefix = "gc/intent/";
constexpr const char *kHoldPrefix = "gc/hold/";

struct GatherOptions {
    DeviceId self{};                    // this computer
    int64_t localNow = 0;               // its own clock, seconds since 1970
    bool listAfterWriteProven = false;  // what the bucket test showed for this bucket (R10); nothing is planned unless true
    PackIndexCache *packCache = nullptr;   // when set, an index already read for the same pack (key, LastModified, size) is not read again
    // Asked between pages of a listing, between computers' journals and between packs: true ends the gather at once, with Status::Paused.
    std::function<bool()> stop;
    // A test of the simulator's checks, never set by a product: read the holds after the journals and drop from each hold a version no batch
    // read shows (the rule "holds first" turned off).
    bool holdsAfterJournals = false;
    // A test of the simulator's checks, never set by a product (null): called once the journals are read and before gc/hold/ is read (with the
    // holds read first it is called at the same place, after them), so a test can write a hold at that moment.
    std::function<void()> afterJournals;
};

// "gc/intent/<32 hex>-<number>": false for any other key.
bool parseIntentKey(const std::string &key, DeviceId &device, uint64_t &number);

Result<PlanInput> gatherPlanInput(ObjectStore &store, const DriveCrypto *crypto, const GatherOptions &options);

}  // namespace jd
