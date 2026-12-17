// Locking out builds that know nothing of the cleanup of old versions (docs/format.md, "Locking out older builds"): the
// stamp every batch carries, the check that every computer's newest batch carries it, and the protocol marker object.
// Nothing here deletes anything, and nothing here is wired into a setting yet.
#pragma once
#include <vector>
#include "drivecrypto.h"
#include "journal.h"
#include "store.h"

namespace jd {

// A batch is stamped when its version is this or higher. A build that writes the stamp knows about cleanup; an older build
// does not, and reads a stamped batch as damaged.
constexpr uint32_t kStampVersion = 5;
inline bool isStamped(uint32_t batchVersion) { return batchVersion >= kStampVersion; }

// True only if every computer that has a journal on the drive has a newest batch that is readable and stamped: the batch
// under the highest sequence number among its journal keys is read (one request each, no list of the journal) and its
// version is looked at. A computer whose newest batch cannot be read or opened (damaged, an unknown key, an unknown
// version) is not stamped for this purpose, so false also means "not proven". A computer with no batch at all is not
// counted. `notStamped`, if given, gets the computers that made the answer false. A store error is the status, and then
// the value is false.
Result<bool> allComputersStamped(ObjectStore &store, const DriveCrypto *crypto = nullptr,
                                 std::vector<DeviceId> *notStamped = nullptr);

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
