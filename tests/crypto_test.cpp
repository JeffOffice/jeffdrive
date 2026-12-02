#include <cctype>
#include <cstring>
#include "check.h"
#include "crypto.h"

using namespace jd;

namespace {

Bytes bytesOf(const std::string &s) { return Bytes(s.begin(), s.end()); }

DriveKey fixedKey(uint32_t number = 1) {
    DriveKey k;
    for (int i = 0; i < 32; ++i) k.key.data()[i] = uint8_t(i);
    for (int i = 0; i < 16; ++i) k.driveId[i] = uint8_t(0xA0 + i);
    k.number = number;
    return k;
}

Keyring ringOf(const DriveKey &k) {
    Keyring r(k.driveId);
    r.add(k.copy());
    return r;
}

std::string hex(const uint8_t *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s.push_back(d[p[i] >> 4]); s.push_back(d[p[i] & 15]); }
    return s;
}

const PassphraseParams kFast{1, 8192};

bool fine(uint32_t passes, uint64_t mem) { return PassphraseParams{passes, mem}.acceptable(); }

}  // namespace

TEST(crypto_seal_round_trip) {
    DriveKey k = DriveKey::generate();
    Keyring ring = ringOf(k);
    for (size_t n : {size_t(0), size_t(1), size_t(1000)}) {
        Bytes plain(n, 0x5a);
        Bytes sealed = seal(k, Purpose::Pieces, plain, bytesOf("packs/x"));
        CHECK_EQ(sealed.size(), n + kSealOverhead);
        Opened o = open(ring, Purpose::Pieces, sealed, bytesOf("packs/x"));
        CHECK(o.ok());
        CHECK(o.data == plain);
    }
    // A fresh nonce each time: the same input never seals the same way twice.
    Bytes a = seal(k, Purpose::Pieces, bytesOf("same"), {});
    Bytes b = seal(k, Purpose::Pieces, bytesOf("same"), {});
    CHECK(a != b);
}

TEST(crypto_seal_refuses_any_mismatch) {
    DriveKey k = DriveKey::generate();
    Keyring ring = ringOf(k);
    Bytes sealed = seal(k, Purpose::Pieces, bytesOf("secret"), bytesOf("packs/x"));
    CHECK(open(ring, Purpose::Pieces, sealed, bytesOf("packs/x")).ok());
    CHECK(open(ring, Purpose::Journals, sealed, bytesOf("packs/x")).error == OpenError::Failed);
    CHECK(open(ring, Purpose::Pieces, sealed, bytesOf("packs/y")).error == OpenError::Failed);
    CHECK(open(ring, Purpose::Pieces, sealed, {}).error == OpenError::Failed);

    DriveKey other = DriveKey::generate();  // another drive
    Keyring otherRing = ringOf(other);
    CHECK(open(otherRing, Purpose::Pieces, sealed, bytesOf("packs/x")).error == OpenError::Failed);
    // The same key under another drive id.
    DriveKey sameKeyOtherDrive = k.copy();
    sameKeyOtherDrive.driveId[0] ^= 1;
    Keyring r2 = ringOf(sameKeyOtherDrive);
    CHECK(open(r2, Purpose::Pieces, sealed, bytesOf("packs/x")).error == OpenError::Failed);

    // Another key number: an object that says number 2 when only 1 is known,
    // and a ring that holds a different key under the number the object names.
    Bytes renumbered = sealed;
    renumbered[4] = 2;
    CHECK(open(ring, Purpose::Pieces, renumbered, bytesOf("packs/x")).error == OpenError::UnknownKey);
    DriveKey k2 = k.copy();
    k2.number = 2;
    Keyring both(k.driveId);
    both.add(k.copy());
    both.add(std::move(k2));
    CHECK(open(both, Purpose::Pieces, renumbered, bytesOf("packs/x")).error == OpenError::Failed);
    CHECK(open(both, Purpose::Pieces, sealed, bytesOf("packs/x")).ok());
}

