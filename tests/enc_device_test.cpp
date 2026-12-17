// Devices on an encrypted drive: the same results as on a plain drive,
// nothing readable in the bucket, sealed journals that refuse a plain or moved
// batch, and the pin that stops a downgrade.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <regex>
#include <set>
#ifndef _WIN32
#include <unistd.h>
#endif
#include "check.h"
#include "device.h"
#include "drivekey.h"
#include "drivestate.h"
#include "freedindex.h"
#include "folderpolicy.h"
#include "memstore.h"
#include "platform.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

Bytes text(const std::string &tag, size_t n) {
    std::string s;
    for (int i = 0; s.size() < n; ++i)
        s += tag + " line " + std::to_string(i) + ": entry " + std::to_string(uint64_t(i) * 7919 % 100003) + " approved.\n";
    s.resize(n);
    return Bytes(s.begin(), s.end());
}

void stamp(const fs::path &p) {
    static int counter = 0;
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

void writeFile(const fs::path &p, const Bytes &b) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    stamp(p);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

using Image = std::map<std::string, Bytes>;  // path -> bytes; a folder is "path/"
Image imageOf(const fs::path &root) {
    Image im;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        std::string rel = fs::relative(it->path(), root).generic_string();
        if (it->is_directory()) im[rel + "/"] = Bytes();
        else if (it->is_regular_file()) im[rel] = readFile(it->path());
    }
    return im;
}

// The date in a conflict copy's name is the day the test ran.
Image withoutDates(const Image &in) {
    static const std::regex date(", [0-9]{4}-[0-9]{2}-[0-9]{2}\\)");
    Image out;
    for (const auto &kv : in) out[std::regex_replace(kv.first, date, ")")] = kv.second;
    return out;
}

std::shared_ptr<const OwnedCrypto> newCrypto() { return OwnedCrypto::make(DriveKey::generate()); }

struct Node {
    fs::path root, state;
    ObjectStore *store;
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, std::shared_ptr<const OwnedCrypto> c)
        : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        options.displayName = name;
        options.reserveBytes = 1 << 20;
        options.packTarget = 64 * 1024;
        options.crypto = std::move(c);
        fs::create_directories(root);
        restart();
    }
    void restart() { dev.reset(new Device(*store, root, state, options)); }
    bool sync() {
        auto r = dev->sync();
        CHECK(r.ok());
        if (!r.ok()) std::printf("  sync: %s\n", r.status.message.c_str());
        return r.ok();
    }
};

const Bytes kLedger = text("customer ledger", 300000);
const Bytes kLedgerA = text("ledger edited by Alice", 120000);
const Bytes kLedgerB = text("ledger edited by Bruno", 120000);
const Bytes kBeach = randomBytes(5, 100000);
const Bytes kNote = text("quarterly forecast", 2000);

// A and B on one bucket: create, edit, delete, conflict, pull. Returns A's folder.
Image scenario(const fs::path &base, MemStore &mem, std::shared_ptr<const OwnedCrypto> c) {
    Node a(base, "AliceLaptop", mem, c), b(base, "BrunoDesktop", mem, c);
    writeFile(a.root / "finance" / "ledger.txt", kLedger);
    writeFile(a.root / "photos" / "vacation" / "beach.dat", kBeach);
    writeFile(a.root / "notes.txt", kNote);
    fs::create_directories(a.root / "secretplans");
    CHECK(a.sync());
    CHECK(b.sync());
    CHECK(withoutDates(imageOf(a.root)) == withoutDates(imageOf(b.root)));
    CHECK(readFile(b.root / "finance" / "ledger.txt") == kLedger);
    // Both edit the ledger before either sees the other: a conflict copy. A also deletes the photo.
    writeFile(a.root / "finance" / "ledger.txt", kLedgerA);
    writeFile(b.root / "finance" / "ledger.txt", kLedgerB);
    fs::remove(a.root / "photos" / "vacation" / "beach.dat");
    writeFile(b.root / "added by bruno.txt", text("bruno", 5000));
    CHECK(a.sync());
    CHECK(b.sync());
    CHECK(a.sync());
    CHECK(b.sync());
    Image ia = withoutDates(imageOf(a.root)), ib = withoutDates(imageOf(b.root));
    CHECK(ia == ib);
    size_t copies = 0;
    for (const auto &kv : ia) copies += kv.first.find("(changed on") != std::string::npos;
    CHECK_EQ(copies, size_t(1));
    CHECK(!ia.count("photos/vacation/beach.dat"));
    CHECK(ia.count("added by bruno.txt") == 1);
    return ia;
}

bool contains(const std::string &hay, const std::string &needle) { return hay.find(needle) != std::string::npos; }

std::string everything(MemStore &m) {
    std::string all;
    for (auto &kv : m.objects) {
        all += kv.first;
        all.append(kv.second.begin(), kv.second.end());
    }
    return all;
}

// Windows of 64 bytes from the file, at both ends and every few thousand bytes between.
std::vector<std::string> windows(const Bytes &b) {
    std::vector<std::string> w;
    for (size_t at = 0; at + 64 <= b.size(); at += 5003) w.emplace_back(b.begin() + at, b.begin() + at + 64);
    w.emplace_back(b.end() - 64, b.end());
    return w;
}

const PassphraseParams kFast{1, 8192};

}  // namespace

TEST(encdev_two_devices_on_an_encrypted_drive_match_a_plain_drive) {
    fs::path base = freshDir("encdev_two");
    MemStore plain, enc;
    Image p = scenario(base / "plain", plain, nullptr);
    Image e = scenario(base / "enc", enc, newCrypto());
    CHECK(p == e);
    CHECK(!e.empty());
}

TEST(encdev_nothing_readable_is_left_in_the_bucket) {
    fs::path base = freshDir("encdev_secret");
    MemStore plain, enc;
    scenario(base / "plain", plain, nullptr);
    scenario(base / "enc", enc, newCrypto());
    const std::string p = everything(plain), e = everything(enc);
    const char *names[] = {"ledger", "finance", "photos", "vacation", "beach", "notes.txt", "secretplans",
                           "AliceLaptop", "BrunoDesktop", "bruno.txt"};
    std::vector<std::string> runs;
    for (const Bytes *f : {&kLedger, &kLedgerA, &kLedgerB, &kBeach, &kNote})
        for (const std::string &w : windows(*f)) runs.push_back(w);
    CHECK(runs.size() > 100);
    for (const char *n : names) {
        CHECK(contains(p, n));    // the plain drive does show it, so this test can fail
        CHECK(!contains(e, n));
        if (contains(e, n)) std::printf("  found in the encrypted bucket: %s\n", n);
    }
    size_t seenPlain = 0, seenEnc = 0;
    for (const std::string &w : runs) {
        seenPlain += contains(p, w);
        seenEnc += contains(e, w);
    }
    CHECK(seenPlain >= runs.size() / 2);
    CHECK_EQ(seenEnc, size_t(0));
}

