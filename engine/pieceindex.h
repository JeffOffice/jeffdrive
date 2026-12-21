// Where every known piece lives: fingerprint -> (pack, offset, length).
// Kept in memory. It is filled as packs are sealed, or rebuilt from the
// bucket by reading the index at the end of every pack.
#pragma once
#include <cstdint>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "drivecrypto.h"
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

struct PackEntry;

struct PieceLocation {
    std::string packKey;
    uint64_t offset = 0;
    uint32_t length = 0;
};

class PieceIndex {
public:
    // True if some location of the piece is not on the bad list.
    bool contains(const Fingerprint &f) const;
    // The first location that is not on the bad list.
    bool find(const Fingerprint &f, PieceLocation &out) const;
    // Every location of a piece, good ones first. One piece may be in several
    // packs (two computers raced, or a pack was written again after the first
    // one rotted), and a reader may use any location whose bytes verify.
    std::vector<PieceLocation> locations(const Fingerprint &f) const;
    // Every piece this index places in the pack `packKey` (bad or not), by a scan of the whole index: for the rare pack a cleaner named.
    std::vector<Fingerprint> piecesInPack(const std::string &packKey) const;
    // Records a location. A second location of a piece is kept, not dropped:
    // the first one may be a lie or may rot. `justWritten`: this very program
    // has just put the pack with these bytes, so the location is good again
    // even if it was on the bad list (a pack written again under the same name).
    void add(const Fingerprint &f, const std::string &packKey, uint64_t offset, uint32_t length, bool justWritten = false);
    size_t size() const { return pieces_.size(); }
    size_t packCount() const { return packKeys_.size(); }

    // The bad list: (pack, piece) pairs whose bytes did not verify when read.
    // It outlives clear() and rebuild(), because the lie or the rot is in the
    // bucket, not in this program's memory; the device keeps it in its state
    // folder. A piece whose every location is bad counts as not stored.
    // True if the location was not on the list before.
    bool markBad(const Fingerprint &f, const std::string &packKey);
    void clearBad(const Fingerprint &f, const std::string &packKey);
    bool isBad(const Fingerprint &f, const std::string &packKey) const { return bad_.count({packKey, f}) != 0; }
    const std::set<std::pair<std::string, Fingerprint>> &badList() const { return bad_; }
    void setBadList(std::set<std::pair<std::string, Fingerprint>> bad) { bad_ = std::move(bad); }
    bool badChanged() const { return badChanged_; }
    void badSaved() { badChanged_ = false; }

    // About how big a pack object is, from the pieces recorded for it (the end
    // of the furthest piece plus its index and trailer). Only a guess for
    // choosing between one whole-pack request and several ranges; 0 if unknown.
    // `sealed`: the drive is encrypted, so the pack's index is sealed and is
    // kSealOverhead bytes longer (a drive never mixes the two kinds).
    uint64_t packSizeEstimate(const std::string &packKey, bool sealed) const;
    // Forgets every location (not the bad list).
    void clear();

