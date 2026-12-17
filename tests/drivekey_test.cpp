#include <functional>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include "check.h"
#include "drivekey.h"
#include "memstore.h"

using namespace jd;

namespace {

const PassphraseParams kFast{1, 8192};

// A bucket that ignores deletes: the program stopped after the write.
class NoRemoveStore : public jdtest::MemStore {
public:
    Status remove(const std::string &) override { return Status::good(); }
};

// Header: magic 4, version 2, mode 1, reserved 4, drive id 16, key number 4, count 2, sequence 8 = 41.
constexpr size_t kHeader = 41;
constexpr size_t kCountAt = 31;
constexpr size_t kSequenceAt = 33;

void setSequence(Bytes &o, uint64_t seq) {
    for (int i = 0; i < 8; ++i) o[kSequenceAt + size_t(i)] = uint8_t(seq >> (8 * i));
}

// A passphrase lock that looks real (cheap parameters, random-looking rest) but opens nothing.
Bytes bogusPassphraseLock(uint8_t salt) {
    Bytes l{LockPassphrase, 100, 0, 0, 0};
    l.insert(l.end(), 16, salt);
    const uint8_t passes[4] = {1, 0, 0, 0};
    l.insert(l.end(), passes, passes + 4);
    const uint8_t mem[8] = {0, 0x20, 0, 0, 0, 0, 0, 0};  // 8192
    l.insert(l.end(), mem, mem + 8);
    l.insert(l.end(), 72, 0x5a);
    return l;
}

// `locks` more passphrase locks (distinct salts) put in front of the others, signed as a later version would.
Bytes withBogusPassphraseLocks(const Bytes &obj, const DriveKey &k, int locks, uint8_t firstSalt) {
    Bytes o(obj.begin(), obj.end() - 32);
    for (int i = 0; i < locks; ++i) {
        Bytes l = bogusPassphraseLock(uint8_t(firstSalt + i));
        o.insert(o.begin() + std::ptrdiff_t(kHeader), l.begin(), l.end());
    }
    uint16_t count = uint16_t(o[kCountAt] | (o[kCountAt + 1] << 8)) + uint16_t(locks);
    o[kCountAt] = uint8_t(count);
    o[kCountAt + 1] = uint8_t(count >> 8);
    return testing::signKeyObject(k, o);
}

}  // namespace

TEST(drivekey_create_and_open_both_ways) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "open sesame", kFast);
    CHECK(c.ok());
    CHECK(!c.recoveryText.empty());
    CHECK_EQ(s.objects.size(), size_t(1));
    CHECK_EQ(s.objects.begin()->first.substr(0, 17), std::string("keys/000000000001"));
    CHECK_EQ(s.objects.begin()->first.size(), size_t(5 + 12 + 1 + 16));

    KeyResult p = openWithPassphrase(s, "open sesame");
    CHECK(p.ok());
    CHECK(p.drive.encrypted);
    CHECK(p.drive.key.key == c.drive.key.key);
    CHECK(p.drive.driveId == c.drive.driveId);
    CHECK_EQ(p.drive.key.number, uint32_t(1));

    KeyResult r = openWithRecoveryKey(s, c.recoveryText);
    CHECK(r.ok());
    CHECK(r.drive.key.key == c.drive.key.key);
    // Sloppy typing still opens.
    std::string lower = c.recoveryText;
    for (char &ch : lower) ch = char(std::tolower(ch));
    CHECK(openWithRecoveryKey(s, lower).ok());
}

TEST(drivekey_wrong_passphrase_and_damage_are_different_errors) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "right", kFast);
    CHECK(openWithPassphrase(s, "wrong").error == KeyError::WrongSecret);
    CHECK(openWithRecoveryKey(s, "AAAA-BBBB").error == KeyError::BadRecoveryText);
    RecoverySecret other = newRecoverySecret();
    CHECK(openWithRecoveryKey(s, recoveryText(other)).error == KeyError::WrongSecret);

    jdtest::MemStore empty;
    CHECK(openWithPassphrase(empty, "x").error == KeyError::NoKeyObject);

    std::string name = s.objects.begin()->first;
    Bytes good = s.objects[name];
    s.objects[name] = Bytes{1, 2, 3};
    KeyResult d = openWithPassphrase(s, "right");
    CHECK(d.error == KeyError::NoKeyObject);  // the only object is damaged
    CHECK_EQ(d.drive.skipped.size(), size_t(1));
    s.objects[name] = good;
    s.objects[name].resize(good.size() - 1);  // a lost tail
    CHECK(openWithPassphrase(s, "right").error == KeyError::NoKeyObject);
    s.objects[name] = good;
    s.objects[name].back() ^= 1;  // a changed tag
    CHECK(openWithPassphrase(s, "right").error == KeyError::NoKeyObject);
    s.objects[name] = good;
    CHECK(openWithPassphrase(s, "right").ok());
}