namespace {
struct Pair {
    fs::path base;
    MemStore mem;
    std::shared_ptr<const OwnedCrypto> crypto;
    std::unique_ptr<Node> a, b;
    Pair(const std::string &name, bool encrypted) : base(freshDir(name)) {
        if (encrypted) crypto = newCrypto();
        a.reset(new Node(base, "A", mem, crypto));
        b.reset(new Node(base, "B", mem, crypto));
        writeFile(a->root / "keep.txt", text("keep me", 3000));
        CHECK(a->sync());
        CHECK(b->sync());
        CHECK(fs::exists(b->root / "keep.txt"));
    }
    std::string aKey(uint64_t seq = 1) const { return journalKey(a->dev->id(), seq); }
    // A batch from a made-up device that deletes keep.txt, in plain form.
    std::pair<std::string, Bytes> forgedDelete() const {
        Batch fb;
        fb.device.fill(0x77);
        fb.deviceName = "Mallory";
        fb.sequence = 1;
        fb.lamport = 1000;
        fb.timeMs = 1700000000000LL;
        Change c;
        c.kind = Change::Delete;
        c.path = "keep.txt";
        c.base.device = a->dev->id();
        c.base.sequence = 1;
        c.base.index = 0;
        fb.changes.push_back(c);
        auto bytes = encodeBatch(fb);
        CHECK(bytes.ok());
        return {journalKey(fb.device, 1), bytes.value};
    }
};
}  // namespace

TEST(encdev_a_plain_batch_in_an_encrypted_journal_is_damaged_and_not_applied) {
    // Control: on a plain drive the same forged batch does delete the file.
    {
        Pair p("encdev_forge_ctl", false);
        auto f = p.forgedDelete();
        p.mem.objects[f.first] = f.second;
        CHECK(p.b->dev->pull().ok());
        CHECK(!fs::exists(p.b->root / "keep.txt"));
    }
    Pair p("encdev_forge", true);
    auto f = p.forgedDelete();
    p.mem.objects[f.first] = f.second;
    auto pulled = p.b->dev->pull();
    CHECK(pulled.ok());
    CHECK(fs::exists(p.b->root / "keep.txt"));  // the delete was not applied
    CHECK_EQ(pulled.value.damagedJournalKeys.size(), size_t(1));
    CHECK(pulled.value.damagedJournalKeys == std::vector<std::string>{f.first});
    // Reader level: the good batch before it still reads, the plain one is the damaged key.
    JournalReader rd(p.mem, p.crypto->crypto());
    std::string damaged;
    DeviceId mallory;
    mallory.fill(0x77);
    auto got = rd.readAfter(mallory, 0, SIZE_MAX, &damaged);
    CHECK(!got.ok());
    CHECK_EQ(damaged, f.first);
    CHECK(got.value.empty());
    CHECK(!isUnknownKeyBatch(got.status));
}

TEST(encdev_a_sealed_batch_in_a_plain_journal_is_damaged_and_not_applied) {
    Pair p("encdev_forge_rev", false);
    auto enc = newCrypto();
    auto f = p.forgedDelete();
    Bytes sealed = seal(*enc->crypto()->key, Purpose::Journals, f.second, Bytes(f.first.begin(), f.first.end()));
    p.mem.objects[f.first] = sealed;
    auto pulled = p.b->dev->pull();
    CHECK(pulled.ok());
    CHECK(fs::exists(p.b->root / "keep.txt"));
    CHECK_EQ(pulled.value.damagedJournalKeys.size(), size_t(1));
}

TEST(encdev_a_batch_moved_to_another_name_is_damaged) {
    Pair p("encdev_moved", true);
    writeFile(p.a->root / "second.txt", text("second", 2000));
    CHECK(p.a->sync());
    const Bytes b1 = p.mem.objects[p.aKey(1)];
    const Bytes b2 = p.mem.objects[p.aKey(2)];
    JournalReader rd(p.mem, p.crypto->crypto());
    std::string damaged;
    // To the next sequence of the same device, to a gap-free place that would be read.
    p.mem.objects[p.aKey(3)] = b1;
    auto got = rd.readAfter(p.a->dev->id(), 0, SIZE_MAX, &damaged);
    CHECK_EQ(got.value.size(), size_t(2));
    CHECK_EQ(damaged, p.aKey(3));
    // To another device's folder, sequence 1.
    DeviceId other;
    other.fill(0x42);
    p.mem.objects[journalKey(other, 1)] = b1;
    damaged.clear();
    got = rd.readAfter(other, 0, SIZE_MAX, &damaged);
    CHECK(!got.ok());
    CHECK_EQ(damaged, journalKey(other, 1));
    // Batch 2 under the name of batch 1 (same device, other sequence).
    p.mem.objects[journalKey(other, 2)] = b2;
    p.mem.objects[p.aKey(3)] = b2;
    damaged.clear();
    got = rd.readAfter(p.a->dev->id(), 2, SIZE_MAX, &damaged);
    CHECK_EQ(damaged, p.aKey(3));
    // And the untouched ones still open.
    got = rd.readAfter(p.a->dev->id(), 0, 2, &damaged);
    CHECK(got.ok());
    CHECK_EQ(got.value.size(), size_t(2));
}

TEST(encdev_a_batch_with_a_key_number_the_drive_lacks_is_unknown_key_damage) {
    Pair p("encdev_unknownkey", true);
    DriveKey k2 = DriveKey::generate();
    k2.driveId = p.crypto->driveId();
    k2.number = 2;
    const std::string key = p.aKey(1);
    Bytes plain = p.mem.objects[key];
    // Open the real one to get the plain batch, then seal it again under key number 2.
    auto dec = decodeBatch(plain, key, p.crypto->crypto());
    CHECK(dec.ok());
    auto enc = encodeBatch(dec.value);
    CHECK(enc.ok());
    p.mem.objects[key] = seal(k2, Purpose::Journals, enc.value, Bytes(key.begin(), key.end()));
    auto r = decodeBatch(p.mem.objects[key], key, p.crypto->crypto());
    CHECK(!r.ok());
    CHECK(isUnknownKeyBatch(r.status));
    CHECK_EQ(r.status.code, Status::Corrupt);
}

TEST(encdev_a_device_reopened_with_the_wrong_kind_of_drive_refuses_and_writes_nothing) {
    fs::path base = freshDir("encdev_pin");
    MemStore mem;
    auto good = newCrypto();
    Node a(base, "A", mem, good);
    writeFile(a.root / "f.txt", text("pinned", 4000));
    CHECK(a.sync());
    const Image folder = imageOf(a.root);
    const std::map<std::string, Bytes> bucket = mem.objects;
    CHECK(fs::exists(a.state / "pin"));
    const Bytes pin = readFile(a.state / "pin");
    auto expectRefused = [&](std::shared_ptr<const OwnedCrypto> c, const char *what) {
        CountingStore cs(mem);
        Device::Options o = a.options;
        o.crypto = std::move(c);
        Device d(cs, a.root, a.state, o);
        Status st = d.open();
        CHECK(!st.ok());
        CHECK_EQ(st.code, Status::DriveMismatch);
        auto pub = d.publish();
        CHECK_EQ(pub.status.code, Status::DriveMismatch);
        auto pul = d.pull();
        CHECK_EQ(pul.status.code, Status::DriveMismatch);
        auto syn = d.sync();
        CHECK_EQ(syn.status.code, Status::DriveMismatch);
        if (cs.total() != 0 || cs.puts != 0 || cs.removes != 0) std::printf("  %s: store was touched\n", what);
        CHECK_EQ(cs.total(), 0);
        CHECK_EQ(cs.puts, 0);
        CHECK_EQ(cs.removes, 0);
        CHECK(mem.objects == bucket);
        CHECK(imageOf(a.root) == folder);
        CHECK(readFile(a.state / "pin") == pin);
    };
    expectRefused(nullptr, "no crypto");
    expectRefused(newCrypto(), "another drive's key");
    // The right key still opens it.
    Node again(base, "A", mem, good);
    CHECK(again.dev->open().ok());
    // A plain device handed crypto.
    MemStore plainMem;
    Node q(base, "Q", plainMem, nullptr);
    writeFile(q.root / "q.txt", text("plain", 100));
    CHECK(q.sync());
    const auto plainBucket = plainMem.objects;
    const Image qFolder = imageOf(q.root);
    CountingStore cs(plainMem);
    Device::Options o = q.options;
    o.crypto = good;
    Device d(cs, q.root, q.state, o);
    CHECK_EQ(d.sync().status.code, Status::DriveMismatch);
    CHECK_EQ(cs.total(), 0);
    CHECK(plainMem.objects == plainBucket);
    CHECK(imageOf(q.root) == qFolder);
}

