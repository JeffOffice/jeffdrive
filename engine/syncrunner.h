// The sync runner: keeps one folder in sync with the drive, continuously, on one thread of its own.
// It owns a Device, a FolderWatcher, and a PollSchedule. A change in the folder is published after the
// changed files have been still for a settle time; the bucket is asked "anything new?" when the schedule
// says so, and a pull follows a poll that found something. What it is doing is readable at any time from
// any thread (status()) and is also delivered through one callback.
//
// Threads: start() makes the runner's thread; everything the Device does happens on it. status(), pause(),
// resume(), stop(), networkBack(), and recheck() may be called from any thread. The status callback is
// called ON THE RUNNER'S THREAD (never with a lock held), so it must be quick; it may call status(), pause(),
// resume(), and stop() (which, called from the runner's own thread, only asks: see stop()). It is called when the state, the problems, or the recent
// changes change, and while a pass runs after each file (not more often than every 250 ms).
#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "device.h"
#include "pollschedule.h"
#include "watcher.h"

namespace jd {

// Restoring: a restore (or any other task from runExclusive) is running on the runner's thread; currentFile names its file.
enum class RunState { Starting, UpToDate, Syncing, Paused, NotConnected, NeedsAttention, Restoring };

// How a task given to runTask() ended: Done (it returned), NotRun (the runner is not running or was stopped first), or
// Failed (it threw; the runner is unharmed and goes on syncing).
enum class TaskResult { Done, NotRun, Failed };

enum class ProblemKind {
    AccessDenied,         // the bucket refused the keys
    BucketUnreachable,    // no network, or the service did not answer (also what "offline" means)
    DiskFull,             // this computer's disk has no room for what must be written
    NameNotAllowedHere,   // a file or folder name this drive's rules (or this system) refuse: it is not synced
    FileInUse,            // changing constantly for 30 s: waits until it has been still (not a failure)
    FileLocked,           // another program holds the file (a sharing or lock violation) so it is not sent: tried again, not a failure
    FileLockedIncoming,   // another program holds the file, so a change from the drive is not put there yet: tried again on a timer, not a failure
    FileNoPermission,     // this user may not read the file
    BucketGone,           // the service says the bucket does not exist
    StorageFull,          // the service says the account's storage is full (quota)
    FolderMissing,        // the drive's folder itself is gone (deleted, moved, unmounted): nothing is synced until it is back
    FolderEmpty,          // the folder is there and holds no file, but files were recorded at the last sync (count: how many a Delete All would delete): nothing is deleted, pulled, or restored until files known from the last sync are back or the person chooses Delete All
    DamagedPiece,         // a piece or journal in the bucket failed its check
    NameClash,            // the drive's file is not here: this disk holds another spelling of its name (path: wanted; otherPath: held; count: all such files)
    ConflictKept,         // both versions of a file were kept (information): path and otherPath
    KeptCopy,             // a file this computer held that the drive had never seen was moved to "name (kept copy N)" (information): path is the copy, otherPath the name it had, count all such copies
    DriveTooNew,          // the drive was set up by a newer JeffDrive: nothing is tried again until this program is started again
    Other,                // anything else; `message` is the engine's own
};

struct Problem {
    ProblemKind kind = ProblemKind::Other;
    std::string path;       // the file, if the problem is about one (for ConflictKept: the conflict copy)
    std::string otherPath;  // ConflictKept: the other version's path
    std::string message;    // the engine's words where it has them; for the log, not for the window
    uint64_t count = 0;     // files this problem stands for when the list names only some of them (0: not counted)
    bool operator==(const Problem &o) const {
        return kind == o.kind && path == o.path && otherPath == o.otherPath && message == o.message && count == o.count;
    }
};

struct RecentChange {
    enum Kind { Added, Changed, Deleted };
    std::string path;
    Kind kind = Changed;
    bool here = true;          // this computer made the change; false: another computer did
    std::string byComputer;    // that computer's name when known (empty for a delete made elsewhere: the journal
                               // does not carry one in the state this computer reads)
    int64_t atMs = 0;          // the runner's clock
};

struct RunnerStatus {
    RunState state = RunState::Starting;
    uint64_t filesKnown = 0;    // files the drive has, as last read
    // The pass now running (0 and false when none). A pull knows its plan before it starts; a publish finds and
    // stores files in one walk, so its numbers are an estimate from what the watcher reported (leftIsEstimate).
    uint64_t filesLeft = 0, bytesLeft = 0;
    bool leftIsEstimate = false;
    // The file being sent or fetched now (relative path; empty between files and when no pass runs).
    std::string currentFile;
    // The pass now running sends (a publish), or has just ended and its pull follows at once (see bridging_); false: it fetches,
    // or nothing runs.
    bool uploading = false;
    // Seconds left in this pass, smoothed; -1 until 3 s of data have been seen.
    double secondsLeft = -1;
    std::vector<RecentChange> recent;  // newest first, at most 10
    std::vector<Problem> problems;
    bool pausedByUser = false;
    int64_t pausedUntilMs = 0;  // 0: until resume()
    bool heldByApp = false;     // the "may I sync now?" answer is no
    bool scanningWatcher = false;      // changes are noticed by scanning every 30 s, not at once
    bool ranOutOfWatches = false;      // ... because the system had no more watches to give
    int64_t retryAtMs = 0;      // when the next try is made after a failure (0: none)
    // Counters, for tests and the log.
    uint64_t publishPasses = 0, pullPasses = 0, pollPasses = 0;
    // The last hydrate request (SyncRunner::hydrate) that ran: how many of its files were put in place, and why it did nothing (empty: it ran).
    uint64_t hydratePasses = 0, hydrated = 0;
    std::string hydrateRefused;
    // Moves up whenever what the drive's history lists may have changed (the device's driveGeneration()); a pass that
    // reads nothing new does not move it, and a restart does not reset it.
    uint64_t driveGeneration = 0;
};

// What the file manager marks need, copied from the runner in one look (SyncRunner::markSnapshot). Paths are relative to the drive's folder
// with `/`; "" is the folder itself. A path that is in none of the lists is in sync, but only once firstScanDone and nothing runs.
struct MarkSnapshot {
    bool firstScanDone = false;   // a full publish and pull has finished once; before that nothing may be called "in sync"
    bool passRunning = false;     // a pass is running (or one has just ended and its pull follows): files it has not reached are not in a list
    bool truncated = false;       // more paths were changed than `maxPaths`: `syncing` holds only the first ones, so some paths are missing
    uint64_t pullPasses = 0;      // moves when a pull ends (a folder may have come from another computer)
    std::vector<std::string> syncing;    // changed here and not published yet (a folder-level entry names a folder), and the file in flight
    std::vector<std::string> waiting;    // FileInUse: changing constantly, waits until still
    std::vector<std::string> attention;  // ConflictKept: the copy and the file that took the name
    std::vector<std::string> problem;    // every other problem that names a path
};

// The clock the runner sleeps by. The real one is the default; a test gives its own so that an hour passes in
// a moment.
class RunnerClock {
public:
    virtual ~RunnerClock() = default;
    virtual int64_t nowMs() = 0;
    // Returns when the clock reaches `deadlineMs`, or the watcher has something, or kick() was called, or
    // earlier for no reason (the caller looks at everything again).
    virtual void waitUntil(int64_t deadlineMs, FolderWatcher &watcher) = 0;
    virtual void kick(FolderWatcher &watcher) = 0;  // any thread
};
std::shared_ptr<RunnerClock> realRunnerClock();

struct RunnerOptions {
    std::filesystem::path folder;       // the drive's folder (for the watcher; the device has its own copy)
    std::filesystem::path stateFolder;  // the device's state folder
    std::unique_ptr<FolderWatcher> watcher;  // null: makeFolderWatcher()
    std::shared_ptr<RunnerClock> clock;      // null: the real one
    int64_t settleMs = 1000;                 // changed files must have been still this long
    int64_t busyLimitMs = 30000;             // changing this long without a rest: "in use"
    int64_t backoffStartMs = 5000;           // after a failure, doubling
    int64_t backoffMaxMs = 5 * 60 * 1000;
    int64_t heldRecheckMs = 30000;           // how often "may I sync now?" is asked again while it says no
    int64_t emptyLookMs = 5000;              // how often an empty folder (FolderEmpty) is looked at again: a new mount may hide the old watch
    int64_t emptyLookMaxMs = 60000;          // ... doubling to this while nothing changes (a look reads every recorded file); a change in the folder, a click, the network, or the folder coming back starts over
    std::function<void(const RunnerStatus &)> onStatus;
    // Tests only: called on the runner's thread each time the walk for names the drive refuses has looked at
    // another few entries (and so may be asked to stop).
    std::function<void()> onBadNameStep;
};

// Smooths a rate and says how long what is left will take. Pure: given the time and the amount done so far.
class EtaEstimator {
public:
    void reset() { started_ = false; rate_ = 0; }
    // `done` counts up through one pass.
    void add(int64_t nowMs, double done);
    // Seconds to do `left` more; -1 until 3 s of data and a measured rate.
    double secondsLeft(double left) const;

private:
    bool started_ = false;
    int64_t t0_ = 0, lastT_ = 0;
    double lastDone_ = 0, rate_ = 0;  // per second
};

class SyncRunner {
public:
    SyncRunner(std::unique_ptr<Device> device, RunnerOptions options);
    ~SyncRunner();  // stops
    SyncRunner(const SyncRunner &) = delete;
    SyncRunner &operator=(const SyncRunner &) = delete;

