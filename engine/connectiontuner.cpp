#include "connectiontuner.h"

#include <algorithm>
#include <chrono>

namespace jd {

size_t connectionsInBudget(size_t packBytes, size_t budgetBytes) {
    if (packBytes == 0) return kMaxAutoConnections;
    const size_t slots = budgetBytes / packBytes;
    if (slots <= 3) return 1;
    return std::min(kMaxAutoConnections, slots - 2);
}

ConnectionTuner::ConnectionTuner(Config config) : c_(std::move(config)), count_(std::max<size_t>(1, c_.start)), peak_(count_.load()), best_(count_.load()) {
    c_.start = count_.load();
    c_.cap = std::max(c_.cap, c_.start);
    startWindow(c_.start);
}

double ConnectionTuner::nowS() const {
    if (c_.now) return c_.now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void ConnectionTuner::begin() {
    std::lock_guard<std::mutex> lock(m_);
    if (begun_) return;
    begun_ = true;
    segmentFrom_ = nowS();
}

void ConnectionTuner::limitCap(size_t cap) {
    std::lock_guard<std::mutex> lock(m_);
    c_.cap = std::max(count_.load(), std::min(c_.cap, cap));
}

void ConnectionTuner::setCount(size_t n, double at) {
    if (n == count_.load()) return;
    if (begun_) {
        line_.push_back({count_.load(), std::max(0.0, at - segmentFrom_)});
        segmentFrom_ = at;
    }
    count_ = n;
    peak_ = std::max(peak_.load(), n);
}

void ConnectionTuner::startWindow(size_t skip) {
    skip_ = std::max<size_t>(1, skip);
    seen_ = 0;
    bytes_ = 0;
    want_ = kWindowPacksPerConnection * count_.load();
}

void ConnectionTuner::force(size_t n) {
    std::lock_guard<std::mutex> lock(m_);
    setCount(std::max<size_t>(1, n), nowS());
    probing_ = false;
    done_ = true;
}

void ConnectionTuner::tryStep(size_t packsLeft, double at) {
    const size_t next = std::min(c_.cap, count_.load() + kFetchStep);
    if (next <= count_.load() || packsLeft < kProbePacksPerConnection * next || (c_.mayGrow && !c_.mayGrow())) {
        probing_ = false;
        done_ = true;
        return;
    }
    const size_t old = count_.load();
    setCount(next, at);
    probing_ = true;
    startWindow(old);
}

void ConnectionTuner::decide(double rate, size_t packsLeft, double at) {
    if (probing_) {
        if (rate >= bestRate_ * (1.0 + kMinStepGain)) {
            best_ = count_.load();
            bestRate_ = rate;
            tryStep(packsLeft, at);
        } else {
            setCount(best_, at);  // the last count that helped
            probing_ = false;
            done_ = true;
        }
        return;
    }
    best_ = count_.load();
    bestRate_ = rate;
    tryStep(packsLeft, at);
}

void ConnectionTuner::completed(uint64_t bytes, size_t packsLeft) {
    if (done_) return;
    std::lock_guard<std::mutex> lock(m_);
    if (done_) return;
    const double at = nowS();
    if (skip_ > 0) {
        if (--skip_ == 0) from_ = at;
        return;
    }
    bytes_ += bytes;
    ++seen_;
    const double span = at - from_;
    if (seen_ < want_ || span < kMinWindowSeconds) return;
    decide(double(bytes_) / span, packsLeft, at);
}

std::vector<std::pair<size_t, double>> ConnectionTuner::timeline() {
    std::lock_guard<std::mutex> lock(m_);
    std::vector<std::pair<size_t, double>> out;
    for (const auto &p : line_) {
        if (!out.empty() && out.back().first == p.first) out.back().second += p.second;
        else out.push_back(p);
    }
    if (begun_) {
        const double last = std::max(0.0, nowS() - segmentFrom_);
        if (!out.empty() && out.back().first == count_.load()) out.back().second += last;
        else out.push_back({count_.load(), last});
    }
    return out;
}

}  // namespace jd
