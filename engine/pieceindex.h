// Where every known piece lives: fingerprint -> (pack, offset, length).
// Kept in memory. It is filled as packs are sealed, or rebuilt from the
// bucket by reading the index at the end of every pack.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "fingerprint.h"
#include "store.h"

namespace jd {

// Fingerprints are already uniformly random, so any 8 bytes of one hash well.
struct FingerprintHash {
    size_t operator()(const Fingerprint &f) const {
        size_t h;
        std::memcpy(&h, f.data(), sizeof h);
        return h;
    }
};

struct PieceLocation {
    std::string packKey;
    uint64_t offset = 0;
    uint32_t length = 0;
};

class PieceIndex {
public:
    bool contains(const Fingerprint &f) const { return pieces_.count(f) != 0; }
    bool find(const Fingerprint &f, PieceLocation &out) const;
    // The first location recorded for a fingerprint wins: two packs holding
    // the same piece (two computers raced) are both correct.
    void add(const Fingerprint &f, const std::string &packKey, uint64_t offset, uint32_t length);
    size_t size() const { return pieces_.size(); }
    size_t packCount() const { return packKeys_.size(); }
    // About how big a pack object is, from the pieces recorded for it (the end
    // of the furthest piece plus its index and trailer). Only a guess for
    // choosing between one whole-pack request and several ranges; 0 if unknown.
    uint64_t packSizeEstimate(const std::string &packKey) const;
    void clear();

    // Forgets everything, then lists packs/ and reads each pack's trailer and
    // index by byte range. A pack that cannot be read as a pack is skipped
    // (its key goes into `damaged` when given): one bad object must not make
    // the rest of the drive unreadable. Any other error stops the rebuild.
    Status rebuild(ObjectStore &store, std::vector<std::string> *damaged = nullptr);

private:
    struct Slot {
        uint64_t offset;
        uint32_t pack;  // position in packKeys_
        uint32_t length;
    };
    std::unordered_map<Fingerprint, Slot, FingerprintHash> pieces_;
    std::vector<std::string> packKeys_;
    std::unordered_map<std::string, uint32_t> packIds_;
    struct PackFacts {
        uint64_t dataEnd = 0;
        uint64_t entries = 0;
    };
    std::vector<PackFacts> packFacts_;  // by position in packKeys_
};

}  // namespace jd
