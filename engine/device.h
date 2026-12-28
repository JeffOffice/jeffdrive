// A device: one computer's side of a drive. It ties a real folder to the
// journals. publish() looks at the folder and writes what changed to the
// bucket. pull() reads what the other devices wrote and makes the folder
// match, but never destroys bytes that are not already safe in the bucket:
// a file is replaced or deleted only if it is exactly what this device last
// synced (see the rule in pull()).
#pragma once
#include <filesystem>
#include <functional>
#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_set>
#include <string>
#include <vector>
#include "drivecrypto.h"
#include "filestore.h"
#include "folderpolicy.h"
#include "hold.h"
#include "drivestate.h"
#include "journal.h"
#include "leaveout.h"
#include "listproven.h"
#include "checkpoint.h"
#include "cleanplan.h"
#include "cleaner.h"
#include "cleanread.h"
#include "pieceindex.h"
#include "platform.h"
#include "policy.h"
#include "pollschedule.h"
#include "store.h"
#include "transferpool.h"

namespace jd {

struct RenamePair;

class History;
class ExportRun;

// What publish() did, for the caller to show or log.
struct PublishSummary {
    uint64_t filesScanned = 0;
    uint64_t piecesHealed = 0;  // reused pieces whose pack was taken after the batch named them: stored again from the bucket (the after-check)
    uint64_t piecesUnhealed = 0;  // the same, and no copy could be read: the publish says so as an error
    uint64_t piecesDamaged = 0;  // pieces of a held pack that nothing here needs and that cannot be read: logged, never a refusal
    bool guardHit = false;  // the cleanup guard's before-check found a reused piece's pack taken: nothing was journaled, the pieces are marked bad
    uint64_t filesStored = 0;  // read through the cutter (new or changed on disk)
    uint64_t filesRechecked = 0;  // read again only to compare with the record (nothing uploaded)
    uint64_t putsJournaled = 0;
    uint64_t keptCopies = 0;  // files the drive had never seen, on a computer in doubt, moved to "name (kept copy N)"
    // Files held back (nothing published, nothing removed) because the drive could not be asked whether the old version they match is
    // still there (a request failed): they stay as they are, and the next walk asks again.
    uint64_t heldUnsure = 0;
    // Files this computer holds that the drive deleted earlier, and whose bytes are no longer in the bucket: nothing was published for
    // them, and they wait for the person's choice (Device::deleteHere / keepAsCopies; Observer::awaitingChoice). A count of this walk.
    uint64_t awaitingChoice = 0;
    uint64_t deletesJournaled = 0;
    uint64_t foldersJournaled = 0;  // folder records written or removed
    uint64_t batchesWritten = 0;
    uint64_t skipped = 0;  // every name left out, whatever the reason (not the names on the Leave Out list: see skippedLeftOut)
    uint64_t skippedLeftOut = 0;      // files and folders whose names are on this computer's Leave Out list (a folder counts once)
    uint64_t skippedInvalidName = 0;  // every name the path rules refuse, whatever the reason
    uint64_t skippedTooLong = 0;      // of those: too many parts, a part over 255 bytes, or a path over 4,096
    uint64_t skippedSystemName = 0;   // of those: a character, an ending, or a device name some system refuses
    uint64_t skippedChangedWhileReading = 0;
    uint64_t skippedLocked = 0;        // of the skipped: could not be opened because another program holds them
    uint64_t skippedNoPermission = 0;  // of the skipped: this user may not read them
    uint64_t adopted = 0;        // already the drive's version (a stopped pull did it): nothing journaled
    uint64_t keepsJournaled = 0;  // conflict copies kept, so the losing version cannot take a path back
    uint64_t bytesUploaded = 0;
    uint64_t storeRequests = 0;  // every request made to the store
    uint64_t rescues = 0;        // of them, packs written that crawled, were abandoned, and asked for again (not failures)
    // Stopped at a safe point by requestPause(): packs already uploaded stay uploaded (the next call
    // does not send them again), and nothing was journaled.
    bool paused = false;
    // The most packs held in memory at once (being built, waiting for a connection, or being put): never more
    // than twice the workers plus one.
    uint64_t peakPacksHeld = 0;
    // Seconds this thread waited for a pack on its way: for a free slot with a full pack ready, and at the end.
    double packSlotWait = 0, packFlushWait = 0;
    // This computer's own journal in the bucket was shorter than, or different from, its local cache (or a
    // batch of its own already stood where the next one goes): the cache and the snapshot were set aside and
    // the journal was read again in full, and then the publish was done.
    bool cacheRebuilt = false;
    // Journal objects that are damaged: that device's later batches wait.
    std::vector<std::string> damagedJournalKeys;
    // Drive checkpoints (docs/format.md): written now, and not written because the object would pass the limit.
    uint64_t checkpointsWritten = 0;
    uint64_t checkpointsTooLarge = 0;
    // The folder holds no file anywhere under it, and the snapshot records files a Delete All would delete: nothing was journaled
    // and nothing was recorded from this walk. `heldFiles` is how many files a Delete All would delete (docs/design.md,
    // "An empty folder is not a deletion").
    bool held = false;
    uint64_t heldFiles = 0;
    uint64_t holdId = 0;  // which hold (Device::holdId)
    // The hold stays, or the person's choice was let go, because a folder could not be read whole (a listing broke off under files the
    // choice covers): the notice can say "a folder could not be read". It is true on the walks that kept the choice for the next walk,
    // and on the one that let it go (the person is asked again).
    bool heldNotRead = false;
};

// A drive path left alone because the disk holds, at that place, an entry spelled differently (Q.dat for q.dat on a disk that ignores letter case).
struct NameClash {
    std::string path;  // the drive path wanted (the folder's or file's own place, as the drive spells it)
    std::string held;  // the name the disk holds there
};
constexpr size_t kNameClashListMax = 50;
constexpr size_t kBusyListMax = 100;

// One file of the drive that is online-only on this computer: the drive has it, this computer has no record of it, its folder is off, and its
// name is not on the Leave Out list (Device::onlineList).
struct OnlineFile {
    std::string path;
    uint64_t size = 0;
    int64_t mtimeMs = 0;
    bool executable = false;
    VersionId version;  // the drive's head as listed: what deleteOnline() is asked to remove
};
// What Device::onlineList() says: the first `limit` files by path (those under the folder asked about), and how many there are in all.
struct OnlineList {
    std::vector<OnlineFile> files;
    uint64_t total = 0;
    uint64_t totalBytes = 0;  // of all of them, not only the listed ones
    // The computer has lost its folder policy: the list is every drive file it has no record of, not what the policy turns off.
    bool policyLost = false;
};
constexpr size_t kOnlineListDefaultLimit = 1000;

// One file the person asked to remove from the drive while it is online-only here: the path and the version the person was shown
// (OnlineFile lists the path; the version is the drive's head when it was listed).
struct OnlineDelete {
    std::string path;
    VersionId version;
};
// One file of the folder that moveOnline() did not move, and why (a plain sentence for the person).
struct OnlineMoveSkip {
    std::string path;
    std::string reason;
};
// What Device::moveOnline() did.
struct MoveOnlineResult {
    uint64_t moved = 0;                   // files now at the new folder (a Delete at the old name and a Put at the new one, in one batch)
    std::vector<OnlineMoveSkip> skipped;  // the files left where they were (the old rule stays beside the new one when any)
    bool ruleMoved = false;               // the folder rule was moved too (every file moved and none left under the old folder)
    // Why nothing was tried (the empty-folder hold stands, the policy is lost, online-only files are not in use, the folder has files on this
    // computer, or it is too big for one batch); empty when it ran.
    std::string refused;
};
// What Device::deleteOnline() did with one path.
enum class OnlineDeleteResult : uint8_t {
    Deleted,        // a Delete based on the listed version is on the drive
    NotOnlineOnly,  // not a file of the drive that is online-only here (not a drive file, its folder is kept, or a conflict copy of this computer's)
    HasEntry,       // this computer has a record of it (it is, or was just, on the disk): not removed from here
    LeftOut,        // the name is on the Leave Out list
    HeadMoved,      // the drive's head is not the listed version (another computer changed it): skipped
    Conflict,       // more than one version of the name is live: a Delete of one would bring another back
    OnThisComputer,  // the disk has a file there (a lost record makes a held file look online-only): never removed from the drive from here
    PiecesMissing,  // the head's pieces are not all in the bucket (or could not be asked about): removing it would lose it for good
    Refused,        // the whole call was refused (see DeleteOnlineSummary::refused) or the batch could not be written
    NotReached      // stopped before this one
};
struct DeleteOnlineSummary {
    std::vector<OnlineDeleteResult> results;  // one for each asked path, in the order asked
    uint64_t deleted = 0;
    uint64_t deletedBytes = 0;
    bool stopped = false;
    // Why nothing was tried: the empty-folder hold stands, the policy is lost, or online-only files are not in use on this computer.
    std::string refused;
};

// What pull() did.
struct PullSummary {
    // The folder is held (docs/design.md, "An empty folder is not a deletion"): nothing was pulled and nothing was written into it.
    bool held = false;
    uint64_t heldFiles = 0;
    uint64_t fetched = 0;
    uint64_t deleted = 0;
    uint64_t adopted = 0;  // disk already had the right bytes: only the record changed
    uint64_t waiting = 0;  // paths left alone because of a local change not published yet, or because a program has the file open (see `busy`)
    // Paths a pull could not change only because another program holds them open (they are counted in `waiting` too): the
    // first kBusyListMax by path, and how many there are in all. Nothing was lost; the next pull tries them again.
    std::vector<std::string> busy;
    uint64_t busyTotal = 0;
    // Paths skipped because of a name clash this pull found (the first kNameClashListMax by path), and how many there are in all.
    std::vector<NameClash> nameClashes;
    uint64_t nameClashTotal = 0;
    uint64_t leftOut = 0;  // the drive's files, and folders, not brought here because their names are on this computer's Leave Out list
    // The drive's files this computer has no record of and did not bring because the folder they are in is off (online-only files). Counted
    // after leftOut, so a left-out name is not counted here. Always 0 while Device::oo() is false.
    uint64_t onlineOnly = 0;
    // The same, when the computer has lost its folder policy (Device::policyLost): every file it has no record of waits, and nothing is
    // downloaded, until the person answers the question again.
    uint64_t policyHeld = 0;
    // Why nothing was pulled (empty when the pull ran): the folder is held, or hydrate() was asked on a computer where online-only files are not in use.
    std::string refused;
    // hydrate(): the files of the asked set that were put in place, and the asked names that are on the Leave Out list (not brought).
    uint64_t hydrated = 0;
    std::vector<std::string> hydrateLeftOut;
    // Drive files that cannot be put here because a folder of that name holds only files on the Leave Out list (the first 100).
    std::vector<std::string> blockedByLeftOut;
    uint64_t foldersKept = 0;  // folders another computer deleted that stay here because they hold files on the Leave Out list
    uint64_t foldersMade = 0;
    uint64_t foldersRemoved = 0;
    uint64_t failed = 0;  // files that could not be rebuilt from damaged or missing pieces, or written here
    struct Failure {
        std::string path;
        std::string reason;
    };
    std::vector<Failure> failures;  // each failed file with why (the first 100 only)
    uint64_t rechecked = 0;  // files read again only to compare with the record, before replacing or deleting them
    uint64_t keptAside = 0;  // a file changed in the instant before it would have been replaced, found under another name than its own: kept, under a visible name
    uint64_t noRoom = 0;  // files not fetched this round: they would leave too little room on the disk
    uint64_t bytesDownloaded = 0;
    uint64_t storeRequests = 0;
    uint64_t rescues = 0;  // packs read that crawled, were abandoned, and asked for again (not failures)
    // Pieces (and their bytes) taken from this computer's own old copy of the same path instead of downloaded, and
    // such pieces that did not check out against their fingerprint (they were downloaded instead).
    uint64_t reusedPieces = 0, reusedBytes = 0, reuseFailed = 0;
    // The most at once during the pull: fetch requests in flight, replies held in memory, threads opening and
    // writing pieces, and files open and unfinished; and the fetches made (a pack, or a stretch of ranges, each).
    uint64_t peakFetching = 0, peakHeld = 0, peakBusy = 0, peakOpen = 0, fetches = 0;
    // The most bytes the replies held came to at once during the pull (peakHeld counts them).
    uint64_t peakHeldBytes = 0;
    // When the number of download connections was chosen by measuring: how many were in use and for how many
    // seconds each, in order. Empty when the number was fixed (or the pull had nothing to fetch).
    std::vector<std::pair<size_t, double>> connectionSeconds;
    // Where the pull's seconds went (for the speed tool): groups of files run; the calling thread's time in
    // restoreMany() and, inside it, waiting for the oldest fetch; the workers' time together (not wall time)
    // writing pieces into files and making big files durable; then the one sync for each group, moving files into place and saving the snapshot.
    // Setup (folders, journal, index) is what remains.
    struct Times {
        uint64_t groups = 0;
        double restore = 0, wait = 0, write = 0, sync = 0, groupSync = 0, rename = 0, save = 0;
    } times;
    // Stopped at a safe point by requestPause(): every file finished so far is in place and saved;
    // the next call goes on with the rest.
    bool paused = false;
    std::vector<std::string> damagedJournalKeys;  // as for publish()
    uint64_t checkpointsWritten = 0;   // as for publish()
    uint64_t checkpointsTooLarge = 0;
};

// What verify() did.
struct VerifySummary {
    uint64_t piecesChecked = 0;   // pieces its files need, each read from the store and compared
    uint64_t piecesBad = 0;       // locations found damaged or missing, now on the bad list
    uint64_t filesRestored = 0;   // files cut again and stored again because a piece had no good copy
    uint64_t unrepaired = 0;      // files with a piece that has no good copy and that this computer cannot supply (edited, or gone)
    uint64_t packsRead = 0;
    uint64_t storeRequests = 0;
    // verify() compared the newest checkpoint with this computer's own folded state: how many it found
    // (0: none to check), and whether it differs (a mismatch, or one that does not open).
    uint64_t checkpointsChecked = 0;
    uint64_t checkpointMismatches = 0;
    // Which of the four cases a mismatch was (they add up to checkpointMismatches), and the facts of the last one.
    uint64_t checkpointGone = 0;        // the newest listed checkpoint was not found
    uint64_t checkpointUndecodable = 0; // it does not decode
    uint64_t checkpointAhead = 0;       // it holds a batch this computer's folded state lacks
    uint64_t checkpointDiffers = 0;     // a batch's bytes differ from the journal's
    std::string checkpointDetail;
};

// What open() found of a pull that was stopped while a file was moved aside.
struct OpenReport {
    uint64_t quarantineMovedBack = 0;   // the name was free: the file is back where it was
    uint64_t quarantineRemoved = 0;     // the name was taken and the file is what was last synced
    uint64_t quarantineKeptAside = 0;   // the name was taken and the file is not: kept under a visible name
    uint64_t quarantineStuck = 0;       // the name was taken and no visible name could be made: the file stays hidden, and the next pull says so
    uint64_t cacheFilesDamaged = 0;     // local journal-cache files that failed their check (and were read from the bucket again)
    bool cacheIgnored = false;          // the whole local cache was left unused: this computer's journal differed from it
    bool checkpointUsed = false;        // this computer had no journals of its own and started from a drive checkpoint
    std::string checkpointKey;          // which one
    uint64_t checkpointBatches = 0;     // batches that checkpoint held (read in one request instead of one each)
    uint64_t checkpointsRejected = 0;   // newest checkpoints tried and skipped (damaged, wrong kind, or not the journal)
};

// What poll() learned.
struct PollSummary {
    bool somethingNew = false;   // another computer's batches (or a computer not seen before) were read
    uint64_t newBatches = 0;     // batches of other computers read now
    uint64_t newDevices = 0;     // computers heard of for the first time (only when asked to look)
    bool listed = false;         // the poll also looked for computers it did not know
    uint64_t storeRequests = 0;
    std::vector<std::string> damagedJournalKeys;  // as for publish()
    // When the next poll is due (the clock of Device::Options, ms), and whether it should look for new computers.
    int64_t nextPollAtMs = 0;
    bool nextPollFindsDevices = false;
};

struct SyncSummary {
    PublishSummary published;
    PullSummary pulled;
};

// The most distinct pieces a pull counts over the whole history of a drive to judge which batches it wants most of.
constexpr uint64_t kBatchEstimateMaxPieces = 2000000;

// Whether the drive shows a kept copy of `path` made for it (device.cpp keptCopyStands), for the tests.
int keptCopyStandsForTest(const State &drive, const DriveState &history, const std::string &path, const Recipe &recipe,
                          const std::function<int(const std::string &, const VersionId &)> &safe);

class GcGuard;
// What one decision (a walk, a History question) has learned about packs: the answers, and the intents and trash/ it read once.
// With a policy seen the answers and the guard expire (kPackAskMaxAge of suspend-inclusive time, monoNowMs): a cleaner's intent or trash/ move after the
// first question is seen by a long walk or restore, and the cost per decision stays small.
constexpr std::chrono::seconds kPackAskMaxAge{60};
struct PackAsk {
    std::map<std::string, int> there;  // 1 there, 0 gone from the bucket, 2 held by a cleaner (an intent, trash/), -1 could not be told
    std::shared_ptr<GcGuard> guard;
    bool started = false;                          // (only once a policy is seen)
    int64_t since = 0;                             // (monoNowMs) when `there` and `guard` were last emptied
};

class Device {
public:
    struct Options {
        std::string displayName = "This computer";  // used only when the device is created
        size_t changesPerBatch = kChangesPerWrittenBatch;
        // A written batch carries at most this many replaced versions in all its changes (a unit of a put and its keeps is
        // never split, so a batch with one unit is written whatever it names). 100,000 at most.
        size_t maxReplacesPerBatch = kMaxReplacesPerBatch;
        // The most names the doubt file holds (0: 5000). Past it all paths stay in doubt, and a restore that could not be written down fails.
        size_t doubtMax = 0;
        size_t packTarget = kPackTarget;  // small in tests, to make many packs
        size_t saveEvery = 200;           // pull() saves its snapshot after this many applied files
        // While the folder is held (an empty folder where files are recorded) the drive is read again, for the count the notice shows,
        // at most this often. 0: the poll interval (30 seconds).
        int64_t heldReadMs = 0;
        // pull() fetches a file only if that leaves at least this much of the
        // disk free. 0 is the rule: the larger of 1 GB or 5% of the disk.
        uint64_t reserveBytes = 0;
        // The opened drive of an encrypted drive, shared with the caller (the
        // device keeps it alive); null is a plain drive. open() refuses to go
        // on if this disagrees with the pin made at the first open.
        std::shared_ptr<const OwnedCrypto> crypto;
        // How many packs are sent or fetched at once (1 to 16); each worker makes one request at a time.
        // 0 is the rule: half this computer's cores, from one to four, and while files are cut the cutting
        // thread counts as one of those (see cuttingWindow()). A number here is taken as it is.
        int transfers = 0;
        // How many packs per worker publish() hands over before it waits for the oldest to arrive (the cutting
        // thread is held up beyond that). 0 is the rule, 2. More packs stay in memory (this x workers x pack size).
        int packAhead = 0;
        // How many fetch requests a pull keeps in flight (1 to 16). Waiting for a reply costs no processor time, so
        // this may be more than `transfers`, which still limits the threads opening, checking, and writing pieces.
        // 0 is `transfers` (see defaultFetchConnections()); more helped only on a pretend delay, not on a real service.
        int fetchConnections = 0;
        // With fetchConnections 0 (automatic) on a store that reaches a network, with no download speed limit and with the
        // device's own threads, a pull adds download connections while that raises what arrives (see ConnectionTuner),
        // up to kMaxAutoConnections, and never so many that (connections + 2) x the largest fetch of a pass (its real
        // bytes, from the plan) x kReplyMemoryFactor passes this many bytes. The default has room for kMaxAutoConnections
        // with today's 16 MB packs (384 MB). The count the pull starts with is never lowered by it.
        size_t fetchMemoryBudget = kDefaultFetchMemoryBudget;
        // The number of processor cores the rule counts; 0 asks the computer. For tests.
        unsigned cores = 0;
        // A checkpoint is written after a publish or pull once this many batches (all computers together)
        // have been folded since the newest checkpoint this computer knows of, and not more than once in
        // `checkpointEveryMs` (ms of the clock below). Lowered by tests and the simulation.
        uint64_t checkpointEveryBatches = 500;
        int64_t checkpointEveryMs = 24ll * 3600 * 1000;
        // A smaller object limit than the real one (128 MiB), so a test can make a checkpoint too large; 0 is the limit.
        // A reader also refuses (and never fetches more than this plus one byte of) a checkpoint over it.
        uint64_t checkpointMaxBytes = 0;
        // A smaller change-count limit than the real one (4,000,000), for tests, as above; 0 is the limit.
        uint64_t checkpointMaxChanges = 0;
        // How many distinct pieces a pull counts, over the whole history of the drive, to see which batches it wants most
        // of (kBatchEstimateMaxPieces when 0); a drive with more is judged by the sizes of the versions instead.
        uint64_t batchEstimateMaxPieces = 0;
        // The workers themselves, when the caller supplies them (tests and the simulation give a
        // deterministic pool). Null: the device starts `transfers` threads when it first needs them.
        std::shared_ptr<TransferPool> pool;
        // open() brings the drive's key object to the version this build writes (docs/format.md, "The key object"), which
        // locks out builds that know nothing of cleanup of old versions, and refuses (DriveMismatch, Why::DriveTooNew) a drive whose key
        // object is of a newer version; any other failure of that is logged and the open goes on (it is tried again at the next open). A write to the bucket, so a read-only use of a drive (an export) leaves it off.
        bool upgradeKeyObject = false;
        // open() writes this computer's stamp object ("stamp/<id>", protocol.h) when its own newest batch is not version 5, so that a computer
        // with nothing to write still counts as stamped for the cleanup of old versions (docs/format.md, "Locking out older builds"). One small
        // write per open, none once the newest own batch is version 5. A failure never fails the open (tried again at the next one). Every
        // current build does this; a test that counts the bucket's objects may turn it off.
        bool writeStamp = true;
        // The names this computer leaves out (leaveout.h; setLeaveOut() changes it later). Empty: nothing is left out.
        std::vector<std::string> leaveOut;
        // Whether this computer may START keeping folders off its disk (online-only files): it gates setPolicy() and nothing else. A
        // computer on which the feature was started once stays in it whatever this says (oo()). False: today's program, byte for byte.
        bool folderChoice = false;
    };
    // Only for tests: ways to stop or disturb publish() at exact moments.
    struct TestHooks {
        std::function<void(const std::string &path)> afterStore;  // file stored, not yet re-checked
        std::function<bool(size_t batchesWritten)> stopAfterBatch;  // true: stop here, as if killed
        std::function<void(const std::string &path)> afterDeleteHereCheck;  // deleteHere(): after the file was read and found as it was, before the last look and the move to the Trash (a test changes the file here)
        std::function<bool()> stopBeforeSnapshot;                   // true: stop here, as if killed (publish and pull)
        std::function<bool()> stopBeforeDeleteAllRemoval;           // true: stop after the snapshot is saved, before the Delete All record is removed
        std::function<void()> snapshotSaved;                        // the snapshot was written (counts the saves)
        // publish(): every pack is uploaded and no batch is written yet. true: stop here, as if killed.
        std::function<bool()> stopAfterPacks;
        // publish(): the packs are in and pieces of packs already on the drive were chosen for reuse, and nothing has been checked yet (the
        // before-check is next). true: stop here, as if killed. A test may act on the bucket here, as a cleaner would.
        std::function<bool()> stopBeforeGuard;
        // publish(): every batch of the walk is written and the after-check is next. true: stop here, as if killed.
        std::function<bool()> stopAfterAppend;
        // The after-check: a held pack's pieces are stored again and the new pack is written, and its announcing batch is next. true: stop here, as if killed.
        std::function<bool()> stopAfterHeal;
        // This computer's monotonic clock in ms (the gap rule asks the service's time only after 60 s of it). Unset: the system's.
        std::function<int64_t()> monotonicMs;
        // publish(): a batch is in the bucket and the local journal cache does not have it yet. true: stop here, as if killed.
        std::function<bool()> stopBeforeCacheWrite;
        // pull(): a file is restored to its temporary file, not yet checked a last time.
        std::function<void(const std::string &path)> beforeRename;
        // pull(): the disk has just changed (renamed into place, deleted, a folder made or
        // removed) and the snapshot does not know yet. true: stop here, as if killed.
        std::function<bool(const std::string &path)> afterDiskChange;
        // pull(): a file has just been looked at for the last time before it is moved aside to
        // be replaced or deleted (or, for a path with no file, before the new one takes the name).
        std::function<void(const std::string &path)> afterLastCheck;
        // pull(): the file is moved aside and not looked at again yet. true: stop here, as if killed.
        std::function<bool(const std::string &path)> afterQuarantine;
        // pull(): before each look at whether a file can be replaced, and before each try to move one aside or into place. true:
        // act as if another program had the file open for this try (it is tried again for a moment, then left for a later pull).
        std::function<bool(const std::string &path)> moveAsideBusy;
        // pull(): replaces what the look at a file for a hold (before it is replaced) answers. open(): true acts as if the
        // file moved aside could not be moved back.
        std::function<Hold(const std::string &path)> probeHold;
        // pull(): before a file or folder is removed: a code other than none makes the removal fail with that error.
        std::function<std::error_code(const std::string &path)> removeFails;
        // pull(): each wait between two such tries, in milliseconds (the pull sleeps itself when this is not set).
        std::function<void(int ms)> busyPause;
        // pull(): a group of files is restored to temporary names, not yet made durable.
        // true: stop here, as if killed.
        std::function<bool()> stopAfterGroupRestored;
        // pull(): the group is durable, nothing renamed yet. true: stop here, as if killed.
        std::function<bool()> stopAfterGroupDurable;
        // pull(), with oo(): the group's H lines are in the index (flushed), nothing renamed yet, and the placement record is not written. true: stop here, as if killed.
        std::function<bool()> afterHLine;
        // deleteOnline(): the Deletes of one batch are chosen, none is written yet / the batch is durable, the snapshot is not yet. true: stop here, as if killed.
        std::function<bool()> beforeDeleteOnlineBatch;
        std::function<bool()> afterDeleteOnlineBatch;
        // moveOnline(): the batch of Deletes and Puts is chosen, none written / the batch is durable, the snapshot is not yet. true: stop here, as if killed.
        std::function<bool()> beforeMoveOnlineBatch;
        std::function<bool()> afterMoveOnlineBatch;
        // pull(): true makes the group's durable step fail (the disk refused).
        std::function<bool()> failGroupSync;
        // pull(): replaces the system's answer about the room on the folder's disk.
        std::function<FreeSpace(const std::filesystem::path &)> freeSpace;
        // publish(): true makes the listing of the folder `rel` ("" is the top) break off
        // before its name number `listed` (counting from 0), as a failing disk does.
        std::function<bool(const std::string &rel, size_t listed)> breakListing;
        // Writes the snapshot as a program did before it recorded the base of each own put (for the test of loading one).
        bool oldSnapshotFormat = false;
        // Replaces the time of day that entries of the snapshot are stamped with (ms since 1970).
        std::function<int64_t()> clock;
        // pull(): the count of pieces in the history is over the limit, and the batches are judged by version sizes.
        std::function<void()> batchEstimateCapped;
        // pull(): called each time a piece of a fetched pack has been opened (decrypted and checked), from the thread that does it.
        std::function<void()> pieceOpened;
        // pull(): replaces the steady clock (seconds) the download connections are measured against.
        std::function<double()> steadyNow;
        // pull(): replaces the count of response body bytes that have arrived (all downloads) the connections are measured by.
        std::function<uint64_t()> arrivedBytes;
        // pull(): called when the number of download connections in use changes (the new number).
        std::function<void(size_t)> connectionsChanged;
        // setPolicy() and open(): the policy file is written, and the pin is not raised yet. A test may throw here, as a power cut.
        std::function<void()> afterPolicyWrite;
        // The pin file has just been raised to 2 (by setPolicy() or by open(): the re-raise). A test may throw here, as a power cut.
        std::function<void()> afterPinRaise;
        // retireIdentity(): the unsure marker is written, and state/retired is not. A test may throw here, as a power cut.
        std::function<void()> afterUnsureMarker;
        // publish(): the sweep's Free batch is written (and the snapshot saved), and the marker is not updated yet. A test may throw here.
        std::function<void()> afterSweepBatch;
        // refresh(): a followed folder rename has been written to the policy, and the cache is not saved yet. A test may throw here.
        std::function<void()> afterRulePair;
        // publish(): the policy has been written for a folder this computer renamed itself, and nothing of the walk is journaled yet. A test may throw here.
        std::function<void()> afterOwnRulePair;
    };