TEST(encdev_a_state_folder_from_before_pins_is_taken_for_a_plain_drive) {
    fs::path base = freshDir("encdev_oldstate");
    MemStore mem;
    Node q(base, "Q", mem, nullptr);
    writeFile(q.root / "q.txt", text("plain", 100));
    CHECK(q.sync());
    fs::remove(q.state / "pin");
    q.options.crypto = newCrypto();
    q.restart();
    CHECK_EQ(q.dev->open().code, Status::DriveMismatch);
    q.options.crypto = nullptr;
    q.restart();
    CHECK(q.dev->open().ok());
}

TEST(encdev_a_none_key_object_planted_over_an_encrypted_drive_is_not_a_success) {
    MemStore s;
    KeyResult c = createEncryptedDrive(s, "pw", kFast);
    CHECK(c.ok());
    CHECK(openWithPassphrase(s, "pw").ok());
    MemStore scratch;
    CHECK(createUnencryptedDrive(scratch).ok());
    Bytes none = scratch.objects.begin()->second;
    none[33] = 9;  // its own sequence, as the name says
    s.objects["keys/000000000009-0000000000000000"] = none;
    KeyResult r = openWithPassphrase(s, "pw");
    CHECK(!r.ok());
    CHECK(r.error == KeyError::NotEncrypted);
    CHECK(openWithRecoveryKey(s, c.recoveryText).error == KeyError::NotEncrypted);
    // Only the explicit call takes it as a plain drive.
    CHECK(openUnencryptedDrive(s).ok());
}

namespace {
std::string pinText(const fs::path &state) {
    Bytes b = readFile(state / "pin");
    return std::string(b.begin(), b.end());
}
std::shared_ptr<const OwnedCrypto> cryptoOf(const KeyResult &r) { return OwnedCrypto::make(r.drive.key, r.drive.sequence); }
}  // namespace

TEST(encdev_the_pin_refuses_an_older_key_object_than_it_has_seen) {
    fs::path base = freshDir("encdev_pinseq");
    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    CHECK(made.ok());
    const Bytes firstObject = mem.objects.begin()->second;
    const std::string firstName = mem.objects.begin()->first;
    KeyResult opened = openWithPassphrase(mem, "pw");
    CHECK(changePassphrase(mem, opened.drive, "pw2", kFast).ok());
    CHECK_EQ(opened.drive.sequence, uint64_t(2));
    // A device opened at sequence 1, then 2 (a normal change): accepted, and the pin moves up.
    Node a(base, "A", mem, cryptoOf(made));
    writeFile(a.root / "a.txt", text("a", 3000));
    CHECK(a.sync());
    CHECK(pinText(a.state).find("sequence 1\n") != std::string::npos);
    a.options.crypto = cryptoOf(openWithPassphrase(mem, "pw2"));
    a.restart();
    CHECK(a.sync());
    CHECK(pinText(a.state).find("sequence 2\n") != std::string::npos);
    CHECK(pinText(a.state).find("sequence 1\n") == std::string::npos);
    // The newest object is deleted and the first put back: that is the old passphrase working again.
    mem.objects.clear();
    mem.objects[firstName] = firstObject;
    KeyResult back = openWithPassphrase(mem, "pw");
    CHECK(back.ok());
    CHECK_EQ(back.drive.sequence, uint64_t(1));
    CountingStore cs(mem);
    const auto bucket = mem.objects;
    Device::Options o = a.options;
    o.crypto = cryptoOf(back);
    Device d(cs, a.root, a.state, o);
    CHECK_EQ(d.open().code, Status::DriveMismatch);
    CHECK_EQ(cs.total(), 0);
    CHECK(mem.objects == bucket);
    CHECK(pinText(a.state).find("sequence 2\n") != std::string::npos);
}

TEST(encdev_a_pin_from_before_sequences_loads_as_zero_and_is_brought_up) {
    fs::path base = freshDir("encdev_pinold");
    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    Node a(base, "A", mem, cryptoOf(made));
    CHECK(a.sync());
    const std::string old = "JDPIN 1\nencrypted " + toHex(DeviceId(made.drive.driveId)) + "\n";
    Bytes raw(old.begin(), old.end());
    {
        std::ofstream f(a.state / "pin", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char *>(raw.data()), std::streamsize(raw.size()));
    }
    a.restart();
    CHECK(a.sync());
    CHECK(pinText(a.state).find("sequence 1\n") != std::string::npos);
}

TEST(encdev_a_pin_that_cannot_be_read_or_parsed_is_a_refusal_not_a_new_pin) {
    fs::path base = freshDir("encdev_pinbad");
    MemStore mem;
    Node a(base, "A", mem, newCrypto());
    CHECK(a.sync());
    // Garbage: refused, and left as it was.
    const std::string junk = "not a pin at all\n";
    {
        std::ofstream f(a.state / "pin", std::ios::binary | std::ios::trunc);
        f.write(junk.data(), std::streamsize(junk.size()));
    }
    a.restart();
    CHECK_EQ(a.dev->open().code, Status::DriveMismatch);
    CHECK_EQ(pinText(a.state), junk);
    // A pin that exists but cannot be read (a folder where the file should be): refused too.
    fs::remove(a.state / "pin");
    fs::create_directories(a.state / "pin");
    a.restart();
    CHECK_EQ(a.dev->open().code, Status::DriveMismatch);
    CHECK(fs::is_directory(a.state / "pin"));
}

namespace jd {
struct DevicePinAccess {
    static Status raise(Device &d, int version) { return d.raisePinTo(version); }
    static int pin(Device &d) { return d.pinVersion_; }
};
}  // namespace jd

namespace {
void putPin(const fs::path &state, const std::string &t) {
    std::ofstream f(state / "pin", std::ios::binary | std::ios::trunc);
    f.write(t.data(), std::streamsize(t.size()));
}
// The pin as main (096cb9d) writes it: read from Device::checkPin there, not captured from a run.
std::string goldenPin(int version, const KeyResult *k, uint64_t seq) {
    std::string t = "JDPIN " + std::to_string(version) + "\n";
    if (!k) return t + "plain\n";
    return t + "encrypted " + toHex(DeviceId(k->drive.driveId)) + "\nsequence " + std::to_string(seq) + "\n";
}
}  // namespace

