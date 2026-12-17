#include "emblemmarks.h"

#include "leaveout.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>

namespace jd {

namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

constexpr uintmax_t kJournalMaxBytes = 4u << 20;   // a journal over this is not read (20,000 marks take about 2 MB), nor is a line over kJournalLineMax
constexpr size_t kJournalLineMax = 4096;
constexpr int kDeadAfterFailures = 50;   // this many failed writes in a row, none between: the backend is not working (no session bus, say). A path that is gone never counts.

std::string escaped(const std::string &s)
{
    std::string o;
    for (char c : s) {
        if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') o += "\\r";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    return o;
}

std::string unescaped(const std::string &s)
{
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[++i];
            o += n == 'n' ? '\n' : n == 'r' ? '\r' : n == 't' ? '\t' : n;
        } else {
            o += s[i];
        }
    }
    return o;
}

// A path relative to the drive's folder, as the journal and the runner write it: "/" between names, "" is the folder itself. Nothing else is let
// through: no leading "/", no empty, "." or ".." name, no NUL.
bool validRelative(const std::string &rel)
{
    if (rel.empty()) return true;
    if (rel[0] == '/' || rel.find('\0') != std::string::npos) return false;
    size_t from = 0;
    for (;;) {
        const size_t slash = rel.find('/', from);
        const std::string part = rel.substr(from, slash == std::string::npos ? std::string::npos : slash - from);
        if (part.empty() || part == "." || part == "..") return false;
        if (slash == std::string::npos) return true;
        from = slash + 1;
    }
}

bool underRoot(const fs::path &real, const fs::path &root)
{
    auto r = root.begin();
    auto p = real.begin();
    for (; r != root.end(); ++r, ++p)
        if (p == real.end() || *p != *r) return false;
    return true;
}

// Cancels the backend's call that has run too long: one thread, armed before a call and disarmed after it.
class Watchdog {
public:
    explicit Watchdog(EmblemBackend &backend) : m_backend(backend), m_thread([this] { loop(); }) {}
    ~Watchdog()
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            m_quit = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }
    void arm(int ms)
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            m_deadline = Clock::now() + std::chrono::milliseconds(ms);
            if (m_capped) m_deadline = std::min(m_deadline, m_cap);
            m_armed = true;
            ++m_generation;
        }
        m_cv.notify_all();
    }
    // No call may run past `at`: the one running now, and every one after, is cancelled then.
    void cap(Clock::time_point at)
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            m_cap = at;
            m_capped = true;
            if (m_armed) m_deadline = std::min(m_deadline, m_cap);
            ++m_generation;
        }
        m_cv.notify_all();
    }
    void disarm()
    {
        std::lock_guard<std::mutex> lock(m_m);
        m_armed = false;
    }

private:
    void loop()
    {
        std::unique_lock<std::mutex> lock(m_m);
        while (!m_quit) {
            if (!m_armed) {
                m_cv.wait(lock);
                continue;
            }
            const auto deadline = m_deadline;
            const uint64_t generation = m_generation;
            if (m_cv.wait_until(lock, deadline, [&] { return m_quit || !m_armed || m_generation != generation; })) continue;
            // A cancel that arrives before the backend has started its call finds nothing to cancel and is lost, so it is sent
            // again every 20 ms until the call returns and disarm() is called.
            m_deadline = Clock::now() + std::chrono::milliseconds(20);
            lock.unlock();
            m_backend.cancel();
            lock.lock();
        }
    }

    EmblemBackend &m_backend;
    std::mutex m_m;
    std::condition_variable m_cv;
    Clock::time_point m_deadline;
    uint64_t m_generation = 0;
    Clock::time_point m_cap;
    bool m_armed = false, m_quit = false, m_capped = false;
    std::thread m_thread;   // (last: it starts when the rest is ready)
};

// The worker of one drive that ended last, by the drive's folder: a worker for the same folder begins when the one before it is over (a drive that
// is stopped and started again, say), so two never write the same marks or the same journal at once.
std::mutex &lastMutex()
{
    static std::mutex m;
    return m;
}
std::map<std::string, std::shared_future<void>> &lastWorkers()
{
    static std::map<std::string, std::shared_future<void>> m;
    return m;
}

}  // namespace

