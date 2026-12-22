#include "cleaner.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <set>
#include <variant>
#include "cleanread.h"
#include "crypto.h"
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

// The numbers of this computer's intents that have a copy in trash/ ("trash/<hex>.<device>-<number>.<attempt>"): the cleaner moved at least one pack.
Result<std::set<uint64_t>> ownTrashNumbers(ObjectStore &store, const DeviceId &self) {
    Result<std::set<uint64_t>> r;
    const std::string pre = kTrashPrefix, hex = toHex(self);
    std::string cursor;
    for (;;) {
        auto l = store.list(pre, cursor, 1000);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) break;
        for (const std::string &k : l.value) {
            const size_t d1 = k.find('.', pre.size());
            if (d1 == std::string::npos) continue;
            const size_t d2 = k.find('.', d1 + 1);
            const std::string seg = k.substr(d1 + 1, d2 == std::string::npos ? std::string::npos : d2 - d1 - 1);
            if (seg.size() <= hex.size() + 1 || seg.size() > hex.size() + 1 + 18 || seg.compare(0, hex.size(), hex) != 0 || seg[hex.size()] != '-') continue;
            const std::string digits = seg.substr(hex.size() + 1);
            if (digits.find_first_not_of("0123456789") != std::string::npos) continue;
            r.value.insert(std::stoull(digits));
        }
        cursor = l.value.back();
    }
    return r;
}

uint64_t randomNonce() {
    uint64_t n = 0;
    do randomBytes(reinterpret_cast<uint8_t *>(&n), sizeof n);
    while (n == 0);
    return n;
}

