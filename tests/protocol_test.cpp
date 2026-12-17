// The stamp on every batch, the check that every computer's newest batch has it, and the protocol marker
// (engine/protocol.h).
#include "check.h"
#include "drivekey.h"
#include "memstore.h"
#include "protocol.h"

using namespace jd;
using jdtest::MemStore;

namespace {

const PassphraseParams kFast{1, 8192};

DeviceId device(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    d[15] = uint8_t(n * 3 + 1);
    return d;
}

Change folder(const std::string &path) {
    Change c;
    c.kind = Change::Folder;
    c.path = path;
    return c;
}

// A batch of any version written as a computer of that version would have (the encoder only makes a version it knows).
void putBatch(ObjectStore &s, const DeviceId &d, uint64_t sequence, uint32_t version, const DriveCrypto *crypto = nullptr) {
    Batch b;
    b.version = version;
    b.device = d;
    b.deviceName = "A";
    b.sequence = sequence;
    b.lamport = sequence;
    b.timeMs = 1700000000000LL;
    b.changes = {folder("f" + std::to_string(sequence))};
    auto e = encodeBatch(b);
    CHECK(e.ok());
    Bytes bytes = e.value;
    const std::string key = journalKey(d, sequence);
    if (crypto) bytes = seal(*crypto->key, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
    CHECK(s.put(key, bytes).ok());
}

// A bucket that cannot list.
class NoListStore : public MemStore {
public:
    Result<std::vector<std::string>> listFolders(const std::string &, size_t) override {
        Result<std::vector<std::string>> r;
        r.status = Status::error(Status::Unavailable, "no answer");
        return r;
    }
};

}  // namespace

TEST(protocol_the_stamp_is_version_5_and_a_writer_writes_it) {
    CHECK_EQ(kStampVersion, uint32_t(5));
    CHECK(!isStamped(3));
    CHECK(!isStamped(4));
    CHECK(isStamped(5));
    MemStore s;
    JournalWriter w(s, device(1), "A");
    CHECK(w.append({folder("x")}, 1).ok());
    auto stamped = allComputersStamped(s);
    CHECK(stamped.ok());
    CHECK(stamped.value);
}

TEST(protocol_all_computers_stamped_needs_the_newest_batch_of_each_to_be_version_5) {
    MemStore s;
    std::vector<DeviceId> bad;
    // No computer at all: nothing is unstamped.
    CHECK(allComputersStamped(s, nullptr, &bad).value);
    // Two computers, both stamped.
    putBatch(s, device(1), 1, 5);
    putBatch(s, device(2), 1, 5);
    auto r = allComputersStamped(s, nullptr, &bad);
    CHECK(r.ok());
    CHECK(r.value);
    CHECK(bad.empty());
    // A computer whose newest batch is a version 3 one (a build that never heard of the stamp): false, and named.
    putBatch(s, device(3), 1, 3);
    r = allComputersStamped(s, nullptr, &bad);
    CHECK(r.ok());
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(1));
    CHECK(bad[0] == device(3));
    // Version 4 (Free records, no stamp) is not stamped either, and several unstamped computers are all named.
    putBatch(s, device(4), 1, 4);
    r = allComputersStamped(s, nullptr, &bad);
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(2));
    // Only the newest batch counts: version 3 batches below a version 5 one are fine ...
    putBatch(s, device(3), 2, 5);
    putBatch(s, device(4), 2, 5);
    r = allComputersStamped(s, nullptr, &bad);
    CHECK(r.value);
    CHECK(bad.empty());
    // ... and a version 5 batch below a version 3 one is not (an old build came back and wrote on).
    putBatch(s, device(2), 2, 3);
    r = allComputersStamped(s, nullptr, &bad);
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(1));
    CHECK(bad[0] == device(2));
}

