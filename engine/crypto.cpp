#include "crypto.h"
#include <sodium/core.h>
#include <sodium/crypto_aead_xchacha20poly1305.h>
#include <sodium/crypto_auth_hmacsha256.h>
#include <sodium/crypto_kdf.h>
#include <sodium/crypto_pwhash.h>
#include <sodium/randombytes.h>
#include <sodium/utils.h>
#include <cstdlib>
#include <cstring>

namespace jd {

namespace {

// libsodium that cannot start must never be skipped past: nothing here works without it.
void ensureSodium() {
    static const int ok = sodium_init();
    if (ok < 0) std::abort();
}

constexpr char kContext[8] = {'J', 'e', 'f', 'f', 'D', 'r', 'i', 'v'};
constexpr char kRecoveryContext[8] = {'J', 'e', 'f', 'f', 'R', 'c', 'v', 'r'};
constexpr uint8_t kMagic[4] = {'J', 'D', 'S', '1'};
constexpr size_t kNonceBytes = 24;

void putU32(Bytes &b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
}

// driveId, key number, purpose, then the caller's bytes.
Bytes associatedData(const DriveId &id, uint32_t number, Purpose p, const Bytes &extra) {
    Bytes ad(id.begin(), id.end());
    putU32(ad, number);
    ad.push_back(uint8_t(p));
    ad.insert(ad.end(), extra.begin(), extra.end());
    return ad;
}

Bytes sealImpl(const DriveKey &k, Purpose purpose, const Bytes &plain, const Bytes &associated,
               const uint8_t *nonce) {
    ensureSodium();
    SecretKey sk = subkey(k, purpose);
    Bytes ad = associatedData(k.driveId, k.number, purpose, associated);
    Bytes out(kMagic, kMagic + 4);
    putU32(out, k.number);
    out.insert(out.end(), nonce, nonce + kNonceBytes);
    size_t head = out.size();
    out.resize(head + plain.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long clen = 0;
    // These calls only fail on a broken library; there is no way to hand back an error from here, and
    // carrying on would write an object that is not sealed, so stop.
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(out.data() + head, &clen, plain.data(), plain.size(), ad.data(),
                                                   ad.size(), nullptr, nonce, sk.data()) != 0)
        std::abort();
    out.resize(head + size_t(clen));
    return out;
}

const char kAlphabet[] = "123456789ABCDEFGHJKMNPQRSTUVWXYZ";
constexpr size_t kPayloadChars = 52;  // 260 bits for 256
constexpr size_t kRecoveryChars = kPayloadChars + 2;

// Two characters (10 bits): the weighted sum of the payload's values mod 1021
// (a prime). Any one wrong character, and any two neighbors swapped, change it.
uint32_t recoveryCheck(const uint8_t *values) {
    uint32_t sum = 0;
    for (size_t i = 0; i < kPayloadChars; ++i) sum += uint32_t(values[i]) * uint32_t(i + 1);
    return sum % 1021;
}

}  // namespace

template <size_t N>
void Secret<N>::wipe() {
    sodium_memzero(bytes_.data(), N);
}
template <size_t N>
bool Secret<N>::operator==(const Secret &o) const {
    return sodium_memcmp(bytes_.data(), o.bytes_.data(), N) == 0;
}
template class Secret<32>;

void randomBytes(uint8_t *out, size_t n) {
    ensureSodium();
    randombytes_buf(out, n);
}

DriveKey DriveKey::generate() {
    DriveKey k;
    randomBytes(k.key.data(), 32);
    randomBytes(k.driveId.data(), k.driveId.size());
    return k;
}

DriveKey DriveKey::copy() const {
    DriveKey c;
    std::memcpy(c.key.data(), key.data(), 32);
    c.number = number;
    c.driveId = driveId;
    return c;
}

SecretKey subkey(const DriveKey &k, Purpose p) {
    ensureSodium();
    SecretKey out;
    if (crypto_kdf_derive_from_key(out.data(), 32, uint64_t(p), kContext, k.key.data()) != 0) std::abort();
    return out;
}

bool Keyring::add(DriveKey &&k) {
    if (k.driveId != driveId_) return false;
    uint32_t n = k.number;
    keys_.erase(n);
    keys_.emplace(n, std::move(k));
    return true;
}

const DriveKey *Keyring::find(uint32_t number) const {
    auto it = keys_.find(number);
    return it == keys_.end() ? nullptr : &it->second;
}

Bytes seal(const DriveKey &k, Purpose purpose, const Bytes &plain, const Bytes &associated) {
    uint8_t nonce[kNonceBytes];
    randomBytes(nonce, sizeof nonce);
    return sealImpl(k, purpose, plain, associated, nonce);
}

namespace testing {
Bytes sealWithNonce(const DriveKey &k, Purpose purpose, const Bytes &plain, const Bytes &associated,
                    const std::array<uint8_t, 24> &nonce) {
    return sealImpl(k, purpose, plain, associated, nonce.data());
}
}  // namespace testing

Opened open(const Keyring &ring, Purpose purpose, const Bytes &sealed, const Bytes &associated) {
    return open(ring, purpose, sealed.data(), sealed.size(), associated);
}

Opened open(const Keyring &ring, Purpose purpose, const uint8_t *sealed, size_t size, const Bytes &associated) {
    ensureSodium();
    Opened r;
    if (size < kSealOverhead || std::memcmp(sealed, kMagic, 4) != 0) {
        r.error = OpenError::NotSealed;
        return r;
    }
    uint32_t number = 0;
    for (int i = 0; i < 4; ++i) number |= uint32_t(sealed[4 + i]) << (8 * i);
    const DriveKey *k = ring.find(number);
    if (!k) {
        r.error = OpenError::UnknownKey;
        return r;
    }
    SecretKey sk = subkey(*k, purpose);
    Bytes ad = associatedData(ring.driveId(), number, purpose, associated);
    const uint8_t *nonce = sealed + 8;
    const uint8_t *c = sealed + 8 + kNonceBytes;
    size_t clen = size - 8 - kNonceBytes;
    r.data.resize(clen - crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long mlen = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(r.data.data(), &mlen, nullptr, c, clen, ad.data(), ad.size(),
                                                   nonce, sk.data()) != 0) {
        r.data.clear();
        r.error = OpenError::Failed;
        return r;
    }
    r.data.resize(size_t(mlen));
    return r;
}

Fingerprint keyedFingerprint(const DriveKey &k, const uint8_t *data, size_t size) {
    ensureSodium();
    static const uint8_t none = 0;
    SecretKey sk = subkey(k, Purpose::Fingerprints);
    Fingerprint f;
    if (crypto_auth_hmacsha256(f.data(), data ? data : &none, size, sk.data()) != 0) std::abort();
    return f;
}

bool PassphraseParams::acceptable() const {
    return passes >= crypto_pwhash_argon2id_OPSLIMIT_MIN && passes <= kMaxPasses &&
           memoryBytes >= crypto_pwhash_argon2id_MEMLIMIT_MIN && memoryBytes <= kMaxMemoryBytes;
}

namespace testing {
uint64_t &derivationCount() {
    static uint64_t n = 0;
    return n;
}
}  // namespace testing

DerivedKey keyFromPassphrase(const std::string &passphrase, const std::array<uint8_t, kSaltBytes> &salt,
                             const PassphraseParams &p) {
    ensureSodium();
    DerivedKey d;
    if (!p.acceptable()) return d;
    ++testing::derivationCount();
    d.ok = crypto_pwhash(d.key.data(), 32, passphrase.data(), passphrase.size(), salt.data(), p.passes,
                         size_t(p.memoryBytes), crypto_pwhash_ALG_ARGON2ID13) == 0;
    return d;
}

RecoverySecret newRecoverySecret() {
    RecoverySecret s;
    randomBytes(s.data(), 32);
    return s;
}

std::string recoveryText(const RecoverySecret &s) {
    uint8_t values[kPayloadChars];
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (size_t i = 0; i < 32; ++i) {
        acc = (acc << 8) | s.data()[i];
        bits += 8;
        while (bits >= 5) {
            values[n++] = uint8_t((acc >> (bits - 5)) & 31);
            bits -= 5;
        }
    }
    if (bits > 0) values[n++] = uint8_t((acc << (5 - bits)) & 31);
    uint32_t check = recoveryCheck(values);
    std::string chars;
    chars.reserve(kRecoveryChars);  // so that wiping it wipes the only copy
    for (size_t i = 0; i < kPayloadChars; ++i) chars.push_back(kAlphabet[values[i]]);
    chars.push_back(kAlphabet[check >> 5]);
    chars.push_back(kAlphabet[check & 31]);
    std::string out;
    for (size_t i = 0; i < chars.size(); ++i) {
        if (i && i % 4 == 0) out.push_back('-');
        out.push_back(chars[i]);
    }
    sodium_memzero(values, sizeof values);
    sodium_memzero(&chars[0], chars.size());
    return out;
}

namespace {
RecoveryParse parseValues(const std::string &text, uint8_t *values, RecoverySecret &out);
}

RecoveryParse parseRecoveryText(const std::string &text, RecoverySecret &out) {
    uint8_t values[kRecoveryChars];
    RecoveryParse r = parseValues(text, values, out);
    sodium_memzero(values, sizeof values);
    return r;
}

namespace {
RecoveryParse parseValues(const std::string &text, uint8_t *values, RecoverySecret &out) {
    size_t n = 0;
    bool badChar = false;
    for (char ch : text) {
        if (ch == ' ' || ch == '-' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        char up = (ch >= 'a' && ch <= 'z') ? char(ch - 'a' + 'A') : ch;
        const char *at = up ? std::strchr(kAlphabet, up) : nullptr;
        if (!at) badChar = true;
        if (n < kRecoveryChars) values[n] = at ? uint8_t(at - kAlphabet) : 0;
        ++n;
    }
    if (n != kRecoveryChars) return RecoveryParse::BadLength;
    if (badChar) return RecoveryParse::BadCharacter;
    uint32_t check = (uint32_t(values[kPayloadChars]) << 5) | values[kPayloadChars + 1];
    if (check != recoveryCheck(values)) return RecoveryParse::CheckFailed;
    uint8_t bytes[32];
    uint32_t acc = 0;
    int bits = 0;
    size_t b = 0;
    for (size_t i = 0; i < kPayloadChars; ++i) {
        acc = (acc << 5) | values[i];
        bits += 5;
        if (bits >= 8 && b < 32) {
            bytes[b++] = uint8_t((acc >> (bits - 8)) & 255);
            bits -= 8;
        }
    }
    if (bits > 0 && (acc & ((1u << bits) - 1)) != 0) return RecoveryParse::CheckFailed;  // padding must be zero
    std::memcpy(out.data(), bytes, 32);
    sodium_memzero(bytes, sizeof bytes);
    return RecoveryParse::Ok;
}
}  // namespace

SecretKey lockKeyFromRecovery(const RecoverySecret &s) {
    ensureSodium();
    SecretKey out;
    if (crypto_kdf_derive_from_key(out.data(), 32, 1, kRecoveryContext, s.data()) != 0) std::abort();
    return out;
}

}  // namespace jd