    // `stateFolder` must be outside `folder`; it is made if it is not there.
    Device(ObjectStore &store, std::filesystem::path folder, std::filesystem::path stateFolder);
    Device(ObjectStore &store, std::filesystem::path folder, std::filesystem::path stateFolder, Options options);
    ~Device();

    // First checks the pin (a small file in the state folder made at the first
    // open: the drive's id and whether it is encrypted) against the crypto this
    // device was given, and refuses with DriveMismatch before touching the
    // bucket or the folder if they disagree. Then loads or makes the device identity, learns where the stored pieces are,
    // and folds this device's own batches after the snapshot into it (so a
    // program that died after writing a batch does not write it twice).
    // publish() calls it when it has not been called, and again after any
    // failure.
    Status open();
    // `leaveOut`: relative paths to leave alone in this call, as if unchanged since the last one (not as if
    // gone): a known one keeps its entry, a new one is not added. The caller holds back files still being written.
    Result<PublishSummary> publish(const std::set<std::string> &leaveOut = {});
    // Reads every device's new batches and makes the folder match the drive.
    // One rule above the rest: a file is replaced or deleted only if, by size,
    // modification time, and executable flag, it is exactly what the snapshot
    // says this device last synced. Otherwise it has a change not published
    // yet: the path is left alone ("waiting"); the next publish() journals the
    // change with its old base, the drive's rules settle the conflict, and a
    // later pull applies the result. A file that a local change does not stop, but another program holds open (so it
    // cannot be moved aside), is also left as it is, untouched and whole: the move is waited for a moment (kBusyTries), and
    // what is still held is listed in `busy` for the caller to pull again later (the runner does, on a backoff).
    Result<PullSummary> pull();
    // Brings the online-only files in `paths` (drive paths) here, as a pull does the rest: the pull's own steps (name look, pieces, the placement
    // written first, H lines first with oo()), and a file placed has a record, so it stays current like any resident file. Names on the Leave
    // Out list are not brought (listed in the summary's hydrateLeftOut); a path that is not an online-only file of the drive is ignored. Runs a
    // whole pull, so what else is new on the drive comes too. Refused, with the reason in the summary's `refused` and nothing written, while the
    // folder is held, and when oo() is false. Call it from the thread that runs the passes.
    Result<PullSummary> hydrate(const std::vector<std::string> &paths);
    // publish(), then pull().
    Result<SyncSummary> sync();
    // The cheap "anything new?": one small request for the next batch of each
    // other computer this one knows (no list), and, when `findNewDevices`, one
    // list of the journal folders to hear of computers it has never seen. A
    // batch found is read into the drive's state then and there, so the
    // pull() that follows does not ask for it again; that pull() also skips
    // its own look at the journals, once: it applies what this poll found.
    // Nothing is changed on disk. See PollSchedule for when to call it.
    // The result says when the next poll is due (PollSchedule), so the caller keeps no timing of its own.
    Result<PollSummary> poll(bool findNewDevices = false);
    // Reads every piece the files of this device's snapshot need, whole packs
    // one at a time, and notes each location that fails its fingerprint (or
    // whose pack is gone) on the bad list. A file with a piece that then has no
    // good location is cut again from the disk, even if its size and time are
    // unchanged, and stored again, so the piece is in the bucket once more.
    // Journals nothing: the recipe is the same. Not part of sync(): it reads a
    // lot, so it is for a "check the drive" command and the simulation.
    Result<VerifySummary> verify();

