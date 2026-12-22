#include "syncrunner.h"
#include <algorithm>
#include <chrono>
#include <fstream>
#include "journal.h"
#include "platform.h"

namespace jd {

namespace fs = std::filesystem;

namespace {

constexpr int64_t kEmitEveryMs = 250;
constexpr size_t kRecentMax = 10;
constexpr size_t kNoticesMax = 50;
constexpr size_t kProblemListMax = 20;
constexpr size_t kSkipPathsMax = 10;
constexpr int64_t kAskEveryMs = 1000;  // "may I sync now?" is asked no more often than this
constexpr int64_t kEtaWarmupMs = 3000;
constexpr int64_t kPolicyRefreshMs = int64_t(6) * 3600 * 1000;
constexpr size_t kWalkStepEntries = 16;  // the walk for refused names looks at its stop flag this often
constexpr uint64_t kLowDiskBytes = uint64_t(16) << 20;

class RealClock : public RunnerClock {
public:
    int64_t nowMs() override {
        return awakeAndAsleepMs();   // runs through suspend, so the 6-hour policy read falls due after a long sleep
    }
    void waitUntil(int64_t deadlineMs, FolderWatcher &watcher) override {
        const int64_t rem = deadlineMs - nowMs();
        if (rem <= 0) return;
        watcher.wait(std::min<int64_t>(rem, 3600 * 1000));
    }
    void kick(FolderWatcher &watcher) override { watcher.wake(); }
};

int64_t realMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool kindIsAttention(ProblemKind k) {
    return k == ProblemKind::AccessDenied || k == ProblemKind::DiskFull || k == ProblemKind::DamagedPiece ||
           k == ProblemKind::NameNotAllowedHere || k == ProblemKind::FolderMissing || k == ProblemKind::FolderEmpty || k == ProblemKind::DriveTooNew || k == ProblemKind::Other ||
           k == ProblemKind::FileNoPermission || k == ProblemKind::BucketGone || k == ProblemKind::StorageFull;
}

ProblemKind kindOfFault(ReadFault f) {
    return f == ReadFault::Locked ? ProblemKind::FileLocked : f == ReadFault::NoPermission ? ProblemKind::FileNoPermission : ProblemKind::Other;
}

ReadFault faultOfError(const std::error_code &ec) {
#ifdef _WIN32
    const ReadFault f = readFaultFromWinError(static_cast<unsigned long>(ec.value()));
#else
    const ReadFault f = readFaultFromErrno(ec.value());
#endif
    return f == ReadFault::None ? ReadFault::Other : f;
}

std::string parentOf(const std::string &p) {
    const size_t at = p.rfind('/');
    return at == std::string::npos ? std::string() : p.substr(0, at);
}

}  // namespace

std::shared_ptr<RunnerClock> realRunnerClock() { return std::make_shared<RealClock>(); }

void EtaEstimator::add(int64_t nowMs, double done) {
    if (!started_) {
        started_ = true;
        t0_ = lastT_ = nowMs;
        lastDone_ = done;
        return;
    }
    const int64_t dt = nowMs - lastT_;
    if (dt <= 0) {
        lastDone_ = std::max(lastDone_, done);
        return;
    }
    const double inst = (done - lastDone_) * 1000.0 / double(dt);
    rate_ = rate_ <= 0 ? inst : 0.7 * rate_ + 0.3 * inst;
    lastT_ = nowMs;
    lastDone_ = done;
}

double EtaEstimator::secondsLeft(double left) const {
    if (!started_ || lastT_ - t0_ < kEtaWarmupMs || rate_ <= 0) return -1;
    return left <= 0 ? 0 : left / rate_;
}

SyncRunner::SyncRunner(std::unique_ptr<Device> device, RunnerOptions options)
    : device_(std::move(device)), opt_(std::move(options)), sched_(0) {
    clock_ = opt_.clock ? opt_.clock : realRunnerClock();
    watcher_ = std::move(opt_.watcher);
    if (!watcher_) {
        WatchOptions w;
        w.root = opt_.folder;
        w.stateFolder = opt_.stateFolder;
        watcher_ = makeFolderWatcher(w);
    }
    device_->observer.published = [this](const std::string &path, Device::Note n) {
        note(path, n == Device::Note::Added ? RecentChange::Added : n == Device::Note::Changed ? RecentChange::Changed : RecentChange::Deleted,
             true, std::string(), clock_->nowMs());
        sampleProgress(false);
    };
    // A publish pass reads the whole folder; the watcher is told what it found, so that a file made since the watcher's
    // last look, published here, is also what the watcher compares the disk with next.
    device_->observer.walked = [this](const std::string &path, const FileFacts &facts) { watcher_->seen(path, facts); };
    // A file the drive had never seen, on a computer in doubt, was moved to a visible name: say so once, with the newest few listed.
    device_->observer.kept = [this](const std::string &path, const std::string &keptAs, bool) {
        Problem p;
        p.kind = ProblemKind::KeptCopy;
        p.path = keptAs;
        p.otherPath = path;
        p.message = "a file the drive had not seen was kept under another name";
        {
            std::lock_guard<std::mutex> lock(m_);
            auto &all = st_.problems;
            all.push_back(p);
            size_t listed = 0;
            for (const Problem &q : all) listed += q.kind == ProblemKind::KeptCopy;
            for (auto it = all.begin(); listed > kNoticesMax && it != all.end();)
                if (it->kind == ProblemKind::KeptCopy) {
                    it = all.erase(it);
                    --listed;
                } else {
                    ++it;
                }
            ++keptTotal_;
            for (Problem &q : all)
                if (q.kind == ProblemKind::KeptCopy) q.count = keptTotal_;
        }
        sampleProgress(false);
    };
    device_->observer.applied = [this](const std::string &path, Device::Note n, const std::string &by, const std::string &copyOf,
                                       uint64_t size, int64_t mtimeMs) {
        const int64_t now = clock_->nowMs();
        note(path, n == Device::Note::Added ? RecentChange::Added : n == Device::Note::Changed ? RecentChange::Changed : RecentChange::Deleted,
             false, by, now);
        Own o;
        o.size = size;
        o.mtimeMs = mtimeMs;
        o.deleted = n == Device::Note::Deleted;
        ownWrites_[path] = o;
        // The folders above it may have been made or removed by the same pull.
        for (std::string a = parentOf(path); !a.empty(); a = parentOf(a)) {
            Own d;
            d.dirOnly = true;
            ownWrites_.emplace(a, d);
        }
        if (!copyOf.empty()) {
            Problem p;
            p.kind = ProblemKind::ConflictKept;
            p.path = path;
            p.otherPath = copyOf;
            {
                std::lock_guard<std::mutex> lock(m_);
                bool have = false;
                for (const Problem &q : st_.problems) have = have || q == p;
                if (!have) {
                    st_.problems.push_back(p);
                    // The newest notices are kept.
                    size_t notices = 0;
                    for (const Problem &q : st_.problems) notices += q.kind == ProblemKind::ConflictKept;
                    for (auto it = st_.problems.begin(); notices > kNoticesMax && it != st_.problems.end();)
                        if (it->kind == ProblemKind::ConflictKept) {
                            it = st_.problems.erase(it);
                            --notices;
                        } else {
                            ++it;
                        }
                }
            }
        }
        sampleProgress(false);
    };
}

SyncRunner::~SyncRunner() { stop(); }

void SyncRunner::start() {
    {
        std::lock_guard<std::mutex> lock(m_);
        if (running_) return;
        running_ = true;
        stop_ = false;
    }
    thread_ = std::thread([this] { loop(); });
}

void SyncRunner::stop() {
    bool onRunner = false;
    {
        std::lock_guard<std::mutex> lock(m_);
        if (!running_) return;
        stop_ = true;
        onRunner = runnerId_ == std::this_thread::get_id();
        if (inPass_ || inDevice_) device_->requestPause();
    }
    clock_->kick(*watcher_);
    if (onRunner) return;  // the thread cannot wait for itself: it ends when the callback returns
    // One caller joins; the others wait here until it has, and then find nothing left to join.
    std::lock_guard<std::mutex> joining(joinM_);
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(m_);
    running_ = false;
}

bool SyncRunner::runExclusive(const std::function<void(Device &)> &fn) { return runTask(fn) == TaskResult::Done; }

TaskResult SyncRunner::runTask(const std::function<void(Device &)> &fn, std::string *failure) {
    auto t = std::make_shared<Task>();
    t->fn = fn;
    {
        std::lock_guard<std::mutex> lock(m_);
        if (!running_ || stop_ || runnerId_ == std::this_thread::get_id()) return TaskResult::NotRun;
        tasks_.push_back(t);
        t->interrupted = inPass_;
        if ((inPass_ || inDevice_) && !inTask_) device_->requestPause();
    }
    clock_->kick(*watcher_);
    std::unique_lock<std::mutex> lock(m_);
    taskCv_.wait(lock, [&] { return t->done; });
    if (failure && t->failed) *failure = t->why;
    return t->failed ? TaskResult::Failed : t->ran ? TaskResult::Done : TaskResult::NotRun;
}

void SyncRunner::runTasks() {
    for (;;) {
        std::shared_ptr<Task> t;
        bool run = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (tasks_.empty()) return;
            t = tasks_.front();
            tasks_.pop_front();
            run = !stop_;
            if (run) {
                inDevice_ = inTask_ = true;
                // A request to stop that nothing answered (made as a pass was ending, say) must not cancel this task. One made
                // from here on is under the same lock as the marks above, so it is kept: stop() and pause() see inDevice_.
                device_->clearPause();
            }
        }
        if (run) emit();
        bool failed = false;
        std::string why;
        if (run) {
            try {
                t->fn(*device_);
            } catch (const std::exception &e) {
                failed = true;
                why = e.what();
            } catch (...) {
                failed = true;
                why = "the task ended with an exception";
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            if (run) {
                inDevice_ = inTask_ = false;
                device_->clearPause();
                device_->clearCurrentFile();
            }
            t->ran = run && !failed;
            t->failed = failed;
            t->why = why;
            t->done = true;
        }
        if (run && t->interrupted) fullScan_ = true;  // the pass it cut short is done again
        taskCv_.notify_all();
        if (run) emit();
    }
}

void SyncRunner::pause(int64_t untilMs) {
    {
        std::lock_guard<std::mutex> lock(m_);
        paused_ = true;
        pausedUntil_ = untilMs;
        deleteAllNow_ = false;  // a click is for a drive that is running: not carried out when it runs again
        if (inPass_ || inDevice_) device_->requestPause();
        st_.pausedByUser = true;
        st_.pausedUntilMs = untilMs;
    }
    clock_->kick(*watcher_);
}

void SyncRunner::resume() {
    {
        std::lock_guard<std::mutex> lock(m_);
        paused_ = false;
        pausedUntil_ = 0;
        retryNow_ = true;
        st_.pausedByUser = false;
        st_.pausedUntilMs = 0;
    }
    clock_->kick(*watcher_);
}

void SyncRunner::deleteAll(uint64_t shown) {
    {
        std::lock_guard<std::mutex> lock(m_);
        bool shownNow = false, standing = false;
        for (const Problem &p : st_.problems) {
            standing = standing || p.kind == ProblemKind::FolderEmpty;
            shownNow = shownNow || (p.kind == ProblemKind::FolderEmpty && p.count == shown);
        }
        if (shownNow && !paused_) {
            deleteAllNow_ = true;
            deleteAllShown_ = shown;
            deleteAllHold_ = heldNoticeId_;  // the click answers the hold this notice is about, and no other
        } else {
            // A click is never ignored without a word: on a notice that shows another number (the drive changed since it was drawn), on
            // one that is gone, or on a drive that is paused, nothing is deleted, and the notice is drawn again as it is now.
            recheckNow_ = true;
        }
    }
    clock_->kick(*watcher_);
}

void SyncRunner::hydrate(const std::vector<std::string> &paths) {
    {
        std::lock_guard<std::mutex> lock(m_);
        hydrateWant_.insert(paths.begin(), paths.end());
    }
    clock_->kick(*watcher_);
}

void SyncRunner::networkBack() {
    {
        std::lock_guard<std::mutex> lock(m_);
        retryNow_ = true;
    }
    clock_->kick(*watcher_);
}

void SyncRunner::recheck() {
    {
        std::lock_guard<std::mutex> lock(m_);
        lastHeldAsk_ = 0;
        recheckNow_ = true;
    }
    clock_->kick(*watcher_);
}

void SyncRunner::setLeaveOut(const std::vector<std::string> &patterns) {
    device_->setLeaveOut(patterns);
    {
        std::lock_guard<std::mutex> lock(m_);
        leaveOutChanged_ = true;
    }
    clock_->kick(*watcher_);
}

void SyncRunner::setMaySyncNow(std::function<bool()> fn) {
    {
        std::lock_guard<std::mutex> lock(m_);
        mayNow_ = std::move(fn);
        lastHeldAsk_ = 0;
    }
    clock_->kick(*watcher_);
}

void SyncRunner::clearNotices() {
    {
        std::lock_guard<std::mutex> lock(m_);
        auto &p = st_.problems;
        p.erase(std::remove_if(p.begin(), p.end(), [](const Problem &q) { return q.kind == ProblemKind::ConflictKept; }), p.end());
    }
}

void SyncRunner::clearKeptCopies() {
    std::lock_guard<std::mutex> lock(m_);
    auto &p = st_.problems;
    p.erase(std::remove_if(p.begin(), p.end(), [](const Problem &q) { return q.kind == ProblemKind::KeptCopy; }), p.end());
    keptTotal_ = 0;
}

RunnerStatus SyncRunner::status() const {
    std::lock_guard<std::mutex> lock(m_);
    RunnerStatus s = st_;
    s.driveGeneration = device_->driveGeneration();
    s.state = computeState();
    if (inPass_) {
        const Device::Progress &p = device_->progress();
        const uint64_t fd = p.filesDone, bd = p.bytesDone;
        if (!passIsPublish_) {
            const uint64_t ft = p.filesTotal, bt = p.bytesTotal;
            s.filesLeft = ft > fd ? ft - fd : 0;
            s.bytesLeft = bt > bd ? bt - bd : 0;
            s.leftIsEstimate = false;
        } else {
            s.filesLeft = estFiles_ > fd ? estFiles_ - fd : 0;
            s.bytesLeft = estBytes_ > bd ? estBytes_ - bd : 0;
            s.leftIsEstimate = true;
        }
        s.secondsLeft = etaSecs_;
        s.currentFile = p.currentFile();
    } else {
        s.filesLeft = s.bytesLeft = 0;
        s.leftIsEstimate = false;
        s.secondsLeft = -1;
        if (inTask_) s.currentFile = device_->progress().currentFile();
    }
    s.uploading = (inPass_ || bridging_) && passIsPublish_;
    s.scanningWatcher = scanFlag_;
    s.ranOutOfWatches = ranOutFlag_;
    return s;
}

void SyncRunner::markDirtyAdd(const std::string &key) {
    std::lock_guard<std::mutex> lock(m_);
    markDirty_.insert(key);
}

void SyncRunner::markDirtyDrop(const std::string &key) {
    std::lock_guard<std::mutex> lock(m_);
    markDirty_.erase(key);
}

MarkSnapshot SyncRunner::markSnapshot(size_t maxPaths) const {
    std::lock_guard<std::mutex> lock(m_);
    MarkSnapshot s;
    s.firstScanDone = everSynced_;
    s.passRunning = inPass_ || bridging_ || inTask_;
    s.pullPasses = st_.pullPasses;
    for (const Problem &p : st_.problems) {
        if (p.kind == ProblemKind::ConflictKept) {
            s.attention.push_back(p.path);
            if (!p.otherPath.empty()) s.attention.push_back(p.otherPath);
        } else if (p.kind == ProblemKind::FileInUse) {
            if (!p.path.empty()) s.waiting.push_back(p.path);
        } else if (!p.path.empty()) {
            s.problem.push_back(p.path);
        }
    }
    for (const std::string &k : markDirty_) {
        if (s.syncing.size() >= maxPaths) {
            s.truncated = true;
            break;
        }
        s.syncing.push_back(k);
    }
    if (inPass_ && !device_->progress().currentFile().empty()) s.syncing.push_back(device_->progress().currentFile());
    return s;
}

// m_ is held.
RunState SyncRunner::computeState() const {
    if (paused_ || st_.heldByApp) return RunState::Paused;
    if (inTask_) return RunState::Restoring;
    bool attention = false, offline = false;
    for (const Problem &p : st_.problems) {
        if (p.kind == ProblemKind::BucketUnreachable) offline = true;
        else if (kindIsAttention(p.kind)) attention = true;
    }
    if (offline) return RunState::NotConnected;
    if (attention) return RunState::NeedsAttention;
    if (inPass_ || bridging_) return RunState::Syncing;
    if (!everSynced_) return RunState::Starting;
    return RunState::UpToDate;
}

void SyncRunner::emit() {
    if (!opt_.onStatus) return;
    lastEmit_ = realMs();
    opt_.onStatus(status());
}

void SyncRunner::sampleProgress(bool force) {
    const int64_t now = clock_->nowMs();
    {
        std::lock_guard<std::mutex> lock(m_);
        if (!inPass_) return;
        const Device::Progress &p = device_->progress();
        const bool useBytes = (passIsPublish_ ? estBytes_ : p.bytesTotal.load()) > 0;
        const double done = useBytes ? double(p.bytesDone.load()) : double(p.filesDone.load());
        const double total = passIsPublish_ ? (useBytes ? double(estBytes_) : double(estFiles_))
                                            : (useBytes ? double(p.bytesTotal.load()) : double(p.filesTotal.load()));
        eta_.add(now, done);
        etaSecs_ = eta_.secondsLeft(total - done);
    }
    // The first look in a pass is always delivered; after that, no more often than every 250 ms of real time.
    if (force || firstLook_.exchange(false) || realMs() - lastEmit_ >= kEmitEveryMs) emit();
}

void SyncRunner::note(const std::string &path, RecentChange::Kind kind, bool here, const std::string &by, int64_t now) {
    RecentChange c;
    c.path = path;
    c.kind = kind;
    c.here = here;
    c.byComputer = by;
    c.atMs = now;
    std::lock_guard<std::mutex> lock(m_);
    st_.recent.insert(st_.recent.begin(), std::move(c));
    if (st_.recent.size() > kRecentMax) st_.recent.resize(kRecentMax);
}

bool SyncRunner::heldByApp() {
    std::function<bool()> fn;
    int64_t lastAsk;
    {
        std::lock_guard<std::mutex> lock(m_);
        fn = mayNow_;
        lastAsk = lastHeldAsk_;
    }
    if (!fn) return false;
    const int64_t now = clock_->nowMs();
    bool held = heldNow_;
    // Never more than once a second; while it says no, only every heldRecheckMs (or after recheck()).
    if (lastAsk == 0 || now - lastAsk >= (heldNow_ ? opt_.heldRecheckMs : kAskEveryMs)) {
        held = !fn();
        std::lock_guard<std::mutex> lock(m_);
        lastHeldAsk_ = now == 0 ? 1 : now;
        heldNow_ = held;
        st_.heldByApp = held;
    }
    return held;
}

void SyncRunner::absorb(const WatchChanges &c, int64_t now) {
    if (!c.any()) return;
    bool real = false;
    auto touch = [&](const std::string &key, bool folder) {
        auto it = dirty_.find(key);
        if (it == dirty_.end()) {
            Dirty d;
            d.first = d.last = now;
            d.folderLevel = folder;
            dirty_[key] = d;
            markDirtyAdd(key);
        } else {
            it->second.last = now;
            it->second.folderLevel = it->second.folderLevel && folder;
        }
        real = true;
    };
    if (c.rescanAll) touch(std::string(), true);
    for (const WatchedPath &p : c.paths) {
        // What this runner's own pull just wrote is not news: dropped, unless the file was touched again since.
        auto own = ownWrites_.find(p.path);
        if (own != ownWrites_.end() && !p.folder) {
            const Own &o = own->second;
            if (o.dirOnly) continue;
            const FileFacts f = fileFacts(opt_.folder / fs::u8path(p.path));
            if (o.deleted ? f.kind == FileFacts::Missing : (f.kind == FileFacts::File && f.size == o.size && f.mtimeMs == o.mtimeMs)) continue;
        }
        touch(p.path, p.folder);
    }
    if (real) sched_.localChange(now);
    if (real && emptyHeld_) {  // news in a held folder: the next look is soon, and the waits start over
        heldStepMs_ = 0;
        nextHeldLookMs_ = std::min(nextHeldLookMs_, now + opt_.emptyLookMs);
    }
}

// The gate for a pass: under the lock, so a stop() or pause() either comes first (the pass does not start) or
// finds the pass marked and reaches requestPause.
bool SyncRunner::beginPass(bool publish, uint64_t filesGuess, uint64_t bytesGuess) {
    {
        std::lock_guard<std::mutex> lock(m_);
        bridging_ = false;
        if (stop_ || paused_) return false;
        inPass_ = true;
        inDevice_ = true;
        passIsPublish_ = publish;
        estFiles_ = filesGuess;
        estBytes_ = bytesGuess;
        etaSecs_ = -1;
        eta_.reset();
    }
    firstLook_ = true;
    emit();
    return true;
}

bool SyncRunner::enterDevice() {
    std::lock_guard<std::mutex> lock(m_);
    if (stop_ || paused_) return false;
    inDevice_ = true;
    return true;
}

void SyncRunner::leaveDevice() {
    std::lock_guard<std::mutex> lock(m_);
    inDevice_ = false;
}

bool SyncRunner::quitting() {
    std::lock_guard<std::mutex> lock(m_);
    return stop_ || paused_;
}

// `pullFollows`: the runner knows a pull comes next in this cycle, so from outside the pass goes on (Syncing) until that
// pull has ended; beginPass() ends the bridge.
void SyncRunner::endPass(bool pullFollows) {
    {
        std::lock_guard<std::mutex> lock(m_);
        bridging_ = pullFollows;
        inPass_ = false;
        inDevice_ = false;
        etaSecs_ = -1;
    }
}

void SyncRunner::setProblems(ProblemKind kind, std::vector<Problem> now) {
    std::lock_guard<std::mutex> lock(m_);
    auto &p = st_.problems;
    p.erase(std::remove_if(p.begin(), p.end(), [&](const Problem &q) { return q.kind == kind; }), p.end());
    for (Problem &q : now) p.push_back(std::move(q));
}

// The problems that come from a failed request; cleared by any request that gets through.
void SyncRunner::clearConnection() {
    std::lock_guard<std::mutex> lock(m_);
    auto &p = st_.problems;
    p.erase(std::remove_if(p.begin(), p.end(),
                           [this](const Problem &q) {
                               return q.kind == ProblemKind::AccessDenied || q.kind == ProblemKind::BucketUnreachable || q.kind == ProblemKind::Other ||
                                      q.kind == ProblemKind::BucketGone || q.kind == ProblemKind::StorageFull ||
                                      std::find(skipProblems_.begin(), skipProblems_.end(), q) != skipProblems_.end();
                           }),
            p.end());
    // Files that could not be read are about the folder, not the connection: they stay until a publish says otherwise.
    for (const Problem &q : skipProblems_) p.push_back(q);
    st_.retryAtMs = 0;
}

void SyncRunner::bump(uint64_t RunnerStatus::*counter) {
    std::lock_guard<std::mutex> lock(m_);
    ++(st_.*counter);
}

void SyncRunner::failed(const Status &st, int64_t now) {
    if (st.code == Status::Paused) {
        fullScan_ = true;
        return;
    }
    Problem p;
    switch (st.code) {
    case Status::AccessRefused: p.kind = ProblemKind::AccessDenied; break;
    case Status::Unavailable: p.kind = ProblemKind::BucketUnreachable; break;
    case Status::Corrupt: p.kind = ProblemKind::DamagedPiece; break;
    case Status::LocalIo: {
        const FreeSpace space = freeSpace(opt_.folder);
        p.kind = space.known && space.available < kLowDiskBytes ? ProblemKind::DiskFull : ProblemKind::Other;
        break;
    }
    default: p.kind = ProblemKind::Other; break;  // IoError, NotFound, InvalidKey, BadArgument, DriveMismatch, Exists
    }
    if (st.why == Status::Why::BucketGone) p.kind = ProblemKind::BucketGone;
    else if (st.why == Status::Why::StorageFull) p.kind = ProblemKind::StorageFull;
    else if (st.why == Status::Why::DriveTooNew) {
        // Another try would find the same thing: wait for a new program (Try Again does not wake it).
        p.kind = ProblemKind::DriveTooNew;
        driveTooNew_ = true;
    }
    p.message = st.message;
    clearConnection();
    backoffMs_ = backoffMs_ == 0 ? opt_.backoffStartMs : std::min(backoffMs_ * 2, opt_.backoffMaxMs);
    retryAt_ = driveTooNew_ ? INT64_MAX : now + backoffMs_;
    {
        std::lock_guard<std::mutex> lock(m_);
        st_.problems.push_back(p);
        st_.retryAtMs = driveTooNew_ ? 0 : retryAt_;
    }
    fullScan_ = true;
    emit();
}

void SyncRunner::succeeded(bool keepBackoff) {
    if (!keepBackoff) {
        backoffMs_ = 0;
        retryAt_ = 0;
    }
    clearConnection();
}

void SyncRunner::findBadNames() {
    std::vector<Problem> found;
    const std::shared_ptr<const LeaveOutList> left = device_->leaveOut();
    std::error_code ec;
    std::vector<std::string> pending{std::string()};
    size_t looked = 0;
    while (!pending.empty() && found.size() < kProblemListMax) {
        const std::string rel = std::move(pending.back());
        pending.pop_back();
        fs::directory_iterator it(rel.empty() ? opt_.folder : opt_.folder / fs::u8path(rel), ec), end;
        for (; !ec && it != end && found.size() < kProblemListMax; it.increment(ec)) {
            if (looked++ % kWalkStepEntries == 0) {
                if (opt_.onBadNameStep) opt_.onBadNameStep();
                if (quitting()) {
                    lastSkippedNames_ = UINT64_MAX;  // not finished: the next publish looks again
                    return;
                }
            }
            const std::string name = it->path().filename().u8string();
            if (name.compare(0, 4, ".jd-") == 0) continue;
            if (left->matches(name)) continue;   // left out: its name is nobody's problem
            const std::string child = rel.empty() ? name : rel + "/" + name;
            if (pathFault(child) != PathFault::None) {
                Problem p;
                p.kind = ProblemKind::NameNotAllowedHere;
                p.path = child;
                found.push_back(p);
                continue;  // not looked into: nothing under it is synced either
            }
            if (fileFacts(it->path()).kind == FileFacts::Folder) pending.push_back(child);
        }
        ec.clear();
    }
    setProblems(ProblemKind::NameNotAllowedHere, std::move(found));
}

// What the engine left out because it could not read it (a locked file, an unreadable folder), as opposed to what
// it leaves out on purpose: found by looking, because the summary only counts.
SyncRunner::Unreadable SyncRunner::findUnreadable() {
    Unreadable out;
    const std::shared_ptr<const LeaveOutList> left = device_->leaveOut();
    std::error_code ec;
    std::vector<std::string> pending{std::string()};
    size_t looked = 0;
    while (!pending.empty()) {
        const std::string rel = std::move(pending.back());
        pending.pop_back();
        const fs::path dir = rel.empty() ? opt_.folder : opt_.folder / fs::u8path(rel);
        fs::directory_iterator it(dir, ec), end;
        if (ec) {
            if (!rel.empty()) out.paths.push_back({rel, faultOfError(ec)});
            ec.clear();
            if (out.paths.size() >= kSkipPathsMax) return out;
            continue;
        }
        for (; !ec && it != end; it.increment(ec)) {
            if (looked++ % 64 == 0 && quitting()) {
                out.quit = true;
                return out;
            }
            const std::string name = it->path().filename().u8string();
            if (name.compare(0, 4, ".jd-") == 0) {
                ++out.expected;
                continue;
            }
            if (left->matches(name)) continue;   // left out on purpose: not looked at, and not counted among the skipped
            const std::string child = rel.empty() ? name : rel + "/" + name;
            if (pathFault(child) != PathFault::None) continue;  // counted by the engine as refused names
            const FileFacts f = fileFacts(it->path());
            if (f.kind == FileFacts::Folder) {
                pending.push_back(child);
            } else if (f.kind == FileFacts::File) {
                const ReadFault why = whyUnreadable(it->path());
                if (why != ReadFault::None) out.paths.push_back({child, why});
            } else if (f.kind == FileFacts::Unknown) {
                out.paths.push_back({child, whyUnreadable(it->path())});
            } else if (f.kind != FileFacts::Missing) {
                ++out.expected;  // a link or a special file: not synced, by design
            }
            if (out.paths.size() >= kSkipPathsMax) return out;
        }
        ec.clear();
    }
    out.complete = true;
    return out;
}

void SyncRunner::setSkipProblems(std::vector<Problem> now) {
    std::lock_guard<std::mutex> lock(m_);
    auto &p = st_.problems;
    p.erase(std::remove_if(p.begin(), p.end(), [&](const Problem &q) { return std::find(skipProblems_.begin(), skipProblems_.end(), q) != skipProblems_.end(); }),
            p.end());
    for (const Problem &q : now) p.push_back(q);
    skipProblems_ = std::move(now);
}

void SyncRunner::setBusyProblems(std::vector<Problem> now) {
    std::lock_guard<std::mutex> lock(m_);
    auto &p = st_.problems;
    p.erase(std::remove_if(p.begin(), p.end(), [&](const Problem &q) { return std::find(busyProblems_.begin(), busyProblems_.end(), q) != busyProblems_.end(); }),
            p.end());
    for (const Problem &q : now) p.push_back(q);
    busyProblems_ = std::move(now);
}

// A publish that left files out because they could not be read: say which, and try again on a timer (5 s,
// doubling) until a publish leaves none. A file that moved while it was read is tried again too, without a
// problem: its own change event usually comes first.
void SyncRunner::skippedFiles(const PublishSummary &s) {
    const uint64_t others = std::min(s.skipped, s.skippedInvalidName + s.skippedChangedWhileReading);
    const uint64_t adj = s.skipped - others;
    uint64_t unexplained = 0;
    if (adj > 0 && adj != benignSkips_) {
        const Unreadable u = findUnreadable();
        if (u.quit) {
            benignSkips_ = UINT64_MAX;  // not finished: look again at the next publish
            return;
        }
        unexplained = adj > u.expected ? adj - u.expected : 0;
        if (u.complete && unexplained == 0) benignSkips_ = adj;
        else if (u.complete) benignSkips_ = u.expected;
        std::vector<Problem> now;
        if (unexplained > 0) {
            const std::string text = std::to_string(unexplained) + (unexplained == 1 ? " file" : " files") + " could not be read; trying again";
            if (u.paths.empty()) {
                Problem p;
                p.kind = ProblemKind::Other;
                p.message = text;
                p.count = unexplained;
                now.push_back(p);
            }
            for (const auto &found : u.paths) {
                Problem p;
                p.kind = kindOfFault(found.second);
                p.path = found.first;
                p.message = text;
                p.count = std::max<uint64_t>(unexplained, u.paths.size());
                now.push_back(p);
            }
        }
        setSkipProblems(std::move(now));
    } else {
        setSkipProblems({});
    }
    if (unexplained > 0 || s.skippedChangedWhileReading > 0) {
        skipBackoffMs_ = skipBackoffMs_ == 0 ? opt_.backoffStartMs : std::min(skipBackoffMs_ * 2, opt_.backoffMaxMs);
        skipRetryAt_ = clock_->nowMs() + skipBackoffMs_;
    } else {
        skipBackoffMs_ = 0;
        skipRetryAt_ = 0;
    }
}

void SyncRunner::publishOk(const PublishSummary &s) {
    if (s.skippedInvalidName != lastSkippedNames_) {
        lastSkippedNames_ = s.skippedInvalidName;
        if (s.skippedInvalidName == 0) setProblems(ProblemKind::NameNotAllowedHere, {});
        else findBadNames();
    }
    std::vector<Problem> damaged;
    for (const std::string &k : s.damagedJournalKeys) {
        Problem p;
        p.kind = ProblemKind::DamagedPiece;
        p.path = k;
        p.message = "a journal object in the bucket is damaged";
        damaged.push_back(p);
    }
    setProblems(ProblemKind::DamagedPiece, std::move(damaged));
    skippedFiles(s);
}

void SyncRunner::pullOk(const PullSummary &s) {
    // Drive files that wait for a folder of left-out files: the user has to move or remove that folder (or take the name off the list).
    std::vector<Problem> blocked;
    for (const std::string &path : s.blockedByLeftOut) {
        Problem p;
        p.kind = ProblemKind::Other;
        p.path = path;
        p.message = "A folder with this name holds files on the Leave Out list, so the file from your drive cannot be put here.";
        blocked.push_back(std::move(p));
    }
    {
        std::lock_guard<std::mutex> lock(m_);
        auto &all = st_.problems;
        all.erase(std::remove_if(all.begin(), all.end(), [&](const Problem &q) { return std::find(leftOutProblems_.begin(), leftOutProblems_.end(), q) != leftOutProblems_.end(); }),
                  all.end());
        for (const Problem &q : blocked) all.push_back(q);
        leftOutProblems_ = std::move(blocked);
    }
    std::vector<Problem> clashes;   // (what is not here because of a name clash; the list is the whole truth of this pull)
    for (const NameClash &c : s.nameClashes) {
        Problem p;
        p.kind = ProblemKind::NameClash;
        p.path = c.path;
        p.otherPath = c.held;
        p.message = "this computer's disk cannot hold this name next to " + c.held;
        p.count = s.nameClashTotal;
        clashes.push_back(std::move(p));
    }
    setProblems(ProblemKind::NameClash, std::move(clashes));
    // Files another program holds open: the old file stays whole, and the pull is made again later, backing off.
    std::vector<Problem> locked;
    for (const std::string &path : s.busy) {
        Problem p;
        p.kind = ProblemKind::FileLockedIncoming;
        p.path = path;
        p.message = "another program holds the file open, so the drive's version is not put there yet";
        p.count = s.busyTotal;
        locked.push_back(std::move(p));
    }
    setBusyProblems(std::move(locked));
    if (s.busyTotal > 0) {
        pullBackoffMs_ = pullBackoffMs_ == 0 ? opt_.backoffStartMs : std::min(pullBackoffMs_ * 2, opt_.backoffMaxMs);
        pullRetryAt_ = clock_->nowMs() + pullBackoffMs_;
    } else {
        pullBackoffMs_ = 0;
        pullRetryAt_ = 0;
    }
    std::vector<Problem> damaged;
    for (const PullSummary::Failure &f : s.failures) {
        if (damaged.size() >= kProblemListMax) break;
        Problem p;
        p.kind = ProblemKind::DamagedPiece;
        p.path = f.path;
        p.message = f.reason;
        damaged.push_back(p);
    }
    for (const std::string &k : s.damagedJournalKeys) {
        Problem p;
        p.kind = ProblemKind::DamagedPiece;
        p.path = k;
        p.message = "a journal object in the bucket is damaged";
        damaged.push_back(p);
    }
    setProblems(ProblemKind::DamagedPiece, std::move(damaged));
    std::vector<Problem> full;
    if (s.noRoom > 0) {
        Problem p;
        p.kind = ProblemKind::DiskFull;
        p.message = std::to_string(s.noRoom) + " files do not fit on this computer's disk";
        full.push_back(p);
    }
    setProblems(ProblemKind::DiskFull, std::move(full));
}

void SyncRunner::doPublish(int64_t now) {
    uint64_t files = 0, bytes = 0;
    int looked = 0;
    for (const auto &kv : dirty_) {
        if (kv.second.folderLevel || ++looked > 10000) continue;
        const FileFacts f = fileFacts(opt_.folder / fs::u8path(kv.first));
        if (f.kind == FileFacts::File) {
            ++files;
            bytes += f.size;
        }
    }
    if (!beginPass(true, files, bytes)) return;  // stop or pause was asked for: what is waiting stays waiting
    // A file that keeps changing is not stored by this pass, even though another file's rest brought it about.
    Result<PublishSummary> r = device_->publish(ignoredBusy_);
    // A batch written means a pull follows (below): from outside the two are one pass, so no "up to date" in between.
    const bool pullFollows = r.ok() && !r.value.paused && !r.value.held && r.value.batchesWritten > 0;  // (a held folder pulls nothing)
    endPass(pullFollows);
    bump(&RunnerStatus::publishPasses);
    if (!r.ok()) return failed(r.status, now);
    if (r.value.paused) {
        fullScan_ = true;
        return;
    }
    succeeded();
    publishOk(r.value);
    if (r.value.guardHit) fullScan_ = true;   // the cleanup guard held a put back (nothing was journaled, the pieces are stored again by the next walk): that walk is now
    if (r.value.held) {  // the folder is empty where files are recorded: no Delete was journaled (new files went out), and nothing is pulled
        setEmptyHeld(r.value.heldFiles);
        fullScan_ = true;  // when the hold ends, everything is looked at once more
        return;
    }
    if (emptyHeld_) clearEmptyHeld();
    // What was waiting has been looked at; what is still in use stays on the list.
    for (auto it = dirty_.begin(); it != dirty_.end();) {
        if (ignoredBusy_.count(it->first)) {
            ++it;
        } else {
            markDirtyDrop(it->first);
            it = dirty_.erase(it);
        }
    }
    updateInUse();
    finishPass(!pullFollows);
    // Writing a batch reads what the other computers wrote (the drive's rules settle a conflict there), and
    // the folder does not show it yet: a pull applies it, which also looks for computers not seen before.
    if (r.value.batchesWritten > 0) doPull(now);
}

void SyncRunner::refreshPolicy(int64_t now) {
    if (!enterDevice()) return;
    (void)device_->refreshPolicy(now, kPolicyRefreshMs);   // (a failed read is tried again in a minute; nothing here is a problem to show)
    leaveDevice();
}

// The cleanup of old versions (device.h runCleanup): between passes, on this thread, so never during a walk; a stop or pause reaches it
// through requestPause like a pass. Nothing is asked unless the drive has a policy shorter than Forever; at most every 6 hours.
void SyncRunner::runCleanup() {
    {   // A task that was queued before this point asked for no pause (nothing was in the device); it goes first, and the cleanup waits.
        // One queued from here on finds inDevice_ set, under the same lock, and pauses the cleanup.
        std::lock_guard<std::mutex> lock(m_);
        if (stop_ || paused_ || !tasks_.empty()) return;
        inDevice_ = true;
    }
    (void)device_->runCleanup();   // (a failure is tried again in a minute; nothing here is a problem to show)
    leaveDevice();
}

void SyncRunner::doPoll(int64_t now) {
    if (!enterDevice()) return;
    Result<PollSummary> r = device_->poll(sched_.findDevicesDue(now));
    leaveDevice();
    bump(&RunnerStatus::pollPasses);
    if (!r.ok()) return failed(r.status, now);
    succeeded();
    sched_.polled(now, r.value.somethingNew, r.value.listed);
    if (r.value.somethingNew) doPull(now);
}

// A scanning watcher must keep in sight the files a pull put in place until it has looked at them itself.
void SyncRunner::adoptPulled() {
    std::vector<std::string> paths;
    for (const auto &kv : ownWrites_)
        if (!kv.second.dirOnly) paths.push_back(kv.first);  // (a delete too: the walk's picture of it is out of date)
    if (!paths.empty()) watcher_->adopt(paths, clock_->nowMs());
}

void SyncRunner::serviceWatcher(int64_t now) {
    watcher_->service(now);
    scanFlag_ = watcher_->scanning();
    ranOutFlag_ = watcher_->ranOutOfWatches();
}

// The check before every pull (also the one that follows a publish): a disk lost since the publish must not have the drive's files
// written onto the computer's own disk in its place.
bool SyncRunner::emptyBeforePull() {
    uint64_t files = 0;
    if (!device_->emptyNow(files)) return false;
    setEmptyHeld(files);
    fullScan_ = true;
    return true;
}

void SyncRunner::setEmptyHeld(uint64_t files) {
    bool changed = !emptyHeld_;
    const uint64_t hold = device_->holdId();
    {
        std::lock_guard<std::mutex> lock(m_);
        for (const Problem &p : st_.problems) changed = changed || (p.kind == ProblemKind::FolderEmpty && p.count != files);
        if (heldNoticeId_ != hold) deleteAllNow_ = false;  // another hold: a click on the notice of the one before is no answer to it
        heldNoticeId_ = hold;
    }
    emptyHeld_ = true;
    // A look that finds the same thing as the one before waits twice as long (up to emptyLookMaxMs); anything new starts over.
    heldStepMs_ = changed || heldStepMs_ == 0 ? opt_.emptyLookMs : std::min(heldStepMs_ * 2, std::max(opt_.emptyLookMs, opt_.emptyLookMaxMs));
    nextHeldLookMs_ = clock_->nowMs() + heldStepMs_;
    Problem p;
    p.kind = ProblemKind::FolderEmpty;
    p.path = opt_.folder.u8string();
    p.count = files;
    if (device_->holdAfterStoppedRestore()) p.otherPath = "restore-stopped";  // (the notice adds a sentence)
    p.message = "the folder is empty, and held files at the last sync";
    setProblems(ProblemKind::FolderEmpty, {p});
    if (changed) emit();
}

void SyncRunner::forgetClick() {
    std::lock_guard<std::mutex> lock(m_);
    deleteAllNow_ = false;
    deleteAllShown_ = 0;
    deleteAllHold_ = 0;
    heldNoticeId_ = 0;
}

void SyncRunner::clearEmptyHeld() {
    emptyHeld_ = false;
    heldStepMs_ = 0;
    forgetClick();  // the hold the click answered has ended: for any reason, the click goes with it
    setProblems(ProblemKind::FolderEmpty, {});
    emit();
}

// While the folder is held: the person's answer first, then the same publish as any other (it ends the hold, or says held again).
void SyncRunner::heldLook(int64_t now) {
    bool click = false;
    uint64_t shown = 0, hold = 0;
    {
        std::lock_guard<std::mutex> lock(m_);
        click = deleteAllNow_;
        shown = deleteAllShown_;
        hold = deleteAllHold_;
        deleteAllNow_ = false;
    }
    if (click)
        if (Status s = device_->recordDeleteAll(shown, hold); !s.ok()) return failed(s, now);  // (a hold that is over takes no record)
    nextHeldLookMs_ = now + std::max(heldStepMs_, opt_.emptyLookMs);
    fullSync(now);
}

bool SyncRunner::hydrateAsked() {
    std::lock_guard<std::mutex> lock(m_);
    return !hydrateWant_.empty();
}

std::vector<std::string> SyncRunner::takeHydrate() {
    std::lock_guard<std::mutex> lock(m_);
    std::vector<std::string> out(hydrateWant_.begin(), hydrateWant_.end());
    hydrateWant_.clear();
    return out;
}

void SyncRunner::doPull(int64_t now, const std::vector<std::string> *hydrate) {
    if (emptyHeld_ || emptyBeforePull()) {
        if (hydrate) {  // asked while the folder is held: nothing is brought, and the person is told why
            std::lock_guard<std::mutex> lock(m_);
            ++st_.hydratePasses;
            st_.hydrated = 0;
            st_.hydrateRefused = "the folder is empty where files are recorded; nothing is brought until the person answers";
        }
        return;
    }
    if (!beginPass(false, 0, 0)) {
        if (hydrate) {
            std::lock_guard<std::mutex> lock(m_);
            hydrateWant_.insert(hydrate->begin(), hydrate->end());  // not run: asked again at the next start or resume
        }
        fullScan_ = true;  // what made it due is not forgotten: the next start or resume does everything in order
        return;
    }
    ownWrites_.clear();
    Result<PullSummary> r = hydrate ? device_->hydrate(*hydrate) : device_->pull();
    endPass();
    bump(&RunnerStatus::pullPasses);
    if (hydrate && r.ok()) {
        std::lock_guard<std::mutex> lock(m_);
        ++st_.hydratePasses;
        st_.hydrated = r.value.hydrated;
        st_.hydrateRefused = r.value.refused;
    }
    // What the pull wrote is in the watcher's queue now: take it in, and drop the echo.
    serviceWatcher(clock_->nowMs());
    absorb(watcher_->take(), clock_->nowMs());
    adoptPulled();
    ownWrites_.clear();
    if (!r.ok()) return failed(r.status, now);
    if (r.value.paused) {
        fullScan_ = true;
        return;
    }
    const bool again = r.value.noRoom > 0 || r.value.failed > 0;
    succeeded(again);
    pullOk(r.value);
    if (again) softRetry(now);
    finishPass();
}

// A pull that finished but left files undone (no room, damaged pieces): try again later, backing off,
// without calling it a failure of the connection.
void SyncRunner::softRetry(int64_t now) {
    backoffMs_ = backoffMs_ == 0 ? opt_.backoffStartMs : std::min(backoffMs_ * 2, opt_.backoffMaxMs);
    retryAt_ = now + backoffMs_;
    fullScan_ = true;
    std::lock_guard<std::mutex> lock(m_);
    st_.retryAtMs = retryAt_;
}

void SyncRunner::finishPass(bool announce) {
    const uint64_t known = device_->knownFileCount();
    {
        std::lock_guard<std::mutex> lock(m_);
        st_.filesKnown = known;
    }
    if (announce) emit();
}

void SyncRunner::updateInUse() {
    std::lock_guard<std::mutex> lock(m_);
    auto &p = st_.problems;
    p.erase(std::remove_if(p.begin(), p.end(), [](const Problem &q) { return q.kind == ProblemKind::FileInUse; }), p.end());
    for (const std::string &path : ignoredBusy_) {
        Problem q;
        q.kind = ProblemKind::FileInUse;
        q.path = path;
        p.push_back(q);
    }
}

// The first sync after a start, and the one after any failure or stop: everything, in order, so nothing
// that a stopped or failed pass left is forgotten.
void SyncRunner::fullSync(int64_t now) {
    if (!beginPass(true, 0, 0)) return;  // fullScan_ stays set
    Result<PublishSummary> a = device_->publish(ignoredBusy_);
    endPass(a.ok() && !a.value.paused);  // the pull of this full sync follows
    bump(&RunnerStatus::publishPasses);
    if (!a.ok()) return failed(a.status, now);
    if (a.value.paused) return;
    publishOk(a.value);
    if (a.value.held) {  // the folder is empty where files are recorded: no Delete was journaled (new files went out), and nothing is pulled
        succeeded();
        endPass(false);
        setEmptyHeld(a.value.heldFiles);
        return;  // (fullScan_ stays set: when the hold ends, everything is looked at once more)
    }
    if (emptyHeld_) clearEmptyHeld();
    // What was waiting has been looked at; what is still in use stays on the list (it was left out).
    for (auto it = dirty_.begin(); it != dirty_.end();) {
        if (ignoredBusy_.count(it->first)) {
            ++it;
        } else {
            markDirtyDrop(it->first);
            it = dirty_.erase(it);
        }
    }
    updateInUse();
    if (emptyBeforePull()) { endPass(false); return; }  // lost since the publish
    if (!beginPass(false, 0, 0)) return;  // fullScan_ stays set: the pull is made when this starts again
    ownWrites_.clear();
    Result<PullSummary> b = device_->pull();
    endPass();
    bump(&RunnerStatus::pullPasses);
    serviceWatcher(clock_->nowMs());
    absorb(watcher_->take(), clock_->nowMs());
    adoptPulled();
    ownWrites_.clear();
    if (!b.ok()) return failed(b.status, now);
    if (b.value.paused) return;
    const bool again = b.value.noRoom > 0 || b.value.failed > 0;
    succeeded(again);
    pullOk(b.value);
    fullScan_ = false;
    if (again) softRetry(now);
    sched_ = PollSchedule(clock_->nowMs());
    {
        std::lock_guard<std::mutex> lock(m_);
        everSynced_ = true;
    }
    finishPass();
}

// Whether the changed files have been still long enough to publish; `next` is when to look again.
bool SyncRunner::publishDue(int64_t now, int64_t &next) {
    bool settled = false, unsettled = false;
    for (auto &kv : dirty_) {
        const Dirty &d = kv.second;
        if (now - d.last >= opt_.settleMs) {
            settled = true;
            continue;
        }
        if (!d.folderLevel && now - d.first >= opt_.busyLimitMs) {
            // Changing without rest for the busy limit: in use. It does not hold up the rest.
            if (ignoredBusy_.insert(kv.first).second) {
                updateInUse();
                emit();
            }
            next = std::min(next, d.last + opt_.settleMs);
            continue;
        }
        unsettled = true;
        next = std::min(next, d.last + opt_.settleMs);
        if (!d.folderLevel) next = std::min(next, d.first + opt_.busyLimitMs);
    }
    // A busy file that has been still long enough is an ordinary changed file again.
    bool released = false;
    for (auto it = ignoredBusy_.begin(); it != ignoredBusy_.end();) {
        auto d = dirty_.find(*it);
        if (d == dirty_.end() || now - d->second.last >= opt_.settleMs) {
            it = ignoredBusy_.erase(it);
            released = true;
        } else {
            ++it;
        }
    }
    if (released) updateInUse();
    return settled && !unsettled;
}

void SyncRunner::setRootLost(bool lost) {
    rootLost_ = lost;
    heldStepMs_ = 0;  // gone or back: the held looks start over
    if (lost) {
        emptyHeld_ = false;  // a folder that is gone is a worse thing than one that is empty
        forgetClick();
        setProblems(ProblemKind::FolderEmpty, {});
        Problem p;
        p.kind = ProblemKind::FolderMissing;
        p.message = "the drive's folder is not there";
        setProblems(ProblemKind::FolderMissing, {p});
    } else {
        setProblems(ProblemKind::FolderMissing, {});
        fullScan_ = true;  // it may have been replaced by anything: everything is looked at, in order
    }
    emit();
}

void SyncRunner::waitUntil(int64_t deadline) {
    clock_->waitUntil(deadline, *watcher_);
    ++wakeUps_;
}

void SyncRunner::loop() {
    {
        std::lock_guard<std::mutex> lock(m_);
        runnerId_ = std::this_thread::get_id();
    }
    bool watching = false;
    fullScan_ = true;
    emptyHeld_ = false;  // (the device says again, at the first publish)
    forgetClick();
    setProblems(ProblemKind::FolderEmpty, {});
    // A pass that ends on an exception (a file call that throws, an allocation that fails) is a failed pass, tried
    // again after the usual wait: it must never end this thread, which would stop the whole program.
    auto guarded = [&](auto &&pass) {
        std::string why;
        try {
            pass();
            return;
        } catch (const std::exception &e) {
            why = e.what();
        } catch (...) {
            why = "an unknown error";
        }
        endPass();
        failed(Status::error(Status::IoError, "a pass stopped on an error: " + why), clock_->nowMs());
    };
    for (;;) {
        runTasks();
        {
            std::lock_guard<std::mutex> lock(m_);
            if (stop_) break;
        }
        int64_t now = clock_->nowMs();
        if (!watching && retryAt_ <= now) {
            watching = watcher_->start();
            if (!watching) failed(Status::error(Status::IoError, "the folder cannot be watched"), now);
            else sched_ = PollSchedule(now);
        }
        if (watching) {
            serviceWatcher(now);
            absorb(watcher_->take(), now);
            // A folder that is gone (or an unmounted disk's empty mount point) says nothing about the files: it is
            // never read as "everything was deleted". Nothing is synced until it is back; then everything is looked at.
            if (watcher_->rootLost() != rootLost_) setRootLost(!rootLost_);
        }
        bool paused, retryNow, recheck;
        int64_t pausedUntil;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (paused_ && pausedUntil_ != 0 && now >= pausedUntil_) {
                paused_ = false;
                pausedUntil_ = 0;
                st_.pausedByUser = false;
                st_.pausedUntilMs = 0;
            }
            paused = paused_;
            pausedUntil = pausedUntil_;
            retryNow = retryNow_;
            retryNow_ = false;
            recheck = recheckNow_;
            recheckNow_ = false;
            if (leaveOutChanged_) {
                leaveOutChanged_ = false;
                fullScan_ = true;
            }
        }
        if (retryNow && !driveTooNew_) retryAt_ = 0;
        if (retryNow && pullRetryAt_ != 0) pullRetryAt_ = now;
        int64_t deadline = INT64_MAX;
        if (paused) {
            if (pausedUntil != 0) deadline = pausedUntil;
            if (!announcedPause_) emit();
            announcedPause_ = true;
        } else if (heldByApp()) {
            {
                std::lock_guard<std::mutex> lock(m_);
                deadline = lastHeldAsk_ + opt_.heldRecheckMs;
            }
            if (!announcedPause_) emit();
            announcedPause_ = true;
        } else if (rootLost_) {
            deadline = INT64_MAX;  // the watcher looks for the folder again by itself and wakes the loop
            // A request to try again (Try Again, a network hint, a resume) was served by the look at the folder at the top of this
            // round; if it is still missing, say so again at once, so the person sees that it was looked at.
            if (retryNow || recheck) emit();
        } else if (!watching || retryAt_ > now) {
            deadline = retryAt_;
        } else if (emptyHeld_) {
            // Held: no pull, no poll, no publish of events. The folder is looked at again by the same publish that held it, now and then
            // (a new mount may hide the old watch), and at once after Try Again or a click on Delete All.
            if (announcedPause_) {
                announcedPause_ = false;
                emit();
            }
            bool click;
            {
                std::lock_guard<std::mutex> lock(m_);
                click = deleteAllNow_;
            }
            if (hydrateAsked()) {
                const std::vector<std::string> want = takeHydrate();
                guarded([&] { doPull(now, &want); });  // (refused, with the reason in the status)
                emit();
                continue;
            }
            if (now >= nextHeldLookMs_ || retryNow || recheck || click) {
                if (retryNow || recheck || click) heldStepMs_ = 0;  // asked by the person or the network: the waits start over
                guarded([&] { heldLook(now); });
                if (retryNow || recheck) emit();  // looked at: say so
                continue;
            }
            deadline = nextHeldLookMs_;
        } else {
            if (announcedPause_) {
                announcedPause_ = false;
                emit();
            }
            bool acted = false;
            int64_t next = INT64_MAX;
            if (skipRetryAt_ != 0 && now >= skipRetryAt_) {
                // Files that could not be read are looked at again: as if the whole folder had changed.
                skipRetryAt_ = 0;
                Dirty d;
                d.first = d.last = now - opt_.settleMs;
                d.folderLevel = true;
                dirty_[std::string()] = d;
                markDirtyAdd(std::string());
            }
            // The policy is read again when the last read is more than 6 hours old (the guard against cleanup needs it); a fresh read costs nothing.
            guarded([&] { refreshPolicy(now); });
            guarded([&] { runCleanup(); });
            if (fullScan_) {
                guarded([&] { fullSync(now); });
                acted = true;
            } else if (publishDue(now, next)) {
                guarded([&] { doPublish(now); });
                acted = true;
            } else if (hydrateAsked()) {
                const std::vector<std::string> want = takeHydrate();
                guarded([&] { doPull(now, &want); });
                acted = true;
            } else if (sched_.pollDue(now)) {
                guarded([&] { doPoll(now); });
                acted = true;
            } else if (pullRetryAt_ != 0 && now >= pullRetryAt_) {
                pullRetryAt_ = 0;  // set again by the pull if a file is still held
                guarded([&] { doPull(now); });
                acted = true;
            }
            if (acted) continue;  // look at everything again before sleeping
            deadline = std::min(next, sched_.nextPollAtMs());
            if (skipRetryAt_ != 0) deadline = std::min(deadline, skipRetryAt_);
            if (pullRetryAt_ != 0) deadline = std::min(deadline, pullRetryAt_);
        }
        if (watching) deadline = std::min(deadline, watcher_->nextServiceMs());
        if (retryAt_ > now) deadline = std::min(deadline, retryAt_);
        if (watching && watcher_->pending()) continue;
        // Never a wait with no length: a deadline already past would spin.
        waitUntil(std::max(deadline, now + 1));
    }
    if (watching) watcher_->stop();
    {
        std::lock_guard<std::mutex> lock(m_);
        for (auto &t : tasks_) t->done = true;  // not run: the runner is ending
        tasks_.clear();
    }
    taskCv_.notify_all();
}

}  // namespace jd
