// Packs: many pieces in one object, so 100,000 small files are a few
// thousand uploads. The layout is published in docs/format.md; changing
// anything here is a format change.
//
//   [piece bytes, one after another][index][trailer]
//
// A reader fetches the trailer with one byte-range request, then the index
// with a second, and never needs the whole pack.
#pragma once
#include <string>
#include <unordered_set>
#include <vector>
#include "fingerprint.h"
#include "pieceindex.h"
#include "store.h"

namespace jd {

// The size at which a writer seals a pack. A piece is never split, so a pack
// can be up to kMaxPiece larger; the last pack of a run may be much smaller.
constexpr size_t kPackTarget = 16 * 1024 * 1024;
// Most pieces one pack may hold. Bounds the index a reader will accept.
constexpr size_t kPackMaxEntries = 1u << 20;
constexpr uint32_t kPackVersion = 1;
constexpr size_t kPackEntrySize = 44;    // 32 fingerprint + 8 offset + 4 length
constexpr size_t kPackTrailerSize = 32;
constexpr const char *kPackPrefix = "packs/";

struct PackEntry {
    Fingerprint fp;
    uint64_t offset = 0;
    uint32_t length = 0;
};

// What the trailer says, after it has been checked against the object's size.
struct PackTrailer {
    uint64_t indexOffset = 0;  // also the size of the piece-bytes area
    uint32_t count = 0;
};

// Appends the index and trailer to `pack`, which holds the piece bytes.
void sealPack(Bytes &pack, const std::vector<PackEntry> &entries);
// "packs/" plus the hex SHA-256 of the whole pack.
std::string packKeyFor(const Bytes &pack);

// `trailer` is the last bytes of the object (at most kPackTrailerSize), and
// objectSize its whole size. Nothing is trusted: every field is checked.
Status parseTrailer(const Bytes &trailer, uint64_t objectSize, PackTrailer &out);
// `index` is exactly the bytes the trailer says the index occupies.
Status parseIndex(const Bytes &index, const PackTrailer &trailer, std::vector<PackEntry> &out);
// Two byte-range requests: the trailer, then the index.
Result<std::vector<PackEntry>> readPackIndex(ObjectStore &store, const std::string &packKey);
// One byte-range request. The bytes come back only if they hash to `fp`.
Result<Bytes> readPiece(ObjectStore &store, const PieceLocation &where, const Fingerprint &fp);

// Gathers pieces into packs and puts each pack when it is full. Holds about
// one pack in memory.
class PackWriter {
public:
    PackWriter(ObjectStore &store, PieceIndex &index, size_t target = kPackTarget);
    // Returns the piece's fingerprint. A piece already in the index or in the
    // pack being built is not stored again. The piece is findable through the
    // index only after its pack has been put (when the pack fills, or flush()).
    Result<Fingerprint> add(const uint8_t *data, size_t size);
    // Puts the pack being built, if it has any pieces. Safe to call again
    // after a failure: the same pack is retried.
    Status flush();
    size_t packsPut() const { return packsPut_; }

private:
    Status seal();
    ObjectStore &store_;
    PieceIndex &index_;
    size_t target_;
    Bytes data_;
    std::vector<PackEntry> entries_;
    std::unordered_set<Fingerprint, FingerprintHash> pending_;
    size_t packsPut_ = 0;
};

}  // namespace jd
