#include "transferpool.h"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace jd {

namespace {

size_t clampWorkers(int n) { return size_t(std::min(kMaxTransfers, std::max(kMinTransfers, n))); }

class ThreadPool : public TransferPool {
public:
    explicit ThreadPool(size_t n) : n_(n) {
        for (size_t i = 0; i < n; ++i) threads_.emplace_back([this] { run(); });
    }
    ~ThreadPool() override {
        {
            std::lock_guard<std::mutex> lock(m_);
            stop_ = true;
        }
        work_.notify_all();
        for (std::thread &t : threads_) t.join();
    }
    size_t workers() const override { return n_; }
    Ticket submit(std::function<void()> job) override {
        std::lock_guard<std::mutex> lock(m_);
        const Ticket id = next_++;
        slots_[id].fn = std::move(job);
        queue_.push_back(id);
        work_.notify_one();
        return id;
    }
    void wait(Ticket t) override {
        std::unique_lock<std::mutex> lock(m_);
        done_.wait(lock, [&] { auto it = slots_.find(t); return it == slots_.end() || it->second.done; });
        slots_.erase(t);
    }
    void discard(Ticket t) override {
        std::unique_lock<std::mutex> lock(m_);
        auto it = slots_.find(t);
        if (it == slots_.end()) return;
        if (!it->second.started) {
            queue_.erase(std::remove(queue_.begin(), queue_.end(), t), queue_.end());
            slots_.erase(it);
            return;
        }
        done_.wait(lock, [&] { return slots_[t].done; });
        slots_.erase(t);
    }

private:
    struct Slot {
        std::function<void()> fn;
        bool started = false, done = false;
    };
    void run() {
        std::unique_lock<std::mutex> lock(m_);
        for (;;) {
            work_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;  // stopping
            const Ticket id = queue_.front();
            queue_.pop_front();
            Slot &s = slots_[id];
            s.started = true;
            std::function<void()> fn = std::move(s.fn);
            lock.unlock();
            try { fn(); } catch (...) {}
            lock.lock();
            slots_[id].done = true;
            done_.notify_all();
        }
    }
    const size_t n_;
    std::mutex m_;
    std::condition_variable work_, done_;
    std::map<Ticket, Slot> slots_;
    std::deque<Ticket> queue_;
    Ticket next_ = 1;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

class DeferredPool : public TransferPool {
public:
    explicit DeferredPool(size_t n) : n_(n) {}
    size_t workers() const override { return n_; }
    bool runsOnWait() const override { return true; }
    Ticket submit(std::function<void()> job) override {
        const Ticket id = next_++;
        queue_.push_back({id, std::move(job)});
        return id;
    }
    void wait(Ticket t) override {
        // Everything submitted before it runs first, in order.
        while (!queue_.empty() && queue_.front().first <= t) {
            std::function<void()> fn = std::move(queue_.front().second);
            queue_.pop_front();
            fn();
        }
    }
    void discard(Ticket t) override {
        for (auto it = queue_.begin(); it != queue_.end(); ++it)
            if (it->first == t) {
                queue_.erase(it);
                return;
            }
    }

private:
    const size_t n_;
    std::deque<std::pair<Ticket, std::function<void()>>> queue_;
    Ticket next_ = 1;
};

class WindowView : public TransferPool {
public:
    WindowView(std::shared_ptr<TransferPool> pool, size_t window) : pool_(std::move(pool)), window_(window) {}
    size_t workers() const override { return window_; }
    bool runsOnWait() const override { return pool_->runsOnWait(); }
    Ticket submit(std::function<void()> job) override { return pool_->submit(std::move(job)); }
    void wait(Ticket t) override { pool_->wait(t); }
    void discard(Ticket t) override { pool_->discard(t); }

private:
    std::shared_ptr<TransferPool> pool_;
    const size_t window_;
};

}  // namespace

unsigned coresHere() { return std::thread::hardware_concurrency(); }

int defaultTransfers(unsigned cores) { return std::min(kDefaultTransfers, std::max(1, int(cores / 2))); }

size_t defaultFetchConnections(size_t workers) { return workers; }

size_t cuttingWindow(size_t workers, unsigned cores) {
    const size_t budget = std::max<size_t>(1, cores / 2);
    return std::min(workers, budget - 1);
}

std::shared_ptr<TransferPool> makeWindowView(std::shared_ptr<TransferPool> pool, size_t window) {
    return std::make_shared<WindowView>(std::move(pool), window);
}

std::shared_ptr<TransferPool> makeThreadPool(int workers) { return std::make_shared<ThreadPool>(clampWorkers(workers)); }
std::shared_ptr<TransferPool> makeDeferredPool(int workers) { return std::make_shared<DeferredPool>(clampWorkers(workers)); }

}  // namespace jd