    void start();
    // Asks whatever the device is doing (a poll, a publish, a pull) to stop at its next safe point
    // (Device::requestPause: nothing finished is lost), and returns when the thread has ended. May be started
    // again. Safe to call twice and from any thread at once: every caller returns after the thread has ended.
    // Called from the runner's own thread (the status callback), it only asks and returns at once, without
    // joining: the thread ends by itself, and the next stop() from another thread (or the destructor) joins it;
    // start() does nothing until then. Takes a lock (requestPause does): never from a signal handler.
    void stop();
    // Syncing stops at the next safe point and nothing new starts, until resume() or until `untilMs` on the
    // runner's clock (0: until resume).
    void pause(int64_t untilMs = 0);
    // Also tries again at once after a failure.
    void resume();
    // The person chose Delete All on the FolderEmpty notice that showed `shown` files. Acts only while that notice stands with that number
    // (a click on a notice that is gone does nothing). Any thread.
    void deleteAll(uint64_t shown);
    // Asks for the online-only files `paths` to be brought here (Device::hydrate), as a pass of the runner's own thread: after a publish or
    // pull that is running, never during one. Asks again for the same path are one. The outcome is in status() (hydratePasses, hydrated,
    // hydrateRefused: while the folder is held, or with the feature off, nothing is brought and the reason is there). Any thread.
    void hydrate(const std::vector<std::string> &paths);
    // The network came back (a hint from the app): try again at once after a failure.
    void networkBack();
    // Asks "may I sync now?" again now.
    void recheck();
    // The place for "may I sync now?" (metered connection, battery, and so on come later). Called on the runner's
    // thread when it wakes and is about to start work, never more than once a second (while it says no: every
    // heldRecheckMs, or at once after recheck()); false holds everything.
    void setMaySyncNow(std::function<bool()> fn);