TEST(drivekey_change_passphrase) {
    jdtest::MemStore mem;
    jdtest::CountingStore s(mem);
    KeyResult c = createEncryptedDrive(s, "old", kFast);
    KeyResult o = openWithPassphrase(s, "old");
    CHECK(o.ok());
    // Another object in the bucket must stay exactly as it is.
    mem.objects["packs/zzz"] = Bytes{1, 2, 3};
    s.puts = s.removes = 0;
    KeyResult ch = changePassphrase(s, o.drive, "new", kFast);
    CHECK(ch.ok());
    CHECK_EQ(s.puts, 1);
    CHECK_EQ(s.removes, 1);
    CHECK_EQ(mem.objects.size(), size_t(2));
    CHECK(mem.objects.count("packs/zzz") == 1);
    CHECK(mem.objects["packs/zzz"] == (Bytes{1, 2, 3}));
    CHECK(mem.objects.count(o.drive.name) == 1);  // updated in place by the call
    CHECK_EQ(o.drive.sequence, uint64_t(2));

    CHECK(openWithPassphrase(s, "old").error == KeyError::WrongSecret);
    KeyResult n = openWithPassphrase(s, "new");
    CHECK(n.ok());
    CHECK(n.drive.key.key == c.drive.key.key);  // the drive key never changed
    CHECK(openWithRecoveryKey(s, c.recoveryText).ok());
    CHECK(openWithRecoveryKey(s, c.recoveryText).drive.key.key == c.drive.key.key);
}

TEST(drivekey_stop_after_the_write_leaves_a_working_drive) {
    NoRemoveStore s;
    KeyResult c = createEncryptedDrive(s, "old", kFast);
    KeyResult o = openWithPassphrase(s, "old");
    CHECK(changePassphrase(s, o.drive, "new", kFast).ok());
    CHECK_EQ(s.objects.size(), size_t(2));  // old object still there
    CHECK(openWithPassphrase(s, "new").ok());
    // The old passphrase stops working only once the old object is gone, and
    // even now the newer object is the one that counts.
    CHECK(openWithPassphrase(s, "old").error == KeyError::WrongSecret);
    CHECK(openWithRecoveryKey(s, c.recoveryText).ok());
}

TEST(drivekey_new_recovery_key) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    KeyResult o = openWithPassphrase(s, "pw");
    KeyResult r = newRecoveryKey(s, o.drive);
    CHECK(r.ok());
    CHECK(r.recoveryText != c.recoveryText);
    CHECK_EQ(s.objects.size(), size_t(1));
    CHECK(openWithRecoveryKey(s, c.recoveryText).error == KeyError::WrongSecret);
    KeyResult via = openWithRecoveryKey(s, r.recoveryText);
    CHECK(via.ok());
    CHECK(via.drive.key.key == c.drive.key.key);
    CHECK(openWithPassphrase(s, "pw").ok());
}

namespace {

// Appends one lock (type, body of bodyLen filler bytes) to a key object and
// re-signs it as a later version would. count is raised by `times`.
Bytes withExtraLocks(const Bytes &obj, const DriveKey &k, uint8_t type, size_t bodyLen, int times, bool resign) {
    Bytes o(obj.begin(), obj.end() - 32);
    uint16_t count = uint16_t(o[kCountAt] | (o[kCountAt + 1] << 8)) + uint16_t(times);
    o[kCountAt] = uint8_t(count);
    o[kCountAt + 1] = uint8_t(count >> 8);
    for (int t = 0; t < times; ++t) {
        o.push_back(type);
        for (int i = 0; i < 4; ++i) o.push_back(uint8_t(bodyLen >> (8 * i)));
        o.insert(o.end(), bodyLen, 0x77);
    }
    if (resign) return testing::signKeyObject(k, o);
    o.insert(o.end(), obj.end() - 32, obj.end());
    return o;
}

}  // namespace

TEST(drivekey_unknown_lock_type_is_skipped) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    s.objects[name] = withExtraLocks(s.objects[name], c.drive.key, 9, 40, 1, true);
    CHECK(openWithPassphrase(s, "pw").ok());
    CHECK(openWithRecoveryKey(s, c.recoveryText).ok());
    // Changing the passphrase keeps the lock it does not understand.
    KeyResult o = openWithPassphrase(s, "pw");
    CHECK(changePassphrase(s, o.drive, "pw2", kFast).ok());
    CHECK(openWithPassphrase(s, "pw2").ok());
    const Bytes &now = s.objects[o.drive.name];
    const Bytes filler(40, 0x77);
    CHECK(std::search(now.begin(), now.end(), filler.begin(), filler.end()) != now.end());
}

TEST(drivekey_too_many_locks_refused) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    Bytes good = s.objects[name];
    // 2 real locks + 62 = 64 is fine; 65 is damaged, even correctly signed.
    s.objects[name] = withExtraLocks(good, c.drive.key, 9, 1, 62, true);
    CHECK(openWithPassphrase(s, "pw").ok());
    s.objects[name] = withExtraLocks(good, c.drive.key, 9, 1, 63, true);
    CHECK(openWithPassphrase(s, "pw").error == KeyError::NoKeyObject);
    CHECK(!openWithPassphrase(s, "pw").drive.skipped.empty());
}

