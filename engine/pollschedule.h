// When to ask the bucket "anything new?": a small pure class with no thread
// and no clock of its own. Every call is given the time (ms, any steady
// origin), so a test can run a month in a moment. The app calls pollDue()
// from its own timer, then Device::poll(findDevicesDue()), then polled().
//
// While something changed lately (here, or found by a poll) it asks every
// 30 seconds. After 10 quiet minutes it backs off in steps to every 5
// minutes; a local change or a poll that found something returns to 30 s.
// Looking for computers it has never heard of costs a list, so that is asked
// for less often: every 10 minutes while active, once an hour when quiet.
#pragma once
#include <cstdint>

namespace jd {

// The numbers of the schedule, all in one place.
constexpr int64_t kPollActiveMs = 30 * 1000;             // while something changed lately
constexpr int64_t kPollQuietAfterMs = 10 * 60 * 1000;    // no change for this long: back off
constexpr int64_t kPollStepOneMs = 60 * 1000;            // after 10 quiet minutes
constexpr int64_t kPollStepTwoMs = 2 * 60 * 1000;        // after 15
constexpr int64_t kPollIdleMs = 5 * 60 * 1000;           // after 20, and from then on
constexpr int64_t kFindDevicesActiveMs = 10 * 60 * 1000;  // at most this often while active
constexpr int64_t kFindDevicesIdleMs = 60 * 60 * 1000;    // and once an hour when quiet

class PollSchedule {
public:
    // The program has just started (that start did its own look at the bucket
    // and its own search for computers): active, first poll in 30 s.
    explicit PollSchedule(int64_t nowMs);
    // Something changed on this computer, or the user came back: active again,
    // and the next poll is due within 30 s of now.
    void localChange(int64_t nowMs);
    // A poll finished. `foundNew`: it read another computer's changes (active
    // again). `foundDevices`: it also searched for computers not seen before.
    void polled(int64_t nowMs, bool foundNew, bool foundDevices);
    bool pollDue(int64_t nowMs) const;
    int64_t nextPollAtMs() const { return next_; }
    // Whether the next poll should also search for new computers.
    bool findDevicesDue(int64_t nowMs) const;
    // True once nothing has changed for kPollQuietAfterMs.
    bool quiet(int64_t nowMs) const;
    // The wait that applies after a poll made at `nowMs`.
    int64_t intervalMs(int64_t nowMs) const;

private:
    int64_t lastChange_, lastPoll_, lastFind_, next_;
};

}  // namespace jd