// The worker: one thread that does everything but the first look at the runner's news: reads the journal, walks the folders, works out what each
// path should show, writes the marks in batches, and takes them off at the end. It owns all it keeps; the other threads hand it things (the inbox,
// under m_m) and read its counters. The thread holds the worker, so a worker whose owner let go of it (the program is leaving) can end by itself.
class MarkWorker : public std::enable_shared_from_this<MarkWorker> {
public:
    struct Walk {
        std::set<std::string> folders, files;
    };

    MarkWorker(std::unique_ptr<EmblemBackend> backend, const MarkSettings &settings, std::string root, std::string journalPath, std::vector<std::string> leaveOut)
        : m_backend(std::move(backend)), m_s(settings), m_root(std::move(root)), m_journalPath(std::move(journalPath)), m_leaveOut(std::move(leaveOut))
    {
        m_index.setLeaveOut(m_leaveOut);
        m_done = m_donePromise.get_future().share();
    }

    void start()
    {
        {
            std::lock_guard<std::mutex> lock(lastMutex());
            auto it = lastWorkers().find(m_root);
            if (it != lastWorkers().end()) m_before = it->second;
            lastWorkers()[m_root] = m_done;
        }
        m_walkNeeded = true;
        std::thread([self = shared_from_this()] { self->run(); }).detach();
    }
    void post(const MarkSnapshot &snapshot, int64_t nowMs)
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            m_inSnapshot = snapshot;
            m_inNowMs = nowMs;
            m_inSnapshotNew = true;
        }
        m_work.notify_one();
    }
    void setLeaveOut(std::vector<std::string> names)
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            m_inLeaveOut = std::move(names);
            m_inLeaveOutNew = true;
        }
        m_work.notify_one();
    }
    // Returns at once. The worker ends by itself (taking marks off first, for at most the deadline, when `remove`).
    void stop(bool remove)
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            if (m_stop != Stop::No) return;
            m_stop = remove ? Stop::Remove : Stop::Keep;
            m_hardDeadline = Clock::now() + std::chrono::milliseconds(m_s.quitDeadlineMs);
            m_stopFlag = true;
            if (m_watchdog) m_watchdog->cap(m_hardDeadline);   // (a call that is running now is cut off at the deadline)
        }
        m_work.notify_all();
    }
    bool waitStopped(int maxMs) { return m_done.wait_for(std::chrono::milliseconds(maxMs)) == std::future_status::ready; }
    void waitIdle()
    {
        std::unique_lock<std::mutex> lock(m_m);
        m_idle.wait(lock, [this] { return idleLocked() || m_dead || m_exited; });
    }
    std::map<std::string, std::string> shown()
    {
        std::lock_guard<std::mutex> lock(m_m);
        return std::map<std::string, std::string>(m_shown.begin(), m_shown.end());
    }
    uint64_t written() const { return m_written; }
    uint64_t unchanged() const { return m_unchanged; }
    uint64_t failed() const { return m_failedCount; }
    uint64_t queued() const { return m_queued; }
    uint64_t walks() const { return m_walks; }
    uint64_t refused() const { return m_refused; }
    uint64_t gone() const { return m_gone; }