    // Runs `task` on the runner's own thread, between passes, with the runner's device: the one thread that
    // runs every pass and poll, so the task never overlaps one. A pass that is running is asked to stop at its
    // next safe point (as pause() asks) and syncing goes on again after the task. It runs while the user has
    // paused syncing, too. Blocks until the task has returned. stop() and pause() called meanwhile reach the
    // task through Device::requestPause, as they reach a pass. False, and the task not run, if the runner is not
    // running, is being stopped, or this is the runner's own thread. Used for restores (history.h).
    bool runExclusive(const std::function<void(Device &)> &task);
    // The same, saying how it ended. A task that throws is caught: Failed, and `failure` (if given) gets the exception's
    // words. Tasks run one after another in the order they were given; stop() releases the ones not yet started as NotRun.
    TaskResult runTask(const std::function<void(Device &)> &task, std::string *failure = nullptr);

    // The Leave Out list (leaveout.h) from now on, without a restart: the device takes it for its next pass, and the runner looks at
    // the whole folder once more, so a name that came off the list is picked up like any new file. Any thread. Deletes nothing.
    void setLeaveOut(const std::vector<std::string> &patterns);

    RunnerStatus status() const;
    // The paths that are not in sync, for the file manager marks (any thread). Problems and conflicts are all listed (the runner keeps
    // them few); changed paths are listed up to `maxPaths`, and `truncated` says there were more.
    MarkSnapshot markSnapshot(size_t maxPaths = 5000) const;
    // Forgets the informational problems (ConflictKept).
    void clearNotices();
    // Forgets the kept-copy notices (KeptCopy): the person dismissed the card. Any thread.
    void clearKeptCopies();
    uint64_t wakeUps() const { return wakeUps_; }   // times the thread woke up, for the idle test
    Device &device() { return *device_; }

private:
    struct Dirty {
        int64_t first = 0, last = 0;
        bool folderLevel = false;  // the watcher named a folder, not a file: never "in use"
    };
    struct Own {
        uint64_t size = 0;
        int64_t mtimeMs = 0;
        bool deleted = false, dirOnly = false;
    };
    void loop();
    void runTasks();
    void serviceWatcher(int64_t now);
    void adoptPulled();
    void absorb(const WatchChanges &c, int64_t now);
    bool publishDue(int64_t now, int64_t &next);
    void fullSync(int64_t now);
    void doPublish(int64_t now);
    void refreshPolicy(int64_t now);
    void runCleanup();
    void doPoll(int64_t now);
    bool hydrateAsked();
    std::vector<std::string> takeHydrate();
    void doPull(int64_t now, const std::vector<std::string> *hydrate = nullptr);  // hydrate: Device::hydrate of those paths instead of pull()
    void failed(const Status &st, int64_t now);
    void succeeded(bool keepBackoff = false);
    void publishOk(const PublishSummary &s);
    void skippedFiles(const PublishSummary &s);
    void setSkipProblems(std::vector<Problem> now);
    void setBusyProblems(std::vector<Problem> now);
    void pullOk(const PullSummary &s);
    void softRetry(int64_t now);
    void setRootLost(bool lost);
    void setEmptyHeld(uint64_t files);
    void clearEmptyHeld();
    void forgetClick();
    bool emptyBeforePull();           // true: the folder is empty where files are recorded (held): no pull
    void heldLook(int64_t now);
    void findBadNames();
    struct Unreadable {
        uint64_t expected = 0;            // entries the engine leaves out on purpose (its own names, links, special files)
        std::vector<std::pair<std::string, ReadFault>> paths;   // up to kSkipPathsMax that cannot be read now, and why
        bool complete = false;            // the walk reached the end (false: it was stopped, or had enough paths)
        bool quit = false;                // it was stopped by stop() or pause()
    };
    Unreadable findUnreadable();
    bool quitting();                  // stop() or pause() was asked for
    bool enterDevice();               // false: do not call the device now; true: its call is marked in progress
    void leaveDevice();
    void setProblems(ProblemKind kind, std::vector<Problem> now);
    void clearConnection();
    void updateInUse();
    void finishPass(bool announce = true);
    void note(const std::string &path, RecentChange::Kind kind, bool here, const std::string &by, int64_t now);
    void emit();   // deliver the status to the callback (never with m_ held)
    void sampleProgress(bool force);
    RunState computeState() const;  // m_ held
    bool beginPass(bool publish, uint64_t filesGuess, uint64_t bytesGuess);  // false: stop or pause asked for
    void endPass(bool pullFollows = false);
    void waitUntil(int64_t deadline);
    bool heldByApp();
    void bump(uint64_t RunnerStatus::*counter);
    void markDirtyAdd(const std::string &key);
    void markDirtyDrop(const std::string &key);

