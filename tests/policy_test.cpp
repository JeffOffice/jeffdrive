// The retention policy objects (engine/policy.h) and the effective retention: the longest setting in force at any moment
// of the last 7 days.
#include <algorithm>
#include <map>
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
    fsr.setServiceClock([] { return int64_t(1'800'000'000); });
    auto w = writePolicy(fsr, nullptr, kA, 365);
    CHECK(w.ok() && w.value.atSeconds == 1'800'000'000);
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
    CHECK_EQ(effectiveRetention({p.begin(), p.begin() + 2}, 60 * kDay), uint64_t(365));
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
    CHECK_EQ(effectiveRetention({late.begin(), late.begin() + 2}, t0 + 7 * kDay), uint64_t(7));
    CHECK_EQ(effectiveRetention(late, t0 + 7 * kDay + 1), kForeverDays);
}

namespace {
// ---- an independent reference of the rules, written from the rules and sharing no code with policy.cpp. It works on a plain
// log of what was written (device, number, days, the time it is ordered by, whether the first of a new drive).
struct W {
    int dev = 0;
    uint64_t num = 0;
    uint64_t days = 0;
    int64_t at = 0;
    bool initial = false;
};
// Of the writes at the time `at`: each computer's highest number stands for it; the longest of those wins.
uint64_t refPick(const std::vector<W> &ws, int64_t at) {
    std::map<int, W> last;
    for (const W &w : ws)
        if (w.at == at && (!last.count(w.dev) || last[w.dev].num < w.num)) last[w.dev] = w;
    uint64_t best = 0;
    for (const auto &kv : last) best = std::max(best, kv.second.days);
    return best;
}
// The setting in force at time t among writes not later than t; before them all: the first's own when it is the initial one, else Forever.
uint64_t refInForce(const std::vector<W> &ws, int64_t t) {
    bool any = false;
    int64_t latest = 0;
    for (const W &w : ws)
        if (w.at <= t && (!any || w.at > latest)) { any = true; latest = w.at; }
    if (any) return refPick(ws, latest);
    // before every write: Forever, unless those at the very first time are all initial ones (then the longest of them)
    int64_t first = INT64_MAX;
    for (const W &w : ws) first = std::min(first, w.at);
    uint64_t v = ws.empty() ? kForeverDays : 0;
    for (const W &w : ws)
        if (w.at == first) v = std::max(v, w.initial ? w.days : kForeverDays);
    return v;
}
// What a reader at service time `now` must say. Writes later than now + 1 hour are in the future: not in force, not newest, and
// they can only lengthen.
struct Ref {
    uint64_t chosen = kForeverDays, effective = kForeverDays, effectiveUsable = kForeverDays;
    bool pending = false, canUndo = false;
    uint64_t undoValue = 0;
    int newestDev = -1;
    uint64_t newestNum = 0;
};
Ref reference(const std::vector<W> &all, int64_t now) {
    Ref r;
    std::vector<W> usable;
    uint64_t futureLongest = 0;
    for (const W &w : all) {
        if (w.at <= now + 3600) usable.push_back(w);
        else futureLongest = std::max(futureLongest, w.days);
    }
    const int64_t horizon = now + 3600;
    r.chosen = refInForce(usable, horizon);
    r.effectiveUsable = refInForce(usable, now - 7 * kDay);
    for (const W &w : usable)
        if (w.at > now - 7 * kDay) r.effectiveUsable = std::max(r.effectiveUsable, w.days);
    r.effective = std::max(r.effectiveUsable, futureLongest);
    r.pending = r.effectiveUsable > r.chosen;
    if (!usable.empty()) {
        int64_t latest = usable[0].at;
        for (const W &w : usable) latest = std::max(latest, w.at);
        // the newest: the computer whose last write at `latest` is the longest (then the larger computer number)
        std::map<int, W> last;
        for (const W &w : usable)
            if (w.at == latest && (!last.count(w.dev) || last[w.dev].num < w.num)) last[w.dev] = w;
        const W *top = nullptr;
        for (const auto &kv : last)
            if (!top || kv.second.days > top->days || (kv.second.days == top->days && kv.first > top->dev)) top = &kv.second;
        r.newestDev = top->dev;
        r.newestNum = top->num;
        std::vector<W> others;
        for (const W &w : usable)
            if (!(w.dev == top->dev && w.num == top->num)) others.push_back(w);
        r.undoValue = refInForce(others, latest - 7 * kDay);
        for (const W &w : others)
            if (w.at > latest - 7 * kDay && w.at <= latest) r.undoValue = std::max(r.undoValue, w.days);
        r.canUndo = r.pending && r.undoValue > r.chosen;
    }
    return r;
}
std::vector<PolicyEntry> entriesOf(const std::vector<W> &ws) {
    std::vector<PolicyEntry> p;
    const DeviceId devs[3] = {kA, kB, DeviceId{[] { DeviceId d{}; d[0] = 3; return d; }()}};
    for (const W &w : ws) p.push_back(pol(devs[w.dev], w.num, w.days, w.at, w.initial));
    return p;
}
void checkAgainstReference(const std::vector<W> &ws, int64_t now) {
    const std::vector<PolicyEntry> p = entriesOf(ws);
    const Ref ref = reference(ws, now);
    const RetentionState st = retentionState(p, now);
    CHECK_EQ(st.chosenDays, ref.chosen);
    CHECK_EQ(st.effectiveDays, ref.effective);
    CHECK_EQ(effectiveRetention(p, now), ref.effective);
    CHECK(st.effectiveDays >= st.chosenDays);
    CHECK_EQ(st.pending, ref.pending);
    CHECK_EQ(st.canUndo, ref.canUndo);
    if (ref.canUndo) CHECK_EQ(st.previousDays, ref.undoValue);
    if (ref.newestDev >= 0) CHECK(st.newestNumber == ref.newestNum && st.newestDevice[0] == (ref.newestDev == 0 ? 1 : ref.newestDev == 1 ? 2 : 3));
    if (st.pending) {
        CHECK(st.takesEffectAt > now);
        // (when it takes effect, the writes in the future are not counted: it is what is known now)
        std::vector<W> usable;
        for (const W &w : ws)
            if (w.at <= now + 3600) usable.push_back(w);
        const Ref later = reference(usable, st.takesEffectAt);
        CHECK_EQ(later.effectiveUsable, ref.chosen);
        CHECK(reference(usable, st.takesEffectAt - 1).effectiveUsable > ref.chosen);
    }
    // the same policies in another order say the same
    std::vector<PolicyEntry> rev(p.rbegin(), p.rend());
    CHECK_EQ(retentionState(rev, now).chosenDays, st.chosenDays);
    CHECK_EQ(retentionState(rev, now).effectiveDays, st.effectiveDays);
}
}  // namespace

// Property: the policies as a reader sees them, against the independent reference above: distinct and EQUAL times, computers
// writing in any order, a time in the future, the first policy being an initial one.
TEST(retention_effective_equals_the_longest_in_force_during_the_window) {
    Rng r{0x9E3779B97F4A7C15ull};
    for (int run = 0; run < 3000; ++run) {
        std::vector<W> ws;
        const size_t n = 1 + r.below(7);
        int64_t t = 1000 * kDay;
        uint64_t num[3] = {1, 1, 1};
        const bool coarse = r.below(2) == 0;   // equal times are common
        for (size_t i = 0; i < n; ++i) {
            if (coarse) t += int64_t(r.below(3)) * 3 * kDay;
            else t += int64_t(r.below(10 * kDay));
            W w;
            w.dev = int(r.below(3));
            w.num = num[w.dev]++;
            w.days = kValues[r.below(4)];
            w.at = t;
            w.initial = i == 0 && r.below(2) == 0;
            if (r.below(12) == 0) w.at += int64_t(1 + r.below(400)) * kDay;   // stamped in the future
            ws.push_back(w);
        }
        const int64_t base = 1000 * kDay;
        for (int64_t now : {base, t - 2 * kDay, t, t + int64_t(r.below(20 * kDay)), t + 30 * kDay, t + 500 * kDay}) checkAgainstReference(ws, now);
    }
}

// Property over a store: three computers choose and Undo while the service's clock moves forward, steps BACK, and jumps a year
// ahead and returns, with a store that lists LastModified and one that does not. Nothing a person chose is ever lost to ordering,
// nothing in the last 7 days of the service's time is dropped from what is kept, and what a reader says is what the reference says.
TEST(retention_sequences_of_choices_undos_and_clock_steps_match_the_reference) {
    Rng r{0xD1B54A32D192ED03ull};
    const DeviceId c3 = [] { DeviceId d{}; d[0] = 3; return d; }();
    const DeviceId devs[3] = {kA, kB, c3};
    for (int run = 0; run < 400; ++run) {
        const bool listed = run % 2 == 0;
        MemStore mem;
        mem.listsNoTimes = !listed;
        int64_t trueNow = 1'800'000'000, offset = 0;
        auto clk = [&] { return trueNow + offset; };
        mem.serviceClock = [&] { return clk(); };
        std::vector<W> log;               // in write order; `at` is the time the write is ordered by
        std::vector<int64_t> wroteAt;     // the service's time at each write
        uint64_t num[3] = {1, 1, 1};
        int64_t newestAt = INT64_MIN;     // the largest ordering time written so far
        const size_t steps = 5 + r.below(25);
        for (size_t step = 0; step < steps; ++step) {
            // the clock
            trueNow += 1 + int64_t(r.below(3 * kDay));
            const uint64_t ev = r.below(20);
            if (ev == 0) offset = 0;
            else if (ev == 1) offset = -int64_t(1 + r.below(5 * kDay));          // a step back
            else if (ev == 2) offset = int64_t(30 + r.below(470)) * kDay;        // a jump ahead
            else if (ev == 3) offset = -int64_t(r.below(3));                     // a hair behind
            // the person
            const int who = int(r.below(3));
            auto set = readPolicies(mem, nullptr);
            CHECK(set.ok() && set.value.unreadable == 0);
            const RetentionState before = retentionState(set.value.entries, clk());
            const bool undo = r.below(4) == 0;
            uint64_t days = kValues[r.below(4)];
            bool doIt = true;
            if (undo) {
                doIt = before.canUndo;
                days = before.previousDays;
            } else if (days == before.chosenDays) {
                doIt = false;
            }
            if (log.empty() && !undo) {}   // (the first policy: any)
            if (doIt) {
                const bool first = log.empty();
                auto w = writePolicy(mem, nullptr, devs[who], days, first && r.below(2) == 0);
                const bool behind = listed && newestAt != INT64_MIN && clk() < newestAt;
                if (behind) {
                    CHECK(!w.ok());   // refused, nothing written
                } else {
                    CHECK(w.ok());
                    if (w.ok()) {
                        W e;
                        e.dev = who;
                        e.num = num[who]++;
                        e.days = days;
                        e.initial = w.value.initial;
                        // the time it is ordered by: the service's LastModified (the clock at the write), or the recorded time (never before what was seen)
                        e.at = listed ? clk() : std::max(clk(), newestAt == INT64_MIN ? clk() : newestAt + 1);
                        if (!listed) CHECK_EQ(w.value.atSeconds, e.at);
                        CHECK_EQ(w.value.number, e.num);
                        log.push_back(e);
                        wroteAt.push_back(clk());
                        newestAt = std::max(newestAt, e.at);
                    }
                }
            }
            // what a reader says, now and later, against the reference
            for (int64_t q : {clk(), clk() + kDay, clk() + 8 * kDay, clk() + 400 * kDay}) {
                auto again = readPolicies(mem, nullptr);
                CHECK(again.ok() && again.value.entries.size() == log.size());
                const RetentionState st = retentionState(again.value.entries, q);
                const Ref ref = reference(log, q);
                CHECK_EQ(st.chosenDays, ref.chosen);
                CHECK_EQ(st.effectiveDays, ref.effective);
                CHECK(st.effectiveDays >= st.chosenDays);
                CHECK_EQ(st.canUndo, ref.canUndo);
                if (ref.canUndo) CHECK_EQ(st.previousDays, ref.undoValue);
                // never shorter than what was chosen in the last 7 days of the service's time, in write order
                for (size_t i = 0; i < log.size(); ++i)
                    if (wroteAt[i] > q - 7 * kDay) CHECK(st.effectiveDays >= log[i].days);
            }
            bool tie = false;
            for (size_t i = 0; i + 1 < log.size(); ++i) tie = tie || log[i].at == log.back().at;
            if (doIt && undo && !log.empty() && wroteAt.back() == clk() && log.back().at <= clk() + 3600 && !tie) {
                // right after an Undo: the old value is the setting (nothing shorter is waiting for it), and there is nothing to undo
                const RetentionState st = retentionState(readPolicies(mem, nullptr).value.entries, clk());
                CHECK(!st.canUndo);
                CHECK_EQ(st.chosenDays, days);
            }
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
    // two computers whose recorded times are a year off in opposite directions; the service stored B's object later
    const int64_t real = 1'800'000'000;
    store.objects[policyKey(kA, 1)] = encodePolicy(pol(kA, 1, 30, real + 365 * kDay), nullptr);
    store.setModified(policyKey(kA, 1), real);
    store.objects[policyKey(kB, 1)] = encodePolicy(pol(kB, 1, 7, real + 3 * kDay - 365 * kDay), nullptr);
    store.setModified(policyKey(kB, 1), real + 3 * kDay);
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
        CHECK(a.dev->setRetention(365, kForeverDays).ok());
        auto seen = b.dev->retention();
        CHECK(seen.ok() && seen.value.chosenDays == 365 && seen.value.effectiveDays == kForeverDays && seen.value.pending);  // from Forever, 7 days
        CHECK(seen.value.takesEffectAt == now + kRetentionWaitSeconds);
        CHECK(seen.value.canUndo && seen.value.previousDays == kForeverDays);
        const size_t before = mem.objects.size();
        CHECK(a.dev->setRetention(365, 365).ok());  // what is the setting already: nothing written
        CHECK_EQ(mem.objects.size(), before);
        now += 2 * kDay;
        CHECK(b.dev->undoRetention(seen.value.newestDevice, seen.value.newestNumber).ok());   // within the 7 days: Forever again
        auto undone = a.dev->retention();
        CHECK(undone.ok() && undone.value.chosenDays == kForeverDays && undone.value.effectiveDays == kForeverDays && !undone.value.pending);
        auto after = a.dev->retention();
        CHECK(!a.dev->undoRetention(after.value.newestDevice, after.value.newestNumber).ok());  // nothing waits
        CHECK(!a.dev->setRetention(0, kForeverDays).ok());
        // two policies by two computers; the objects are all different keys, and none was replaced
        size_t policies = 0;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 7, kPolicyPrefix) == 0) ++policies;
        CHECK_EQ(policies, size_t(2));
        if (sealed) {
            for (const auto &kv : mem.objects)
                if (kv.first.compare(0, 7, kPolicyPrefix) == 0) CHECK(kv.second != encodePolicy(pol(kA, 1, 365, 0), nullptr) && !decodePolicy(kv.second, kA, 1, nullptr).ok());
        }
        // a damaged policy makes the drive's setting unknown: Forever is in force, said so, and nothing is shortened
        for (auto &kv : mem.objects)
            if (kv.first.compare(0, 7, kPolicyPrefix) == 0) { kv.second = Bytes{9, 9}; break; }
        auto damaged = a.dev->retention();
        CHECK(damaged.ok() && damaged.value.unreadable == 1 && damaged.value.effectiveDays == kForeverDays && !damaged.value.pending && !damaged.value.canUndo);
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
    CHECK_EQ(h.options().retentionMs, int64_t(0));  // (no promise until it asks)
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));  // no policy: Forever
    CHECK(a.dev->setRetention(30, kForeverDays).ok());
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));  // a shorter setting waits its 7 days
    now += 7 * kDay - 1;
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
    now += 1;
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, 30 * kDayMs);
    CHECK(a.dev->setRetention(365, 30).ok());  // longer: at once
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, 365 * kDayMs);
    CHECK(a.dev->setRetention(kForeverDays, 365).ok());
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
    mem.serviceClockFails = true;  // the time is not known: no promise is made
    h.setOptions([&] { HistoryOptions o; o.retentionMs = 30 * kDayMs; return o; }());
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
}

