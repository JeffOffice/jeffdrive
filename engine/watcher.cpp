#include "watcher.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <unordered_map>
#include "platform.h"
#include "watcher_internal.h"

namespace jd {

namespace fs = std::filesystem;

bool WatchChanges::covers(const std::string &path) const {
    if (rescanAll) return true;
    for (const WatchedPath &w : paths) {
        if (w.path == path) return true;
        if (w.folder && (w.path.empty() || (path.size() > w.path.size() && path.compare(0, w.path.size(), w.path) == 0 &&
                                            path[w.path.size()] == '/')))
            return true;
    }
    return false;
}

std::string relativeUnder(const fs::path &root, const fs::path &p) {
    fs::path rel = p.lexically_relative(root);
    if (rel.empty() || *rel.begin() == "..") return std::string();
    std::string s = rel.generic_u8string();
    return s == "." ? std::string() : s;
}

namespace {

uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

int64_t systemWallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

class ScanningWatcher : public FolderWatcher {
public:
    ScanningWatcher(const WatchOptions &o, bool ranOut) : opt_(o), root_(o.root), ranOut_(ranOut) {
        rel_ = relativeUnder(root_, opt_.stateFolder);
    }
    bool start() override {
        std::error_code ec;
        if (!fs::is_directory(opt_.root, ec)) return false;
        setRoot();
        interrupt_ = false;
        known_.clear();
        told_.clear();
        held_.clear();
        heldDue_ = INT64_MAX;
        Scan s;
        scan(0, true, s);
        before_ = std::move(s.sigs);
        known_ = std::move(s.known);
        armed_ = false;
        rootLost_ = false;
        return true;
    }
    void stop() override { interrupt_ = true; }
    void service(int64_t nowMs) override {
        interrupt_ = false;
        if (!armed_) {
            next_ = nowMs + opt_.scanPeriodMs;
            armed_ = true;
            return;
        }
        if (nowMs < next_) {
            if (!held_.empty() && nowMs >= heldDue_) recheckHeld(nowMs);
            return;
        }
        std::error_code ec;
        rootLost_ = !fs::is_directory(root_, ec);
        Scan s;
        if (!scan(nowMs, false, s)) return;  // cut short: nothing was kept, the next service scans afresh
        next_ = nowMs + opt_.scanPeriodMs;
        for (const auto &kv : s.sigs) {
            auto it = before_.find(kv.first);
            if (it == before_.end() || it->second != kv.second) changes_.add(kv.first, true);
        }
        for (const auto &kv : before_)
            if (!s.sigs.count(kv.first)) changes_.add(kv.first, false);
        // A file held back was in no signature, so its removal would show nowhere: say it here (it may have come from a pull).
        for (const auto &kv : held_)
            if (!s.held.count(kv.first) && !s.known.count(kv.first)) changes_.add(kv.first, false);
        // What a publish walk saw since the last scan: anything the disk shows differently from any of it changed after that walk.
        // (A lost root is not a wave of deletions: the full sync that follows its return reads everything again.)
        if (!rootLost_)
            for (const auto &kv : told_) {
                if (s.held.count(kv.first)) continue;  // changed lately: its own report comes when it has settled
                auto k = s.known.find(kv.first);
                bool same = !kv.second.many;
                for (const Entry &t : kv.second.facts)
                    same = same && (k == s.known.end() ? t.kind == FileFacts::Missing : sameThing(k->second, t));
                if (!same) changes_.add(kv.first, false);
            }
        told_.clear();
        before_ = std::move(s.sigs);
        known_ = std::move(s.known);
        held_ = std::move(s.held);
        heldDue_ = INT64_MAX;
        for (const auto &kv : held_) heldDue_ = std::min(heldDue_, kv.second.lookMs + opt_.settleMs);
    }
    void seen(const std::string &path, const FileFacts &f) override {
        if (!rel_.empty() && (path == rel_ || (path.size() > rel_.size() && path.compare(0, rel_.size(), rel_) == 0 && path[rel_.size()] == '/')))
            return;
        Entry cur;
        cur.kind = f.kind;
        cur.size = f.size;
        cur.mtimeMs = f.mtimeMs;
        auto k = known_.find(path);
        const bool same = k == known_.end() ? cur.kind == FileFacts::Missing : sameThing(k->second, cur);
        auto t = told_.find(path);
        // A fact that agrees with the last scan is not kept, unless an earlier one for the path is: that walk may have
        // published something else, and only a completed scan settles it.
        if (same && t == told_.end()) return;
        Told &d = t == told_.end() ? told_[path] : t->second;
        for (const Entry &e : d.facts)
            if (sameThing(e, cur)) return;
        if (d.facts.size() >= 4) d.many = true;  // too many different looks: the scan reports it whatever it finds
        else d.facts.push_back(cur);
    }
    void adopt(const std::vector<std::string> &paths, int64_t nowMs) override {
        if (!armed_) return;  // the first scan has not begun: what is there now is the baseline
        for (const std::string &path : paths) {
            told_.erase(path);  // a pull has put its own version there since the walk
            if (known_.count(path) || held_.count(path)) continue;  // a scan has seen it (or will report it as changed)
            const FileFacts f = fileFacts(root_ / fs::u8path(path));
            if (f.kind != FileFacts::File) continue;
            Entry cur;
            cur.kind = f.kind;
            cur.size = f.size;
            cur.mtimeMs = f.mtimeMs;
            held_[path] = Held{cur, nowMs};
        }
        heldDue_ = INT64_MAX;
        for (const auto &kv : held_) heldDue_ = std::min(heldDue_, kv.second.lookMs + opt_.settleMs);
    }
    WatchChanges take() override { return changes_.take(); }
    bool pending() const override { return changes_.any(); }
    int64_t nextServiceMs() const override { return armed_ ? std::min(next_, heldDue_) : INT64_MAX; }
    void wait(int64_t timeoutMs) override { waker_.wait(timeoutMs); }
    void wake() override {
        interrupt_ = true;
        waker_.wake();
    }
    bool scanning() const override { return true; }
    bool ranOutOfWatches() const override { return ranOut_; }
    bool rootLost() const override { return rootLost_; }
    // For the native watcher that handed over to this one: everything may have changed since its last look.
    void markAllChanged() { changes_.rescanAll(); }

private:
    struct Entry {
        FileFacts::Kind kind = FileFacts::Missing;
        uint64_t size = 0;
        int64_t mtimeMs = 0;
        bool operator==(const Entry &o) const { return kind == o.kind && size == o.size && mtimeMs == o.mtimeMs; }
    };
    // The same file (size and time) or the same kind of thing; a folder's own time changes with what is in it.
    static bool sameThing(const Entry &a, const Entry &b) {
        return a.kind == b.kind && (a.kind != FileFacts::File || (a.size == b.size && a.mtimeMs == b.mtimeMs));
    }
    struct Held {
        Entry entry;
        int64_t lookMs = 0;  // when it was last seen with exactly this size and time
    };
    using Sigs = std::map<std::string, uint64_t>;  // each folder: a sum over its entries (name, kind, size, time)
    struct Scan {
        Sigs sigs;
        std::map<std::string, Entry> known;
        std::map<std::string, Held> held;
    };

