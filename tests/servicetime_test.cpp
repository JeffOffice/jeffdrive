// The guard on the service's clock (engine/servicetime.h): each refusal on its own, the edges, and that an accepted time is remembered.
#include "check.h"
#include "memstore.h"
#include "servicetime.h"

using namespace jd;

namespace {
constexpr int64_t kLocal = 1'800'000'000;
Result<int64_t> given(int64_t t) {
    Result<int64_t> r;
    r.value = t;
    return r;
}
Result<int64_t> missing() {
    Result<int64_t> r;
    r.status = Status::error(Status::Unavailable, "the service gave no time");
    return r;
}
}  // namespace

TEST(service_time_guard_accepts_an_honest_clock) {
    ServiceClockGuard g;
    TimeVerdict v = g.check(given(kLocal + 5), kLocal);
    CHECK(v.ok() && v.refusal == TimeRefusal::None && v.serviceTime == kLocal + 5 && v.reason.empty());
    CHECK_EQ(g.remembered(), kLocal + 5);
}

TEST(service_time_guard_refuses_a_missing_date) {
    ServiceClockGuard g;
    TimeVerdict v = g.check(missing(), kLocal);
    CHECK(!v.ok() && v.refusal == TimeRefusal::Missing && !v.reason.empty());
    CHECK_EQ(g.remembered(), kNoTime);
}

TEST(service_time_guard_refuses_over_an_hour_from_local_either_way) {
    ServiceClockGuard g;
    CHECK(g.check(given(kLocal + 3600), kLocal).ok());          // exactly an hour is allowed
    CHECK(g.check(given(kLocal + 3601), kLocal).refusal == TimeRefusal::FarFromLocal);
    ServiceClockGuard h;
    CHECK(h.check(given(kLocal - 3600), kLocal).ok());
    CHECK(h.check(given(kLocal - 3601), kLocal).refusal == TimeRefusal::FarFromLocal);
    // a refused time is not remembered
    ServiceClockGuard k;
    CHECK(k.check(given(kLocal + 7200), kLocal).refusal == TimeRefusal::FarFromLocal);
    CHECK_EQ(k.remembered(), kNoTime);
    // a year off, the case the wait must survive
    CHECK(k.check(given(kLocal + 365 * 24 * 3600), kLocal).refusal == TimeRefusal::FarFromLocal);
}

TEST(service_time_guard_refuses_a_time_before_any_last_modified_seen) {
    ServiceClockGuard g;
    g.sawModified(kNoTime);   // nothing seen is not a time
    CHECK(g.newestModified() == kNoTime);
    g.sawModified(kLocal - 100);
    g.sawModified(kLocal - 50);
    g.sawModified(kLocal - 500);
    CHECK_EQ(g.newestModified(), kLocal - 50);
    CHECK(g.check(given(kLocal - 51), kLocal).refusal == TimeRefusal::BeforeLastModified);
    CHECK(g.check(given(kLocal - 50), kLocal).ok());             // the same second is fine
    std::vector<ListedObject> listing = {{"a", kLocal - 10}, {"b", kNoTime}, {"c", kLocal - 20}};
    g.sawModified(listing);
    CHECK_EQ(g.newestModified(), kLocal - 10);
    CHECK(g.check(given(kLocal - 11), kLocal).refusal == TimeRefusal::BeforeLastModified);
    CHECK(g.check(given(kLocal), kLocal).ok());
}

TEST(service_time_guard_refuses_a_time_before_the_remembered_one) {
    ServiceClockGuard g(kLocal - 10);   // an earlier run accepted this
    CHECK(g.check(given(kLocal - 11), kLocal).refusal == TimeRefusal::BeforeRemembered);
    CHECK(g.check(given(kLocal - 10), kLocal).ok());
    CHECK(g.check(given(kLocal + 20), kLocal).ok());
    CHECK_EQ(g.remembered(), kLocal + 20);
    TimeVerdict back = g.check(given(kLocal + 19), kLocal);      // went back by a second within one run
    CHECK(back.refusal == TimeRefusal::BeforeRemembered && !back.reason.empty());
    CHECK_EQ(g.remembered(), kLocal + 20);                       // a refusal never lowers it
}

TEST(service_time_guard_reads_a_store_and_each_refusal_has_its_own_words) {
    jdtest::MemStore m;
    m.serviceClock = [] { return kLocal + 1; };
    ServiceClockGuard g;
    CHECK(g.check(m, kLocal).ok());
    m.serviceClockFails = true;
    TimeVerdict miss = g.check(m, kLocal);
    CHECK(miss.refusal == TimeRefusal::Missing);
    m.serviceClockFails = false;
    m.serviceClock = [] { return kLocal + 99999; };
    TimeVerdict far = g.check(m, kLocal);
    m.serviceClock = [] { return kLocal - 5; };
    TimeVerdict back = g.check(m, kLocal);
    CHECK(back.refusal == TimeRefusal::BeforeRemembered);
    g.sawModified(kLocal + 100);
    ServiceClockGuard g2(kNoTime);
    g2.sawModified(kLocal + 100);
    TimeVerdict early = g2.check(given(kLocal), kLocal);
    CHECK(early.refusal == TimeRefusal::BeforeLastModified);
    CHECK(miss.reason != far.reason && far.reason != back.reason && back.reason != early.reason && early.reason != miss.reason);
}
