#include "cleanplan.h"
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include "pack.h"
#include "servicetime.h"

namespace jd {

namespace {

struct IdHash {
    size_t operator()(const VersionId &v) const {
        size_t h = size_t(v.sequence) * 0x9E3779B97F4A7C15ull + v.index;
        for (uint8_t b : v.device) h = h * 1099511628211ull + b;
        return h;
    }
};
struct FpHash {
    size_t operator()(const Fingerprint &f) const {
        size_t h = 0;
        for (size_t i = 0; i < sizeof h; ++i) h = (h << 8) | f[i];
        return h;
    }
};

// The order of versions (docs/format.md, "Which references count"): lamport, device, sequence, index.
struct OrderKey {
    uint64_t lamport;
    DeviceId device;
    uint64_t sequence;
    uint32_t index;
    bool operator<(const OrderKey &o) const {
        if (lamport != o.lamport) return lamport < o.lamport;
        if (device != o.device) return device < o.device;
        if (sequence != o.sequence) return sequence < o.sequence;
        return index < o.index;
    }
};

struct Ver {
    const Change *change = nullptr;
    int64_t modified = kNoTime;     // of the journal object that holds it
    OrderKey key{};
    bool replaced = false;          // some counted version replaced it
    bool young = false;             // ... and at least one of those is not old
    bool held = false;
    bool live() const { return !replaced || young || held; }
};

bool bytesStampOk(const PlanDevice &d) {
    StampFacts f;
    f.highestKey = d.highestKey;
    f.newestReadable = d.newestReadable;
    f.newestVersion = d.newestVersion;
    f.stampSequence = d.stampSequence;
    f.retired = d.retired.has_value();
    return computerStamped(f);
}

struct Analysis {
    uint64_t effectiveDays = kForeverDays;
    uint64_t versionsOld = 0, versionsKept = 0;
    std::vector<const PlanPack *> candidates;
    uint64_t candidateBytes = 0, heldBytes = 0, waitingBytes = 0, totalBytes = 0;
    std::string unreadHold;   // the key of the first fresh hold that names a version this read did not see ("" none)
    std::unordered_set<Fingerprint, FpHash> live;   // every piece a live version names (holds included)
};

// Works out what is live and which packs hold none of it. It decides nothing about refusing.
Analysis analyze(const PlanInput &in) {
    Analysis a;
    a.effectiveDays = effectiveRetention(in.policies, in.serviceNow);
    const __int128 horizon = a.effectiveDays == kForeverDays ? (__int128)1 << 100
                                                              : (__int128)daysToSeconds(a.effectiveDays) + kCleanGraceSeconds;
    auto old = [&](int64_t modified) { return modified != kNoTime && (__int128)in.serviceNow - modified > horizon; };

    // Every put and delete (never a folder), with where it came from.
    std::vector<Ver> vers;
    std::unordered_map<VersionId, uint32_t, IdHash> byId;
    std::unordered_set<VersionId, IdHash> folderIds;   // read, and never a hold's business: a hold naming one is not "unread"

    for (const PlanDevice &d : in.devices)
        for (const PlanBatch &b : d.batches)
            for (size_t i = 0; i < b.batch.changes.size(); ++i) {
                const Change &c = b.batch.changes[i];
                if (c.kind == Change::Folder) { folderIds.insert(VersionId{d.id, b.batch.sequence, uint32_t(i)}); continue; }
                Ver v;
                v.change = &c;
                v.modified = b.modified;
                v.key = {b.batch.lamport, d.id, b.batch.sequence, uint32_t(i)};
                byId.emplace(VersionId{d.id, b.batch.sequence, uint32_t(i)}, uint32_t(vers.size()));
                vers.push_back(v);
            }
    // A reference counts when its target has been read and sorts before its owner; a replace must also be at the owner's path.
    auto reference = [&](const Ver &owner, const VersionId &target, bool mustSharePath) {
        auto it = byId.find(target);
        if (it == byId.end()) return;
        Ver &t = vers[it->second];
        if (!(t.key < owner.key)) return;
        if (mustSharePath && t.change->path != owner.change->path) return;
        t.replaced = true;
        if (!old(owner.modified)) t.young = true;
    };
    for (const Ver &o : vers) {
        if (!o.change->base.none()) reference(o, o.change->base, false);
        for (const VersionId &r : o.change->replaces) reference(o, r, true);
    }
    for (const PlanHold &h : in.holds) {
        const bool fresh = h.modified == kNoTime || (__int128)in.serviceNow - h.modified <= kHoldStaleSeconds;
        if (!fresh) continue;
        for (const VersionId &v : h.versions) {
            if (auto it = byId.find(v); it != byId.end()) vers[it->second].held = true;
            else if (!folderIds.count(v) && a.unreadHold.empty()) a.unreadHold = h.key;   // never dropped: plan() refuses with it
        }
    }
    std::unordered_set<Fingerprint, FpHash> &live = a.live;
    for (const Ver &v : vers) {
        if (v.live()) {
            ++a.versionsKept;
            if (v.change->kind == Change::Put)
                for (const RecipePiece &p : v.change->recipe.pieces) live.insert(p.fp);
        } else {
            ++a.versionsOld;
        }
    }
    // Packs: announced by a readable batch.
    std::unordered_set<std::string> announced;
    for (const PlanDevice &d : in.devices)
        for (const PlanBatch &b : d.batches)
            for (const Fingerprint &n : b.batch.packs) announced.insert(packKeyOfName(n));
    // The newest packs by LastModified (of equal times the larger key is newer).
    std::vector<const PlanPack *> byAge;
    byAge.reserve(in.packs.size());
    for (const PlanPack &p : in.packs) {
        byAge.push_back(&p);
        a.totalBytes += p.bytes;
    }
    const size_t keep = std::min(kNewestPacksKept, byAge.size());
    std::partial_sort(byAge.begin(), byAge.begin() + long(keep), byAge.end(), [](const PlanPack *x, const PlanPack *y) {
        if (x->modified != y->modified) return x->modified > y->modified;
        return x->key > y->key;
    });
    std::unordered_set<std::string> newest;
    for (size_t i = 0; i < keep; ++i) newest.insert(byAge[i]->key);
    for (const PlanPack &p : in.packs) {
        if (!p.indexReadable || p.pieces.empty()) continue;   // an unreadable index makes the PACK undeletable
        bool anyLive = false;
        for (const auto &pc : p.pieces)
            if (live.count(pc.first)) { anyLive = true; break; }
        if (anyLive) {
            for (const auto &pc : p.pieces)
                if (!live.count(pc.first)) a.heldBytes += pc.second;
            continue;
        }
        const bool plannable = announced.count(p.key) && !in.pendingPacks.count(p.key) && p.modified != kNoTime && !newest.count(p.key);
        if (plannable) {
            a.candidates.push_back(&p);
            a.candidateBytes += p.bytes;
        } else {
            a.waitingBytes += p.bytes;
        }
    }
    return a;
}

std::string nameOf(const PlanDevice &d) {
    if (!d.name.empty()) return d.name;
    return toHex(d.id).substr(0, 8);
}

// A computer whose records block the cleanup, as a refusal, or none. `structural` is set for every kind of trouble with a journal.
bool deviceTrouble(const PlanDevice &d, Refused &r) {
    auto about = [&](Why why, const char *what) {
        r.why = why;
        r.paused = why != Why::RetiredIsActive;
        r.hasDevice = true;
        r.device = d.id;
        r.computer = nameOf(d);
        r.since = d.unreadableSince;
        r.reason = what;
        r.canRetire = why == Why::DamagedBatch || why == Why::Gap;
        return true;
    };
    if (d.retired) {
        if (d.batches.size() > d.retired->lastGoodSequence)
            return about(Why::RetiredIsActive, "A computer that was marked as gone for good has written again, so cleanup waits.");
        // O4 accepts the loss of records that were already unreadable when it was marked. Records that WERE readable then and are not now
        // are a new loss: their heads are not known, so nothing is planned (not a pause the person can end: it is already marked).
        if (d.batches.size() < d.retired->lastGoodSequence) {
            about(Why::Unreadable, "Records of a computer that was marked as gone for good, which could be read then, cannot be read now, so cleanup waits.");
            r.paused = true;
            r.canRetire = false;
            return true;
        }
        return false;
    }
    if (d.unknownKey) return about(Why::UnknownKey, "The records of a computer use a key this drive does not have, so cleanup is paused.");
    if (d.damaged) return about(Why::DamagedBatch, "The records of a computer cannot be read, so cleanup is paused.");
    if (d.readError) return about(Why::Unreadable, "The records of a computer could not be read from the bucket, so cleanup waits.");
    if (d.highestKey > d.batches.size()) return about(Why::Gap, "The records of a computer have a gap, so cleanup is paused.");
    if (d.stampSequence && *d.stampSequence > d.highestKey) {
        about(Why::StampAhead, "A computer's own note says its records go further than the bucket's list shows, so cleanup waits.");
        r.paused = false;
        return true;
    }
    return false;
}

}  // namespace

const char *whyName(Why w) {
    switch (w) {
    case Why::DamagedBatch: return "DamagedBatch";
    case Why::Gap: return "Gap";
    case Why::UnknownKey: return "UnknownKey";
    case Why::Unreadable: return "Unreadable";
    case Why::RetiredIsActive: return "RetiredIsActive";
    case Why::PolicyUnreadable: return "PolicyUnreadable";
    case Why::GcUnreadable: return "GcUnreadable";
    case Why::TimeMissing: return "TimeMissing";
    case Why::TimeFarFromLocal: return "TimeFarFromLocal";
    case Why::TimeBeforeModified: return "TimeBeforeModified";
    case Why::TimeBeforeIntent: return "TimeBeforeIntent";
    case Why::NotStamped: return "NotStamped";
    case Why::StampAhead: return "StampAhead";
    case Why::RosterDamaged: return "RosterDamaged";
    case Why::ListNotProven: return "ListNotProven";
    case Why::ModifiedMissing: return "ModifiedMissing";
    case Why::HoldUnreadable: return "HoldUnreadable";
    case Why::HoldNamesUnread: return "HoldNamesUnread";
    case Why::OverTheCap: return "OverTheCap";
    }
    return "?";
}

PlanResult plan(const PlanInput &in) {
    auto refuse = [](Why why, std::string reason) {
        Refused r;
        r.why = why;
        r.reason = std::move(reason);
        return PlanResult(r);
    };
    // A computer whose records cannot be read pauses the drive whatever the clocks say: that is what the person can act on.
    for (const PlanDevice &d : in.devices) {
        Refused r;
        if (deviceTrouble(d, r)) return r;
    }
    // The service's clock next: nothing else is believed on a clock that is wrong.
    {
        int64_t newestIntent = kNoTime;
        for (const PlanIntent &i : in.intents)
            if (i.modified != kNoTime && i.modified > newestIntent) newestIntent = i.modified;
        ServiceClockGuard guard(newestIntent);
        for (const PlanPack &p : in.packs) guard.sawModified(p.modified);
        for (const PlanDevice &d : in.devices)
            for (const PlanBatch &b : d.batches) guard.sawModified(b.modified);
        for (const PolicyEntry &e : in.policies) guard.sawModified(e.modified);
        for (const PlanIntent &i : in.intents) guard.sawModified(i.modified);
        for (const PlanHold &h : in.holds) guard.sawModified(h.modified);
        Result<int64_t> service;
        if (in.serviceTimeKnown) service.value = in.serviceNow;
        else service.status = Status::error(Status::Unavailable, "no service time");
        const TimeVerdict v = guard.check(service, in.localNow);
        switch (v.refusal) {
        case TimeRefusal::None: break;
        case TimeRefusal::Missing: return refuse(Why::TimeMissing, v.reason);
        case TimeRefusal::FarFromLocal: return refuse(Why::TimeFarFromLocal, v.reason);
        case TimeRefusal::BeforeLastModified: return refuse(Why::TimeBeforeModified, v.reason);
        case TimeRefusal::BeforeRemembered: return refuse(Why::TimeBeforeIntent, v.reason);
        }
    }
    if (!in.damagedRoster.empty()) return refuse(Why::RosterDamaged, "A computer list entry is damaged: " + in.damagedRoster);
    if (!in.policiesReadable) return refuse(Why::PolicyUnreadable, "The drive's setting for how long to keep old versions cannot be read, so cleanup waits.");
    if (!in.gcReadable) return refuse(Why::GcUnreadable, "The cleanup notes in the bucket cannot be read, so cleanup waits.");
    if (!in.holdsReadable) return refuse(Why::HoldUnreadable, "A restore or export is in progress, so cleanup waits.");
    {
        Refused r;
        r.why = Why::NotStamped;
        for (const PlanDevice &d : in.devices)
            if (!bytesStampOk(d)) {
                r.devices.push_back(d.id);
                r.deviceNames.push_back(nameOf(d));
            }
        if (!r.devices.empty()) {
            r.hasDevice = true;   // the first of them, for the words and for "gone for good" (the same way out as a paused drive)
            size_t first = 0;   // another computer than this one, when there is one (this one cannot mark itself as gone)
            for (size_t i = 0; i < r.devices.size(); ++i)
                if (!(r.devices[i] == in.self)) { first = i; break; }
            r.device = r.devices[first];
            r.computer = r.deviceNames[first];
            r.canRetire = true;
            r.reason = "A computer on this drive has not yet been seen to run a JeffDrive that knows about cleanup, so cleanup waits.";
            return r;
        }
    }
    if (!in.listAfterWriteProven)
        return refuse(Why::ListNotProven, "This bucket has not been shown to list a file as soon as it is written, so cleanup is off for this drive.");
    for (const PlanPack &p : in.packs)
        if (p.modified == kNoTime) return refuse(Why::ModifiedMissing, "The bucket does not say when its files were written, so cleanup is off.");

    const Analysis a = analyze(in);
    if (!a.unreadHold.empty()) {
        // A fresh restore or export names a version this read did not see (the hold was read first, so the version is newer than the
        // journals): what it will read cannot be known, so nothing is planned. The hold is never dropped.
        Refused r;
        r.why = Why::HoldNamesUnread;
        r.holdKey = a.unreadHold;
        r.reason = "A restore or export is in progress that names something this check has not read, so cleanup waits.";
        return r;
    }
    if ((__int128)a.candidateBytes * 100 > (__int128)a.totalBytes * kSweepMaxPercent || a.candidateBytes > kSweepMaxBytes)
        return refuse(Why::OverTheCap, "More of the drive could be freed at once than one cleanup removes, so cleanup stops and shows it.");

    Plan p;
    p.serviceNow = in.serviceNow;
    p.localNow = in.localNow;
    p.effectiveDays = a.effectiveDays;
    p.freeBytes = a.candidateBytes;
    for (const PlanDevice &d : in.devices) p.lastBatch[d.id] = d.batches.size();
    p.intentNumber = 1;
    for (const PlanIntent &i : in.intents)
        if (i.device == in.self) p.intentNumber = std::max(p.intentNumber, i.number + 1);
    for (const PlanPack *k : a.candidates) p.packs.push_back({k->key, k->modified, k->bytes});
    std::sort(p.packs.begin(), p.packs.end(), [](const PlanPackProof &x, const PlanPackProof &y) { return x.key < y.key; });
    return p;
}

std::set<Fingerprint> livePieces(const PlanInput &in) {
    const Analysis a = analyze(in);
    return std::set<Fingerprint>(a.live.begin(), a.live.end());
}

Figures dryRun(const PlanInput &in) {
    Figures f;
    if (!in.policiesReadable || !in.damagedRoster.empty()) return f;
    for (const PlanDevice &d : in.devices) {
        Refused r;
        if (deviceTrouble(d, r)) return f;
    }
    const Analysis a = analyze(in);
    f.known = true;
    f.effectiveDays = a.effectiveDays;
    f.totalPackBytes = a.totalBytes;
    f.freeableBytes = a.candidateBytes;
    f.freeablePacks = a.candidates.size();
    f.heldBytes = a.heldBytes;
    f.waitingBytes = a.waitingBytes;
    f.versionsOld = a.versionsOld;
    f.versionsKept = a.versionsKept;
    return f;
}

bool waitPassed(const IntentRecord &intent, int64_t serviceNow, int64_t localNow) {
    return (__int128)serviceNow - intent.serviceAt >= kCleanWaitSeconds && (__int128)localNow - intent.localAt >= kCleanWaitSeconds;
}

std::vector<std::string> deletableAfterWait(const IntentRecord &intent, const Plan &fresh) {
    std::vector<std::string> out;
    if (!waitPassed(intent, fresh.serviceNow, fresh.localNow)) return out;
    if (fresh.lastBatch != intent.lastBatch) return out;   // a journal grew (or shrank, or a computer came or went) since the intent
    if (fresh.effectiveDays > intent.effectiveDays) return out;   // the retention grew: the intent is void
    for (const PlanPackProof &want : intent.packs)
        for (const PlanPackProof &have : fresh.packs)
            if (have.key == want.key && have.modified == want.modified) { out.push_back(want.key); break; }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace jd
