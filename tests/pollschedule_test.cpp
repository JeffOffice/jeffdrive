// The schedule is pure: these tests hand it the time.
#include "check.h"
#include "pollschedule.h"

using namespace jd;

namespace {
constexpr int64_t kSec = 1000, kMin = 60 * 1000;
}

TEST(schedule_asks_every_30_seconds_while_active) {
    PollSchedule s(0);
    CHECK(!s.pollDue(29 * kSec));
    CHECK(s.pollDue(30 * kSec));
    s.polled(30 * kSec, false, false);
    CHECK_EQ(s.nextPollAtMs(), 60 * kSec);
    CHECK(!s.pollDue(59 * kSec));
    CHECK(s.pollDue(60 * kSec));
    // a poll made late counts from when it was made, not from when it was due
    s.polled(75 * kSec, false, false);
    CHECK_EQ(s.nextPollAtMs(), 105 * kSec);
}

TEST(schedule_backs_off_in_steps_after_ten_quiet_minutes) {
    PollSchedule s(0);
    CHECK_EQ(s.intervalMs(9 * kMin + 59 * kSec), kPollActiveMs);
    CHECK_EQ(s.intervalMs(10 * kMin), 60 * kSec);
    CHECK_EQ(s.intervalMs(14 * kMin + 59 * kSec), 60 * kSec);
    CHECK_EQ(s.intervalMs(15 * kMin), 120 * kSec);
    CHECK_EQ(s.intervalMs(19 * kMin + 59 * kSec), 120 * kSec);
    CHECK_EQ(s.intervalMs(20 * kMin), 5 * kMin);
    CHECK_EQ(s.intervalMs(24 * 60 * kMin), 5 * kMin);
    CHECK(!s.quiet(10 * kMin - 1));
    CHECK(s.quiet(10 * kMin));
    // walking it with polls made on time: the waits grow and stop at 5 minutes
    int64_t t = 0, last = 0;
    int polls = 0;
    while (t < 60 * kMin && polls < 200) {
        t = s.nextPollAtMs();
        s.polled(t, false, false);
        CHECK(s.nextPollAtMs() - t >= last || s.nextPollAtMs() - t == kPollIdleMs);
        last = s.nextPollAtMs() - t;
        ++polls;
    }
    CHECK_EQ(last, kPollIdleMs);
    CHECK_EQ(polls, 20 + 5 + 3 + 8);  // 30 s to 10 min, 1 min to 15, 2 min to 21, then every 5 past the hour
}

TEST(schedule_a_local_change_or_a_found_batch_goes_back_to_30_seconds) {
    PollSchedule s(0);
    int64_t t = 0;
    for (int guard = 0; t < 40 * kMin && guard < 200; ++guard) { t = s.nextPollAtMs(); s.polled(t, false, false); }
    CHECK_EQ(s.nextPollAtMs() - t, kPollIdleMs);
    // a change here: the next poll is no later than 30 s from now
    s.localChange(t + 1 * kMin);
    CHECK_EQ(s.nextPollAtMs(), t + 1 * kMin + 30 * kSec);
    CHECK(s.pollDue(t + 1 * kMin + 30 * kSec));
    CHECK(!s.pollDue(t + 1 * kMin + 29 * kSec));
    // and for the next 10 minutes it stays at 30 s
    int64_t u = s.nextPollAtMs();
    s.polled(u, false, false);
    CHECK_EQ(s.nextPollAtMs() - u, kPollActiveMs);
    // a change never pushes a poll that is due sooner away
    PollSchedule q(0);
    q.polled(25 * kSec, false, false);
    q.localChange(26 * kSec);
    CHECK_EQ(q.nextPollAtMs(), 55 * kSec);
    // a poll that found something: active again from that moment
    int64_t v = 3 * 60 * kMin;
    PollSchedule r(0);
    r.polled(v, true, false);
    CHECK_EQ(r.nextPollAtMs() - v, kPollActiveMs);
    r.polled(v + 9 * kMin, false, false);
    CHECK_EQ(r.nextPollAtMs() - (v + 9 * kMin), kPollActiveMs);
    r.polled(v + 10 * kMin, false, false);
    CHECK_EQ(r.nextPollAtMs() - (v + 10 * kMin), 60 * kSec);
}

TEST(schedule_searches_for_new_computers_every_10_minutes_when_active_hourly_when_quiet) {
    PollSchedule s(0);  // the start itself looked
    CHECK(!s.findDevicesDue(59 * kMin + 59 * kSec));  // quiet since the start: an hour
    CHECK(s.findDevicesDue(60 * kMin));
    s.polled(60 * kMin, false, true);
    CHECK(!s.findDevicesDue(119 * kMin + 59 * kSec));
    CHECK(s.findDevicesDue(120 * kMin));
    s.polled(90 * kMin, false, false);  // a poll without a search does not move it
    CHECK(s.findDevicesDue(120 * kMin));
    // a change makes it active: every 10 minutes from the last search
    s.polled(120 * kMin, false, true);
    s.localChange(125 * kMin);
    CHECK(!s.findDevicesDue(129 * kMin + 59 * kSec));
    CHECK(s.findDevicesDue(130 * kMin));
    // active from the start of the day: the 10 minutes count from the start's own search
    PollSchedule a(0);
    a.localChange(5 * kMin);
    CHECK(!a.findDevicesDue(9 * kMin + 59 * kSec));
    CHECK(a.findDevicesDue(10 * kMin));
}