TEST(drivekey_object_over_64k_refused) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    s.objects[name] = withExtraLocks(s.objects[name], c.drive.key, 9, 66000, 1, true);
    CHECK(s.objects[name].size() > 64 * 1024);
    CHECK(openWithPassphrase(s, "pw").error == KeyError::NoKeyObject);
}

TEST(drivekey_altered_lock_list_detected) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    Bytes good = s.objects[name];
    // A lock added by someone who cannot sign.
    s.objects[name] = withExtraLocks(good, c.drive.key, 9, 8, 1, false);
    CHECK(openWithPassphrase(s, "pw").error == KeyError::NoKeyObject);
    // The recovery lock cut out (the passphrase lock is first), count lowered.
    size_t lockLen = 1 + 4 + (16 + 4 + 8 + 24 + 48);
    Bytes cut(good.begin(), good.begin() + std::ptrdiff_t(kHeader + lockLen));
    cut.insert(cut.end(), good.end() - 32, good.end());
    cut[kCountAt] = 1;
    s.objects[name] = cut;
    CHECK(openWithPassphrase(s, "pw").error == KeyError::NoKeyObject);
    // The drive id changed.
    Bytes id = good;
    id[11] ^= 1;
    s.objects[name] = id;
    CHECK(openWithPassphrase(s, "pw").error != KeyError::None);
    s.objects[name] = good;
    CHECK(openWithPassphrase(s, "pw").ok());
}

TEST(drivekey_higher_damaged_object_skipped_and_reported) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    s.objects["keys/000000000002-0123456789abcdef"] = Bytes(50, 1);
    Bytes forged = s.objects.begin()->second;
    forged.back() ^= 1;
    s.objects["keys/000000000003-0123456789abcdef"] = forged;
    s.objects["keys/notakey"] = Bytes(5, 1);  // does not parse as a name
    KeyResult o = openWithPassphrase(s, "pw");
    CHECK(o.ok());
    CHECK_EQ(o.drive.sequence, uint64_t(1));
    CHECK_EQ(o.drive.skipped.size(), size_t(2));
    CHECK(o.drive.key.key == c.drive.key.key);
    // A change on top goes above the damaged ones.
    CHECK(changePassphrase(s, o.drive, "pw2", kFast).ok());
    CHECK_EQ(o.drive.sequence, uint64_t(4));
    CHECK(openWithPassphrase(s, "pw2").ok());
}

TEST(drivekey_unencrypted_drive) {
    jdtest::MemStore s;
    KeyResult c = createUnencryptedDrive(s);
    CHECK(c.ok());
    CHECK(!c.drive.encrypted);
    CHECK_EQ(s.objects.size(), size_t(1));
    // A secret never opens a "none" object: that is how a swapped-in one is noticed.
    CHECK(openWithPassphrase(s, "anything").error == KeyError::NotEncrypted);
    KeyResult a = openUnencryptedDrive(s);
    CHECK(a.ok());
    CHECK(!a.drive.encrypted);
    CHECK(a.drive.driveId == c.drive.driveId);
    CHECK(openWithRecoveryKey(s, "AAAA").error == KeyError::BadRecoveryText);
    CHECK(changePassphrase(s, a.drive, "x", kFast).error == KeyError::NoSuchLock);
    // The explicit call refuses an encrypted drive.
    jdtest::MemStore e;
    createEncryptedDrive(e, "pw", kFast);
    CHECK(openUnencryptedDrive(e).error == KeyError::IsEncrypted);
}

TEST(drivekey_hostile_params_in_a_lock_refused) {
    jdtest::MemStore s;
    createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    Bytes o = s.objects[name];
    // Passes field of the passphrase lock: header 33 + type 1 + length 4 + salt 16.
    size_t at = kHeader + 1 + 4 + 16;
    o[at] = 200;
    s.objects[name] = o;
    KeyResult r = openWithPassphrase(s, "pw");
    CHECK(r.error == KeyError::BadParams);
}

TEST(drivekey_name_format) {
    std::array<uint8_t, 8> rnd{0, 1, 2, 3, 4, 5, 0xab, 0xff};
    CHECK_EQ(keyObjectName(12, rnd), std::string("keys/000000000012-000102030405abff"));
}

TEST(drivekey_an_object_with_many_passphrase_locks_costs_no_derivation) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    const Bytes good = s.objects[name];
    // Version 1 writes one passphrase lock; more than two is damaged before any key stretching.
    s.objects[name] = withBogusPassphraseLocks(good, c.drive.key, 62, 1);  // 63 passphrase locks
    uint64_t before = testing::derivationCount();
    KeyResult r = openWithPassphrase(s, "pw");
    CHECK_EQ(testing::derivationCount() - before, uint64_t(0));
    CHECK(r.error == KeyError::NoKeyObject);
    CHECK_EQ(r.drive.skipped.size(), size_t(1));
    s.objects[name] = withBogusPassphraseLocks(good, c.drive.key, 2, 1);  // 3 passphrase locks
    before = testing::derivationCount();
    CHECK(openWithPassphrase(s, "pw").error == KeyError::NoKeyObject);
    CHECK_EQ(testing::derivationCount() - before, uint64_t(0));
}