// The one remover of an intent (the prune, and an intent that moved nothing).
Status removeIntent(ObjectStore &store, const std::string &intentKey) {
    return store.remove(intentKey);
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

std::vector<IntentPack> intersectIntent(const IntentBody &intent, const Plan &fresh, size_t *probes) {
    std::vector<IntentPack> out;
    if (fresh.effectiveDays > intent.effectiveDays) return out;   // the retention grew: the intent is void
    std::map<std::string, const PlanPackProof *> have;
    for (const PlanPackProof &h : fresh.packs) have.emplace(h.key, &h);
    for (const IntentPack &want : intent.packs) {
        if (probes) ++*probes;
        auto it = have.find(packKeyOfName(want.name));
        if (it != have.end() && it->second->modified == want.modified && it->second->bytes == want.bytes) out.push_back(want);
    }
    return out;
}

std::vector<std::string> intentPacksLeftOut(const IntentBody &intent, const std::vector<IntentPack> &kept, const std::map<std::string, int64_t> &inPacks, size_t *probes) {
    std::set<std::string> keep;
    for (const IntentPack &k : kept) keep.insert(packKeyOfName(k.name));
    std::vector<std::string> out;
    for (const IntentPack &k : intent.packs) {
        if (probes) ++*probes;
        const std::string key = packKeyOfName(k.name);
        if (keep.count(key)) continue;
        auto it = inPacks.find(key);
        if (it != inPacks.end() && it->second == k.modified) out.push_back(key);
    }
    return out;
}

bool policyTooYoung(const std::vector<PolicyEntry> &policies, int64_t serviceNow) {
    if (policies.empty()) return false;
    int64_t newest = INT64_MIN;
    for (const PolicyEntry &e : policies) newest = std::max(newest, e.when());
    return (__int128)serviceNow - newest < kPolicyWaitSeconds;
}

Result<bool> removeTrashCopy(ObjectStore &store, const std::string &trashKey, int64_t judgedModified) {
    if (trashKey.compare(0, 6, kTrashPrefix) != 0 || trashKey.size() <= 6 || trashKey.back() == '/') {   // never a pack, an intent, or a hold
        Result<bool> bad;
        bad.status = Status::error(Status::BadArgument, "not a key under trash/");
        return bad;
    }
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
    if (policyWait(pol.value.entries, now.value)) {   // S6 too: a policy written during the sweep
        r.log.push_back("last look: a policy is less than 24 hours old");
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
    lookNow_ = now.value;
    return holdsUnchanged(in, now.value, r, failed);
}

namespace {

// True when no hold is new or changed since `in` was gathered (a stale one is ignored, as plan() ignores it). `failed`: the listing failed (`status`).
bool holdsMatch(ObjectStore &store, const PlanInput &in, int64_t serviceNow, std::vector<std::string> &log, Status &status, bool &failed) {
    failed = false;
    std::vector<ListedObject> holds;
    if (Status s = listTimedAll(store, kHoldPrefix, holds); !s.ok()) { failed = true; status = s; return false; }
    std::map<std::string, int64_t> known;
    for (const PlanHold &h : in.holds) known[h.key] = h.modified;
    for (const ListedObject &o : holds) {
        if (!o.key.empty() && o.key.back() == '/') continue;
        if (o.modified != kNoTime && serviceNow - o.modified > kHoldStaleSeconds) continue;
        auto it = known.find(o.key);
        if (it == known.end() || it->second != o.modified) {
            log.push_back("last look: a new or changed hold " + o.key);
            return false;
        }
    }
    return true;
}

}  // namespace

bool Cleaner::holdsUnchanged(const PlanInput &in, int64_t serviceNow, CleanerReport &r, bool &failed) {
    failed = false;
    if (dropped("hold-recheck")) return true;
    return holdsMatch(*c_.store, in, serviceNow, r.log, r.status, failed);
}

Cleaner::Exec Cleaner::movePacks(const ListedIntent &li, const std::vector<IntentPack> &packs, const PlanInput &in, CleanerReport &r) {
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
        auto tail = store.getTail(packKey, kCleanVerifyTailBytes);
        if (tail.status.code == Status::NotFound) { ++r.skipped; continue; }
        if (!tail.ok()) { r.status = tail.status; return Exec::Failed; }
        if (tail.value.objectSize != p.bytes) { ++r.skipped; r.log.push_back("size changed: " + packKey); continue; }
        // S7.2: a trash key no one has written (per intent, per attempt, and a random nonce, so no two runs ever write one key).
        const bool noCopy = dropped("trash-copy");
        const std::string trashKey = trashKeyFor(packKey, intent, 1, randomNonce());
        Status cp = noCopy ? Status::good() : store.copy(packKey, trashKey);
        if (!cp.ok()) {
            if (transient(cp)) { r.status = cp; return Exec::Failed; }
            ++r.skipped;
            r.log.push_back("copy failed: " + packKey);
            continue;
        }
        ++r.copied;
        if (c_.hooks.stopAfterCopy && c_.hooks.stopAfterCopy()) return Exec::Stopped;
        // S7.3: the copy is there, as long as the record says, and ends in the same bytes (the trailer and the index) as the pack.
        auto check = noCopy ? tail : store.getTail(trashKey, kCleanVerifyTailBytes);
        if (!check.ok() && transient(check.status)) { r.status = check.status; return Exec::Failed; }
        if (!check.ok() || check.value.objectSize != p.bytes || check.value.bytes != tail.value.bytes) { ++r.skipped; r.log.push_back("copy did not verify: " + packKey); continue; }
        ++r.verified;
        if (c_.hooks.stopAfterVerify && c_.hooks.stopAfterVerify()) return Exec::Stopped;
        // S7.4: still the same pack (not put again while it was copied).
        there = listOne(store, packKey, m);
        if (!there.ok()) { r.status = there.status; return Exec::Failed; }
        if (!there.value) { ++r.skipped; r.log.push_back("gone while copied: " + packKey); continue; }
        if (m != p.modified) { ++r.skipped; r.log.push_back("put again while copied: " + packKey); continue; }
        if (c_.hooks.stopAfterRecheck && c_.hooks.stopAfterRecheck()) return Exec::Stopped;
        // A last look at the holds before EACH removal (one LIST): a restore that began while this batch ran is seen here.
        bool failed = false;
        if (!holdsUnchanged(in, lookNow_, r, failed)) return failed ? Exec::Failed : Exec::Changed;
        // S7.5: the one removal of a pack.
        Status rm = store.remove(packKey);
        if (!rm.ok()) { r.status = rm; return Exec::Failed; }
        ++r.removed;
        if (c_.hooks.stopAfterRemove && c_.hooks.stopAfterRemove()) return Exec::Stopped;
    }
    return Exec::Moved;
}

Cleaner::Exec Cleaner::emptyIntersection(const ListedIntent &li, CleanerReport &r) {
    auto own = ownTrashNumbers(*c_.store, c_.self);
    if (!own.ok()) { r.status = own.status; return Exec::Failed; }
    const std::string key = intentKey(li.device, li.number);
    if (own.value.count(li.number) == 0) {
        // It never moved a pack, so unblocking its names is safe.
        Status s = removeIntent(*c_.store, key);
        if (!s.ok()) { r.status = s; return Exec::Failed; }
        ++r.intentsDropped;
        droppedNow_.insert(key);
        r.log.push_back("nothing of " + key + " is deletable any more and none of it was moved: removed");
    } else {
        finishedNow_.insert(key);   // partly moved: what is left is out of the plan, so it is finished; it is pruned at the normal age
        r.log.push_back("nothing left of " + key + " is deletable: finished");
    }
    return Exec::Spent;
}

Cleaner::Exec Cleaner::execute(const ListedIntent &li, CleanerReport &r) {
    ObjectStore &store = *c_.store;
    const size_t movedAtStart = r.removed;
    auto nothingMore = [&] { return r.removed > movedAtStart ? Exec::Moved : emptyIntersection(li, r); };
    for (int round = 0;; ++round) {
        // S5
        GatherOptions go;
        go.self = c_.self;
        go.localNow = localNow();
        go.listAfterWriteProven = c_.listAfterWriteProven;
        go.packCache = c_.packCache;
        go.stop = c_.stop;
        go.holdsAfterJournals = dropped("hold-order");
    go.afterJournals = c_.hooks.afterJournals;
        auto in = gatherPlanInput(store, c_.crypto, go);
        if (!in.ok()) { r.status = in.status; return Exec::Failed; }
        PlanResult pr = plan(in.value);
        if (const Refused *ref = std::get_if<Refused>(&pr)) {
            r.isRefused = true;
            r.refused = *ref;
            return Exec::Refused;
        }
        const Plan &p = std::get<Plan>(pr);
        if (policyWait(in.value.policies, in.value.serviceNow)) {   // S5
            r.log.push_back("a policy is less than 24 hours old: nothing is removed yet");
            return Exec::PolicyWait;
        }
        if (p.effectiveDays > li.body.effectiveDays) {
            ++r.voided;
            r.log.push_back("void: the retention grew since " + intentKey(li.device, li.number));
            return nothingMore();
        }
        const std::vector<IntentPack> packs = intersectIntent(li.body, p);
        std::map<std::string, int64_t> inPacks;
        for (const PlanPack &have : in.value.packs) inPacks[have.key] = have.modified;
        for (const std::string &key : intentPacksLeftOut(li.body, packs, inPacks)) { ++r.skipped; r.log.push_back("not in the new plan: " + key); }
        if (packs.empty()) return nothingMore();
        bool changed = false;
        for (size_t at = 0; at < packs.size() && !changed; at += kCleanBatchPacks) {
            // S6: once per batch.
            bool failed = false;
            if (!lastLook(li, p, in.value, r, failed)) {
                if (failed) return Exec::Failed;
                changed = true;
                break;
            }
            if (c_.hooks.stopAfterLook && c_.hooks.stopAfterLook()) return Exec::Stopped;
            const std::vector<IntentPack> batch(packs.begin() + std::ptrdiff_t(at), packs.begin() + std::ptrdiff_t(std::min(packs.size(), at + kCleanBatchPacks)));
            Exec e = movePacks(li, batch, in.value, r);
            if (e == Exec::Changed) { changed = true; break; }
            if (e != Exec::Moved) return e;
        }
        if (!changed) return r.removed > movedAtStart ? Exec::Moved : Exec::Spent;
        if (round + 1 >= kCleanReplans) return Exec::Changed;
    }
}

Cleaner::Exec Cleaner::writeIntents(CleanerReport &r) {
    ObjectStore &store = *c_.store;
    GatherOptions go;
    go.self = c_.self;
    go.localNow = localNow();
    go.listAfterWriteProven = c_.listAfterWriteProven;
    go.packCache = c_.packCache;
    go.stop = c_.stop;
    go.holdsAfterJournals = dropped("hold-order");
    go.afterJournals = c_.hooks.afterJournals;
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
    if (policyWait(in.value.policies, in.value.serviceNow)) {   // S1: after plan(), so the figures of the dry run stay
        r.log.push_back("a policy is less than 24 hours old: no intent yet");
        r.outcome = CleanerReport::Outcome::PolicyWait;
        return Exec::Spent;
    }
    if (!c_.settleOwn || !c_.settleOwn()) {   // S2: no answer is "not settled"
        r.outcome = CleanerReport::Outcome::NotSettled;
        return Exec::Spent;
    }
    // A number is never used twice: past this computer's intents in the bucket (plan.intentNumber - 1), its copies in trash/ (an intent that
    // was removed or pruned leaves them), the counter kept on this computer, and what this object used.
    uint64_t top = std::max<uint64_t>(p.intentNumber, 1) - 1;
    auto trash = ownTrashNumbers(store, c_.self);
    if (!trash.ok()) { r.status = trash.status; return Exec::Failed; }
    if (!trash.value.empty()) top = std::max(top, *trash.value.rbegin());
    if (c_.readIntentCounter) top = std::max(top, c_.readIntentCounter());
    top = std::max(top, lastNumber_);
    std::vector<IntentBody> bodies = intentBodies(p, p.localNow, c_.maxPacksPerIntent);
    for (size_t i = 0; i < bodies.size(); ++i) {   // S3
        const uint64_t number = top + 1 + i;
        if (c_.writeIntentCounter && !c_.writeIntentCounter(number)) { r.status = Status::error(Status::IoError, "the intent counter cannot be written"); return Exec::Failed; }
        bodies[i].localTime = localNow();   // the wait counts from the put, not from the gather
        const Bytes bytes = encodeIntent(bodies[i], c_.self, number, c_.crypto);
        if (bytes.empty()) { r.status = Status::error(Status::BadArgument, "intent over the cap"); return Exec::Failed; }
        lastNumber_ = std::max(lastNumber_, number);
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
        const std::string key = intentKey(li.device, li.number);
        if (droppedNow_.count(key)) continue;
        if (!intentFinished(li.body, packsNow) && !finishedNow_.count(key)) continue;
        const uint64_t days = std::max(longest, li.body.effectiveDays);
        if (days == kForeverDays) continue;
        const int64_t at = li.modified != kNoTime ? li.modified : li.body.serviceTime;
        if ((__int128)now.value - at <= (__int128)daysToSeconds(days) + kIntentKeepExtraSeconds) continue;
        Status s = removeIntent(store, key);
        if (s.ok()) ++r.pruned;
    }
}

CleanerReport Cleaner::run() {
    CleanerReport r;
    using O = CleanerReport::Outcome;
    finishedNow_.clear();
    droppedNow_.clear();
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
        // S4: seven days on the service's clock from the moment the service stored the intent, and on this computer's clock from the moment
        // this computer put it (not from the gather before it). No LastModified: not waited.
        if (li.modified == kNoTime) { waiting = true; continue; }
        IntentRecord rec;
        rec.serviceAt = std::max(li.modified, li.body.serviceTime);
        rec.localAt = li.body.localTime;
        rec.effectiveDays = li.body.effectiveDays;
        if (!waitPassed(rec, now.value, localNow())) { waiting = true; continue; }
        const Exec e = execute(li, r);
        switch (e) {
        case Exec::Spent: {
            const std::string key = intentKey(li.device, li.number);
            if (finishedNow_.count(key) || droppedNow_.count(key)) continue;   // nothing of it is worth moving: the next intent, or a new plan
            // It could move nothing (every pack skipped) but is still deletable: no new intent while it is, the next run tries it again.
            r.log.push_back("moved nothing: " + key + " is tried again on the next run, no new intent");
            prune(packsNow, own, r);
            return r;
        }
        case Exec::Moved: r.outcome = O::Executed; break;
        case Exec::Refused: r.outcome = O::Refused; return r;
        case Exec::Changed: r.outcome = O::Changed; break;
        case Exec::Stopped: r.outcome = O::Stopped; return r;
        case Exec::Failed: r.outcome = O::Failed; return r;
        case Exec::PolicyWait: r.outcome = O::PolicyWait; return r;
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
    case Exec::Spent: if (r.outcome != O::NotSettled && r.outcome != O::PolicyWait) r.outcome = O::Idle; break;
    case Exec::Refused: r.outcome = O::Refused; return r;
    case Exec::Stopped: r.outcome = O::Stopped; return r;
    case Exec::Failed: r.outcome = O::Failed; return r;
    case Exec::Changed: case Exec::PolicyWait: break;
    }
    prune(packsNow, own, r);
    return r;
}

// ---- The trash sweep ----

std::string intentKeyOfTrashKey(const std::string &trashKey) {
    const std::string pre = kTrashPrefix;
    if (trashKey.compare(0, pre.size(), pre) != 0) return std::string();
    const size_t d1 = trashKey.find('.', pre.size());
    if (d1 == std::string::npos) return std::string();
    const size_t d2 = trashKey.find('.', d1 + 1);
    const std::string key = std::string(kIntentPrefix) + trashKey.substr(d1 + 1, d2 == std::string::npos ? std::string::npos : d2 - d1 - 1);
    DeviceId d{};
    uint64_t n = 0;
    return parseIntentKey(key, d, n) ? key : std::string();
}

namespace {

const char kSeenHeader[] = "jeffdrive trash-seen 1";

// The second line names the computer that wrote the file: a file copied or restored from another computer's profile says nothing about
// when THIS computer first saw a key, so it counts as empty.
std::map<std::string, int64_t> readSeenFile(const std::string &path, const DeviceId &self) {
    std::map<std::string, int64_t> out;
    std::ifstream in(path);
    std::string line;
    if (!in || !std::getline(in, line) || line != kSeenHeader) return out;
    if (!std::getline(in, line) || line != "computer " + toHex(self)) return out;
    while (std::getline(in, line)) {
        const size_t sp = line.find(' ');
        if (sp == std::string::npos || sp == 0) continue;
        const std::string num = line.substr(0, sp);
        if (num.find_first_not_of("0123456789") != std::string::npos || num.size() > 18) continue;
        const std::string key = line.substr(sp + 1);
        if (key.compare(0, 6, kTrashPrefix) == 0) out[key] = std::stoll(num);
    }
    return out;
}

bool writeSeenFile(const std::string &path, const DeviceId &self, const std::map<std::string, int64_t> &seen) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dest(path);
    if (dest.has_parent_path()) fs::create_directories(dest.parent_path(), ec);
    const fs::path tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << kSeenHeader << "\n" << "computer " << toHex(self) << "\n";
        for (const auto &kv : seen) out << kv.second << ' ' << kv.first << "\n";
        if (!out) return false;
    }
    fs::rename(tmp, dest, ec);
    return !ec;
}

}  // namespace

