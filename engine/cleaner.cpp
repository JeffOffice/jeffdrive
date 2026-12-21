#include "cleaner.h"
#include <algorithm>
#include <set>
#include <variant>
#include "cleanread.h"
#include "hold.h"
#include "pack.h"
#include "policy.h"

namespace jd {

namespace {

Status listTimedAll(ObjectStore &store, const std::string &prefix, std::vector<ListedObject> &out) {
    std::string cursor;
    for (;;) {
        auto l = store.listTimed(prefix, cursor, 1000);
        if (!l.ok()) return l.status;
        if (l.value.empty()) return Status::good();
        for (ListedObject &o : l.value) out.push_back(std::move(o));
        cursor = out.back().key;
    }
}

// The LastModified of one key, listed on its own (the key is the prefix; the first answer is the key itself or something else). Absent: false.
Result<bool> listOne(ObjectStore &store, const std::string &key, int64_t &modified) {
    Result<bool> r;
    auto l = store.listTimed(key, std::string(), 1);
    if (!l.ok()) { r.status = l.status; return r; }
    if (l.value.empty() || l.value[0].key != key) return r;
    modified = l.value[0].modified;
    r.value = true;
    return r;
}

// The attempt number for the next copy of a pack for one intent: one more than the highest already in trash/.
Result<uint32_t> nextAttempt(ObjectStore &store, const std::string &packKey, const std::string &intent) {
    Result<uint32_t> r;
    std::string pre = trashKeyFor(packKey, intent, 0);
    pre.pop_back();   // "trash/<x>.<intent>."
    uint32_t top = 0;
    std::string cursor;
    for (;;) {
        auto l = store.list(pre, cursor, 1000);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) break;
        for (const std::string &k : l.value) {
            const std::string tail = k.substr(pre.size());
            if (!tail.empty() && tail.size() < 10 && tail.find_first_not_of("0123456789") == std::string::npos) top = std::max(top, uint32_t(std::stoul(tail)));
        }
        cursor = l.value.back();
    }
    r.value = top + 1;
    return r;
}

bool transient(const Status &s) { return s.code == Status::Unavailable || s.code == Status::IoError || s.code == Status::Paused; }

}  // namespace

std::vector<IntentBody> intentBodies(const Plan &plan, int64_t localNow, size_t cap) {
    std::vector<IntentBody> out;
    if (cap == 0) return out;
    for (size_t at = 0; at < plan.packs.size(); at += cap) {
        IntentBody b;
        b.serviceTime = plan.serviceNow;
        b.localTime = localNow;
        b.effectiveDays = plan.effectiveDays;
        for (size_t i = at; i < plan.packs.size() && i < at + cap; ++i) {
            Fingerprint name;
            if (!packNameOfKey(plan.packs[i].key, name)) continue;
            b.packs.push_back({name, plan.packs[i].modified, plan.packs[i].bytes});
        }
        for (const auto &kv : plan.lastBatch) {
            if (b.proofs.size() >= kMaxIntentProofs) break;   // (the proofs are a record; no decision reads them)
            b.proofs.push_back({kv.first, kv.second});
        }
        out.push_back(std::move(b));
    }
    return out;
}

bool intentFinished(const IntentBody &body, const std::map<std::string, int64_t> &packsNow) {
    for (const IntentPack &p : body.packs) {
        auto it = packsNow.find(packKeyOfName(p.name));
        if (it != packsNow.end() && it->second == p.modified) return false;
    }
    return true;
}

std::vector<IntentPack> intersectIntent(const IntentBody &intent, const Plan &fresh) {
    std::vector<IntentPack> out;
    if (fresh.effectiveDays > intent.effectiveDays) return out;   // the retention grew: the intent is void
    for (const IntentPack &want : intent.packs) {
        const std::string key = packKeyOfName(want.name);
        for (const PlanPackProof &have : fresh.packs)
            if (have.key == key) {
                if (have.modified == want.modified && have.bytes == want.bytes) out.push_back(want);
                break;
            }
    }
    return out;
}

Result<bool> removeTrashCopy(ObjectStore &store, const std::string &trashKey, int64_t judgedModified) {
    int64_t m = kNoTime;
    Result<bool> there = listOne(store, trashKey, m);
    if (!there.ok() || !there.value) return there;
    Result<bool> r;
    if (judgedModified == kNoTime || m != judgedModified) return r;
    r.status = store.remove(trashKey);
    r.value = r.status.ok();
    return r;
}

