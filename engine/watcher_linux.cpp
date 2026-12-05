// The native watcher on Linux: inotify, one watch for each folder.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <vector>
#include "platform.h"
#include "watcher_internal.h"

namespace jd {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_MOVED_FROM | IN_MOVED_TO |
                           IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK;

class InotifyWatcher : public FolderWatcher {
public:
    // The wake pipe lives as long as the object, so wake() from another thread never meets a closed or reused
    // descriptor; only fallback_ needs the lock, because the service thread replaces it.
    explicit InotifyWatcher(const WatchOptions &o) : opt_(o), root_(o.root) {
        stateRel_ = relativeUnder(root_, opt_.stateFolder);
        if (::pipe2(pipe_, O_NONBLOCK | O_CLOEXEC) != 0) pipe_[0] = pipe_[1] = -1;
    }
    ~InotifyWatcher() override {
        stop();
        if (pipe_[0] >= 0) ::close(pipe_[0]);
        if (pipe_[1] >= 0) ::close(pipe_[1]);
    }

    bool start() override {
        stop();
        std::error_code ec;
        if (!fs::is_directory(opt_.root, ec)) return false;
        setRoot();
        if (pipe_[0] < 0) return handOver();
        fd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd_ < 0) return handOver();
        if (!addTree(std::string(), false, nullptr)) return handOver();
        return true;
    }
    // Back to a clean state: the next start() begins with inotify again.
    void stop() override {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        wds_.clear();
        moved_.clear();
        watchesMade_ = 0;
        rootLost_ = false;
        overflowed_ = false;
        changes_.take();
        std::unique_ptr<FolderWatcher> old;
        {
            std::lock_guard<std::mutex> lock(m_);
            old = std::move(fallback_);
        }
        if (old) old->stop();
    }
    void service(int64_t nowMs) override {
        if (fallback_) return fallback_->service(nowMs);
        nowMs_ = nowMs;
        if (fd_ < 0) return;
        if (rootLost_ && !recover()) return;
        const bool lose = opt_.forceOverflow && opt_.forceOverflow();
        if (lose) overflowed_ = true;
        alignas(inotify_event) char buf[16384];
        for (;;) {
            const ssize_t n = ::read(fd_, buf, sizeof buf);
            if (n <= 0) break;
            if (!lose) handle(buf, size_t(n));
            if (fallback_) return;
        }
        settleMoves();
        if (rootLost_) recover();
        if (fallback_) return;
        if (overflowed_) rewalk();
    }
    WatchChanges take() override { return fallback_ ? fallback_->take() : changes_.take(); }
    bool pending() const override { return fallback_ ? fallback_->pending() : changes_.any(); }
    int64_t nextServiceMs() const override {
        if (fallback_) return fallback_->nextServiceMs();
        return rootLost_ ? nowMs_ + 1000 : INT64_MAX;  // a lost root is looked for again every second
    }
    void wait(int64_t timeoutMs) override {
        if (fallback_) return fallback_->wait(timeoutMs);
        if (fd_ < 0 || pipe_[0] < 0) return;
        pollfd fds[2] = {{fd_, POLLIN, 0}, {pipe_[0], POLLIN, 0}};
        const int t = timeoutMs > 2000000000 ? 2000000000 : int(timeoutMs < 0 ? 0 : timeoutMs);
        if (::poll(fds, 2, t) > 0 && (fds[1].revents & POLLIN)) {
            char drain[64];
            while (::read(pipe_[0], drain, sizeof drain) > 0) {
            }
        }
    }
    void wake() override {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (fallback_) return fallback_->wake();
        }
        const int w = pipe_[1];
        if (w >= 0) {
            const char c = 1;
            ssize_t r = ::write(w, &c, 1);
            (void)r;
        }
    }
    bool scanning() const override { return fallback_ != nullptr; }
    bool ranOutOfWatches() const override { return fallback_ != nullptr; }
    bool rootLost() const override { return fallback_ ? fallback_->rootLost() : rootLost_; }
    // The native kind sees every change itself; once the scanning kind has taken over it needs both.
    void adopt(const std::vector<std::string> &paths, int64_t nowMs) override {
        if (fallback_) fallback_->adopt(paths, nowMs);
    }
    void seen(const std::string &path, const FileFacts &facts) override {
        if (fallback_) fallback_->seen(path, facts);
    }