    std::unique_ptr<Device> device_;
    RunnerOptions opt_;
    std::shared_ptr<RunnerClock> clock_;
    std::unique_ptr<FolderWatcher> watcher_;
    PollSchedule sched_;
    std::thread thread_;
    std::mutex joinM_;  // one stop() joins at a time
    std::atomic<uint64_t> wakeUps_{0};
    std::atomic<bool> scanFlag_{false}, ranOutFlag_{false};

    // Guarded by m_ (read by status() from any thread).
    mutable std::mutex m_;
    RunnerStatus st_;
    bool running_ = false;
    bool stop_ = false;
    bool paused_ = false;
    int64_t pausedUntil_ = 0;
    bool inPass_ = false;
    bool inDevice_ = false;   // a device call is running (a pass, or a poll): stop() and pause() reach requestPause
    std::thread::id runnerId_;
    bool passIsPublish_ = false;
    bool retryNow_ = false;
    bool recheckNow_ = false;
    bool leaveOutChanged_ = false;  // the list was changed: look at everything once more
    bool bridging_ = false;   // a publish ended and the pull that follows it has not begun: still one pass from outside
    bool everSynced_ = false;
    std::set<std::string> markDirty_;  // the keys of dirty_, copied for markSnapshot() (dirty_ itself is the runner's thread's)
    std::function<bool()> mayNow_;
    struct Task {
        std::function<void(Device &)> fn;
        bool done = false, ran = false, interrupted = false, failed = false;
        std::string why;
    };
    std::deque<std::shared_ptr<Task>> tasks_;
    std::condition_variable taskCv_;
    bool inTask_ = false;
    int64_t lastHeldAsk_ = 0;
    uint64_t estFiles_ = 0, estBytes_ = 0;  // a publish's estimate
    double etaSecs_ = -1;

