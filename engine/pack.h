// Packs: many pieces in one object, so 100,000 small files are a few
// thousand uploads. The layout is published in docs/format.md; changing
// anything here is a format change.
//
//   [piece bytes, one after another][index][trailer]
//
// A reader fetches the trailer with one byte-range request, then the index
// with a second, and never needs the whole pack.
#pragma once
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>
#include "drivecrypto.h"
#include "fingerprint.h"
#include "pieceindex.h"
#include "store.h"
#include "transferpool.h"

namespace jd {

// The size at which a writer seals a pack. A piece is never split, so a pack
// can be up to kMaxPiece larger; the last pack of a run may be much smaller.
constexpr size_t kPackTarget = 16 * 1024 * 1024;
// Most pieces one pack may hold. Bounds the index a reader will accept.
constexpr size_t kPackMaxEntries = 1u << 20;
constexpr uint32_t kPackVersion = 1;        // plain
constexpr uint32_t kPackVersionSealed = 2;  // pieces and index sealed
constexpr size_t kPackEntrySize = 44;    // 32 fingerprint + 8 offset + 4 length
constexpr size_t kPackTrailerSize = 32;
// The most bytes a pack object may have. A writer's data area is `Device::Options::packTarget` (kPackTarget,
// 16 MiB, unless an option or the speed tool's --pack-mb raises it, to 64 MiB at most) plus one piece (4 MiB,
// and 48 for a seal), then an index of 44 bytes a piece plus 48, and the 32-byte trailer. At the default that
// is under 64 MiB even with a full index of 1,048,576 entries; at a 64 MiB target the data area alone is up to
// 68 MiB, and the limit still holds because every piece but a file's last is at least 256 KiB, so a real index
// is a few hundred KiB. A longer object is damaged and is never fetched whole.
constexpr uint64_t kMaxPackObjectBytes = 96ull << 20;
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
    uint32_t version = kPackVersion;
    uint64_t indexBytes = 0;   // what the index occupies in the object (sealed: count * 44 + seal overhead)
};

// Appends the index and trailer to `pack`, which holds the piece bytes. With
// `crypto` the index is sealed and the trailer says version 2.
void sealPack(Bytes &pack, const std::vector<PackEntry> &entries, const DriveCrypto *crypto = nullptr);
// "packs/" plus the hex SHA-256 of the whole pack.
std::string packKeyFor(const Bytes &pack);

// A pack's name as a batch announces it (the 32 bytes behind "packs/"), and back. False if `key` is not a pack key.
std::string packKeyOfName(const Fingerprint &name);
bool packNameOfKey(const std::string &key, Fingerprint &name);

// `trailer` is the last bytes of the object (at most kPackTrailerSize), and
// objectSize its whole size. Nothing is trusted: every field is checked.
// A pack of the other kind (plain on an encrypted drive, or sealed on a plain
// one) is refused as damaged.
Status parseTrailer(const Bytes &trailer, uint64_t objectSize, PackTrailer &out, const DriveCrypto *crypto = nullptr);
// `index` is exactly the bytes the trailer says the index occupies. Entry
// lengths of a sealed pack are the sealed lengths.
Status parseIndex(const Bytes &index, const PackTrailer &trailer, std::vector<PackEntry> &out,
                  const DriveCrypto *crypto = nullptr);
// Two byte-range requests: the trailer, then the index.
Result<std::vector<PackEntry>> readPackIndex(ObjectStore &store, const std::string &packKey,
                                             const DriveCrypto *crypto = nullptr);
// The index of a pack whose bytes are all in hand: the trailer is read from its last 32 bytes and the index
// from where the trailer says it is, with the same checks as readPackIndex() (no request is made).
Result<std::vector<PackEntry>> parseWholePackIndex(const Bytes &whole, const DriveCrypto *crypto = nullptr);
// A sealed pack made with a key number this drive does not have: the status
// is Corrupt, and this tells it from damage. (A later version may add keys.)
bool isUnknownKey(const Status &st);
// What a piece of `plainLength` bytes occupies in a pack.
inline uint32_t storedLength(const DriveCrypto *crypto, uint32_t plainLength) {
    return crypto ? plainLength + uint32_t(kSealOverhead) : plainLength;
}
// Opens and checks a piece as it lies in a pack: `stored` bytes at `data`.
// On success `*plain` points at the piece's own bytes (inside `data` for a
// plain drive, inside `scratch` for a sealed one) and the fingerprint matched.
Status openPiece(const DriveCrypto *crypto, const uint8_t *data, size_t stored, const Fingerprint &fp,
                 Bytes &scratch, const uint8_t **plain, size_t *plainSize);
// The whole pack, for a reader that checks many pieces of it. A pack longer than kMaxPackObjectBytes
// is Corrupt, and no more than that many bytes plus one are fetched.
Result<Bytes> readWholePack(ObjectStore &store, const std::string &packKey);
// One byte-range request. The bytes come back (opened) only if they hash to `fp`.
Result<Bytes> readPiece(ObjectStore &store, const PieceLocation &where, const Fingerprint &fp,
                        const DriveCrypto *crypto = nullptr);

