#include "protocol.h"
#include <cstring>
#include "roster.h"

namespace jd {

namespace {

constexpr uint8_t kMarkerMagic[8] = {'J', 'D', 'P', 'R', 'O', 'T', 0x1A, '\n'};

Bytes markerBytes(const DriveCrypto *crypto) {
    Bytes o(kMarkerMagic, kMarkerMagic + 8);
    for (int i = 0; i < 4; ++i) o.push_back(uint8_t(kProtocolNumber >> (8 * i)));
    if (!crypto) return o;
    const std::string key = kProtocolMarkerKey;
    return seal(*crypto->key, Purpose::Journals, o, Bytes(key.begin(), key.end()));
}

}  // namespace

bool computerStamped(const StampFacts &f) {
    if (f.retired) return true;
    if (f.highestKey == 0) return f.stampSequence.has_value();
    if (!f.newestReadable) return false;
    if (isStamped(f.newestVersion)) return true;
    return f.stampSequence.has_value() && *f.stampSequence >= f.highestKey;
}

namespace {

constexpr uint8_t kStampMagic[8] = {'J', 'D', 'S', 'T', 'M', 'P', 0x1A, '\n'};
constexpr uint8_t kRetiredMagic[8] = {'J', 'D', 'R', 'E', 'T', 'D', 0x1A, '\n'};

void putLe(Bytes &o, uint64_t v, int n) {
    for (int i = 0; i < n; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
uint64_t getLe(const Bytes &b, size_t at, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v |= uint64_t(b[at + size_t(i)]) << (8 * i);
    return v;
}
Bytes sealedFor(const DriveCrypto *crypto, const std::string &key, const Bytes &plain) {
    if (!crypto) return plain;
    return seal(*crypto->key, Purpose::Journals, plain, Bytes(key.begin(), key.end()));
}
// The plain bytes of a stamp or retired object, or false.
bool openedFor(const DriveCrypto *crypto, const std::string &key, const Bytes &bytes, Bytes &plain) {
    if (!crypto) { plain = bytes; return true; }
    Opened o = open(*crypto->ring, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
    if (!o.ok()) return false;
    plain = std::move(o.data);
    return true;
}
std::string hexKey(const char *prefix, const DeviceId &d) { return std::string(prefix) + toHex(d); }
bool parseHexKey(const char *prefix, const std::string &key, DeviceId &d) {
    const std::string p = prefix;
    if (key.compare(0, p.size(), p) != 0) return false;
    DeviceId got;
    if (!deviceFromHex(key.substr(p.size()), got)) return false;
    if (key != hexKey(prefix, got)) return false;   // lower case, exactly 32 digits
    d = got;
    return true;
}

}  // namespace

std::string stampKey(const DeviceId &d) { return hexKey(kStampPrefix, d); }
bool parseStampKey(const std::string &key, DeviceId &d) { return parseHexKey(kStampPrefix, key, d); }
std::string retiredKey(const DeviceId &d) { return hexKey(kRetiredPrefix, d); }
bool parseRetiredKey(const std::string &key, DeviceId &d) { return parseHexKey(kRetiredPrefix, key, d); }

Status writeStamp(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t journalEnd) {
    Bytes o(kStampMagic, kStampMagic + 8);
    putLe(o, kProtocolNumber, 4);
    putLe(o, journalEnd, 8);
    const std::string key = stampKey(d);
    return store.put(key, sealedFor(crypto, key, o));
}

Result<uint64_t> decodeStamp(const Bytes &bytes, const DeviceId &d, const DriveCrypto *crypto) {
    Result<uint64_t> r;
    Bytes plain;
    if (bytes.size() > kMaxStampObjectBytes || !openedFor(crypto, stampKey(d), bytes, plain) || plain.size() != 20 ||
        std::memcmp(plain.data(), kStampMagic, 8) != 0 || getLe(plain, 8, 4) != kProtocolNumber) {
        r.status = Status::error(Status::Corrupt, "stamp object: damaged");
        return r;
    }
    r.value = getLe(plain, 12, 8);
    return r;
}

Status retireComputer(ObjectStore &store, const DriveCrypto *crypto, const DeviceId &d, uint64_t lastGoodSequence, int64_t atSeconds) {
    const std::string key = retiredKey(d);
    auto have = store.getRange(key, 0, kMaxRetiredObjectBytes + 1);
    if (have.ok() && decodeRetired(have.value, d, crypto).ok()) return Status::good();   // a second mark leaves the first
    if (!have.ok() && have.status.code != Status::NotFound) return have.status;
    Bytes o(kRetiredMagic, kRetiredMagic + 8);
    putLe(o, kProtocolNumber, 4);
    putLe(o, lastGoodSequence, 8);
    putLe(o, uint64_t(atSeconds), 8);
    return store.put(key, sealedFor(crypto, key, o));
}

Result<RetiredRecord> decodeRetired(const Bytes &bytes, const DeviceId &d, const DriveCrypto *crypto) {
    Result<RetiredRecord> r;
    Bytes plain;
    if (bytes.size() > kMaxRetiredObjectBytes || !openedFor(crypto, retiredKey(d), bytes, plain) || plain.size() != 28 ||
        std::memcmp(plain.data(), kRetiredMagic, 8) != 0 || getLe(plain, 8, 4) != kProtocolNumber) {
        r.status = Status::error(Status::Corrupt, "retired record: damaged");
        return r;
    }
    r.value.lastGoodSequence = getLe(plain, 12, 8);
    r.value.atSeconds = int64_t(getLe(plain, 20, 8));
    return r;
}

namespace {

// Every key under `prefix`, paged; at most `cap` of them (more is Corrupt: not a drive anyone made).
Status listAll(ObjectStore &store, const std::string &prefix, size_t cap, std::vector<std::string> &out) {
    std::string cursor;
    for (;;) {
        auto l = store.list(prefix, cursor, 1000);
        if (!l.ok()) return l.status;
        if (l.value.empty()) return Status::good();
        for (std::string &k : l.value) {
            if (out.size() >= cap) return Status::error(Status::Corrupt, "too many objects under " + prefix);
            out.push_back(std::move(k));
        }
        cursor = out.back();
    }
}

}  // namespace

Result<SideRecords> readSideRecords(ObjectStore &store, const DriveCrypto *crypto) {
    Result<SideRecords> r;
    std::vector<std::string> keys;
    if (Status s = listAll(store, kRosterPrefix, kRosterMaxEntries, keys); !s.ok()) { r.status = s; return r; }
    for (const std::string &k : keys) {
        const std::string tail = k.substr(std::string(kRosterPrefix).size());
        if (tail.size() != kRosterDigits || tail.find_first_not_of("0123456789") != std::string::npos) continue;   // no entry's key
        const uint64_t n = std::stoull(tail);
        if (n == 0) continue;
        auto got = store.getRange(k, 0, kMaxRosterObjectBytes + 1);
        if (!got.ok()) { r.status = got.status.code == Status::NotFound ? Status::error(Status::Unavailable, "a roster entry vanished") : got.status; return r; }
        auto d = got.value.size() > kMaxRosterObjectBytes ? Result<DeviceId>{Status::error(Status::Corrupt, "too long"), {}}
                                                           : decodeRosterEntry(got.value, n, crypto);
        if (!d.ok()) { r.status = Status::error(Status::Corrupt, "the roster entry " + k + " cannot be read"); return r; }
        r.value.roster.insert(d.value);
    }
    keys.clear();
    if (Status s = listAll(store, kStampPrefix, 100000, keys); !s.ok()) { r.status = s; return r; }
    for (const std::string &k : keys) {
        DeviceId d;
        if (!parseStampKey(k, d)) continue;
        auto got = store.getRange(k, 0, kMaxStampObjectBytes + 1);
        if (!got.ok()) { if (got.status.code == Status::NotFound) continue; r.status = got.status; return r; }
        auto v = decodeStamp(got.value, d, crypto);
        if (v.ok()) r.value.stamps[d] = v.value;
    }
    keys.clear();
    if (Status s = listAll(store, kRetiredPrefix, 100000, keys); !s.ok()) { r.status = s; return r; }
    for (const std::string &k : keys) {
        DeviceId d;
        if (!parseRetiredKey(k, d)) continue;
        auto got = store.getRange(k, 0, kMaxRetiredObjectBytes + 1);
        if (!got.ok()) { if (got.status.code == Status::NotFound) continue; r.status = got.status; return r; }
        auto v = decodeRetired(got.value, d, crypto);
        if (v.ok()) r.value.retired[d] = v.value;
    }
    return r;
}

Result<bool> allComputersStamped(ObjectStore &store, const DriveCrypto *crypto, std::vector<DeviceId> *notStamped) {
    Result<bool> r;
    if (notStamped) notStamped->clear();
    JournalReader reader(store, crypto);
    auto devices = reader.devices();
    if (!devices.ok()) { r.status = devices.status; return r; }
    auto side = readSideRecords(store, crypto);
    if (!side.ok()) { r.status = side.status; return r; }
    std::set<DeviceId> all(devices.value.begin(), devices.value.end());
    all.insert(side.value.roster.begin(), side.value.roster.end());
    for (const auto &kv : side.value.stamps) all.insert(kv.first);
    bool every = true;
    for (const DeviceId &d : all) {
        StampFacts f;
        f.retired = side.value.retired.count(d) != 0;
        if (auto s = side.value.stamps.find(d); s != side.value.stamps.end()) f.stampSequence = s->second;
        auto highest = reader.highestSequence(d);
        if (!highest.ok()) { r.status = highest.status; return r; }
        f.highestKey = highest.value;
        if (f.highestKey == 0 && !side.value.roster.count(d) && !f.stampSequence) continue;   // a folder with no batch in it, and nobody names it
        if (f.highestKey != 0) {
            auto newest = reader.readAfter(d, f.highestKey - 1, 1);
            if (newest.ok() && newest.value.size() == 1) {
                f.newestReadable = true;
                f.newestVersion = newest.value[0].version;
            } else if (newest.status.code != Status::Corrupt && !newest.ok()) {
                r.status = newest.status;  // the bucket did not answer: no answer at all
                return r;
            }
        }
        if (!computerStamped(f)) {
            every = false;
            if (notStamped) notStamped->push_back(d);
        }
    }
    r.value = every;
    return r;
}

Status writeProtocolMarker(ObjectStore &store, const DriveCrypto *crypto) {
    Status s = store.putIfAbsent(kProtocolMarkerKey, markerBytes(crypto));
    return s.code == Status::Exists ? Status::good() : s;
}

Result<bool> readProtocolMarker(ObjectStore &store, const DriveCrypto *crypto) {
    Result<bool> r;
    auto got = store.getRange(kProtocolMarkerKey, 0, kMaxProtocolMarkerBytes + 1);
    if (got.status.code == Status::NotFound) return r;
    if (!got.ok()) { r.status = got.status; return r; }
    auto bad = [&](const char *m) { r.status = Status::error(Status::Corrupt, std::string("protocol marker: ") + m); return r; };
    if (got.value.size() > kMaxProtocolMarkerBytes) return bad("too long");
    Bytes plain;
    if (crypto) {
        const std::string key = kProtocolMarkerKey;
        Opened o = open(*crypto->ring, Purpose::Journals, got.value, Bytes(key.begin(), key.end()));
        if (!o.ok()) return bad("does not open");
        plain = std::move(o.data);
    } else {
        plain = std::move(got.value);
    }
    if (plain.size() != 12 || std::memcmp(plain.data(), kMarkerMagic, 8) != 0) return bad("wrong shape");
    uint32_t n = 0;
    for (int i = 0; i < 4; ++i) n |= uint32_t(plain[8 + size_t(i)]) << (8 * i);
    if (n != kProtocolNumber) return bad("wrong protocol number");
    r.value = true;
    return r;
}

}  // namespace jd
