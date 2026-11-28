// What the pack layer needs to know about an encrypted drive: the opened keys
// and the key to seal with. A null pointer to this means a plain drive.
#pragma once
#include <memory>
#include "crypto.h"
#include "fingerprint.h"

namespace jd {

struct DriveCrypto {
    const Keyring *ring = nullptr;  // finds the key named in a sealed object
    const DriveKey *key = nullptr;  // seals new objects and makes fingerprints
};

// An opened encrypted drive that owns its key and ring, so a holder can keep
// the DriveCrypto pointers valid for as long as it needs them.
class OwnedCrypto {
public:
    // `keySequence` is the sequence of the key object the drive was opened with (0: not known).
    static std::shared_ptr<const OwnedCrypto> make(const DriveKey &k, uint64_t keySequence = 0) {
        std::shared_ptr<OwnedCrypto> o(new OwnedCrypto(k));
        o->keySequence_ = keySequence;
        return o;
    }
    uint64_t keySequence() const { return keySequence_; }
    const DriveCrypto *crypto() const { return &dc_; }
    const DriveId &driveId() const { return key_.driveId; }
    OwnedCrypto(const OwnedCrypto &) = delete;
    OwnedCrypto &operator=(const OwnedCrypto &) = delete;

private:
    explicit OwnedCrypto(const DriveKey &k) : key_(k.copy()), ring_(k.driveId) {
        ring_.add(k.copy());
        dc_.ring = &ring_;
        dc_.key = &key_;
    }
    uint64_t keySequence_ = 0;
    DriveKey key_;
    Keyring ring_;
    DriveCrypto dc_;
};

// A piece's fingerprint on this drive: keyed on an encrypted drive, plain SHA-256 otherwise.
inline Fingerprint pieceFingerprint(const DriveCrypto *c, const uint8_t *data, size_t size) {
    return c ? keyedFingerprint(*c->key, data, size) : fingerprint(data, size);
}

}  // namespace jd