    void setRoot() {
        std::error_code ec;
        root_ = fs::weakly_canonical(opt_.root, ec);
        if (ec) root_ = opt_.root;
        fs::path st = opt_.stateFolder;
        if (!st.empty()) {
            fs::path c = fs::weakly_canonical(st, ec);
            if (!ec) st = c;
        }
        rel_ = relativeUnder(root_, st);
    }
    static uint64_t entryHash(const std::string &name, const Entry &e) {
        uint64_t h = std::hash<std::string>()(name);
        h = mix(h, uint64_t(e.kind));
        h = mix(h, e.size);
        return mix(h, uint64_t(e.mtimeMs));
    }
    int64_t wallMs() const { return opt_.wallClockMs ? opt_.wallClockMs() : systemWallMs(); }
    // A file written within the settle time may still be being written.
    bool young(const Entry &e) const { return wallMs() - e.mtimeMs < opt_.settleMs; }

    // False if cut short by wake() or stop() (`out` is then not to be used). The first walk, at start(), is not cut.
    bool scan(int64_t nowMs, bool baseline, Scan &out) const {
        std::vector<std::string> pending{std::string()};
        const int every = opt_.scanCheckEvery > 0 ? opt_.scanCheckEvery : 1;
        int seen = 0;
        while (!pending.empty()) {
            const std::string rel = std::move(pending.back());
            pending.pop_back();
            const fs::path dir = rel.empty() ? root_ : root_ / fs::u8path(rel);
            std::error_code ec;
            fs::directory_iterator it(dir, ec), end;
            uint64_t sum = 0;
            if (!ec)
                for (; it != end; it.increment(ec)) {
                    if (!baseline && ++seen % every == 0) {
                        if (opt_.onScanStep) opt_.onScanStep();
                        if (interrupt_.load()) return false;
                    }
                    const std::string name = it->path().filename().u8string();
                    if (watcherIgnoredName(name)) continue;
                    const std::string childRel = rel.empty() ? name : rel + "/" + name;
                    if (!rel_.empty() && childRel == rel_) continue;
                    const FileFacts f = fileFacts(it->path());
                    if (f.kind == FileFacts::Missing) continue;
                    Entry cur;
                    cur.kind = f.kind;
                    cur.size = f.size;
                    cur.mtimeMs = f.mtimeMs;
                    Entry eff = cur;
                    bool include = true;
                    if (!baseline && cur.kind == FileFacts::File) {
                        auto k = known_.find(childRel);
                        const bool changed = k == known_.end() || !(k->second == cur);
                        if (changed && (k == known_.end() || k->second.kind == FileFacts::File) && young(cur)) {
                            auto h = held_.find(childRel);
                            if (h != held_.end() && h->second.entry == cur && nowMs - h->second.lookMs >= opt_.settleMs) {
                                // Seen the same twice, a settle time apart: it is at rest.
                            } else {
                                out.held[childRel] = (h != held_.end() && h->second.entry == cur) ? h->second : Held{cur, nowMs};
                                if (k != known_.end()) eff = k->second;
                                else include = false;
                            }
                        }
                    }
                    if (!include) continue;
                    out.known[childRel] = eff;
                    sum += entryHash(name, eff);
                    if (eff.kind == FileFacts::Folder) pending.push_back(childRel);
                }
            out.sigs[rel] = sum;
        }
        return true;
    }