// ---- the review of slice A: its probe cases, as tests
namespace {
constexpr int64_t kT = 1'800'000'000;
RetentionState stateOf(ObjectStore &s, int64_t now) {
    auto set = readPolicies(s, nullptr);
    return retentionState(set.value.entries, now);
}
}  // namespace

// M1: 7 days chosen at T; the service's clock then steps back 2 days and 365 is chosen. The later choice is the drive's, for good.
TEST(review_m1_a_clock_that_steps_back_cannot_make_a_later_choice_older) {
    MemStore mem;
    mem.listsNoTimes = true;   // a store with no LastModified: the recorded time is all there is
    int64_t clk = kT;
    mem.serviceClock = [&] { return clk; };
    CHECK(writePolicy(mem, nullptr, kA, 7).ok());
    clk = kT - 2 * kDay;
    CHECK(writePolicy(mem, nullptr, kB, 365).ok());
    for (int k : {1, 5, 8, 30, 400}) {
        const RetentionState st = stateOf(mem, kT + k * kDay);
        CHECK_EQ(st.chosenDays, uint64_t(365));
        CHECK(st.effectiveDays >= 365);   // (Forever for the first 7 days: nothing was in force before the 7)
        if (k >= 9) CHECK_EQ(st.effectiveDays, uint64_t(365));
    }
}

