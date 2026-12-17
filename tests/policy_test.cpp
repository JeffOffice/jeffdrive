// The retention policy objects (engine/policy.h) and the effective retention: the longest setting in force at any moment
// of the last 7 days.
#include <algorithm>
#include <memory>
#include "check.h"
#include "device.h"
#include "folderstore.h"
#include "history.h"
#include "memstore.h"
#include "platform.h"
#include "policy.h"

using namespace jd;
using jdtest::MemStore;

namespace {
constexpr int64_t kDay = 24 * 3600;
const DeviceId kA = [] { DeviceId d{}; d[0] = 1; return d; }();
const DeviceId kB = [] { DeviceId d{}; d[0] = 2; return d; }();

PolicyEntry pol(const DeviceId &d, uint64_t n, uint64_t days, int64_t at, bool initial = false) {
    PolicyEntry e;
    e.device = d;
    e.number = n;
    e.days = days;
    e.atSeconds = at;
    e.initial = initial;
    return e;
}

// A tiny deterministic generator for the property runs.
struct Rng {
    uint64_t s;
    uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
    uint64_t below(uint64_t n) { return next() % n; }
};
const uint64_t kValues[] = {7, 30, 365, kForeverDays};
}  // namespace

TEST(policy_keys_roundtrip) {
    const std::string k = policyKey(kA, 12);
    CHECK_EQ(k, policyPrefix(kA) + "00000012");
    DeviceId d;
    uint64_t n = 0;
    CHECK(parsePolicyKey(k, d, n) && d == kA && n == 12);
    CHECK(!parsePolicyKey(policyPrefix(kA) + "00000000", d, n));
    CHECK(!parsePolicyKey(policyPrefix(kA) + "0000001x", d, n));
    CHECK(!parsePolicyKey("roster/00000001", d, n));
}