SweepReport Sweeper::run() {
    SweepReport r;
    using O = SweepReport::Outcome;
    auto failed = [&](const Status &s) { r.outcome = O::Failed; r.status = s; return r; };
    if (!c_.store) return failed(Status::error(Status::BadArgument, "no store"));
    ObjectStore &store = *c_.store;
    std::vector<ListedObject> trash;
    if (Status s = listTimedAll(store, kTrashPrefix, trash); !s.ok()) return failed(s);
    trash.erase(std::remove_if(trash.begin(), trash.end(), [](const ListedObject &o) { return o.key.empty() || o.key.back() == '/'; }), trash.end());
    if (trash.empty()) {
        if (c_.seenPath.empty()) seenMemory_.clear();
        else if (!readSeenFile(c_.seenPath, c_.self).empty()) writeSeenFile(c_.seenPath, c_.self, {});   // nothing to remember
        return r;
    }
    r.outcome = O::Done;
    r.seen = trash.size();
    auto svc = store.serviceTime();
    if (!svc.ok()) return failed(svc.status);
    const int64_t localNow = c_.localClock ? c_.localClock() : 0;

    // First seen, on this computer's own clock: a key this computer has not seen is new now; a key that is gone is forgotten.
    std::map<std::string, int64_t> seen = c_.seenPath.empty() ? seenMemory_ : readSeenFile(c_.seenPath, c_.self);
    std::map<std::string, int64_t> now;
    for (const ListedObject &o : trash) {
        auto it = seen.find(o.key);
        now[o.key] = it == seen.end() ? localNow : it->second;
    }
    if (now != seen) {
        if (c_.seenPath.empty()) seenMemory_ = now;
        else if (!writeSeenFile(c_.seenPath, c_.self, now)) r.log.push_back("state/trash-seen cannot be written: new keys wait again next time");
    }

    // Both clocks.
    std::vector<const ListedObject *> old;
    for (const ListedObject &o : trash) {
        const bool service = o.modified != kNoTime && (__int128)svc.value - o.modified >= kTrashKeepSeconds;
        const bool local = (__int128)localNow - now[o.key] >= kTrashKeepSeconds;
        if (service && local) old.push_back(&o);
        else ++r.young;
    }
    if (old.empty()) return r;

    // Never a copy whose intent is not finished: a partly moved intent would look never-moved and be removed at once. An intent that cannot
    // be read could be any of them: nothing is swept then.
    auto intents = listIntents(store, c_.crypto, std::string(), nullptr);
    if (!intents.ok()) return failed(intents.status);
    if (intents.value.unreadable != 0) {
        r.unfinished += old.size();
        r.log.push_back("an intent cannot be read: nothing is swept");
        return r;
    }
    std::vector<ListedObject> packList;
    if (Status s = listTimedAll(store, kPackPrefix, packList); !s.ok()) return failed(s);
    std::map<std::string, int64_t> packsNow;
    for (const ListedObject &o : packList) packsNow[o.key] = o.modified;
    std::map<std::string, bool> finished;   // by intent key
    for (const ListedIntent &li : intents.value.intents) finished[intentKey(li.device, li.number)] = intentFinished(li.body, packsNow);
    std::vector<const ListedObject *> cand;
    for (const ListedObject *o : old) {
        const std::string ik = intentKeyOfTrashKey(o->key);
        auto it = ik.empty() ? finished.end() : finished.find(ik);   // no intent (or a pruned one, which was finished): nothing holds it
        if (it != finished.end() && !it->second) { ++r.unfinished; r.log.push_back("its intent is not finished: " + o->key); continue; }
        cand.push_back(o);
    }
    if (cand.empty()) return r;

    // A fresh gather, holds included: the live pieces, and which of them a readable pack in packs/ holds.
    GatherOptions go;
    go.self = c_.self;
    go.localNow = localNow;
    go.listAfterWriteProven = c_.listAfterWriteProven;
    go.packCache = c_.packCache;
    go.stop = c_.stop;
    auto in = gatherPlanInput(store, c_.crypto, go);
    if (!in.ok()) return failed(in.status);
    PlanResult pr = plan(in.value);
    if (const Refused *ref = std::get_if<Refused>(&pr)) {
        r.isRefused = true;
        r.refused = *ref;
        r.outcome = O::Refused;
        r.kept += cand.size();
        return r;
    }
    const std::set<Fingerprint> live = livePieces(in.value);
    // Where each live piece is in packs/ by its index; whether the bytes are there is found by reading the piece (readPiece checks the fingerprint).
    std::map<Fingerprint, std::vector<const std::string *>> holders;
    std::map<std::string, const PlanPack *> inPack;
    for (const PlanPack &p : in.value.packs) {
        inPack[p.key] = &p;
        if (!p.indexReadable) continue;
        for (const auto &pc : p.pieces)
            if (live.count(pc.first)) holders[pc.first].push_back(&p.key);
    }
    std::map<std::string, std::vector<PackEntry>> indexes;   // of packs/ packs asked for
    // Bytes read at `where` that hash to the piece: Ok true; NotFound or Corrupt: false; anything else stops the sweep (`failedStatus`).
    Status failedStatus;
    bool stop = false;
    auto reads = [&](const std::string &key, const PackEntry &e) {
        PieceLocation at;
        at.packKey = key;
        at.offset = e.offset;
        at.length = e.length;
        Result<Bytes> got = readPiece(store, at, e.fp, c_.crypto);
        if (got.ok()) return true;
        if (got.status.code != Status::NotFound && got.status.code != Status::Corrupt) { stop = true; failedStatus = got.status; }
        return false;
    };
    // A live piece that a pack in packs/ holds and that reads.
    auto verifiedInPacks = [&](const Fingerprint &fp) {
        auto h = holders.find(fp);
        if (h == holders.end()) return false;
        for (const std::string *key : h->second) {
            auto ix = indexes.find(*key);
            if (ix == indexes.end()) {
                auto idx = readPackIndex(store, *key, c_.crypto);
                if (!idx.ok()) {
                    if (idx.status.code != Status::NotFound && idx.status.code != Status::Corrupt) { stop = true; failedStatus = idx.status; return false; }
                    idx.value.clear();
                }
                ix = indexes.emplace(*key, std::move(idx.value)).first;
            }
            for (const PackEntry &e : ix->second)
                if (e.fp == fp) {
                    if (reads(*key, e)) return true;
                    if (stop) return false;
                }
        }
        return false;
    };
    std::map<std::string, std::vector<const ListedObject *>> byPack;
    for (const ListedObject &o : trash) byPack[packKeyOfTrashKey(o.key)].push_back(&o);
    std::set<std::string> never;   // the packs this sweep restored or could not judge: none of their copies is swept
    std::set<std::string> judged;
    for (const ListedObject *o : cand) {
        const std::string packKey = packKeyOfTrashKey(o->key);
        if (never.count(packKey) || !judged.insert(packKey).second) continue;
        auto there = inPack.find(packKey);
        const bool readableThere = there != inPack.end() && there->second->indexReadable;
        // What did the pack hold? Its packs/ index says when it reads; else the index of any of its copies (all are copies of one pack).
        std::vector<PackEntry> entries;
        std::vector<Fingerprint> liveHere;
        if (readableThere) {
            for (const auto &pc : there->second->pieces)
                if (live.count(pc.first)) liveHere.push_back(pc.first);
        } else {
            bool got = false;
            for (const ListedObject *c : byPack[packKey]) {
                auto idx = readPackIndex(store, c->key, c_.crypto);
                if (idx.ok()) { entries = std::move(idx.value); got = true; break; }
                if (!(idx.status.code == Status::NotFound || idx.status.code == Status::Corrupt)) return failed(idx.status);
            }
            if (!got) {
                never.insert(packKey);
                r.log.push_back("no copy of " + packKey + " has an index that reads: kept");
                continue;
            }
            for (const PackEntry &e : entries)
                if (live.count(e.fp)) liveHere.push_back(e.fp);
        }
        // Spare only if every live piece it holds is verified in packs/ (the bytes read and hash to the name), not by an index alone.
        std::vector<Fingerprint> lacking;
        for (const Fingerprint &fp : liveHere) {
            if (verifiedInPacks(fp)) continue;
            if (stop) return failed(failedStatus);
            lacking.push_back(fp);
        }
        if (lacking.empty() || (c_.dropRule && c_.dropRule("liveness"))) continue;
        never.insert(packKey);
        if (there != inPack.end()) {   // something is at packs/x that cannot be read in full: it is not written over
            r.log.push_back(packKey + " holds a live piece, but what is at packs/x cannot be read: left alone, copies kept");
            continue;
        }
        // The restore source: a copy whose live pieces without another copy all read (verified before the copy is made).
        std::string source;
        for (const ListedObject *c : byPack[packKey]) {
            auto idx = readPackIndex(store, c->key, c_.crypto);
            if (!idx.ok()) {
                if (idx.status.code == Status::NotFound || idx.status.code == Status::Corrupt) continue;
                return failed(idx.status);
            }
            bool intact = true;
            for (const Fingerprint &fp : lacking) {
                const PackEntry *hit = nullptr;
                for (const PackEntry &e : idx.value)
                    if (e.fp == fp) { hit = &e; break; }
                if (!hit || !reads(c->key, *hit)) { intact = false; break; }
            }
            if (stop) return failed(failedStatus);
            if (intact) { source = c->key; break; }
        }
        if (source.empty()) {
            r.log.push_back("no copy of " + packKey + " has its live pieces intact: kept");
            continue;
        }
        Status cp = store.copy(source, packKey);   // restore-before-empty
        if (!cp.ok()) {
            if (transient(cp)) return failed(cp);
            r.log.push_back("restoring " + packKey + " failed: copies kept");
            continue;
        }
        ++r.restored;
        r.log.push_back("restored " + packKey + " from " + source + ": it holds a live piece with no readable copy in packs/");
    }
    bool holdsChanged = false;
    for (const ListedObject *o : cand) {
        if (never.count(packKeyOfTrashKey(o->key))) { ++r.kept; continue; }
        if (holdsChanged) { ++r.kept; continue; }
        if (c_.stop && c_.stop()) { r.stopped = true; return r; }
        // A hold written since the gather could make a piece of this copy live: the holds are listed again before each removal.
        auto at = store.serviceTime();
        if (!at.ok()) return failed(at.status);
        bool listFailed = false;
        if (!holdsMatch(store, in.value, at.value, r.log, r.status, listFailed)) {
            if (listFailed) { r.outcome = O::Failed; return r; }
            holdsChanged = true;
            ++r.kept;
            continue;
        }
        if (c_.beforeRemove) c_.beforeRemove(o->key);
        auto gone = removeTrashCopy(store, o->key, o->modified);   // lists the key again and compares its LastModified
        if (!gone.ok()) return failed(gone.status);
        if (gone.value) ++r.removed;
        else { ++r.kept; r.log.push_back("changed or already gone: " + o->key); }
    }
    return r;
}

}  // namespace jd
