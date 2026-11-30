// Pieces shared by the watcher implementations. Not for other code.
#pragma once
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>
#include "watcher.h"

namespace jd {

// The changes noticed and not taken yet.
class ChangeSet {
public:
    void add(const std::string &path, bool folder) {
        // A folder entry makes the entries under it unnecessary.
        if (all_) return;
        set_.insert({path, folder});
    }
    void rescanAll() {
        all_ = true;
        set_.clear();
    }
    bool any() const { return all_ || !set_.empty(); }
    WatchChanges take() {
        WatchChanges c;
        c.rescanAll = all_;
        c.paths.assign(set_.begin(), set_.end());
        all_ = false;
        set_.clear();
        return c;
    }

private:
    std::set<WatchedPath> set_;
    bool all_ = false;
};

// wait() and wake() for a watcher that has no file to wait on.
class Waker {
public:
    void wake() {
        {
            std::lock_guard<std::mutex> lock(m_);
            flag_ = true;
        }
        cv_.notify_all();
    }
    void wait(int64_t timeoutMs) {
        std::unique_lock<std::mutex> lock(m_);
        if (timeoutMs > 0) cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return flag_; });
        flag_ = false;
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    bool flag_ = false;
};

// The relative path of `p` below `root` with "/" between parts, or "" if it is not below it (or is it).
std::string relativeUnder(const std::filesystem::path &root, const std::filesystem::path &p);

// The scanning watcher a native one hands over to when the system has no more watches to give: it reports
// everything as changed once, and says ranOutOfWatches().
std::unique_ptr<FolderWatcher> makeScanningWatcherAfterNativeGaveUp(const WatchOptions &options);

}  // namespace jd