    // Asks the publish or pull that is running (or, if none is, the next one) to stop at the next safe
    // point: between files, between packs, never in the middle of a rename. It returns with `paused`
    // set and its work so far kept. Callable from any thread. The next call goes on from there.
    // Takes a lock (to wake a waiting pull): call it from a thread, never from a signal handler.
    void requestPause() {
        pause_ = true;
        pauseWake_.notify();
    }

    // This computer's Leave Out list (leaveout.h), from now on: the next publish, pull, or restore uses it. Callable from any
    // thread; a pass that is running goes on with the list it began with. Leaving a name out deletes nothing anywhere.
    void setLeaveOut(const std::vector<std::string> &patterns);
    std::shared_ptr<const LeaveOutList> leaveOut() const;

    // The last batch of `device` this computer has read; false if it does not know the computer.
    bool knownSequence(const DeviceId &device, uint64_t &sequence) const {
        auto it = readSeq_.find(device);
        if (it == readSeq_.end()) return false;
        sequence = it->second;
        return true;
    }
    // The state of the drive as of the batches this computer has read (empty before the first open). For tests.
    State knownDriveState() { return drive_ ? currentState() : State(); }
    // Moves up whenever the drive's history (what History lists) may have changed: a batch added, the state re-read.
    // A poll or pass that reads nothing new leaves it alone. Safe to read from any thread.
    uint64_t driveGeneration() const { return driveGeneration_.load(); }
    const OpenReport &openReport() const { return openReport_; }
    // How long the drive keeps old versions and deleted files (policy.h), read from the bucket now (opens the drive first
    // when it is not open). An error when the policies or the service's time cannot be read. A policy that cannot be read is not
    // an error: the state then says so (RetentionState::unreadable) and keeps everything.
    Result<RetentionState> retention();
    // The sync runner's call, once a cycle: reads policy/ again when the last read is more than `maxAgeMs` old on the runner's clock
    // (`nowMs`), so a computer whose person never opens the retention page still guards its puts. The read made by open() counts: the
    // first call only takes the time. Costs nothing while the read is fresh.
    Status refreshPolicy(int64_t nowMs, int64_t maxAgeMs);
    // Writes a new policy of this computer: keep for `days` (kForeverDays: forever). Nothing is removed from the bucket,
    // and no policy is ever replaced. `seenDays` is the setting the person SAW when choosing: when the drive's setting is
    // another one now, nothing is written and *changedElsewhere is set (BadArgument). Writing what is already the setting
    // changes nothing.
    Status setRetention(uint64_t days, uint64_t seenDays, bool *changedElsewhere = nullptr);
    // Undo of a shorter setting that waits for its 7 days: writes the value before it (RetentionState::previousDays) as
    // this computer's newest policy. The person's view names the newest policy it saw (newestDevice, newestNumber): when it is
    // no longer the newest, nothing is written and *changedElsewhere is set (BadArgument). BadArgument too when none waits.
    Status undoRetention(const DeviceId &newestDevice, uint64_t newestNumber, bool *changedElsewhere = nullptr);
    // What the cleanup of old versions would do, read from the bucket now (cleanplan.h, cleanread.h; opens the drive first when it is not
    // open). It only reads: nothing is written, copied, or removed, and nothing in this build acts on it. `figures` are what the person is
    // told ("Can be freed now", "Held by pieces still in use"), known when every computer's records could be read; `refusal` is why a plan
    // is refused (cleanup paused, a computer not stamped, ...), none when a plan could be made. The bucket test's list-after-write result is
    // not kept anywhere yet, so until it is passed in the plan is refused for that (ListNotProven) while the figures are still given.
    struct CleanupReport {
        Figures figures;
        bool refused = false;
        Refused refusal;
        size_t planPacks = 0;   // when not refused: the packs a plan would take
        bool aboutThisComputer = false;   // the refusal names this computer (its own records), which cannot mark itself as gone
        bool listProven = false;          // the list-after-write result that was passed in (the figures say "could be freed" until it is)
        bool listAnswered = false;        // an answer is saved (listProven false then means the bucket lagged: cleanup is off for good)
        // The last cleanup this computer ran (runCleanup; nothing before the first one): when (seconds, this computer's clock), what it moved
        // to trash/, what it emptied from there, and why it did not go on, when it did not.
        int64_t lastRunAt = 0;
        size_t lastMoved = 0, lastEmptied = 0, lastPruned = 0, lastRestored = 0;
        bool lastPolicyWait = false;      // the setting was changed less than 24 hours ago: nothing was written or removed
        bool lastRefused = false;
        Refused lastRefusal;              // (only `why` is kept across runs of the program)
        bool lastUnchanged = false;       // the latest look found nothing changed since a run that found nothing to do: the drive was not read
        int64_t lastCheckedAt = 0;        // the latest look (a run, or the lists that showed nothing changed), this computer's clock
        // How the last real run ended. A look that found nothing changed is not a run: it moves lastCheckedAt only. Kept in state/cleanup-last.
        enum class LastRun { None, Done, PolicyWait, Refused, Waiting, Failed };
        LastRun lastOutcome = LastRun::None;
    };
    Result<CleanupReport> cleanupReport(bool listAfterWriteProven = false);
    // The sync runner's call, between passes beside refreshPolicy: this computer cleans the drive's old versions (cleaner.h: the Cleaner, then
    // the trash Sweeper). Any computer may. Does nothing, and makes no request, unless a policy shorter than Forever has been seen and is in
    // effect; runs at most every 6 hours of suspend-inclusive time; skips the read of the drive while nothing changed since a run that found
    // nothing to do (at most 24 hours); stops at the next step (a page of a listing, a pack, a copy) when requestPause() is called, and
    // leaves the pause flag as it found it. A failure is tried again after 1 minute, then 2, 4, and so on up to the 6 hours.
    Status runCleanup();
    // How many failures in a row runCleanup has had since its last run that did not fail.
    int cleanupRetries() const { return cleanupRetries_; }
    // What the bucket test showed (list-after-write held, buckettest.h cleanupAvailable): cleanup plans nothing until it is true. Callable
    // from any thread. Kept in state/list-proven, and read again when the Device is made. The app writes it with saveListAfterWriteProven
    // when the setup's bucket test ends, before any Device exists for the drive.
    void setListAfterWriteProven(bool proven);
    bool listAfterWriteAnswered() const { return listAnswered_.load(); }
    // A drive with no saved answer and a retention shorter than Forever (chosen, even while it waits its 7 days) gets its answer here, without
    // setup: the list-after-write part of the bucket test (buckettest.h probeListAfterWrite) runs once, on the drive's own store, and the result is
    // saved. A failed probe (a request that did not answer) saves nothing and is tried again after 1 minute, then 2, 4, and so on up to 6 hours.
    // With retention Forever, a policy that cannot be read, or an answer already saved, no request is made. runCleanup calls this first.
    Status probeListIfNeeded();
    // O4, "This computer is gone for good": writes retired/<id> for another computer, with the number of the last batch of its journal that
    // can be read now (the cleanup stops waiting for it, and for its stamp). BadArgument for this computer itself. Removes nothing.
    Status retireComputer(const DeviceId &other);
    const DeviceId &id() const { return id_; }
    // What this computer's snapshot says about a path next to what is on disk now, and which branch of trusted() decides
    // (for a failure report; changes nothing).
    std::string explainFile(const std::string &rel) const;
    // Every request this device has made to the store, and the bytes it has downloaded, since it was made.
    // The history queries (history.h) read these before and after to say what a query cost.
    // Forgets a request to stop that no pass or restore has answered (called by the runner after it has run a task).
    void clearPause() { pause_ = false; }
    bool pauseRequested() const { return pause_.load(); }
    void clearCurrentFile() { progress_.setCurrentFile(std::string()); }
    uint64_t storeRequestCount() const;
    uint64_t storeBytesDownloaded() const;
    ObjectStore &countedStore();
    const std::string &name() const { return name_; }
    TestHooks hooks;

