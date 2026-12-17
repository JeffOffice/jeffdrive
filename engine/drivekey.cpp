#include "drivekey.h"
#include "fingerprint.h"
#include <sodium/core.h>
#include <sodium/crypto_aead_xchacha20poly1305.h>
#include <sodium/crypto_auth_hmacsha256.h>
#include <sodium/crypto_kdf.h>
#include <sodium/crypto_pwhash.h>
#include <sodium/randombytes.h>
#include <sodium/utils.h>
#include <algorithm>
#include <cstring>
#include <map>

namespace jd {

namespace {

constexpr uint8_t kMagic[4] = {'J', 'D', 'K', 'O'};
constexpr size_t kHeaderBytes = 41;
constexpr size_t kTagBytes = 32;
constexpr size_t kNonceBytes = 24;
constexpr size_t kSealedKeyBytes = 32 + 16;
constexpr size_t kPassphraseBody = kSaltBytes + 4 + 8 + kNonceBytes + kSealedKeyBytes;
constexpr size_t kRecoveryBody = kNonceBytes + kSealedKeyBytes;
constexpr char kPrefix[] = "keys/";

void putU16(Bytes &b, uint32_t v) { for (int i = 0; i < 2; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void putU32(Bytes &b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void putU64(Bytes &b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i))); }
uint64_t getLE(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}

KeyResult fail(KeyError e, std::string m) {
    KeyResult r;
    r.error = e;
    r.message = std::move(m);
    return r;
}

struct Lock {
    uint8_t type;
    size_t bodyAt;
    size_t bodyLen;
    size_t start;  // offset of the type byte
};

struct Parsed {
    bool encrypted = false;
    DriveId driveId{};
    uint32_t number = 0;
    uint64_t sequence = 0;
    std::vector<Lock> locks;
    size_t passphraseLocks = 0;
};

// Returns None, Damaged, or Unsupported.
KeyError parse(const Bytes &o, Parsed &p, uint16_t knownVersion = kKeyObjectVersion) {
    if (o.size() > kMaxKeyObjectBytes || o.size() < kHeaderBytes) return KeyError::Damaged;
    if (std::memcmp(o.data(), kMagic, 4) != 0) return KeyError::Damaged;
    const uint64_t version = getLE(&o[4], 2);
    if (version < kKeyObjectOldestVersion) return KeyError::Damaged;   // (no build ever wrote version 0: it is not "newer")
    if (version > knownVersion) return KeyError::Unsupported;
    uint8_t mode = o[6];
    if (mode > 1) return KeyError::Unsupported;
    if (getLE(&o[7], 4) != 0) return KeyError::Unsupported;
    std::memcpy(p.driveId.data(), &o[11], 16);
    p.number = uint32_t(getLE(&o[27], 4));
    size_t count = size_t(getLE(&o[31], 2));
    p.sequence = getLE(&o[33], 8);
    p.encrypted = mode == 1;
    if (count > kMaxLocks) return KeyError::Damaged;
    if (!p.encrypted && (count != 0 || o.size() != kHeaderBytes)) return KeyError::Damaged;
    size_t at = kHeaderBytes;
    for (size_t i = 0; i < count; ++i) {
        if (o.size() - at < 5) return KeyError::Damaged;
        Lock l;
        l.start = at;
        l.type = o[at];
        l.bodyLen = size_t(getLE(&o[at + 1], 4));
        l.bodyAt = at + 5;
        if (l.bodyLen > o.size() - l.bodyAt) return KeyError::Damaged;
        if (l.type == LockPassphrase && l.bodyLen != kPassphraseBody) return KeyError::Damaged;
        if (l.type == LockRecovery && l.bodyLen != kRecoveryBody) return KeyError::Damaged;
        if (l.type == LockPassphrase && ++p.passphraseLocks > kMaxPassphraseLocks) return KeyError::Damaged;
        p.locks.push_back(l);
        at = l.bodyAt + l.bodyLen;
    }
    if (p.encrypted && o.size() - at != kTagBytes) return KeyError::Damaged;
    if (p.encrypted && p.number == 0) return KeyError::Damaged;
    if (!p.encrypted && p.number != 0) return KeyError::Damaged;  // "none" has no key
    return KeyError::None;
}

Bytes lockAssociated(const DriveId &id, uint32_t number, uint8_t type) {
    Bytes ad(id.begin(), id.end());
    putU32(ad, number);
    ad.push_back(type);
    return ad;
}

bool sealDriveKey(Bytes &out, const SecretKey &lockKey, const DriveKey &dk, uint8_t type) {
    uint8_t nonce[kNonceBytes];
    randomBytes(nonce, sizeof nonce);
    Bytes ad = lockAssociated(dk.driveId, dk.number, type);
    out.insert(out.end(), nonce, nonce + kNonceBytes);
    size_t at = out.size();
    out.resize(at + kSealedKeyBytes);
    unsigned long long n = 0;
    return crypto_aead_xchacha20poly1305_ietf_encrypt(out.data() + at, &n, dk.key.data(), 32, ad.data(), ad.size(),
                                                      nullptr, nonce, lockKey.data()) == 0;
}

bool openDriveKey(const uint8_t *nonceAndSealed, const SecretKey &lockKey, const DriveId &id, uint32_t number,
                  uint8_t type, SecretKey &out) {
    Bytes ad = lockAssociated(id, number, type);
    unsigned long long n = 0;
    return crypto_aead_xchacha20poly1305_ietf_decrypt(out.data(), &n, nullptr, nonceAndSealed + kNonceBytes,
                                                      kSealedKeyBytes, ad.data(), ad.size(), nonceAndSealed,
                                                      lockKey.data()) == 0;
}

// A whole lock (type, length, body) for a passphrase.
Bytes passphraseLock(const DriveKey &dk, const std::string &passphrase, const PassphraseParams &params, bool &ok) {
    std::array<uint8_t, kSaltBytes> salt;
    randomBytes(salt.data(), salt.size());
    DerivedKey d = keyFromPassphrase(passphrase, salt, params);
    ok = d.ok;
    Bytes body(salt.begin(), salt.end());
    putU32(body, params.passes);
    putU64(body, params.memoryBytes);
    if (d.ok) ok = sealDriveKey(body, d.key, dk, LockPassphrase);
    Bytes lock{LockPassphrase};
    putU32(lock, uint32_t(body.size()));
    lock.insert(lock.end(), body.begin(), body.end());
    return lock;
}

// Empty if the lock could not be sealed.
Bytes recoveryLock(const DriveKey &dk, const RecoverySecret &secret) {
    Bytes body;
    if (!sealDriveKey(body, lockKeyFromRecovery(secret), dk, LockRecovery)) return {};
    Bytes lock{LockRecovery};
    putU32(lock, uint32_t(body.size()));
    lock.insert(lock.end(), body.begin(), body.end());
    return lock;
}

Bytes header(bool encrypted, const DriveId &id, uint32_t number, size_t locks, uint64_t sequence) {
    Bytes o(kMagic, kMagic + 4);
    putU16(o, kKeyObjectVersion);
    o.push_back(encrypted ? 1 : 0);
    putU32(o, 0);
    o.insert(o.end(), id.begin(), id.end());
    putU32(o, number);
    putU16(o, uint32_t(locks));
    putU64(o, sequence);
    return o;
}

// Empty if the tag could not be made.
Bytes tagOf(const DriveKey &dk, const uint8_t *data, size_t n) {
    SecretKey k = subkey(dk, Purpose::KeyObject);
    Bytes t(kTagBytes);
    if (crypto_auth_hmacsha256(t.data(), data, n, k.data()) != 0) return {};
    return t;
}

bool tagChecks(const DriveKey &dk, const Bytes &o) {
    SecretKey k = subkey(dk, Purpose::KeyObject);
    return crypto_auth_hmacsha256_verify(o.data() + o.size() - kTagBytes, o.data(), o.size() - kTagBytes,
                                         k.data()) == 0;
}

struct Name {
    uint64_t sequence;
    std::string key;
};

bool parseName(const std::string &key, uint64_t &seq) {
    if (key.size() != 5 + 12 + 1 + 16 || key.compare(0, 5, kPrefix) != 0 || key[17] != '-') return false;
    seq = 0;
    for (size_t i = 5; i < 17; ++i) {
        if (key[i] < '0' || key[i] > '9') return false;
        seq = seq * 10 + uint64_t(key[i] - '0');
    }
    for (size_t i = 18; i < key.size(); ++i)
        if (!((key[i] >= '0' && key[i] <= '9') || (key[i] >= 'a' && key[i] <= 'f'))) return false;
    return true;
}

// All key object names, newest first (highest sequence, then name).
bool listNames(ObjectStore &s, std::vector<Name> &out, KeyResult &err) {
    std::string after;
    for (;;) {
        auto page = s.list(kPrefix, after, 1000);
        if (!page.ok()) { err = fail(KeyError::Store, page.status.message); return false; }
        if (page.value.empty()) break;
        for (const std::string &k : page.value) {
            uint64_t seq;
            if (parseName(k, seq)) out.push_back({seq, k});
        }
        after = page.value.back();
    }
    std::sort(out.begin(), out.end(), [](const Name &a, const Name &b) {
        return a.sequence != b.sequence ? a.sequence > b.sequence : a.key > b.key;
    });
    return true;
}

struct Secretish {
    bool recovery = false;
    bool plainOnly = false;
    uint16_t knownVersion = kKeyObjectVersion;  // lowered by tests, to act as an older build
    std::string passphrase;
    RecoverySecret recoverySecret;
};

// What one open call may spend on Argon2id, whatever the objects in the bucket say: each distinct
// (salt, parameters) once, and kMaxDerivationsPerOpen in all.
struct Stretching {
    int runs = 0;
    std::map<Bytes, SecretKey> done;
};

// Opens one object with the given secret. On success fills drive.
KeyError openObject(const Bytes &o, uint64_t nameSequence, const Secretish &how, Stretching &stretch,
                    OpenedDrive &drive) {
    Parsed p;
    KeyError e = parse(o, p, how.knownVersion);
    if (e != KeyError::None) return e;
    // The sequence is also inside the object (and under the tag), so a copy under a higher name is damaged.
    if (p.sequence != nameSequence) return KeyError::Damaged;
    drive.driveId = p.driveId;
    if (!p.encrypted) {
        if (!how.plainOnly) return KeyError::NotEncrypted;
        drive.encrypted = false;
        return KeyError::None;
    }
    if (how.plainOnly) return KeyError::IsEncrypted;
    bool sawLock = false;
    for (const Lock &l : p.locks) {
        if (l.type != (how.recovery ? LockRecovery : LockPassphrase)) continue;
        sawLock = true;
        SecretKey lockKey;
        const uint8_t *nonceAt;
        if (how.recovery) {
            lockKey = lockKeyFromRecovery(how.recoverySecret);
            nonceAt = &o[l.bodyAt];
        } else {
            std::array<uint8_t, kSaltBytes> salt;
            std::memcpy(salt.data(), &o[l.bodyAt], kSaltBytes);
            PassphraseParams params;
            params.passes = uint32_t(getLE(&o[l.bodyAt + kSaltBytes], 4));
            params.memoryBytes = getLE(&o[l.bodyAt + kSaltBytes + 4], 8);
            if (!params.acceptable()) return KeyError::BadParams;
            const Bytes id(&o[l.bodyAt], &o[l.bodyAt] + kSaltBytes + 12);
            auto have = stretch.done.find(id);
            if (have == stretch.done.end()) {
                if (stretch.runs >= kMaxDerivationsPerOpen) return KeyError::Damaged;  // out of budget: skipped
                ++stretch.runs;
                DerivedKey d = keyFromPassphrase(how.passphrase, salt, params);
                if (!d.ok) return KeyError::BadParams;
                have = stretch.done.emplace(id, std::move(d.key)).first;
            }
            std::memcpy(lockKey.data(), have->second.data(), 32);
            nonceAt = &o[l.bodyAt + kSaltBytes + 12];
        }
        DriveKey dk;
        dk.driveId = p.driveId;
        dk.number = p.number;
        if (!openDriveKey(nonceAt, lockKey, p.driveId, p.number, l.type, dk.key)) continue;
        if (!tagChecks(dk, o)) return KeyError::Damaged;
        drive.encrypted = true;
        drive.key = std::move(dk);
        return KeyError::None;
    }
    return sawLock ? KeyError::WrongSecret : KeyError::NoSuchLock;
}

KeyResult openAny(ObjectStore &s, const Secretish &how) {
    KeyResult err;
    std::vector<Name> names;
    if (!listNames(s, names, err)) return err;
    std::vector<std::string> skipped;
    Stretching stretch;
    size_t examined = 0;
    for (const Name &n : names) {
        if (++examined > kMaxKeyObjectsExamined) break;
        auto got = s.getRange(n.key, 0, kMaxKeyObjectBytes + 1);
        if (!got.ok()) return fail(KeyError::Store, got.status.message);
        OpenedDrive d;
        KeyError e = openObject(got.value, n.sequence, how, stretch, d);
        if (e == KeyError::Damaged) {
            skipped.push_back(n.key);
            continue;
        }
        if (e == KeyError::WrongSecret)
            return fail(e, "the newest key object in the bucket does not open with this passphrase or recovery key");
        if (e == KeyError::Unsupported) return fail(e, kNewerDriveText);
        if (e != KeyError::None) return fail(e, n.key);
        d.sequence = n.sequence;
        d.name = n.key;
        d.object = std::move(got.value);
        d.skipped = std::move(skipped);
        KeyResult r;
        r.drive = std::move(d);
        return r;
    }
    KeyResult r = fail(KeyError::NoKeyObject, "no usable key object");
    r.drive.skipped = std::move(skipped);
    return r;
}

std::array<uint8_t, 8> randomName() {
    std::array<uint8_t, 8> r;
    randomBytes(r.data(), r.size());
    return r;
}

KeyResult writeNew(ObjectStore &s, uint64_t sequence, const Bytes &object, OpenedDrive &d) {
    std::string name = keyObjectName(sequence, randomName());
    Status st = s.put(name, object);
    if (!st.ok()) return fail(KeyError::Store, st.message);
    d.sequence = sequence;
    d.name = name;
    d.object = object;
    return {};
}

// Removes every key object below `sequence`. A failed delete is not an error:
// the new object already counts, and the next change tries again.
void removeOlder(ObjectStore &s, uint64_t sequence) {
    KeyResult ignore;
    std::vector<Name> names;
    if (!listNames(s, names, ignore)) return;
    for (const Name &n : names)
        if (n.sequence < sequence) s.remove(n.key);
}

// Rebuilds the current object with the lock(s) of `type` replaced by `newLock`; an empty `newLock` keeps every lock as it is.
KeyResult rewrite(ObjectStore &s, OpenedDrive &d, uint8_t type, const Bytes &newLock, uint64_t forceNext = 0) {
    Parsed p;
    if (!d.encrypted || parse(d.object, p) != KeyError::None || !p.encrypted)
        return fail(KeyError::NoSuchLock, "this drive is not encrypted");
    Bytes body;
    size_t count = 0;
    bool placed = false;
    for (const Lock &l : p.locks) {
        if (l.type == type && !newLock.empty()) {
            if (placed) continue;
            body.insert(body.end(), newLock.begin(), newLock.end());
            placed = true;
        } else {
            body.insert(body.end(), d.object.begin() + l.start, d.object.begin() + l.bodyAt + l.bodyLen);
        }
        ++count;
    }
    if (!placed && !newLock.empty()) {
        body.insert(body.end(), newLock.begin(), newLock.end());
        ++count;
    }
    if (count > kMaxLocks) return fail(KeyError::Damaged, "too many locks");
    uint64_t next = forceNext;
    if (next == 0) {
        KeyResult err;
        std::vector<Name> names;
        if (!listNames(s, names, err)) return err;
        next = (names.empty() ? d.sequence : std::max(names.front().sequence, d.sequence)) + 1;
    }
    Bytes o = header(true, p.driveId, p.number, count, next);
    o.insert(o.end(), body.begin(), body.end());
    Bytes t = tagOf(d.key, o.data(), o.size());
    if (t.empty()) return fail(KeyError::Damaged, "could not sign the key object");
    o.insert(o.end(), t.begin(), t.end());
    if (o.size() > kMaxKeyObjectBytes) return fail(KeyError::Damaged, "key object too big");
    KeyResult w = writeNew(s, next, o, d);
    if (!w.ok()) return w;
    if (!forceNext) removeOlder(s, next);   // (an upgrade checks first, then removes only what it can verify)
    return {};
}

}  // namespace

std::string keyObjectName(uint64_t sequence, const std::array<uint8_t, 8> &random) {
    static const char hex[] = "0123456789abcdef";
    std::string n = kPrefix;
    char digits[13];
    for (int i = 11; i >= 0; --i) {
        digits[i] = char('0' + sequence % 10);
        sequence /= 10;
    }
    digits[12] = 0;
    n += digits;
    n += '-';
    for (uint8_t b : random) { n += hex[b >> 4]; n += hex[b & 15]; }
    return n;
}

KeyResult createEncryptedDrive(ObjectStore &s, const std::string &passphrase, const PassphraseParams &params) {
    if (!params.acceptable()) return fail(KeyError::BadParams, "key-stretching parameters out of bounds");
    DriveKey dk = DriveKey::generate();
    RecoverySecret rs = newRecoverySecret();
    bool ok = false;
    Bytes locks = passphraseLock(dk, passphrase, params, ok);
    if (!ok) return fail(KeyError::BadParams, "could not stretch the passphrase");
    Bytes rl = recoveryLock(dk, rs);
    if (rl.empty()) return fail(KeyError::Damaged, "could not seal the recovery lock");
    Bytes o = header(true, dk.driveId, dk.number, 2, 1);
    o.insert(o.end(), locks.begin(), locks.end());
    o.insert(o.end(), rl.begin(), rl.end());
    Bytes t = tagOf(dk, o.data(), o.size());
    if (t.empty()) return fail(KeyError::Damaged, "could not sign the key object");
    o.insert(o.end(), t.begin(), t.end());
    KeyResult r;
    r.drive.encrypted = true;
    r.drive.driveId = dk.driveId;
    r.drive.key = std::move(dk);
    KeyResult w = writeNew(s, 1, o, r.drive);
    if (!w.ok()) return w;
    r.recoveryText = recoveryText(rs);
    return r;
}

KeyResult createUnencryptedDrive(ObjectStore &s) {
    DriveId id;
    randomBytes(id.data(), id.size());
    KeyResult r;
    r.drive.driveId = id;
    KeyResult w = writeNew(s, 1, header(false, id, 0, 0, 1), r.drive);
    if (!w.ok()) return w;
    return r;
}

KeyResult openWithPassphrase(ObjectStore &s, const std::string &passphrase) {
    Secretish how;
    how.passphrase = passphrase;
    return openAny(s, how);
}

KeyResult openWithRecoveryKey(ObjectStore &s, const std::string &text) {
    Secretish how;
    how.recovery = true;
    if (parseRecoveryText(text, how.recoverySecret) != RecoveryParse::Ok)
        return fail(KeyError::BadRecoveryText, "the recovery key does not pass its check; check each character");
    return openAny(s, how);
}

KeyResult openUnencryptedDrive(ObjectStore &s) {
    Secretish how;
    how.plainOnly = true;
    return openAny(s, how);
}

KeyResult changePassphrase(ObjectStore &s, OpenedDrive &d, const std::string &newPassphrase,
                           const PassphraseParams &params) {
    if (!params.acceptable()) return fail(KeyError::BadParams, "key-stretching parameters out of bounds");
    if (!d.encrypted) return fail(KeyError::NoSuchLock, "this drive is not encrypted");
    bool ok = false;
    Bytes lock = passphraseLock(d.key, newPassphrase, params, ok);
    if (!ok) return fail(KeyError::BadParams, "could not stretch the passphrase");
    return rewrite(s, d, LockPassphrase, lock);
}

KeyResult newRecoveryKey(ObjectStore &s, OpenedDrive &d) {
    if (!d.encrypted) return fail(KeyError::NoSuchLock, "this drive is not encrypted");
    RecoverySecret rs = newRecoverySecret();
    Bytes lock = recoveryLock(d.key, rs);
    if (lock.empty()) return fail(KeyError::Damaged, "could not seal the recovery lock");
    KeyResult r = rewrite(s, d, LockRecovery, lock);
    if (r.ok()) r.recoveryText = recoveryText(rs);
    return r;
}

namespace {

// Removes the key objects below `sequence` that are this drive's and check (under `key`, when encrypted): what a newer
// object replaced. One that cannot be read, is damaged, is of another drive, or does not check is never touched.
void removeReplaced(ObjectStore &s, const std::vector<Name> &names, uint64_t sequence, const DriveId &id, const DriveKey *key) {
    size_t examined = 0;
    for (const Name &n : names) {
        if (n.sequence >= sequence) continue;
        if (++examined > kMaxKeyObjectsExamined) break;
        auto got = s.getRange(n.key, 0, kMaxKeyObjectBytes + 1);
        Parsed q;
        if (!got.ok() || parse(got.value, q) != KeyError::None || q.sequence != n.sequence || q.driveId != id) continue;
        if (q.encrypted != (key != nullptr) || (key && !tagChecks(*key, got.value))) continue;
        s.remove(n.key);
    }
}

// The id and the name of the key object a plain drive gets when it has none. Nothing of the drive is random, so two
// computers that make it at the same moment write the very same object under the very same name: one object, one id.
// (Export names such a drive "plain" for the same reason: nothing else about it is known.)
KeyResult createdPlainObject(ObjectStore &s) {
    const std::string seed = "jeffdrive plain drive without a key object";
    const Fingerprint f = fingerprint(reinterpret_cast<const uint8_t *>(seed.data()), seed.size());
    DriveId id;
    std::copy(f.begin(), f.begin() + id.size(), id.begin());
    std::array<uint8_t, 8> suffix;
    std::copy(f.begin() + 16, f.begin() + 24, suffix.begin());
    KeyResult r;
    r.drive.driveId = id;
    const Bytes o = header(false, id, 0, 0, 1);
    const std::string name = keyObjectName(1, suffix);
    if (Status st = s.put(name, o); !st.ok()) return fail(KeyError::Store, st.message);
    r.drive.sequence = 1;
    r.drive.name = name;
    r.drive.object = o;
    r.upgraded = true;
    return r;
}

}  // namespace

KeyResult upgradeKeyObject(ObjectStore &s, const DriveKey *key) {
    KeyResult err;
    std::vector<Name> names;
    if (!listNames(s, names, err)) return err;
    if (names.empty()) {
        // A plain drive made before key objects were written for plain drives: it gets one now. (An encrypted drive
        // with no key object is left alone; opening it is the business of the pin and of whoever has the passphrase.)
        if (key) return {};
        return createdPlainObject(s);
    }
    // Only the newest object counts, and it is only acted on when it is read, whole, under this key. Anything else
    // (damaged, made under another key, a copy from another drive) is not looked past and never removed.
    const Name &n = names.front();
    auto got = s.getRange(n.key, 0, kMaxKeyObjectBytes + 1);
    if (!got.ok()) return fail(KeyError::Store, got.status.message);
    Parsed p;
    KeyError e = parse(got.value, p);
    if (e == KeyError::Unsupported) return fail(e, kNewerDriveText);
    if (e != KeyError::None || p.sequence != n.sequence) return {};
    if (p.encrypted != (key != nullptr)) return {};   // the pin says what to do about that, not this
    OpenedDrive d;
    d.encrypted = p.encrypted;
    d.driveId = p.driveId;
    d.sequence = n.sequence;
    d.name = n.key;
    d.object = std::move(got.value);
    if (p.encrypted) {
        d.key = key->copy();
        if (!tagChecks(d.key, d.object)) return {};
    }
    KeyResult r;
    if (getLE(&d.object[4], 2) == kKeyObjectVersion) {
        // Current. A version 1 object that an earlier upgrade could not remove (it stopped between the write and the
        // remove) goes now; the newest object has been checked, so what is below it is only what it replaced.
        removeReplaced(s, names, n.sequence, p.driveId, key);
        r.drive = std::move(d);
        return r;
    }
    // Written only if nothing else has been written since the locks were read: a change of passphrase by another
    // computer must not be written over. Not so: nothing is changed and the next open tries again.
    std::vector<Name> again;
    if (!listNames(s, again, err)) return err;
    if (again.empty() || again.front().key != n.key) return {};
    const uint64_t next = n.sequence + 1;
    KeyResult w;
    if (p.encrypted) {
        w = rewrite(s, d, 0, Bytes(), next);
    } else {
        w = writeNew(s, next, header(false, p.driveId, 0, 0, next), d);
    }
    if (!w.ok()) return w;
    // And again after: an object at this sequence or above that is not ours is another computer's change landing at the
    // same moment. Ours (which has the locks as they were) is taken back and nothing else is removed.
    std::vector<Name> after;
    if (!listNames(s, after, err)) return err;
    for (const Name &a : after) {
        if (a.sequence >= next && a.key != d.name) {
            s.remove(d.name);
            return {};
        }
    }
    removeReplaced(s, after, next, p.driveId, key);
    r.upgraded = true;
    r.drive = std::move(d);
    return r;
}

namespace testing {
KeyResult openWithPassphraseAs(ObjectStore &s, const std::string &passphrase, uint16_t knownVersion) {
    Secretish how;
    how.passphrase = passphrase;
    how.knownVersion = knownVersion;
    return openAny(s, how);
}

KeyResult openUnencryptedDriveAs(ObjectStore &s, uint16_t knownVersion) {
    Secretish how;
    how.plainOnly = true;
    how.knownVersion = knownVersion;
    return openAny(s, how);
}

Bytes signKeyObject(const DriveKey &k, const Bytes &body) {
    Bytes o = body;
    Bytes t = tagOf(k, body.data(), body.size());
    o.insert(o.end(), t.begin(), t.end());
    return o;
}
}  // namespace testing

}  // namespace jd