TEST(encdev_pin_golden_bytes_for_a_plain_and_an_encrypted_drive) {
    fs::path base = freshDir("encdev_pingold");
    MemStore mem;
    Node p(base, "P", mem, nullptr);
    CHECK(p.sync());
    CHECK_EQ(pinText(p.state), goldenPin(1, nullptr, 0));
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    Node a(base, "A", mem, cryptoOf(made));
    CHECK(a.sync());
    CHECK_EQ(pinText(a.state), goldenPin(1, &made, 1));
    KeyResult opened = openWithPassphrase(mem, "pw");
    CHECK(changePassphrase(mem, opened.drive, "pw2", kFast).ok());
    a.options.crypto = cryptoOf(openWithPassphrase(mem, "pw2"));
    a.restart();
    CHECK(a.sync());
    CHECK_EQ(pinText(a.state), goldenPin(1, &made, 2));
}

TEST(encdev_a_pin_two_stays_pin_two_and_still_guards_the_sequence) {
    fs::path base = freshDir("encdev_pin2");
    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    Node a(base, "A", mem, cryptoOf(made));
    CHECK(a.sync());
    putPin(a.state, goldenPin(2, &made, 1));
    a.restart();
    CHECK(a.sync());
    CHECK_EQ(pinText(a.state), goldenPin(2, &made, 1));
    KeyResult opened = openWithPassphrase(mem, "pw");
    CHECK(changePassphrase(mem, opened.drive, "pw2", kFast).ok());
    a.options.crypto = cryptoOf(openWithPassphrase(mem, "pw2"));
    a.restart();
    CHECK(a.sync());
    CHECK_EQ(pinText(a.state), goldenPin(2, &made, 2));
    // A lower sequence is refused, and the file is left alone.
    putPin(a.state, goldenPin(2, &made, 5));
    a.restart();
    CHECK_EQ(a.dev->open().code, Status::DriveMismatch);
    CHECK_EQ(pinText(a.state), goldenPin(2, &made, 5));
    // A wrong kind with pin 2 is refused as with pin 1.
    putPin(a.state, "JDPIN 2\nplain\n");
    a.restart();
    CHECK_EQ(a.dev->open().code, Status::DriveMismatch);
    Node p(base, "P", mem, nullptr);
    CHECK(p.sync());
    putPin(p.state, "JDPIN 2\nplain\n");
    p.restart();
    CHECK(p.sync());
    CHECK_EQ(pinText(p.state), "JDPIN 2\nplain\n");
    putPin(p.state, "JDPIN 2\nencrypted 00000000000000000000000000000000\n");
    p.restart();
    CHECK_EQ(p.dev->open().code, Status::DriveMismatch);
}

TEST(encdev_a_newer_pin_has_its_own_refusal_and_other_versions_are_damaged) {
    fs::path base = freshDir("encdev_pinver");
    MemStore mem;
    Node p(base, "P", mem, nullptr);
    CHECK(p.sync());
    for (const char *v : {"JDPIN 3\nplain\n", "JDPIN 10\nplain\n", "JDPIN 99999\nplain\n"}) {
        putPin(p.state, v);
        p.restart();
        Status st = p.dev->open();
        CHECK_EQ(st.code, Status::DriveMismatch);
        CHECK(st.message.find("newer JeffDrive") != std::string::npos);
        CHECK_EQ(pinText(p.state), std::string(v));
    }
    const std::string many(40, '9');
    for (const std::string &v :
         {std::string("JDPIN 0\nplain\n"), std::string("JDPIN 02\nplain\n"), std::string("JDPIN 2 \nplain\n"),
          std::string("JDPIN  2\nplain\n"), std::string("jdpin 2\nplain\n"), "JDPIN " + many + "\nplain\n",
          std::string("JDPIN 2\nplain"), std::string("JDPIN 2x\nplain\n"), std::string("JDPIN \nplain\n"),
          std::string("JDPIN 3\n"), std::string("JDPIN 1 \nplain\n")}) {
        putPin(p.state, v);
        p.restart();
        Status st = p.dev->open();
        CHECK_EQ(st.code, Status::DriveMismatch);
        if (v.compare(0, 8, "JDPIN 3\n") != 0) CHECK(st.message.find("damaged") != std::string::npos);
        CHECK_EQ(pinText(p.state), v);
    }
}

TEST(encdev_raising_the_pin_keeps_the_rest_and_never_lowers_it) {
    fs::path base = freshDir("encdev_pinraise");
    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    Node a(base, "A", mem, cryptoOf(made));
    CHECK(a.sync());
    CHECK(DevicePinAccess::raise(*a.dev, 2).ok());
    CHECK_EQ(pinText(a.state), goldenPin(2, &made, 1));
    CHECK(DevicePinAccess::raise(*a.dev, 1).ok());
    CHECK_EQ(pinText(a.state), goldenPin(2, &made, 1));
    CHECK(!DevicePinAccess::raise(*a.dev, 3).ok());
    CHECK_EQ(pinText(a.state), goldenPin(2, &made, 1));
    a.restart();
    CHECK(a.sync());
    Node p(base, "P", mem, nullptr);
    CHECK(p.sync());
    CHECK(DevicePinAccess::raise(*p.dev, 2).ok());
    CHECK_EQ(pinText(p.state), "JDPIN 2\nplain\n");
    putPin(p.state, "garbage\n");
    CHECK(!DevicePinAccess::raise(*p.dev, 2).ok());
    CHECK_EQ(pinText(p.state), "garbage\n");
}

TEST(encdev_a_device_with_another_drives_key_applies_and_deletes_nothing) {
    Pair p("encdev_wrongkey", true);
    writeFile(p.a->root / "two.txt", text("two", 5000));
    CHECK(p.a->sync());
    Node c(p.base, "C", p.mem, newCrypto());
    writeFile(c.root / "mine.txt", text("mine", 3000));
    const Image before = imageOf(c.root);
    const auto bucket = p.mem.objects;
    auto pulled = c.dev->pull();
    CHECK_EQ(pulled.value.fetched, uint64_t(0));
    CHECK_EQ(pulled.value.deleted, uint64_t(0));
    CHECK(imageOf(c.root) == before);
    CHECK_EQ(pulled.value.damagedJournalKeys.size(), size_t(1));  // A's journal, stopped at its first batch
    CHECK(p.mem.objects.size() >= bucket.size());
}

TEST(encdev_verify_repairs_a_bad_location_on_an_encrypted_drive) {
    fs::path base = freshDir("encdev_verify");
    MemStore mem;
    auto c = newCrypto();
    Node a(base, "A", mem, c), b(base, "B", mem, c);
    const Bytes data = randomBytes(77, 300000);
    writeFile(a.root / "big.bin", data);
    writeFile(a.root / "small.txt", Bytes{'h', 'i'});
    CHECK(a.sync());
    size_t packs = 0;
    for (auto &kv : mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) { kv.second[100] ^= 0x55; ++packs; }
    CHECK(packs >= 1);
    auto g = b.dev->pull();
    CHECK(g.ok());
    CHECK(g.value.failed >= 1);
    auto v = a.dev->verify();
    CHECK(v.ok());
    CHECK_EQ(v.value.piecesBad, uint64_t(1));  // byte 100 lies in the big piece; in the small pack it hits the index, which no longer lists it
    CHECK(v.value.filesRestored >= 1);
    CHECK(b.dev->pull().ok());
    CHECK(readFile(b.root / "big.bin") == data);
    CHECK(readFile(b.root / "small.txt") == (Bytes{'h', 'i'}));
}

