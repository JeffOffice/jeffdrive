// Pairing of other computers' folder renames (online-only files, design 7). A rename shows in the journal as deletes under the old folder O
// and puts of the same relative paths, with the same bytes, under the new folder N. It is a pair only if every condition of the design holds;
// a miss is never an error: the arrival then follows the rules of its own place.
#pragma once
#include <memory>
#include <string>
#include <vector>
#include "drivestate.h"
#include "journal.h"

namespace jd {

// Only batches within this long of the first delete of the old folder count (the writer's clock, ms; it bounds the window and nothing else:
// the order of a delete and a put is the order of the writer's sequence).
constexpr int64_t kRenamePairWindowMs = 2 * 60 * 1000;
// How far back in the drive's batches a caller looks for the earlier batches of a computer (a miss falls back).
constexpr size_t kRenamePairScanBatches = 50000;

struct RenamePair {
    DeviceId device{};
    std::string from;  // O: the folder the files left
    std::string to;    // N: the folder they arrived in
};

// `fresh`: the batches this refresh read from other computers. `earlier`: batches of the same computers already in `drive`, any age (only those
// within the window of the first fresh batch count). `state` is `drive.state()` as it is now. A pair needs a change of its own in a fresh batch.
// `firstRead` (the drive had no batches when the refresh began) pairs nothing.
//
// O is the topmost folder from which `d` deleted files and under which no drive file remains; N is a folder (not the root) whose puts by `d`
// are exactly the same relative paths with the same bytes, at least one of them not empty, every put after the first delete in the writer's
// order, and with nothing else under it. No pairing across computers, of single files, or of empty folders.
std::vector<RenamePair> findRenamePairs(const std::vector<std::shared_ptr<const Batch>> &fresh,
                                        const std::vector<std::shared_ptr<const Batch>> &earlier, const State &state,
                                        const DriveState &drive, bool firstRead);

}  // namespace jd
