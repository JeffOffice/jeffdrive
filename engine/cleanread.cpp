#include "cleanread.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include "fingerprint.h"
#include "hold.h"
#include "pack.h"
#include "roster.h"

namespace jd {

namespace {

// Every key under `prefix` with its LastModified, paged.
Status listTimedAll(ObjectStore &store, const std::string &prefix, std::vector<ListedObject> &out, const std::function<bool()> &stop = nullptr) {
    std::string cursor;
    for (;;) {
        if (stop && stop()) return Status::error(Status::Paused, "stopped");
        auto l = store.listTimed(prefix, cursor, 1000);
        if (!l.ok()) return l.status;
        if (l.value.empty()) return Status::good();
        for (ListedObject &o : l.value) out.push_back(std::move(o));
        cursor = out.back().key;
    }
}

// The bucket did not answer (the call is retried later); anything else that is an error is an answer: the object cannot be read.
bool answered(const Status &s) { return s.code != Status::Unavailable && s.code != Status::IoError && s.code != Status::Paused; }

const char kCacheMagic[8] = {'J', 'D', 'P', 'I', 'C', 'H', 0x02, '\n'};

void put64(Bytes &o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o.push_back(uint8_t(v >> (8 * i)));
}

}  // namespace

PackIndexCache::PackIndexCache(std::string path, uint64_t maxBytes) : path_(std::move(path)), max_(maxBytes) { load(); }

void PackIndexCache::load() {
    if (path_.empty()) return;
    std::ifstream in(path_, std::ios::binary);
    if (!in) return;
    Bytes raw;
    try {
        raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } catch (const std::exception &) {
        return;
    }
    if (raw.size() < 8 + 8 + 32 || raw.size() > max_ + 4096 || std::memcmp(raw.data(), kCacheMagic, 8) != 0) return;
    const Fingerprint sum = fingerprint(raw.data(), raw.size() - 32);
    if (std::memcmp(sum.data(), raw.data() + raw.size() - 32, 32) != 0) return;
    size_t at = 8;
    const size_t end = raw.size() - 32;
    auto u64 = [&](uint64_t &v) {
        if (end - at < 8) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) v |= uint64_t(raw[at + size_t(i)]) << (8 * i);
        at += 8;
        return true;
    };
    uint64_t n = 0;
    if (!u64(n)) return;
    std::map<std::string, Entry> got;
    uint64_t total = 0;
    for (uint64_t i = 0; i < n; ++i) {
        uint64_t klen = 0, mod = 0, bytes = 0, count = 0, ioff = 0, ilen = 0;
        if (!u64(klen) || klen == 0 || klen > 200 || end - at < klen) return;
        std::string key(reinterpret_cast<const char *>(&raw[at]), size_t(klen));
        at += size_t(klen);
        if (!u64(mod) || !u64(bytes) || !u64(ioff) || !u64(ilen) || !u64(count) || end - at < 32 || count > (end - at - 32) / 36) return;
        Entry e;
        e.modified = int64_t(mod);
        e.bytes = bytes;
        e.indexOffset = ioff;
        e.indexBytes = ilen;
        std::memcpy(e.hash.data(), &raw[at], 32);
        at += 32;
        for (uint64_t k = 0; k < count; ++k) {
            Fingerprint fp;
            std::memcpy(fp.data(), &raw[at], 32);
            at += 32;
            uint32_t len = 0;
            for (int b = 0; b < 4; ++b) len |= uint32_t(raw[at + size_t(b)]) << (8 * b);
            at += 4;
            e.pieces.push_back({fp, len});
        }
        if (hashOf(e.pieces) != e.hash) return;
        total += cost(key, e);
        got.emplace(std::move(key), std::move(e));
    }
    if (at != end || total > max_) return;
    entries_ = std::move(got);
    bytes_ = total;
}

