// Putting journals together: the state of the drive, as a pure function of
// the set of batches read. Every computer that has read the same batches gets
// the same state, in whatever order it read them, with nothing written to
// settle a conflict.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "journal.h"

namespace jd {

// A file in the state. A conflict copy is a file too, but is marked, and
// remembers which version it is and which path it was a head of. A computer
// that keeps a conflict copy, or deletes it, names `version` as the base of
// that change; that is how the conflict is settled.
struct FileEntry {
    std::string path;
    VersionId version;
    uint64_t size = 0;
    int64_t mtimeMs = 0;
    bool executable = false;
    bool conflictCopy = false;
    std::string conflictOf;  // the path this was a head of; empty if not a copy
    std::shared_ptr<const Batch> batch;  // where the version was written
    uint32_t changeIndex = 0;
    const Recipe &recipe() const { return batch->changes[changeIndex].recipe; }
    bool operator==(const FileEntry &o) const;
};

struct State {
    std::map<std::string, FileEntry> files;
    std::set<std::string> folders;  // explicit folder records plus every folder holding a file
    // Copies left out because no conflict name fits the limits on a path (the
    // folders alone are too long, or the extension leaves no room): see
    // docs/format.md, "Conflict copies".
    uint64_t copiesNotNamed = 0;
    bool operator==(const State &o) const {
        return files == o.files && folders == o.folders && copiesNotNamed == o.copiesNotNamed;
    }
};

struct HistoryEntry {
    VersionId version;
    Change::Kind kind = Change::Put;
    uint64_t lamport = 0;
    int64_t timeMs = 0;
    std::string deviceName;
    Recipe recipe;
    int64_t mtimeMs = 0;
    bool executable = false;
};

// One version of a path as the history sees it: where it was written, without copying its recipe.
struct VersionRef {
    VersionId version;
    Change::Kind kind = Change::Put;
    uint64_t lamport = 0;
    int64_t timeMs = 0;
    std::shared_ptr<const Batch> batch;
    uint32_t changeIndex = 0;
    const Change &change() const { return batch->changes[changeIndex]; }
};

// A head of a path (a put or delete nothing counted supersedes) and how a put head shows in the state: as the file at its
// path, as a conflict copy, or not at all (hidden: dropped as a repeat or a stale copy, or beaten by an equal-bytes head).
struct HeadRef : VersionRef {
    enum Show : uint8_t { Shown, Copy, Hidden };
    Show show = Hidden;  // always Hidden for a delete
};

// The newest put and the newest put-or-delete of a path, in version order (folder records are not counted).
struct PathTail {
    const std::string *path = nullptr;
    bool hasPut = false;
    VersionRef lastPut;
    VersionRef last;
};

// The name a conflict copy of `path` gets for a batch of `deviceName` written at `timeMs` (docs/format.md,
// "Conflict copies"); `number` is 1 for no number. False if no name fits the limits on a path.
bool conflictNameFor(const std::string &path, const std::string &deviceName, int64_t timeMs, int number, std::string &out);

class DriveState;

// True if two recipes are the same bytes: equal size and equal pieces (fingerprint and length) in the same order.
bool sameBytes(const Recipe &a, const Recipe &b);
// True if `a` sorts before `b` by the key: (batch lamport, device id, sequence, index).
bool versionBefore(const VersionRef &a, const VersionRef &b);
// Fills in `c.base` and `c.replaces` for a put or delete the user made at `c.path` (never a keep or a folder), from
// `drive` and `state` (= drive.state(), the state it resolves to): docs/format.md, "Heads". `c.base` is the base the
// scan found, or none; `c.replaces` is overwritten.
void chooseNames(DriveState &drive, const State &state, Change &c);

class DriveState {
public:
    // Adds one batch. Batches may come in any order; a batch already added
    // (same device and sequence) is ignored. Returns false for such a repeat.
    bool addBatch(Batch batch);
    // The state of the drive now. Cheap to call again: only paths touched
    // since the last call are worked out again.
    State state();
    // The same computation using only batches written at or before `timeMs`. `cost`, if given, says what the
    // build held at its peak (the temporary state beside the result).
    struct AsOfCost {
        uint64_t versions = 0, paths = 0;   // live entries in the temporary state
        uint64_t bookkeepingBytes = 0;      // what it held besides the batches it shares with this state
        uint64_t resultFiles = 0;           // files in the result
    };
    State stateAsOf(int64_t timeMs, AsOfCost *cost = nullptr) const;
    // Every version ever written for a path, oldest first by (clock, device,
    // sequence, index). Empty if the path was never mentioned.
    std::vector<HistoryEntry> history(const std::string &path) const;