TEST(crypto_seal_any_flipped_bit_or_truncation_refused) {
    DriveKey k = DriveKey::generate();
    Keyring ring = ringOf(k);
    Bytes sealed = seal(k, Purpose::Journals, bytesOf("abc"), bytesOf("n"));
    for (size_t i = 0; i < sealed.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            Bytes t = sealed;
            t[i] ^= uint8_t(1 << bit);
            CHECK(!open(ring, Purpose::Journals, t, bytesOf("n")).ok());
        }
    }
    for (size_t len = 0; len < sealed.size(); ++len) {
        Bytes t(sealed.begin(), sealed.begin() + len);
        Opened o = open(ring, Purpose::Journals, t, bytesOf("n"));
        CHECK(!o.ok());
        if (len < kSealOverhead) CHECK(o.error == OpenError::NotSealed);
    }
    Bytes extra = sealed;
    extra.push_back(0);
    CHECK(!open(ring, Purpose::Journals, extra, bytesOf("n")).ok());
}

TEST(crypto_not_sealed_is_its_own_error) {
    DriveKey k = DriveKey::generate();
    Keyring ring = ringOf(k);
    CHECK(open(ring, Purpose::Pieces, Bytes(100, 7), {}).error == OpenError::NotSealed);
    CHECK(open(ring, Purpose::Pieces, {}, {}).error == OpenError::NotSealed);
}

TEST(crypto_known_sealed_blob) {
    // Made independently with PyNaCl: a fixed key, nonce, and message.
    DriveKey k = fixedKey(7);
    std::array<uint8_t, 24> nonce;
    for (int i = 0; i < 24; ++i) nonce[i] = uint8_t(0x40 + i);
    Bytes sealed = testing::sealWithNonce(k, Purpose::Pieces, bytesOf("hello, jeffdrive"), bytesOf("packs/abc"), nonce);
    CHECK_EQ(hex(sealed.data(), sealed.size()),
             std::string("4a44533107000000404142434445464748494a4b4c4d4e4f50515253545556577e3d21144c9638573baf8b35e9"
                         "7a92e613e40eadfe17291ed89c213d1fac92de"));
    Opened o = open(ringOf(k), Purpose::Pieces, sealed, bytesOf("packs/abc"));
    CHECK(o.ok());
    CHECK(o.data == bytesOf("hello, jeffdrive"));
}

TEST(crypto_keyed_fingerprint_known_values) {
    DriveKey k = fixedKey();
    const uint8_t abc[] = {'a', 'b', 'c'};
    Fingerprint f = keyedFingerprint(k, abc, 3);
    CHECK_EQ(toHex(f), std::string("ec6f07b61e9fffa4cf4844d6c94a376b454c01225a084522cb0f5bf13db1fe3c"));
    CHECK_EQ(toHex(keyedFingerprint(k, nullptr, 0)),
             std::string("6427b461adba4d2ae6815a65978a24ecdb72e7f754eefb631f095669d0e59b38"));
    CHECK(toHex(f) != toHex(fingerprint(abc, 3)));
    DriveKey other = DriveKey::generate();
    CHECK(toHex(keyedFingerprint(other, abc, 3)) != toHex(f));
}

TEST(crypto_subkeys_differ_and_are_not_the_drive_key) {
    DriveKey k = fixedKey();
    SecretKey a = subkey(k, Purpose::Pieces), b = subkey(k, Purpose::Journals);
    SecretKey c = subkey(k, Purpose::Fingerprints), d = subkey(k, Purpose::KeyObject);
    CHECK(!(a == b));
    CHECK(!(a == c));
    CHECK(!(a == d));
    CHECK(!(b == c));
    CHECK(!(a == k.key));
    CHECK(a == subkey(k, Purpose::Pieces));
}

TEST(crypto_secret_wipes_on_move) {
    SecretKey a;
    a.data()[0] = 9;
    SecretKey b(std::move(a));
    CHECK_EQ(int(b.data()[0]), 9);
    CHECK_EQ(int(a.data()[0]), 0);  // NOLINT: the moved-from secret is wiped by design
}

TEST(crypto_passphrase_key) {
    std::array<uint8_t, kSaltBytes> salt{};
    salt[0] = 1;
    DerivedKey a = keyFromPassphrase("correct horse", salt, kFast);
    DerivedKey b = keyFromPassphrase("correct horse", salt, kFast);
    DerivedKey c = keyFromPassphrase("correct horsf", salt, kFast);
    salt[0] = 2;
    DerivedKey d = keyFromPassphrase("correct horse", salt, kFast);
    CHECK(a.ok && b.ok && c.ok && d.ok);
    CHECK(a.key == b.key);
    CHECK(!(a.key == c.key));
    CHECK(!(a.key == d.key));
}