    // The files held back: look at each again, and let go of those that stood still.
    void recheckHeld(int64_t nowMs) {
        for (auto it = held_.begin(); it != held_.end();) {
            const std::string path = it->first;
            const FileFacts f = fileFacts(root_ / fs::u8path(path));
            Entry cur;
            cur.kind = f.kind;
            cur.size = f.size;
            cur.mtimeMs = f.mtimeMs;
            if (f.kind != FileFacts::File) {
                // Gone (or something else now). It was in no signature, so the scan cannot see the difference: say it here.
                changes_.add(path, false);
                it = held_.erase(it);
            } else if (!(cur == it->second.entry)) {
                it->second = Held{cur, nowMs};
                ++it;
            } else if (nowMs - it->second.lookMs >= opt_.settleMs) {
                const size_t slash = path.rfind('/');
                const std::string parent = slash == std::string::npos ? std::string() : path.substr(0, slash);
                const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
                uint64_t &sig = before_[parent];
                auto k = known_.find(path);
                if (k != known_.end()) sig -= entryHash(name, k->second);
                sig += entryHash(name, cur);
                known_[path] = cur;
                changes_.add(parent, true);
                it = held_.erase(it);
            } else {
                ++it;
            }
        }
        heldDue_ = INT64_MAX;
        for (const auto &kv : held_) heldDue_ = std::min(heldDue_, kv.second.lookMs + opt_.settleMs);
    }

    WatchOptions opt_;
    fs::path root_;    // the root by its real name
    std::string rel_;  // the state folder under the root, if it is there
    bool ranOut_;
    bool armed_ = false;
    bool rootLost_ = false;
    int64_t next_ = 0;
    int64_t heldDue_ = INT64_MAX;
    Sigs before_;
    std::map<std::string, Entry> known_;  // each entry as last reported
    std::map<std::string, Held> held_;    // changed files not yet at rest
    struct Told {
        std::vector<Entry> facts;
        bool many = false;
    };
    std::map<std::string, Told> told_;   // what a publish walk saw where the last scan saw something else (see seen())
    ChangeSet changes_;
    Waker waker_;
    std::atomic<bool> interrupt_{false};
};

}  // namespace

std::unique_ptr<FolderWatcher> makeScanningWatcher(const WatchOptions &options) {
    return std::make_unique<ScanningWatcher>(options, false);
}

std::unique_ptr<FolderWatcher> makeScanningWatcherAfterNativeGaveUp(const WatchOptions &options) {
    auto w = std::make_unique<ScanningWatcher>(options, true);
    w->markAllChanged();
    return w;
}

}  // namespace jd