TEST(protocol_a_newest_batch_that_cannot_be_read_is_not_stamped) {
    MemStore s;
    putBatch(s, device(1), 1, 5);
    putBatch(s, device(1), 2, 5);
    CHECK(allComputersStamped(s).value);
    // Damaged: the newest object is cut short. Not proven, so false, though the batch under it is stamped.
    Bytes cut = s.objects[journalKey(device(1), 2)];
    cut.resize(cut.size() / 2);
    s.objects[journalKey(device(1), 2)] = cut;
    std::vector<DeviceId> bad;
    auto r = allComputersStamped(s, nullptr, &bad);
    CHECK(r.ok());
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(1));
    // A gap below the newest batch does not matter: the newest is looked at by its own key.
    MemStore g;
    putBatch(g, device(1), 7, 5);
    CHECK(allComputersStamped(g).value);
    // A version this build does not read is damaged, and so not stamped.
    MemStore u;
    putBatch(u, device(1), 1, 5);
    Bytes v6 = u.objects[journalKey(device(1), 1)];
    v6[8] = 6;
    u.objects[journalKey(device(1), 1)] = v6;
    CHECK(!allComputersStamped(u).value);
}

TEST(protocol_the_check_works_on_an_encrypted_drive) {
    MemStore s;
    KeyResult made = createEncryptedDrive(s, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    putBatch(s, device(1), 1, 5, oc->crypto());
    auto r = allComputersStamped(s, oc->crypto());
    CHECK(r.ok());
    CHECK(r.value);
    putBatch(s, device(2), 1, 3, oc->crypto());
    std::vector<DeviceId> bad;
    r = allComputersStamped(s, oc->crypto(), &bad);
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(1));
    CHECK(bad[0] == device(2));
    // Sealed under another drive's key: it does not open, so it is not stamped.
    MemStore t;
    DriveKey other = DriveKey::generate();
    auto oc2 = OwnedCrypto::make(other);
    putBatch(t, device(1), 1, 5, oc2->crypto());
    CHECK(!allComputersStamped(t, oc->crypto()).value);
    CHECK(allComputersStamped(t, oc2->crypto()).value);
}

TEST(protocol_a_bucket_that_does_not_answer_is_no_answer) {
    NoListStore s;
    putBatch(s, device(1), 1, 5);
    auto r = allComputersStamped(s);
    CHECK(!r.ok());
    CHECK(!r.value);
}

TEST(protocol_the_marker_is_written_once_and_read_back_on_a_plain_drive) {
    MemStore s;
    auto r = readProtocolMarker(s);
    CHECK(r.ok());
    CHECK(!r.value);
    CHECK(writeProtocolMarker(s).ok());
    CHECK_EQ(s.objects.count("protocol/2"), size_t(1));
    r = readProtocolMarker(s);
    CHECK(r.ok());
    CHECK(r.value);
    // The bytes: "JDPROT", 1A, a newline, then 2 as 4 bytes little-endian.
    const Bytes want = {'J', 'D', 'P', 'R', 'O', 'T', 0x1A, '\n', 2, 0, 0, 0};
    CHECK(s.objects["protocol/2"] == want);
    // Writing again leaves it as it is.
    CHECK(writeProtocolMarker(s).ok());
    CHECK(s.objects["protocol/2"] == want);
    CHECK_EQ(s.objects.size(), size_t(1));
}

TEST(protocol_the_marker_is_sealed_on_an_encrypted_drive_and_damage_is_told_apart) {
    MemStore s;
    KeyResult made = createEncryptedDrive(s, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    CHECK(!readProtocolMarker(s, oc->crypto()).value);
    CHECK(writeProtocolMarker(s, oc->crypto()).ok());
    const Bytes sealed = s.objects["protocol/2"];
    CHECK(sealed.size() > 12);   // not the plain bytes
    CHECK(readProtocolMarker(s, oc->crypto()).value);
    // Not valid for a plain reader (it is not the plain shape), nor under another key.
    CHECK_EQ(readProtocolMarker(s).status.code, Status::Corrupt);
    auto other = OwnedCrypto::make(DriveKey::generate());
    CHECK_EQ(readProtocolMarker(s, other->crypto()).status.code, Status::Corrupt);
    // A plain marker is refused on an encrypted drive (planted), and so are the wrong number and garbage.
    MemStore p;
    CHECK(writeProtocolMarker(p).ok());
    s.objects["protocol/2"] = p.objects["protocol/2"];
    CHECK_EQ(readProtocolMarker(s, oc->crypto()).status.code, Status::Corrupt);
    Bytes three = p.objects["protocol/2"];
    three[8] = 3;
    p.objects["protocol/2"] = three;
    CHECK_EQ(readProtocolMarker(p).status.code, Status::Corrupt);
    p.objects["protocol/2"] = Bytes(5000, 0x41);
    CHECK_EQ(readProtocolMarker(p).status.code, Status::Corrupt);
}