TEST(drivekey_two_passphrase_locks_cost_at_most_two_derivations) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    std::string name = s.objects.begin()->first;
    s.objects[name] = withBogusPassphraseLocks(s.objects[name], c.drive.key, 1, 1);  // 2 passphrase locks
    uint64_t before = testing::derivationCount();
    CHECK(openWithPassphrase(s, "wrong").error == KeyError::WrongSecret);
    CHECK(testing::derivationCount() - before <= 2);
    before = testing::derivationCount();
    CHECK(openWithPassphrase(s, "pw").ok());
    CHECK(testing::derivationCount() - before <= 2);
}

TEST(drivekey_passphrase_parameters_stop_at_8_passes_and_1_gib) {
    CHECK((PassphraseParams{8, 1ull << 30}).acceptable());
    CHECK(!(PassphraseParams{9, 8192}).acceptable());
    CHECK(!(PassphraseParams{1, (1ull << 30) + 1}).acceptable());
    CHECK(PassphraseParams{}.passes == 3 && PassphraseParams{}.memoryBytes == (256ull << 20));
}

TEST(drivekey_an_old_object_copied_to_a_higher_name_is_skipped) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    const std::string real = s.objects.begin()->first;
    s.objects["keys/000000000005-0123456789abcdef"] = s.objects[real];
    KeyResult r = openWithPassphrase(s, "pw");
    CHECK(r.ok());
    CHECK_EQ(r.drive.sequence, uint64_t(1));
    CHECK_EQ(r.drive.name, real);
    CHECK_EQ(r.drive.skipped.size(), size_t(1));
    CHECK(openWithRecoveryKey(s, c.recoveryText).ok());
    // The same after a change: the replayed copy of the first object stays below the new one.
    KeyResult o = openWithPassphrase(s, "pw");
    CHECK(changePassphrase(s, o.drive, "pw2", kFast).ok());
    CHECK_EQ(o.drive.sequence, uint64_t(6));
    CHECK(openWithPassphrase(s, "pw2").ok());
}

TEST(drivekey_a_replay_under_a_higher_name_does_not_hide_a_wrong_passphrase_below) {
    jdtest::MemStore s;
    createEncryptedDrive(s, "old", kFast);
    const std::string first = s.objects.begin()->first;
    const Bytes oldObject = s.objects[first];
    KeyResult o = openWithPassphrase(s, "old");
    CHECK(changePassphrase(s, o.drive, "new", kFast).ok());
    CHECK(s.objects.count(first) == 0);
    // Someone puts the old object back under a name above the real one.
    s.objects["keys/000000000009-0123456789abcdef"] = oldObject;
    CHECK(openWithPassphrase(s, "old").error == KeyError::WrongSecret);  // the old passphrase must not work
    CHECK(openWithPassphrase(s, "new").ok());
}

TEST(drivekey_objects_that_need_key_stretching_share_one_budget_per_open) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    const std::string real = s.objects.begin()->first;
    const Bytes good = s.objects[real];
    // Six higher objects, each right in name and body, each with a lock nobody can open (own salt)
    // in front of the real one, and a broken tag: each is damaged only after its locks were tried.
    for (int i = 0; i < 6; ++i) {
        Bytes o = withBogusPassphraseLocks(good, c.drive.key, 1, uint8_t(10 + i));
        setSequence(o, uint64_t(2 + i));
        o.back() ^= 1;
        s.objects[keyObjectName(uint64_t(2 + i), {uint8_t(i), 0, 0, 0, 0, 0, 0, 1})] = o;
    }
    const uint64_t before = testing::derivationCount();
    KeyResult r = openWithPassphrase(s, "pw");
    CHECK(testing::derivationCount() - before <= 2);
    CHECK(r.ok());  // the real object reuses the derivation already made for its lock
    CHECK_EQ(r.drive.sequence, uint64_t(1));
    CHECK_EQ(r.drive.skipped.size(), size_t(6));
}

TEST(drivekey_a_thousand_planted_key_names_cost_at_most_16_range_reads) {
    jdtest::MemStore mem;
    createEncryptedDrive(mem, "pw", kFast);
    for (int i = 2; i <= 1001; ++i) mem.objects[keyObjectName(uint64_t(i), {1, 2, 3, 4, 5, 6, 7, 8})] = Bytes(50, 1);
    jdtest::CountingStore cs(mem);
    KeyResult r = openWithPassphrase(cs, "pw");
    CHECK(cs.ranges <= 16);
    CHECK_EQ(cs.gets, 0);
    CHECK(r.error == KeyError::NoKeyObject);  // the real object is below the 16 highest names
    CHECK_EQ(r.drive.skipped.size(), size_t(16));
    // Sixteen is enough for the drive's own history to open.
    jdtest::MemStore few;
    createEncryptedDrive(few, "pw", kFast);
    for (int i = 2; i <= 16; ++i) few.objects[keyObjectName(uint64_t(i), {1, 2, 3, 4, 5, 6, 7, 8})] = Bytes(50, 1);
    CHECK(openWithPassphrase(few, "pw").ok());
}