private:
    // Watches this folder and every folder under it. `report`: the entries found are changes (the folder is new,
    // so files may have been made in it before the watch stood). False if the system has no more watches.
    // `have`: the folders that already have a watch (a second walk), which are not new watches to count.
    bool addTree(const std::string &rel, bool report, const std::set<std::string> *have) {
        std::vector<std::string> pending{rel};
        while (!pending.empty()) {
            const std::string r = std::move(pending.back());
            pending.pop_back();
            if (!stateRel_.empty() && r == stateRel_) continue;
            const fs::path dir = r.empty() ? root_ : root_ / fs::u8path(r);
            const bool had = have && have->count(r);
            if (!had) {
                if (opt_.failWatchAt >= 0 && watchesMade_ >= opt_.failWatchAt) return false;
                ++watchesMade_;
            }
            const int wd = ::inotify_add_watch(fd_, dir.c_str(), kMask);
            if (wd < 0) {
                if (errno == ENOSPC || errno == ENOMEM) return false;
                continue;  // gone again, or not ours to read: the next scan of the parent says
            }
            wds_[wd] = r;
            std::error_code ec;
            fs::directory_iterator it(dir, ec), end;
            for (; !ec && it != end; it.increment(ec)) {
                const std::string name = it->path().filename().u8string();
                if (watcherIgnoredName(name)) continue;
                const std::string child = r.empty() ? name : r + "/" + name;
                if (report) changes_.add(child, false);
                if (it->symlink_status(ec).type() == fs::file_type::directory) pending.push_back(child);
                ec.clear();
            }
        }
        return true;
    }
    // The system has no more watches (or no inotify at all): scan instead, for the whole tree.
    bool handOver() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        wds_.clear();
        auto fb = makeScanningWatcherAfterNativeGaveUp(opt_);
        FolderWatcher *raw = fb.get();
        {
            std::lock_guard<std::mutex> lock(m_);
            fallback_ = std::move(fb);
        }
        return raw->start();
    }
    void handle(const char *buf, size_t n) {
        for (size_t at = 0; at < n;) {
            const inotify_event *e = reinterpret_cast<const inotify_event *>(buf + at);
            at += sizeof(inotify_event) + e->len;
            if (e->mask & IN_Q_OVERFLOW) {
                overflowed_ = true;
                continue;
            }
            auto w = wds_.find(e->wd);
            if (e->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) {
                // The root itself gone (or moved, or unmounted): nothing under it can be told of any more.
                if (w != wds_.end() && w->second.empty() && !rootLost_) {
                    rootLost_ = true;
                    changes_.rescanAll();
                }
                if (e->mask & IN_IGNORED) wds_.erase(e->wd);
                continue;
            }
            if (w == wds_.end()) continue;
            const std::string dir = w->second;
            if (e->len == 0) continue;  // about the folder itself: its parent reports it
            const std::string name(e->name);
            if (watcherIgnoredName(name)) continue;
            const std::string rel = dir.empty() ? name : dir + "/" + name;
            if (!stateRel_.empty() && rel == stateRel_) continue;
            const bool isDir = (e->mask & IN_ISDIR) != 0;
            if (isDir && (e->mask & IN_MOVED_FROM)) {
                moved_[e->cookie] = rel;
                changes_.add(rel, false);
                continue;
            }
            if (isDir && (e->mask & (IN_CREATE | IN_MOVED_TO))) {
                auto m = moved_.find(e->cookie);
                if ((e->mask & IN_MOVED_TO) && m != moved_.end()) {
                    renameWatches(m->second, rel);
                    moved_.erase(m);
                    changes_.add(rel, false);
                    continue;
                }
                changes_.add(rel, false);
                // Files may have been made in it before its watch stood: look in it once.
                if (!addTree(rel, true, nullptr)) {
                    handOver();
                    return;
                }
                continue;
            }
            changes_.add(rel, false);
        }
    }
    // The queue overflowed, so events were lost: folders may have been made that have no watch yet. Watch
    // every folder there is (those that have a watch are left as they are), and say everything may have changed.
    void rewalk() {
        overflowed_ = false;
        std::set<std::string> have;
        for (const auto &kv : wds_) have.insert(kv.second);
        if (!addTree(std::string(), false, &have)) {
            handOver();
            return;
        }
        changes_.rescanAll();
    }
    // The root was lost: once it is there again, watch it afresh. False while it is not.
    bool recover() {
        std::error_code ec;
        if (!fs::is_directory(root_, ec)) return false;
        for (const auto &kv : wds_) ::inotify_rm_watch(fd_, kv.first);
        wds_.clear();
        moved_.clear();
        overflowed_ = false;
        rootLost_ = false;
        if (!addTree(std::string(), false, nullptr)) {
            handOver();
            return false;
        }
        changes_.rescanAll();
        return true;
    }
    // A folder moved out of the tree (its pair never came): drop its watches.
    void settleMoves() {
        for (const auto &kv : moved_) dropWatches(kv.second);
        moved_.clear();
    }
    void renameWatches(const std::string &from, const std::string &to) {
        for (auto &kv : wds_) {
            std::string &p = kv.second;
            if (p == from) p = to;
            else if (p.size() > from.size() && p.compare(0, from.size(), from) == 0 && p[from.size()] == '/')
                p = to + p.substr(from.size());
        }
    }
    void dropWatches(const std::string &under) {
        for (auto it = wds_.begin(); it != wds_.end();) {
            const std::string &p = it->second;
            if (p == under || (p.size() > under.size() && p.compare(0, under.size(), under) == 0 && p[under.size()] == '/')) {
                ::inotify_rm_watch(fd_, it->first);
                it = wds_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void setRoot() {
        std::error_code ec;
        root_ = fs::weakly_canonical(opt_.root, ec);
        if (ec) root_ = opt_.root;
        fs::path st = opt_.stateFolder;
        if (!st.empty()) {
            fs::path c = fs::weakly_canonical(st, ec);
            if (!ec) st = c;
        }
        stateRel_ = relativeUnder(root_, st);
    }

    WatchOptions opt_;
    fs::path root_;  // the root by its real name
    std::string stateRel_;
    bool rootLost_ = false;
    int64_t nowMs_ = 0;
    bool overflowed_ = false;
    std::mutex m_;  // guards fallback_ against wake() on another thread
    int fd_ = -1;
    int pipe_[2] = {-1, -1};
    int watchesMade_ = 0;
    std::map<int, std::string> wds_;  // each watch: the folder it is on
    std::map<uint32_t, std::string> moved_;  // a folder moved from here, waiting for its other half
    ChangeSet changes_;
    std::unique_ptr<FolderWatcher> fallback_;
};

}  // namespace

std::unique_ptr<FolderWatcher> makeFolderWatcher(const WatchOptions &options) {
    return std::make_unique<InotifyWatcher>(options);
}

}  // namespace jd