// M1 with LastModified: the service orders by its own times, so a write at a time before the newest policy cannot be ordered
// after it. It is refused (nothing written, the person is told), not silently lost.
TEST(review_m1_with_last_modified_a_write_behind_the_newest_is_refused) {
    MemStore mem;
    int64_t clk = kT;
    mem.serviceClock = [&] { return clk; };
    CHECK(writePolicy(mem, nullptr, kA, 7).ok());
    clk = kT - 2 * kDay;
    CHECK(!writePolicy(mem, nullptr, kB, 365).ok());
    CHECK_EQ(mem.objects.size(), size_t(1));
    CHECK_EQ(stateOf(mem, kT + kDay).chosenDays, uint64_t(7));
    clk = kT;   // the same second as the newest: allowed
    CHECK(writePolicy(mem, nullptr, kB, 365).ok());
    clk = kT + kDay;
    CHECK_EQ(stateOf(mem, clk).chosenDays, uint64_t(365));   // equal times go to the longer value
}

// M2: a policy stamped in the future (the service's clock jumped ahead and came back) is not the newest, and not in force, until
// now reaches it; it can only lengthen what is kept meanwhile.
TEST(review_m2_a_future_stamped_policy_is_ignored_and_can_only_lengthen) {
    const int64_t T = 1000 * kDay;
    std::vector<PolicyEntry> p = {pol(kA, 1, 30, T, true), pol(kA, 2, 7, T + 365 * kDay)};
    for (int k : {11, 100, 364}) {
        const RetentionState st = retentionState(p, T + k * kDay);
        CHECK_EQ(st.chosenDays, uint64_t(30));
        CHECK_EQ(st.effectiveDays, uint64_t(30));   // never shortened by it
        CHECK(!st.pending);
    }
    const PolicyEntry *n = newestPolicy(p, T + 20 * kDay);
    CHECK(n && n->number == 1);
    p[1].days = 365;   // a future setting that is LONGER lengthens at once
    RetentionState st = retentionState(p, T + 20 * kDay);
    CHECK_EQ(st.chosenDays, uint64_t(30));
    CHECK_EQ(st.effectiveDays, uint64_t(365));
    st = retentionState(p, T + 366 * kDay);    // now has reached it: it is the setting
    CHECK_EQ(st.chosenDays, uint64_t(365));
    // an hour of tolerance: a policy stamped 30 minutes ahead counts as written
    std::vector<PolicyEntry> q = {pol(kA, 1, 365, T, true), pol(kA, 2, 30, T + 1800)};
    CHECK_EQ(retentionState(q, T).chosenDays, uint64_t(30));
    q[1].atSeconds = T + 7200;
    CHECK_EQ(retentionState(q, T).chosenDays, uint64_t(365));
}