    // How many packs are noted unreadable (addNewPacks() does not read those again; rebuild() does).
    size_t unreadableCount() const { return unreadable_.size(); }
    // True if the index has read this pack, or found it unreadable.
    bool hasPack(const std::string &packKey) const { return packIds_.count(packKey) != 0 || unreadable_.count(packKey) != 0; }
    // True if some pack is known to hold the piece, bad location or not.
    bool knows(const Fingerprint &f) const { return pieces_.count(f) != 0; }
    // Reads one pack's trailer and index (two requests) and adds its pieces. A pack that is missing, damaged, or
    // empty is noted as unreadable (and not asked for again until rebuild()), and that is not an error here; any
    // other failure is returned and the pack stays unread. `unknownKey` is set when a sealed pack needs a key
    // number the drive lacks.
    Status addPack(ObjectStore &store, const std::string &packKey, const DriveCrypto *crypto = nullptr, bool *damaged = nullptr);
    // The same, for a pack whose index came from somewhere else (the bytes of a whole-pack request): an empty
    // list notes the pack as unreadable, as addPack() does. markUnreadable(): the pack is missing or damaged.
    void addPackEntries(const std::string &packKey, const std::vector<PackEntry> &entries);
    // The entries of a pack whose own copy cannot be read, taken from another copy of it (trash/): the pack stops counting as unreadable.
    void adoptPack(const std::string &packKey, const std::vector<PackEntry> &entries);
    void markUnreadable(const std::string &packKey);
    // Lists trash/ and adds each copy a cleaner made (key "trash/<hex>.<intent>.<attempt>") as a pack of its own, so a piece whose pack was
    // moved there is found. A copy already added is not read again; one that is gone is skipped; one whose index is damaged goes into
    // `damaged` (its key) and is not asked for again. `added`: how many copies were added. An error (a store that does not answer): returned,
    // and what was added stays. Reads only; packs/ locations are listed first, so a pack that is in both places is read from packs/.
    Status adoptTrash(ObjectStore &store, const DriveCrypto *crypto, std::vector<std::string> *damaged = nullptr, size_t *added = nullptr);
    // Called with a pack's key right after this program has put it.
    std::function<void(const std::string &packKey)> onPackWritten;
    void packWritten(const std::string &packKey) const { if (onPackWritten) onPackWritten(packKey); }
    // The known packs with every piece they hold, and the unreadable ones, as bytes for a local file, ending in a
    // checksum of everything before it. load() takes only bytes whose checksum and every count check out;
    // otherwise it leaves the index empty and returns false.
    Bytes save() const;
    bool load(const Bytes &bytes);
    // The set of known packs changed since the last saved() (or load()).
    bool changed() const { return changed_; }
    void saved() { changed_ = false; }

    // Forgets everything, then lists packs/ and reads each pack's trailer and
    // index by byte range. A pack that cannot be read as a pack is skipped
    // (its key goes into `damaged` when given): one bad object must not make
    // the rest of the drive unreadable. Any other error stops the rebuild.
    // On an encrypted drive (`crypto` given) a pack that does not open, or is
    // plain, is damaged too; one made with a key number the drive lacks goes
    // into `unknownKey` instead when that is given (else into `damaged`).
    Status rebuild(ObjectStore &store, std::vector<std::string> *damaged = nullptr,
                   const DriveCrypto *crypto = nullptr, std::vector<std::string> *unknownKey = nullptr);

    // Like rebuild(), but keeps what it has: lists packs/ and reads the trailer
    // and index only of packs it has not read before (a pack's name is made
    // from its bytes, so a known name needs no second look). The cost is one
    // list per 1,000 packs, and two reads per new pack. For when a piece is
    // needed that no known pack holds: another computer has put it in a pack
    // since this one looked. A pack that was damaged is not read again until
    // rebuild(). Errors are as for rebuild(), but the index keeps what it had.
    Status addNewPacks(ObjectStore &store, std::vector<std::string> *damaged = nullptr,
                       const DriveCrypto *crypto = nullptr, std::vector<std::string> *unknownKey = nullptr);

private:
    Status scanPacks(ObjectStore &store, bool onlyNew, std::vector<std::string> *damaged, const DriveCrypto *crypto,
                     std::vector<std::string> *unknownKey);
    struct Slot {
        uint64_t offset;
        uint32_t pack;  // position in packKeys_
        uint32_t length;
    };
    PieceLocation locationOf(const Slot &s) const;
    // Almost every piece has one location: that one lives in the map itself,
    // and the rare further ones in `more_`.
    std::unordered_map<Fingerprint, Slot, FingerprintHash> pieces_;
    std::unordered_map<Fingerprint, std::vector<Slot>, FingerprintHash> more_;
    std::set<std::pair<std::string, Fingerprint>> bad_;
    bool badChanged_ = false;
    std::vector<std::string> packKeys_;
    std::unordered_map<std::string, uint32_t> packIds_;
    struct PackFacts {
        uint64_t dataEnd = 0;
        uint64_t entries = 0;
    };
    std::vector<PackFacts> packFacts_;  // by position in packKeys_
    std::set<std::string> unreadable_;  // packs addNewPacks() read and found damaged (or empty)
    bool changed_ = false;
};

}  // namespace jd