TEST(crypto_hostile_parameters_refused_before_use) {
    std::array<uint8_t, kSaltBytes> salt{};
    CHECK(fine(3, 256ull << 20));
    CHECK(fine(8, 1ull << 30));
    CHECK(!fine(9, 8192));
    CHECK(!fine(16, 1ull << 30));
    CHECK(fine(1, 8192));
    CHECK(!fine(3, (1ull << 30) + 1));
    CHECK(!fine(3, 1ull << 40));
    CHECK(!fine(3, UINT64_MAX));
    CHECK(!fine(17, 8192));
    CHECK(!fine(UINT32_MAX, 8192));
    CHECK(!fine(0, 8192));
    CHECK(!fine(1, 8191));
    CHECK(!fine(1, 0));
    const PassphraseParams bad1{3, 1ull << 40}, bad2{1000000, 8192};
    // Refused at once, with nothing computed or allocated.
    CHECK(!keyFromPassphrase("x", salt, bad1).ok);
    CHECK(!keyFromPassphrase("x", salt, bad2).ok);
}

TEST(crypto_recovery_text_round_trip) {
    RecoverySecret s = newRecoverySecret();
    std::string t = recoveryText(s);
    CHECK_EQ(t.size(), size_t(54 + 13));  // 54 characters, 13 hyphens
    for (char ch : t) CHECK(ch == '-' || (ch >= '1' && ch <= '9') || (ch >= 'A' && ch <= 'Z'));
    CHECK(t.find('0') == std::string::npos);
    CHECK(t.find('O') == std::string::npos);
    CHECK(t.find('I') == std::string::npos);
    CHECK(t.find('L') == std::string::npos);
    CHECK_EQ(t[4], '-');
    RecoverySecret back;
    CHECK(parseRecoveryText(t, back) == RecoveryParse::Ok);
    CHECK(back == s);
    CHECK(lockKeyFromRecovery(back) == lockKeyFromRecovery(s));
    RecoverySecret other = newRecoverySecret();
    CHECK(!(lockKeyFromRecovery(other) == lockKeyFromRecovery(s)));
}

TEST(crypto_recovery_text_tolerant_parsing) {
    RecoverySecret s = newRecoverySecret();
    std::string t = recoveryText(s);
    std::string messy;
    for (char ch : t) {
        if (ch == '-') messy += (messy.size() % 2 ? " " : "  -");
        else messy.push_back(char(std::tolower(ch)));
    }
    RecoverySecret back;
    CHECK(parseRecoveryText("  " + messy + " \n", back) == RecoveryParse::Ok);
    CHECK(back == s);
    std::string plain;
    for (char ch : t) if (ch != '-') plain.push_back(ch);
    CHECK(parseRecoveryText(plain, back) == RecoveryParse::Ok);
}

TEST(crypto_recovery_text_typos_are_caught) {
    RecoverySecret s = newRecoverySecret();
    std::string t = recoveryText(s);
    RecoverySecret back;
    // Change each letter to another one in the alphabet: the check must fail.
    int caught = 0, total = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] == '-') continue;
        std::string m = t;
        m[i] = (t[i] == 'A') ? 'B' : 'A';
        ++total;
        if (parseRecoveryText(m, back) == RecoveryParse::CheckFailed) ++caught;
    }
    CHECK_EQ(caught, total);
    // Swapped neighbors, a missing character, an extra one, a foreign one.
    std::string sw = t;
    std::swap(sw[0], sw[1]);
    if (sw != t) CHECK(parseRecoveryText(sw, back) == RecoveryParse::CheckFailed);
    CHECK(parseRecoveryText(t.substr(1), back) == RecoveryParse::BadLength);
    CHECK(parseRecoveryText(t + "A", back) == RecoveryParse::BadLength);
    std::string foreign = t;
    foreign[0] = '0';
    CHECK(parseRecoveryText(foreign, back) == RecoveryParse::BadCharacter);
    CHECK(parseRecoveryText("", back) == RecoveryParse::BadLength);
}
