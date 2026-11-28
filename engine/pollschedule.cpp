#include "pollschedule.h"
#include <algorithm>

namespace jd {

PollSchedule::PollSchedule(int64_t nowMs)
    : lastChange_(nowMs), lastPoll_(nowMs), lastFind_(nowMs), next_(nowMs + kPollActiveMs) {}

void PollSchedule::localChange(int64_t nowMs) {
    lastChange_ = nowMs;
    next_ = std::min(next_, nowMs + kPollActiveMs);
}

void PollSchedule::polled(int64_t nowMs, bool foundNew, bool foundDevices) {
    lastPoll_ = nowMs;
    if (foundNew) lastChange_ = nowMs;
    if (foundDevices) lastFind_ = nowMs;
    next_ = nowMs + intervalMs(nowMs);
}

bool PollSchedule::pollDue(int64_t nowMs) const { return nowMs >= next_; }

bool PollSchedule::quiet(int64_t nowMs) const { return nowMs - lastChange_ >= kPollQuietAfterMs; }

bool PollSchedule::findDevicesDue(int64_t nowMs) const {
    return nowMs - lastFind_ >= (quiet(nowMs) ? kFindDevicesIdleMs : kFindDevicesActiveMs);
}

int64_t PollSchedule::intervalMs(int64_t nowMs) const {
    const int64_t q = nowMs - lastChange_;
    if (q < kPollQuietAfterMs) return kPollActiveMs;
    if (q < kPollQuietAfterMs + 5 * 60 * 1000) return kPollStepOneMs;
    if (q < kPollQuietAfterMs + 10 * 60 * 1000) return kPollStepTwoMs;
    return kPollIdleMs;
}

}  // namespace jd
