#include "emblemmarks.h"

#include "leaveout.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>

namespace jd {

namespace fs = std::filesystem;

namespace {

constexpr int kDeadAfterFailures = 50;   // this many failed writes in a row, none between: the backend is not working (no session bus, say)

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

}  // namespace

// The worker: one thread that walks folders and writes marks, a batch at a time.
class MarkWorker {
public:
    struct Walk {
        std::set<std::string> folders, files;
    };
    struct Failure {
        std::string path, emblem;
    };

    MarkWorker(std::unique_ptr<EmblemBackend> backend, const MarkSettings &settings, std::string root, std::string journalPath, std::vector<std::string> leaveOut)
        : m_backend(std::move(backend)), m_s(settings), m_root(std::move(root)), m_journalPath(std::move(journalPath)), m_leaveOut(leaveOut)
    {
    }
    ~MarkWorker() { finish(false); }

    void start()
    {
        if (!m_journalPath.empty()) m_journal.open(m_journalPath, std::ios::app | std::ios::binary);
        m_thread = std::thread([this] { run(); });
    }
    void put(const std::string &rel, const std::string &emblem)
    {
        std::lock_guard<std::mutex> lock(m_m);
        if (m_dead || m_stopping) return;
        if (m_pending.emplace(rel, emblem).second) m_order.push_back(rel);
        else m_pending[rel] = emblem;
        m_work.notify_one();
    }
    void dropPending()
    {
        std::lock_guard<std::mutex> lock(m_m);
        m_pending.clear();
        m_order.clear();
    }
    void requestWalk(bool wantFiles, size_t limit)
    {
        std::lock_guard<std::mutex> lock(m_m);
        m_walkReq = true;
        m_wantFiles = wantFiles;
        m_limit = limit;
        m_work.notify_one();
    }
    std::optional<Walk> takeWalk()
    {
        std::lock_guard<std::mutex> lock(m_m);
        std::optional<Walk> out = std::move(m_walkOut);
        m_walkOut.reset();
        return out;
    }
    std::vector<Failure> takeFailed()
    {
        std::lock_guard<std::mutex> lock(m_m);
        std::vector<Failure> out;
        out.swap(m_failed);
        return out;
    }
    void waitIdle()
    {
        std::unique_lock<std::mutex> lock(m_m);
        m_idle.wait(lock, [this] { return (m_order.empty() && !m_walkReq && !m_busy) || m_dead; });
    }
    // Ends the thread: after the writes still waiting (drain), or at once. No gaps between batches from here on.
    void finish(bool drain)
    {
        {
            std::lock_guard<std::mutex> lock(m_m);
            if (!drain) {
                m_pending.clear();
                m_order.clear();
            }
            m_stopping = true;
            m_work.notify_all();
        }
        if (m_thread.joinable()) m_thread.join();
        if (m_journal.is_open()) m_journal.close();
    }
    uint64_t written() const { return m_written; }
    uint64_t unchanged() const { return m_unchanged; }
    uint64_t failed() const { return m_failedCount; }

private:
    void run()
    {
        for (;;) {
            std::unique_lock<std::mutex> lock(m_m);
            m_work.wait(lock, [this] { return m_stopping || m_walkReq || !m_order.empty(); });
            if (m_walkReq && !m_stopping) {
                const bool files = m_wantFiles;
                const size_t limit = m_limit;
                m_busy = true;
                lock.unlock();
                Walk w = walk(files, limit);
                lock.lock();
                m_walkOut = std::move(w);
                m_walkReq = false;
                m_busy = false;
                m_idle.notify_all();
                continue;
            }
            if (m_order.empty()) {
                if (m_stopping) break;
                continue;
            }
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
            m_busy = true;
            lock.unlock();
            // The journal first: a mark that is written is always in it (it may hold one that was not).
            if (m_journal.is_open()) {
                for (const auto &j : batch) m_journal << (j.second.empty() ? "-" : j.second) << '\t' << escaped(j.first) << '\n';
                m_journal.flush();
            }
            std::vector<Failure> bad;
            for (const auto &j : batch) {
                const std::string abs = j.first.empty() ? m_root : m_root + "/" + j.first;
                const EmblemBackend::Result r = m_backend->apply(abs, j.second);
                if (r == EmblemBackend::Result::Wrote) ++m_written;
                else if (r == EmblemBackend::Result::Unchanged) ++m_unchanged;
                else {
                    ++m_failedCount;
                    bad.push_back({j.first, j.second});
                }
                m_streak = r == EmblemBackend::Result::Failed ? m_streak + 1 : 0;
                if (m_streak >= kDeadAfterFailures) break;
            }
            lock.lock();
            for (Failure &f : bad) m_failed.push_back(std::move(f));
            if (m_streak >= kDeadAfterFailures) {
                m_dead = true;
                m_pending.clear();
                m_order.clear();
            }
            m_busy = false;
            if (m_order.empty() || m_dead) m_idle.notify_all();
            // A rest between batches, cut short when the program is ending.
            if (!m_order.empty() && !m_stopping && m_s.batchGapMs > 0)
                m_work.wait_for(lock, std::chrono::milliseconds(m_s.batchGapMs), [this] { return m_stopping || m_walkReq; });
        }
        std::lock_guard<std::mutex> lock(m_m);
        m_idle.notify_all();
    }

