// A drive checkpoint: one object that holds a computer's complete view of the drive's journals up to a
// stated batch of each computer, so a computer that joins reads that object and only the batches after it,
// not every batch of every computer. It is a cache that anyone may check: it holds nothing the journals do
// not, a reader trusts it only after the last batch it names of each computer is read from the journal and
// found identical, and a checkpoint that fails any check is left alone and the journals are read in full.
// See docs/format.md, "Checkpoints".
#pragma once
#include <memory>
#include <string>
#include <vector>
#include "drivecrypto.h"
#include "journal.h"

namespace jd {

constexpr const char *kCheckpointPrefix = "checkpoint/";
// Computers a checkpoint may list, and changes it may hold in all (what one reader is made to keep in memory).
constexpr size_t kMaxCheckpointDevices = 65536;
constexpr uint64_t kMaxCheckpointChanges = 4000000;
// A reader skips a signature field up to this long; a longer one is a damaged checkpoint.
constexpr size_t kMaxCheckpointSignature = 64 * 1024;
// The newest this many names are tried, highest first.
constexpr size_t kCheckpointsTried = 4;

// "checkpoint/<12 digits of total>-<32 hex digits of device>".
std::string checkpointKey(uint64_t total, const DeviceId &writer);
// False unless the key is exactly that, with a total of at least 1.
bool parseCheckpointKey(const std::string &key, uint64_t &total, DeviceId &writer);

// What the body of a sealed checkpoint is bound to: the object's full key, so a copy under another name does not open.
Bytes checkpointAssociated(const std::string &key);

// What a writer has of one computer's journal: batches 1 to n, in order.
struct CheckpointSource {
    DeviceId device{};
    std::vector<std::shared_ptr<const Batch>> batches;
};

// The object to store under `key`, sealed on an encrypted drive. `tooLarge` is set (and the status is not
// ok) when the checkpoint would pass the object limit or hold more changes than a reader takes.
// `limitBytes` 0 is the object limit and `limitChanges` 0 is kMaxCheckpointChanges (smaller ones are for tests).
Result<Bytes> encodeCheckpoint(const std::vector<CheckpointSource> &sources, const std::string &key,
                               const DriveCrypto *crypto, bool *tooLarge = nullptr, uint64_t limitBytes = 0,
                               uint64_t limitChanges = 0);

struct CheckpointContent {
    // Each computer with the last batch it holds, in the order listed; `batches` holds each computer's
    // batches 1 to its position, one computer after another.
    std::vector<std::pair<DeviceId, uint64_t>> positions;
    std::vector<Batch> batches;
};
// Opens and parses with every count checked against the bytes that remain. Any failure is Corrupt; an
// unknown version is Corrupt with `unknownVersion` set. Never fatal to a caller: it skips the checkpoint.
// `limitBytes` and `limitChanges` are as for encodeCheckpoint: 0 is the real limit, a smaller one is for tests.
Result<CheckpointContent> decodeCheckpoint(const Bytes &bytes, const std::string &key, const DriveCrypto *crypto,
                                           bool *unknownVersion = nullptr, uint64_t limitBytes = 0, uint64_t limitChanges = 0);

}  // namespace jd