    // Read-only news for a program that shows what the device is doing (the sync runner). Nothing here
    // changes what publish() or pull() do. The numbers may be read from any thread while a pass runs;
    // the callbacks are called on the thread that runs the pass, and must not call back into the device.
    //   publish(): the files stored so far (filesDone, bytesDone); the totals stay 0 because the scan
    //   finds and stores files in one walk, so the number to come is not known.
    //   pull(): the plan is known before the first fetch, so the totals are set then.
    //   Both: the path of the file being sent or fetched now (empty between files; in a pull, the first file of the plan
    //   not yet in place).
    struct Progress {
        std::atomic<int> phase{0};  // 0 no pass, 1 publish, 2 pull
        std::atomic<uint64_t> filesTotal{0}, filesDone{0}, bytesTotal{0}, bytesDone{0};
        std::string currentFile() const {
            std::lock_guard<std::mutex> lock(m_);
            return file_;
        }
        void setCurrentFile(const std::string &p) {
            std::lock_guard<std::mutex> lock(m_);
            file_ = p;
        }
    private:
        mutable std::mutex m_;
        std::string file_;
    };
    enum class Note { Added, Changed, Deleted };
    struct Observer {
        // publish(): a file's change is in a journal batch written to the bucket.
        std::function<void(const std::string &path, Note kind)> published;
        // publish(): what the walk of the folder found at `path` when it looked (kind Missing: the drive's copy has no file or
        // folder there now). Called for every file and folder the walk reads, before it decides anything about it; not for the
        // names left out. Even a pass that fails or is paused reports what it saw.
        std::function<void(const std::string &path, const FileFacts &facts)> walked;
        // pull(): a file was put in place (Added or Changed) or removed from the folder (Deleted).
        // `byComputer` is the name of the computer that wrote the version ("" for a delete: a delete carries no
        // name); `copyOf` is the path this file is a conflict copy of ("" if it is not a copy). `size` and
        // `mtimeMs` are what the system says of the file just put in place (0 for a delete), so a caller can
        // tell later whether the file was touched again since.
        std::function<void(const std::string &path, Note kind, const std::string &byComputer, const std::string &copyOf,
                           uint64_t size, int64_t mtimeMs)> applied;
        // publish(): a file this computer could not show to be a person's latest edit was moved to a visible name beside its own
        // ("name (kept copy N).ext", `keptAs`): the drive's file takes the name, and the same bytes are journaled at the new one.
        // `becauseCutView`: the put was an edit of the drive's own file, and the copy was made only because a journal of another
        // computer is damaged (the drive's record may be cut); false: the drive's file at the name is not what the put was made from.
        std::function<void(const std::string &path, const std::string &keptAs, bool becauseCutView)> kept;
        // publish(): files held back (nothing published) because the drive could not be asked whether their old version is still
        // there, for at least 3 walks and 24 hours: "Some files are not backed up yet". `reason` is a plain sentence for the person.
        // Called when the set changes at the end of a walk; an empty list says it is over (the drive answered).
        std::function<void(const std::vector<std::string> &paths, const std::string &reason)> notBackedUp;
        // publish(): the files of this computer that wait for the person's choice, as of the walk that just ended; called whenever the
        // set changes (also with an empty list, when the last one is answered). They are files the drive deleted earlier, still held
        // here because this computer had lost its records, whose bytes the bucket no longer has. Nothing is published for them and they
        // stay where they are until deleteHere() or keepAsCopies() is called with them.
        std::function<void(const std::vector<std::string> &paths)> awaitingChoice;
    };
    Observer observer;
    // The person's choice for files that wait (see Observer::awaitingChoice). Call both only from the thread that runs the passes,
    // between passes. A path that is not waiting (answered already, or not found by a walk) is reported in `failed`, never skipped silently.
    struct ChoiceResult {
        std::vector<std::string> done;                            // the paths that were answered
        std::vector<std::pair<std::string, std::string>> failed;  // path and a sentence for the person: the file stays as it is
    };
    // "Delete Here": each waiting file is moved to the system's Trash or Recycle Bin by `trashFunction` (never deleted for good), if it
    // is still the bytes that were found (else it is the person's new file: left alone and decided again by the next walk). Nothing is
    // journaled: the drive deleted these already. A file that cannot be moved stays, and still waits.
    // A request to stop (requestPause) ends it between files: the paths after that are in neither list, and still wait.
    ChoiceResult deleteHere(const std::vector<std::string> &paths);
    // "Keep as Copies": each waiting file is made a kept copy ("name (kept copy N).ext") and journaled there by the next publish(), by
    // the rule that already makes kept copies (Observer::kept names each one). Returns how many paths were taken; call publish() after.
    size_t keepAsCopies(const std::vector<std::string> &paths);
    // Moves one file to the system's Trash or Recycle Bin and returns true, or returns false and leaves it. The app supplies it (Qt:
    // QFile::moveToTrash). Empty (the default): deleteHere() leaves every file and says it could not.
    std::function<bool(const std::filesystem::path &file)> trashFunction;
    // The paths that wait for the person's choice now (as of the last finished walk), sorted.
    std::vector<std::string> awaitingChoicePaths() const { return std::vector<std::string>(awaiting_.begin(), awaiting_.end()); }
    // The paths held back as "not backed up yet" (see Observer::notBackedUp) and why; empty while it has not gone on long enough.
    struct NotBackedUp {
        std::vector<std::string> paths;
        std::string reason;
    };
    NotBackedUp notBackedUpNow() const;
    const Progress &progress() const { return progress_; }
    // How many files the drive has, as of the batches this computer has read. Call it only from the thread
    // that runs the passes, between passes.
    uint64_t knownFileCount() { return drive_ ? currentState().files.size() : 0; }