private:
    enum class Stop { No, Keep, Remove };

    bool idleLocked() const { return !m_busy && m_orderCount == 0 && !m_inSnapshotNew && !m_inLeaveOutNew && !m_walkNeeded; }

    void run()
    {
        if (m_before.valid()) m_before.wait();
        {
            Watchdog watchdog(*m_backend);
            {
                std::lock_guard<std::mutex> lock(m_m);
                m_watchdog = &watchdog;
                if (m_stop != Stop::No) watchdog.cap(m_hardDeadline);
            }
            work();
            std::lock_guard<std::mutex> lock(m_m);
            m_watchdog = nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(m_m);
            m_exited = true;
            m_idle.notify_all();
        }
        m_donePromise.set_value();
    }

    void work()
    {
        std::error_code ec;
        m_rootReal = fs::canonical(fs::u8path(m_root), ec);   // (empty when the folder is not there: no mark is written then)
        loadJournal();
        writeJournal();   // (the log of earlier runs becomes one line for each mark)
        if (!m_journalPath.empty()) m_journal.open(m_journalPath, std::ios::app | std::ios::binary);
        for (;;) {
            std::unique_lock<std::mutex> lock(m_m);
            m_work.wait(lock, [this] { return m_stop != Stop::No || m_inSnapshotNew || m_inLeaveOutNew || m_walkNeeded || !m_order.empty(); });
            if (m_stop != Stop::No) break;
            m_busy = true;
            bool replan = false, walk = m_walkNeeded;
            std::optional<std::vector<std::string>> leaveOut;
            if (m_inLeaveOutNew) {
                leaveOut = std::move(m_inLeaveOut);
                m_inLeaveOutNew = false;
                walk = true;
            }
            if (m_inSnapshotNew) {
                m_snapshot = std::move(m_inSnapshot);
                m_nowMs = m_inNowMs;
                m_inSnapshotNew = false;
                m_haveSnapshot = true;
                replan = true;
            }
            lock.unlock();
            if (leaveOut) {
                m_leaveOut = std::move(*leaveOut);
                m_index.setLeaveOut(m_leaveOut);
                replan = true;
            }
            if (walk) {
                Walk w = takeWalk();
                if (m_stopFlag) break;   // (a walk that was cut short is not used)
                m_folders = std::move(w.folders);
                m_files = std::move(w.files);
                m_gaveUp.clear();
                m_lastWalkMs = m_nowMs;
                m_walked = true;
                ++m_walks;
                lock.lock();
                m_walkNeeded = false;
                lock.unlock();
                replan = true;
            }
            if (replan && m_haveSnapshot) plan();
            const bool wrote = writeBatch();
            lock.lock();
            m_orderCount = m_order.size();
            m_busy = false;
            if (idleLocked() || m_dead) m_idle.notify_all();
            // A rest between batches, cut short when the program is ending.
            if (wrote && m_orderCount > 0 && m_stop == Stop::No && m_s.batchGapMs > 0)
                m_work.wait_for(lock, std::chrono::milliseconds(m_s.batchGapMs), [this] { return m_stop != Stop::No; });
        }
        Stop how;
        {
            std::lock_guard<std::mutex> lock(m_m);
            how = m_stop;
            m_busy = how != Stop::No;
        }
        if (how == Stop::Remove) removeAll();
        if (m_journal.is_open()) m_journal.close();
        writeJournal();
    }

    // What a path should show (relative; "" is the drive's folder): its place in the order the marks are given in, and its emblem.
    std::string emblemFor(Mark m) const
    {
        switch (m) {
        case Mark::InSync: return m_s.emblemSynced;
        case Mark::Waiting: case Mark::Syncing: return m_s.emblemSyncing;
        case Mark::Attention: case Mark::Problem: return m_s.emblemProblem;
        default: return std::string();
        }
    }

    void put(const std::string &rel, const std::string &emblem)
    {
        if (m_dead) return;
        ++m_queued;
        if (m_pending.emplace(rel, emblem).second) m_order.push_back(rel);
        else m_pending[rel] = emblem;
    }

    // One look: what each path should show, against what is shown.
    void plan()
    {
        const MarkSnapshot &snapshot = m_snapshot;
        m_index.update(snapshot);
        // A pull may have brought folders from another computer: look again (not more often than the gap, and only when nothing runs).
        if (snapshot.pullPasses != m_lastPulls) {
            m_lastPulls = snapshot.pullPasses;
            m_pullSeen = true;
        }
        if (m_pullSeen && m_index.settled() && m_nowMs - m_lastWalkMs >= m_s.rescanGapMs) {
            std::lock_guard<std::mutex> lock(m_m);
            if (!m_walkNeeded) {
                m_pullSeen = false;
                m_walkNeeded = true;
            }
        }
        // Folders above a path that is listed exist, whatever the last walk saw.
        m_folders.insert(std::string());
        for (const auto &kv : m_index.listed()) {
            const std::string &p = kv.first;
            for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) m_folders.insert(p.substr(0, slash));
        }

        // What each path should show: trouble first, then folders in sync, then files in sync, up to the cap.
        std::unordered_map<std::string, std::string> want;
        auto room = [&] { return want.size() < m_s.maxMarks; };
        for (const auto &kv : m_index.listed()) {
            const Mark m = m_index.markOf(kv.first);
            if (m >= Mark::Waiting && m < Mark::LeftOut && room()) want[kv.first] = emblemFor(m);
        }
        for (const std::string &f : m_folders) {
            const Mark m = m_index.markOf(f);
            if (m >= Mark::Waiting && m < Mark::LeftOut && room()) want[f] = emblemFor(m);
        }
        for (const std::string &f : m_folders) {
            if (!room()) break;
            if (m_index.markOf(f) == Mark::InSync) want[f] = emblemFor(Mark::InSync);
        }
        if (m_s.scope == MarkSettings::Scope::EveryFile && m_index.settled()) {
            for (const std::string &f : m_files) {
                if (!room()) break;
                if (!want.count(f) && m_index.markOf(f) == Mark::InSync) want[f] = emblemFor(Mark::InSync);
            }
        }
        for (const auto &kv : want) {
            auto it = m_shown.find(kv.first);
            if (it != m_shown.end() && it->second == kv.second) continue;
            if (m_gaveUp.count(kv.first)) continue;
            put(kv.first, kv.second);
            m_shown[kv.first] = kv.second;
        }
        // What no longer fits comes off, but only when "not listed" means "in sync".
        if (m_index.settled()) {
            for (auto it = m_shown.begin(); it != m_shown.end();) {
                if (want.count(it->first)) {
                    ++it;
                    continue;
                }
                put(it->first, std::string());
                it = m_shown.erase(it);
            }
            // Once, at the start, when the folders have been walked and the news is whole: nothing is taken on trust from earlier runs (a mark may
            // have been written that the journal does not hold, or listed that is not there). Our emblem comes off every folder the walk found
            // (and every file, with every file marked) and every path the journal holds, wherever it is not wanted now; what is wanted was put above.
            if (!m_reconciled && m_walked) {
                m_reconciled = true;
                auto consider = [&](const std::string &p) {
                    if (!want.count(p) && !m_shown.count(p)) put(p, std::string());
                };
                for (const std::string &f : m_folders) consider(f);
                for (const std::string &f : m_files) consider(f);
                for (const auto &kv : m_marked) consider(kv.first);
            }
        }
    }

    enum class Outcome { Wrote, Unchanged, Failed, Refused, Gone };

    // The absolute path to give the backend for `rel` (in `abs`; nothing is returned then), or why not: Refused (the path is not one under the drive's folder that is a plain folder
    // or file: a name that goes up or out, a link on the way or at the end) or Gone (it is not there). A mark is only ever written to a place
    // that was looked at here, name by name, and found to be no link, and whose real parent folder is inside the drive's folder.
    std::optional<Outcome> resolve(const std::string &rel, std::string &abs) const
    {
        if (!validRelative(rel) || m_rootReal.empty()) return Outcome::Refused;
        abs = m_root;
        if (rel.empty()) return std::nullopt;
        size_t from = 0;
        for (;;) {
            const size_t slash = rel.find('/', from);
            const bool last = slash == std::string::npos;
            abs += "/" + rel.substr(from, last ? std::string::npos : slash - from);
            std::error_code ec;
            const fs::file_status st = fs::symlink_status(fs::u8path(abs), ec);
            if (ec || st.type() == fs::file_type::not_found) return ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory ? Outcome::Refused : Outcome::Gone;
            if (fs::is_symlink(st) || (!last && !fs::is_directory(st))) return Outcome::Refused;
            if (last) break;
            from = slash + 1;
        }
        std::error_code ec;
        const fs::path parent = fs::canonical(fs::u8path(abs).parent_path(), ec);
        if (ec || !underRoot(parent, m_rootReal)) return Outcome::Refused;
        return std::nullopt;
    }

    // One call to the backend (cancelled if it takes longer than `timeoutMs`), for a path that was checked first.
    Outcome applyOne(const std::string &rel, const std::string &emblem, int timeoutMs)
    {
        std::string abs;
        if (const std::optional<Outcome> refused = resolve(rel, abs)) return *refused;
        if (m_watchdog) m_watchdog->arm(std::max(1, timeoutMs));
        const EmblemBackend::Result r = m_backend->apply(abs, emblem);
        if (m_watchdog) m_watchdog->disarm();
        if (r == EmblemBackend::Result::Wrote) return Outcome::Wrote;
        if (r == EmblemBackend::Result::Unchanged) return Outcome::Unchanged;
        // A call that failed on a path that is gone now (deleted or moved since it was looked at) says nothing about the system's marks.
        std::error_code ec;
        const fs::file_status st = fs::symlink_status(fs::u8path(abs), ec);
        if (st.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) return Outcome::Gone;
        return Outcome::Failed;
    }

    // Counts what came of a call; true when the backend should be given up on.
    bool count(Outcome r)
    {
        switch (r) {
        case Outcome::Wrote: ++m_written; break;
        case Outcome::Unchanged: ++m_unchanged; break;
        case Outcome::Failed: ++m_failedCount; break;
        case Outcome::Refused: ++m_refused; break;   // (refused and gone paths are not the system's failures: the count of failures in a row is left as it is)
        case Outcome::Gone: ++m_gone; break;
        }
        if (r == Outcome::Failed) ++m_streak;
        else if (r == Outcome::Wrote || r == Outcome::Unchanged) m_streak = 0;
        return m_streak >= kDeadAfterFailures;
    }

    // A mark that may be on the disk: in the journal before the call that writes it, and out of it only after a call that took it off (or found the
    // path gone) says so. A removal that failed, or that a quit cut short, stays in it, and the next start takes it off.
    void noteMarked(const std::string &rel, const std::string &emblem)
    {
        auto it = m_marked.find(rel);
        if (it != m_marked.end() && it->second == emblem) return;
        m_marked[rel] = emblem;
        if (m_journal.is_open()) m_journal << emblem << '\t' << escaped(rel) << '\n';
    }
    void forgetMarked(const std::string &rel)
    {
        if (m_marked.erase(rel) == 0) return;
        if (m_journal.is_open()) m_journal << "-\t" << escaped(rel) << '\n';
    }

    // One batch of the writes and removals waiting; true when it wrote anything (the rest between batches is for the system's sake, so a batch
    // of looks that found everything right needs none).
    bool writeBatch()
    {
        if (m_order.empty()) return false;
        std::vector<std::pair<std::string, std::string>> batch;
        const size_t n = std::max<size_t>(1, size_t(m_s.batchSize));
        while (batch.size() < n && !m_order.empty()) {
            const std::string rel = m_order.front();
            m_order.pop_front();
            auto it = m_pending.find(rel);
            if (it == m_pending.end()) continue;
            batch.emplace_back(rel, it->second);
            m_pending.erase(it);
        }
        for (const auto &j : batch)
            if (!j.second.empty()) noteMarked(j.first, j.second);
        if (m_journal.is_open()) m_journal.flush();   // (before the calls: a mark that is written is always in the journal; it may hold one that was not)
        bool dead = false, wrote = false;
        for (const auto &j : batch) {
            const Outcome r = applyOne(j.first, j.second, m_s.callTimeoutMs);
            wrote = wrote || r == Outcome::Wrote;
            if (j.second.empty()) {
                if (r != Outcome::Failed) forgetMarked(j.first);
            } else if (r != Outcome::Wrote && r != Outcome::Unchanged) {
                m_shown.erase(j.first);
                m_gaveUp.insert(j.first);
                if (r != Outcome::Failed) forgetMarked(j.first);   // (never written, or the path is gone)
            }
            if (count(r)) {
                dead = true;
                break;
            }
        }
        if (m_journal.is_open()) m_journal.flush();
        if (dead) {
            m_pending.clear();
            m_order.clear();
            std::lock_guard<std::mutex> lock(m_m);
            m_dead = true;
        }
        return wrote;
    }

    // The end of a quit that takes marks off: every path that may have a mark, until the deadline. Marks that show trouble go first (they say
    // something untrue the moment the program is gone), then the checks. What is not reached stays in the journal for the next start.
    void removeAll()
    {
        std::vector<std::string> todo;
        for (int pass = 0; pass < 2; ++pass)
            for (const auto &kv : m_marked)
                if ((kv.second == m_s.emblemSynced) == (pass == 1)) todo.push_back(kv.first);
        m_order.clear();
        m_pending.clear();
        Clock::time_point deadline;
        {
            std::lock_guard<std::mutex> lock(m_m);
            deadline = m_hardDeadline;
        }
        for (const std::string &rel : todo) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) break;
            const Outcome r = applyOne(rel, std::string(), int(std::min<long long>(left, m_s.callTimeoutMs)));
            if (r != Outcome::Failed) {
                m_shown.erase(rel);
                forgetMarked(rel);
            }
            if (count(r)) break;
        }
    }

    // The journal's first line says whose it is: "#root=<the drive's folder>". A journal of another folder (or none, or a damaged one, or one over the
    // size cap) is not used and not applied to this drive; a line whose path is not a plain relative path is skipped.
    void loadJournal()
    {
        if (m_journalPath.empty()) return;
        std::error_code ec;
        const uintmax_t size = fs::file_size(fs::u8path(m_journalPath), ec);
        if (ec || size > kJournalMaxBytes) return;
        std::ifstream in(m_journalPath, std::ios::binary);
        std::string line;
        if (!std::getline(in, line) || line != "#root=" + escaped(m_root)) return;
        std::unordered_map<std::string, std::string> marks;
        while (std::getline(in, line)) {
            if (line.size() > kJournalLineMax) continue;
            const size_t tab = line.find('\t');
            if (tab == std::string::npos || tab == 0) continue;
            const std::string emblem = line.substr(0, tab), path = unescaped(line.substr(tab + 1));
            if (!validRelative(path)) continue;
            if (emblem == "-") marks.erase(path);
            else marks[path] = emblem;
        }
        m_marked = std::move(marks);
    }

    void writeJournal()
    {
        if (m_journalPath.empty()) return;
        const std::string tmp = m_journalPath + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
            out << "#root=" << escaped(m_root) << '\n';
            for (const auto &kv : m_marked) out << kv.second << '\t' << escaped(kv.first) << '\n';
            if (!out) return;
        }
        std::error_code ec;
        fs::rename(fs::u8path(tmp), fs::u8path(m_journalPath), ec);
    }

    // Folders (and, if wanted, files) of the drive's folder, relative, without links, the engine's own ".jd-" names, and Leave Out names.
    // Ends early, with what it has, when the worker is told to stop (the caller then drops it).
    Walk takeWalk()
    {
        const bool wantFiles = m_s.scope == MarkSettings::Scope::EveryFile;
        const size_t limit = m_s.maxMarks * 2;
        Walk w;
        w.folders.insert(std::string());
        const LeaveOutList left(m_leaveOut);
        std::vector<std::pair<fs::path, std::string>> todo;
        todo.emplace_back(fs::u8path(m_root), std::string());
        while (!todo.empty() && !m_stopFlag) {
            auto [dir, rel] = todo.back();
            todo.pop_back();
            std::error_code ec;
            for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end && !m_stopFlag; it.increment(ec)) {
                const std::string name = it->path().filename().u8string();
                if (name.compare(0, 4, ".jd-") == 0 || left.matches(name)) continue;
                std::error_code e2;
                const fs::file_status st = it->symlink_status(e2);
                if (e2) continue;
                const std::string child = rel.empty() ? name : rel + "/" + name;
                if (fs::is_directory(st)) {
                    if (w.folders.size() < limit) w.folders.insert(child);
                    todo.emplace_back(it->path(), child);
                } else if (wantFiles && fs::is_regular_file(st) && w.files.size() < limit) {
                    w.files.insert(child);
                }
            }
        }
        return w;
    }

    std::unique_ptr<EmblemBackend> m_backend;
    MarkSettings m_s;
    std::string m_root, m_journalPath;
    std::vector<std::string> m_leaveOut;
    std::shared_future<void> m_before, m_done;
    std::promise<void> m_donePromise;

    // The inbox and the flags the other threads read: under m_m.
    std::mutex m_m;
    std::condition_variable m_work, m_idle;
    MarkSnapshot m_inSnapshot;
    int64_t m_inNowMs = 0;
    std::vector<std::string> m_inLeaveOut;
    bool m_inSnapshotNew = false, m_inLeaveOutNew = false, m_walkNeeded = false, m_busy = false, m_dead = false, m_exited = false;
    size_t m_orderCount = 0;
    Stop m_stop = Stop::No;
    Clock::time_point m_hardDeadline;
    std::atomic<bool> m_stopFlag{false};

    // The worker thread's own.
    fs::path m_rootReal;
    Watchdog *m_watchdog = nullptr;   // (under m_m: stop() reaches it from another thread)
    MarkIndex m_index;
    MarkSnapshot m_snapshot;
    int64_t m_nowMs = 0, m_lastWalkMs = 0;
    uint64_t m_lastPulls = 0;
    bool m_pullSeen = false, m_haveSnapshot = false;
    std::ofstream m_journal;
    std::deque<std::string> m_order;
    std::unordered_map<std::string, std::string> m_pending;
    std::unordered_map<std::string, std::string> m_shown;   // path -> emblem written (or on its way) in this run; read by shown() under m_m, once idle
    std::unordered_map<std::string, std::string> m_marked;  // the journal's: every path that may have a mark of ours, from this and earlier runs
    bool m_walked = false, m_reconciled = false;
    std::set<std::string> m_gaveUp;                          // writes that failed: not tried again until the next walk
    std::set<std::string> m_folders, m_files;                // what the last walk found, and folders seen since
    int m_streak = 0;
    std::atomic<uint64_t> m_written{0}, m_unchanged{0}, m_failedCount{0}, m_queued{0}, m_walks{0}, m_refused{0}, m_gone{0};
};

