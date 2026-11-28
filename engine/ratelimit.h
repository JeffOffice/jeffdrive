// A speed limit for the whole device: one token bucket shared by every
// transfer that goes the same way, so that four connections together keep to
// the number, not each. The clock and the sleep are injected so a test can
// pretend. Safe to call from many threads; the rate may change at any time.
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>

namespace jd {

class RateLimiter {
public:
    using NowNs = std::function<int64_t()>;       // a clock that never goes back, in nanoseconds
    using SleepNs = std::function<void(int64_t)>;  // waits that long
    // Default: the steady clock and a real sleep.
    explicit RateLimiter(NowNs now = nullptr, SleepNs sleep = nullptr);

    // Bytes per second; 0 is no limit. Takes effect at the next take().
    void setRate(uint64_t bytesPerSecond);
    uint64_t rate() const;
    // Waits until `bytes` may go, then counts them. The bucket holds at most a tenth of a second's
    // worth (at least 16 KB), so a pause is not made up for by a burst afterward. Callers pass a
    // few KB at a time; a larger number simply waits longer.
    void take(uint64_t bytes);
    // How long a caller must wait before `bytes` may go, counting them as taken (nanoseconds).
    int64_t reserve(uint64_t bytes);

private:
    NowNs now_;
    SleepNs sleep_;
    mutable std::mutex m_;
    uint64_t rate_ = 0;
    double tokens_ = 0;
    int64_t last_ = 0;
    bool started_ = false;
};

// The two limits of one device. Shared by the transfers of its store.
struct TransferLimits {
    RateLimiter upload, download;
    TransferLimits() = default;
    TransferLimits(RateLimiter::NowNs now, RateLimiter::SleepNs sleep) : upload(now, sleep), download(now, sleep) {}
};

}  // namespace jd