    // ---- online-only files: the switch and the folder policy (docs/format.md, "The folder policy")
    // True once the feature has been started on this computer, and for good: the pin says 2, or state/policy is there (even damaged), or a
    // batch of this computer's own id (or of a retired one) that holds a Free record was read, or the reserved folder's index of its id is
    // in the data folder. No single lost file switches it off. While it is false nothing of the feature runs (the bytes of every file
    // are today's). Cheap, and the same from any thread that may read the device.
    bool oo() const;
    // oo() and state/policy is missing or fails its check: the computer does not know which folders it keeps. Nothing may be removed,
    // queued, or downloaded as "not kept" until setPolicy() writes it again; files that are on the disk keep syncing. Known after open().
    bool policyLost() const { return policyLost_; }
    // The policy this computer works by (keep everything when oo() is false or the policy is lost). Known after open().
    const FolderPolicy &folderPolicy() const { return policy_; }
    // The rule of a path under that policy (always Keep when oo() is false or the policy is lost: check policyLost() first).
    FolderRule folderRule(const std::string &path, bool isFolder = false) const { return policyLost_ ? FolderRule::Keep : policy_.ruleFor(path, isFolder); }
    // Writes the policy, then raises the pin to 2, in that order, and only then returns (a stop between the two leaves a policy with pin 1:
    // oo() is true by the policy, and the next open() raises the pin). Refused unless Options::folderChoice. Opens the device first if it
    // is not open. Call it from the thread that runs the passes, and call it before the first pull of a new computer (the setup question).
    Status setPolicy(const FolderPolicy &policy);
    // The drive's files that are online-only here (see OnlineFile), by path, those at or under `folder` ("" for all; no "/" at either end),
    // the first `limit` of them. Worked out from memory (the drive's state as read, the snapshot, the policy, the Leave Out list); nothing is
    // read from the disk or the bucket. Empty while oo() is false. With the policy lost it lists every drive file this computer has no record
    // of (none of them is brought here), and says so. Call it only from the thread that runs the passes, between passes (like knownFileCount).
    OnlineList onlineList(const std::string &folder = std::string(), size_t limit = kOnlineListDefaultLimit);
    // History's restore of a version over a name this computer has no record of and the drive has a file at (an online-only name): records the
    // placed file as the drive's head with a stamp of 0 and an unverified flag, so the next publish reads it and journals an edit based on that head
    // (equal bytes are adopted clean). Never freed (invariant 6). False, nothing recorded, when oo() is false, the name has a record, the drive has no
    // file or only a conflict copy there, or no file is on the disk. Saves the snapshot.
    bool adoptAsEdit(const std::string &path);
    // True if `path` is an online-only file of the drive here: a drive file, no record on this computer, not parked, not left out, its folder
    // off by the policy, and not this computer's own conflict copy. False while oo() is false and while the policy is lost (nothing is known
    // then). From memory, like onlineList(): the app asks it before share ("download it first"). Same thread rule as onlineList().
    bool isOnlineOnly(const std::string &path);
    // "Remove from the drive": a journal Delete for each listed online-only file, based on the version the person was shown (the caller passes
    // the versions it listed; a head that has changed since is skipped, not deleted). The Delete is an ordinary one: the version stays in
    // Deleted Files for the drive's retention (retention().effectiveDays is what the label shows). Before each, the head's pieces are asked
    // about (a file that could not be brought back is not removed). Written `changesPerBatch` at a time; `stop` is asked between batches and
    // the rest is NotReached. Refused (nothing written, the reason in `refused`) while the empty-folder hold stands, when the policy is lost,
    // and when oo() is false; allowed while the unsure marker stands (no file is read here). Call it from the thread that runs the passes.
    Result<DeleteOnlineSummary> deleteOnline(const std::vector<OnlineDelete> &files, const std::function<bool()> &stop = nullptr);
    // "Rename" of an off folder (design 4.8, C5, C6): the folder is not on this disk, so the program does it on the drive. `expected` is what the
    // person was shown under `from` (the listed versions). For each online-only file under `from` whose drive head is the listed version, one
    // batch journals a Delete of the old name (based on that version) and then a Put at the same place under `to` with the same recipe: no bytes
    // are read or uploaded, the pieces are in the bucket already (asked about first, as deleteOnline does). A file that is listed no longer,
    // whose head moved, that has another live version, whose new name the drive already has, or whose pieces are missing is skipped and reported.
    // The rule: first `to` gets an off rule (additive, so nothing downloads), then, if every file moved and nothing is left under `from` on the
    // drive, the rule at and below `from` goes (withRuleMoved); with skipped files the old rules stay (C5b). Refused, nothing written, while the
    // hold stands, when the policy is lost, when oo() is false, when a file under `from` has a record or a file on this computer (rename it on
    // the disk: the next publish follows the rename), when `to` is not a folder name, is under `from`, or when there are more files than half a
    // batch (kMoveOnlineMaxChanges). The Deletes are the person's (the caller tells check 1). Allowed under the unsure marker. Call it from the
    // thread that runs the passes.
    Result<MoveOnlineResult> moveOnline(const std::string &from, const std::string &to, const std::vector<OnlineDelete> &expected);