TEST(drivekey_a_key_object_name_with_a_huge_object_costs_at_most_the_limit) {
    jdtest::MemStore mem;
    createEncryptedDrive(mem, "pw", kFast);
    mem.objects[keyObjectName(2, {9, 9, 9, 9, 9, 9, 9, 9})] = Bytes(200u << 20, 7);
    jdtest::CountingStore cs(mem);
    CHECK(openWithPassphrase(cs, "pw").ok());
    CHECK(cs.bytesGot <= 2 * (kMaxKeyObjectBytes + 1) + 1000);
}

TEST(drivekey_a_none_object_with_a_key_number_is_damaged) {
    jdtest::MemStore s;
    createUnencryptedDrive(s);
    const std::string name = s.objects.begin()->first;
    const Bytes good = s.objects[name];
    CHECK(openUnencryptedDrive(s).ok());
    Bytes planted = good;
    planted[27] = 1;  // key number: the format says 0 when encryption is none
    s.objects[name] = planted;
    KeyResult r = openUnencryptedDrive(s);
    CHECK(r.error == KeyError::NoKeyObject);
    CHECK_EQ(r.drive.skipped.size(), size_t(1));
}

// ---- A key object made by a newer JeffDrive is refused, with a message the person can act on.

namespace {
const char *const kNewerDrive = kNewerDriveText;

// The object with its format version set to `version`, signed again when the drive is encrypted.
Bytes withVersion(const Bytes &obj, const DriveKey *k, uint16_t version) {
    Bytes o = obj;
    o[4] = uint8_t(version);
    o[5] = uint8_t(version >> 8);
    if (!k) return o;
    o.resize(o.size() - 32);
    return testing::signKeyObject(*k, o);
}
}  // namespace

TEST(drivekey_a_newer_version_is_refused_on_an_encrypted_drive_with_a_clear_message) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    const std::string name = s.objects.begin()->first;
    s.objects[name] = withVersion(s.objects[name], &c.drive.key, 99);
    for (const KeyResult &r : {openWithPassphrase(s, "pw"), openWithRecoveryKey(s, c.recoveryText), openUnencryptedDrive(s)}) {
        CHECK(r.error == KeyError::Unsupported);
        CHECK_EQ(r.message, std::string(kNewerDrive));
    }
}

TEST(drivekey_a_newer_version_is_refused_on_a_plain_drive_with_a_clear_message) {
    jdtest::MemStore s;
    createUnencryptedDrive(s);
    const std::string name = s.objects.begin()->first;
    s.objects[name] = withVersion(s.objects[name], nullptr, 99);
    KeyResult r = openUnencryptedDrive(s);
    CHECK(r.error == KeyError::Unsupported);
    CHECK_EQ(r.message, std::string(kNewerDrive));
}

TEST(drivekey_a_newer_object_above_an_older_one_is_never_skipped) {
    // The refusal must not fall back to the older object below it: that is what an old build would do if it skipped it.
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    const std::string name = s.objects.begin()->first;
    Bytes newer = withVersion(s.objects[name], &c.drive.key, 99);
    setSequence(newer, 2);
    newer.resize(newer.size() - 32);
    s.objects[keyObjectName(2, {1, 2, 3, 4, 5, 6, 7, 8})] = testing::signKeyObject(c.drive.key, newer);
    KeyResult r = openWithPassphrase(s, "pw");
    CHECK(r.error == KeyError::Unsupported);
    CHECK_EQ(r.message, std::string(kNewerDrive));
}

// ---- Version 2 of the key object: what locks out a build that knows nothing of cleanup of old versions.

namespace {
uint16_t versionOf(const Bytes &o) { return uint16_t(o[4] | (o[5] << 8)); }

// The newest key object in the store, by name.
const Bytes &newestObject(const jdtest::MemStore &s) { return s.objects.rbegin()->second; }

// What an older build left behind: version 1, signed again when the drive is encrypted.
void makeItVersionOne(jdtest::MemStore &s, const DriveKey *k) {
    for (auto &o : s.objects) o.second = withVersion(o.second, k, 1);
}
}  // namespace

TEST(drivekey_new_drives_write_version_2) {
    jdtest::MemStore e, p;
    createEncryptedDrive(e, "pw", kFast);
    createUnencryptedDrive(p);
    CHECK_EQ(versionOf(newestObject(e)), kKeyObjectVersion);
    CHECK_EQ(versionOf(newestObject(p)), uint16_t(2));
    CHECK(openWithPassphrase(e, "pw").ok());
    CHECK(openUnencryptedDrive(p).ok());
}

