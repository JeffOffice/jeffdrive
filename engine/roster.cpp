#include "roster.h"
#include <cstring>

namespace jd {

namespace {
constexpr uint8_t kRosterMagic[8] = {'J', 'D', 'R', 'O', 'S', 'T', 0x1A, '\n'};
}

std::string rosterKey(uint64_t number) {
    std::string digits = std::to_string(number);
    if (digits.size() < kRosterDigits) digits.insert(0, kRosterDigits - digits.size(), '0');
    return std::string(kRosterPrefix) + digits;
}

Bytes encodeRosterEntry(const DeviceId &d, uint64_t number, const DriveCrypto *crypto) {
    Bytes o(kRosterMagic, kRosterMagic + 8);
    o.insert(o.end(), d.begin(), d.end());
    if (!crypto) return o;
    const std::string key = rosterKey(number);
    return seal(*crypto->key, Purpose::Journals, o, Bytes(key.begin(), key.end()));
}

Result<DeviceId> decodeRosterEntry(const Bytes &bytes, uint64_t number, const DriveCrypto *crypto) {
    Result<DeviceId> r;
    auto bad = [&](const char *m) { r.status = Status::error(Status::Corrupt, std::string("roster entry: ") + m); return r; };
    Bytes plain;
    if (crypto) {
        const std::string key = rosterKey(number);
        Opened o = open(*crypto->ring, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
        if (!o.ok()) return bad("does not open");
        plain = std::move(o.data);
    } else {
        plain = bytes;
    }
    if (plain.size() != 8 + 16 || std::memcmp(plain.data(), kRosterMagic, 8) != 0) return bad("wrong shape");
    std::memcpy(r.value.data(), plain.data() + 8, 16);
    return r;
}

}  // namespace jd