    // Folders (and, if wanted, files) of the drive's folder, relative, without links, the engine's own ".jd-" names, and Leave Out names.
    Walk walk(bool wantFiles, size_t limit)
    {
        Walk w;
        w.folders.insert(std::string());
        const LeaveOutList left(m_leaveOut);
        std::vector<std::pair<fs::path, std::string>> todo;
        todo.emplace_back(fs::u8path(m_root), std::string());
        while (!todo.empty()) {
            auto [dir, rel] = todo.back();
            todo.pop_back();
            std::error_code ec;
            for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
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
    std::ofstream m_journal;
    std::thread m_thread;
    std::mutex m_m;
    std::condition_variable m_work, m_idle;
    std::deque<std::string> m_order;
    std::unordered_map<std::string, std::string> m_pending;
    std::optional<Walk> m_walkOut;
    std::vector<Failure> m_failed;
    bool m_walkReq = false, m_wantFiles = false, m_busy = false, m_stopping = false, m_dead = false;
    size_t m_limit = 0;
    int m_streak = 0;   // worker thread only
    std::atomic<uint64_t> m_written{0}, m_unchanged{0}, m_failedCount{0};
};

FileMarks::FileMarks(Options options, QObject *parent) : QObject(parent), m_o(std::move(options))
{
    m_index.setLeaveOut(m_o.leaveOut);
    if (m_o.backend)
        m_worker = std::make_unique<MarkWorker>(std::move(m_o.backend), m_o.settings, m_o.folder, m_o.journalPath, m_o.leaveOut);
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

std::string FileMarks::emblemFor(Mark m) const
{
    switch (m) {
    case Mark::InSync: return m_o.settings.emblemSynced;
    case Mark::Waiting: case Mark::Syncing: return m_o.settings.emblemSyncing;
    case Mark::Attention: case Mark::Problem: return m_o.settings.emblemProblem;
    default: return std::string();
    }
}

void FileMarks::loadJournal()
{
    if (m_o.journalPath.empty()) return;
    std::ifstream in(m_o.journalPath, std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        const size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0) continue;
        const std::string emblem = line.substr(0, tab), path = unescaped(line.substr(tab + 1));
        if (emblem == "-") m_shown.erase(path);
        else m_shown[path] = emblem;
    }
}

void FileMarks::writeJournal()
{
    if (m_o.journalPath.empty()) return;
    const std::string tmp = m_o.journalPath + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
        for (const auto &kv : m_shown) out << kv.second << '\t' << escaped(kv.first) << '\n';
        if (!out) return;
    }
    std::error_code ec;
    fs::rename(fs::u8path(tmp), fs::u8path(m_o.journalPath), ec);
}

void FileMarks::start()
{
    if (!m_worker || m_started) return;
    m_started = true;
    m_clock.start();
    loadJournal();
    writeJournal();   // (the log of earlier runs becomes one line for each mark)
    m_worker->start();
    m_worker->requestWalk(m_o.settings.scope == MarkSettings::Scope::EveryFile, m_o.settings.maxMarks * 2);
    m_walkAsked = true;
    ++m_walks;
}

void FileMarks::poke()
{
    if (!m_worker || m_stopped || !m_started) return;
    if (!m_timer.isActive()) m_timer.start(m_o.settings.updateGapMs);
}

void FileMarks::enqueue(const std::string &path, const std::string &emblem)
{
    ++m_queued;
    m_worker->put(path, emblem);
}

void FileMarks::refresh(const MarkSnapshot &snapshot, int64_t nowMs)
{
    if (!m_worker || !m_started || m_stopped) return;
    const MarkSettings &set = m_o.settings;
    m_index.update(snapshot);
    for (const MarkWorker::Failure &f : m_worker->takeFailed()) {
        if (f.emblem.empty()) continue;
        m_shown.erase(f.path);
        m_gaveUp.insert(f.path);
    }
    if (std::optional<MarkWorker::Walk> w = m_worker->takeWalk()) {
        m_folders = std::move(w->folders);
        m_files = std::move(w->files);
        m_gaveUp.clear();
        m_walkAsked = false;
        m_lastWalkMs = nowMs;
    }
    // A pull may have brought folders from another computer: look again (not more often than the gap, and only when nothing runs).
    if (snapshot.pullPasses != m_lastPulls) {
        m_lastPulls = snapshot.pullPasses;
        m_pullSeen = true;
    }
    if (m_pullSeen && !m_walkAsked && m_index.settled() && nowMs - m_lastWalkMs >= set.rescanGapMs) {
        m_pullSeen = false;
        m_walkAsked = true;
        m_lastWalkMs = nowMs;
        ++m_walks;
        m_worker->requestWalk(set.scope == MarkSettings::Scope::EveryFile, set.maxMarks * 2);
    }
    // Folders above a path that is listed exist, whatever the last walk saw.
    m_folders.insert(std::string());
    for (const auto &kv : m_index.listed()) {
        const std::string &p = kv.first;
        for (size_t slash = p.find('/'); slash != std::string::npos; slash = p.find('/', slash + 1)) m_folders.insert(p.substr(0, slash));
    }

    // What each path should show: trouble first, then folders in sync, then files in sync, up to the cap.
    std::unordered_map<std::string, std::string> want;
    auto room = [&] { return want.size() < set.maxMarks; };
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
    if (set.scope == MarkSettings::Scope::EveryFile && m_index.settled()) {
        for (const std::string &f : m_files) {
            if (!room()) break;
            if (!want.count(f) && m_index.markOf(f) == Mark::InSync) want[f] = emblemFor(Mark::InSync);
        }
    }
    for (const auto &kv : want) {
        auto it = m_shown.find(kv.first);
        if (it != m_shown.end() && it->second == kv.second) continue;
        if (m_gaveUp.count(kv.first)) continue;
        enqueue(kv.first, kv.second);
        m_shown[kv.first] = kv.second;
    }
    // What no longer fits comes off, but only when "not listed" means "in sync".
    if (m_index.settled()) {
        for (auto it = m_shown.begin(); it != m_shown.end();) {
            if (want.count(it->first)) {
                ++it;
                continue;
            }
            enqueue(it->first, std::string());
            it = m_shown.erase(it);
        }
    }
}

void FileMarks::stop(bool removeMarks)
{
    if (m_stopped) return;
    m_stopped = true;
    m_timer.stop();
    if (!m_worker || !m_started) return;
    if (removeMarks) {
        m_worker->dropPending();
        size_t n = 0;
        for (auto it = m_shown.begin(); it != m_shown.end() && n < m_o.settings.quitRemoveMax; ++n) {
            m_worker->put(it->first, std::string());
            it = m_shown.erase(it);
        }
        m_worker->finish(true);
    } else {
        m_worker->finish(false);
    }
    writeJournal();
}

void FileMarks::waitIdle()
{
    if (m_worker && m_started) m_worker->waitIdle();
}

FileMarks::Counts FileMarks::counts() const
{
    Counts c;
    if (m_worker) {
        c.written = m_worker->written();
        c.unchanged = m_worker->unchanged();
        c.failed = m_worker->failed();
    }
    c.queued = m_queued;
    c.walks = m_walks;
    return c;
}

}  // namespace jd