// M2 through the store: the service's clock jumps a year ahead, 7 days is chosen, the clock is put right, 365 is chosen. 365 never
// loses to the 7 days that sits a year ahead.
TEST(review_m2_a_year_jump_does_not_let_the_old_choice_win_later) {
    MemStore mem;
    mem.listsNoTimes = true;
    int64_t clk = kT + 365 * kDay;
    mem.serviceClock = [&] { return clk; };
    CHECK(writePolicy(mem, nullptr, kA, 7).ok());
    clk = kT + 10 * kDay;
    CHECK(writePolicy(mem, nullptr, kB, 365).ok());
    for (int k : {11, 100, 364, 366, 373, 380, 800}) {
        const RetentionState st = stateOf(mem, kT + k * kDay);
        CHECK(st.effectiveDays >= 365);
        if (k >= 366) CHECK_EQ(st.chosenDays, uint64_t(365));
    }
}

// M3 (the state): 365 chosen long ago, 30 at t0, 7 a day later; Undo is to give 365, the value in force before the pending change.
TEST(review_m3_undo_restores_the_value_before_the_pending_change) {
    std::vector<PolicyEntry> p = {pol(kA, 1, 365, 900 * kDay), pol(kA, 2, 30, 1000 * kDay), pol(kA, 3, 7, 1001 * kDay)};
    RetentionState a = retentionState(p, 1001 * kDay + 60);
    CHECK(a.pending && a.canUndo);
    CHECK_EQ(a.previousDays, uint64_t(365));
    p.push_back(pol(kA, 4, a.previousDays, 1002 * kDay));
    RetentionState b = retentionState(p, 1002 * kDay + 60);
    CHECK_EQ(b.chosenDays, uint64_t(365));
    CHECK(!b.pending && !b.canUndo);   // after an Undo there is nothing to undo
}

