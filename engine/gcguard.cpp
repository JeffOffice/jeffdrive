#include "gcguard.h"
#include <cstring>
#include "crypto.h"
#include "pack.h"

namespace jd {

namespace {
constexpr uint8_t kIntentMagic[8] = {'J', 'D', 'I', 'N', 'T', 'N', 0x1A, '\n'};
constexpr uint8_t kIntentVersion = 1;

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

std::string intentKey(const DeviceId &device, uint64_t number) {
    std::string digits = std::to_string(number);
    if (digits.size() < kIntentDigits) digits.insert(0, kIntentDigits - digits.size(), '0');
    return std::string(kIntentPrefix) + toHex(device) + "-" + digits;
}

std::string trashKeyFor(const std::string &packKey) {
    const std::string p = "packs/";
    return std::string(kTrashPrefix) + (packKey.compare(0, p.size(), p) == 0 ? packKey.substr(p.size()) : packKey);
}

Bytes encodeIntent(const IntentBody &b, const DeviceId &device, uint64_t number, const DriveCrypto *crypto) {
    Bytes o(kIntentMagic, kIntentMagic + 8);
    o.push_back(kIntentVersion);
    putU64(o, uint64_t(b.serviceTime));
    putU64(o, uint64_t(b.localTime));
    putU32(o, uint32_t(b.packs.size()));
    for (const Fingerprint &p : b.packs) o.insert(o.end(), p.begin(), p.end());
    putU32(o, uint32_t(b.proofs.size()));
    for (uint64_t n : b.proofs) putU64(o, n);
    if (!crypto) return o;
    const std::string key = intentKey(device, number);
    return seal(*crypto->key, Purpose::Journals, o, Bytes(key.begin(), key.end()));
}

Result<IntentBody> decodeIntent(const Bytes &bytes, const DeviceId &device, uint64_t number, const DriveCrypto *crypto) {
    Result<IntentBody> r;
    auto bad = [&](const char *m) { r.status = Status::error(Status::Corrupt, std::string("intent: ") + m); return r; };
    Bytes plain;
    if (crypto) {
        const std::string key = intentKey(device, number);
        Opened o = open(*crypto->ring, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
        if (!o.ok()) return bad("does not open");
        plain = std::move(o.data);
    } else {
        plain = bytes;
    }
    constexpr size_t kHead = 8 + 1 + 8 + 8 + 4;
    if (plain.size() < kHead || std::memcmp(plain.data(), kIntentMagic, 8) != 0) return bad("wrong shape");
    if (plain[8] != kIntentVersion) return bad("unknown version");
    IntentBody b;
    b.serviceTime = int64_t(getU64(plain.data() + 9));
    b.localTime = int64_t(getU64(plain.data() + 17));
    const uint32_t np = getU32(plain.data() + 25);
    if (np > kMaxIntentPacks) return bad("too many packs");
    size_t at = kHead;
    if (plain.size() - at < size_t(np) * 32 + 4) return bad("cut short");
    for (uint32_t i = 0; i < np; ++i) {
        Fingerprint f;
        std::memcpy(f.data(), plain.data() + at, 32);
        at += 32;
        b.packs.push_back(f);
    }
    const uint32_t nn = getU32(plain.data() + at);
    at += 4;
    if (nn > kMaxIntentProofs) return bad("too many proofs");
    if (plain.size() - at != size_t(nn) * 8) return bad("wrong length");
    for (uint32_t i = 0; i < nn; ++i, at += 8) b.proofs.push_back(getU64(plain.data() + at));
    r.value = std::move(b);
    return r;
}

Result<IntentList> listIntents(ObjectStore &store, const DriveCrypto *crypto, const std::string &after) {
    Result<IntentList> r;
    std::string cursor = after.empty() ? std::string(kIntentPrefix) : after;
    std::vector<std::string> keys;
    for (;;) {
        auto l = store.list(kIntentPrefix, cursor, 500);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) break;
        for (std::string &k : l.value) keys.push_back(std::move(k));
        cursor = keys.back();
    }
    for (const std::string &k : keys) {
        if (!k.empty() && k.back() == '/') continue;   // a folder placeholder some services make
        ListedIntent li;
        if (!parseIntentKey(k, li.device, li.number)) { ++r.value.unreadable; continue; }
        auto got = store.getRange(k, 0, kMaxIntentBytes + 1);
        if (!got.ok()) {
            if (got.status.code == Status::NotFound) continue;   // removed since the list
            if (got.status.code == Status::Unavailable || got.status.code == Status::IoError || got.status.code == Status::Paused) { r.status = got.status; return r; }
            ++r.value.unreadable;
            continue;
        }
        if (got.value.size() > kMaxIntentBytes) { ++r.value.unreadable; continue; }
        auto body = decodeIntent(got.value, li.device, li.number, crypto);
        if (!body.ok()) { ++r.value.unreadable; continue; }
        li.body = std::move(body.value);
        r.value.intents.push_back(std::move(li));
    }
    return r;
}

Result<std::set<std::string>> listTrash(ObjectStore &store) {
    Result<std::set<std::string>> r;
    std::string cursor;
    const std::string pre = kTrashPrefix;
    for (;;) {
        auto l = store.list(pre, cursor, 1000);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) break;
        for (const std::string &k : l.value)
            if (k.size() > pre.size() && k.back() != '/') r.value.insert("packs/" + k.substr(pre.size()));
        cursor = l.value.back();
    }
    return r;
}

Status GcGuard::load() {
    if (loaded_) return Status::good();
    auto intents = listIntents(store_, crypto_);
    size_t unreadable = 0;
    if (!intents.ok()) {
        const Status::Code c = intents.status.code;
        if (c == Status::Unavailable || c == Status::IoError || c == Status::Paused) return intents.status;   // transient: ask again later
        unreadable = 1;   // listing is refused for good: nobody can say what is named, so every reused pack is blocked
        intents.value = IntentList();
    }
    auto trash = listTrash(store_);
    if (!trash.ok()) return trash.status;
    for (const ListedIntent &i : intents.value.intents)
        for (const Fingerprint &p : i.body.packs) named_.insert(packKeyOfName(p));
    unreadable_ = intents.value.unreadable + unreadable;
    trash_ = std::move(trash.value);
    loaded_ = true;
    return Status::good();
}

Result<bool> GcGuard::nameBlocked(const std::string &packKey) {
    std::lock_guard<std::mutex> lock(m_);
    Result<bool> r;
    if (Status s = load(); !s.ok()) { r.status = s; return r; }
    r.value = named_.count(packKey) != 0 || trash_.count(packKey) != 0;
    return r;
}

Result<GcGuard::PackState> GcGuard::packState(const std::string &packKey) {
    std::lock_guard<std::mutex> lock(m_);
    Result<PackState> r;
    if (Status s = load(); !s.ok()) { r.status = s; return r; }
    if (unreadable_ != 0 || named_.count(packKey) || trash_.count(packKey)) { r.value = PackState::Held; return r; }
    auto it = exists_.find(packKey);
    if (it == exists_.end()) {
        Result<bool> e = store_.exists(packKey);
        if (!e.ok()) { r.status = e.status; return r; }
        it = exists_.emplace(packKey, e.value).first;
    }
    r.value = it->second ? PackState::Free : PackState::Gone;
    return r;
}

Result<bool> GcGuard::gcBlocked(const std::string &packKey) {
    Result<bool> r;
    Result<PackState> s = packState(packKey);
    if (!s.ok()) { r.status = s.status; return r; }
    r.value = s.value != PackState::Free;
    return r;
}

}  // namespace jd
