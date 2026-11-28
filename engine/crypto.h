// The scrambling primitives of an encrypted drive. Every cipher, hash, and
// key-derivation call is libsodium's; nothing here is a cipher of our own.
// Layouts are described in docs/format.md ("Encryption").
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "fingerprint.h"
#include "store.h"

namespace jd {

// N secret bytes that wipe themselves when they go away. Moving leaves the
// source wiped; copying is refused, so a secret never spreads by accident.
template <size_t N>
class Secret {
public:
    Secret() { bytes_.fill(0); }
    Secret(const Secret &) = delete;
    Secret &operator=(const Secret &) = delete;
    Secret(Secret &&o) noexcept : bytes_(o.bytes_) { o.wipe(); }
    Secret &operator=(Secret &&o) noexcept {
        if (this != &o) { bytes_ = o.bytes_; o.wipe(); }
        return *this;
    }
    ~Secret() { wipe(); }
    uint8_t *data() { return bytes_.data(); }
    const uint8_t *data() const { return bytes_.data(); }
    static constexpr size_t size() { return N; }
    void wipe();
    bool operator==(const Secret &o) const;  // constant time

private:
    std::array<uint8_t, N> bytes_;
};

using SecretKey = Secret<32>;
using DriveId = std::array<uint8_t, 16>;

// The one key of a drive, its number, and the drive's id.
struct DriveKey {
    SecretKey key;
    uint32_t number = 1;
    DriveId driveId{};
    static DriveKey generate();            // random key and id, number 1
    DriveKey copy() const;                 // explicit, never by accident
};

// What a sealed object is for. The value is also the subkey id and the
// purpose byte that is authenticated.
enum class Purpose : uint8_t { Pieces = 1, Journals = 2, Fingerprints = 3, KeyObject = 4 };

SecretKey subkey(const DriveKey &k, Purpose p);

// The keys a reader can use, by key number. Version 1 only ever has number 1,
// but a reader picks the key by the number found in the object.
class Keyring {
public:
    explicit Keyring(const DriveId &id) : driveId_(id) {}
    const DriveId &driveId() const { return driveId_; }
    bool add(DriveKey &&k);  // false if the key belongs to another drive
    const DriveKey *find(uint32_t number) const;

private:
    DriveId driveId_;
    std::map<uint32_t, DriveKey> keys_;
};

constexpr size_t kSealOverhead = 4 + 4 + 24 + 16;

// Seals `plain` with the subkey for `purpose`. `associated` (an object's
// name, say) is authenticated, not stored: opening needs the same bytes.
Bytes seal(const DriveKey &k, Purpose purpose, const Bytes &plain, const Bytes &associated);

enum class OpenError { None, NotSealed, UnknownKey, Failed };
struct Opened {
    OpenError error = OpenError::None;
    Bytes data;
    bool ok() const { return error == OpenError::None; }
};
Opened open(const Keyring &ring, Purpose purpose, const Bytes &sealed, const Bytes &associated);
// The same for bytes that lie elsewhere (a piece inside a pack): nothing is copied first.
Opened open(const Keyring &ring, Purpose purpose, const uint8_t *sealed, size_t size, const Bytes &associated);

namespace testing {
// For known-answer tests only: seal with a chosen nonce.
Bytes sealWithNonce(const DriveKey &k, Purpose purpose, const Bytes &plain, const Bytes &associated,
                    const std::array<uint8_t, 24> &nonce);
}

// HMAC-SHA-256 of a piece under the fingerprints subkey: 32 bytes, same shape
// as the plain fingerprint of an unencrypted drive.
Fingerprint keyedFingerprint(const DriveKey &k, const uint8_t *data, size_t size);

// Passphrase to key: Argon2id. These come from a bucket, so they are checked.
struct PassphraseParams {
    uint32_t passes = 3;
    uint64_t memoryBytes = 256ull << 20;
    static constexpr uint32_t kMaxPasses = 8;
    static constexpr uint64_t kMaxMemoryBytes = 1ull << 30;
    bool acceptable() const;  // within libsodium's minimums and our maximums
};
constexpr size_t kSaltBytes = 16;
struct DerivedKey {
    bool ok = false;
    SecretKey key;
};
DerivedKey keyFromPassphrase(const std::string &passphrase, const std::array<uint8_t, kSaltBytes> &salt,
                             const PassphraseParams &p);

// The recovery key: 32 random bytes shown as text.
using RecoverySecret = Secret<32>;
RecoverySecret newRecoverySecret();
std::string recoveryText(const RecoverySecret &s);
enum class RecoveryParse { Ok, BadLength, BadCharacter, CheckFailed };
RecoveryParse parseRecoveryText(const std::string &text, RecoverySecret &out);
SecretKey lockKeyFromRecovery(const RecoverySecret &s);

void randomBytes(uint8_t *out, size_t n);

namespace testing {
// How many Argon2id derivations keyFromPassphrase has run in this process (tests read the difference).
uint64_t &derivationCount();
}

}  // namespace jd