FileMarks::FileMarks(Options options, QObject *parent) : QObject(parent), m_o(std::move(options))
{
    if (m_o.backend)
        m_worker = std::make_shared<MarkWorker>(std::move(m_o.backend), m_o.settings, m_o.folder, m_o.journalPath, m_o.leaveOut);
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (m_o.source) refresh(m_o.source(), m_clock.elapsed());
    });
}

FileMarks::~FileMarks()
{
    stop(false);
}

std::unique_ptr<FileMarks> FileMarks::forDrive(const std::string &folder, const std::string &stateFolder, const std::vector<std::string> &leaveOut,
                                               std::function<MarkSnapshot()> source, const MarkSettings &settings)
{
    Options o;
    o.folder = folder;
    if (!stateFolder.empty()) o.journalPath = stateFolder + "/file-marks.journal";
    o.leaveOut = leaveOut;
    o.settings = settings;
    o.source = std::move(source);
    o.backend = makeSystemEmblemBackend({settings.emblemSynced, settings.emblemSyncing, settings.emblemProblem});
    if (!o.backend) return nullptr;
    return std::make_unique<FileMarks>(std::move(o));
}

void FileMarks::start()
{
    if (!m_worker || m_started || m_stopped) return;
    m_started = true;
    m_clock.start();
    m_worker->start();
}