TEST(policy_object_plain_and_sealed) {
    PolicyEntry e = pol(kA, 3, 365, 1'700'000'000, true);
    for (int sealed = 0; sealed < 2; ++sealed) {
        auto crypto = sealed ? OwnedCrypto::make(DriveKey::generate()) : nullptr;
        const DriveCrypto *c = crypto ? crypto->crypto() : nullptr;
        Bytes o = encodePolicy(e, c);
        auto back = decodePolicy(o, kA, 3, c);
        CHECK(back.ok());
        CHECK(back.value.days == 365 && back.value.atSeconds == 1'700'000'000 && back.value.initial && back.value.number == 3);
        if (sealed) {
            CHECK(!decodePolicy(o, kA, 4, c).ok());  // bound to its key
            CHECK(!decodePolicy(o, kB, 3, c).ok());
            auto other = OwnedCrypto::make(DriveKey::generate());
            CHECK(!decodePolicy(o, kA, 3, other->crypto()).ok());
            CHECK(!decodePolicy(encodePolicy(e, nullptr), kA, 3, c).ok());  // a plain object on an encrypted drive
        }
    }
    Bytes o = encodePolicy(e, nullptr);
    o.pop_back();
    CHECK(!decodePolicy(o, kA, 3, nullptr).ok());
    CHECK(!decodePolicy(Bytes(), kA, 3, nullptr).ok());
}

TEST(policy_write_numbers_never_replace_and_read_back) {
    MemStore mem;
    int64_t now = 1'800'000'000;
    mem.serviceClock = [&] { return now; };
    auto w1 = writePolicy(mem, nullptr, kA, 30, true);
    CHECK(w1.ok() && w1.value.number == 1 && w1.value.atSeconds == now && w1.value.initial);
    now += 5 * kDay;
    auto w2 = writePolicy(mem, nullptr, kA, 7);
    CHECK(w2.ok() && w2.value.number == 2 && w2.value.atSeconds == now);
    auto w3 = writePolicy(mem, nullptr, kB, kForeverDays);
    CHECK(w3.ok() && w3.value.number == 1);
    CHECK(!writePolicy(mem, nullptr, kA, 0).ok());
    CHECK_EQ(mem.objects.size(), size_t(3));
    // an object already under the number is never replaced
    const Bytes before = mem.objects[policyKey(kA, 2)];
    CHECK(mem.putIfAbsent(policyKey(kA, 2), Bytes{1}).code == Status::Exists);
    CHECK(mem.objects[policyKey(kA, 2)] == before);
    auto all = readPolicies(mem, nullptr);
    CHECK(all.ok() && all.value.entries.size() == 3 && all.value.unreadable == 0);
    const PolicyEntry *n = newestPolicy(all.value.entries);
    CHECK(n && n->device == kB && n->days == kForeverDays);
    // a damaged object is counted, not trusted
    mem.objects[policyKey(kB, 2)] = Bytes{1, 2, 3};
    auto bad = readPolicies(mem, nullptr);
    CHECK(bad.ok() && bad.value.entries.size() == 3 && bad.value.unreadable == 1);
}

TEST(policy_sealed_write_reads_with_the_key_only) {
    MemStore mem;
    mem.serviceClock = [] { return int64_t(1'800'000'000); };
    auto crypto = OwnedCrypto::make(DriveKey::generate());
    CHECK(writePolicy(mem, crypto->crypto(), kA, 365).ok());
    CHECK(mem.objects.begin()->second != encodePolicy(pol(kA, 1, 365, 1'800'000'000), nullptr));
    auto ok = readPolicies(mem, crypto->crypto());
    CHECK(ok.ok() && ok.value.entries.size() == 1 && ok.value.unreadable == 0);
    auto none = readPolicies(mem, nullptr);
    CHECK(none.ok() && none.value.entries.empty() && none.value.unreadable == 1);
}

TEST(policy_write_uses_the_service_time_not_the_local_clock) {
    MemStore mem;
    mem.serviceClock = [] { return int64_t(4'000'000'000); };  // a service far ahead of this computer
    auto w = writePolicy(mem, nullptr, kA, 7);
    CHECK(w.ok() && w.value.atSeconds == 4'000'000'000);
    MemStore noTime;
    noTime.serviceClock = [] { return int64_t(0); };
    noTime.serviceClockFails = true;
    CHECK(!writePolicy(noTime, nullptr, kA, 7).ok());
    CHECK(noTime.objects.empty());  // no time, nothing written
}

TEST(policy_written_through_a_folder_store_reads_back) {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / "jd_policy_folder_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    FolderStore fsr(dir);
    fsr.setServiceClock([] { return int64_t(123456); });
    auto w = writePolicy(fsr, nullptr, kA, 365);
    CHECK(w.ok() && w.value.atSeconds == 123456);
    auto r = readPolicies(fsr, nullptr);
    CHECK(r.ok() && r.value.entries.size() == 1 && r.value.entries[0].days == 365);
    fs::remove_all(dir, ec);
}

TEST(retention_no_policy_means_forever) {
    CHECK_EQ(effectiveRetention({}, 1'000'000), kForeverDays);
    RetentionState s = retentionState({}, 1'000'000);
    CHECK(s.chosenDays == kForeverDays && s.effectiveDays == kForeverDays && !s.pending && !s.canUndo);
}

TEST(retention_a_new_drive_is_30_days_from_the_start) {
    std::vector<PolicyEntry> p = {pol(kA, 1, 30, 100 * kDay, true)};
    CHECK_EQ(effectiveRetention(p, 100 * kDay), uint64_t(30));  // not Forever for the first 7 days
    CHECK_EQ(effectiveRetention(p, 101 * kDay), uint64_t(30));
    // a first policy that is not the initial one leaves the time before it at Forever
    std::vector<PolicyEntry> q = {pol(kA, 1, 30, 100 * kDay)};
    CHECK_EQ(effectiveRetention(q, 100 * kDay), kForeverDays);
    CHECK_EQ(effectiveRetention(q, 107 * kDay - 1), kForeverDays);
    CHECK_EQ(effectiveRetention(q, 107 * kDay), uint64_t(30));
}

TEST(retention_lowering_takes_effect_exactly_seven_days_later) {
    for (uint64_t from : {uint64_t(365), kForeverDays, uint64_t(30)}) {
        for (uint64_t to : {uint64_t(7), uint64_t(30)}) {
            if (to >= from) continue;
            const int64_t t0 = 50 * kDay, t1 = 80 * kDay;
            std::vector<PolicyEntry> p = {pol(kA, 1, from, t0), pol(kA, 2, to, t1)};
            CHECK_EQ(effectiveRetention(p, t1), from);
            CHECK_EQ(effectiveRetention(p, t1 + 7 * kDay - 1), from);
            CHECK_EQ(effectiveRetention(p, t1 + 7 * kDay), to);
            CHECK_EQ(effectiveRetention(p, t1 + 40 * kDay), to);
            RetentionState s = retentionState(p, t1 + 2 * kDay);
            CHECK(s.pending && s.chosenDays == to && s.effectiveDays == from && s.takesEffectAt == t1 + 7 * kDay);
            CHECK(s.canUndo && s.previousDays == from);
            CHECK(!retentionState(p, t1 + 7 * kDay).pending);
        }
    }
}

TEST(retention_raising_takes_effect_at_once) {
    std::vector<PolicyEntry> p = {pol(kA, 1, 7, 10 * kDay), pol(kA, 2, 365, 60 * kDay), pol(kB, 1, kForeverDays, 70 * kDay)};
    CHECK_EQ(effectiveRetention(p, 60 * kDay), uint64_t(365));
    CHECK_EQ(effectiveRetention(p, 70 * kDay), kForeverDays);
    RetentionState s = retentionState(p, 70 * kDay);
    CHECK(s.chosenDays == kForeverDays && !s.pending && s.takesEffectAt == 0);
}

TEST(retention_forever_then_seven_days_stays_forever_for_seven_days) {
    const int64_t t0 = 100 * kDay;
    std::vector<PolicyEntry> p = {pol(kA, 1, kForeverDays, t0 - 90 * kDay), pol(kA, 2, 7, t0)};
    for (int64_t dt = 0; dt < 7 * kDay; dt += kDay / 3) CHECK_EQ(effectiveRetention(p, t0 + dt), kForeverDays);
    CHECK_EQ(effectiveRetention(p, t0 + 7 * kDay), uint64_t(7));
}

TEST(retention_undo_within_seven_days_means_nothing_ever_went_shorter) {
    const int64_t t0 = 100 * kDay;
    for (int64_t undoAfter : {int64_t(60), kDay, 3 * kDay, 7 * kDay - 1, 7 * kDay}) {
        std::vector<PolicyEntry> p = {pol(kA, 1, kForeverDays, t0 - 30 * kDay), pol(kA, 2, 7, t0), pol(kB, 1, kForeverDays, t0 + undoAfter)};
        for (int64_t at = t0 - kDay; at < t0 + 40 * kDay; at += kDay / 4) CHECK_EQ(effectiveRetention(p, at), kForeverDays);
    }
    // an undo after the 7 days is a raise from 7: the shorter value did take effect in between
    std::vector<PolicyEntry> late = {pol(kA, 1, kForeverDays, t0 - 30 * kDay), pol(kA, 2, 7, t0), pol(kB, 1, kForeverDays, t0 + 7 * kDay + 1)};
    CHECK_EQ(effectiveRetention(late, t0 + 7 * kDay), uint64_t(7));
    CHECK_EQ(effectiveRetention(late, t0 + 7 * kDay + 1), kForeverDays);
}

// Property: against a slow reference that samples every second-resolution moment of the window.
TEST(retention_effective_equals_the_longest_in_force_during_the_window) {
    Rng r{0x9E3779B97F4A7C15ull};
    for (int run = 0; run < 300; ++run) {
        std::vector<PolicyEntry> p;
        const size_t n = 1 + r.below(6);
        int64_t t = 1000 * kDay;
        const DeviceId devs[2] = {kA, kB};
        uint64_t num[2] = {1, 1};
        for (size_t i = 0; i < n; ++i) {
            t += int64_t(r.below(10 * kDay));
            int d = int(r.below(2));
            p.push_back(pol(devs[d], num[d]++, kValues[r.below(4)], t, i == 0 && r.below(2) == 0));
        }
        const int64_t now = t + int64_t(r.below(20 * kDay));
        uint64_t ref = 0;
        // the setting changes only at policy times: sample the window start, each policy time in it, and now
        std::vector<int64_t> samples = {now - 7 * kDay, now};
        for (const PolicyEntry &e : p) {
            samples.push_back(e.atSeconds);
            samples.push_back(e.atSeconds - 1);
        }
        for (int64_t s : samples)
            if (s >= now - 7 * kDay && s <= now) ref = std::max(ref, retentionInForce(p, s));
        CHECK_EQ(effectiveRetention(p, now), ref);
        const RetentionState st = retentionState(p, now);
        CHECK(st.effectiveDays >= st.chosenDays);
        if (st.pending) {
            CHECK(st.takesEffectAt > now);
            CHECK_EQ(effectiveRetention(p, st.takesEffectAt), st.chosenDays);
            CHECK(effectiveRetention(p, st.takesEffectAt - 1) > st.chosenDays);
        }
    }
}

TEST(retention_newest_is_by_service_last_modified_across_computers) {
    // no LastModified known (a store that lists no times): the recorded time orders them, as before
    std::vector<PolicyEntry> p = {pol(kA, 1, 7, 100), pol(kB, 1, 365, 200), pol(kA, 2, 30, 150)};
    const PolicyEntry *n = newestPolicy(p);
    CHECK(n && n->device == kB && n->days == 365);
    CHECK(newestPolicy({}) == nullptr);
    // a writer whose clock is far ahead put a huge recorded time in its object: the service's own LastModified decides
    p[0].atSeconds = 4'000'000'000;   // A's first, recorded in the far future
    p[0].modified = 100;
    p[1].modified = 200;
    p[2].modified = 150;
    n = newestPolicy(p);
    CHECK(n && n->device == kB && n->days == 365);
    // and a writer whose clock is behind cannot make its newer setting look older
    std::vector<PolicyEntry> q = {pol(kA, 1, 30, 9000), pol(kB, 1, 7, 10)};
    q[0].modified = 1000;
    q[1].modified = 2000;   // written later, by the service's clock, with a recorded time long ago
    n = newestPolicy(q);
    CHECK(n && n->device == kB && n->days == 7);
}

TEST(retention_in_force_and_effective_follow_last_modified_not_the_recorded_time) {
    // 30 days chosen first (recorded far in the future by a fast clock), then 7 days. By LastModified the 7 days came last, at day 10.
    std::vector<PolicyEntry> p = {pol(kA, 1, 30, 50 * kDay, true), pol(kB, 1, 7, 1 * kDay)};
    p[0].modified = 0;
    p[1].modified = 10 * kDay;
    CHECK_EQ(retentionInForce(p, 5 * kDay), uint64_t(30));
    CHECK_EQ(retentionInForce(p, 10 * kDay), uint64_t(7));
    CHECK_EQ(effectiveRetention(p, 11 * kDay), uint64_t(30));    // the shorter one waits its 7 days from its LastModified
    CHECK_EQ(effectiveRetention(p, 17 * kDay + 1), uint64_t(7));
    auto st = retentionState(p, 11 * kDay);
    CHECK(st.pending && st.chosenDays == 7 && st.effectiveDays == 30 && st.takesEffectAt == 17 * kDay);
}

// Through a store: the policies read back carry the service's LastModified, and a computer whose service-time answers are skewed
// (its recorded time is a year off) is still ordered by when the service stored the object.
TEST(policy_read_orders_by_last_modified_with_skewed_writer_clocks) {
    MemStore store;
    int64_t real = 1'800'000'000;
    store.modifiedClock = [&] { return real; };
    int64_t skewed = real + 365 * kDay;
    store.serviceClock = [&] { return skewed; };   // what the policy records: a year ahead
    auto first = writePolicy(store, nullptr, kA, 30);
    CHECK(first.ok() && first.value.atSeconds == skewed);
    real += 3 * kDay;
    skewed = real - 365 * kDay;                    // the other computer's recorded time: a year behind
    auto second = writePolicy(store, nullptr, kB, 7);
    CHECK(second.ok() && second.value.atSeconds == skewed);
    auto set = readPolicies(store, nullptr);
    CHECK(set.ok() && set.value.unreadable == 0 && set.value.entries.size() == 2);
    for (const PolicyEntry &e : set.value.entries) CHECK(e.modified == (e.device == kA ? 1'800'000'000 : 1'800'000'000 + 3 * kDay));
    const PolicyEntry *n = newestPolicy(set.value.entries);
    CHECK(n && n->device == kB && n->days == 7);    // by the recorded times A's would be newest
    // a folder store gives file times, so the same read works and every entry has a time
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(JD_TEST_TMP) / "policy_lm_folder";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    FolderStore f(dir);
    CHECK(writePolicy(f, nullptr, kA, 30).ok());
    auto fset = readPolicies(f, nullptr);
    CHECK(fset.ok() && fset.value.entries.size() == 1 && fset.value.entries[0].modified != kNoTime);
}

namespace {
struct Comp {
    std::filesystem::path root, state;
    std::unique_ptr<Device> dev;
    Comp(const std::string &name, ObjectStore &store, std::shared_ptr<const OwnedCrypto> crypto = nullptr) {
        namespace fs = std::filesystem;
        const fs::path base = fs::path(JD_TEST_TMP) / "policy_devices" / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        root = base / "folder";
        state = base / "state";
        fs::create_directories(root);
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = name;
        o.crypto = std::move(crypto);
        dev.reset(new Device(store, root, state, o));
    }
};
}  // namespace

// Two computers of one drive, on a service whose clock the test moves: a setting of one is the other's, a shorter one waits its
// 7 days, Undo writes the old value again, and nothing already in the bucket is ever replaced.
TEST(device_retention_set_read_and_undo_across_two_computers) {
    for (int sealed = 0; sealed < 2; ++sealed) {
        MemStore mem;
        int64_t now = 1'800'000'000;
        mem.serviceClock = [&] { return now; };
        auto crypto = sealed ? OwnedCrypto::make(DriveKey::generate()) : nullptr;
        Comp a("a", mem, crypto), b("b", mem, crypto);
        auto fresh = a.dev->retention();
        CHECK(fresh.ok() && fresh.value.chosenDays == kForeverDays && fresh.value.effectiveDays == kForeverDays && !fresh.value.pending);  // no policy: Forever
        CHECK(a.dev->setRetention(365).ok());
        auto seen = b.dev->retention();
        CHECK(seen.ok() && seen.value.chosenDays == 365 && seen.value.effectiveDays == kForeverDays && seen.value.pending);  // from Forever, 7 days
        CHECK(seen.value.takesEffectAt == now + kRetentionWaitSeconds);
        CHECK(seen.value.canUndo && seen.value.previousDays == kForeverDays);
        const size_t before = mem.objects.size();
        CHECK(a.dev->setRetention(365).ok());  // what is the setting already: nothing written
        CHECK_EQ(mem.objects.size(), before);
        now += 2 * kDay;
        CHECK(b.dev->undoRetention().ok());   // within the 7 days: Forever again
        auto undone = a.dev->retention();
        CHECK(undone.ok() && undone.value.chosenDays == kForeverDays && undone.value.effectiveDays == kForeverDays && !undone.value.pending);
        CHECK(!a.dev->undoRetention().ok());  // nothing waits
        CHECK(!a.dev->setRetention(0).ok());
        // two policies by two computers; the objects are all different keys, and none was replaced
        size_t policies = 0;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 7, kPolicyPrefix) == 0) ++policies;
        CHECK_EQ(policies, size_t(2));
        if (sealed) {
            for (const auto &kv : mem.objects)
                if (kv.first.compare(0, 7, kPolicyPrefix) == 0) CHECK(kv.second != encodePolicy(pol(kA, 1, 365, 0), nullptr) && !decodePolicy(kv.second, kA, 1, nullptr).ok());
        }
        // a damaged policy makes the drive's setting unknown, not Forever by accident
        for (auto &kv : mem.objects)
            if (kv.first.compare(0, 7, kPolicyPrefix) == 0) { kv.second = Bytes{9, 9}; break; }
        CHECK(!a.dev->retention().ok());
    }
}

// History's "kept until" is counted by the drive's effective retention, not by a number the program picked.
TEST(history_takes_the_effective_retention_of_the_drive) {
    constexpr int64_t kDayMs = 24 * 3600 * 1000;
    MemStore mem;
    int64_t now = 1'800'000'000;
    mem.serviceClock = [&] { return now; };
    Comp a("history_retention", mem);
    History h(*a.dev);
    CHECK_EQ(h.options().retentionMs, 30 * kDayMs);  // (the engine's own default, until it asks)
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));  // no policy: Forever
    CHECK(a.dev->setRetention(30).ok());
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));  // a shorter setting waits its 7 days
    now += 7 * kDay - 1;
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
    now += 1;
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, 30 * kDayMs);
    CHECK(a.dev->setRetention(365).ok());  // longer: at once
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, 365 * kDayMs);
    CHECK(a.dev->setRetention(kForeverDays).ok());
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
    mem.serviceClockFails = true;  // the time is not known: no promise is made
    h.setOptions([&] { HistoryOptions o; o.retentionMs = 30 * kDayMs; return o; }());
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
}