    // Used on the runner's thread only.
    std::map<std::string, Dirty> dirty_;
    std::set<std::string> ignoredBusy_;       // in use: left out of the wait to publish, listed as a problem
    bool fullScan_ = true;                    // a start or a failure: publish and pull everything once
    int64_t backoffMs_ = 0;
    int64_t retryAt_ = 0;
    bool driveTooNew_ = false;   // the drive needs a newer program: no retry until this one is started again
    std::atomic<int64_t> lastEmit_{0};  // real time
    std::atomic<bool> firstLook_{false};
    EtaEstimator eta_;
    std::map<std::string, Own> ownWrites_;    // what a pull put in place, so the watcher's echo of it is dropped
    uint64_t lastSkippedNames_ = 0;
    bool rootLost_ = false;
    bool emptyHeld_ = false;         // runner thread only: the last publish said the folder is empty where files are recorded
    int64_t heldStepMs_ = 0;         // the wait before the next held look; 0: start over at emptyLookMs (runner thread only)
    int64_t nextHeldLookMs_ = 0;     // runner thread only
    std::set<std::string> hydrateWant_;  // under m_: paths asked for by hydrate() and not yet run
    bool deleteAllNow_ = false;      // under m_: Delete All was chosen (shown: deleteAllShown_), on the notice of the hold deleteAllHold_
    uint64_t deleteAllShown_ = 0;
    uint64_t deleteAllHold_ = 0;
    uint64_t heldNoticeId_ = 0;      // under m_: the hold the notice standing now is about (Device::holdId)
    // Files the engine could not read: a problem, and a try again on a timer of their own (the rest goes on).
    int64_t skipRetryAt_ = 0, skipBackoffMs_ = 0;
    uint64_t benignSkips_ = 0;     // leftovers of the engine's own skips that a walk found nothing wrong with
    std::vector<Problem> skipProblems_;
    // Files a pull could not change because another program holds them open: a problem, and a pull on a timer of its own
    // (5 s, doubling to 5 min) until none is held. Nothing is scheduled while no file waits.
    int64_t pullRetryAt_ = 0, pullBackoffMs_ = 0;
    std::vector<Problem> busyProblems_;
    uint64_t keptTotal_ = 0;                // kept copies made since the notices were last cleared (under m_)
    std::vector<Problem> leftOutProblems_;  // drive files blocked by a folder of left-out files, as last said (under m_)
    bool heldNow_ = false;
    bool announcedPause_ = false;
};

}  // namespace jd