TEST(encdev_verify_finds_nothing_wrong_on_an_untouched_encrypted_drive) {
    fs::path base = freshDir("encdev_verify_clean");
    MemStore mem;
    auto c = newCrypto();
    Node a(base, "A", mem, c);
    writeFile(a.root / "big.bin", randomBytes(78, 300000));
    writeFile(a.root / "small.txt", Bytes{'h', 'i'});
    CHECK(a.sync());
    const auto bucket = mem.objects;
    CountingStore counted(mem);
    a.store = &counted;
    a.restart();
    auto v = a.dev->verify();
    CHECK(v.ok());
    CHECK(v.value.piecesChecked >= 1);
    CHECK_EQ(v.value.piecesBad, uint64_t(0));
    CHECK_EQ(v.value.filesRestored, uint64_t(0));
    CHECK_EQ(counted.puts, 0);
    CHECK(mem.objects == bucket);
}

TEST(encdev_a_publish_stopped_before_its_snapshot_recovers_on_an_encrypted_drive) {
    int covered = 0;
    for (size_t stopAt = 1; stopAt < 20; ++stopAt) {
        fs::path base = freshDir("encdev_stop");
        MemStore mem;
        auto c = newCrypto();
        Node a(base, "A", mem, c), b(base, "B", mem, c);
        a.options.changesPerBatch = 1;
        a.restart();
        for (int i = 0; i < 4; ++i) writeFile(a.root / ("f" + std::to_string(i) + ".txt"), text("file" + std::to_string(i), 3000));
        bool stopped = false;
        a.dev->hooks.stopAfterBatch = [&](size_t n) { return stopped = (n == stopAt); };
        auto r = a.dev->publish();
        if (!stopped) { CHECK(r.ok()); break; }
        CHECK(!r.ok());
        ++covered;
        a.restart();  // as if started again
        CHECK(a.sync());
        CHECK(b.sync());
        CHECK(imageOf(a.root) == imageOf(b.root));
        CHECK_EQ(imageOf(b.root).size(), size_t(4));
        CHECK(a.dev->publish().value.batchesWritten == 0);
    }
    CHECK(covered >= 3);
    fs::path base = freshDir("encdev_stop_snap");
    MemStore mem;
    auto c = newCrypto();
    Node a(base, "A", mem, c), b(base, "B", mem, c);
    writeFile(a.root / "x.txt", text("x", 3000));
    a.dev->hooks.stopBeforeSnapshot = [] { return true; };
    CHECK(!a.dev->publish().ok());
    a.restart();
    CHECK(a.sync());
    CHECK(b.sync());
    CHECK(imageOf(a.root) == imageOf(b.root));
    CHECK(imageOf(b.root).count("x.txt") == 1);
}

// ---- The first open by this build brings the key object to version 2 (docs/format.md, "The key object").

TEST(encdev_open_upgrades_a_version_1_key_object_once_and_refuses_a_newer_one) {
    fs::path base = freshDir("encdev_keyupgrade");
    MemStore mem;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    for (auto &o : mem.objects) {
        Bytes b(o.second.begin(), o.second.end() - 32);
        b[4] = 1;
        o.second = testing::signKeyObject(made.drive.key, b);
    }
    Node a(base, "A", mem, cryptoOf(made));
    a.options.upgradeKeyObject = true;
    a.restart();
    CHECK(a.sync());

    KeyResult now = openWithPassphrase(mem, "pw");
    CHECK(now.ok());
    CHECK_EQ(now.drive.sequence, uint64_t(2));
    CHECK(testing::openWithPassphraseAs(mem, "pw", 1).error == KeyError::Unsupported);
    // Without the option (an export, a read-only use) nothing is written: it is off by default.
    MemStore other;
    KeyResult m2 = createEncryptedDrive(other, "pw", kFast);
    for (auto &o : other.objects) {
        Bytes b(o.second.begin(), o.second.end() - 32);
        b[4] = 1;
        o.second = testing::signKeyObject(m2.drive.key, b);
    }
    const auto snapshot = other.objects;
    Node b(base, "B", other, cryptoOf(m2));
    CHECK(b.sync());
    bool onlyJournalsAdded = true;
    for (const auto &o : snapshot) onlyJournalsAdded = onlyJournalsAdded && other.objects.count(o.first) && other.objects[o.first] == o.second;
    CHECK(onlyJournalsAdded);
    // A drive whose key object is newer: the open refuses, and says so.
    MemStore newer;
    KeyResult m3 = createEncryptedDrive(newer, "pw", kFast);
    for (auto &o : newer.objects) {
        Bytes b3(o.second.begin(), o.second.end() - 32);
        b3[4] = 9;
        o.second = testing::signKeyObject(m3.drive.key, b3);
    }
    Node c(base, "C", newer, cryptoOf(m3));
    c.options.upgradeKeyObject = true;
    c.restart();
    auto r = c.dev->sync();
    CHECK(!r.ok());
    CHECK(r.status.code == Status::DriveMismatch);
    CHECK(r.status.why == Status::Why::DriveTooNew);
    CHECK_EQ(r.status.message, std::string(kNewerDriveText));
}

namespace {
// A bucket whose key cannot write under keys/ (a read-only or prefix-scoped key): every put there is refused.
class NoKeysWriteStore : public MemStore {
public:
    bool refuse = true;
    Status put(const std::string &k, const Bytes &d) override {
        if (refuse && k.compare(0, 5, "keys/") == 0) return Status::error(Status::AccessRefused, "access denied");
        return MemStore::put(k, d);
    }
};

void makeVersionOne(MemStore &m, const DriveKey *key) {
    for (auto &o : m.objects) {
        if (o.first.compare(0, 5, "keys/") != 0) continue;
        Bytes b = o.second;
        b[4] = 1;
        if (key) {
            b.resize(b.size() - 32);
            b = testing::signKeyObject(*key, b);
        }
        o.second = b;
    }
}

std::map<std::string, Bytes> keyObjectsOf(const MemStore &m) {
    std::map<std::string, Bytes> r;
    for (const auto &o : m.objects)
        if (o.first.compare(0, 5, "keys/") == 0) r.insert(o);
    return r;
}
}  // namespace

TEST(encdev_an_upgrade_that_cannot_write_does_not_stop_the_drive) {
    fs::path base = freshDir("encdev_keyupgrade_denied");
    NoKeysWriteStore mem;
    mem.refuse = false;
    KeyResult made = createEncryptedDrive(mem, "pw", kFast);
    makeVersionOne(mem, &made.drive.key);
    mem.refuse = true;
    const auto before = keyObjectsOf(mem);
    Node a(base, "A", mem, cryptoOf(made));
    a.options.upgradeKeyObject = true;
    a.restart();
    writeFile(a.root / "x.txt", kNote);
    CHECK(a.sync());   // the drive syncs although the key object could not be written
    CHECK(keyObjectsOf(mem) == before);
    Node b(base, "B", mem, cryptoOf(made));
    b.options.upgradeKeyObject = true;
    b.restart();
    CHECK(b.sync());
    CHECK(readFile(b.root / "x.txt") == kNote);
    // The next open, with the write allowed again, does it.
    mem.refuse = false;
    a.restart();
    CHECK(a.sync());
    KeyResult now = openWithPassphrase(mem, "pw");
    CHECK(now.ok());
    CHECK_EQ(now.drive.sequence, uint64_t(2));
}

