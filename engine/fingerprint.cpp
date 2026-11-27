#include "fingerprint.h"
#include <sodium/crypto_hash_sha256.h>

namespace jd {

Fingerprint fingerprint(const uint8_t *data, size_t size) {
    Fingerprint f;
    // libsodium accepts a null pointer only with size 0, which is our empty case.
    static const uint8_t none = 0;
    crypto_hash_sha256(f.data(), data ? data : &none, size);
    return f;
}

std::string toHex(const Fingerprint &f) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(f.size() * 2);
    for (uint8_t b : f) {
        s.push_back(digits[b >> 4]);
        s.push_back(digits[b & 15]);
    }
    return s;
}

}  // namespace jd
