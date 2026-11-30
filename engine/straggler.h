// Noticing a request that crawls while its neighbours run at full speed (measured Nov 29-30, 2026; docs/design.md,
// "A request that crawls"). No cause is known, so the rule looks only at the rates: a request that is far slower than
// the others of its kind in the same pool is abandoned and asked again on a new connection.
//
// A watch belongs to one store, so its flights are the requests of one pool. The rule needs no network and no real
// clock: the clock is injected and the transfer reports its own bytes, so the model of a line in the tests drives
// the same code the libcurl client does.
#pragma once
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace jd {

// The rule, with its named constants. A request is a straggler when ALL of these hold:
//   - it is at least minAgeS old (a request that has just begun has nothing to show);
//   - at least minLeft bytes of it are still to come (a nearly finished request is left to finish);
//   - at least minPeers OTHER requests of the same kind are in flight and at least peerMinAgeS old (so, with itself,
//     at least three: one request is no comparison, and two only say which is the slower, not which is wrong);
//   - its rate over the last windowS seconds is below `fraction` of the median rate of those peers over the same span;
//   - it has been rescued fewer than maxRescues times already (after that it is left to finish);
//   - no speed limit is in force (a limit makes every request slow on purpose).
struct RescueRule {
    double minAgeS = 5.0;
    double windowS = 4.0;
    double fraction = 0.2;  // one fifth
    uint64_t minLeft = uint64_t(1) << 20;
    size_t minPeers = 2;
    double peerMinAgeS = 2.0;
    int maxRescues = 2;
    double sampleS = 0.2;  // the transfer is looked at at most this often
};

enum class FlightKind { Get, Put };

// What a rescue saw, for the speed tool (measurement only).
struct RescueInfo {
    FlightKind kind = FlightKind::Get;
    double ageS = 0;       // how old the request was
    double rate = 0;       // its own bytes per second over the window
    double peerRate = 0;   // the peers' median
    size_t peers = 0;
    uint64_t done = 0, left = 0;
};

class StragglerWatch {
public:
    using Clock = std::function<double()>;  // seconds, never going back; default: the steady clock
    explicit StragglerWatch(RescueRule rule = {}, Clock now = nullptr);
    StragglerWatch(const StragglerWatch &) = delete;
    StragglerWatch &operator=(const StragglerWatch &) = delete;

    // One request in flight. Registered while it lives. The transfer (libcurl's progress callback, or a test's model)
    // calls progress() with the bytes it has moved so far.
    class Flight {
    public:
        ~Flight();
        // The bytes moved so far in this try. True: abandon it (and it stays true). Cheap to call often.
        bool progress(uint64_t done);
        // The size of this try's body when the transfer learns it (a reply's Content-Length).
        void setTotal(uint64_t total);
        // The try begins again from nothing (the client asked again on its own, on a new connection).
        void restart();
        RescueInfo info() const;
        // The bytes this try is expected to bring (0: not known yet).
        uint64_t total() const;

    private:
        friend class StragglerWatch;
        Flight(StragglerWatch &w, FlightKind k, uint64_t total, int rescuesUsed, std::function<bool()> limited);
        struct Sample { double t; uint64_t done; };
        StragglerWatch &w_;
        const FlightKind kind_;
        uint64_t total_;
        const int rescuesUsed_;
        std::function<bool()> limited_;
        double startS_ = 0;
        uint64_t done_ = 0;
        std::deque<Sample> samples_;
        bool abandoned_ = false;
        RescueInfo info_;
    };

    // A request of `kind` begins. `total` is its body's size when known (0: the transfer will say), `rescuesUsed` how
    // many times this request has been abandoned already, `limited` says whether a speed limit is in force now.
    std::unique_ptr<Flight> begin(FlightKind kind, uint64_t total, int rescuesUsed, std::function<bool()> limited = nullptr);
    size_t inFlight() const;
    const RescueRule &rule() const { return rule_; }
    double now() const { return now_(); }

private:
    // The rate of `f` over the last windowS seconds up to its latest sample (-1: too short a span to say).
    double rateOf(const Flight &f) const;
    RescueRule rule_;
    Clock now_;
    mutable std::mutex m_;
    std::vector<Flight *> flights_;
};

}  // namespace jd