TEST(encdev_without_the_option_no_key_object_is_written_on_either_kind_of_drive) {
    fs::path base = freshDir("encdev_keyupgrade_off");
    MemStore enc;
    KeyResult made = createEncryptedDrive(enc, "pw", kFast);
    makeVersionOne(enc, &made.drive.key);
    const auto before = keyObjectsOf(enc);
    Node a(base, "A", enc, cryptoOf(made));
    writeFile(a.root / "x.txt", kNote);
    CHECK(a.sync());
    CHECK(keyObjectsOf(enc) == before);   // the same objects, byte for byte: none added, none changed, none removed
    MemStore plain;   // a plain drive with no key object at all
    Node p(base, "P", plain, nullptr);
    writeFile(p.root / "x.txt", kNote);
    CHECK(p.sync());
    CHECK(keyObjectsOf(plain).empty());
}

TEST(encdev_a_plain_drive_is_brought_up_to_date_by_the_open_when_the_option_is_on) {
    fs::path base = freshDir("encdev_keyupgrade_plain");
    MemStore none;   // made before plain drives had key objects
    Node a(base, "A", none, nullptr);
    a.options.upgradeKeyObject = true;
    a.restart();
    writeFile(a.root / "x.txt", kNote);
    CHECK(a.sync());
    CHECK_EQ(keyObjectsOf(none).size(), size_t(1));
    KeyResult first = openUnencryptedDrive(none);
    CHECK(first.ok());
    // A second computer of the drive adds nothing and agrees on the id.
    Node b(base, "B", none, nullptr);
    b.options.upgradeKeyObject = true;
    b.restart();
    CHECK(b.sync());
    CHECK_EQ(keyObjectsOf(none).size(), size_t(1));
    CHECK(openUnencryptedDrive(none).drive.driveId == first.drive.driveId);
    // A version 1 object becomes version 2.
    MemStore old;
    createUnencryptedDrive(old);
    makeVersionOne(old, nullptr);
    Node c(base, "C", old, nullptr);
    c.options.upgradeKeyObject = true;
    c.restart();
    CHECK(c.sync());
    CHECK(testing::openUnencryptedDriveAs(old, 1).error == KeyError::Unsupported);
    CHECK(openUnencryptedDrive(old).ok());
    // A newer one refuses, and says why in a way the runner can tell.
    MemStore newer;
    createUnencryptedDrive(newer);
    newer.objects.begin()->second[4] = 9;
    Node d(base, "D", newer, nullptr);
    d.options.upgradeKeyObject = true;
    d.restart();
    auto r = d.dev->sync();
    CHECK(!r.ok());
    CHECK(r.status.why == Status::Why::DriveTooNew);
}

// ---- online-only files: the switch oo() (design 4.2), the pin that follows it, and the folder policy

namespace {
const char kPin1[] = "JDPIN 1\nplain\n";
const char kPin2[] = "JDPIN 2\nplain\n";
fs::path policyPath(const fs::path &state) { return state / "policy"; }
void putState(const fs::path &state, const std::string &name, const std::string &t) {
    fs::create_directories(state);
    std::ofstream f(state / name, std::ios::binary | std::ios::trunc);
    f.write(t.data(), std::streamsize(t.size()));
}
// The next own batch of `id` in the bucket, holding Free records and no changes.
void writeFreeBatchFor(ObjectStore &store, const DeviceId &id, const std::string &name, const std::vector<std::string> &paths, const DriveCrypto *c = nullptr) {
    JournalReader reader(store, c);
    auto got = reader.readAfter(id, 0);
    CHECK(got.ok());
    uint64_t next = 1, lamport = 0;
    if (!got.value.empty()) { next = got.value.back().sequence + 1; lamport = got.value.back().lamport; }
    JournalWriter w(store, id, name, next, lamport, c);
    std::vector<FreeRecord> freed;
    for (const std::string &p : paths) freed.push_back({p});
    CHECK(w.append({}, 1700000100000, {}, freed).ok());
}
struct Cut {};  // thrown by a hook as a power cut
Node plainNode(const fs::path &base, const std::string &name, ObjectStore &mem, bool folderChoice = false) {
    Node n(base, name, mem, nullptr);
    n.options.folderChoice = folderChoice;
    n.restart();
    return n;
}
}  // namespace

TEST(oo_is_false_when_nothing_of_the_feature_exists_and_then_nothing_is_written) {
    fs::path base = freshDir("oo_off");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    CHECK(!a.dev->oo());
    writeFile(a.root / "x.txt", text("x", 3000));
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    CHECK(!a.dev->policyLost());
    CHECK_EQ(pinText(a.state), std::string(kPin1));
    CHECK(!fs::exists(policyPath(a.state)));
    CHECK(!fs::exists(a.root / ".jd-freed"));
    CHECK_EQ(DevicePinAccess::pin(*a.dev), 1);
    CHECK(a.dev->folderRule("any/where.txt") == FolderRule::Keep);
    // folderChoice is off: setPolicy is refused and leaves nothing behind.
    FolderPolicy p = FolderPolicy::chooseFolders({"x"});
    auto st = a.dev->setPolicy(p);
    CHECK(!st.ok());
    CHECK(st.code == Status::BadArgument);
    CHECK(!fs::exists(policyPath(a.state)));
    CHECK_EQ(pinText(a.state), std::string(kPin1));
    CHECK(!a.dev->oo());
    // Every own batch of a computer that never used the feature is the plain version and holds no Free record.
    JournalReader reader(mem);
    for (const Batch &b : reader.readAfter(a.dev->id(), 0).value) CHECK(b.version == kJournalVersion && b.freed.empty());
    // An encrypted drive too: oo() false, pin 1 (golden bytes elsewhere).
    MemStore memE;
    KeyResult made = createEncryptedDrive(memE, "pw", kFast);
    Node e(base, "E", memE, cryptoOf(made));
    CHECK(e.sync());
    CHECK(!e.dev->oo());
    CHECK_EQ(pinText(e.state), goldenPin(1, &made, 1));
}

TEST(oo_is_true_from_a_pin_of_2_and_a_pin_stays_where_it_is_without_the_option) {
    fs::path base = freshDir("oo_pin");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    putState(a.state, "pin", kPin2);
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(DevicePinAccess::pin(*a.dev), 2);
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    // Pin 2 and no policy: policy lost (nothing is known of the folders), and the files on the disk still sync.
    CHECK(a.dev->policyLost());
    writeFile(a.root / "y.txt", text("y", 2000));
    CHECK(a.sync());
    Node b(base, "B", mem, nullptr);
    CHECK(b.sync());
    CHECK(readFile(b.root / "y.txt") == text("y", 2000));
    // Started again with the option off (it is off): still on, still pin 2, nothing lowered, nothing written.
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    CHECK(!fs::exists(policyPath(a.state)));
}

TEST(oo_is_true_from_a_policy_file_even_a_damaged_one_and_the_pin_follows) {
    fs::path base = freshDir("oo_policy");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    putState(a.state, "policy", "garbage\n");
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK(a.dev->policyLost());                       // damaged: policy lost
    CHECK_EQ(pinText(a.state), std::string(kPin2));  // F1: raised although nothing else said so
    // A policy that checks out: oo() is true and the policy is known.
    Node b(base, "B", mem, nullptr);
    CHECK(b.sync());
    CHECK(!b.dev->oo());
    b.dev.reset();
    const Bytes good = FolderPolicy::chooseFolders({"keep"}).encode();
    putState(b.state, "policy", std::string(good.begin(), good.end()));
    b.restart();
    CHECK(b.sync());
    CHECK(b.dev->oo());
    CHECK(!b.dev->policyLost());
    CHECK(b.dev->folderRule("keep/a.txt") == FolderRule::Keep && b.dev->folderRule("other/a.txt") == FolderRule::Off);
    CHECK_EQ(pinText(b.state), std::string(kPin2));
}

