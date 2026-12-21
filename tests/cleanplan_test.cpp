// plan() (engine/cleanplan.h) against an independent reference, and the hostile cases one by one. The reference below is
// written from the amendments (R1 to R5) and the format document alone: it shares no helper with the engine's plan (it does its
// own order of versions, its own supersession by comparing every pair, its own effective retention, its own seconds), and it
// works on the same PlanInput the plan is given. It says not only whether the plan refuses but every reason that applies.
#include <algorithm>
#include <cstdlib>
#include <random>
#include <tuple>
#include "check.h"
#include "cleanplan.h"
#include "journal.h"
#include "pack.h"

using namespace jd;

namespace {

constexpr int64_t kDay = 86400;
constexpr int64_t kNow = 1800000000;   // a service time in 2027

Fingerprint fpOf(unsigned n) {
    Fingerprint f{};
    f[0] = uint8_t(n);
    f[1] = uint8_t(n >> 8);
    f[31] = 0x5a;
    return f;
}
DeviceId devOf(unsigned n) {
    DeviceId d{};
    d[0] = uint8_t(n);
    d[15] = uint8_t(n * 7 + 3);
    return d;
}
std::string packKeyOf(unsigned n) { return packKeyOfName(fpOf(1000 + n)); }

// ---------------------------------------------------------------------------------------------
// A scene built by hand.

struct Scene {
    PlanInput in;
    uint64_t lamport = 0;
    Scene() {
        in.self = devOf(1);
        in.serviceTimeKnown = true;
        in.serviceNow = kNow;
        in.localNow = kNow;
        in.listAfterWriteProven = true;
        in.policies = {policy(1, 30, kNow - 400 * kDay, true)};
    }
    static PolicyEntry policy(unsigned dev, uint64_t days, int64_t at, bool initial = false) {
        PolicyEntry e;
        e.device = devOf(dev);
        e.number = 1;
        e.days = days;
        e.atSeconds = at;
        e.modified = at;
        e.initial = initial;
        return e;
    }
    PlanDevice &dev(unsigned n) {
        for (PlanDevice &d : in.devices)
            if (d.id == devOf(n)) return d;
        PlanDevice d;
        d.id = devOf(n);
        d.name = "computer " + std::to_string(n);
        d.newestReadable = false;
        in.devices.push_back(d);
        return in.devices.back();
    }
    // One batch with one change; `modified` is the LastModified of its journal object.
    VersionId put(unsigned n, const std::string &path, std::vector<unsigned> pieces, VersionId base, int64_t modified,
                  std::vector<unsigned> packs = {}, uint32_t version = 5) {
        PlanDevice &d = dev(n);
        PlanBatch pb;
        Batch &b = pb.batch;
        b.version = version;
        b.device = d.id;
        b.sequence = d.batches.size() + 1;
        b.lamport = ++lamport;
        Change c;
        c.kind = Change::Put;
        c.path = path;
        c.base = base;
        for (unsigned p : pieces) c.recipe.pieces.push_back({fpOf(p), 100});
        c.recipe.size = 100 * pieces.size();
        b.changes = {c};
        for (unsigned k : packs) b.packs.push_back(fpOf(1000 + k));
        pb.modified = modified;
        d.batches.push_back(pb);
        settle(d);
        VersionId v;
        v.device = d.id;
        v.sequence = b.sequence;
        v.index = 0;
        return v;
    }
    VersionId del(unsigned n, const std::string &path, VersionId base, int64_t modified) {
        VersionId v = put(n, path, {}, base, modified);
        PlanDevice &d = dev(n);
        d.batches.back().batch.changes[0].kind = Change::Delete;
        d.batches.back().batch.changes[0].recipe = Recipe();
        return v;
    }
    // A pack of the given pieces, announced by nobody until a batch says so.
    void pack(unsigned n, std::vector<unsigned> pieces, int64_t modified) {
        PlanPack p;
        p.key = packKeyOf(n);
        p.modified = modified;
        p.indexReadable = true;
        p.bytes = 50;
        for (unsigned q : pieces) {
            p.pieces.push_back({fpOf(q), 100});
            p.bytes += 100;
        }
        in.packs.push_back(p);
    }
    void announce(unsigned n, unsigned pack) {
        PlanDevice &d = dev(n);
        d.batches.back().batch.packs.push_back(fpOf(1000 + pack));
    }
    // The device has read through its whole journal and its newest batch is as the batches say.
    static void settle(PlanDevice &d) {
        d.highestKey = d.batches.size();
        d.newestReadable = true;
        d.newestVersion = d.batches.back().batch.version;
    }
    // Packs that exist only to be the newest 20, so that the packs under test are older than they.
    void padNewest(unsigned first = 500) {
        for (unsigned i = 0; i < kNewestPacksKept; ++i) pack(first + i, {900 + i}, kNow - 1000 + int64_t(i));
    }
};

bool refused(const PlanResult &r) { return std::holds_alternative<Refused>(r); }
const Refused &refusal(const PlanResult &r) { return std::get<Refused>(r); }
const Plan &planOf(const PlanResult &r) { return std::get<Plan>(r); }
std::set<std::string> keysOf(const PlanResult &r) {
    std::set<std::string> k;
    if (const Plan *p = std::get_if<Plan>(&r))
        for (const PlanPackProof &x : p->packs) k.insert(x.key);
    return k;
}

// ---------------------------------------------------------------------------------------------
// The reference.

using Key = std::tuple<uint64_t, DeviceId, uint64_t, uint32_t>;   // lamport, device, sequence, index

struct RefVersion {
    VersionId id;
    Key key;
    Change::Kind kind;
    std::string path;
    VersionId base;
    std::vector<VersionId> replaces;
    std::vector<Fingerprint> pieces;
    int64_t modified;
};

__int128 daysSeconds(uint64_t days) { return days == UINT64_MAX ? (__int128)1 << 100 : (__int128)days * 86400; }

// What the policies say the drive keeps by, worked out from the raw entries by trying every moment that matters.
uint64_t refRetention(const std::vector<PolicyEntry> &all, int64_t now) {
    if (all.empty()) return UINT64_MAX;
    // A policy more than an hour past the service's time is "in the future": never on the timeline, but it lengthens at once.
    std::vector<std::pair<int64_t, const PolicyEntry *>> byTime;
    uint64_t futureLongest = 0;
    for (const PolicyEntry &e : all) {
        const int64_t when = e.modified != kNoTime ? e.modified : e.atSeconds;
        if (when > now + 3600) futureLongest = std::max(futureLongest, e.days);
        else byTime.push_back({when, &e});
    }
    if (byTime.empty()) return UINT64_MAX;
    std::sort(byTime.begin(), byTime.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    auto inForce = [&](int64_t t) -> uint64_t {
        const PolicyEntry *best = nullptr;
        for (const auto &bt : byTime)
            if (bt.first <= t) best = bt.second;
        if (best) return best->days;
        return byTime.front().second->initial ? byTime.front().second->days : UINT64_MAX;
    };
    uint64_t most = inForce(now - 7 * kDay);
    for (const auto &bt : byTime)
        if (bt.first > now - 7 * kDay && bt.first <= now) most = std::max(most, inForce(bt.first));
    return std::max(most, futureLongest);
}

struct RefOut {
    std::set<Why> reasons;           // every reason that applies
    std::set<std::string> packs;     // the packs a plan may take (when nothing refuses)
    uint64_t candidateBytes = 0;
    uint64_t heldBytes = 0;
    uint64_t waitingBytes = 0;
    uint64_t totalBytes = 0;
    uint64_t effective = 0;
    bool figuresKnown = false;
    uint64_t versionsOld = 0, versionsKept = 0;
};

RefOut reference(const PlanInput &in) {
    RefOut out;
    // ---- time
    int64_t maxModified = INT64_MIN, newestIntent = INT64_MIN;
    auto seen = [&](int64_t m) { if (m != kNoTime) maxModified = std::max(maxModified, m); };
    for (const PlanPack &p : in.packs) seen(p.modified);
    for (const PlanDevice &d : in.devices) for (const PlanBatch &b : d.batches) seen(b.modified);
    for (const PolicyEntry &e : in.policies) seen(e.modified);
    for (const PlanIntent &i : in.intents) { seen(i.modified); if (i.modified != kNoTime) newestIntent = std::max(newestIntent, i.modified); }
    for (const PlanHold &h : in.holds) seen(h.modified);
    if (!in.serviceTimeKnown) out.reasons.insert(Why::TimeMissing);
    else {
        if (std::llabs(in.serviceNow - in.localNow) > 3600) out.reasons.insert(Why::TimeFarFromLocal);
        if (maxModified != INT64_MIN && in.serviceNow < maxModified) out.reasons.insert(Why::TimeBeforeModified);
        if (newestIntent != INT64_MIN && in.serviceNow < newestIntent) out.reasons.insert(Why::TimeBeforeIntent);
    }
    if (!in.listAfterWriteProven) out.reasons.insert(Why::ListNotProven);
    if (!in.policiesReadable) out.reasons.insert(Why::PolicyUnreadable);
    if (!in.gcReadable) out.reasons.insert(Why::GcUnreadable);
    if (!in.holdsReadable) out.reasons.insert(Why::HoldUnreadable);
    if (!in.damagedRoster.empty()) out.reasons.insert(Why::RosterDamaged);
    for (const PlanPack &p : in.packs) if (p.modified == kNoTime) out.reasons.insert(Why::ModifiedMissing);
    // ---- computers
    bool structural = !in.policiesReadable || !in.damagedRoster.empty();
    for (const PlanDevice &d : in.devices) {
        const bool retired = d.retired.has_value();
        if (retired) {
            if (d.batches.size() > d.retired->lastGoodSequence) { out.reasons.insert(Why::RetiredIsActive); structural = true; }
            // M1: records that could be read when it was retired and cannot now: their heads are unknown.
            if (d.batches.size() < d.retired->lastGoodSequence) { out.reasons.insert(Why::Unreadable); structural = true; }
        } else {
            if (d.unknownKey) { out.reasons.insert(Why::UnknownKey); structural = true; }
            else if (d.damaged) { out.reasons.insert(Why::DamagedBatch); structural = true; }
            if (d.readError) { out.reasons.insert(Why::Unreadable); structural = true; }
            if (!d.damaged && !d.unknownKey && !d.readError && d.highestKey > d.batches.size()) { out.reasons.insert(Why::Gap); structural = true; }
            // M2: its own stamp says its journal went further than the listing shows.
            if (d.stampSequence.has_value() && *d.stampSequence > d.highestKey) { out.reasons.insert(Why::StampAhead); structural = true; }
            bool stamped;
            if (d.highestKey == 0) stamped = d.stampSequence.has_value();
            else stamped = d.newestReadable && (d.newestVersion >= 5 || (d.stampSequence.has_value() && *d.stampSequence >= d.highestKey));
            if (!stamped) out.reasons.insert(Why::NotStamped);
        }
    }
    out.figuresKnown = !structural;
    // ---- versions
    out.effective = refRetention(in.policies, in.serviceNow);
    std::vector<RefVersion> vs;
    for (const PlanDevice &d : in.devices)
        for (const PlanBatch &b : d.batches)
            for (size_t i = 0; i < b.batch.changes.size(); ++i) {
                const Change &c = b.batch.changes[i];
                if (c.kind == Change::Folder) continue;
                RefVersion v;
                v.id = {d.id, b.batch.sequence, uint32_t(i)};
                v.key = Key(b.batch.lamport, d.id, b.batch.sequence, uint32_t(i));
                v.kind = c.kind;
                v.path = c.path;
                v.base = c.base;
                v.replaces = c.replaces;
                for (const RecipePiece &p : c.recipe.pieces) v.pieces.push_back(p.fp);
                v.modified = b.modified;
                vs.push_back(v);
            }
    const __int128 horizon = daysSeconds(out.effective) + 7 * kDay;
    std::set<VersionId> held;
    std::set<VersionId> folders;
    for (const PlanDevice &d : in.devices)
        for (const PlanBatch &b : d.batches)
            for (size_t i = 0; i < b.batch.changes.size(); ++i)
                if (b.batch.changes[i].kind == Change::Folder) folders.insert(VersionId{d.id, b.batch.sequence, uint32_t(i)});
    for (const PlanHold &h : in.holds) {
        const bool fresh = h.modified == kNoTime || (__int128)in.serviceNow - h.modified <= kDay;
        if (!fresh) continue;
        for (const VersionId &v : h.versions) {
            held.insert(v);
            bool read = folders.count(v) != 0;
            for (const RefVersion &t : vs) read = read || t.id == v;
            if (!read) out.reasons.insert(Why::HoldNamesUnread);   // a version no journal showed
        }
    }
    std::set<Fingerprint> live;
    for (const RefVersion &t : vs) {
        bool any = false, someYoung = false;
        for (const RefVersion &o : vs) {
            if (&o == &t) continue;
            bool names = false;
            if (o.base == t.id && !o.base.none() && t.key < o.key) names = true;
            for (const VersionId &r : o.replaces)
                if (r == t.id && o.path == t.path && t.key < o.key) names = true;
            if (!names) continue;
            any = true;
            const bool old = o.modified != kNoTime && (__int128)in.serviceNow - o.modified > horizon;
            if (!old) someYoung = true;
        }
        const bool keep = !any || someYoung || held.count(t.id) != 0;
        if (keep) ++out.versionsKept; else ++out.versionsOld;
        if (keep && t.kind == Change::Put) for (const Fingerprint &f : t.pieces) live.insert(f);
    }
    // ---- packs
    std::set<std::string> announced;
    for (const PlanDevice &d : in.devices)
        for (const PlanBatch &b : d.batches)
            for (const Fingerprint &n : b.batch.packs) announced.insert(packKeyOfName(n));
    for (const PlanPack &p : in.packs) out.totalBytes += p.bytes;
    std::vector<const PlanPack *> byAge;
    for (const PlanPack &p : in.packs) byAge.push_back(&p);
    std::sort(byAge.begin(), byAge.end(), [](const PlanPack *a, const PlanPack *b) {
        if (a->modified != b->modified) return a->modified > b->modified;
        return a->key > b->key;
    });
    std::set<std::string> newest;
    for (size_t i = 0; i < byAge.size() && i < 20; ++i) newest.insert(byAge[i]->key);
    for (const PlanPack &p : in.packs) {
        if (!p.indexReadable || p.pieces.empty()) continue;
        bool anyLive = false;
        for (const auto &pc : p.pieces) if (live.count(pc.first)) anyLive = true;
        if (anyLive) {
            for (const auto &pc : p.pieces) if (!live.count(pc.first)) out.heldBytes += pc.second;
            continue;
        }
        const bool ok = announced.count(p.key) && !in.pendingPacks.count(p.key) && p.modified != kNoTime && !newest.count(p.key);
        if (ok) { out.packs.insert(p.key); out.candidateBytes += p.bytes; }
        else out.waitingBytes += p.bytes;
    }
    if ((__int128)out.candidateBytes * 100 > (__int128)out.totalBytes * 20 || out.candidateBytes > (uint64_t(50) << 30)) out.reasons.insert(Why::OverTheCap);
    return out;
}

// ---------------------------------------------------------------------------------------------
// Random scenes.

struct Gen {
    std::mt19937_64 g;
    explicit Gen(uint64_t seed) : g(seed) {}
    uint64_t r(uint64_t n) { return g() % n; }
    bool chance(unsigned percent) { return r(100) < percent; }
};

PlanInput randomInput(Gen &g) {
    Scene s;
    s.in.policies.clear();
    // time
    s.in.localNow = kNow + int64_t(g.r(200)) - 100;
    if (g.chance(3)) s.in.serviceTimeKnown = false;
    if (g.chance(3)) s.in.localNow = kNow + (g.chance(50) ? 1 : -1) * (3601 + int64_t(g.r(5000)));
    s.in.listAfterWriteProven = !g.chance(3);
    s.in.policiesReadable = !g.chance(2);
    s.in.gcReadable = !g.chance(2);
    s.in.holdsReadable = !g.chance(2);
    if (g.chance(2)) s.in.damagedRoster = "roster/00000003";
    // policies
    const uint64_t options[] = {7, 30, 365, kForeverDays};
    std::set<int64_t> used;
    const size_t np = g.r(4);
    std::vector<int64_t> times;
    for (size_t i = 0; i < np; ++i) {
        int64_t t = kNow - int64_t(g.r(450)) * kDay - int64_t(g.r(80000));
        if (g.chance(2)) t = kNow + 100000;   // in the future
        if (used.insert(t).second) times.push_back(t);
    }
    std::sort(times.begin(), times.end());
    for (size_t i = 0; i < times.size(); ++i) {
        PolicyEntry e = Scene::policy(unsigned(1 + g.r(3)), options[g.r(4)], times[i], i == 0 && g.chance(50));
        e.number = i + 1;
        s.in.policies.push_back(e);
    }
    // packs first, so batches can announce them
    const unsigned npacks = g.chance(30) ? unsigned(21 + g.r(25)) : unsigned(2 + g.r(14));
    const unsigned pool = 14;
    for (unsigned i = 0; i < npacks; ++i) {
        std::vector<unsigned> pcs;
        for (unsigned k = 0, n = unsigned(1 + g.r(3)); k < n; ++k) pcs.push_back(unsigned(g.r(pool)));
        std::sort(pcs.begin(), pcs.end());
        pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
        int64_t lm = kNow - int64_t(g.r(300)) * kDay / (g.chance(50) ? 1 : 12) - int64_t(g.r(3)) * 10;
        if (g.chance(10) && !s.in.packs.empty()) lm = s.in.packs.back().modified;   // equal times
        if (g.chance(1)) lm = kNoTime;
        s.pack(i, pcs, lm);
        PlanPack &p = s.in.packs.back();
        if (g.chance(8)) p.indexReadable = false;
        if (g.chance(2)) p.pieces.clear();
        if (g.chance(60)) p.bytes += g.r(3000) * 1000;                  // most packs are much bigger than a few pieces
        if (g.chance(1)) p.bytes = (uint64_t(60) << 30);                // one over 50 GB
    }
    // computers
    const unsigned nd = unsigned(1 + g.r(4));
    std::vector<VersionId> made;
    const char *paths[] = {"a", "b", "c", "d/e", "f"};
    for (unsigned n = 1; n <= nd; ++n) {
        const bool oldBuild = g.chance(6);
        const size_t nb = g.r(7);
        for (size_t k = 0; k < nb; ++k) {
            const std::string path = paths[g.r(5)];
            VersionId base;
            if (!made.empty() && g.chance(75)) base = made[g.r(made.size())];
            int64_t lm = kNow - int64_t(g.r(500)) * kDay + int64_t(g.r(1000));
            if (g.chance(4)) lm = kNoTime;
            std::vector<unsigned> pcs;
            for (unsigned q = 0, m = unsigned(g.r(4)); q < m; ++q) pcs.push_back(unsigned(g.r(pool)));
            std::sort(pcs.begin(), pcs.end());
            pcs.erase(std::unique(pcs.begin(), pcs.end()), pcs.end());
            std::vector<unsigned> announced;
            if (g.chance(50)) announced.push_back(unsigned(g.r(npacks)));
            if (g.chance(20)) announced.push_back(unsigned(g.r(npacks)));
            VersionId v = s.put(n, path, pcs, base, lm, announced, oldBuild ? 3 : 5);
            PlanDevice &d = s.dev(n);
            Change &c = d.batches.back().batch.changes[0];
            const unsigned what = unsigned(g.r(100));
            if (what < 15) { c.kind = Change::Delete; c.recipe = Recipe(); }
            else if (what < 25) { c.kind = Change::Folder; c.recipe = Recipe(); c.base = VersionId(); }
            if (c.kind != Change::Folder && !made.empty() && g.chance(15)) c.replaces.push_back(made[g.r(made.size())]);
            if (g.chance(4)) c.base = VersionId{devOf(9), 77, 0};   // names a version nobody wrote
            // the lamport may disagree with the order a computer wrote in
            if (g.chance(15)) { uint64_t &l = d.batches.back().batch.lamport; l = l > 2 ? l - 1 - g.r(2) : l; }
            if (c.kind != Change::Folder) made.push_back(v);
        }
    }
    // The state of each computer
    for (PlanDevice &d : s.in.devices) {
        const unsigned what = unsigned(g.r(100));
        if (what < 4 && !d.batches.empty()) { d.damaged = true; d.highestKey = d.batches.size() + 1; d.newestReadable = false; d.unreadableSince = kNow - 5 * kDay; }
        else if (what < 6) { d.damaged = true; d.unknownKey = true; d.highestKey = d.batches.size() + 1; d.newestReadable = false; }
        else if (what < 8) { d.highestKey = d.batches.size() + 2; d.newestReadable = g.chance(50); d.newestVersion = 5; }   // a gap
        else if (what < 10) { d.readError = true; }
        else if (what < 14 && !d.batches.empty()) { d.stampSequence = d.batches.size() + (g.chance(50) ? 0 : 3); }
        if (g.chance(4)) { d.stampSequence = g.r(5); }
        if (g.chance(5)) { RetiredRecord rr; rr.lastGoodSequence = g.chance(70) ? d.batches.size() : g.r(3); rr.atSeconds = kNow - kDay; d.retired = rr; }
        if (g.chance(30)) d.inRoster = true;
    }
    if (g.chance(6)) {   // a computer the roster names that has no journal
        PlanDevice d;
        d.id = devOf(40);
        d.inRoster = true;
        if (g.chance(40)) d.stampSequence = 0;
        if (g.chance(20)) { RetiredRecord rr; d.retired = rr; }
        s.in.devices.push_back(d);
    }
    if (g.chance(5)) s.in.holds.push_back({"gc/hold/x-1", kNow - int64_t(g.r(3)) * 50000, {made.empty() ? VersionId() : made[g.r(made.size())]}});
    if (g.chance(4)) {   // a hold that names a version no journal shows
        VersionId ghost = made.empty() ? VersionId() : made[g.r(made.size())];
        ghost.sequence += 1000;
        s.in.holds.push_back({"gc/hold/x-2", kNow - int64_t(g.r(3)) * 50000, {ghost}});
    }
    if (g.chance(8) && npacks) s.in.pendingPacks.insert(packKeyOf(unsigned(g.r(npacks))));
    for (size_t i = 0, n = g.r(3); i < n; ++i) {
        PlanIntent in;
        in.device = devOf(unsigned(1 + g.r(3)));
        in.number = 1 + i;
        in.modified = kNow - int64_t(g.r(20)) * kDay;
        if (g.chance(4)) in.modified = kNow + 5000;
        s.in.intents.push_back(in);
    }
    s.in.serviceNow = kNow;
    return s.in;
}

}  // namespace

TEST(cleanplan_property_plan_agrees_with_an_independent_reference_on_random_drives) {
    size_t planned = 0, nonEmpty = 0, refusedCount = 0;
    std::map<Why, size_t> byReason;
    for (uint64_t seed = 1; seed <= 6000; ++seed) {
        Gen g(seed);
        const PlanInput in = randomInput(g);
        const RefOut ref = reference(in);
        const PlanResult got = plan(in);
        const std::string note = " (seed " + std::to_string(seed) + ")";
        if (ref.reasons.empty()) {
            if (refused(got)) {
                jdtest::fail(__FILE__, __LINE__, std::string("refused with ") + whyName(refusal(got).why) + " where the reference plans" + note);
                continue;
            }
            ++planned;
            if (keysOf(got) != ref.packs) jdtest::fail(__FILE__, __LINE__, "the packs differ from the reference" + note);
            if (!ref.packs.empty()) ++nonEmpty;
            const Plan &p = planOf(got);
            if (p.freeBytes != ref.candidateBytes) jdtest::fail(__FILE__, __LINE__, "freeBytes differ" + note);
            if (p.effectiveDays != ref.effective) jdtest::fail(__FILE__, __LINE__, "effective retention differs" + note);
            if (p.serviceNow != in.serviceNow || p.localNow != in.localNow) jdtest::fail(__FILE__, __LINE__, "times in the proof differ" + note);
            for (const PlanDevice &d : in.devices) {
                auto it = p.lastBatch.find(d.id);
                if (it == p.lastBatch.end() || it->second != d.batches.size()) { jdtest::fail(__FILE__, __LINE__, "a last batch number in the proof differs" + note); break; }
            }
            for (const PlanPackProof &x : p.packs)
                for (const PlanPack &q : in.packs)
                    if (q.key == x.key && (q.modified != x.modified || q.bytes != x.bytes)) jdtest::fail(__FILE__, __LINE__, "a pack's LastModified in the proof differs" + note);
            uint64_t next = 1;
            for (const PlanIntent &i : in.intents) if (i.device == in.self) next = std::max(next, i.number + 1);
            if (p.intentNumber != next) jdtest::fail(__FILE__, __LINE__, "the intent number differs" + note);
        } else {
            ++refusedCount;
            if (!refused(got)) { jdtest::fail(__FILE__, __LINE__, "planned where the reference refuses" + note); continue; }
            if (!ref.reasons.count(refusal(got).why)) jdtest::fail(__FILE__, __LINE__, std::string("refused with ") + whyName(refusal(got).why) + ", which does not apply" + note);
            for (Why w : ref.reasons) ++byReason[w];
        }
        // The figures
        const Figures f = dryRun(in);
        if (f.known != ref.figuresKnown) jdtest::fail(__FILE__, __LINE__, "figures known differs" + note);
        if (f.known && ref.figuresKnown) {
            std::string what;
            if (f.freeableBytes != ref.candidateBytes) what += " freeable";
            if (f.heldBytes != ref.heldBytes) what += " held";
            if (f.waitingBytes != ref.waitingBytes) what += " waiting";
            if (f.totalPackBytes != ref.totalBytes) what += " total";
            if (f.versionsOld != ref.versionsOld || f.versionsKept != ref.versionsKept) what += " versions";
            if (f.effectiveDays != ref.effective) what += " effective";
            if (!what.empty()) jdtest::fail(__FILE__, __LINE__, "figures differ:" + what + note);
        }
    }
    std::cout << "  cleanplan property: " << planned << " planned (" << nonEmpty << " with packs), " << refusedCount << " refused\n";
    // The run must have exercised both sides, and every reason.
    CHECK(planned > 800);
    CHECK(nonEmpty > 150);
    CHECK(refusedCount > 800);
    for (Why w : {Why::DamagedBatch, Why::Gap, Why::UnknownKey, Why::Unreadable, Why::RetiredIsActive, Why::PolicyUnreadable, Why::GcUnreadable,
                  Why::TimeMissing, Why::TimeFarFromLocal, Why::TimeBeforeModified, Why::TimeBeforeIntent, Why::NotStamped, Why::StampAhead, Why::RosterDamaged, Why::ListNotProven,
                  Why::ModifiedMissing, Why::HoldUnreadable, Why::HoldNamesUnread, Why::OverTheCap}) {
        if (byReason[w] < 5) jdtest::fail(__FILE__, __LINE__, std::string("the random drives rarely or never reach ") + whyName(w));
    }
}

// ---------------------------------------------------------------------------------------------
// The hostile cases, one by one.

TEST(cleanplan_a_drive_with_everything_in_order_plans_the_dead_pack_and_only_that) {
    Scene s;
    s.padNewest();
    // v1 of "a" (piece 1, pack 0) was replaced 60 days ago; its pack has no other piece in use: with 30 days kept it may go.
    VersionId v1 = s.put(1, "a", {1}, VersionId(), kNow - 200 * kDay, {0});
    s.put(1, "a", {2}, v1, kNow - 60 * kDay, {1});
    s.pack(0, {1}, kNow - 200 * kDay);
    s.pack(1, {2}, kNow - 60 * kDay);
    s.announce(1, 0);   // (batch 2 names pack 1, batch 1 names pack 0)
    PlanResult r = plan(s.in);
    CHECK(!refused(r));
    if (refused(r)) return;
    CHECK(keysOf(r) == std::set<std::string>({packKeyOf(0)}));
    const Plan &p = planOf(r);
    CHECK_EQ(p.packs.size(), size_t(1));
    CHECK_EQ(p.packs[0].modified, kNow - 200 * kDay);
    CHECK_EQ(p.lastBatch.at(devOf(1)), uint64_t(2));
    CHECK_EQ(p.intentNumber, uint64_t(1));
    CHECK_EQ(p.serviceNow, kNow);
    CHECK_EQ(p.effectiveDays, uint64_t(30));
    // The same drive twice gives the same answer: it is a function of its input.
    PlanResult again = plan(s.in);
    CHECK(keysOf(again) == keysOf(r));
    // The head's pack is never in it, and a version replaced 10 days ago is kept (inside 30 + 7 days).
    Scene t = s;
    t.in.devices[0].batches[1].modified = kNow - 10 * kDay;
    CHECK(keysOf(plan(t.in)).empty());
}

TEST(cleanplan_a_pack_with_one_live_piece_is_never_planned) {
    Scene s;
    s.padNewest();
    // Pack 0 holds nine dead pieces and one head's piece.
    VersionId v = s.put(1, "keep", {9}, VersionId(), kNow - 300 * kDay, {0});
    (void)v;
    VersionId dead = s.put(1, "old", {1}, VersionId(), kNow - 300 * kDay);
    s.put(1, "old", {2}, dead, kNow - 250 * kDay);
    s.pack(0, {1, 3, 4, 5, 6, 7, 8, 9, 10, 11}, kNow - 300 * kDay);
    PlanResult r = plan(s.in);
    CHECK(!refused(r));
    CHECK(keysOf(r).empty());
    // It is "held", and the figures say so apart from what can be freed.
    const Figures f = dryRun(s.in);
    CHECK(f.known);
    CHECK_EQ(f.freeableBytes, uint64_t(0));
    CHECK_EQ(f.heldBytes, uint64_t(900));   // nine pieces of 100 bytes
    // ... even when the live piece is a version still inside its retention rather than a head.
    Scene t;
    t.padNewest();
    VersionId a = t.put(1, "x", {1}, VersionId(), kNow - 300 * kDay, {0});
    t.put(1, "x", {2}, a, kNow - 5 * kDay);   // replaced 5 days ago: piece 1 is kept
    t.pack(0, {1, 3, 4}, kNow - 300 * kDay);
    CHECK(keysOf(plan(t.in)).empty());
    // ... and a piece named by a fresh hold only.
    Scene u;
    u.padNewest();
    VersionId b = u.put(1, "x", {1}, VersionId(), kNow - 300 * kDay, {0});
    u.put(1, "x", {2}, b, kNow - 250 * kDay);
    u.pack(0, {1, 3}, kNow - 300 * kDay);
    CHECK_EQ(keysOf(plan(u.in)).size(), size_t(1));
    u.in.holds.push_back({"gc/hold/k-1", kNow - 3600, {b}});
    CHECK(keysOf(plan(u.in)).empty());
    u.in.holds[0].modified = kNow - 2 * kDay;   // not renewed for a day: stale, ignored
    CHECK_EQ(keysOf(plan(u.in)).size(), size_t(1));
}

// Several holds, one naming a version that no batch holds: the plan refuses with that hold's key and drops nothing; when the hold is stale
// (or gone) the others still hold theirs.
TEST(cleanplan_a_fresh_hold_that_names_an_unread_version_refuses_and_a_stale_one_is_ignored) {
    Scene u;
    u.padNewest();
    VersionId a = u.put(1, "x", {1}, VersionId(), kNow - 300 * kDay, {0});
    u.put(1, "x", {2}, a, kNow - 250 * kDay);
    VersionId c = u.put(1, "y", {5}, VersionId(), kNow - 300 * kDay, {1});
    u.put(1, "y", {6}, c, kNow - 250 * kDay);
    u.pack(0, {1, 3}, kNow - 300 * kDay);
    u.pack(1, {5, 7}, kNow - 300 * kDay);
    CHECK_EQ(keysOf(plan(u.in)).size(), size_t(2));
    VersionId ghost = a;
    ghost.sequence += 1000;
    u.in.holds.push_back({"gc/hold/k-1", kNow - 3600, {a, ghost}});
    CHECK(refused(plan(u.in)));
    CHECK(refusal(plan(u.in)).why == Why::HoldNamesUnread);
    CHECK(refusal(plan(u.in)).holdKey == "gc/hold/k-1");
    CHECK(std::string(whyName(Why::HoldNamesUnread)) == "HoldNamesUnread");
    // The dry run is not a refusal: its figures stand, and the hold still protects what it names (x's pack is held, y's is free).
    const Figures f = dryRun(u.in);
    CHECK(f.known);
    CHECK_EQ(f.freeablePacks, uint64_t(1));
    u.in.holds.push_back({"gc/hold/k-2", kNow - 100, {c}});
    CHECK_EQ(dryRun(u.in).freeablePacks, uint64_t(0));
    u.in.holds[0].modified = kNow - 25 * 3600;        // 25 hours: stale, ignored
    CHECK(!refused(plan(u.in)));
    CHECK_EQ(keysOf(plan(u.in)).size(), size_t(1));   // only y's hold is left, and it names what is read
    u.in.holds[0].modified = kNow - 23 * 3600;        // fresh again
    CHECK(refused(plan(u.in)));
}

TEST(cleanplan_a_computer_that_never_stamped_makes_the_plan_refuse) {
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.put(1, "a", {2}, a, kNow - 250 * kDay);
    s.pack(0, {1}, kNow - 300 * kDay);
    CHECK(!refused(plan(s.in)));
    // An older build's computer: its newest batch is version 3.
    s.put(2, "z", {7}, VersionId(), kNow - 1 * kDay, {}, 3);
    PlanResult r = plan(s.in);
    CHECK(refused(r));
    if (!refused(r)) return;
    CHECK(refusal(r).why == Why::NotStamped);
    CHECK_EQ(refusal(r).devices.size(), size_t(1));
    CHECK(refusal(r).devices[0] == devOf(2));
    CHECK(!refusal(r).paused);
    // A computer the roster names, with no batch at all (an older build set back, under a new identity): not stamped.
    Scene t = s;
    t.in.devices.pop_back();
    CHECK(!refused(plan(t.in)));
    PlanDevice ghost;
    ghost.id = devOf(5);
    ghost.inRoster = true;
    t.in.devices.push_back(ghost);
    CHECK(refused(plan(t.in)) && refusal(plan(t.in)).why == Why::NotStamped);
    // Its stamp object makes it stamped; one that says an earlier end than its journal's does not.
    t.in.devices.back().stampSequence = 0;
    CHECK(!refused(plan(t.in)));
    Scene u = s;
    u.in.devices.back().stampSequence = 0;   // journal ends at 1 with a version 3 batch: the stamp is older
    CHECK(refused(plan(u.in)));
    u.in.devices.back().stampSequence = 1;
    CHECK(!refused(plan(u.in)));
    // A computer that cannot be proven stamped (its newest batch unreadable) is not stamped either.
    Scene w = s;
    w.in.devices[0].newestReadable = false;
    PlanResult wr = plan(w.in);
    CHECK(refused(wr));
}

TEST(cleanplan_a_retired_computer_is_not_waited_for_and_waking_up_is_refused) {
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.put(1, "a", {2}, a, kNow - 250 * kDay);
    s.pack(0, {1}, kNow - 300 * kDay);
    s.put(2, "z", {7}, VersionId(), kNow - 100 * kDay, {}, 3);       // the old laptop: unstamped
    CHECK(refused(plan(s.in)));
    RetiredRecord rr;
    rr.lastGoodSequence = 1;
    rr.atSeconds = kNow - kDay;
    s.in.devices[1].retired = rr;
    PlanResult r = plan(s.in);
    CHECK(!refused(r));
    // Its versions still count: its piece 7 is a head.
    s.pack(1, {7, 8}, kNow - 100 * kDay);
    CHECK(keysOf(plan(s.in)) == std::set<std::string>({packKeyOf(0)}));
    // A retired computer whose journal cannot be read does not pause the drive.
    s.in.devices[1].damaged = true;
    s.in.devices[1].highestKey = 2;
    s.in.devices[1].newestReadable = false;
    CHECK(!refused(plan(s.in)));
    // ... and the same computer unretired is the pause of O4, naming it.
    s.in.devices[1].retired.reset();
    PlanResult paused = plan(s.in);
    CHECK(refused(paused));
    if (!refused(paused)) return;
    CHECK(refusal(paused).why == Why::DamagedBatch);
    CHECK(refusal(paused).paused);
    CHECK(refusal(paused).hasDevice && refusal(paused).device == devOf(2));
    CHECK(refusal(paused).computer == "computer 2");
    // A retired computer that writes again (its readable journal runs past what was readable when it was retired) is refused.
    Scene t;
    t.padNewest();
    t.put(1, "a", {1}, VersionId(), kNow - 100 * kDay, {});
    t.put(1, "a", {2}, VersionId{}, kNow - 90 * kDay, {});
    RetiredRecord old;
    old.lastGoodSequence = 1;
    t.dev(1).retired = old;
    PlanResult woke = plan(t.in);
    CHECK(refused(woke));
    if (refused(woke)) CHECK(refusal(woke).why == Why::RetiredIsActive);
}

TEST(cleanplan_m1_a_retired_computer_whose_readable_records_shrank_is_refused_and_a_dead_pack_is_not_planned) {
    // The review's case: computer 2 was retired while its batches 1 and 2 were readable (lastGood = 2). Later batch 2 cannot be read. Its
    // head "g" used piece 5, in pack 0 (announced by computer 1), and no other live piece sits in pack 0: without batch 2 the pack looks dead.
    Scene s;
    s.padNewest();
    s.put(1, "a", {1}, VersionId(), kNow - 10 * kDay, {0});
    s.put(2, "z", {7}, VersionId(), kNow - 100 * kDay, {});
    s.put(2, "g", {5}, VersionId(), kNow - 90 * kDay, {});
    s.pack(0, {5}, kNow - 100 * kDay);
    RetiredRecord rr;
    rr.lastGoodSequence = 2;
    rr.atSeconds = kNow - kDay;
    s.dev(2).retired = rr;
    PlanResult with = plan(s.in);
    CHECK(!refused(with));
    CHECK(keysOf(with).empty());   // piece 5 is the head of "g": pack 0 stays
    // Batch 2 is gone (damaged now, or lost): its heads are not known, so nothing is planned.
    Scene t = s;
    t.dev(2).batches.pop_back();
    t.dev(2).highestKey = 1;
    PlanResult r = plan(t.in);
    CHECK(refused(r));
    if (!refused(r)) return;
    CHECK(refusal(r).why == Why::Unreadable);
    CHECK(refusal(r).paused);
    CHECK(refusal(r).hasDevice && refusal(r).device == devOf(2));
    CHECK(!refusal(r).canRetire);   // it is marked already
    CHECK(!dryRun(t.in).known);
    // A retired computer that could read fewer than lastGood even then does not exist: lastGood is what was read. Fewer readable than
    // lastGood is the only way to get here.
    t.dev(2).batches.clear();
    t.dev(2).highestKey = 0;
    CHECK(refused(plan(t.in)));
}

TEST(cleanplan_m2_a_stamp_beyond_the_listing_refuses_a_stale_list) {
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.put(1, "a", {2}, a, kNow - 250 * kDay);
    s.pack(0, {1}, kNow - 300 * kDay);
    s.dev(1).stampSequence = 2;   // its stamp agrees with the listing
    CHECK(!refused(plan(s.in)));
    s.dev(1).stampSequence = 3;   // it wrote (and stamped) a third batch that the listing does not show
    PlanResult r = plan(s.in);
    CHECK(refused(r));
    if (!refused(r)) return;
    CHECK(refusal(r).why == Why::StampAhead);
    CHECK(!refusal(r).paused);
    CHECK(!refusal(r).canRetire);
    CHECK(!dryRun(s.in).known);
}

TEST(cleanplan_only_records_that_cannot_be_read_or_an_old_build_may_be_marked_as_gone_and_a_damaged_roster_says_so) {
    Scene s;
    s.padNewest();
    s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.pack(0, {1}, kNow - 300 * kDay);
    // S3
    Scene dm = s;
    dm.dev(1).damaged = true;
    dm.dev(1).highestKey = 2;
    dm.dev(1).newestReadable = false;
    CHECK(refusal(plan(dm.in)).canRetire);
    Scene gap = s;
    gap.dev(1).highestKey = 4;
    CHECK(refusal(plan(gap.in)).why == Why::Gap && refusal(plan(gap.in)).canRetire);
    Scene key = dm;
    key.dev(1).unknownKey = true;
    CHECK(refusal(plan(key.in)).why == Why::UnknownKey && !refusal(plan(key.in)).canRetire);   // this computer may only be behind
    Scene err = s;
    err.dev(1).readError = true;
    CHECK(refusal(plan(err.in)).why == Why::Unreadable && !refusal(plan(err.in)).canRetire);   // a bucket that did not answer
    // S4: NotStamped names the computers that are not stamped, with their names, and the same way out; another computer than this one first.
    Scene ns = s;
    ns.put(2, "z", {7}, VersionId(), kNow - 100 * kDay, {}, 3);   // an old build, named "computer 2"
    PlanResult r = plan(ns.in);
    CHECK(refused(r));
    if (!refused(r)) return;
    CHECK(refusal(r).why == Why::NotStamped);
    CHECK(refusal(r).canRetire && refusal(r).hasDevice && refusal(r).device == devOf(2));
    CHECK(refusal(r).computer == "computer 2");
    CHECK_EQ(refusal(r).devices.size(), size_t(1));
    CHECK_EQ(refusal(r).deviceNames.size(), size_t(1));
    // a roster ghost with no batch and no stamp has no name: the start of its id
    Scene ghost = s;
    PlanDevice g;
    g.id = devOf(5);
    g.inRoster = true;
    ghost.in.devices.push_back(g);
    r = plan(ghost.in);
    CHECK(refused(r) && refusal(r).why == Why::NotStamped && refusal(r).device == devOf(5));
    CHECK(refusal(r).computer == toHex(devOf(5)).substr(0, 8));
    // Q3
    Scene ro = s;
    ro.in.damagedRoster = "roster/00000007";
    r = plan(ro.in);
    CHECK(refused(r));
    if (!refused(r)) return;
    CHECK(refusal(r).why == Why::RosterDamaged);
    CHECK(refusal(r).reason == "A computer list entry is damaged: roster/00000007");
    CHECK(!refusal(r).canRetire);
    CHECK(!dryRun(ro.in).known);
}

TEST(cleanplan_clocks_that_disagree_refuse) {
    Scene base;
    base.padNewest();
    VersionId a = base.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    base.put(1, "a", {2}, a, kNow - 250 * kDay);
    base.pack(0, {1}, kNow - 300 * kDay);
    CHECK(!refused(plan(base.in)));
    // The service says it is 8 days later than this computer's clock: a jump forward must not be believed.
    Scene s = base;
    s.in.serviceNow = kNow + 8 * kDay;
    PlanResult r = plan(s.in);
    CHECK(refused(r) && refusal(r).why == Why::TimeFarFromLocal);
    // ... or behind it.
    s = base;
    s.in.serviceNow = kNow - 2 * 3600;
    r = plan(s.in);
    CHECK(refused(r) && refusal(r).why == Why::TimeFarFromLocal);
    // Just inside the hour is accepted, just outside is not.
    s = base;
    s.in.serviceNow = kNow + 3600;
    CHECK(!refused(plan(s.in)));
    s.in.serviceNow = kNow + 3601;
    CHECK(refused(plan(s.in)));
    // No service time.
    s = base;
    s.in.serviceTimeKnown = false;
    r = plan(s.in);
    CHECK(refused(r) && refusal(r).why == Why::TimeMissing);
    // A service time earlier than a LastModified it listed (its clock went back, or a stamp is from its future).
    s = base;
    s.in.packs[0].modified = kNow + 600;
    r = plan(s.in);
    CHECK(refused(r) && refusal(r).why == Why::TimeBeforeModified);
    // Earlier than the newest intent (same listing rule, and its own reason when the intent is the only one).
    s = base;
    s.in.intents.push_back({devOf(2), 1, kNow + 10});
    r = plan(s.in);
    CHECK(refused(r));
    // A pack with no time at all.
    s = base;
    s.in.packs[0].modified = kNoTime;
    r = plan(s.in);
    CHECK(refused(r) && refusal(r).why == Why::ModifiedMissing);
    // List-after-write not proven.
    s = base;
    s.in.listAfterWriteProven = false;
    r = plan(s.in);
    CHECK(refused(r) && refusal(r).why == Why::ListNotProven);
}

TEST(cleanplan_the_wait_is_measured_on_both_clocks) {
    IntentRecord in;
    in.serviceAt = kNow;
    in.localAt = kNow;
    in.effectiveDays = 30;
    const int64_t D = kCleanWaitSeconds;
    CHECK(!waitPassed(in, kNow + D - 1, kNow + D - 1));
    CHECK(waitPassed(in, kNow + D, kNow + D));
    // The service clock jumps forward a year; this computer's clock says an hour: the wait has NOT passed.
    CHECK(!waitPassed(in, kNow + 365 * kDay, kNow + 3600));
    // This computer's clock jumps forward but the service's does not.
    CHECK(!waitPassed(in, kNow + 3600, kNow + 365 * kDay));
    // A clock that went back is not later than the intent.
    CHECK(!waitPassed(in, kNow - 5 * kDay, kNow + 20 * kDay));
    CHECK(!waitPassed(in, kNow + 20 * kDay, kNow - 5 * kDay));
}

TEST(cleanplan_a_policy_changed_during_the_wait_voids_or_shortens_nothing_it_must_not) {
    // The drive keeps 30 days. A pack is dead and 250 days old; the plan takes it and an intent is written.
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.put(1, "a", {2}, a, kNow - 250 * kDay);
    s.pack(0, {1}, kNow - 300 * kDay);
    s.in.policies = {Scene::policy(1, 30, kNow - 400 * kDay, true)};
    PlanResult first = plan(s.in);
    CHECK(!refused(first));
    if (refused(first)) return;
    CHECK_EQ(planOf(first).effectiveDays, uint64_t(30));
    IntentRecord intent;
    intent.serviceAt = kNow;
    intent.localAt = kNow;
    intent.effectiveDays = planOf(first).effectiveDays;
    intent.packs = planOf(first).packs;
    intent.lastBatch = planOf(first).lastBatch;
    // Eight days later nothing changed: the pack is deletable.
    Scene later = s;
    later.in.serviceNow = later.in.localNow = kNow + 8 * kDay;
    PlanResult fresh = plan(later.in);
    CHECK(!refused(fresh));
    CHECK(deletableAfterWait(intent, planOf(fresh)) == std::vector<std::string>({packKeyOf(0)}));
    // Not before the wait is over: a plan made on day 6 (S1: the clocks are the fresh plan's own, there is no clock to pass in) and the
    // very plan the intent came from (made at the intent's own time) are both too early.
    Scene early = s;
    early.in.serviceNow = early.in.localNow = kNow + 6 * kDay;
    CHECK(deletableAfterWait(intent, planOf(plan(early.in))).empty());
    CHECK(deletableAfterWait(intent, planOf(first)).empty());
    // A journal that grew since the intent (a computer wrote another batch, or a new one came): the intent is void.
    Plan grew = planOf(fresh);
    grew.lastBatch[devOf(1)] += 1;
    CHECK(deletableAfterWait(intent, grew).empty());
    Plan newcomer = planOf(fresh);
    newcomer.lastBatch[devOf(9)] = 1;
    CHECK(deletableAfterWait(intent, newcomer).empty());
    // On day 2 the person chose Forever: that takes effect at once, so the fresh plan is empty and so is the intersection.
    later.in.policies.push_back(Scene::policy(2, kForeverDays, kNow + 2 * kDay));
    fresh = plan(later.in);
    CHECK(!refused(fresh));
    CHECK(keysOf(fresh).empty());
    CHECK(deletableAfterWait(intent, planOf(fresh)).empty());
    // A longer retention in the fresh plan voids the intent even if the pack is still in it (365 days: the pack is 250 days old, kept; so
    // build the case where it would still be in the plan: a plan made under a longer retention that still holds the pack).
    Plan grown = planOf(first);
    grown.effectiveDays = 365;
    grown.serviceNow = grown.localNow = kNow + 8 * kDay;
    CHECK(deletableAfterWait(intent, grown).empty());
    // A shorter retention chosen during the wait takes effect 7 days after it was chosen, never before: 30 -> 7 chosen on day 1 leaves the
    // effective retention at 30 for 7 days.
    Scene shorter = s;
    shorter.in.policies.push_back(Scene::policy(2, 7, kNow + 1 * kDay));
    shorter.in.serviceNow = shorter.in.localNow = kNow + 5 * kDay;
    CHECK_EQ(planOf(plan(shorter.in)).effectiveDays, uint64_t(30));
    shorter.in.serviceNow = shorter.in.localNow = kNow + 8 * kDay + 1;
    CHECK_EQ(planOf(plan(shorter.in)).effectiveDays, uint64_t(7));
    // The pack changed under the same name (a different LastModified): it is skipped.
    Plan moved = planOf(first);
    moved.packs[0].modified += 1;
    moved.serviceNow = moved.localNow = kNow + 8 * kDay;
    CHECK(deletableAfterWait(intent, moved).empty());
}

TEST(cleanplan_forever_and_new_packs_and_unannounced_packs_are_never_planned) {
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.put(1, "a", {2}, a, kNow - 250 * kDay);
    s.pack(0, {1}, kNow - 300 * kDay);
    CHECK_EQ(keysOf(plan(s.in)).size(), size_t(1));
    // Forever: every version is live.
    Scene f = s;
    f.in.policies = {Scene::policy(1, kForeverDays, kNow - 400 * kDay, true)};
    PlanResult fr = plan(f.in);
    CHECK(!refused(fr) && keysOf(fr).empty());
    // No policy at all keeps everything too.
    f.in.policies.clear();
    CHECK(keysOf(plan(f.in)).empty());
    // A pack no batch announces stays for ever.
    Scene u = s;
    u.in.devices[0].batches[0].batch.packs.clear();
    CHECK(keysOf(plan(u.in)).empty());
    // A pack with an unreadable index is not planned (its pieces may be live in a batch we cannot match).
    Scene x = s;
    x.in.packs[x.in.packs.size() - 1].indexReadable = false;
    CHECK(keysOf(plan(x.in)).empty());
    // A pack a put in progress named in gc-pending.
    Scene p = s;
    p.in.pendingPacks.insert(packKeyOf(0));
    CHECK(keysOf(plan(p.in)).empty());
    // The newest 20 packs by LastModified, whatever else is true.
    Scene n;
    VersionId b = n.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    n.put(1, "a", {2}, b, kNow - 250 * kDay);
    n.pack(0, {1}, kNow - 300 * kDay);
    for (unsigned i = 0; i < 19; ++i) n.pack(100 + i, {900 + i}, kNow - 100 + int64_t(i));
    CHECK_EQ(keysOf(plan(n.in)).size(), size_t(0));   // 20 packs in all: every one of them, pack 0 too, is among the newest 20
    n.pack(200, {950}, kNow - 100 * kDay);            // a 21st, newer than pack 0
    CHECK(keysOf(plan(n.in)) == std::set<std::string>({packKeyOf(0)}));   // pack 0 is the oldest of 21: the newest 20 no longer hold it
}

TEST(cleanplan_a_version_replaced_twice_is_old_only_when_every_replacement_is_old) {
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.pack(0, {1}, kNow - 300 * kDay);
    s.put(1, "a", {2}, a, kNow - 250 * kDay);   // one replacement, long ago
    s.put(2, "a", {3}, a, kNow - 3 * kDay);     // a second one, three days ago (two computers edited the same version)
    CHECK(keysOf(plan(s.in)).empty());
    s.in.devices[1].batches[0].modified = kNow - 250 * kDay;
    CHECK_EQ(keysOf(plan(s.in)).size(), size_t(1));
    // A replacement whose time is not known counts as young.
    s.in.devices[1].batches[0].modified = kNoTime;
    CHECK(keysOf(plan(s.in)).empty());
}

TEST(cleanplan_damage_gaps_and_unknown_keys_pause_the_drive) {
    Scene s;
    s.padNewest();
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0});
    s.put(1, "a", {2}, a, kNow - 250 * kDay);
    s.pack(0, {1}, kNow - 300 * kDay);
    PlanDevice &d = s.dev(1);
    // damaged
    Scene t = s;
    t.dev(1).damaged = true;
    t.dev(1).highestKey = 3;
    t.dev(1).newestReadable = false;
    t.dev(1).unreadableSince = kNow - 9 * kDay;
    PlanResult r = plan(t.in);
    CHECK(refused(r) && refusal(r).why == Why::DamagedBatch && refusal(r).paused && refusal(r).since == kNow - 9 * kDay);
    CHECK(!dryRun(t.in).known);
    // unknown key number
    t.dev(1).unknownKey = true;
    r = plan(t.in);
    CHECK(refused(r) && refusal(r).why == Why::UnknownKey && refusal(r).paused);
    // a gap: batch 4 exists, 3 does not
    Scene g = s;
    g.dev(1).highestKey = 4;
    g.dev(1).newestReadable = true;
    r = plan(g.in);
    CHECK(refused(r) && refusal(r).why == Why::Gap && refusal(r).paused);
    // the bucket did not answer
    Scene e = s;
    e.dev(1).readError = true;
    r = plan(e.in);
    CHECK(refused(r) && refusal(r).why == Why::Unreadable);
    (void)d;
    // unreadable policy and gc
    Scene pol = s;
    pol.in.policiesReadable = false;
    CHECK(refused(plan(pol.in)) && refusal(plan(pol.in)).why == Why::PolicyUnreadable);
    Scene gc = s;
    gc.in.gcReadable = false;
    CHECK(refused(plan(gc.in)) && refusal(plan(gc.in)).why == Why::GcUnreadable);
    Scene hold = s;
    hold.in.holdsReadable = false;
    CHECK(refused(plan(hold.in)) && refusal(plan(hold.in)).why == Why::HoldUnreadable);
}

TEST(cleanplan_a_sweep_over_the_cap_is_refused_and_still_shown) {
    Scene s;
    s.padNewest();
    // Ten dead packs and twenty fresh packs of the same size: the dead ones are about a third, more than a fifth.
    VersionId a = s.put(1, "a", {1}, VersionId(), kNow - 300 * kDay, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    s.put(1, "a", {50}, a, kNow - 250 * kDay);
    for (unsigned i = 0; i < 10; ++i) s.pack(i, {1 + 100 * (i + 1)}, kNow - 300 * kDay);
    // Only these ten are announced and dead: pieces 101.. are in no recipe.
    PlanResult r = plan(s.in);
    CHECK(refused(r));
    if (refused(r)) CHECK(refusal(r).why == Why::OverTheCap);
    const Figures f = dryRun(s.in);
    CHECK(f.known);
    CHECK_EQ(f.freeablePacks, uint64_t(10));
    // The same drive with plenty of live bytes is under it.
    for (unsigned i = 0; i < 100; ++i) s.pack(300 + i, {1}, kNow - 1);
    CHECK(!refused(plan(s.in)));
}
