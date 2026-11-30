#include "straggler.h"
#include <algorithm>
#include "putprobe.h"

namespace jd {

StragglerWatch::StragglerWatch(RescueRule rule, Clock now) : rule_(rule), now_(now ? std::move(now) : Clock(steadySeconds)) {}

std::unique_ptr<StragglerWatch::Flight> StragglerWatch::begin(FlightKind kind, uint64_t total, int rescuesUsed, std::function<bool()> limited) {
    std::unique_ptr<Flight> f(new Flight(*this, kind, total, rescuesUsed, std::move(limited)));
    std::lock_guard<std::mutex> lock(m_);
    f->startS_ = now_();
    f->samples_.push_back({f->startS_, 0});
    flights_.push_back(f.get());
    return f;
}

size_t StragglerWatch::inFlight() const {
    std::lock_guard<std::mutex> lock(m_);
    return flights_.size();
}

StragglerWatch::Flight::Flight(StragglerWatch &w, FlightKind k, uint64_t total, int rescuesUsed, std::function<bool()> limited)
    : w_(w), kind_(k), total_(total), rescuesUsed_(rescuesUsed), limited_(std::move(limited)) {}

StragglerWatch::Flight::~Flight() {
    std::lock_guard<std::mutex> lock(w_.m_);
    w_.flights_.erase(std::remove(w_.flights_.begin(), w_.flights_.end(), this), w_.flights_.end());
}

void StragglerWatch::Flight::setTotal(uint64_t total) {
    std::lock_guard<std::mutex> lock(w_.m_);
    total_ = total;
}

uint64_t StragglerWatch::Flight::total() const {
    std::lock_guard<std::mutex> lock(w_.m_);
    return total_;
}

void StragglerWatch::Flight::restart() {
    std::lock_guard<std::mutex> lock(w_.m_);
    startS_ = w_.now_();
    done_ = 0;
    samples_.clear();
    samples_.push_back({startS_, 0});
}

RescueInfo StragglerWatch::Flight::info() const {
    std::lock_guard<std::mutex> lock(w_.m_);
    return info_;
}

double StragglerWatch::rateOf(const Flight &f) const {
    if (f.samples_.empty()) return -1;
    const Flight::Sample last = f.samples_.back();
    Flight::Sample base = f.samples_.front();
    for (const auto &s : f.samples_) {
        if (s.t <= last.t - rule_.windowS) base = s;
        else break;
    }
    const double span = last.t - base.t;
    if (span < 0.5) return -1;
    return double(last.done - std::min(last.done, base.done)) / span;
}

bool StragglerWatch::Flight::progress(uint64_t done) {
    std::lock_guard<std::mutex> lock(w_.m_);
    if (abandoned_) return true;
    if (done < done_) return false;  // a try that began again: restart() is the way to say so
    done_ = done;
    const RescueRule &rule = w_.rule_;
    const double now = w_.now_();
    if (now - samples_.back().t < rule.sampleS) return false;
    samples_.push_back({now, done});
    // Keep one sample at or before the start of the window, and nothing older.
    while (samples_.size() > 2 && samples_[1].t <= now - rule.windowS) samples_.pop_front();
    const double age = now - startS_;
    if (rescuesUsed_ >= rule.maxRescues || total_ == 0 || age < rule.minAgeS) return false;
    if (done >= total_ || total_ - done < rule.minLeft) return false;
    if (limited_ && limited_()) return false;
    std::vector<double> peers;
    for (const Flight *p : w_.flights_) {
        if (p == this || p->kind_ != kind_ || p->abandoned_) continue;
        if (p->samples_.empty() || p->samples_.back().t - p->startS_ < rule.peerMinAgeS) continue;
        const double r = w_.rateOf(*p);
        if (r >= 0) peers.push_back(r);
    }
    if (peers.size() < rule.minPeers) return false;
    std::sort(peers.begin(), peers.end());
    const size_t n = peers.size();
    const double typical = n % 2 ? peers[n / 2] : (peers[n / 2 - 1] + peers[n / 2]) / 2;
    const double own = w_.rateOf(*this);
    if (own < 0 || own >= typical * rule.fraction) return false;
    abandoned_ = true;
    info_.kind = kind_;
    info_.ageS = age;
    info_.rate = own;
    info_.peerRate = typical;
    info_.peers = n;
    info_.done = done;
    info_.left = total_ - done;
    return true;
}

}  // namespace jd