TEST(oo_is_true_from_an_own_free_batch_read_from_the_bucket_from_the_cache_and_from_a_checkpoint) {
    fs::path base = freshDir("oo_freebatch");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    writeFile(a.root / "x.txt", text("x", 3000));
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    const DeviceId id = a.dev->id();
    // Another computer's Free batch is nothing to this one.
    Node other(base, "O", mem, nullptr);
    writeFile(other.root / "o.txt", text("o", 3000));
    CHECK(other.sync());
    writeFreeBatchFor(mem, other.dev->id(), "O", {"o.txt"});
    a.restart();
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin1));
    // This computer's own: read by the journal's refresh at open.
    writeFreeBatchFor(mem, id, "A", {"x.txt"});
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    // The pin alone rewound (the state folder came from an older backup): the cache holds the batch, and raises it again.
    a.dev.reset();
    putState(a.state, "pin", kPin1);
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    // A checkpoint that holds the batch, read by a computer that has nothing else of its own to go on: the identity file only.
    Node b(base, "B", mem, nullptr);
    b.options.checkpointEveryBatches = 1;
    b.options.checkpointEveryMs = 0;
    b.restart();
    CHECK(b.sync());
    a.dev.reset();
    for (const char *name : {"pin", "snapshot", "cache", "doubt", "unannounced", "pieces"}) {
        std::error_code ec;
        fs::remove_all(a.state / name, ec);
    }
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->openReport().checkpointUsed);
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
}

TEST(oo_is_true_from_a_retired_ids_free_batch_and_from_nothing_else_about_it) {
    fs::path base = freshDir("oo_retired");
    MemStore mem;
    Node old(base, "Old", mem, nullptr);
    writeFile(old.root / "o.txt", text("o", 3000));
    CHECK(old.sync());
    const DeviceId oldId = old.dev->id();
    Node a(base, "A", mem, nullptr);
    CHECK(a.sync());
    // The old id's Free batch is in the bucket, but A has not given that id up: nothing.
    writeFreeBatchFor(mem, oldId, "Old", {"o.txt"});
    a.restart();
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    // Once A has given it up (its list of retired ids), the same batch switches the feature on.
    a.dev.reset();
    putState(a.state, "retired", toHex(oldId) + "\n");
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
}

TEST(oo_is_true_from_the_reserved_folders_index_of_an_own_or_a_retired_id) {
    fs::path base = freshDir("oo_index");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    // An index of some other id is nothing to this computer.
    DeviceId stranger{};
    stranger[0] = 0x77;
    CHECK(appendFreedIndex(a.root, stranger, {}).ok());
    a.restart();
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin1));
    // This computer's own: oo() is true and the pin follows. (The file is in the data folder, and the scan never looks at `.jd-` names.)
    CHECK(appendFreedIndex(a.root, a.dev->id(), {}).ok());
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    // A retired id's index.
    Node b(base, "B", mem, nullptr);
    CHECK(b.sync());
    b.dev.reset();
    putState(b.state, "retired", toHex(stranger) + "\n");
    b.restart();
    CHECK(b.sync());
    CHECK(!b.dev->oo());  // the stranger's index is in A's folder, not in B's
    CHECK(appendFreedIndex(b.root, stranger, {}).ok());
    b.restart();
    CHECK(b.sync());
    CHECK(b.dev->oo());
    CHECK_EQ(pinText(b.state), std::string(kPin2));
    // No signal is "the file is there": a name that is not an index file for an id is not one.
    Node c(base, "C", mem, nullptr);
    CHECK(c.sync());
    fs::create_directories(c.root / ".jd-freed");
    std::ofstream(c.root / ".jd-freed" / "something-else") << "x";
    c.restart();
    CHECK(c.sync());
    CHECK(!c.dev->oo());
}

TEST(oo_setPolicy_writes_the_policy_then_raises_the_pin_and_a_stop_between_is_benign) {
    fs::path base = freshDir("oo_setpolicy");
    MemStore mem;
    Node a = plainNode(base, "A", mem, true);
    const FolderPolicy choose = FolderPolicy::chooseFolders({"Work"});
    std::vector<std::string> order, pinThen;
    a.dev->hooks.afterPolicyWrite = [&] {
        order.push_back("policy");
        CHECK(fs::exists(policyPath(a.state)));
        pinThen.push_back(pinText(a.state));
    };
    a.dev->hooks.afterPinRaise = [&] {
        order.push_back("pin");
        pinThen.push_back(pinText(a.state));
    };
    CHECK(a.dev->setPolicy(choose).ok());
    CHECK(order == (std::vector<std::string>{"policy", "pin"}));
    CHECK(pinThen == (std::vector<std::string>{kPin1, kPin2}));  // the pin is still 1 when the policy is already there, and 2 once it is raised
    CHECK(a.dev->oo() && !a.dev->policyLost());
    CHECK(a.dev->folderPolicy() == choose);
    // A second call rewrites the policy; the pin is raised no more (it is 2).
    order.clear();
    CHECK(a.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    CHECK(order == (std::vector<std::string>{"policy"}));
    // After a restart the policy is known again.
    CHECK(a.dev->setPolicy(choose).ok());
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->folderPolicy() == choose);
    CHECK(!a.dev->policyLost());
    // A stop between the policy and the pin: policy 1 with pin 1, which the next open() repairs without being asked.
    Node b = plainNode(base, "B", mem, true);
    b.dev->hooks.afterPolicyWrite = [] { throw Cut(); };
    bool cut = false;
    try {
        (void)b.dev->setPolicy(choose);
    } catch (const Cut &) {
        cut = true;
    }
    CHECK(cut);
    CHECK(fs::exists(policyPath(b.state)));
    CHECK_EQ(pinText(b.state), std::string(kPin1));
    b.restart();
    CHECK(b.sync());
    CHECK(b.dev->oo() && !b.dev->policyLost());
    CHECK_EQ(pinText(b.state), std::string(kPin2));
    // A stop right after the pin: all done.
    Node c = plainNode(base, "C", mem, true);
    c.dev->hooks.afterPinRaise = [] { throw Cut(); };
    cut = false;
    try {
        (void)c.dev->setPolicy(choose);
    } catch (const Cut &) {
        cut = true;
    }
    CHECK(cut);
    CHECK_EQ(pinText(c.state), std::string(kPin2));
    c.restart();
    CHECK(c.sync());
    CHECK(c.dev->folderPolicy() == choose);
}

TEST(oo_setPolicy_refuses_an_invalid_policy_and_writes_nothing) {
    fs::path base = freshDir("oo_setpolicy_bad");
    MemStore mem;
    Node a = plainNode(base, "A", mem, true);
    FolderPolicy bad;
    bad.byFolder["/absolute"] = FolderRule::Off;
    CHECK(!a.dev->setPolicy(bad).ok());
    CHECK(!fs::exists(policyPath(a.state)));
    CHECK(!a.dev->oo());
}

