// Storing a file as pieces in packs, and putting it back together.
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <set>
#include <vector>
#include "cutter.h"
#include "pack.h"
#include "connectiontuner.h"
#include "pieceindex.h"
#include "store.h"
#include "transferpool.h"

namespace jd {

// What a pack takes beyond its pieces (the index and trailer), allowed for in the guess at the size of a pack whose
// index has not been read: this computer's pack target, one more piece, and this.
constexpr uint64_t kUnreadPackIndexAllowance = 1u << 20;
// Whole-pack replies of unknown-size packs a pull must have seen before its count may step up.
constexpr size_t kUnknownRepliesToStep = 4;


// A pack is fetched whole when what is wanted of it times this is at least its size (at least half).
constexpr size_t kWholePackShare = 2;

// The most files a restore holds open and unfinished at once (the planner prefers packs that complete the open
// ones; a piece that would open one more is held back, and its file is tried again in a later pass).
constexpr size_t kMaxOpenFiles = 64;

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
    // Pieces a store found already in the index (see PackWriter::recordReuse).
    void recordReuse(bool on) { writer_.recordReuse(on); }
    void setNameBlocked(PackWriter::NameBlocked f) { writer_.setNameBlocked(std::move(f)); }
    std::vector<Fingerprint> takeReused() { return writer_.takeReused(); }
    // Adds bytes that were read from the bucket and already checked against `fp` (the after-check's heal): a piece the index has
    // no good copy of goes into a new pack. False if the bytes do not hash to `fp`. Call flush() after the last.
    bool storeVerified(const Fingerprint &fp, const Bytes &bytes) {
        auto r = writer_.add(bytes.data(), bytes.size());
        return r.ok() && r.value == fp;
    }
    size_t packsPut() const { return writer_.packsPut(); }
    // A true flag at *pause makes restoreMany() stop fetching: files not finished get Status::Paused.
    // A pause is also wakened through `wake` (whoever sets the flag calls wake->notify() after it): the call that is
    // waiting for a fetch then hands over what is finished at once, without waiting for the fetch.
    struct Wake {
        std::mutex m;
        std::condition_variable cv;
        void notify() {
            { std::lock_guard<std::mutex> lock(m); }
            cv.notify_all();
        }
    };
    void setPause(const std::atomic<bool> *pause, Wake *wake = nullptr) {
        pause_ = pause;
        wake_ = wake;
    }
    size_t peakPacksHeld() const { return writer_.peakPacksHeld(); }
    double slotWaitSeconds() const { return writer_.slotWaitSeconds(); }
    void setPackAhead(size_t perWorker) { writer_.setAhead(perWorker); }
    double flushWaitSeconds() const { return writer_.flushWaitSeconds(); }
    // Only for tests: called each time restoreMany() opens (decrypts and checks) a piece, and each time it writes a
    // piece to a file, from whatever thread does it (a worker; the calling thread when there are none).
    struct Probe {
        std::function<void()> opened, written;
        // Called by a lane of the local-piece pass when it holds both its files open (the local file and the temporary one).
        std::function<void()> reuseOpen;
        // Called with a temporary file's path each time one is about to be closed: true makes that close fail, as a
        // disk that is full does when the last buffered bytes are written.
        std::function<bool(const std::string &)> closeFault;
        // Called each time a temporary file is opened for writing pieces, and each time it is closed again.
        std::function<void()> tempOpened, tempClosed;
        // Called each time a file is turned away from a place to stay open in (the places are all taken).
        std::function<void()> slotRefused;
        // Called each time a fetch takes a place for its reply (which it holds until the reply is written): how many
        // places are taken now, counting this one, and how many there are at this moment (connections + 2).
        std::function<void(size_t taken, size_t places)> replyHeld;
        // Called each time the number of fetches in flight a pass allows changes to `count` (a tuner stepped).
        std::function<void(size_t count)> connectionsChanged;
        // A test point: called on a fetch thread each time it is about to put a changed count into force, before it
        // takes the lock that does so, with nothing held.
        std::function<void()> applyingCount;
        // Called each time a place for a reply is given back (the reply is written and let go, or the fetch failed).
        std::function<void()> replyReleased;
    };
    void setProbe(Probe probe) { probe_ = std::move(probe); }
    // Over all calls of restoreMany(): seconds the calling thread waited for the oldest fetch, seconds the workers
    // together spent writing pieces into files and making files durable, and the fetches taken in.
    struct Stats {
        double wait = 0, write = 0, sync = 0;
        uint64_t fetches = 0;
        // Largest over all calls: requests at once, replies held at once (fetched, not yet written), threads
        // opening, checking, and writing at once, and files open and unfinished at once.
        uint64_t peakFetching = 0, peakHeld = 0, peakBusy = 0, peakOpen = 0;
        // The most bytes the replies held (fetched, not yet written and let go) came to at once.
        uint64_t peakHeldBytes = 0;
        // Pieces (and their bytes) taken from local files instead of fetched, and local pieces that did not check out.
        uint64_t reusedPieces = 0, reusedBytes = 0, reuseFailed = 0;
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
        // Optional: the file now at `localPath` is the version `local` describes (the caller has checked that it is
        // still the file it recorded). Pieces of `recipe` that `local` also holds are taken from it, each read and
        // checked against its fingerprint before it is written; a piece that does not check out is fetched like any
        // other. The local file is only read.
        const Recipe *local = nullptr;
        std::filesystem::path localPath;
        // Optional: pieces of `tmp` already written and verified earlier in the same pull (one flag per piece, or
        // empty: none). A non-empty mask means `tmp` exists with those pieces in it; they are not fetched again and
        // the file is reopened without being emptied. On return it holds what `tmp` has in it when the job failed
        // with NotFound and `tmp` was left in place for the caller to try again (the caller removes `tmp` when it
        // gives up); every other failure removes `tmp` and empties the mask.
        std::vector<char> *kept = nullptr;
    };
    // A pack to be fetched whole and read for its index, because no index of it is known: `rank` is the number
    // of the first job that wants pieces of it, which orders the fetches so that files complete steadily.
    struct Hint {
        std::string key;
        size_t rank = 0;
    };
    // Limits of one restoreStream(). `pool` null is the store's own pool. `connections` is how many fetches run
    // at once (0: the pool's workers); at most connections + 2 replies are in memory (being fetched or waiting to be written). `busy` is
    // how many threads may be opening, checking, and writing at once (0: `connections`): a thread waiting for its
    // reply is not one of them, so the connections may outnumber the busy threads. `maxOpen` caps files open and
    // unfinished; `groupSize` is how many finished files go to the caller at a time.
    struct RestoreOptions {
        TransferPool *pool = nullptr;
        // The threads that open, check, and write replies, so the fetch threads can ask again at once (null: the
        // fetch thread does it itself, at most `busy` at a time). Never the pool that makes the fetches.
        TransferPool *process = nullptr;
        size_t connections = 0;
        // When set, the count of fetches in flight follows it (it starts at `connections`; the pool must have as
        // many workers as the tuner's cap). Replies held are then at most the current count + 2: after a step down
        // the replies already held are written, and no new one is taken until fewer than that are held.
        std::shared_ptr<ConnectionTuner> tuner;
        // With a tuner: replies held at once (the count in use + 2, each as big as the largest fetch of the pass, times
        // kReplyMemoryFactor) stay within this many bytes, however many connections the tuner would like.
        size_t memoryBudget = kDefaultFetchMemoryBudget;
        size_t busy = 0;
        size_t maxOpen = kMaxOpenFiles;
        size_t groupSize = 200;
        // Online-only: the pull holds back files whose pieces may share a pack with the wanted ones. A request then takes in the bytes of
        // other pieces only where at least half of it is wanted: ranges are merged only while that holds, and many ranges are not
        // swapped for the whole pack (a pack at least half wanted is still one request).
        bool wantedOnly = false;
    };
    // Called on the calling thread with the jobs (numbers in the vector given) that are finished: every piece
    // verified and written, the file closed and made durable if big. The caller may sync, move them into place,
    // and save while the fetches go on. False: stop; what is not delivered gets Status::Paused.
    using ReadyFn = std::function<bool(const std::vector<size_t> &)>;
    // Rebuilds several files at once with few requests. The pieces wanted are
    // grouped by pack. A pack of which at least half its size is wanted comes
    // in one request (from its first wanted piece to its last: the index it was
    // read for is not asked for again); otherwise ranges are fetched, those
    // within 256 KB of each other as one request. A pack whose index is not known is never
    // asked for its trailer or index when it is fetched whole: the caller names
    // such packs in `hints`, and each comes as one request whose bytes give the index and the pieces
    // both; a piece found in none of them fails its file with NotFound. Each pack (or range stretch) is
    // asked for once in a call. The fetches are made in the order of the first file that wants them, so files
    // finish steadily; a fetch is held back while it would open more than `maxOpen` unfinished files. Every
    // piece is checked against its fingerprint before it is written, by the thread that fetched it (each file
    // under its own lock; the calling thread only takes the fetches in, for the index and the statuses).
    // Each file is written to its `tmp` name and is NOT renamed. A file of 4 MB or more is made durable (fsync)
    // as it is written (every 64 MB and when whole); the others are NOT synced: the caller makes them durable
    // with syncFiles() and then moves each into place. A job that fails is removed and has its own status;
    // the others go on.
    std::vector<Status> restoreStream(const std::vector<RestoreJob> &jobs, const std::vector<Hint> &hints, const RestoreOptions &options,
                                      const ReadyFn &onReady);
    // The same with the store's own pool and no hand-over: every file is finished when this returns.
    std::vector<Status> restoreMany(const std::vector<RestoreJob> &jobs, const std::vector<Hint> &hints = {});

private:
    std::vector<Status> restoreManyPass(const std::vector<RestoreJob> &jobs, const std::vector<Hint> &hints, const RestoreOptions &options,
                                        const ReadyFn &onReady, std::vector<bool> &retry, bool &aborted, bool firstPass);
    Result<Bytes> readAnyLocation(const RecipePiece &p);
    // (piece, pack) pairs on the bad list that one restoreMany() has already looked at once more.
    std::set<std::pair<Fingerprint, std::string>> triedBad_;
    void onPiece(const uint8_t *data, size_t size);
    ObjectStore &store_;
    PieceIndex &index_;
    const DriveCrypto *crypto_;
    TransferPool *pool_;
    size_t packTarget_;
    PackWriter writer_;
    const std::atomic<bool> *pause_ = nullptr;
    Wake *wake_ = nullptr;
    // Whole-pack replies of packs whose size the plan did not know, over this object's life (a pull).
    std::atomic<size_t> unknownReplies_{0};
    Probe probe_;
    Stats stats_;
    Cutter cutter_;
    Bytes buffer_;
    Recipe *current_ = nullptr;
    Status error_;
};

}  // namespace jd