    // The empty-folder guard. Call these only from the thread that runs the passes, between passes.
    // True from the walk that finds no file where the snapshot records files a Delete All would delete, until a recorded file is back
    // (it looks like the recorded one), a Delete All would delete nothing, or the person's Delete All is carried out. While it is
    // true no publish journals a Delete, and no pull or restore writes into the folder; a publish still puts the person's new files
    // and new versions.
    bool held() const { return held_; }
    // Looks at the folder now (nothing is changed on disk or in the snapshot): true if it holds no file anywhere under it and
    // files a Delete All would delete are recorded; `wouldDelete` says how many. A listing that fails is not "empty": false.
    // Starts the hold when it is true, and ends it when a recorded file is back or nothing is left to delete (it may read the drive,
    // at most once in a poll interval).
    bool emptyNow(uint64_t &wouldDelete);
    // The person chose Delete All having been shown `shown` files, on the notice of the hold `holdId` (0: the hold that is on now).
    // One durable record (state/delete-all), bound to that hold: it is used by the publish that journals the Deletes, and by no
    // other; a click on a hold that is over (or another one) leaves nothing behind.
    Status recordDeleteAll(uint64_t shown, uint64_t holdId = 0);
    bool deleteAllRecorded() const;
    // Which hold is on (0: none); a new hold has a new number, so an answer to an earlier one is no answer to it.
    uint64_t holdId() const { return held_ ? holdId_ : 0; }
    // The hold began right after a restore that was stopped or cancelled before it finished (state/hold-restore): the notice says so.
    bool holdAfterStoppedRestore() const { return held_ && holdStoppedRestore_; }

private:
    friend class ExportRun;  // export.h: reads the drive's files out to a folder (only reads the bucket)
    friend struct DevicePinAccess;  // tests: raisePinTo, the pin and oo() as the device holds them
    friend struct DeviceFoldAccess;  // tests: fold(), the snapshot's entries
    friend struct DeviceStaleAccess;  // tests: the snapshot's entries and their unverified flag
    friend struct DevicePutAccess;    // tests: the snapshot's entries, the doubt marker
    friend struct DeviceEmptyAccess;  // tests: the snapshot's entries
    friend struct DeviceHydrateAccess;  // tests: the snapshot's entries
    friend struct DeviceMoveAccess;  // tests: park a name
    friend struct DeviceAdoptAccess;  // tests: the snapshot's entries, whether one is unverified
    friend struct DeviceLostEntryAccess;  // tests: lose one snapshot entry in memory
    friend struct DeviceIndexAccess;  // tests: the snapshot's entries, the sweep queue, L0
    friend struct DeviceUnsureAccess;  // tests: the snapshot's entries, the sweep queue, a saved snapshot
    friend struct DeviceReaderAccess;  // tests: the readers that trust History (forgetMissingPacks, piecesInAnnouncedPacks), the index, the snapshot
    friend class History;  // history.h: asks about old versions and brings them back (reads and writes only what pull() may)
    void beginProgress(int phase) {
        progress_.filesTotal = progress_.filesDone = progress_.bytesTotal = progress_.bytesDone = 0;
        progress_.phase = phase;
        progress_.setCurrentFile(std::string());
    }
    Progress progress_;
    struct Entry {
        int64_t mtimeMs = 0;
        bool executable = false;
        // What the system said when this entry was made, and when. Size and
        // modification time alone can be kept by an edit (touch -r, a restore
        // from a backup, a same-size save within one clock tick), so a file is
        // taken to be unchanged only if these agree too (see trusted()). An
        // entry from an older snapshot has recordedAtMs 0: never trusted once.
        int64_t changeNs = 0;
        uint64_t inode = 0;
        int64_t recordedAtMs = 0;
        VersionId version;
        // For an entry whose `version` is this computer's own put: the base that put was journaled with (none if it
        // had none), and whether it is recorded at all (a snapshot from before this was kept says nothing).
        // An entry taken from another computer's version has neither.
        VersionId base;
        bool baseRecorded = false;
        Recipe recipe;
        bool conflictCopy = false;  // a copy of `version`; unchanged, it is never journaled
        // Made by replaying the journal (or rewritten by retireIdentity), not by looking at a file: nobody has seen this
        // file on the disk since. A gone unverified entry is erased, never deleted. Cleared by stamp() and by the scan's
        // trusted skip; saved as bit 4 of the snapshot's flags word.
        bool unverified = false;
    };
    struct Snapshot {
        uint64_t lastSequence = 0;  // the last journal batch of this device that it includes
        uint64_t lamport = 0;
        std::map<std::string, Entry> files;
        std::set<std::string> folders;  // empty folders that have a record in the journal
        // The records above that no scan has seen the folder for since they were made from the journal (a replay) or flagged by
        // a pull's removal: a subset of `folders`. A gone unverified record is never journaled as a deletion; it stays until the
        // folder is seen (the pull puts it back). Saved after everything else, only when not empty.
        std::set<std::string> unverifiedFolders;
        void addFolder(const std::string &f, bool unverified) {
            folders.insert(f);
            if (unverified) unverifiedFolders.insert(f);
            else unverifiedFolders.erase(f);
        }
        void dropFolder(const std::string &f) {
            folders.erase(f);
            unverifiedFolders.erase(f);
        }
        // Folders this device knows are part of the drive, so that a pull may
        // remove one that has gone from the drive and is empty. A folder this
        // device never heard of (the user's own new one) is never removed.
        std::set<std::string> dirs;
        // Entries of files whose names this computer leaves out, set aside by forgetLeftOut(). Nothing consults them
        // while the name is left out; when it stops being left out the entry returns to `files`.
        std::map<std::string, Entry> parked;
    };
    class Counted;

    const DriveCrypto *crypto() const { return options_.crypto ? options_.crypto->crypto() : nullptr; }
    // The downgrade guard: see open().
    Status checkPin();
    Status raisePinTo(int version);  // raises the pin (never lowers it); keeps pinVersion_ right
    // F1: if oo() and the pin says 1, raise it to 2; then (re)read state/policy.
    Status settleOo();
    void loadPolicy();
    // The signals of oo() that are files: 1 one is there (even unreadable), 0 none, -1 the system would not say about one and none is
    // there. -1 is never taken for "there" (it would raise the pin for good) nor for "not there": open() refuses.
    int ooProbe() const;
    // A batch just read from a journal: if it is a version 4 batch of this computer's id or of a retired one, the feature was used here.
    void noteFreed(const Batch &b);
    Status loadIdentity();
    // Design 8.1: a Free the journal lost shows in the reserved folder's index (a path whose newest line says freed or removed, no file, an entry):
    // the entry is erased (no Delete) and the path queued for flushSweepFree(). Only with oo().
    Status reconcileIndex();
    // Writes the queued paths as Free records in batches of this computer's own id (so a second rewind replays them), folds them, and saves
    // the snapshot. Nothing is written while a hold is on, or when the queue is empty.
    Status flushSweepFree();
    Status saveIdentity(const DeviceId &id);
    std::set<std::string> retiredIds() const;
    Status retireIdentity(const std::string &damagedKey);
    void loadSnapshot();
    Status saveSnapshot();
    static void fold(Snapshot &s, const Batch &b, bool replay = false);
    int64_t clockMs() const;
    // The keeper of a restore's or export's hold (hold.h), or null while cleanup is not in play on this drive (gcSeen_ false): then no hold
    // is written and no request is made.
    std::unique_ptr<HoldKeeper> makeHold();
    static void stamp(Entry &e, const FileFacts &f, int64_t atMs);
    // True if the facts of a file agree with the entry and are not racy: the
    // file was last modified well before the entry was made, and its change
    // time and identity are the same.
    static bool trusted(const Entry &e, const FileFacts &f);
    // "trusted", or the first reason it is not.
    static const char *trustReason(const Entry &e, const FileFacts &f);
    // True if the file on disk is exactly what the entry says: size, time, and
    // flag agree and, when the facts are not trusted, a fresh cut of the file
    // gives the recorded recipe. `rechecked` is counted up if the file was read.
    bool unchangedOnDisk(const std::filesystem::path &file, const FileFacts &f, const Entry &e, uint64_t *rechecked = nullptr) const;
    // Drops from the snapshot every entry (file, folder, known folder) whose name, or a folder's name above it, is on the list, once
    // for each list: this computer stops looking at them. Nothing is journaled, deleted, or moved; the drive keeps its copy.
    void forgetLeftOut(const LeaveOutList &list);
    Status publishInner(PublishSummary &sum, const std::set<std::string> &leaveOut);
    // The empty-folder guard's parts. firstFile: 1 a file is under the folder (`found` is the first), 0 none, -1 a listing failed.
    // A subfolder that cannot be listed (a root-owned lost+found) is no evidence of files and no unknown: its name goes to `unlistable`
    // (when given), and the files recorded under it are never counted as gone. The folder itself that cannot be listed is -1.
    int firstFile(std::string &found, std::vector<std::string> *unlistable = nullptr);
    // 1: a path the snapshot records is a file now; 0: none is; -1: not known (a listing failed).
    // (A recorded path counts only if the file there looks like the recorded one: see looksRecorded.)
    int recordedPresent(std::vector<std::string> *unlistable = nullptr);
    bool looksRecorded(const std::string &path, const Entry &e, const FileFacts &f);
    enum class GoneFate { Agrees, Stale, Journal };
    GoneFate goneFate(const std::string &path, const State &drive) const;
    uint64_t wouldDeleteCount(const State &drive, const std::set<std::string> &leaveOut, const std::vector<std::string> &unlistable = {}) const;
    struct DeleteAllRecord {
        bool present = false;
        uint64_t hold = 0;  // the hold it answers
        uint64_t shown = 0;
        int64_t atMs = 0;
        uint32_t kept = 0;  // walks in a row that could not carry it out (a listing broke off) and kept it
    };
    DeleteAllRecord readDeleteAll() const;
    void dropDeleteAll();
    void keepDeleteAll(const DeleteAllRecord &r);  // writes it again with one more kept walk
    // A kept click covers only the files it was shown: those of the hold's frozen record, with the bytes they had then, and no more
    // than were shown, and not after a day.
    bool clickCovers(const DeleteAllRecord &r, const State &drive, const std::set<std::string> &leaveOut, const std::vector<std::string> &unlistable) const;
    // A restore that removes files writes down which (state/own-removal) before it removes the first, and again, finished, when it
    // has ended; only a finished record lets out Deletes, and only for the paths it lists, and only while the folder holds no file.
    struct OwnRemoval {
        bool present = false;
        bool finished = false;
        int64_t atMs = 0;
        uint32_t kept = 0;  // walks in a row that could not account for a listed path (a listing broke off) and kept the record
        std::vector<std::string> paths;
    };
    OwnRemoval readOwnRemoval() const;
    void dropOwnRemoval();
    void keepOwnRemoval(const OwnRemoval &r);  // writes it again with one more kept walk
    // The listed paths of a finished record that are not files now (those are the ones whose Deletes it lets out).
    std::set<std::string> ownRemovedPaths();
    // True when every Delete a Delete All would let out is one of `own`'s paths.
    bool ownCovers(const std::set<std::string> &own, const State &drive, const std::set<std::string> &leaveOut, const std::vector<std::string> &unlistable) const;
    Status beginHold(uint64_t files);
    void endHold();
    Status refreshHeld();  // reads the drive for the count a held look shows: at most once in a poll interval, and once for a new hold
    void loadHold();
    Status recordOwnRemoval(const std::vector<std::string> &paths);  // History: a restore that removes files (see device.cpp)
    void finishOwnRemoval(const std::vector<std::string> &paths);
    static Bytes encodeSnapshot(const Snapshot &s, bool old);
    static bool decodeSnapshot(const Bytes &raw, Snapshot &out);
    Status writeSnapshotBytes(const Bytes &o) const;
    Status verifyInner(VerifySummary &sum);
    // The newest checkpoint against this computer's own folded state (read from the journals in full).
    Status verifyCheckpoint(VerifySummary &sum);
    void loadBadList();
    void saveBadList();
    Status pullInner(PullSummary &sum);
    // Reads the batches of every device not read yet into the DriveState.
    // The DriveState lives in memory and is rebuilt from the whole journals
    // at open(), so the sequences read so far need no file of their own: one
    // saved without the state it belongs to could only make a restart skip
    // batches. (A saved state is a later step, for very large drives.)
    // `findNew`: list the journal folders first and take in the computers not known yet (they are read from
    // sequence 1). `ownToo`: read this computer's own journal as well (at open; afterward its batches are
    // added as they are written).
    void writeStampAtOpen();
    Status refresh(bool findNew, bool ownToo, bool roster = true);
    Status refreshInner(bool findNew, bool ownToo, bool roster);
    // Design 7: the folder renames other computers made in what refreshInner read (refreshNew_) move this computer's rules. Writes the
    // policy only under oo() with the option on and the policy readable; a failure leaves refreshNew_ for the next refresh.
    Status followRenames(bool firstRead);
    // Design 7, own renames (see device.cpp): publishInner calls it after the gone lists are built and before anything is journaled.
    // The no-upload batch writer (S5d; S7d's putOnline uses it too): journals `changes` (Deletes with a base, Puts of a recipe the drive already holds,
    // in the order given) as ONE batch of this computer's own journal, so a power cut leaves all of it or none. Nothing is read from the disk or
    // uploaded; the caller has made sure the pieces are in the bucket, and a Put leaves no record here (its path has no file on the disk). Steps (as deleteOnline's batches): the batch is durable, then folded into the
    // snapshot and the drive state, the cache and the snapshot saved. `before`/`after` are test hooks (true: stop there, as if killed; the device is
    // then unusable until opened again). The caller calls readyForNoUploadWrite() first.
    // `durable` (when given) tells whether the batch is written, also when a later save failed and the status is an error.
    Status writeNoUploadBatch(std::vector<Change> changes, const std::function<bool()> &before, const std::function<bool()> &after, bool *durable = nullptr);
    // Reads the drive again (the heads the caller checks are current) and verifies this computer's own journal against its cache, as every writer of
    // its own batches must; on failure the device is closed (opened_ false) and the status says why.
    Status readyForNoUploadWrite();
    Status ownRenameRule(const std::vector<std::string> &goneFiles, const std::vector<Change> &puts, const std::set<std::string> &skippedNames,
                         const std::unordered_set<std::string> &dirs, const State &drive);
    // The policy file and the pin, in the first-use order; no check of the option (setPolicy checks it).
    Status writeFolderPolicy(const FolderPolicy &policy);
    void settleProbation(bool asked);
    void readRoster();  // never fails: the roster is a hint
    void joinRoster();
    const State &currentState();
    std::vector<std::string> damagedKeys() const;