Fingerprint PackIndexCache::hashOf(const Pieces &pieces) {
    Bytes b;
    b.reserve(pieces.size() * 36);
    for (const auto &pc : pieces) {
        b.insert(b.end(), pc.first.begin(), pc.first.end());
        for (int i = 0; i < 4; ++i) b.push_back(uint8_t(pc.second >> (8 * i)));
    }
    return fingerprint(b.data(), b.size());
}

bool PackIndexCache::lookup(const std::string &key, int64_t modified, uint64_t bytes, uint64_t indexOffset, uint64_t indexBytes, Pieces &out) {
    std::lock_guard<std::mutex> lock(m_);
    auto it = entries_.find(key);
    if (modified == kNoTime || it == entries_.end() || it->second.modified != modified || it->second.bytes != bytes ||
        it->second.indexOffset != indexOffset || it->second.indexBytes != indexBytes || hashOf(it->second.pieces) != it->second.hash) {
        ++misses_;
        return false;
    }
    ++hits_;
    out = it->second.pieces;
    return true;
}

void PackIndexCache::add(const std::string &key, int64_t modified, uint64_t bytes, uint64_t indexOffset, uint64_t indexBytes, const Pieces &pieces) {
    if (modified == kNoTime) return;
    std::lock_guard<std::mutex> lock(m_);
    Entry e;
    e.modified = modified;
    e.bytes = bytes;
    e.indexOffset = indexOffset;
    e.indexBytes = indexBytes;
    e.pieces = pieces;
    e.hash = hashOf(pieces);
    auto old = entries_.find(key);
    const uint64_t oldCost = old == entries_.end() ? 0 : cost(key, old->second);
    if (bytes_ - oldCost + cost(key, e) > max_) return;
    bytes_ = bytes_ - oldCost + cost(key, e);
    entries_[key] = std::move(e);
    dirty_ = true;
}

