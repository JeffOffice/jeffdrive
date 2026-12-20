#include "hold.h"
#include <cstring>
#include "crypto.h"
#include "cleanread.h"

namespace jd {

namespace {
constexpr uint8_t kHoldMagic[8] = {'J', 'D', 'H', 'O', 'L', 'D', 0x1A, '\n'};
constexpr uint8_t kHoldVersion = 1;
constexpr size_t kVersionBytes = 16 + 8 + 4;

void putU32(Bytes &o, uint32_t v) {
    for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
void putU64(Bytes &o, uint64_t v) {
    for (int i = 0; i < 8; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
uint32_t getU32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(p[i]) << (8 * i);
    return v;
}
uint64_t getU64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}
}  // namespace

std::string holdKey(const DeviceId &device, uint64_t number) {
    std::string digits = std::to_string(number);
    if (digits.size() < kHoldDigits) digits.insert(0, kHoldDigits - digits.size(), '0');
    return std::string(kHoldPrefix) + toHex(device) + "-" + digits;
}

bool parseHoldKey(const std::string &key, DeviceId &device, uint64_t &number) {
    const std::string p = kHoldPrefix;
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

Bytes encodeHold(const HoldBody &b, const DeviceId &device, uint64_t number, const DriveCrypto *crypto) {
    Bytes o(kHoldMagic, kHoldMagic + 8);
    o.push_back(kHoldVersion);
    putU64(o, uint64_t(b.serviceTime));
    putU32(o, uint32_t(b.versions.size()));
    for (const VersionId &v : b.versions) {
        o.insert(o.end(), v.device.begin(), v.device.end());
        putU64(o, v.sequence);
        putU32(o, v.index);
    }
    if (!crypto) return o;
    const std::string key = holdKey(device, number);
    return seal(*crypto->key, Purpose::Journals, o, Bytes(key.begin(), key.end()));
}

Result<HoldBody> decodeHold(const Bytes &bytes, const DeviceId &device, uint64_t number, const DriveCrypto *crypto) {
    Result<HoldBody> r;
    auto bad = [&](const char *m) { r.status = Status::error(Status::Corrupt, std::string("hold: ") + m); return r; };
    Bytes plain;
    if (crypto) {
        const std::string key = holdKey(device, number);
        Opened o = open(*crypto->ring, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
        if (!o.ok()) return bad("does not open");
        plain = std::move(o.data);
    } else {
        plain = bytes;
    }
    constexpr size_t kHead = 8 + 1 + 8 + 4;
    if (plain.size() < kHead || std::memcmp(plain.data(), kHoldMagic, 8) != 0) return bad("wrong shape");
    if (plain[8] != kHoldVersion) return bad("unknown version");
    HoldBody b;
    b.serviceTime = int64_t(getU64(plain.data() + 9));
    const uint32_t n = getU32(plain.data() + 17);
    if (n > kMaxHoldVersions) return bad("too many versions");
    if (plain.size() - kHead != size_t(n) * kVersionBytes) return bad("wrong length");
    b.versions.reserve(n);
    const uint8_t *p = plain.data() + kHead;
    for (uint32_t i = 0; i < n; ++i, p += kVersionBytes) {
        VersionId v;
        std::memcpy(v.device.data(), p, 16);
        v.sequence = getU64(p + 16);
        v.index = getU32(p + 24);
        b.versions.push_back(v);
    }
    r.value = std::move(b);
    return r;
}

Status removeHold(ObjectStore &store, const std::string &key) { return store.remove(key); }

HoldKeeper::HoldKeeper(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &device, std::function<uint64_t()> nextNumber,
                       std::function<int64_t()> clockMs)
    : store_(store), crypto_(crypto), device_(device), next_(std::move(nextNumber)), clock_(std::move(clockMs)) {}

Status HoldKeeper::begin(std::vector<VersionId> versions) {
    if (versions.empty()) return Status::good();
    for (size_t at = 0; at < versions.size(); at += kMaxHoldVersions) {
        const size_t end = std::min(versions.size(), at + kMaxHoldVersions);
        parts_.emplace_back(versions.begin() + long(at), versions.begin() + long(end));
        numbers_.push_back(next_());
        keys_.push_back(holdKey(device_, numbers_.back()));
    }
    Status s = writeAll(false);
    if (!s.ok()) finish();
    return s;
}

Status HoldKeeper::writeAll(bool renewing) {
    // The service's time is read before the first write, so the age counted from it is never short. Without it the hold's age could not
    // be known later, so nothing is written.
    Result<int64_t> svc = store_.serviceTime();
    if (!svc.ok()) return svc.status;
    if (renewing && svc.value - wroteService_ >= kHoldLostSeconds) {
        lost_ = true;
        return Status::error(Status::NotFound, "the hold went stale before it was renewed");
    }
    for (size_t i = 0; i < parts_.size(); ++i) {
        HoldBody b;
        b.serviceTime = svc.value;
        b.versions = parts_[i];
        if (Status s = store_.put(keys_[i], encodeHold(b, device_, numbers_[i], crypto_)); !s.ok()) return s;
    }
    wroteAt_ = clock_();
    wroteService_ = svc.value;
    return Status::good();
}

bool HoldKeeper::stillHeld() {
    if (lost_) return false;
    if (keys_.empty()) return true;
    for (const std::string &k : keys_) {
        Result<bool> e = store_.exists(k);
        if (!e.ok() || !e.value) {   // gone, or not confirmed: never "held"
            lost_ = true;
            return false;
        }
    }
    Result<int64_t> svc = store_.serviceTime();
    if (!svc.ok() || svc.value - wroteService_ >= kHoldLostSeconds) {
        lost_ = true;
        return false;
    }
    return true;
}

Status HoldKeeper::renewIfDue() {
    if (keys_.empty()) return Status::good();
    if (lost_) return Status::error(Status::NotFound, "the hold is lost");
    const int64_t now = clock_();
    if (now >= wroteAt_ && now - wroteAt_ < kHoldRenewMs) return Status::good();
    return writeAll(true);
}

bool HoldKeeper::confirm() {
    if (!stillHeld()) return false;
    (void)renewIfDue();   // a failed write is not a loss yet: the age counts from the last one that worked, and stillHeld() sees it
    return !lost_;
}

void HoldKeeper::finish() noexcept {
    try {
        for (const std::string &k : keys_) {
            try {
                (void)removeHold(store_, k);
            } catch (...) {
            }
        }
        keys_.clear();
        parts_.clear();
        numbers_.clear();
    } catch (...) {
    }
}

}  // namespace jd