TEST(drivekey_a_version_2_object_is_refused_by_a_build_that_knows_only_version_1) {
    // The old build is simulated by lowering the highest version the reader knows; the new object is a fixture written by
    // this build's own code. Version 1 objects still open under both.
    jdtest::MemStore e, p;
    KeyResult c = createEncryptedDrive(e, "pw", kFast);
    createUnencryptedDrive(p);
    KeyResult r = testing::openWithPassphraseAs(e, "pw", 1);
    CHECK(r.error == KeyError::Unsupported);
    CHECK_EQ(r.message, std::string(kNewerDrive));
    r = testing::openUnencryptedDriveAs(p, 1);
    CHECK(r.error == KeyError::Unsupported);
    CHECK_EQ(r.message, std::string(kNewerDrive));
    CHECK(testing::openWithPassphraseAs(e, "pw", 2).ok());
    CHECK(testing::openUnencryptedDriveAs(p, 2).ok());
    makeItVersionOne(e, &c.drive.key);
    makeItVersionOne(p, nullptr);
    CHECK(testing::openWithPassphraseAs(e, "pw", 1).ok());
    CHECK(testing::openUnencryptedDriveAs(p, 1).ok());
    CHECK(openWithPassphrase(e, "pw").ok());
    CHECK(openUnencryptedDrive(p).ok());
}

TEST(drivekey_an_encrypted_drive_of_version_1_is_upgraded_once) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    makeItVersionOne(s, &c.drive.key);
    const std::string oldName = s.objects.begin()->first;
    KeyResult u = upgradeKeyObject(s, &c.drive.key);
    CHECK(u.ok());
    CHECK(u.upgraded);
    CHECK_EQ(s.objects.size(), size_t(1));          // the older object is gone
    CHECK(!s.objects.count(oldName));
    CHECK_EQ(versionOf(newestObject(s)), uint16_t(2));
    CHECK_EQ(u.drive.sequence, uint64_t(2));
    // Both locks still open it, and a build that knows only version 1 is now refused.
    KeyResult o = openWithPassphrase(s, "pw");
    CHECK(o.ok());
    CHECK(o.drive.key.key == c.drive.key.key);
    CHECK(openWithRecoveryKey(s, c.recoveryText).ok());
    CHECK(testing::openWithPassphraseAs(s, "pw", 1).error == KeyError::Unsupported);
    // A second call finds it current and writes nothing.
    KeyResult again = upgradeKeyObject(s, &c.drive.key);
    CHECK(again.ok());
    CHECK(!again.upgraded);
    CHECK_EQ(s.objects.size(), size_t(1));
}

TEST(drivekey_a_plain_drive_of_version_1_is_upgraded_and_one_with_no_key_object_gets_one) {
    jdtest::MemStore s;
    createUnencryptedDrive(s);
    makeItVersionOne(s, nullptr);
    KeyResult first = openUnencryptedDrive(s);
    KeyResult u = upgradeKeyObject(s, nullptr);
    CHECK(u.ok());
    CHECK(u.upgraded);
    CHECK_EQ(s.objects.size(), size_t(1));
    CHECK_EQ(versionOf(newestObject(s)), uint16_t(2));
    KeyResult now = openUnencryptedDrive(s);
    CHECK(now.ok());
    CHECK(now.drive.driveId == first.drive.driveId);   // the same drive
    CHECK_EQ(now.drive.sequence, uint64_t(2));
    CHECK(testing::openUnencryptedDriveAs(s, 1).error == KeyError::Unsupported);
    CHECK(!upgradeKeyObject(s, nullptr).upgraded);
    // A drive made before plain drives had key objects.
    jdtest::MemStore legacy;
    KeyResult made = upgradeKeyObject(legacy, nullptr);
    CHECK(made.ok());
    CHECK(made.upgraded);
    CHECK_EQ(legacy.objects.size(), size_t(1));
    CHECK(openUnencryptedDrive(legacy).ok());
    // An encrypted drive with no key object is left alone.
    jdtest::MemStore none;
    CHECK(upgradeKeyObject(none, &first.drive.key).ok());
    CHECK(none.objects.empty());
}

TEST(drivekey_the_upgrade_refuses_a_newer_object_and_leaves_a_stranger_alone) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    const std::string name = s.objects.begin()->first;
    const Bytes before = s.objects[name];
    // A drive of another key: its object does not check under this one, nothing is written.
    DriveKey other = DriveKey::generate();
    KeyResult r = upgradeKeyObject(s, &other);
    CHECK(r.ok());
    CHECK(!r.upgraded);
    CHECK(s.objects[name] == before);
    // A newer object: Unsupported, and nothing is written.
    s.objects[name] = withVersion(before, &c.drive.key, 3);
    r = upgradeKeyObject(s, &c.drive.key);
    CHECK(r.error == KeyError::Unsupported);
    CHECK_EQ(r.message, std::string(kNewerDrive));
    CHECK_EQ(s.objects.size(), size_t(1));
}

// ---- The upgrade only ever acts on a newest object it has read, whole, under this key; it never removes what it cannot check.

