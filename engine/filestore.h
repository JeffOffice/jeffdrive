// Storing a file as pieces in packs, and putting it back together.
#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <set>
#include <vector>
#include "cutter.h"
#include "pack.h"
#include "pieceindex.h"
#include "store.h"

namespace jd {

// A pack is fetched whole when what is wanted of it times this is at least its size (at least half).
constexpr size_t kWholePackShare = 2;

struct RecipePiece {
    Fingerprint fp;
    uint32_t length = 0;
};

// Everything needed to rebuild a file from the pieces: its size and the
// ordered pieces. Small enough to keep in a journal entry.
struct Recipe {
    uint64_t size = 0;
    std::vector<RecipePiece> pieces;
};

// Cuts the file and fingerprints its pieces, and stores nothing, so it cannot
// put a pack or change any index: for comparing a file with a recorded recipe.
Result<Recipe> cutRecipe(const std::filesystem::path &path, const DriveCrypto *crypto = nullptr);

class FileStore {
public:
    // `crypto`: null for a plain drive. Otherwise pieces are fingerprinted with
    // the drive's key and packs are sealed; the pointee must outlive the store.
    FileStore(ObjectStore &store, PieceIndex &index, size_t packTarget = kPackTarget, const DriveCrypto *crypto = nullptr,
              TransferPool *pool = nullptr);

    // Streams the file through the cutter into the pack writer; the file is
    // never held whole in memory. The pieces reach the bucket as packs fill,
    // so a recipe can be restored only after flush() has put the last pack.
    // Many small files share packs, which is what keeps the request count low.
    Result<Recipe> storeFile(const std::filesystem::path &path);
    // Puts the pack being built. Call after the last storeFile of a batch.
    Status flush() { return writer_.flush(); }
    size_t packsPut() const { return writer_.packsPut(); }
    // A true flag at *pause makes restoreMany() stop fetching: files not finished get Status::Paused.
    void setPause(const std::atomic<bool> *pause) { pause_ = pause; }
    size_t peakPacksHeld() const { return writer_.peakPacksHeld(); }
    // Only for tests: called each time restoreMany() opens (decrypts and checks) a piece, and each time it writes a
    // piece to a file, from whatever thread does it (a worker; the calling thread when there are none).
    struct Probe {
        std::function<void()> opened, written;
    };
    void setProbe(Probe probe) { probe_ = std::move(probe); }
    // Over all calls of restoreMany(): seconds the calling thread waited for the oldest fetch, seconds the workers
    // together spent writing pieces into files and making files durable, and the fetches taken in.
    struct Stats {
        double wait = 0, write = 0, sync = 0;
        uint64_t fetches = 0;
    };
    const Stats &stats() const { return stats_; }

    // Fetches each piece by byte range, checks it against its fingerprint,
    // and writes a temporary file beside `outPath`. Only when the whole file
    // checked out is it renamed into place, so a failure leaves any file
    // already at `outPath` as it was, and no partial file behind. Missing
    // parent folders are made. The recipe is checked too: it may come from a
    // journal that was damaged.
    Status restoreFile(const Recipe &recipe, const std::filesystem::path &outPath);

    // One file to rebuild for restoreMany(): where it goes (a temporary name).
    struct RestoreJob {
        const Recipe *recipe = nullptr;
        std::filesystem::path tmp;
    };
    // Rebuilds several files at once with few requests. The pieces wanted are
    // grouped by pack. A pack of which at least half its size is wanted comes
    // whole in one request; otherwise ranges are fetched, those within 256 KB
    // of each other as one request. A pack whose index is not known is never
    // asked for its trailer or index when it is fetched whole: the caller names
    // such packs in `wholeFirst` (the pieces the index lacks are expected there),
    // and each comes as one request whose bytes give the index and the pieces
    // both; a piece found in none of them fails its file with NotFound. One
    // pack (or one range, never more than a pack) is held per worker, and every
    // piece is checked against its fingerprint before it is written, by the worker that fetched it (each file under
    // its own lock; the calling thread only takes the fetches in, for the index and the statuses). Each file is
    // written to its `tmp` name and is NOT renamed. A file of 4 MB or more is made durable (fsync) as it is written
    // (every 64 MB and when whole); the others are NOT synced: the caller makes the group durable with syncFiles()
    // and then moves each into place. A job that
    // fails is removed and has its own status; the others go on.
    std::vector<Status> restoreMany(const std::vector<RestoreJob> &jobs, const std::set<std::string> &wholeFirst = {});

private:
    std::vector<Status> restoreManyPass(const std::vector<RestoreJob> &jobs, const std::set<std::string> &wholeFirst, std::vector<bool> &retry);
    Result<Bytes> readAnyLocation(const RecipePiece &p);
    // (piece, pack) pairs on the bad list that one restoreMany() has already looked at once more.
    std::set<std::pair<Fingerprint, std::string>> triedBad_;
    void onPiece(const uint8_t *data, size_t size);
    ObjectStore &store_;
    PieceIndex &index_;
    const DriveCrypto *crypto_;
    TransferPool *pool_;
    PackWriter writer_;
    const std::atomic<bool> *pause_ = nullptr;
    Probe probe_;
    Stats stats_;
    Cutter cutter_;
    Bytes buffer_;
    Recipe *current_ = nullptr;
    Status error_;
};

}  // namespace jd