bool Cleaner::lastLook(const ListedIntent &li, const Plan &plan, const PlanInput &in, CleanerReport &r, bool &failed) {
    failed = false;
    ObjectStore &store = *c_.store;
    auto fail = [&](const Status &s) { failed = true; r.status = s; return false; };
    auto now = store.serviceTime();
    if (!now.ok()) return fail(now.status);
    auto pol = readPolicies(store, c_.crypto);
    if (!pol.ok()) return fail(pol.status);
    if (pol.value.unreadable != 0 || effectiveRetention(pol.value.entries, now.value) > li.body.effectiveDays) {
        r.log.push_back("last look: the retention grew or policy/ cannot be read");
        return false;
    }
    JournalReader reader(store, c_.crypto);
    auto devices = reader.devices();
    if (!devices.ok()) return fail(devices.status);
    for (const DeviceId &d : devices.value) {
        auto high = reader.highestSequence(d);
        if (!high.ok()) return fail(high.status);
        auto it = plan.lastBatch.find(d);
        if (it == plan.lastBatch.end() || high.value > it->second) {
            r.log.push_back("last look: a new batch from " + toHex(d));
            return false;
        }
    }
    std::vector<ListedObject> holds;
    if (Status s = listTimedAll(store, kHoldPrefix, holds); !s.ok()) return fail(s);
    for (const ListedObject &o : holds) {
        if (!o.key.empty() && o.key.back() == '/') continue;
        if (o.modified != kNoTime && now.value - o.modified > kHoldStaleSeconds) continue;   // stale: ignored, as plan() ignores it
        bool known = false;
        for (const PlanHold &h : in.holds)
            if (h.key == o.key && h.modified == o.modified) { known = true; break; }
        if (!known) {
            r.log.push_back("last look: a new or changed hold " + o.key);
            return false;
        }
    }
    return true;
}

Cleaner::Exec Cleaner::movePacks(const ListedIntent &li, const std::vector<IntentPack> &packs, CleanerReport &r) {
    ObjectStore &store = *c_.store;
    const std::string intent = intentKey(li.device, li.number);
    for (const IntentPack &p : packs) {
        const std::string packKey = packKeyOfName(p.name);
        // R2: older than the intent.
        if (p.modified == kNoTime || p.modified > li.body.serviceTime) { ++r.skipped; r.log.push_back("not older than the intent: " + packKey); continue; }
        // S7.1: the single key packs/x, listed again, must be what the intent recorded.
        int64_t m = kNoTime;
        Result<bool> there = listOne(store, packKey, m);
        if (!there.ok()) { r.status = there.status; return Exec::Failed; }
        if (!there.value) { ++r.skipped; r.log.push_back("already gone: " + packKey); continue; }
        if (m != p.modified) { ++r.skipped; r.log.push_back("changed since the plan: " + packKey); continue; }
        auto tail = store.getTail(packKey, 1);
        if (tail.status.code == Status::NotFound) { ++r.skipped; continue; }
        if (!tail.ok()) { r.status = tail.status; return Exec::Failed; }
        if (tail.value.objectSize != p.bytes) { ++r.skipped; r.log.push_back("size changed: " + packKey); continue; }
        // S7.2: a trash key no one has written (per intent and per attempt).
        Result<uint32_t> attempt = nextAttempt(store, packKey, intent);
        if (!attempt.ok()) { r.status = attempt.status; return Exec::Failed; }
        const std::string trashKey = trashKeyFor(packKey, intent, attempt.value);
        Status cp = store.copy(packKey, trashKey);
        if (!cp.ok()) {
            if (transient(cp)) { r.status = cp; return Exec::Failed; }
            ++r.skipped;
            r.log.push_back("copy failed: " + packKey);
            continue;
        }
        ++r.copied;
        if (c_.hooks.stopAfterCopy && c_.hooks.stopAfterCopy()) return Exec::Stopped;
        // S7.3: the copy is there and as long as the record says.
        auto check = store.getTail(trashKey, 1);
        if (!check.ok() && transient(check.status)) { r.status = check.status; return Exec::Failed; }
        if (!check.ok() || check.value.objectSize != p.bytes) { ++r.skipped; r.log.push_back("copy did not verify: " + packKey); continue; }
        ++r.verified;
        if (c_.hooks.stopAfterVerify && c_.hooks.stopAfterVerify()) return Exec::Stopped;
        // S7.4: still the same pack (not put again while it was copied).
        there = listOne(store, packKey, m);
        if (!there.ok()) { r.status = there.status; return Exec::Failed; }
        if (!there.value) { ++r.skipped; r.log.push_back("gone while copied: " + packKey); continue; }
        if (m != p.modified) { ++r.skipped; r.log.push_back("put again while copied: " + packKey); continue; }
        // S7.5: the one removal of a pack.
        Status rm = store.remove(packKey);
        if (!rm.ok()) { r.status = rm; return Exec::Failed; }
        ++r.removed;
        if (c_.hooks.stopAfterRemove && c_.hooks.stopAfterRemove()) return Exec::Stopped;
    }
    return Exec::Moved;
}