namespace {
// A bucket that runs `onList` once, at the first listing after a key object was read: another computer's write landing
// between the upgrade's read and its write. `afterPut` runs once after the first key object is put.
class RacyStore : public jdtest::MemStore {
public:
    std::function<void()> onList;
    std::function<void()> afterPut;
    bool seenGet = false, armed = false;
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        auto r = MemStore::getRange(k, o, l);
        if (armed) seenGet = true;
        return r;
    }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        if (armed && seenGet && onList) {
            auto h = std::move(onList);
            onList = nullptr;
            h();
        }
        return MemStore::list(p, a, n);
    }
    Status put(const std::string &k, const Bytes &d) override {
        Status st = MemStore::put(k, d);
        if (armed && afterPut && k.compare(0, 5, "keys/") == 0) {
            auto h = std::move(afterPut);
            afterPut = nullptr;
            h();
        }
        return st;
    }
};

// The object another computer writes when it changes the passphrase (made on a copy of the bucket, to be put by hand).
Bytes otherComputersChange(const jdtest::MemStore &s, const char *pw) {
    jdtest::MemStore scratch;
    scratch.objects = s.objects;
    KeyResult other = openWithPassphrase(scratch, "old");
    changePassphrase(scratch, other.drive, pw, kFast);
    return scratch.objects.rbegin()->second;
}

size_t keyObjects(const jdtest::MemStore &s) {
    size_t n = 0;
    for (const auto &o : s.objects) n += o.first.compare(0, 5, "keys/") == 0;
    return n;
}
}  // namespace

TEST(drivekey_a_damaged_or_foreign_newest_object_survives_the_upgrade) {
    jdtest::MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    makeItVersionOne(s, &c.drive.key);
    const auto ownOnly = s.objects;
    // Another drive's object (signed by another key) above ours.
    DriveKey other = DriveKey::generate();
    Bytes foreign = s.objects.begin()->second;
    foreign.resize(foreign.size() - 32);
    setSequence(foreign, 2);
    s.objects[keyObjectName(2, {1, 2, 3, 4, 5, 6, 7, 8})] = testing::signKeyObject(other, foreign);
    const auto before = s.objects;
    KeyResult u = upgradeKeyObject(s, &c.drive.key);
    CHECK(u.ok());
    CHECK(!u.upgraded);
    CHECK(s.objects == before);   // nothing written, nothing removed: the own v1 below it is not looked past to
    // A damaged newest (a byte flipped inside, so its tag fails).
    s.objects = ownOnly;
    Bytes bad = s.objects.begin()->second;
    bad.resize(bad.size() - 32);
    setSequence(bad, 2);
    Bytes signed2 = testing::signKeyObject(c.drive.key, bad);
    signed2[kHeader + 6] ^= 1;
    s.objects[keyObjectName(2, {9, 9, 9, 9, 9, 9, 9, 9})] = signed2;
    const auto before2 = s.objects;
    CHECK(upgradeKeyObject(s, &c.drive.key).ok());
    CHECK(s.objects == before2);
    // Not parseable at all.
    s.objects[keyObjectName(3, {1, 1, 1, 1, 1, 1, 1, 1})] = Bytes(60, 7);
    const auto before3 = s.objects;
    CHECK(upgradeKeyObject(s, &c.drive.key).ok());
    CHECK(s.objects == before3);
    // The same on a plain drive.
    jdtest::MemStore p;
    createUnencryptedDrive(p);
    makeItVersionOne(p, nullptr);
    p.objects[keyObjectName(2, {1, 2, 3, 4, 5, 6, 7, 8})] = Bytes(41, 0);
    const auto pb = p.objects;
    CHECK(upgradeKeyObject(p, nullptr).ok());
    CHECK(p.objects == pb);
}

TEST(drivekey_a_passphrase_change_landing_during_the_upgrade_is_not_lost) {
    RacyStore s;
    KeyResult c = createEncryptedDrive(s, "old", kFast);
    makeItVersionOne(s, &c.drive.key);
    const Bytes change = otherComputersChange(s, "new");
    // The change lands (the object the other computer wrote, at the next sequence) after the upgrade read the locks.
    s.onList = [&] { s.objects[keyObjectName(2, {0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa})] = change; };
    s.armed = true;
    KeyResult u = upgradeKeyObject(s, &c.drive.key);
    s.armed = false;
    CHECK(u.ok());
    CHECK(!u.upgraded);   // it saw the change and wrote nothing; the next open tries again
    CHECK(openWithPassphrase(s, "new").ok());
    CHECK(openWithRecoveryKey(s, c.recoveryText).ok());
    CHECK_EQ(keyObjects(s), size_t(2));
    // The next try finds the newest object current, and removes what it replaced.
    CHECK(upgradeKeyObject(s, &c.drive.key).ok());
    CHECK_EQ(keyObjects(s), size_t(1));
    CHECK(openWithPassphrase(s, "new").ok());
    CHECK(!openWithPassphrase(s, "old").ok());
}

