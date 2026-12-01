// Export: writes the drive's files to an ordinary folder, so the person can leave with them. It is the way out, so it
// needs nothing but the bucket and the passphrase or recovery key (exportFromBucket), and it is also offered by a running
// computer's own Device (exportDrive). The command-line program tools/drivexport.cpp is built on the first.
//
// It only reads. It writes, deletes, and journals nothing in the bucket, never joins the roster, and never touches the
// drive's folder or its local state. (exportFromBucket reads through a store that refuses every write, and keeps what it
// learns in a scratch folder that is removed at the end.)
//
// The destination is its own folder: it must be empty or not exist, or hold an earlier export of the same drive, moment, and
// folder (it carries a marker file, kExportMarker), which is then finished: files already there with the right size and
// content are left, the rest are written. A file is written under a temporary name, every piece is checked against the
// fingerprint the drive recorded, the file is made durable, and only then renamed into place. A file that cannot be fetched
// or does not check out is skipped, counted, and listed; the others go on.
// The temporary files are in a private folder of the destination, and on Linux and macOS every step goes through descriptors
// of the destination's folders (never following a link; see SafeFolder in platform.h). On a disk that folds letter case or
// accents, a drive path whose name folds to another's is a failure, never a replacement of the other file.
#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include "device.h"
#include "drivekey.h"

namespace jd {

// The file in the destination that says what the folder is (drive, moment, sub-folder). Both names start with ".jd-", which
// the drive's own path rules reserve, so no path of the drive can ever be either of them.
constexpr const char *kExportMarker = ".jd-export";
// The folder in the destination where files are written before they are renamed into place; removed at the end.
constexpr const char *kExportTempFolder = ".jd-export-tmp";

struct ExportOptions {
    // The drive as of this moment (ms since 1970 UTC, compared with the written time of each batch, as History's as-of
    // view does) when `asOf` is set; otherwise as it is now.
    bool asOf = false;
    int64_t asOfMs = 0;
    // Only this folder of the drive ("" is all of it); its files go straight into the destination.
    std::string folder;
    // Text for the marker. Empty: the drive's id when the key has one, else "plain".
    std::string driveId;
    // For the marker's time; empty is the system clock.
    std::function<int64_t()> clock;
    // exportFromBucket: the folder the scratch folder is made in (empty: the system's temporary folder). Must not be inside the
    // destination. Only what the run makes there is removed (never this folder itself, unless the run made it); scratch folders of
    // this user's earlier runs (name "jeffdrive-export-" and 16 hex digits) older than a day are removed at the start.
    std::filesystem::path scratch;
    // Files and bytes fetched together in one round (smaller in tests, to make many rounds).
    size_t filesPerRound = 32;
    uint64_t bytesPerRound = uint64_t(256) << 20;
};

struct ExportFailure {
    std::string path;     // in the drive
    std::string reason;
};

struct ExportResult {
    // Ok: the export ran to its end or was stopped (see cancelled); the files that failed are in `failures`.
    // Corrupt with `incomplete` set: it ran, but part of the drive's record could not be read (see below).
    // Anything else: it did not start or could not go on, and `refused` says why in plain words.
    Status status;
    std::string refused;
    uint64_t written = 0;        // files written
    uint64_t alreadyThere = 0;   // files left as they were: right size and content
    uint64_t failed = 0;         // files that could not be written
    uint64_t bytesWritten = 0;   // of the files written
    uint64_t foldersMade = 0;
    uint64_t filesTotal = 0, bytesTotal = 0;   // what it set out to export
    std::vector<ExportFailure> failures;       // at most 1,000 kept; `failed` counts them all
    bool cancelled = false;
    // Some record objects of the drive could not be read, so files recorded after them are missing from the export even
    // though everything readable was written. Then `status` is not ok (Corrupt), `refused` stays empty, and
    // `incompleteReason` says in plain words how many objects were unreadable.
    bool incomplete = false;
    std::string incompleteReason;
    bool killed = false;         // a test stopped the run here, as if the program had been killed
    uint64_t peakHeldBytes = 0;  // the most bytes of fetched replies held at once (bounded however large a file is)
    uint64_t writesRefused = 0;  // exportFromBucket: writes to the bucket that were tried (always 0)
    bool ok() const { return status.ok() && failed == 0 && !cancelled && !killed; }
};

// How an export is stopped and watched. All of it is optional.
struct ExportControl {
    // true: stop. Asked between rounds, between the pieces of a large file (from a worker thread, one call at a time), and, in
    // exportFromBucket, at each request while the drive is opened. It never reads or changes a Device's own pause flag.
    std::function<bool()> cancelled;
    // exportFromBucket: the drive has been opened (or could not be), so the passphrase or recovery key is no longer needed
    // and may be wiped; it is not used again. Called once, before anything is written.
    std::function<void()> opened;
    // exportFromBucket: the scratch folder was made here (and is removed at the end), so a program that is stopped for good
    // can remove it.
    std::function<void(const std::filesystem::path &)> scratchMade;
    // totals are known before the first write
    std::function<void(uint64_t files, uint64_t bytes)> onTotal;
    // each file as it is begun (written, left, or failed)
    std::function<void(const std::string &path, uint64_t bytes)> onStart;
    // each file as it is finished: `how` is 0 written, 1 already there, 2 failed
    std::function<void(const std::string &path, int how)> onFile;
    // Only for tests: called at each point of an export ("marked", "fetched", "staged", "placed") with the path; true
    // stops it there, as if the program were killed.
    std::function<bool(const std::string &point, const std::string &path)> killAt;
};

// From a running computer's open Device (opens it if it is not). Call it on the thread that runs the device's passes.
ExportResult exportDrive(Device &device, const std::filesystem::path &destination, const ExportOptions &options = {},
                         const ExportControl &control = {});

// From the bucket alone: opens the drive with the passphrase or the recovery key (an empty `secret` opens a drive made
// with encryption off), reads the journals into a scratch folder, and exports. Nothing is written to the bucket.
ExportResult exportFromBucket(ObjectStore &store, const std::string &secret, const std::filesystem::path &destination,
                              const ExportOptions &options = {}, const ExportControl &control = {});

}  // namespace jd