// S6: the same second, two computers: the longer value wins, whichever computer's id is larger.
TEST(review_s6_equal_times_go_to_the_longer_value) {
    std::vector<PolicyEntry> p = {pol(kA, 1, 365, 500 * kDay), pol(kA, 2, 7, 1000 * kDay), pol(kB, 1, 365, 1000 * kDay)};
    CHECK_EQ(retentionState(p, 1020 * kDay).chosenDays, uint64_t(365));
    p = {pol(kA, 1, 365, 500 * kDay), pol(kA, 2, 365, 1000 * kDay), pol(kB, 1, 7, 1000 * kDay)};
    CHECK_EQ(retentionState(p, 1020 * kDay).chosenDays, uint64_t(365));
}

// M4: what a reader takes from the bucket is bounded.
TEST(review_m4_decode_refuses_absurd_days_and_times) {
    PolicyEntry e = pol(kA, 1, 7, 1'800'000'000);
    CHECK(decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());
    e.days = kForeverDays;
    CHECK(decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());   // Forever's own encoding
    e.days = 36500;
    CHECK(decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());
    for (uint64_t days : {uint64_t(36501), UINT64_MAX - 1, uint64_t(1) << 40}) {
        e.days = days;
        CHECK(!decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());
    }
    e.days = 7;
    for (int64_t at : {int64_t(0), int64_t(-1), int64_t(1'577'836'799), int64_t(7'258'118'400), INT64_MAX - 10, INT64_MIN}) {
        e.atSeconds = at;
        CHECK(!decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());
    }
    e.atSeconds = 1'577'836'800;
    CHECK(decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());
    e.atSeconds = 7'258'118'399;
    CHECK(decodePolicy(encodePolicy(e, nullptr), kA, 1, nullptr).ok());
}

// M4: one saturating conversion of days to seconds, and a reader that is handed the extremes does not overflow.
TEST(review_m4_days_to_seconds_saturates_and_extremes_are_harmless) {
    CHECK_EQ(daysToSeconds(1), int64_t(86400));
    CHECK_EQ(daysToSeconds(36500), int64_t(36500) * 86400);
    CHECK_EQ(daysToSeconds(kForeverDays), INT64_MAX);
    CHECK_EQ(daysToSeconds(UINT64_MAX - 1), INT64_MAX);
    CHECK_EQ(daysToSeconds(uint64_t(INT64_MAX) / 86400 + 1), INT64_MAX);
    CHECK_EQ(daysToSeconds(uint64_t(INT64_MAX) / 86400), int64_t(uint64_t(INT64_MAX) / 86400) * 86400);
    const int64_t extremes[] = {INT64_MIN, INT64_MIN + 1, -1, 0, 1, INT64_MAX - 10, INT64_MAX - 604800, INT64_MAX - 3600, INT64_MAX};
    for (int64_t at : extremes)
        for (int64_t now : extremes) {
            std::vector<PolicyEntry> p = {pol(kA, 1, 30, at, true), pol(kB, 1, 7, 1'800'000'000), pol(kA, 2, UINT64_MAX - 1, at)};
            const RetentionState st = retentionState(p, now);
            CHECK(st.effectiveDays >= st.chosenDays);
            CHECK(effectiveRetention(p, now) == st.effectiveDays);
            const PolicyEntry *n = newestPolicy(p, now);
            CHECK(n != nullptr || st.newestNumber == 0);
        }
    // a policy far in the future cannot shorten, and one in the far past is just old
    std::vector<PolicyEntry> p = {pol(kA, 1, 365, 1'800'000'000), pol(kB, 1, 7, INT64_MAX - 10)};
    const RetentionState st = retentionState(p, 1'800'000'000 + 100 * kDay);
    CHECK_EQ(st.chosenDays, uint64_t(365));
    CHECK_EQ(st.effectiveDays, uint64_t(365));
    CHECK_EQ(st.ignoredFuture, size_t(1));
}

// S1: a stray key under policy/ (a placeholder, a leftover) is skipped and counted; it neither fails the read nor says anything about any
// computer's setting. A policy that cannot be read keeps everything (Forever) and says so, and the drive can still be changed.
TEST(review_s1_a_stray_key_is_skipped_and_an_unreadable_policy_keeps_everything) {
    MemStore mem;
    int64_t now = kT;
    mem.serviceClock = [&] { return now; };
    mem.objects["policy/"] = Bytes{};                 // a placeholder some services make
    mem.objects["policy/notes.txt"] = Bytes{1, 2};
    mem.objects["policy/zz/00000001"] = Bytes{1};
    auto set = readPolicies(mem, nullptr);
    CHECK(set.ok() && set.value.entries.empty() && set.value.unreadable == 0 && set.value.stray == 3);
    Comp a("s1_a", mem);
    auto st = a.dev->retention();
    CHECK(st.ok() && st.value.unreadable == 0 && st.value.effectiveDays == kForeverDays);   // nothing wedged, nothing unreadable
    CHECK(a.dev->setRetention(30, kForeverDays).ok());
    now += 2 * kDay;
    CHECK(a.dev->setRetention(7, 30).ok());
    st = a.dev->retention();
    CHECK(st.ok() && st.value.chosenDays == 7 && st.value.effectiveDays == kForeverDays && st.value.pending && st.value.canUndo);
    // the key of a computer's policy whose object is damaged: unreadable (it may be anyone's longest setting)
    mem.objects[policyKey(kB, 1)] = Bytes{9, 9, 9};
    st = a.dev->retention();
    CHECK(st.ok() && st.value.unreadable == 1);
    CHECK_EQ(st.value.effectiveDays, kForeverDays);   // never shorter while it cannot be read
    CHECK(!st.value.pending && !st.value.canUndo && st.value.takesEffectAt == 0);
    now += 30 * kDay;
    st = a.dev->retention();
    CHECK(st.ok() && st.value.effectiveDays == kForeverDays);   // (not even when the 7 days are over)
    CHECK(History(*a.dev).options().retentionMs == 0);
    History h(*a.dev);
    h.refreshRetention();
    CHECK_EQ(h.options().retentionMs, int64_t(0));
    // a change is still possible
    CHECK(a.dev->setRetention(365, st.value.chosenDays).ok());
    CHECK_EQ(a.dev->retention().value.chosenDays, uint64_t(365));
    // more policy objects than a reader takes: counted unreadable, Forever
    MemStore many;
    many.serviceClock = [&] { return now; };
    for (size_t i = 0; i < kMaxPolicyObjects + 3; ++i) {
        DeviceId d{};
        d[0] = uint8_t(i & 255);
        d[1] = uint8_t((i >> 8) & 255);
        many.objects[policyKey(d, 1)] = encodePolicy(pol(d, 1, 7, kT), nullptr);
    }
    auto capped = readPolicies(many, nullptr);
    CHECK(capped.ok() && capped.value.entries.size() == kMaxPolicyObjects && capped.value.unreadable == 3);
}

// M3 and S3 through the engine: an Undo gives back what was in force BEFORE the pending change (365, not 30), names the newest policy it
// saw and is refused when another one is the newest; a change is refused when the drive's setting is not the one the person saw.
TEST(review_m3_s3_undo_and_change_against_what_the_person_saw) {
    MemStore mem;
    int64_t now = kT;
    mem.serviceClock = [&] { return now; };
    Comp a("m3_a", mem), b("m3_b", mem);
    CHECK(a.dev->setRetention(365, kForeverDays).ok());
    now += 8 * kDay;   // the 365 is in force
    CHECK(a.dev->setRetention(30, 365).ok());
    now += kDay;
    CHECK(a.dev->setRetention(7, 30).ok());
    auto st = b.dev->retention();
    CHECK(st.ok() && st.value.chosenDays == 7 && st.value.effectiveDays == 365 && st.value.canUndo && st.value.previousDays == 365);
    // a stale view: another computer chose 30 meanwhile
    bool elsewhere = false;
    CHECK(a.dev->setRetention(30, 7).ok());
    const size_t objects = mem.objects.size();
    Status s = b.dev->undoRetention(st.value.newestDevice, st.value.newestNumber, &elsewhere);
    CHECK(!s.ok() && elsewhere);
    CHECK_EQ(mem.objects.size(), objects);   // nothing written
    // a choice made on a view that showed 7: the drive says 30 now
    elsewhere = false;
    s = b.dev->setRetention(7, 7, &elsewhere);
    CHECK(!s.ok() && elsewhere);
    CHECK_EQ(mem.objects.size(), objects);
    elsewhere = false;
    s = b.dev->setRetention(365, 30, &elsewhere);   // a view that is right goes through
    CHECK(s.ok() && !elsewhere);
    // the Undo of the current view: 365, once; then nothing is left to undo
    st = b.dev->retention();
    CHECK(st.ok() && st.value.chosenDays == 365);
    now += kDay;
    CHECK(a.dev->setRetention(30, 365).ok());
    now += kDay;
    CHECK(a.dev->setRetention(7, 30).ok());
    st = b.dev->retention();
    CHECK(st.ok() && st.value.canUndo);
    CHECK(b.dev->undoRetention(st.value.newestDevice, st.value.newestNumber, &elsewhere).ok() && !elsewhere);
    auto after = a.dev->retention();
    CHECK(after.ok() && after.value.chosenDays == 365 && !after.value.canUndo && !after.value.pending);
    s = a.dev->undoRetention(st.value.newestDevice, st.value.newestNumber, &elsewhere);   // the same Undo again
    CHECK(!s.ok());
    s = a.dev->undoRetention(after.value.newestDevice, after.value.newestNumber, &elsewhere);   // a current view, nothing waiting
    CHECK(!s.ok() && !elsewhere);
}

// R3 / M2: the drive keeps the longest of what is in force for 7 days even when a computer's own clock is wrong, for a memory store
// whose "service" is a computer's clock: a policy stamped a year ahead can lengthen and cannot shorten.
TEST(review_m2_a_clock_a_year_ahead_cannot_shorten_through_a_device) {
    MemStore mem;
    mem.listsNoTimes = true;
    int64_t now = kT;
    mem.serviceClock = [&] { return now; };
    Comp a("m2_a", mem), b("m2_b", mem);
    CHECK(a.dev->setRetention(365, kForeverDays).ok());
    now += 30 * kDay;
    int64_t askew = now + 365 * kDay;
    mem.serviceClock = [&] { return askew; };
    CHECK(b.dev->setRetention(7, 365).ok());   // b's clock is a year ahead: its 7 days is stamped then
    mem.serviceClock = [&] { return now; };
    for (int k : {0, 30, 200, 360}) {
        auto st = a.dev->retention();
        CHECK(st.ok() && st.value.effectiveDays == kForeverDays || st.value.effectiveDays >= 365);
        CHECK(st.ok() && st.value.chosenDays == 365);   // b's 7 days is in the future: ignored
        now += int64_t(k) * kDay;
    }
}