void FileMarks::poke()
{
    if (!m_worker || m_stopped || !m_started) return;
    if (!m_timer.isActive()) m_timer.start(m_o.settings.updateGapMs);
}

void FileMarks::refresh(const MarkSnapshot &snapshot, int64_t nowMs)
{
    if (!m_worker || !m_started || m_stopped) return;
    m_worker->post(snapshot, nowMs);
}

void FileMarks::setLeaveOut(const std::vector<std::string> &leaveOut)
{
    m_o.leaveOut = leaveOut;
    if (m_worker && m_started && !m_stopped) m_worker->setLeaveOut(leaveOut);
}

void FileMarks::stop(bool removeMarks)
{
    if (m_stopped) return;
    m_stopped = true;
    m_timer.stop();
    if (m_worker && m_started) m_worker->stop(removeMarks);
}

bool FileMarks::waitStopped(int maxMs)
{
    return !m_worker || !m_started || m_worker->waitStopped(maxMs);
}

void FileMarks::waitIdle()
{
    if (m_worker && m_started) m_worker->waitIdle();
}

std::map<std::string, std::string> FileMarks::shown() const
{
    return m_worker && m_started ? m_worker->shown() : std::map<std::string, std::string>();
}

FileMarks::Counts FileMarks::counts() const
{
    Counts c;
    if (m_worker) {
        c.written = m_worker->written();
        c.unchanged = m_worker->unchanged();
        c.failed = m_worker->failed();
        c.queued = m_worker->queued();
        c.walks = m_worker->walks();
        c.refused = m_worker->refused();
        c.gone = m_worker->gone();
    }
    return c;
}

}  // namespace jd