TEST(drivekey_a_change_at_the_same_sequence_as_the_upgrade_is_not_lost) {
    RacyStore s;
    KeyResult c = createEncryptedDrive(s, "old", kFast);
    makeItVersionOne(s, &c.drive.key);
    const Bytes change = otherComputersChange(s, "new");
    // The other computer's object lands right after ours is put: both at sequence 2, and the name decides which is newest.
    s.afterPut = [&] { s.objects[keyObjectName(2, {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff})] = change; };
    s.armed = true;
    KeyResult u = upgradeKeyObject(s, &c.drive.key);
    s.armed = false;
    CHECK(u.ok());
    CHECK(!u.upgraded);
    CHECK_EQ(keyObjects(s), size_t(2));   // the own v1 stays, ours is taken back, theirs stays
    CHECK(openWithPassphrase(s, "new").ok());
    CHECK(!openWithPassphrase(s, "old").ok());
    // Two computers upgrading at once with the locks unchanged: however it ends, the drive opens and nothing is lost.
    RacyStore t;
    KeyResult d = createEncryptedDrive(t, "pw", kFast);
    makeItVersionOne(t, &d.drive.key);
    jdtest::MemStore twin;
    twin.objects = t.objects;
    CHECK(upgradeKeyObject(twin, &d.drive.key).upgraded);
    const auto theirs = *twin.objects.rbegin();
    t.afterPut = [&] { t.objects[theirs.first] = theirs.second; };
    t.armed = true;
    CHECK(upgradeKeyObject(t, &d.drive.key).ok());
    t.armed = false;
    CHECK(openWithPassphrase(t, "pw").ok());
    CHECK(openWithRecoveryKey(t, d.recoveryText).ok());
    CHECK(upgradeKeyObject(t, &d.drive.key).ok());
    CHECK_EQ(keyObjects(t), size_t(1));
}

TEST(drivekey_a_stop_between_the_write_and_the_remove_is_finished_at_the_next_open) {
    NoRemoveStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    makeItVersionOne(s, &c.drive.key);
    KeyResult u = upgradeKeyObject(s, &c.drive.key);
    CHECK(u.ok());
    CHECK_EQ(keyObjects(s), size_t(2));   // the old one is left behind, as after a crash
    KeyResult o = openWithPassphrase(s, "pw");
    CHECK(o.ok());
    CHECK_EQ(o.drive.sequence, uint64_t(2));
    // A foreign object below the new one is not what was replaced: it stays.
    DriveKey other = DriveKey::generate();
    Bytes foreign = newestObject(s);
    foreign.resize(foreign.size() - 32);
    foreign[11] ^= 1;   // another drive's id
    setSequence(foreign, 1);
    s.objects[keyObjectName(1, {5, 5, 5, 5, 5, 5, 5, 5})] = testing::signKeyObject(other, foreign);
    jdtest::MemStore normal;
    normal.objects = s.objects;
    KeyResult again = upgradeKeyObject(normal, &c.drive.key);
    CHECK(again.ok());
    CHECK(!again.upgraded);
    CHECK_EQ(keyObjects(normal), size_t(2));   // the own v1 went, the stranger stayed, the v2 stayed
    CHECK(openWithPassphrase(normal, "pw").ok());
    // A plain drive: the same.
    NoRemoveStore p;
    createUnencryptedDrive(p);
    makeItVersionOne(p, nullptr);
    CHECK(upgradeKeyObject(p, nullptr).upgraded);
    CHECK_EQ(keyObjects(p), size_t(2));
    jdtest::MemStore pn;
    pn.objects = p.objects;
    CHECK(upgradeKeyObject(pn, nullptr).ok());
    CHECK_EQ(keyObjects(pn), size_t(1));
    CHECK(openUnencryptedDrive(pn).ok());
}

TEST(drivekey_two_computers_that_make_the_key_object_of_a_plain_drive_make_the_same_one) {
    jdtest::MemStore a, b, shared;
    KeyResult ra = upgradeKeyObject(a, nullptr);
    KeyResult rb = upgradeKeyObject(b, nullptr);   // (each saw an empty bucket)
    CHECK(ra.ok() && rb.ok());
    CHECK(ra.drive.driveId == rb.drive.driveId);
    CHECK(a.objects == b.objects);   // the same name and the same bytes
    shared.objects = a.objects;
    for (const auto &o : b.objects) shared.objects[o.first] = o.second;
    CHECK_EQ(keyObjects(shared), size_t(1));
    KeyResult o = openUnencryptedDrive(shared);
    CHECK(o.ok());
    CHECK(o.drive.driveId == ra.drive.driveId);
    CHECK(!upgradeKeyObject(shared, nullptr).upgraded);
}

TEST(drivekey_version_0_is_damaged_not_newer) {
    jdtest::MemStore s;
    createUnencryptedDrive(s);
    s.objects.begin()->second = withVersion(s.objects.begin()->second, nullptr, 0);
    KeyResult r = openUnencryptedDrive(s);
    CHECK(r.error == KeyError::NoKeyObject);   // skipped as damaged, as any damaged object is
    CHECK_EQ(r.drive.skipped.size(), size_t(1));
    const auto before = s.objects;
    KeyResult u = upgradeKeyObject(s, nullptr);
    CHECK(u.ok());
    CHECK(s.objects == before);
    jdtest::MemStore e;
    KeyResult c = createEncryptedDrive(e, "pw", kFast);
    e.objects.begin()->second = withVersion(e.objects.begin()->second, &c.drive.key, 0);
    CHECK(openWithPassphrase(e, "pw").error != KeyError::Unsupported);
}