Cleaner::Exec Cleaner::execute(const ListedIntent &li, CleanerReport &r) {
    ObjectStore &store = *c_.store;
    for (int round = 0;; ++round) {
        // S5
        GatherOptions go;
        go.self = c_.self;
        go.localNow = localNow();
        go.listAfterWriteProven = c_.listAfterWriteProven;
        auto in = gatherPlanInput(store, c_.crypto, go);
        if (!in.ok()) { r.status = in.status; return Exec::Failed; }
        PlanResult pr = plan(in.value);
        if (const Refused *ref = std::get_if<Refused>(&pr)) {
            r.isRefused = true;
            r.refused = *ref;
            return Exec::Refused;
        }
        const Plan &p = std::get<Plan>(pr);
        if (p.effectiveDays > li.body.effectiveDays) {
            ++r.voided;
            r.log.push_back("void: the retention grew since " + intentKey(li.device, li.number));
            return Exec::Spent;
        }
        const std::vector<IntentPack> packs = intersectIntent(li.body, p);
        std::set<std::string> kept;
        for (const IntentPack &k : packs) kept.insert(packKeyOfName(k.name));
        for (const IntentPack &k : li.body.packs) {
            const std::string key = packKeyOfName(k.name);
            if (kept.count(key)) continue;
            for (const PlanPack &have : in.value.packs)
                if (have.key == key && have.modified == k.modified) { ++r.skipped; r.log.push_back("not in the new plan: " + key); break; }
        }
        bool changed = false;
        size_t movedBefore = r.removed;
        for (size_t at = 0; at < packs.size() && !changed; at += kCleanBatchPacks) {
            // S6: once per batch.
            bool failed = false;
            if (!lastLook(li, p, in.value, r, failed)) {
                if (failed) return Exec::Failed;
                changed = true;
                break;
            }
            const std::vector<IntentPack> batch(packs.begin() + std::ptrdiff_t(at), packs.begin() + std::ptrdiff_t(std::min(packs.size(), at + kCleanBatchPacks)));
            Exec e = movePacks(li, batch, r);
            if (e != Exec::Moved) return e;
        }
        if (!changed) return r.removed > movedBefore ? Exec::Moved : Exec::Spent;
        if (round + 1 >= kCleanReplans) return Exec::Changed;
    }
}

Cleaner::Exec Cleaner::writeIntents(CleanerReport &r) {
    ObjectStore &store = *c_.store;
    GatherOptions go;
    go.self = c_.self;
    go.localNow = localNow();
    go.listAfterWriteProven = c_.listAfterWriteProven;
    auto in = gatherPlanInput(store, c_.crypto, go);   // S1
    if (!in.ok()) { r.status = in.status; return Exec::Failed; }
    PlanResult pr = plan(in.value);
    if (const Refused *ref = std::get_if<Refused>(&pr)) {
        r.isRefused = true;
        r.refused = *ref;
        return Exec::Refused;
    }
    const Plan &p = std::get<Plan>(pr);
    if (p.packs.empty()) return Exec::Spent;
    if (c_.settleOwn && !c_.settleOwn()) {   // S2
        r.outcome = CleanerReport::Outcome::NotSettled;
        return Exec::Spent;
    }
    const std::vector<IntentBody> bodies = intentBodies(p, p.localNow);
    for (size_t i = 0; i < bodies.size(); ++i) {   // S3
        const uint64_t number = p.intentNumber + i;
        const Bytes bytes = encodeIntent(bodies[i], c_.self, number, c_.crypto);
        if (bytes.empty()) { r.status = Status::error(Status::BadArgument, "intent over the cap"); return Exec::Failed; }
        Status s = store.putIfAbsent(intentKey(c_.self, number), bytes);
        if (!s.ok()) { r.status = s; return Exec::Failed; }
        ++r.intentsWritten;
        if (c_.hooks.stopAfterIntent && c_.hooks.stopAfterIntent()) return Exec::Stopped;
    }
    return Exec::Moved;
}

