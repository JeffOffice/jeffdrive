#include "policy.h"
#include <algorithm>
#include <cstring>

namespace jd {

namespace {
constexpr uint8_t kPolicyMagic[8] = {'J', 'D', 'P', 'O', 'L', 'C', 0x1A, '\n'};
constexpr uint8_t kPolicyVersion = 1;
constexpr uint8_t kFlagInitial = 1;
constexpr size_t kPolicySize = 8 + 1 + 1 + 8 + 8;

void putU64(Bytes &o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
uint64_t getU64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

int64_t addSat(int64_t a, int64_t b) { return b > 0 && a > INT64_MAX - b ? INT64_MAX : a + b; }
int64_t subSat(int64_t a, int64_t b) { return b > 0 && a < INT64_MIN + b ? INT64_MIN : a - b; }

using Refs = std::vector<const PolicyEntry *>;

// The newest of `r` (null when empty): the latest time; at that time each computer's highest number stands for it, and of those the
// longest setting wins, then the larger id. (Not a pairwise "newer": that would not be transitive.)
const PolicyEntry *newestOf(const Refs &r) {
    if (r.empty()) return nullptr;
    int64_t at = INT64_MIN;
    for (const PolicyEntry *e : r) at = std::max(at, e->when());
    const PolicyEntry *best = nullptr;
    for (const PolicyEntry *e : r) {
        if (e->when() != at) continue;
        bool last = true;   // no other policy of the same computer at that time has a higher number
        for (const PolicyEntry *o : r)
            if (o->when() == at && o->device == e->device && o->number > e->number) last = false;
        if (!last) continue;
        if (!best || e->days > best->days || (e->days == best->days && e->device > best->device)) best = e;
    }
    return best;
}

// What holds before the first policy: its own setting when the first one is an initial one, else Forever. Of several at the very
// first time, Forever unless every one is initial (then the longest): never the shorter of two.
uint64_t beforeFirst(const Refs &r) {
    if (r.empty()) return kForeverDays;
    int64_t at = INT64_MAX;
    for (const PolicyEntry *e : r) at = std::min(at, e->when());
    uint64_t longest = 0;
    for (const PolicyEntry *e : r) {
        if (e->when() != at) continue;
        if (!e->initial) return kForeverDays;
        longest = std::max(longest, e->days);
    }
    return longest;
}

uint64_t inForceAt(const Refs &r, int64_t at) {
    Refs before;
    for (const PolicyEntry *e : r)
        if (e->when() <= at) before.push_back(e);
    if (const PolicyEntry *n = newestOf(before)) return n->days;
    return beforeFirst(r);
}

// The longest setting in force at any moment of [start, end]: the one in force at start, and every setting written after start up to end.
uint64_t effectiveAt(const Refs &r, int64_t start, int64_t end) {
    uint64_t longest = inForceAt(r, start);
    for (const PolicyEntry *e : r)
        if (e->when() > start && e->when() <= end) longest = std::max(longest, e->days);
    return longest;
}

Refs allOf(const std::vector<PolicyEntry> &entries) {
    Refs r;
    for (const PolicyEntry &e : entries) r.push_back(&e);
    return r;
}

// The policies as of `now`: those not in the future (written by now plus the slack), and what the ones in the future can do.
struct Split {
    Refs usable;
    uint64_t futureLongest = 0;   // 0: none
    size_t futureCount = 0;
    int64_t horizon = 0;
};
Split splitAt(const std::vector<PolicyEntry> &entries, int64_t now) {
    Split s;
    s.horizon = addSat(now, kPolicyFutureSlackSeconds);
    for (const PolicyEntry &e : entries) {
        if (e.when() <= s.horizon) {
            s.usable.push_back(&e);
        } else {
            ++s.futureCount;
            s.futureLongest = std::max(s.futureLongest, e.days);
        }
    }
    return s;
}

// A policy key under policy/ that has the shape of one ("policy/<32 hex>/<something>"): if it does not parse, it may be a damaged policy.
bool looksLikePolicyKey(const std::string &key) {
    const size_t pre = std::strlen(kPolicyPrefix);
    DeviceId d;
    return key.size() > pre + 33 && key.compare(0, pre, kPolicyPrefix) == 0 && key[pre + 32] == '/' && deviceFromHex(key.substr(pre, 32), d);
}
}  // namespace

int64_t daysToSeconds(uint64_t days) {
    constexpr uint64_t kDay = 24 * 3600;
    return days > uint64_t(INT64_MAX) / kDay ? INT64_MAX : int64_t(days * kDay);
}

std::string policyPrefix(const DeviceId &d) { return std::string(kPolicyPrefix) + toHex(d) + "/"; }

std::string policyKey(const DeviceId &d, uint64_t number) {
    std::string digits = std::to_string(number);
    if (digits.size() < kPolicyDigits) digits.insert(0, kPolicyDigits - digits.size(), '0');
    return policyPrefix(d) + digits;
}

bool parsePolicyKey(const std::string &key, DeviceId &d, uint64_t &number) {
    const size_t pre = std::strlen(kPolicyPrefix);
    if (key.size() != pre + 32 + 1 + kPolicyDigits) return false;
    if (key.compare(0, pre, kPolicyPrefix) != 0 || key[pre + 32] != '/') return false;
    if (!deviceFromHex(key.substr(pre, 32), d)) return false;
    uint64_t v = 0;
    for (size_t i = pre + 33; i < key.size(); ++i) {
        if (key[i] < '0' || key[i] > '9') return false;
        v = v * 10 + uint64_t(key[i] - '0');
    }
    if (v < 1) return false;
    number = v;
    return true;
}

Bytes encodePolicy(const PolicyEntry &e, const DriveCrypto *crypto) {
    Bytes o(kPolicyMagic, kPolicyMagic + 8);
    o.push_back(kPolicyVersion);
    o.push_back(e.initial ? kFlagInitial : 0);
    putU64(o, e.days);
    putU64(o, uint64_t(e.atSeconds));
    if (!crypto) return o;
    const std::string key = policyKey(e.device, e.number);
    return seal(*crypto->key, Purpose::Journals, o, Bytes(key.begin(), key.end()));
}

Result<PolicyEntry> decodePolicy(const Bytes &bytes, const DeviceId &d, uint64_t number, const DriveCrypto *crypto) {
    Result<PolicyEntry> r;
    auto bad = [&](const char *m) { r.status = Status::error(Status::Corrupt, std::string("policy: ") + m); return r; };
    Bytes plain;
    if (crypto) {
        const std::string key = policyKey(d, number);
        Opened o = open(*crypto->ring, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
        if (!o.ok()) return bad("does not open");
        plain = std::move(o.data);
    } else {
        plain = bytes;
    }
    if (plain.size() != kPolicySize || std::memcmp(plain.data(), kPolicyMagic, 8) != 0) return bad("wrong shape");
    if (plain[8] != kPolicyVersion) return bad("unknown version");
    if (plain[9] & ~kFlagInitial) return bad("unknown flags");
    r.value.device = d;
    r.value.number = number;
    r.value.initial = (plain[9] & kFlagInitial) != 0;
    r.value.days = getU64(plain.data() + 10);
    r.value.atSeconds = int64_t(getU64(plain.data() + 18));
    if (r.value.days == 0) return bad("zero days");
    if (r.value.days != kForeverDays && r.value.days > kMaxPolicyDays) return bad("too many days");
    if (r.value.atSeconds < kEarliestPolicySeconds || r.value.atSeconds >= kLatestPolicySeconds) return bad("a time out of range");
    return r;
}

Result<PolicySet> readPolicies(ObjectStore &store, const DriveCrypto *crypto) {
    Result<PolicySet> r;
    std::string cursor;
    std::vector<ListedObject> keys;
    for (;;) {
        auto l = store.listTimed(kPolicyPrefix, cursor, 500);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) break;
        for (const ListedObject &o : l.value) {
            if (keys.size() >= kMaxPolicyObjects) { ++r.value.unreadable; continue; }
            keys.push_back(o);
        }
        cursor = l.value.back().key;
    }
    for (const ListedObject &o : keys) {
        const std::string &k = o.key;
        DeviceId d;
        uint64_t n = 0;
        if (!parsePolicyKey(k, d, n)) {
            if (looksLikePolicyKey(k)) ++r.value.unreadable;   // (a policy's key, damaged)
            else ++r.value.stray;
            continue;
        }
        auto got = store.getRange(k, 0, kMaxPolicyObjectBytes + 1);
        if (!got.ok() || got.value.size() > kMaxPolicyObjectBytes) { ++r.value.unreadable; continue; }
        auto e = decodePolicy(got.value, d, n, crypto);
        if (!e.ok()) { ++r.value.unreadable; continue; }
        // A LastModified no real service gives (before 2020, after 2200) is no time: the recorded time orders it.
        e.value.modified = o.modified >= kEarliestPolicySeconds && o.modified < kLatestPolicySeconds ? o.modified : kNoTime;
        r.value.entries.push_back(e.value);
    }
    return r;
}

Result<PolicyEntry> writePolicy(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t days, bool initial) {
    Result<PolicyEntry> r;
    if (days == 0) { r.status = Status::error(Status::BadArgument, "a retention of zero days"); return r; }
    if (days != kForeverDays && days > kMaxPolicyDays) { r.status = Status::error(Status::BadArgument, "a retention of too many days"); return r; }
    // Every policy of the drive, so that this one is ordered after all of them; and the next free number of this computer's own row.
    auto seen = readPolicies(store, crypto);
    if (!seen.ok()) { r.status = seen.status; return r; }
    const PolicyEntry *newest = newestPolicy(seen.value.entries);
    uint64_t next = 1;
    std::string cursor;
    for (;;) {
        auto l = store.list(policyPrefix(d), cursor, 500);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) break;
        for (const std::string &k : l.value) {
            DeviceId kd;
            uint64_t n = 0;
            if (parsePolicyKey(k, kd, n) && kd == d) next = std::max(next, n + 1);
        }
        cursor = l.value.back();
    }
    for (int tries = 0; tries < 8; ++tries, ++next) {
        auto now = store.serviceTime();
        if (!now.ok()) { r.status = now.status; return r; }
        int64_t stamp = now.value;
        if (newest) {
            // The service orders by its own LastModified, which this write cannot move: while its time is behind the newest policy's, this
            // one would be ordered before it and be lost. Refuse (nothing is written).
            if (newest->modified != kNoTime && now.value < newest->modified) {
                r.status = Status::error(Status::Unavailable, "the service's time is before the drive's newest retention setting");
                return r;
            }
            stamp = std::max(stamp, addSat(newest->when(), 1));
        }
        if (stamp < kEarliestPolicySeconds || stamp >= kLatestPolicySeconds) {
            r.status = Status::error(Status::Unavailable, "the service's time is not a time a retention setting can carry");
            return r;
        }
        PolicyEntry e;
        e.device = d;
        e.number = next;
        e.days = days;
        e.atSeconds = stamp;
        e.initial = initial;
        Status s = store.putIfAbsent(policyKey(d, next), encodePolicy(e, crypto));
        if (s.ok()) { r.value = e; return r; }
        if (s.code != Status::Exists) { r.status = s; return r; }
    }
    r.status = Status::error(Status::Exists, "no free policy number");
    return r;
}

const PolicyEntry *newestPolicy(const std::vector<PolicyEntry> &entries) { return newestOf(allOf(entries)); }

const PolicyEntry *newestPolicy(const std::vector<PolicyEntry> &entries, int64_t nowSeconds) { return newestOf(splitAt(entries, nowSeconds).usable); }

uint64_t retentionInForce(const std::vector<PolicyEntry> &entries, int64_t atSeconds) { return inForceAt(allOf(entries), atSeconds); }

uint64_t effectiveRetention(const std::vector<PolicyEntry> &entries, int64_t nowSeconds) {
    const Split sp = splitAt(entries, nowSeconds);
    return std::max(effectiveAt(sp.usable, subSat(nowSeconds, kRetentionWaitSeconds), sp.horizon), sp.futureLongest);
}

RetentionState retentionState(const std::vector<PolicyEntry> &entries, int64_t nowSeconds, size_t unreadable) {
    RetentionState s;
    s.nowSeconds = nowSeconds;
    s.unreadable = unreadable;
    const Split sp = splitAt(entries, nowSeconds);
    s.ignoredFuture = sp.futureCount;
    s.chosenDays = inForceAt(sp.usable, sp.horizon);
    const uint64_t usableEffective = effectiveAt(sp.usable, subSat(nowSeconds, kRetentionWaitSeconds), sp.horizon);
    s.effectiveDays = std::max(usableEffective, sp.futureLongest);
    const PolicyEntry *newest = newestOf(sp.usable);
    if (newest) {
        s.newestDevice = newest->device;
        s.newestNumber = newest->number;
    }
    if (unreadable > 0) {   // a computer's setting cannot be read: it may be the longest of all, so nothing is shortened
        s.effectiveDays = kForeverDays;
        return s;
    }
    s.pending = usableEffective > s.chosenDays;
    if (!s.pending) return s;
    // The effective value changes only when a policy leaves the 7-day window: look at those moments.
    std::vector<int64_t> moments;
    for (const PolicyEntry *e : sp.usable) {
        const int64_t m = addSat(e->when(), kRetentionWaitSeconds);
        if (m > nowSeconds) moments.push_back(m);
    }
    std::sort(moments.begin(), moments.end());
    for (int64_t m : moments)
        if (effectiveAt(sp.usable, subSat(m, kRetentionWaitSeconds), std::max(m, sp.horizon)) <= s.chosenDays) { s.takesEffectAt = m; break; }
    // Undo: back to what was in force before the newest policy (see RetentionState::previousDays).
    if (newest) {
        Refs others;
        for (const PolicyEntry *e : sp.usable)
            if (e != newest) others.push_back(e);
        const int64_t p = newest->when();
        s.previousDays = effectiveAt(others, subSat(p, kRetentionWaitSeconds), p);
        s.canUndo = s.previousDays > s.chosenDays;
    }
    return s;
}

}  // namespace jd
