// The native watcher on Linux: inotify, one watch for each folder.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>
#include <unistd.h>
#include <cstring>
#include <map>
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
    explicit InotifyWatcher(const WatchOptions &o) : opt_(o) { stateRel_ = relativeUnder(opt_.root, opt_.stateFolder); }
    ~InotifyWatcher() override { stop(); }

    bool start() override {
        std::error_code ec;
        if (!fs::is_directory(opt_.root, ec)) return false;
        if (pipe_[0] < 0 && ::pipe2(pipe_, O_NONBLOCK | O_CLOEXEC) != 0) {
            pipe_[0] = pipe_[1] = -1;
            return handOver();
        }
        fd_ = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd_ < 0) return handOver();
        if (!addTree(std::string(), false)) return handOver();
        return true;
    }
    void stop() override {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        wds_.clear();
        if (pipe_[0] >= 0) ::close(pipe_[0]);
        if (pipe_[1] >= 0) ::close(pipe_[1]);
        pipe_[0] = pipe_[1] = -1;
        if (fallback_) fallback_->stop();
    }
    void service(int64_t nowMs) override {
        if (fallback_) return fallback_->service(nowMs);
        if (fd_ < 0) return;
        if (opt_.forceOverflow && opt_.forceOverflow()) changes_.rescanAll();
        alignas(inotify_event) char buf[16384];
        for (;;) {
            const ssize_t n = ::read(fd_, buf, sizeof buf);
            if (n <= 0) break;
            handle(buf, size_t(n));
            if (fallback_) return;
        }
        settleMoves();
    }
    WatchChanges take() override { return fallback_ ? fallback_->take() : changes_.take(); }
    bool pending() const override { return fallback_ ? fallback_->pending() : changes_.any(); }
    int64_t nextServiceMs() const override { return fallback_ ? fallback_->nextServiceMs() : INT64_MAX; }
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
        if (fallback_) return fallback_->wake();
        const int w = pipe_[1];
        if (w >= 0) {
            const char c = 1;
            ssize_t r = ::write(w, &c, 1);
            (void)r;
        }
    }
    bool scanning() const override { return fallback_ != nullptr; }
    bool ranOutOfWatches() const override { return fallback_ != nullptr; }

private:
    // Watches this folder and every folder under it. `report`: the entries found are changes (the folder is new,
    // so files may have been made in it before the watch stood). False if the system has no more watches.
    bool addTree(const std::string &rel, bool report) {
        std::vector<std::string> pending{rel};
        while (!pending.empty()) {
            const std::string r = std::move(pending.back());
            pending.pop_back();
            if (!stateRel_.empty() && r == stateRel_) continue;
            const fs::path dir = r.empty() ? opt_.root : opt_.root / fs::u8path(r);
            if (opt_.failWatchAt >= 0 && watchesMade_ >= opt_.failWatchAt) return false;
            ++watchesMade_;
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
        fallback_ = makeScanningWatcherAfterNativeGaveUp(opt_);
        return fallback_->start();
    }
    void handle(const char *buf, size_t n) {
        for (size_t at = 0; at < n;) {
            const inotify_event *e = reinterpret_cast<const inotify_event *>(buf + at);
            at += sizeof(inotify_event) + e->len;
            if (e->mask & IN_Q_OVERFLOW) {
                changes_.rescanAll();
                continue;
            }
            if (e->mask & IN_IGNORED) {
                wds_.erase(e->wd);
                continue;
            }
            auto w = wds_.find(e->wd);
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
                if (!addTree(rel, true)) {
                    handOver();
                    return;
                }
                continue;
            }
            changes_.add(rel, false);
        }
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

    WatchOptions opt_;
    std::string stateRel_;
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