    // The same list without the recipes: every put, delete, and folder version of a path, oldest first.
    std::vector<VersionRef> versionRefs(const std::string &path) const;
    // Calls `fn` for every path with at least one put or delete (in no particular order), with its newest ones.
    void forEachPathTail(const std::function<void(const PathTail &)> &fn) const;

    // How many puts of a path are not replaced by a later one (heads, a later one's base or a version it names in its replaces),
    // counting those a conflict hides: same bytes as another head, or the bytes of one the path moved on from. More than one means a delete of the visible one brings another back.
    size_t liveHeads(const std::string &path) const;

    // The heads of a path (puts and deletes that nothing counted supersedes), ascending by key; none for a path never
    // mentioned. Folder records are not heads.
    std::vector<HeadRef> heads(const std::string &path);
    // Any put or delete (not a folder record) by id, if its batch has been added.
    bool findVersion(const VersionId &v, VersionRef &out) const;
    // The path a version was put at or deleted at, if its batch has been added.
    bool pathOf(const VersionId &v, std::string &path) const;
    size_t batchCount() const { return batches_.size(); }
    size_t versionCount() const { return vers_.size(); }
    uint64_t maxLamport() const { return maxLamport_; }
    bool hasBatch(const DeviceId &d, uint64_t sequence) const { return applied_.count({d, sequence}) != 0; }
    size_t approxBytes() const;
    // Every batch added, in the order added (for a checkpoint).
    const std::vector<std::shared_ptr<const Batch>> &batches() const { return batches_; }

private:
    struct Ver {
        uint32_t batch, index, path;
        bool superseded = false;
    };
    struct PathRec {
        std::string path;
        std::vector<uint32_t> versions;
        bool dirty = true;
        int64_t main = -1;            // the version that keeps the path, or -1
        std::vector<uint32_t> copies;  // other heads, to appear at conflict names
        bool folderRecord = false;
    };
    struct IdHash {
        size_t operator()(const VersionId &v) const;
    };
    struct Key;

    bool addShared(const std::shared_ptr<const Batch> &b);
    const Change &changeOf(uint32_t v) const { return batches_[vers_[v].batch]->changes[vers_[v].index]; }
    const Batch &batchOf(uint32_t v) const { return *batches_[vers_[v].batch]; }
    VersionId idOf(uint32_t v) const;
    Key keyOf(uint32_t v) const;
    // Superseded puts of one path by a hash of their content.
    using ContentIndex = std::unordered_map<uint64_t, std::vector<uint32_t>>;
    int64_t countedBase(uint32_t v) const;
    bool repeatsSuperseded(const ContentIndex &superseded, uint32_t v) const;
    bool isStaleCopy(const ContentIndex &superseded, uint32_t v) const;
    void resolve(PathRec &p) const;
    State assemble() const;

    std::vector<std::shared_ptr<const Batch>> batches_;
    std::set<std::pair<DeviceId, uint64_t>> applied_;
    std::vector<Ver> vers_;
    std::unordered_map<VersionId, uint32_t, IdHash> byId_;
    // versions whose base, or one of whose replaced versions, has not arrived yet, by the version they wait for
    struct Waiter {
        uint32_t ver;
        bool replace;  // a replaces entry (it must also be at the owner's path), not a base
    };
    std::unordered_map<VersionId, std::vector<Waiter>, IdHash> waiting_;
    std::unordered_map<std::string, uint32_t> pathIndex_;
    std::vector<PathRec> paths_;
    uint64_t maxLamport_ = 0;
    size_t bytes_ = 0;
    size_t batchBytes_ = 0;  // the part of bytes_ that is the batches themselves (shared, not copied, by stateAsOf)
};

}  // namespace jd