    // ---- local state beside the snapshot (all of it rebuilt from the bucket if lost or damaged)
    // The journal cache: every batch this computer has read and checked, own and others', as files in
    // state/cache, each with a checksum. open() folds from it and then asks only for each computer's next batch.
    void loadCache();
    void saveCache();
    void dropCache();
    void noteUnsaved(const Batch &b);
    // The packs this computer has written and no batch of its own has announced yet (state/unannounced).
    void loadUnannounced();
    Status saveUnannounced();
    void forgetAnnounced(const Batch &b);
    // Cleanup guard, the writer's half (gcguard.h): the packs a put reused pieces from, kept in state/gc-pending until the batch is on the
    // bucket. Nothing is read, listed, or written unless gcSeen_: a policy shorter than Forever has been seen by this computer.
    void loadGcPending();
    Status saveGcPending();
    Status saveGcNeeded();
    void dropGcNeededIfIdle();
    std::set<Fingerprint> neededFromHeads() const;
    void noteRetention(const RetentionState &s);
    Status seePolicy();   // one read of policy/ (a LIST and the policy objects), noted for the guard
    Status ensurePolicyFresh();
    int64_t policyReadAwakeMs_ = -1;   // the suspend-inclusive clock (monoNowMs) at the last good read of policy/; -1: none yet
    int64_t policyReadMs_ = -1;   // the runner's clock at the last read; -1: open() read it, no time taken yet
    std::vector<PolicyEntry> policyEntries_;   // what the last read of policy/ showed (runCleanup's gate; no request)
    size_t policyUnreadable_ = 0;
    bool policyKnown_ = false;
    std::atomic<bool> listProven_{false};
    std::atomic<bool> listAnswered_{false};   // state/list-proven holds an answer (proven or not)
    int64_t listProbeAtMs_ = -1;              // monoNowMs() before which a failed probe is not tried again; -1: now
    int listProbeRetries_ = 0;
    bool cleanerProven_ = false;
    std::unique_ptr<Cleaner> cleaner_;
    std::unique_ptr<PackIndexCache> packCache_;
    int64_t cleanupAtMs_ = -1;                 // monoNowMs() at the last run of runCleanup; -1: none
    CleanupReport cleanupLast_;                // the last-run fields only
    bool cleanupLastLoaded_ = false;
    int cleanupRetries_ = 0;
    void loadCleanupLast();
    void saveCleanupLast();
    PackIndexCache *packCache();
    Status cleanupIdleFingerprint(Fingerprint &fp);
    bool cleanupIdleMarked(const Fingerprint &fp);
    void cleanupIdleMark(const Fingerprint &fp);
    uint64_t readIntentCounter() const;
    bool writeIntentCounter(uint64_t n);
    Status guardReused(FileStore &fstore, bool journals, bool &hit);
    Status settleGcPending(PublishSummary *sum);
    Status announceOwnPacks();
    struct GapState {
        int64_t svc = -1;          // the service's time at the last answer (-1: none)
        int64_t localMs = -1;      // this computer's monotonic time then (-1: never asked)
    };
    int64_t monoNowMs() const;
    Status gapCheck(GapState &gap, bool &trips);
    Status runGcGuard(bool &hit, const std::set<std::string> *only = nullptr);
    void guardNames(FileStore &fstore);
    Status checkUnannounced();
    void loadPackIndex();
    void savePackIndex();
    // Announced packs not read yet. `readPendingPack`: two requests; a missing or damaged pack is noted, not fatal.
    void noteAnnounced(const Batch &b);
    Status readPendingPack(const std::string &key);
    // Reads packs until every piece of the recipe is known, or nothing is left to read: first the packs the
    // version's own batch announced, then the others newest first.
    // `deferred` (when given): the announced packs of the version's batch are not read; they are put in it
    // instead, for restoreMany() to fetch whole and take the index from the same bytes, and the other packs
    // are not read either (what the batch's packs lack is looked for if the restore does not find it).
    // `whole` (with `deferred`): says of a pack whether the restore is sure to fetch it whole; only such packs
    // go to `deferred` (without it, every pack of the version's batch does), the others are read. A pack found
    // in the walk that is put in `deferred` ends the walk.
    // Several packs are read at once (as many as the fetches use), each by its own two requests.
    Status findPieces(const FileEntry &fe, std::set<std::string> *deferred = nullptr,
                      const std::function<bool(const std::string &)> *whole = nullptr);
    Status readPendingPacks(const std::vector<std::string> &keys);
    // ---- drive checkpoints
    // At a start with no journals of its own: the newest checkpoint that opens and agrees with the bucket's
    // journals is folded in (one list, one get, and one get for each computer it names to check it).
    void tryCheckpoint();
    // The names of the newest checkpoints, highest last (one list, at most a few pages); false if the list failed.
    bool listCheckpoints(std::vector<std::string> &names);
    // True when enough batches are folded since the newest known checkpoint, and long enough since this computer's last.
    uint64_t checkpointByteLimit() const;
    bool checkpointDue() const;
    void maybeWriteCheckpoint(uint64_t &written, uint64_t &tooLarge);
    bool collectSources(std::vector<CheckpointSource> &out) const;
    void loadCheckpointTime();
    // False in `same` if this computer's newest cached batch is not what the bucket holds under its key.
    Status verifyOwnJournal(bool &same);