// Gathers pieces into packs and puts each pack when it is full. Without a pool it holds about one
// pack in memory and puts each pack where it stands. With a pool the full pack is handed over and the
// caller goes on cutting, so the next packs are cut, hashed, and sealed while puts are in flight.
// Memory is bounded: at most pool->workers() packs are being put, at most as many more are finished
// and waiting for a connection, and one is being built, so 2 x workers + 1 (the caller waits when
// 2 x workers have been handed over and not yet taken in). A connection that frees takes the next
// waiting pack at once, whichever pack it was that finished, so no connection sits idle while
// the caller waits for the oldest put. The index, the "written" notice, and every other change of
// state are made on the caller's thread, when it takes a finished pack in (in order, when the
// bound is reached, and in flush()).
class PackWriter {
public:
    PackWriter(ObjectStore &store, PieceIndex &index, size_t target = kPackTarget, const DriveCrypto *crypto = nullptr,
               TransferPool *pool = nullptr);
    ~PackWriter();
    // Returns the piece's fingerprint. A piece already in the index or in the
    // pack being built is not stored again. The piece is findable through the
    // index only after its pack has been put (when the pack fills, or flush()).
    Result<Fingerprint> add(const uint8_t *data, size_t size);
    // Puts the pack being built, if it has any pieces, and waits until every pack on its way is in
    // the bucket and in the index (or says why not). Without a pool it is safe to call again after a
    // failure: the same pack is retried. With a pool a pack that failed is dropped and the writer
    // keeps the first failure: the packs that did arrive stay in the index; the caller starts over.
    Status flush();
    size_t packsPut() const { return packsPut_; }
    // The most packs held at once (on their way, plus the one being built).
    size_t peakPacksHeld() const;
    // Packs with their bytes in memory now: being put or waiting for a connection, and the one being built.
    size_t packsHeld();
    // Seconds the caller waited for a pack on its way: for a free slot while a full pack was ready (slot), and in flush().
    double slotWaitSeconds() const { return slotWait_; }
    // How many packs per worker may be handed over and not yet taken in (2 unless set; at least 1).
    void setAhead(size_t perWorker) { ahead_ = std::max<size_t>(1, perWorker); }
    double flushWaitSeconds() const { return flushWait_; }
    // The pieces `add` found already in the index (not in a pack this writer is building), since the last call, once each; recorded
    // only after recordReuse(true), so a drive that does not guard against cleanup pays nothing.
    void recordReuse(bool on) { recordReuse_ = on; }
    // Asked of each new pack's final name before its put (on any thread, so it must be safe to call at once from several): true means the
    // name must not be written (a cleaner's intent names it, or it is in trash/); the pack is then padded with leading zero bytes and
    // named again, until the name is free. An error status stops the pack. Without one set, packs are exactly what they were.
    using NameBlocked = std::function<Result<bool>(const std::string &)>;
    void setNameBlocked(NameBlocked f) { nameBlocked_ = std::move(f); }
    std::vector<Fingerprint> takeReused();
    // Called with each pack's name once it is sealed and named, on whichever thread did it (for tests).
    std::function<void(const std::string &)> sealedProbe;

private:
    // What the jobs of one writer share: how many may put at once (the pool's workers; a pool view may have fewer
    // than its threads), and whether a put has failed, after which a pack not yet started is not put.
    struct Gate {
        std::mutex m;
        std::condition_variable cv;
        size_t limit = 1, running = 0, waiting = 0, peakHeld = 0;
        bool failed = false;
    };
    struct Job {
        Bytes data;
        std::vector<PackEntry> entries;
        std::string key;
        Status status;
        bool skipped = false;  // not put, because a pack before it failed
        bool done = false;     // the job has finished (read and written under the gate's mutex)
        NameBlocked blocked;   // copy of nameBlocked_ when the job was made
        int prep = 0;          // 0 not sealed, 1 being sealed and named, 2 done (under the gate's mutex)
    };
    struct InFlight {
        TransferPool::Ticket ticket;
        std::shared_ptr<Job> job;
    };
    Status seal();
    Status sealAsync();
    void takeOne();  // waits for the oldest pack on its way and takes it in
    void takeAny();  // takes in the first pack that has finished, whichever it is (waits for one if none has)
    bool sealOne();  // seals and names a pack on its way that nobody has yet, if any; true if it did
    static void padPack(Bytes &data, std::vector<PackEntry> &entries, size_t pad);
    // Seals `data`, names it, and pads with zeros in front until `blocked` (may be empty) says the name is free. `pad` gets the bytes added.
    static Status sealNamed(Bytes &data, std::vector<PackEntry> &entries, const DriveCrypto *crypto, const NameBlocked &blocked,
                            std::string &key, size_t &pad);
    static void sealJob(Job &j, const DriveCrypto *crypto, const std::function<void(const std::string &)> &probe);
    void takeAt(std::deque<InFlight>::iterator it);
    void noteHeld();
    ObjectStore &store_;
    PieceIndex &index_;
    size_t target_;
    const DriveCrypto *crypto_;
    Bytes data_;
    std::vector<PackEntry> entries_;
    std::unordered_set<Fingerprint, FingerprintHash> pending_;
    size_t packsPut_ = 0;
    TransferPool *pool_;
    std::deque<InFlight> flying_;
    std::unordered_set<Fingerprint, FingerprintHash> flyingPieces_;  // pieces of packs on their way
    Status error_;                                                   // the first failure of a pack on its way
    std::shared_ptr<Gate> gate_;
    size_t peak_ = 0;
    size_t ahead_ = 2;
    bool recordReuse_ = false;
    NameBlocked nameBlocked_;
    std::unordered_set<Fingerprint, FingerprintHash> reused_;
    double slotWait_ = 0, flushWait_ = 0;
};

}  // namespace jd
