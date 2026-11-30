#include "connectiontuner.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "putprobe.h"

namespace jd {

size_t connectionsInBudget(uint64_t fetchBytes, size_t budgetBytes) {
    if (fetchBytes == 0) return kMaxAutoConnections;
    const double per = double(fetchBytes) * kReplyMemoryFactor;
    const double slots = std::floor(double(budgetBytes) / per);
    if (slots <= 3) return 1;
    return std::min<size_t>(kMaxAutoConnections, size_t(slots) - 2);
}

ConnectionTuner::ConnectionTuner(Config config)
    : c_(std::move(config)), count_(std::max<size_t>(1, c_.start)), peak_(count_.load()), best_(count_.load()), passCap_(0) {
    c_.start = count_.load();
    c_.cap = std::max(c_.cap, c_.start);
    passCap_ = c_.cap;
    restartSpan(nowS());
}

double ConnectionTuner::nowS() const {
    if (c_.now) return c_.now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint64_t ConnectionTuner::bytesNow() const {
    if (c_.arrived) return c_.arrived();
    return gBodyBytesArrived.load(std::memory_order_relaxed);
}

void ConnectionTuner::begin() {
    std::lock_guard<std::mutex> lock(m_);
    const double at = nowS();
    if (!begun_) {
        begun_ = true;
        segmentFrom_ = at;
    }
    if (!done_) restartSpan(at);
}

void ConnectionTuner::setPassCap(size_t cap) {
    std::lock_guard<std::mutex> lock(m_);
    passCap_ = std::max(c_.start, std::min(c_.cap, cap));
    if (count_.load() <= passCap_) return;
    const double at = nowS();
    setCount(passCap_, at);
    best_ = std::min(best_, passCap_);
    probing_ = false;
    rates_.clear();
    ref_ = 0;
    good_ = 0;
    if (!done_) restartSpan(at);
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

// Waits for the settle time, then measures from the first look after it.
void ConnectionTuner::restartSpan(double at) {
    measuring_ = false;
    phaseFrom_ = at;
}

void ConnectionTuner::force(size_t n) {
    std::lock_guard<std::mutex> lock(m_);
    setCount(std::max<size_t>(1, n), nowS());
    probing_ = false;
    done_ = true;
}

void ConnectionTuner::tryStep(size_t packsLeft, double at) {
    const size_t next = std::min(passCap_, count_.load() + kFetchStep);
    if (next <= count_.load() || packsLeft < kProbePacksPerConnection * next || (c_.mayGrow && !c_.mayGrow())) {
        probing_ = false;
        done_ = true;
        return;
    }
    setCount(next, at);
    probing_ = true;
    good_ = 0;
    rates_.clear();
    restartSpan(at);
}

void ConnectionTuner::onSpan(double rate, size_t packsLeft, double at) {
    rates_.push_back(rate);
    if (rates_.size() > kSpansToKeep) rates_.erase(rates_.begin());
    if (!probing_) {
        if (rates_.size() < kSpansBeforeStep) return;  // the count in use is measured twice before it is stepped from
        ref_ = (rates_[0] + rates_[1]) / 2;
        best_ = count_.load();
        tryStep(packsLeft, at);
        return;
    }
    if (rate < ref_ * (1.0 + kMinStepGain)) {
        setCount(best_, at);  // the last count that helped
        probing_ = false;
        done_ = true;
        return;
    }
    if (++good_ < kSpansToKeep) return;
    best_ = count_.load();
    ref_ = (rates_[0] + rates_[1]) / 2;
    tryStep(packsLeft, at);
}

void ConnectionTuner::completed(size_t packsLeft) {
    if (done_) return;
    std::lock_guard<std::mutex> lock(m_);
    if (done_) return;
    const double at = nowS();
    const uint64_t bytes = bytesNow();
    if (!measuring_) {
        if (at - phaseFrom_ < kSettleSeconds) return;
        measuring_ = true;
        phaseFrom_ = at;
        bytesFrom_ = bytes;
        return;
    }
    const double span = at - phaseFrom_;
    if (span < kMeasureSeconds) return;
    const double rate = double(bytes - std::min(bytes, bytesFrom_)) / span;
    phaseFrom_ = at;  // the next span follows at once, at the same count (a step settles first)
    bytesFrom_ = bytes;
    onSpan(rate, packsLeft, at);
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
