#include "ratelimit.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace jd {

RateLimiter::RateLimiter(NowNs now, SleepNs sleep) : now_(std::move(now)), sleep_(std::move(sleep)) {
    if (!now_)
        now_ = [] {
            return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch()).count());
        };
    if (!sleep_) sleep_ = [](int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); };
}

void RateLimiter::setRate(uint64_t bytesPerSecond) {
    std::lock_guard<std::mutex> lock(m_);
    rate_ = bytesPerSecond;
    started_ = false;  // the bucket starts over at the new rate
}

uint64_t RateLimiter::rate() const {
    std::lock_guard<std::mutex> lock(m_);
    return rate_;
}

int64_t RateLimiter::reserve(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(m_);
    if (rate_ == 0) return 0;
    const double capacity = std::max<double>(16 * 1024, double(rate_) / 10);
    const int64_t now = now_();
    if (!started_) {
        started_ = true;
        tokens_ = capacity;
        last_ = now;
    } else if (now > last_) {
        tokens_ = std::min(capacity, tokens_ + double(now - last_) * double(rate_) / 1e9);
        last_ = now;
    }
    tokens_ -= double(bytes);
    if (tokens_ >= 0) return 0;
    return int64_t(-tokens_ / double(rate_) * 1e9);
}

void RateLimiter::take(uint64_t bytes) {
    const int64_t wait = reserve(bytes);
    if (wait > 0) sleep_(wait);
}

}  // namespace jd
