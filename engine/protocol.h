// Locking out builds that know nothing of the cleanup of old versions (docs/format.md, "Locking out older builds"): the
// stamp every batch carries, the stamp object a computer with nothing to write leaves instead, the retired record, the check
// that every computer is stamped, and the protocol marker object. Nothing here deletes anything.
#pragma once
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>
#include "drivecrypto.h"
#include "journal.h"
#include "store.h"

namespace jd {

// A batch is stamped when its version is this or higher. A build that writes the stamp knows about cleanup; an older build
// does not, and reads a stamped batch as damaged.
constexpr uint32_t kStampVersion = 5;
inline bool isStamped(uint32_t batchVersion) { return batchVersion >= kStampVersion; }

// True only if every computer of the drive is stamped (computerStamped below). The computers are those that have a journal, an entry
// in roster/, or a stamp object, less those retired (retired/). For a computer with a journal: the batch
// under the highest sequence number among its journal keys is read (one request each, no list of the journal) and its
// version is looked at. A computer whose newest batch cannot be read or opened (damaged, an unknown key, an unknown
// version) is not stamped for this purpose, so false also means "not proven". A computer with no batch at all is not
// counted unless the roster names it (a computer in roster/ with no journal and no stamp is NOT stamped: an older build that was set
// back and took a new identity looks like that). `notStamped`, if given, gets the computers that made the answer false. A store
// error is the status, and then the value is false. A roster entry or stamp object that cannot be read is Corrupt (not proven).
Result<bool> allComputersStamped(ObjectStore &store, const DriveCrypto *crypto = nullptr,
                                 std::vector<DeviceId> *notStamped = nullptr);

// What the check knows of one computer.
struct StampFacts {
    uint64_t highestKey = 0;        // the highest sequence among its journal keys, 0 if it has none
    bool newestReadable = false;    // the batch under highestKey was read and opened
    uint32_t newestVersion = 0;     // its version, when readable
    std::optional<uint64_t> stampSequence;  // the sequence its stamp object says its journal ended at, when it has a valid one
    bool retired = false;           // retired/<id> exists
};
// The one rule of "stamped": a retired computer is not asked. A computer with no journal is stamped only by a stamp object. One with a
// journal is stamped by its newest batch being readable and version 5 or more, or by a stamp object that was written at or after that batch
// (a current build opened the drive as this computer when its journal ended there, and nothing was written since). A newest batch that
// cannot be read or opened is never stamped (unless retired).
bool computerStamped(const StampFacts &f);

// The stamp object (R5a): "stamp/<id as 32 hex>". A computer with nothing to write cannot stamp with a batch (an empty batch is refused), so
// every current build writes this once when it opens a drive on which its own newest batch is not version 5. Its body is the 8 bytes "JDSTMP"
// 1A 0A, the protocol number (4 bytes, little-endian, 2), and the highest sequence of the computer's own journal at that moment (8 bytes);
// sealed (purpose journals, the key text as associated data) on an encrypted drive. Replaced by the same computer's next one; no computer
// writes another's, and nothing removes one.
constexpr const char *kStampPrefix = "stamp/";
constexpr uint64_t kMaxStampObjectBytes = 1024;
std::string stampKey(const DeviceId &d);
bool parseStampKey(const std::string &key, DeviceId &d);
Status writeStamp(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t journalEnd);
// Corrupt unless the bytes are a stamp for exactly this computer.
Result<uint64_t> decodeStamp(const Bytes &bytes, const DeviceId &d, const DriveCrypto *crypto);

// The retired record (O4, "This computer is gone for good"): "retired/<id as 32 hex>". It says a person marked the computer as gone, and the
// number of the last batch of its journal that could be read then. The cleanup does not wait for a retired computer (not for a stamp, and
// not for a journal that cannot be read), and a retired computer whose readable journal runs past that number is active again, which the
// cleanup refuses. Body: "JDRETD" 1A 0A, the protocol number (4), the last good sequence (8), the service time it was marked (8, signed);
// sealed like the stamp. Written once per computer (a second mark leaves the first); never removed.
constexpr const char *kRetiredPrefix = "retired/";
constexpr uint64_t kMaxRetiredObjectBytes = 1024;
struct RetiredRecord {
    uint64_t lastGoodSequence = 0;
    int64_t atSeconds = 0;
};
std::string retiredKey(const DeviceId &d);
bool parseRetiredKey(const std::string &key, DeviceId &d);
Status retireComputer(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t lastGoodSequence, int64_t atSeconds);
Result<RetiredRecord> decodeRetired(const Bytes &bytes, const DeviceId &d, const DriveCrypto *crypto);

// What the drive says about computers apart from their journals, read in full: every computer named in roster/ (an entry that cannot be read
// makes the whole answer Corrupt, since it may name a computer nobody knows), every valid stamp object, every valid retired record (a damaged
// stamp or retired record is left out: the computer is then simply not stamped, not retired). Keys under these prefixes that are no
// computer's key at all are skipped.
struct SideRecords {
    std::set<DeviceId> roster;
    std::map<DeviceId, uint64_t> stamps;
    std::map<DeviceId, RetiredRecord> retired;
};
Result<SideRecords> readSideRecords(ObjectStore &store, const DriveCrypto *crypto = nullptr);

// The protocol marker: the object `protocol/2`, written when a drive's setting first needs every computer to know about
// cleanup. Its body is the 8 bytes "JDPROT" 1A 0A, then the protocol number (4 bytes, little-endian, 2); on an encrypted
// drive it is sealed (purpose journals) with the key text as associated data, like a roster entry.
constexpr const char *kProtocolMarkerKey = "protocol/2";
constexpr uint32_t kProtocolNumber = 2;
constexpr uint64_t kMaxProtocolMarkerBytes = 1024;
// Writes it if it is not there (an object that is there already is left alone and counts as written).
Status writeProtocolMarker(ObjectStore &store, const DriveCrypto *crypto = nullptr);
// True if the marker is there and valid, false if it is not there; Corrupt if there is an object that is not a valid marker.
Result<bool> readProtocolMarker(ObjectStore &store, const DriveCrypto *crypto = nullptr);

}  // namespace jd