bool PackIndexCache::finish(const std::map<std::string, int64_t> &present) {
    std::lock_guard<std::mutex> lock(m_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (present.count(it->first)) { ++it; continue; }
        bytes_ -= cost(it->first, it->second);
        it = entries_.erase(it);
        dirty_ = true;
    }
    if (!dirty_ || path_.empty()) return true;
    Bytes o(kCacheMagic, kCacheMagic + 8);
    put64(o, entries_.size());
    for (const auto &kv : entries_) {
        put64(o, kv.first.size());
        o.insert(o.end(), kv.first.begin(), kv.first.end());
        put64(o, uint64_t(kv.second.modified));
        put64(o, kv.second.bytes);
        put64(o, kv.second.indexOffset);
        put64(o, kv.second.indexBytes);
        put64(o, kv.second.pieces.size());
        o.insert(o.end(), kv.second.hash.begin(), kv.second.hash.end());
        for (const auto &pc : kv.second.pieces) {
            o.insert(o.end(), pc.first.begin(), pc.first.end());
            for (int b = 0; b < 4; ++b) o.push_back(uint8_t(pc.second >> (8 * b)));
        }
    }
    const Fingerprint sum = fingerprint(o.data(), o.size());
    o.insert(o.end(), sum.begin(), sum.end());
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dest(path_);
    if (dest.has_parent_path()) fs::create_directories(dest.parent_path(), ec);
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(o.data()), std::streamsize(o.size()));
        out.flush();
        if (!out) return false;
    }
    fs::rename(tmp, dest, ec);
    if (ec) return false;
    dirty_ = false;
    return true;
}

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
    auto readHolds = [&]() -> bool {
        std::vector<ListedObject> keys;
        Status s = listTimedAll(store, kHoldPrefix, keys, options.stop);
        if (!s.ok()) {
            if (!answered(s)) { r.status = s; return false; }
            in.gcReadable = false;
        }
        for (const ListedObject &o : keys) {
            if (!o.key.empty() && o.key.back() == '/') continue;
            if (options.stop && options.stop()) { r.status = Status::error(Status::Paused, "stopped"); return false; }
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
                if (!answered(got.status)) { r.status = got.status; return false; }
                in.holdsReadable = false;
                continue;
            }
            if (got.value.size() > kMaxHoldBytes) { in.holdsReadable = false; continue; }
            auto body = decodeHold(got.value, who, number, crypto);
            if (!body.ok()) { in.holdsReadable = false; continue; }
            h.versions = std::move(body.value.versions);
            in.holds.push_back(std::move(h));
        }
        return true;
    };
    if (!options.holdsAfterJournals && !readHolds()) return r;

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
        if (options.stop && options.stop()) { r.status = Status::error(Status::Paused, "stopped"); return r; }
        PlanDevice d;
        d.id = id;
        d.inRoster = side.value.roster.count(id) != 0;
        if (auto s = side.value.stamps.find(id); s != side.value.stamps.end()) d.stampSequence = s->second;
        if (auto t = side.value.retired.find(id); t != side.value.retired.end()) d.retired = t->second;
        std::vector<ListedObject> keys;
        if (Status s = listTimedAll(store, journalPrefix(id), keys, options.stop); !s.ok()) { r.status = s; return r; }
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
    if (options.afterJournals) options.afterJournals();
    if (options.holdsAfterJournals) {   // a test of the checks: the old order, and a held version no batch read shows is dropped
        if (!readHolds()) return r;
        std::set<std::pair<DeviceId, uint64_t>> read;
        for (const PlanDevice &d : in.devices)
            for (const PlanBatch &b : d.batches) read.insert({d.id, b.batch.sequence});
        for (PlanHold &h : in.holds)
            h.versions.erase(std::remove_if(h.versions.begin(), h.versions.end(), [&](const VersionId &v) { return read.count({v.device, v.sequence}) == 0; }), h.versions.end());
    }

    // ---- the policies
    auto pol = readPolicies(store, crypto);
    in.policiesReadable = pol.ok() && pol.value.unreadable == 0;
    if (pol.ok()) in.policies = pol.value.entries;
    else if (!answered(pol.status)) { r.status = pol.status; return r; }

    // ---- gc/: intents and holds
    {
        std::vector<ListedObject> keys;
        Status s = listTimedAll(store, kIntentPrefix, keys, options.stop);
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
        if (Status s = listTimedAll(store, kPackPrefix, keys, options.stop); !s.ok()) { r.status = s; return r; }
        for (const ListedObject &o : keys) {
            Fingerprint name;
            if (!packNameOfKey(o.key, name)) continue;
            if (options.stop && options.stop()) { r.status = Status::error(Status::Paused, "stopped"); return r; }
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
                // The trailer just read must say what it said when the index was kept; anything else is read again.
                if (options.packCache && options.packCache->lookup(o.key, o.modified, p.bytes, tr.indexOffset, tr.indexBytes, p.pieces) &&
                    p.pieces.size() == tr.count) {
                    p.indexReadable = true;
                    in.packs.push_back(std::move(p));
                    continue;
                }
                p.pieces.clear();
                auto idx = store.getRange(o.key, tr.indexOffset, tr.indexBytes);
                if (!idx.ok() && idx.status.code != Status::NotFound && idx.status.code != Status::Corrupt) { r.status = idx.status; return r; }
                std::vector<PackEntry> entries;
                if (idx.ok() && parseIndex(idx.value, tr, entries, crypto).ok() && !entries.empty()) {
                    p.indexReadable = true;
                    for (const PackEntry &e : entries) p.pieces.push_back({e.fp, e.length});
                    if (options.packCache) options.packCache->add(o.key, o.modified, p.bytes, tr.indexOffset, tr.indexBytes, p.pieces);
                }
            }
            in.packs.push_back(std::move(p));
        }
        if (options.packCache) {
            std::map<std::string, int64_t> present;
            for (const ListedObject &o : keys) present[o.key] = o.modified;
            options.packCache->finish(present);
        }
    }
    return r;
}

}  // namespace jd
