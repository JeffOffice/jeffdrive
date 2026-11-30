// How many download connections a pull uses, when the number is left to the engine. The pull starts at the
// default count and measures what arrives; after each window it may add connections, and it stops adding when
// a step no longer raises the total by a clear margin, going back to the last count that helped. The result is
// kept for that pull only. No clock of its own: it is given the time, so a test drives it.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace jd {

// Connections are added this many at a time.
constexpr size_t kFetchStep = 2;
// Never more than this many connections on their own say so, however much room memory has.
constexpr size_t kMaxAutoConnections = 12;
// A step must raise the delivered bytes per second by at least this share to count as having helped.
constexpr double kMinStepGain = 0.15;
// A window ends after this many completed fetches for each connection of the count it measures, and not before
// kMinWindowSeconds on the clock (so small packs on a fast line do not decide on a moment's luck).
constexpr size_t kWindowPacksPerConnection = 2;
constexpr double kMinWindowSeconds = 2.0;
// After a change of count the fetches that were already on their way (as many as the old count) are not counted:
// they were asked for under the old count and the new connections have not delivered yet.
// A step up is made only when at least this many packs per connection of the new count are still to be asked for.
constexpr size_t kProbePacksPerConnection = 3;
// Replies in memory at most (connections + 2) times the largest pack must fit in this many bytes (default: room
// for kMaxAutoConnections connections with the packs of today, 16 MB: 224 MB).
constexpr size_t kDefaultFetchMemoryBudget = (kMaxAutoConnections + 2) * (16u << 20);

// The most connections a memory budget allows for packs of `packBytes`: (n + 2) x packBytes <= budget; at least
// 1, at most kMaxAutoConnections.
size_t connectionsInBudget(size_t packBytes, size_t budgetBytes);

class ConnectionTuner {
public:
    struct Config {
        size_t start = 4;                  // the count the pull starts at
        size_t cap = kMaxAutoConnections;  // never above this (below start: no growth)
        std::function<double()> now;       // seconds on a clock that never goes back; default: the steady clock
        std::function<bool()> mayGrow;     // asked before each step up: false for a speed limit, and so on; default: yes
    };
    explicit ConnectionTuner(Config config);
    // The count to use now. Read freely from any thread.
    size_t current() const { return count_.load(); }
    // The clock starts for the report of seconds at each count (only the first call counts).
    void begin();
    // One fetch has arrived: `bytes` of reply, `packsLeft` fetches not yet asked for. Any thread.
    void completed(uint64_t bytes, size_t packsLeft);
    // Lowers the cap (the pool that makes the fetches has this many threads); never below the current count.
    void limitCap(size_t cap);
    // Sets the count and ends the tuning (a test, or whoever knows better).
    void force(size_t n);
    // A step up is being measured.
    bool probing() const { return probing_.load(); }
    // Tuning is over for this pull: the count will not change again.
    bool settled() const { return done_.load(); }
    // The highest count reached, and how long each count was in use, in order, the last one up to now.
    size_t peak() const { return peak_.load(); }
    std::vector<std::pair<size_t, double>> timeline();

private:
    double nowS() const;
    void setCount(size_t n, double at);
    void startWindow(size_t skip);
    void decide(double rate, size_t packsLeft, double at);
    void tryStep(size_t packsLeft, double at);

    Config c_;
    std::mutex m_;
    std::atomic<size_t> count_;
    std::atomic<size_t> peak_;
    std::atomic<bool> probing_{false}, done_{false};
    size_t best_;
    double bestRate_ = 0;  // 0: no window measured yet
    size_t skip_ = 0, seen_ = 0, want_ = 0;
    uint64_t bytes_ = 0;
    double from_ = 0;
    bool begun_ = false;
    double segmentFrom_ = 0;
    std::vector<std::pair<size_t, double>> line_;
};

}  // namespace jd
