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

// a is newer than b.
bool newer(const PolicyEntry &a, const PolicyEntry &b) {
    if (a.when() != b.when()) return a.when() > b.when();
    if (a.device != b.device) return a.device > b.device;
    return a.number > b.number;
}
}  // namespace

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
        if (!parsePolicyKey(k, d, n)) { ++r.value.unreadable; continue; }
        auto got = store.getRange(k, 0, kMaxPolicyObjectBytes + 1);
        if (!got.ok() || got.value.size() > kMaxPolicyObjectBytes) { ++r.value.unreadable; continue; }
        auto e = decodePolicy(got.value, d, n, crypto);
        if (!e.ok()) { ++r.value.unreadable; continue; }
        e.value.modified = o.modified;
        r.value.entries.push_back(e.value);
    }
    return r;
}

Result<PolicyEntry> writePolicy(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t days, bool initial) {
    Result<PolicyEntry> r;
    if (days == 0) { r.status = Status::error(Status::BadArgument, "a retention of zero days"); return r; }
    // The next free number of this computer's own row.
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
        PolicyEntry e;
        e.device = d;
        e.number = next;
        e.days = days;
        e.atSeconds = now.value;
        e.initial = initial;
        Status s = store.putIfAbsent(policyKey(d, next), encodePolicy(e, crypto));
        if (s.ok()) { r.value = e; return r; }
        if (s.code != Status::Exists) { r.status = s; return r; }
    }
    r.status = Status::error(Status::Exists, "no free policy number");
    return r;
}

const PolicyEntry *newestPolicy(const std::vector<PolicyEntry> &entries) {
    const PolicyEntry *best = nullptr;
    for (const PolicyEntry &e : entries)
        if (!best || newer(e, *best)) best = &e;
    return best;
}

uint64_t retentionInForce(const std::vector<PolicyEntry> &entries, int64_t atSeconds) {
    const PolicyEntry *best = nullptr, *first = nullptr;
    for (const PolicyEntry &e : entries) {
        if (!first || newer(*first, e)) first = &e;
        if (e.when() <= atSeconds && (!best || newer(e, *best))) best = &e;
    }
    if (best) return best->days;
    return first && first->initial ? first->days : kForeverDays;
}

uint64_t effectiveRetention(const std::vector<PolicyEntry> &entries, int64_t nowSeconds) {
    const int64_t start = nowSeconds - kRetentionWaitSeconds;
    uint64_t longest = retentionInForce(entries, start);
    for (const PolicyEntry &e : entries)
        if (e.when() > start && e.when() <= nowSeconds) longest = std::max(longest, e.days);
    return longest;
}

RetentionState retentionState(const std::vector<PolicyEntry> &entries, int64_t nowSeconds) {
    RetentionState s;
    s.chosenDays = retentionInForce(entries, nowSeconds);
    s.effectiveDays = effectiveRetention(entries, nowSeconds);
    s.pending = s.effectiveDays > s.chosenDays;
    if (s.pending) {
        // The effective value changes only when a policy leaves the 7-day window: look at those moments.
        std::vector<int64_t> moments;
        for (const PolicyEntry &e : entries)
            if (e.when() + kRetentionWaitSeconds > nowSeconds) moments.push_back(e.when() + kRetentionWaitSeconds);
        std::sort(moments.begin(), moments.end());
        for (int64_t m : moments)
            if (effectiveRetention(entries, m) <= s.chosenDays) { s.takesEffectAt = m; break; }
    }
    // The previous setting: the policy just before the one in force now.
    const PolicyEntry *cur = nullptr, *prev = nullptr;
    for (const PolicyEntry &e : entries)
        if (e.when() <= nowSeconds && (!cur || newer(e, *cur))) cur = &e;
    if (cur)
        for (const PolicyEntry &e : entries)
            if (&e != cur && newer(*cur, e) && (!prev || newer(e, *prev))) prev = &e;
    if (prev) s.previousDays = prev->days;
    s.canUndo = s.pending;   // (the first policy of a drive has Forever before it)
    return s;
}

}  // namespace jd
