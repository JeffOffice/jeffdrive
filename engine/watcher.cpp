#include "watcher.h"
#include <algorithm>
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

class ScanningWatcher : public FolderWatcher {
public:
    ScanningWatcher(const WatchOptions &o, bool ranOut) : opt_(o), ranOut_(ranOut) {
        rel_ = relativeUnder(opt_.root, opt_.stateFolder);
    }
    bool start() override {
        std::error_code ec;
        if (!fs::is_directory(opt_.root, ec)) return false;
        before_ = scan();
        armed_ = false;
        return true;
    }
    void stop() override {}
    void service(int64_t nowMs) override {
        if (!armed_) {
            next_ = nowMs + opt_.scanPeriodMs;
            armed_ = true;
            return;
        }
        if (nowMs < next_) return;
        next_ = nowMs + opt_.scanPeriodMs;
        Sigs now = scan();
        for (const auto &kv : now) {
            auto it = before_.find(kv.first);
            if (it == before_.end() || it->second != kv.second) changes_.add(kv.first, true);
        }
        for (const auto &kv : before_)
            if (!now.count(kv.first)) changes_.add(kv.first, false);
        before_ = std::move(now);
    }
    WatchChanges take() override { return changes_.take(); }
    bool pending() const override { return changes_.any(); }
    int64_t nextServiceMs() const override { return armed_ ? next_ : INT64_MAX; }
    void wait(int64_t timeoutMs) override { waker_.wait(timeoutMs); }
    void wake() override { waker_.wake(); }
    bool scanning() const override { return true; }
    bool ranOutOfWatches() const override { return ranOut_; }
    // For the native watcher that handed over to this one: everything may have changed since its last look.
    void markAllChanged() { changes_.rescanAll(); }

private:
    using Sigs = std::map<std::string, uint64_t>;  // each folder: a sum over its entries (name, kind, size, time)

    Sigs scan() const {
        Sigs sigs;
        std::vector<std::string> pending{std::string()};
        while (!pending.empty()) {
            const std::string rel = std::move(pending.back());
            pending.pop_back();
            const fs::path dir = rel.empty() ? opt_.root : opt_.root / fs::u8path(rel);
            std::error_code ec;
            fs::directory_iterator it(dir, ec), end;
            uint64_t sum = 0;
            if (!ec)
                for (; it != end; it.increment(ec)) {
                    const std::string name = it->path().filename().u8string();
                    if (watcherIgnoredName(name)) continue;
                    const std::string childRel = rel.empty() ? name : rel + "/" + name;
                    if (!rel_.empty() && childRel == rel_) continue;
                    const FileFacts f = fileFacts(it->path());
                    if (f.kind == FileFacts::Missing) continue;
                    uint64_t h = std::hash<std::string>()(name);
                    h = mix(h, uint64_t(f.kind));
                    h = mix(h, f.size);
                    h = mix(h, uint64_t(f.mtimeMs));
                    sum += h;
                    if (f.kind == FileFacts::Folder) pending.push_back(childRel);
                }
            sigs[rel] = sum;
        }
        return sigs;
    }

    WatchOptions opt_;
    std::string rel_;  // the state folder under the root, if it is there
    bool ranOut_;
    bool armed_ = false;
    int64_t next_ = 0;
    Sigs before_;
    ChangeSet changes_;
    Waker waker_;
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