TEST(oo_a_lost_or_damaged_policy_is_policy_lost_until_setPolicy_writes_it_again) {
    fs::path base = freshDir("oo_policylost");
    MemStore mem;
    Node a = plainNode(base, "A", mem, true);
    const FolderPolicy choose = FolderPolicy::chooseFolders({"Work"});
    CHECK(a.dev->setPolicy(choose).ok());
    CHECK(a.sync());
    // Every one-byte change of the policy file makes it lost (the check is the file's own SHA-256).
    const Bytes good = readFile(policyPath(a.state));
    for (size_t i : {size_t(0), good.size() / 2, good.size() - 1}) {
        Bytes x = good;
        x[i] ^= 0x01;
        a.dev.reset();
        putState(a.state, "policy", std::string(x.begin(), x.end()));
        a.restart();
        CHECK(a.sync());
        CHECK(a.dev->oo());
        CHECK(a.dev->policyLost());
        CHECK(a.dev->folderRule("Other/a.txt") == FolderRule::Keep);  // lost: no rule is claimed (callers check policyLost first)
        CHECK_EQ(pinText(a.state), std::string(kPin2));
    }
    // Missing: lost as well, still on (the pin says so).
    a.dev.reset();
    fs::remove(policyPath(a.state));
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo() && a.dev->policyLost());
    // The answer to the question writes the policy.
    CHECK(a.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    CHECK(!a.dev->policyLost());
    CHECK(a.dev->folderPolicy() == FolderPolicy::keepEverything());
    a.restart();
    CHECK(a.sync());
    CHECK(!a.dev->policyLost());
}

TEST(oo_the_pin_never_goes_down_at_open_with_the_option_off_or_after_every_signal_is_gone) {
    fs::path base = freshDir("oo_pinoneway");
    MemStore mem;
    Node a = plainNode(base, "A", mem, true);
    CHECK(a.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    a.options.folderChoice = false;  // the option is turned off: the computer stays in the feature
    a.restart();
    CHECK(a.sync());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    CHECK(a.dev->oo());
    fs::remove(policyPath(a.state));  // and the policy is lost: the pin still says 2
    a.restart();
    CHECK(a.sync());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    // The encrypted drive's key-rise write keeps a pin of 2.
    MemStore memE;
    KeyResult made = createEncryptedDrive(memE, "pw", kFast);
    Node e(base, "E", memE, cryptoOf(made));
    e.options.folderChoice = true;
    e.restart();
    CHECK(e.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    CHECK_EQ(pinText(e.state), goldenPin(2, &made, 1));
    e.restart();
    CHECK(e.sync());
    CHECK_EQ(pinText(e.state), goldenPin(2, &made, 1));
}

namespace {
// Makes the system answer "unknown" for the paths the test names, and stops doing so at the end.
struct OoFault {
    explicit OoFault(std::function<bool(const fs::path &)> f) { setFactsFault(std::move(f)); }
    ~OoFault() { setFactsFault(nullptr); }
};
}  // namespace

TEST(oo_a_file_the_system_will_not_describe_never_latches_never_raises_the_pin_and_open_refuses) {
    fs::path base = freshDir("oo_unknown");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    CHECK(a.sync());
    const DeviceId own = a.dev->id();
    DeviceId gone{};
    gone[0] = 0x55;
    const fs::path policy = policyPath(a.state), ownIndex = freedIndexPath(a.root, own), goneIndex = freedIndexPath(a.root, gone),
                   retired = a.state / "retired";
    putState(a.state, "retired", toHex(gone) + "\n");
    for (const fs::path &bad : {policy, ownIndex, goneIndex, retired}) {
        a.restart();
        {
            OoFault fault([&](const fs::path &q) { return q == bad; });  // EIO or EACCES on lstat of just this one
            const Status st = a.dev->open();
            CHECK(!st.ok());
            CHECK_EQ(st.code, Status::DriveMismatch);
            CHECK(st.message.find("cannot be read") != std::string::npos);
            CHECK(!a.dev->oo());
            CHECK_EQ(pinText(a.state), std::string(kPin1));
            CHECK(!fs::exists(policy));
        }
        // The fault is gone: nothing was latched, so the computer opens as one that never used the feature.
        a.restart();
        CHECK(a.sync());
        CHECK(!a.dev->oo());
        CHECK_EQ(pinText(a.state), std::string(kPin1));
        CHECK(!a.dev->policyLost());
    }
    // A signal that is plainly there still wins over one that cannot be told: the feature is on, and the pin follows.
    appendFreedIndex(a.root, own, {});
    a.restart();
    {
        OoFault fault([&](const fs::path &q) { return q == policy; });
        CHECK(a.dev->open().ok());
        CHECK(a.dev->oo());
        CHECK_EQ(pinText(a.state), std::string(kPin2));
    }
}

TEST(oo_a_real_unreadable_reserved_folder_refuses_open_and_leaves_the_pin) {
#ifdef _WIN32
    return;  // no modes like these
#else
    if (::geteuid() == 0) return;  // root reads anything
    fs::path base = freshDir("oo_eacces");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    CHECK(a.sync());
    fs::create_directories(a.root / ".jd-freed");
    fs::permissions(a.root / ".jd-freed", fs::perms::none);
    a.restart();
    const Status st = a.dev->open();
    fs::permissions(a.root / ".jd-freed", fs::perms::owner_all);
    CHECK(!st.ok());
    CHECK(!a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin1));
#endif
}

TEST(oo_while_false_does_not_look_at_the_files_again_on_every_call) {
    fs::path base = freshDir("oo_cached");
    MemStore mem;
    Node a(base, "A", mem, nullptr);
    CHECK(a.sync());
    const fs::path policy = policyPath(a.state);
    int looks = 0;
    {
        OoFault fault([&](const fs::path &q) {
            if (q == policy) ++looks;
            return false;
        });
        for (int i = 0; i < 100; ++i) CHECK(!a.dev->oo());
        CHECK(looks <= 1);
        // A restart looks again (an index may have been made by hand), and so does a later start of the feature.
        a.restart();
        CHECK(a.sync());
        CHECK(looks >= 1);
    }
    CHECK(appendFreedIndex(a.root, a.dev->id(), {}).ok());
    a.restart();
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
}

TEST(oo_a_retired_ids_free_batch_first_read_by_a_later_refresh_settles_the_pin_and_policy_once) {
    fs::path base = freshDir("oo_late");
    MemStore mem;
    Node old(base, "Old", mem, nullptr);
    writeFile(old.root / "o.txt", text("o", 3000));
    CHECK(old.sync());
    const DeviceId oldId = old.dev->id();
    Node a(base, "A", mem, nullptr);
    CHECK(a.sync());
    a.dev.reset();
    putState(a.state, "retired", toHex(oldId) + "\n");  // A gave that id up (a lost batch of its own journal)
    a.restart();
    CHECK(a.sync());
    CHECK(!a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin1));
    int raised = 0;
    a.dev->hooks.afterPinRaise = [&] { ++raised; };
    // The retired id's Free batch appears after A has opened: a later refresh reads it, not open().
    writeFreeBatchFor(mem, oldId, "Old", {"o.txt"});
    CHECK(a.sync());
    CHECK(a.dev->oo());
    CHECK_EQ(pinText(a.state), std::string(kPin2));
    CHECK_EQ(raised, 1);
    CHECK(a.dev->policyLost());  // the feature is on and there is no policy: the policy was looked for, not left unread
    // Again, and again: nothing more is settled.
    CHECK(a.sync());
    CHECK(a.sync());
    CHECK_EQ(raised, 1);
}
