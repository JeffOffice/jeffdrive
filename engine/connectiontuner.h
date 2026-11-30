// How many download connections a pull uses, when the number is left to the engine. The pull starts at the
// default count and measures the bytes that arrive, in spans of time on the engine's clock; it adds connections
// while a step raises the total by a clear margin on two spans in a row, and goes back to the last count that
// helped. The result is kept for that pull only. No clock of its own: it is given the time and the bytes, so a
// test drives it.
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
// A step must raise the delivered bytes per second by at least this share, over the mean of the last two spans at
// the old count, to count as having helped.
constexpr double kMinStepGain = 0.15;
// After a change of count, nothing is measured for this long (the new connections are opening, the old replies
// are on their way); then a span is measured for at least kMeasureSeconds. A span is bytes that arrived over the
// time between two moments the tuner looked, so it holds exactly the bytes of that time.
constexpr double kSettleSeconds = 1.0;
constexpr double kMeasureSeconds = 3.0;
// A step is kept when this many spans in a row each beat the old count by the margin (and it is given up at the
// first that does not).
constexpr size_t kSpansToKeep = 2;
// A span at the count in use before a step is needed this many times (their mean is what a step is compared with).
constexpr size_t kSpansBeforeStep = 2;
// A step up is made only when at least this many packs per connection of the new count are still to be asked for.
constexpr size_t kProbePacksPerConnection = 3;
// What one held reply costs in memory, as a multiple of its bytes: the reply is read into one buffer of its own
// size (the body is reserved from Content-Length) and written out piece by piece, so about one times its bytes;
// the rest is allowance for the allocator.
constexpr double kReplyMemoryFactor = 1.25;
// The default budget for replies in memory: (kMaxAutoConnections + 2) replies of the largest fetch a drive of today's
// default 16 MB packs has (a pack is its target plus up to one 4 MB piece and the index: 21 MB) at the factor
// above: 14 x 21 MB x 1.25 = 367.5 MB, 384 MB with room to spare. Never lowers a count the pull starts with.
constexpr size_t kDefaultFetchMemoryBudget = size_t(384) << 20;

// The most connections a memory budget allows when the largest fetch of the pass is `fetchBytes` bytes:
// (n + 2) x fetchBytes x kReplyMemoryFactor <= budget; at least 1, at most kMaxAutoConnections.
size_t connectionsInBudget(uint64_t fetchBytes, size_t budgetBytes);

class ConnectionTuner {
public:
    struct Config {
        size_t start = 4;                  // the count the pull starts at (never gone below)
        size_t cap = kMaxAutoConnections;  // never above this (below start: no growth)
        std::function<double()> now;       // seconds on a clock that never goes back; default: the steady clock
        std::function<uint64_t()> arrived;  // body bytes that have arrived so far (all downloads); default: gBodyBytesArrived
        std::function<bool()> mayGrow;     // asked before each step up: false for a speed limit, and so on; default: yes
    };
    explicit ConnectionTuner(Config config);
    // The count to use now. Read freely from any thread.
    size_t current() const { return count_.load(); }
    // A pass of a pull begins: the clock for the report of seconds at each count starts (the first call only), and the
    // span being measured is dropped (the time before this call, a sync or a snapshot, is not the line's).
    void begin();
    // One fetch has ended, `packsLeft` fetches not yet asked for. Any thread.
    void completed(size_t packsLeft);
    // The most connections this pass may use (the pool's threads, the memory budget for the largest fetch of the
    // plan); never below the count the pull started with. A count above it goes down to it at once.
    void setPassCap(size_t cap);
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
    uint64_t bytesNow() const;
    void setCount(size_t n, double at);
    void restartSpan(double at);
    void onSpan(double rate, size_t packsLeft, double at);
    void tryStep(size_t packsLeft, double at);

    Config c_;
    std::mutex m_;
    std::atomic<size_t> count_;
    std::atomic<size_t> peak_;
    std::atomic<bool> probing_{false}, done_{false};
    size_t best_;        // the last count that helped (the start count to begin with)
    size_t passCap_;
    double ref_ = 0;     // what a step is compared with: the mean of the last two spans at best_
    std::vector<double> rates_;  // spans measured at the count in use since it last changed (at most the last two)
    size_t good_ = 0;    // spans of the step being tried that beat ref_ by the margin, in a row
    bool measuring_ = false;  // false: still settling after a change of count
    double phaseFrom_ = 0;
    uint64_t bytesFrom_ = 0;
    bool begun_ = false;
    double segmentFrom_ = 0;
    std::vector<std::pair<size_t, double>> line_;
};

}  // namespace jd