void Cleaner::prune(const std::map<std::string, int64_t> &packsNow, const std::vector<ListedIntent> &own, CleanerReport &r) {
    ObjectStore &store = *c_.store;
    auto now = store.serviceTime();
    if (!now.ok() || own.empty()) return;
    auto pol = readPolicies(store, c_.crypto);
    if (!pol.ok() || pol.value.unreadable != 0) return;
    uint64_t longest = 0;
    for (const PolicyEntry &e : pol.value.entries) longest = std::max(longest, e.days);
    for (const ListedIntent &li : own) {
        if (!intentFinished(li.body, packsNow)) continue;
        const uint64_t days = std::max(longest, li.body.effectiveDays);
        if (days == kForeverDays) continue;
        const int64_t at = li.modified != kNoTime ? li.modified : li.body.serviceTime;
        if ((__int128)now.value - at <= (__int128)daysToSeconds(days) + kIntentKeepExtraSeconds) continue;
        Status s = store.remove(intentKey(li.device, li.number));   // the one removal of an intent
        if (s.ok()) ++r.pruned;
    }
}

CleanerReport Cleaner::run() {
    CleanerReport r;
    using O = CleanerReport::Outcome;
    auto failed = [&](const Status &s) { r.outcome = O::Failed; r.status = s; return r; };
    if (!c_.store) return failed(Status::error(Status::BadArgument, "no store"));
    ObjectStore &store = *c_.store;
    auto listed = listIntents(store, c_.crypto, std::string(), &cache_);
    if (!listed.ok()) return failed(listed.status);
    std::vector<ListedObject> packList;
    if (Status s = listTimedAll(store, kPackPrefix, packList); !s.ok()) return failed(s);
    std::map<std::string, int64_t> packsNow;
    for (const ListedObject &o : packList) packsNow[o.key] = o.modified;
    auto now = store.serviceTime();
    if (!now.ok()) return failed(now.status);

    std::vector<ListedIntent> own, unfinished;
    for (const ListedIntent &li : listed.value.intents) {
        if (!(li.device == c_.self)) continue;
        own.push_back(li);
        if (!intentFinished(li.body, packsNow)) unfinished.push_back(li);
    }
    std::sort(unfinished.begin(), unfinished.end(), [](const ListedIntent &a, const ListedIntent &b) { return a.number < b.number; });

    bool waiting = false;
    for (const ListedIntent &li : unfinished) {
        IntentRecord rec;
        rec.serviceAt = li.body.serviceTime;
        rec.localAt = li.body.localTime;
        rec.effectiveDays = li.body.effectiveDays;
        if (!waitPassed(rec, now.value, localNow())) { waiting = true; continue; }   // S4
        const Exec e = execute(li, r);
        switch (e) {
        case Exec::Spent: continue;   // nothing moved: the next intent, or a new plan
        case Exec::Moved: r.outcome = O::Executed; break;
        case Exec::Refused: r.outcome = O::Refused; return r;
        case Exec::Changed: r.outcome = O::Changed; break;
        case Exec::Stopped: r.outcome = O::Stopped; return r;
        case Exec::Failed: r.outcome = O::Failed; return r;
        }
        prune(packsNow, own, r);
        return r;
    }
    if (waiting) {
        r.outcome = O::Waiting;
        prune(packsNow, own, r);
        return r;
    }
    const Exec w = writeIntents(r);
    switch (w) {
    case Exec::Moved: r.outcome = O::IntentWritten; break;
    case Exec::Spent: if (r.outcome != O::NotSettled) r.outcome = O::Idle; break;
    case Exec::Refused: r.outcome = O::Refused; return r;
    case Exec::Stopped: r.outcome = O::Stopped; return r;
    case Exec::Failed: r.outcome = O::Failed; return r;
    case Exec::Changed: break;
    }
    prune(packsNow, own, r);
    return r;
}

}  // namespace jd
