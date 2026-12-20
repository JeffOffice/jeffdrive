// A computer's journal: the batches of changes it wrote, one object each,
// under its own name in the bucket. No two computers ever write the same
// object, so nothing here needs a referee.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include "drivecrypto.h"
#include "filestore.h"
#include "store.h"

namespace jd {

using DeviceId = std::array<uint8_t, 16>;
std::string toHex(const DeviceId &d);
bool deviceFromHex(const std::string &hex, DeviceId &out);
DeviceId randomDeviceId();

// One change of one path, named by where it was written. Sequence numbers
// start at 1, so sequence 0 is free to mean "no version".
struct VersionId {
    DeviceId device{};
    uint64_t sequence = 0;
    uint32_t index = 0;
    bool none() const { return sequence == 0; }
    bool operator==(const VersionId &o) const {
        return device == o.device && sequence == o.sequence && index == o.index;
    }
    bool operator!=(const VersionId &o) const { return !(*this == o); }
    bool operator<(const VersionId &o) const {
        if (device != o.device) return device < o.device;
        if (sequence != o.sequence) return sequence < o.sequence;
        return index < o.index;
    }
};

struct Change {
    enum Kind : uint8_t { Put = 1, Delete = 2, Folder = 3 };
    Kind kind = Put;
    std::string path;
    // The version of this path that the writing computer had in its state
    // when it made the change, or none. Always none for a folder.
    VersionId base;
    Recipe recipe;          // Put only
    int64_t mtimeMs = 0;    // Put only: modification time, ms since 1970 UTC
    bool executable = false;  // Put only
    // Put and Delete only (version 3): the versions of this path that this change also replaces, because they hold
    // the bytes of its base (docs/format.md, "Heads"). A version 2 batch has none.
    std::vector<VersionId> replaces;
    // Put and Delete only (version 3): informational, no rule reads it; kept as written and written back as read.
    uint8_t marks = 0;
};

// 2: a batch ends with the names of the packs its writer finished since its previous batch.
// 3: every put and delete carries a marks byte and a list of replaced versions after its base.
// 4: after the pack names, a list of "Free" records (docs/format.md, "Free records").
// 5: the layout of version 4 (the Free section is always there, with a count of 0 when there are no records); the number is
//    the stamp that says "this computer knows about cleanup of old versions" (docs/format.md, "Locking out older builds").
// A writer writes version 5; a reader reads 2 to 5.
constexpr uint32_t kJournalVersion = 5;
constexpr uint32_t kMaxJournalVersion = 5;
// The oldest version a reader still reads (as marks 0 and no replaces).
constexpr uint32_t kMinJournalVersion = 2;
// At most this many replaced versions in one change, and in one batch, for a writer and for a reader.
constexpr size_t kMaxReplaces = 4096;
constexpr size_t kMaxReplacesPerBatch = 100000;
// At most this many pack names in one batch; a writer with more to announce carries the rest in its next batch.
constexpr size_t kMaxAnnouncedPacks = 1024;
constexpr size_t kMaxPathBytes = 4096;
// No clock value or sequence number above this is read or written: a forged
// batch with the largest 64-bit clock would otherwise make the next clock
// wrap around to 0.
constexpr uint64_t kMaxClock = uint64_t(1) << 62;
constexpr size_t kMaxNameBytes = 256;
// What a reader accepts, and what a writer writes: callers split a longer
// list of changes across batches, so no batch is ever near the limit.
constexpr size_t kMaxChangesPerBatch = 100000;
constexpr size_t kChangesPerWrittenBatch = 10000;
// Free records (version 4): what a reader accepts in one batch, and what a writer writes in one.
constexpr size_t kMaxFreesPerBatch = 100000;
constexpr size_t kFreesPerWrittenBatch = 10000;
// The most bytes a batch object may have, sealed or not. The biggest batch a writer makes without
// long recipes is kChangesPerWrittenBatch changes with 4,096-byte paths, about 42 MB; this leaves
// room for about 3.4 million pieces of recipe on top. A reader never fetches more than this plus one
// byte of an object in a journal folder, and a longer object is damaged.
constexpr uint64_t kMaxBatchObjectBytes = 128ull << 20;

// Version 4: "this computer no longer holds the bytes of this path". No rule of the shared state acts on it.
struct FreeRecord {
    std::string path;
    bool operator==(const FreeRecord &o) const { return path == o.path; }
};

struct Batch {
    uint32_t version = kJournalVersion;
    DeviceId device{};
    std::string deviceName;
    uint64_t sequence = 0;
    uint64_t lamport = 0;
    int64_t timeMs = 0;  // wall clock of the writer, ms since 1970 UTC
    std::vector<Change> changes;
    // The packs its writer finished since its previous batch, by name (the 32 bytes after "packs/").
    // A hint to readers where pieces are: it grants nothing, since a piece is checked by fingerprint.
    std::vector<Fingerprint> packs;
    // Version 4 and 5 only (a version 2 or 3 batch has none): applied after the changes of the same batch, in
    // the order written; a path may repeat. A batch may hold these and no changes.
    std::vector<FreeRecord> freed;
};

// A path is UTF-8, relative, parts separated by "/", with no empty part, no
// "." or ".." part, and no control character. The same rules hold on every
// system, so a path one computer accepts no other computer writes somewhere
// it should not: see docs/format.md, "Paths".
constexpr size_t kMaxPathParts = 64;
constexpr size_t kMaxPartBytes = 255;
// Why a path is refused (the first rule it breaks).
enum class PathFault { None, Shape, Text, TooLong, SystemName };
PathFault pathFault(const std::string &path);
bool validPath(const std::string &path);
bool validDeviceName(const std::string &name);

constexpr const char *kJournalPrefix = "journal/";
std::string journalPrefix(const DeviceId &d);  // "journal/<hex>/"
std::string journalKey(const DeviceId &d, uint64_t sequence);
// False unless the key is exactly a journal key (12 digits, sequence >= 1).
bool parseJournalKey(const std::string &key, DeviceId &d, uint64_t &sequence);

// Both check everything: encoding refuses a batch that decoding would refuse.
Result<Bytes> encodeBatch(const Batch &b);
// `key` is where the bytes were read from; a batch whose header does not
// name that device and sequence is refused. Nothing is allocated from a
// number in the bytes before it is checked against the bytes that remain.
// On an encrypted drive (`crypto` given) the bytes must be one sealed blob
// whose associated data is `key` itself; on a plain drive a sealed blob is
// damaged. Either way the batch inside is the same plain form.
Result<Batch> decodeBatch(const Bytes &bytes, const std::string &key, const DriveCrypto *crypto = nullptr);
// A batch sealed with a key number this drive does not have: the status is
// Corrupt, and this tells it from other damage.
bool isUnknownKeyBatch(const Status &st);

class JournalWriter {
public:
    // `nextSequence` and `lamportSeen` come from resume() or, for a new
    // device, are 1 and 0.
    JournalWriter(ObjectStore &store, DeviceId device, std::string name, uint64_t nextSequence = 1,
                  uint64_t lamportSeen = 0, const DriveCrypto *crypto = nullptr);
    // Learns where this device's own journal ends (after a restart).
    Status resume();
    // Call with every batch read from any device, so the next batch's clock
    // is one more than the largest clock seen.
    void observe(uint64_t lamport) { if (lamport > lamportSeen_) lamportSeen_ = lamport; }
    // Writes the next batch and returns it as written. Refuses to replace an
    // object that already exists: that would be two writers on one key (the
    // status is Exists then). `packs`: the names to announce, at most kMaxAnnouncedPacks.
    // `freed` may be non-empty (at most kFreesPerWrittenBatch), and then `changes` may be empty; so may both when `packs` names packs (a batch that only announces them). Every batch is written
    // as version 5.
    Result<Batch> append(std::vector<Change> changes, int64_t timeMs, std::vector<Fingerprint> packs = {},
                         std::vector<FreeRecord> freed = {});
    uint64_t nextSequence() const { return next_; }
    uint64_t lamportSeen() const { return lamportSeen_; }
    const DeviceId &device() const { return device_; }

private:
    ObjectStore &store_;
    DeviceId device_;
    std::string name_;
    uint64_t next_;
    uint64_t lamportSeen_;
    const DriveCrypto *crypto_;
};

// What a reader has learned about how this bucket answers for a key that is
// not there. Amazon answers 403, not 404, when the access key may not list
// the bucket, so a reader that gets a 403 for the next batch asks once with
// a list whether the batch is there; if it is not, a 403 means "not there"
// from then on. Keep one for as long as the bucket and the keys stay the same.
struct ProbeMemory {
    bool forbiddenMeansMissing = false;
};

class JournalReader {
public:
    explicit JournalReader(ObjectStore &store, const DriveCrypto *crypto = nullptr, ProbeMemory *memory = nullptr)
        : store_(store), crypto_(crypto), memory_(memory) {}
    // Every device that has at least one journal object: one delimiter list
    // of the journal folders, however long the journals are.
    Result<std::vector<DeviceId>> devices();
    // The batches of `device` after sequence `after`, in order, up to
    // `maxBatches`, each asked for by its own key with one request (no list):
    // a missing key is the end. It stops at the first missing sequence: that batch has
    // not arrived yet, and the ones after it wait. If a batch is damaged the
    // status says so (Corrupt), `value` holds the good batches before it, and
    // `damagedKey`, if given, gets the key of the damaged object; the batches
    // after it wait, as for a gap.
    Result<std::vector<Batch>> readAfter(const DeviceId &device, uint64_t after, size_t maxBatches = SIZE_MAX,
                                         std::string *damagedKey = nullptr);
    // The highest sequence among the device's journal keys, whatever the
    // objects hold (0 if none): where a writer must start after a damaged one.
    Result<uint64_t> highestSequence(const DeviceId &device);

private:
    ObjectStore &store_;
    const DriveCrypto *crypto_;
    ProbeMemory *memory_;
};

}  // namespace jd