    TransferPool *transferPool();
    // The pool, the number of fetches in flight, and the number of busy threads a pull uses.
    FileStore::RestoreOptions fetchSettings();
    TransferPool *cuttingPool();  // the pool as publish() uses it: fewer packs on their way when half the cores are few
    std::shared_ptr<TransferPool> pool_, cutPool_, fetchPool_;
    std::atomic<bool> pause_{false};
    FileStore::Wake pauseWake_;
    std::unique_ptr<Counted> store_;
    mutable std::mutex leaveOutM_;
    std::shared_ptr<const LeaveOutList> leaveOut_;
    uint64_t leaveOutApplied_ = 0;  // the stamp of the list whose names the snapshot has been cleared of
    std::filesystem::path folder_, state_;
    Options options_;
    DeviceId id_{};
    std::string name_;
    std::atomic<int> pinVersion_{0};      // the first line of the pin file as checkPin() or raisePinTo() left it (0: not read)
    std::atomic<bool> ooSeen_{false};     // a batch with Free records of this computer's own id or a retired one was read
    uint64_t l0_ = 0;                     // the sequence of this computer's own newest batch the snapshot had seen when it was loaded (0: none or lost)
    bool identityMinted_ = false;         // the last loadIdentity() made a new id because state/device was missing
    std::set<std::string> sweepFree_;     // paths whose entry the index reconcile or the unsure sweep erased, and no Free batch says so yet
    // The unsure marker (state/unsure, design 8): between a retire that lost a part of this computer's own journal and the walks that follow it.
    enum class UnsureMark { None, First, Pending };
    UnsureMark unsureMark_ = UnsureMark::None;
    std::set<std::string> unsurePaths_;   // Pending: the prefixes a walk could not read
    void loadUnsureMark();
    Status writeUnsureMark(UnsureMark m, const std::set<std::string> &paths);
    bool unsureActive() const { return unsureMark_ != UnsureMark::None && oo(); }
    bool unsureCovers(const std::string &path) const;
    Status advanceUnsureMark(const std::vector<std::string> &blocked);
    Status gapTest();
    // Entries the sweep took out of snap_ and whose Free batch is not written yet: a saved snapshot still holds them (a stop before the batch must
    // find them again), and the batch's write drops them.
    std::map<std::string, Entry> sweptEntries_;
    std::map<std::string, Entry>::iterator sweepEntry(std::map<std::string, Entry>::iterator it);
    void sweepEntry(const std::string &path);
    std::vector<DeviceId> indexIds(const std::set<std::string> &retired) const;
    std::set<std::string> freedIndexPaths();   // paths whose newest index line is F, M, or D (this computer's id first, then the retired ones)
    std::set<std::string> unsureFreed();       // of those: with an entry, and covered by the unsure marker
    void sweepUnsureFreed(const std::set<std::string> &leaveOut, const std::set<std::string> &own);
    mutable size_t retiredReads_ = 0;          // tests: how many times state/retired was read
    std::atomic<bool> ooSettle_{false};   // ooSeen_ was set and settleOo() has not run since
    mutable std::atomic<bool> ooLatched_{false};  // oo() was true once
    mutable std::atomic<bool> ooAbsent_{false};   // the last look at the files of oo() found none (cleared by open(), a new identity, a retired id)
    FolderPolicy policy_;
    bool policyLost_ = false;
    PieceIndex index_;
    Snapshot snap_;
    bool pieceIndexLoaded_ = false;
    bool opened_ = false;
    bool dirty_ = false;  // the snapshot differs from the one on disk
    // The records the snapshot on the disk holds flagged unverified (as the last successful save wrote it). A pull that finds
    // every record it is about to flag here already has them flagged on the disk and does not save again.
    mutable std::set<std::string> savedUnverifiedFiles_, savedUnverifiedFolders_;
    std::unique_ptr<JournalWriter> writer_;
    std::unique_ptr<DriveState> drive_;
    std::map<DeviceId, uint64_t> readSeq_;  // the last batch read of each device
    ProbeMemory probeMemory_;      // what a 403 on a missing batch means in this bucket
    uint64_t batchesReadOfOthers_ = 0;  // running counts, for poll()
    // Other computers' batches refreshInner added to drive_ and followRenames has not looked at yet (device, sequence); not filled by the cache replay.
    std::vector<std::pair<DeviceId, uint64_t>> refreshNew_;
    std::set<DeviceId> firstReadOf_;  // open(): computers whose batches the cache lacked; the first refresh pairs nothing for them
    bool heldBeyondRename(const RenamePair &p, const State &state);
    bool readingFirst_ = false;  // the drive was empty when the refresh that has not yet finished began: a first read pairs nothing
    uint64_t devicesFound_ = 0;
    uint64_t rosterNext_ = 1;        // the roster number to ask for next (roster.h)
    bool rosterHasSelf_ = false;
    bool rosterUnusable_ = false;    // this run: a write was refused for good (access refused) or the roster is too long; the list alone finds computers
    bool rosterJoinTried_ = false;   // this publish: the join write failed for a temporary reason; the next publish tries again
    bool rosterJoinGaveUp_ = false;  // this run: the join could not finish; it is not tried again
    uint32_t rosterFailStreak_ = 0;  // polls in a row that the entry at rosterNext_ could not be read
    std::map<DeviceId, uint32_t> probation_;  // computers only the roster names: asks left for their journal     // this computer's own entry has been read or written
    bool pollFound_ = false;       // a poll found something that no pull has applied yet
    std::map<DeviceId, std::string> damaged_;  // each device's damaged journal object, if the last read met one
    // The journal cache, in memory: batches read and not written to a cache file yet (encoded plain), what the
    // files hold of each computer, and the own batch the cache ended with (checked once against the bucket).
    std::map<DeviceId, std::vector<std::pair<uint64_t, Bytes>>> unsaved_;
    std::map<DeviceId, uint64_t> cachedLast_;
    std::map<DeviceId, int> cacheSegments_;
    Bytes metaOnDisk_;
    bool unannouncedDirty_ = false;
    uint64_t ownCachedSeq_ = 0;
    Bytes ownCachedBytes_;
    bool ownVerified_ = false;
    // ---- evidence against a stale put (docs/design.md, "Publishing only what a person wrote")
    // What a pull wrote down, durably, before it renamed the files of a group into place: the next start finds the files it
    // placed that no saved snapshot knows. Kept until a snapshot save that holds the entries has succeeded.
    struct Placed { std::string path; VersionId version; uint64_t size = 0; int64_t mtimeMs = 0; uint64_t inode = 0; bool executable = false; };
    mutable std::vector<Placed> placing_;
    mutable bool placingOpen_ = false;  // a group has written its record and not yet made its entries: a save does not cover it
    Status writePlacing();
    Status applyPlacing();
    // Design 9, the H half: a live H line of the reserved folder's index (own and retired ids) whose path has no entry and holds a file with the line's
    // facts (size, mtimeMs), and whose version V the drive's history knows, gets its entry at V (unverified), so that a rewound state folder (no
    // `placing`) loses no placed file to the scan; a line whose file lacks the facts is dropped. Every line it looked at then gets a C line. Only with oo().
    Status reconcileHydrated();
    std::set<std::string> hydrateWant_;  // the explicit set of hydrate() while its pull runs
    bool snapshotLost_ = false;  // loadSnapshot found no usable snapshot
    bool held_ = false;          // see held()
    uint64_t holdId_ = 0;        // which hold: random, new for each (state/hold)
    uint64_t heldFiles_ = 0;     // what the last look at the hold counted
    int64_t heldSinceMs_ = 0;    // when the hold began (a Delete All recorded before that is not the person's answer to this one)
    // The snapshot's files as they were when the hold began (state/hold-snapshot, read when the device is made): what "a recorded
    // file is back" is judged against, so that a file the program put while held is never taken for one that was recorded.
    std::map<std::string, Entry> frozen_;
    bool frozenKnown_ = false;
    bool stoppedRestore_ = false;      // a restore's unfinished record was found and dropped since the last hold or pass that ended
    bool holdStoppedRestore_ = false;  // the hold that is on began after one
    // Paths whose look-alike was read and was not the recorded file, with what the system said of that file then (size, modification
    // time, change time, identity): it is not read again until one of those changes.
    std::map<std::string, std::array<int64_t, 4>> notBack_;
    int64_t heldReadMs_ = 0;     // when the drive was last read for the notice's count (a held look reads it about as often as a poll)
    // The paths whose records say nothing about the files on the disk (no snapshot, a retired identity, a damaged record of
    // a pull): decided from the drive, not from dates. `doubtDone_`: paths this program has itself put or pulled since.
    bool doubtOn_ = false, doubtAll_ = false;
    std::set<std::string> doubtSet_, doubtDone_;  // doubtSet_: files, and folders ending in '/' (when not all)
    bool doubtSnapSeen_ = false;                  // the doubt file said a snapshot was on disk when it was written (see loadDoubt)
    std::string doubtOnDisk_;                     // the text of the doubt file as written ("" none)
    void loadDoubt();
    Status flushDoubt();
    Status setDoubtAll();
    bool doubtful(const std::string &path) const;
    void doubtSettled(const std::string &path);
    // Files held for want of an answer: since when (ms) and over how many finished walks (kept in the doubt file), what was last
    // told to Observer::notBackedUp.
    int64_t unsureSinceMs_ = 0;
    uint64_t unsureWalks_ = 0;
    std::set<std::string> unsureReported_;
    void finishUnsureReport(const std::set<std::string> &unsure);
    // A file the drive deleted, held here by a computer that lost its records, waiting for the person's choice.
    struct AwaitInfo {
        Recipe recipe;
        uint64_t size = 0;
        int64_t mtimeMs = 0;
    };
    std::set<std::string> awaiting_;  // waiting for the person's choice, as of the last finished walk
    std::map<std::string, AwaitInfo> awaitInfo_;
    std::set<std::string> awaitReported_;  // what Observer::awaitingChoice was last told
    std::set<std::string> keepChosen_;     // the person chose "keep as copies": the next walk makes the copies
    size_t doubtLimit() const { return options_.doubtMax ? options_.doubtMax : size_t(5000); }
    bool forgetMissingPacks(const Recipe &recipe);
    int piecesInAnnouncedPacks(const Recipe &recipe, PackAsk &there);
    // R7: is this pack one a decision that trusts old History may count on? 1 yes, 0 gone from the bucket, 2 held by a cleaner (named by a
    // live intent or in trash/, or an intent cannot be read; only once a policy shorter than Forever has been seen), -1 the bucket could not
    // say. Callers trust only 1; only 0 may be written down as lost. Asked once per pack in `ask` (answers expire after kPackAskMaxAge).
    int packThere(const std::string &packKey, PackAsk &ask);
    void finishChoiceReport(std::set<std::string> awaiting, std::map<std::string, AwaitInfo> info, const std::set<std::string> &stillPending);
    static std::string notBackedUpReason();
    // History: a person's own restore of `path` is about to be put in place: settled, and written down durably first. False if
    // that could not be done (the restore must then change nothing).
    bool personActed(const std::string &path);
    bool cacheSuspect_ = false;     // the next open() reads everything from the bucket
    bool dropSnapshot_ = false;     // ... and starts the snapshot over
    bool ownDiverged_ = false;      // publish() found its journal and its cache disagree
    bool killed_ = false;           // a test stopped the run as if it were killed: nothing more is saved
    uint64_t cacheDamaged_ = 0;
    std::vector<std::pair<std::string, VersionId>> keepCandidates_;
    std::vector<Fingerprint> unannounced_;
    std::set<std::string> gcPending_;  // pack keys
    // The pieces a put reused from packs it wrote into gcPending_ (state/gc-needed, written before the batch that names them): what the
    // after-check must keep readable. gcNeededAll_: the record is missing or damaged while a pack is pending, so every piece counts.
    std::set<Fingerprint> gcNeeded_;
    bool gcNeededAll_ = false;
    bool gcNeededDirty_ = false, gcPendingDirty_ = false;   // a save failed (or the record is to be written): the next walk saves before any batch
    bool gcSeen_ = false;
    std::atomic<uint64_t> holdSerial_{0};   // the number of the next object of a hold (hold.h)
    std::vector<std::string> pendingPacks_;
    std::set<std::string> pendingSet_;
    PollSchedule schedule_{0};
    State state_cache_;
    bool stateStale_ = true;  // only markDriveChanged() sets it
    std::atomic<uint64_t> driveGeneration_{0};
    bool addToDrive(Batch b);  // the one way a batch enters drive_
    void resetDrive();         // the one way drive_ is replaced
    void markDriveChanged();
    uint64_t tmpCounter_ = 0;
    // Files the user changed that a pull moved aside and could not put back (another program holds the name): path to the hidden
    // name the file waits under. A pull puts them back first; until then publish treats none of them as deleted.
    std::map<std::string, std::filesystem::path> parked_;
    OpenReport openReport_;
    uint64_t checkpointKnownTotal_ = 0;   // the total of the newest checkpoint this computer loaded, wrote, or saw listed
    int64_t checkpointLastWriteMs_ = 0;
    bool checkpointEverWrote_ = false;
    bool checkpointTimeLoaded_ = false;
    bool checkpointUsed_ = false;
    std::string checkpointUsedKey_;
    uint64_t checkpointBatchesLoaded_ = 0, checkpointsRejected_ = 0;
};

}  // namespace jd
