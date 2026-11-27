// The fingerprint of a piece: today the SHA-256 of its bytes. Callers go
// through this header only, so step 2 can switch to a keyed fingerprint
// (SHA-256 mixed with the drive key) without touching them.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace jd {

using Fingerprint = std::array<uint8_t, 32>;

Fingerprint fingerprint(const uint8_t *data, size_t size);
std::string toHex(const Fingerprint &f);

}  // namespace jd
