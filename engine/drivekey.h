// The key object: one small object in the bucket that describes the drive and
// holds the drive key under a list of locks. See docs/format.md.
#pragma once
#include <optional>
#include <string>
#include <vector>
#include "crypto.h"
#include "store.h"

namespace jd {

constexpr size_t kMaxLocks = 64;
// The format version of a key object (docs/format.md, "The key object"). A build writes this one, reads from the oldest
// up to it, and refuses a higher one (Unsupported). Version 2 is the version that locks out builds that know nothing of
// cleanup of old versions: they read only version 1.
constexpr uint16_t kKeyObjectVersion = 2;
constexpr uint16_t kKeyObjectOldestVersion = 1;
// Version 1 writes exactly one passphrase lock; an object with more than this is damaged.
constexpr size_t kMaxPassphraseLocks = 2;
// Argon2id runs a reader may spend in one open call, across every object it examines.
constexpr int kMaxDerivationsPerOpen = 2;
// An open call looks at this many key objects at most, the highest sequences first.
constexpr size_t kMaxKeyObjectsExamined = 16;
constexpr size_t kMaxKeyObjectBytes = 64 * 1024;
// The message of an Unsupported answer: an object made by a newer version of this program.
constexpr char kNewerDriveText[] = "This drive was set up by a newer JeffDrive. Update JeffDrive to open it.";
enum LockType : uint8_t { LockPassphrase = 1, LockRecovery = 2 };

enum class KeyError {
    None,
    NoKeyObject,       // the bucket has no usable key object
    WrongSecret,       // the passphrase or recovery key does not open its lock
    NoSuchLock,        // the object has no lock of that kind
    Damaged,           // the object (or its lock list) is not as written
    Unsupported,       // made by a newer version
    BadRecoveryText,   // typed recovery key fails its check
    BadParams,         // key-stretching parameters out of bounds
    NotEncrypted,      // opened with a secret, but the current key object says "encryption: none"
    IsEncrypted,       // openUnencryptedDrive on a drive whose key object holds keys
    Store,             // the bucket failed
};

struct OpenedDrive {
    bool encrypted = false;
    DriveKey key;                    // unused when not encrypted
    DriveId driveId{};
    uint64_t sequence = 0;
    std::string name;
    Bytes object;                    // the current object, as stored
    std::vector<std::string> skipped;  // higher objects that were damaged
};

struct KeyResult {
    KeyError error = KeyError::None;
    std::string message;
    OpenedDrive drive;
    bool upgraded = false;   // upgradeKeyObject wrote a new object
    std::string recoveryText;        // create and newRecoveryKey only
    bool ok() const { return error == KeyError::None; }
};

// A new encrypted drive: writes keys/000000000001-<random>.
KeyResult createEncryptedDrive(ObjectStore &s, const std::string &passphrase,
                               const PassphraseParams &params = {});
// A new drive with encryption off: an object with no locks and no key.
KeyResult createUnencryptedDrive(ObjectStore &s);
// A secret opens only an encrypted drive: a key object that says "none" is
// NotEncrypted (anyone who can write to the bucket could plant one), never success.
KeyResult openWithPassphrase(ObjectStore &s, const std::string &passphrase);
KeyResult openWithRecoveryKey(ObjectStore &s, const std::string &text);
// Writes a new object (next sequence), then deletes the older ones.
// The explicit call for a drive made with encryption off; IsEncrypted if the object holds keys.
KeyResult openUnencryptedDrive(ObjectStore &s);
KeyResult changePassphrase(ObjectStore &s, OpenedDrive &d, const std::string &newPassphrase,
                           const PassphraseParams &params = {});
KeyResult newRecoveryKey(ObjectStore &s, OpenedDrive &d);

// Brings the drive's key object to the version this build writes. Only the newest object is looked at. For one of an older
// version that is read whole (and, on an encrypted drive, checks under `key`) it writes the next sequence (the locks copied
// byte for byte, signed again on an encrypted drive) and removes the older objects that are this drive's and check, and says
// `upgraded`; for one that is current it changes nothing (but removes such an older object an earlier stop left behind). A
// newest object of a higher version is Unsupported (kNewerDriveText) and nothing is written. If another object appears at the
// new sequence or above while it works, nothing is kept of what it wrote, nothing is removed, and it is not an error (the next
// open tries again). A newest object that is damaged, unreadable, or not made under `key` is never touched, and nothing below
// it is looked at. `key` is the opened drive key of an encrypted drive, null for a plain one; a plain drive with no key object
// gets one whose id and name come from nothing random, so two computers make the same one. `drive` is the current object
// after the call.
KeyResult upgradeKeyObject(ObjectStore &s, const DriveKey *key);

std::string keyObjectName(uint64_t sequence, const std::array<uint8_t, 8> &random);

namespace testing {
// For tests: open as a build that knows key object versions only up to `knownVersion`.
KeyResult openWithPassphraseAs(ObjectStore &s, const std::string &passphrase, uint16_t knownVersion);
KeyResult openUnencryptedDriveAs(ObjectStore &s, uint16_t knownVersion);
// For tests: appends the tag (subkey 4) to a key object body.
Bytes signKeyObject(const DriveKey &k, const Bytes &body);
}

}  // namespace jd
