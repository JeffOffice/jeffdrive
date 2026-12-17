#include "protocol.h"
#include <cstring>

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

Result<bool> allComputersStamped(ObjectStore &store, const DriveCrypto *crypto, std::vector<DeviceId> *notStamped) {
    Result<bool> r;
    if (notStamped) notStamped->clear();
    JournalReader reader(store, crypto);
    auto devices = reader.devices();
    if (!devices.ok()) { r.status = devices.status; return r; }
    bool all = true;
    for (const DeviceId &d : devices.value) {
        auto highest = reader.highestSequence(d);
        if (!highest.ok()) { r.status = highest.status; return r; }
        if (highest.value == 0) continue;  // no batch: nothing was written
        auto newest = reader.readAfter(d, highest.value - 1, 1);
        bool stamped = false;
        if (newest.ok() && newest.value.size() == 1) {
            stamped = isStamped(newest.value[0].version);
        } else if (newest.status.code != Status::Corrupt && !newest.ok()) {
            r.status = newest.status;  // the bucket did not answer: no answer at all
            return r;
        }
        if (!stamped) {
            all = false;
            if (notStamped) notStamped->push_back(d);
        }
    }
    r.value = all;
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
