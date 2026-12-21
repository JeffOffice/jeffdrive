#include "cleanread.h"
#include <algorithm>
#include <map>
#include "hold.h"
#include "pack.h"
#include "roster.h"

namespace jd {

namespace {

// Every key under `prefix` with its LastModified, paged.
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

// The bucket did not answer (the call is retried later); anything else that is an error is an answer: the object cannot be read.
bool answered(const Status &s) { return s.code != Status::Unavailable && s.code != Status::IoError && s.code != Status::Paused; }

}  // namespace

bool parseIntentKey(const std::string &key, DeviceId &device, uint64_t &number) {
    const std::string p = kIntentPrefix;
    if (key.compare(0, p.size(), p) != 0) return false;
    const std::string rest = key.substr(p.size());
    if (rest.size() < 34 || rest[32] != '-') return false;
    DeviceId d;
    if (!deviceFromHex(rest.substr(0, 32), d) || toHex(d) != rest.substr(0, 32)) return false;
    const std::string digits = rest.substr(33);
    if (digits.empty() || digits.size() > 18 || digits.find_first_not_of("0123456789") != std::string::npos) return false;
    const uint64_t n = std::stoull(digits);
    if (n == 0) return false;
    device = d;
    number = n;
    return true;
}

Result<PlanInput> gatherPlanInput(ObjectStore &store, const DriveCrypto *crypto, const GatherOptions &options) {
    Result<PlanInput> r;
    PlanInput &in = r.value;
    in.self = options.self;
    in.localNow = options.localNow;
    in.listAfterWriteProven = options.listAfterWriteProven;
    auto now = store.serviceTime();
    in.serviceTimeKnown = now.ok();
    in.serviceNow = now.ok() ? now.value : 0;

    // ---- gc/hold/: BEFORE the journals. A restore or export writes its hold after it has read the versions it names, so every version
    // a hold names is in the journals read below; a hold read after them could name one they do not show (plan() then refuses).
    {
        std::vector<ListedObject> keys;
        Status s = listTimedAll(store, kHoldPrefix, keys);
        if (!s.ok()) {
            if (!answered(s)) { r.status = s; return r; }
            in.gcReadable = false;
        }
        for (const ListedObject &o : keys) {
            if (!o.key.empty() && o.key.back() == '/') continue;
            // A hold not renewed for 24 hours of service time is stale and ignored. A fresh one is read: the versions it names are live. One
            // that cannot be read (damaged, sealed with another key, a key of no hold's shape) may name anything, so it stops the plan.
            const bool fresh = o.modified == kNoTime || !now.ok() || now.value - o.modified <= kHoldStaleSeconds;
            if (!fresh) continue;
            PlanHold h;
            h.key = o.key;
            h.modified = o.modified;
            DeviceId who;
            uint64_t number = 0;
            if (!parseHoldKey(o.key, who, number)) { in.holdsReadable = false; continue; }
            auto got = store.getRange(o.key, 0, kMaxHoldBytes + 1);
            if (got.status.code == Status::NotFound) continue;   // listed, and removed since: its restore or export is over
            if (!got.ok()) {
                if (!answered(got.status)) { r.status = got.status; return r; }
                in.holdsReadable = false;
                continue;
            }
            if (got.value.size() > kMaxHoldBytes) { in.holdsReadable = false; continue; }
            auto body = decodeHold(got.value, who, number, crypto);
            if (!body.ok()) { in.holdsReadable = false; continue; }
            h.versions = std::move(body.value.versions);
            in.holds.push_back(std::move(h));
        }
    }

    // ---- the computers
    JournalReader reader(store, crypto);
    auto journals = reader.devices();
    if (!journals.ok()) { r.status = journals.status; return r; }
    auto side = readSideRecords(store, crypto);
    if (!side.ok() && side.status.code == Status::Corrupt && side.status.message.compare(0, 7, "roster/") == 0) {   // (its message is the entry's key)
        // A roster entry that cannot be read: not a failure to look but a finding, and the plan refuses with it (docs/format.md).
        in.damagedRoster = side.status.message;
        side = Result<SideRecords>();
    }
    if (!side.ok()) { r.status = side.status; return r; }
    std::set<DeviceId> all(journals.value.begin(), journals.value.end());
    all.insert(side.value.roster.begin(), side.value.roster.end());
    for (const auto &kv : side.value.stamps) all.insert(kv.first);
    for (const auto &kv : side.value.retired) all.insert(kv.first);
    for (const DeviceId &id : all) {
        PlanDevice d;
        d.id = id;
        d.inRoster = side.value.roster.count(id) != 0;
        if (auto s = side.value.stamps.find(id); s != side.value.stamps.end()) d.stampSequence = s->second;
        if (auto t = side.value.retired.find(id); t != side.value.retired.end()) d.retired = t->second;
        std::vector<ListedObject> keys;
        if (Status s = listTimedAll(store, journalPrefix(id), keys); !s.ok()) { r.status = s; return r; }
        std::map<uint64_t, int64_t> modified;
        for (const ListedObject &o : keys) {
            DeviceId kd;
            uint64_t seq;
            if (parseJournalKey(o.key, kd, seq) && kd == id) {
                modified[seq] = o.modified;
                d.highestKey = std::max(d.highestKey, seq);
            }
        }
        if (d.highestKey == 0 && !d.inRoster && !d.stampSequence && !d.retired) continue;   // a folder with no batch in it, and nobody names it
        if (d.highestKey > 0) {
            std::string damagedKey;
            auto got = reader.readAfter(id, 0, SIZE_MAX, &damagedKey);
            if (!got.ok() && got.status.code != Status::Corrupt) {
                if (!answered(got.status)) { r.status = got.status; return r; }
                d.readError = true;
            }
            for (Batch &b : got.value) {
                PlanBatch pb;
                pb.modified = modified.count(b.sequence) ? modified[b.sequence] : kNoTime;
                pb.batch = std::move(b);
                d.batches.push_back(std::move(pb));
            }
            if (!got.ok() && got.status.code == Status::Corrupt) {
                d.damaged = true;
                d.unknownKey = isUnknownKeyBatch(got.status);
                const uint64_t badSeq = d.batches.size() + 1;
                auto at = modified.find(badSeq);
                d.unreadableSince = at != modified.end() ? at->second : kNoTime;
            }
            if (!d.batches.empty()) d.name = d.batches.back().batch.deviceName;
            if (d.highestKey == d.batches.size()) {
                d.newestReadable = true;
                d.newestVersion = d.batches.back().batch.version;
            } else {
                // The newest is asked for by its own key (as the stamp check does), whatever lies below it.
                auto newest = reader.readAfter(id, d.highestKey - 1, 1);
                if (newest.ok() && newest.value.size() == 1) {
                    d.newestReadable = true;
                    d.newestVersion = newest.value[0].version;
                } else if (!newest.ok() && newest.status.code != Status::Corrupt) {
                    if (!answered(newest.status)) { r.status = newest.status; return r; }
                    d.readError = true;
                }
            }
        }
        in.devices.push_back(std::move(d));
    }

    // ---- the policies
    auto pol = readPolicies(store, crypto);
    in.policiesReadable = pol.ok() && pol.value.unreadable == 0;
    if (pol.ok()) in.policies = pol.value.entries;
    else if (!answered(pol.status)) { r.status = pol.status; return r; }

    // ---- gc/: intents and holds
    {
        std::vector<ListedObject> keys;
        Status s = listTimedAll(store, kIntentPrefix, keys);
        if (!s.ok()) {
            if (!answered(s)) { r.status = s; return r; }
            in.gcReadable = false;
        }
        for (const ListedObject &o : keys) {
            if (!o.key.empty() && o.key.back() == '/') continue;   // a folder placeholder some services make
            PlanIntent i;
            if (!parseIntentKey(o.key, i.device, i.number)) { in.gcReadable = false; continue; }
            i.modified = o.modified;
            in.intents.push_back(i);
        }
    }

    // ---- the packs
    {
        std::vector<ListedObject> keys;
        if (Status s = listTimedAll(store, kPackPrefix, keys); !s.ok()) { r.status = s; return r; }
        for (const ListedObject &o : keys) {
            Fingerprint name;
            if (!packNameOfKey(o.key, name)) continue;
            PlanPack p;
            p.key = o.key;
            p.modified = o.modified;
            auto tail = store.getTail(o.key, kPackTrailerSize);
            if (tail.status.code == Status::NotFound) continue;   // listed, and gone before it was read
            if (!tail.ok()) {
                if (tail.status.code != Status::Corrupt) { r.status = tail.status; return r; }
                in.packs.push_back(std::move(p));   // (listed, with no readable index)
                continue;
            }
            p.bytes = tail.value.objectSize;
            PackTrailer tr;
            if (parseTrailer(tail.value.bytes, tail.value.objectSize, tr, crypto).ok()) {
                auto idx = store.getRange(o.key, tr.indexOffset, tr.indexBytes);
                if (!idx.ok() && idx.status.code != Status::NotFound && idx.status.code != Status::Corrupt) { r.status = idx.status; return r; }
                std::vector<PackEntry> entries;
                if (idx.ok() && parseIndex(idx.value, tr, entries, crypto).ok() && !entries.empty()) {
                    p.indexReadable = true;
                    for (const PackEntry &e : entries) p.pieces.push_back({e.fp, e.length});
                }
            }
            in.packs.push_back(std::move(p));
        }
    }
    return r;
}

}  // namespace jd
