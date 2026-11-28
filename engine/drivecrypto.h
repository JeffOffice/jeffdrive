// What the pack layer needs to know about an encrypted drive: the opened keys
// and the key to seal with. A null pointer to this means a plain drive.
#pragma once
#include "crypto.h"
#include "fingerprint.h"

namespace jd {

struct DriveCrypto {
    const Keyring *ring = nullptr;  // finds the key named in a sealed object
    const DriveKey *key = nullptr;  // seals new objects and makes fingerprints
};

// A piece's fingerprint on this drive: keyed on an encrypted drive, plain SHA-256 otherwise.
inline Fingerprint pieceFingerprint(const DriveCrypto *c, const uint8_t *data, size_t size) {
    return c ? keyedFingerprint(*c->key, data, size) : fingerprint(data, size);
}

}  // namespace jd
