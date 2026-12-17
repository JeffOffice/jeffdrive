// The stamp on every batch, the check that every computer's newest batch has it, and the protocol marker
// (engine/protocol.h).
#include "check.h"
#include "drivekey.h"
#include "memstore.h"
#include "protocol.h"
#include "roster.h"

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
    // ... and a version 5 batch below a version 3 one is not (the check looks at the newest batch only; a build that cannot read its
    // own version 5 journal takes a new identity rather than write on, but a batch of an older version can still stand on top, for
    // instance one a person's old build wrote before this build's stamp object existed, so the check does not assume it cannot).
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

// ---- R5b: a computer named by the roster with no batch and no stamp is not stamped ----

namespace {
void joinRoster(ObjectStore &s, const DeviceId &d, uint64_t number, const DriveCrypto *crypto = nullptr) {
    CHECK(s.put(rosterKey(number), encodeRosterEntry(d, number, crypto)).ok());
}
}  // namespace

TEST(protocol_a_computer_in_the_roster_with_no_batch_and_no_stamp_is_not_stamped) {
    MemStore s;
    putBatch(s, device(1), 1, 5);
    joinRoster(s, device(1), 1);
    std::vector<DeviceId> bad;
    CHECK(allComputersStamped(s, nullptr, &bad).value);
    // An older build that was set back took a new identity (it reads its own version 5 journal as damaged): the new id is in the
    // roster the moment it publishes, and has no batch the check can read. It must NOT be invisible.
    joinRoster(s, device(2), 2);
    auto r = allComputersStamped(s, nullptr, &bad);
    CHECK(r.ok());
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(1));
    CHECK(bad[0] == device(2));
    // The same computer as a version 3 batch: unstamped, and named once.
    putBatch(s, device(2), 1, 3);
    r = allComputersStamped(s, nullptr, &bad);
    CHECK(!r.value);
    CHECK_EQ(bad.size(), size_t(1));
}

TEST(protocol_a_roster_entry_that_cannot_be_read_is_not_proven) {
    MemStore s;
    putBatch(s, device(1), 1, 5);
    joinRoster(s, device(1), 1);
    s.objects[rosterKey(2)] = Bytes(30, 0x41);   // it may name any computer
    auto r = allComputersStamped(s);
    CHECK(!r.value);
    CHECK_EQ(r.status.code, Status::Corrupt);
    // A key under roster/ that is no entry's key (a placeholder) says nothing.
    MemStore t;
    putBatch(t, device(1), 1, 5);
    t.objects["roster/"] = Bytes();
    t.objects["roster/readme"] = Bytes(3, 0x41);
    r = allComputersStamped(t);
    CHECK(r.ok());
    CHECK(r.value);
}

// ---- R5a: the stamp object, and retiring a computer ----

TEST(protocol_the_stamp_object_stamps_a_computer_with_nothing_to_write) {
    MemStore s;
    putBatch(s, device(1), 1, 3);
    putBatch(s, device(1), 2, 3);
    CHECK(!allComputersStamped(s).value);
    // A current build opened the drive as this computer when its journal ended at 2.
    CHECK(writeStamp(s, nullptr, device(1), 2).ok());
    CHECK_EQ(s.objects.count(stampKey(device(1))), size_t(1));
    std::vector<DeviceId> bad;
    CHECK(allComputersStamped(s, nullptr, &bad).value);
    // An older build writes on under the same id: the batch is past the stamp, so the computer is not stamped again.
    putBatch(s, device(1), 3, 3);
    CHECK(!allComputersStamped(s, nullptr, &bad).value);
    CHECK_EQ(bad.size(), size_t(1));
    // The next open of a current build stamps it again at the new end.
    CHECK(writeStamp(s, nullptr, device(1), 3).ok());
    CHECK(allComputersStamped(s).value);
    // A computer with no journal at all is stamped by the object alone, and one the roster names has to be.
    joinRoster(s, device(2), 1);
    CHECK(!allComputersStamped(s).value);
    CHECK(writeStamp(s, nullptr, device(2), 0).ok());
    CHECK(allComputersStamped(s).value);
    // A stamp that says an earlier end than the journal's newest batch is no proof, a later one is.
    CHECK(writeStamp(s, nullptr, device(1), 1).ok());
    CHECK(!allComputersStamped(s).value);
    CHECK(writeStamp(s, nullptr, device(1), 9).ok());
    CHECK(allComputersStamped(s).value);
}

TEST(protocol_the_stamp_object_bytes_and_damage) {
    MemStore s;
    CHECK(writeStamp(s, nullptr, device(1), 7).ok());
    const Bytes want = {'J', 'D', 'S', 'T', 'M', 'P', 0x1A, '\n', 2, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0};
    CHECK(s.objects[stampKey(device(1))] == want);
    CHECK_EQ(stampKey(device(1)).size(), std::string("stamp/").size() + 32);
    DeviceId back;
    CHECK(parseStampKey(stampKey(device(1)), back) && back == device(1));
    CHECK(!parseStampKey("stamp/XYZ", back));
    CHECK(!parseStampKey(stampKey(device(1)) + "0", back));
    auto d = decodeStamp(want, device(1), nullptr);
    CHECK(d.ok());
    CHECK_EQ(d.value, uint64_t(7));
    // Short, long, wrong magic, wrong protocol number: damaged, and so no stamp (the computer is simply not stamped).
    Bytes shortOne = want;
    shortOne.pop_back();
    CHECK_EQ(decodeStamp(shortOne, device(1), nullptr).status.code, Status::Corrupt);
    Bytes magic = want;
    magic[0] = 'X';
    CHECK_EQ(decodeStamp(magic, device(1), nullptr).status.code, Status::Corrupt);
    Bytes three = want;
    three[8] = 3;
    CHECK_EQ(decodeStamp(three, device(1), nullptr).status.code, Status::Corrupt);
    CHECK_EQ(decodeStamp(Bytes(5000, 0x41), device(1), nullptr).status.code, Status::Corrupt);
    // A stamp planted under another computer's name stays damaged on an encrypted drive (see the next test); on a plain one a copy
    // of a stamp does not say anything the key does not: the id is in the key, so the copy is a stamp of the other computer.
    putBatch(s, device(2), 1, 3);
    s.objects[stampKey(device(2))] = Bytes(5, 0x41);
    CHECK(!allComputersStamped(s).value);
}

TEST(protocol_the_stamp_object_is_sealed_on_an_encrypted_drive) {
    MemStore s;
    KeyResult made = createEncryptedDrive(s, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    putBatch(s, device(1), 1, 3, oc->crypto());
    CHECK(!allComputersStamped(s, oc->crypto()).value);
    CHECK(writeStamp(s, oc->crypto(), device(1), 1).ok());
    const Bytes sealed = s.objects[stampKey(device(1))];
    CHECK(sealed.size() > 20);
    CHECK(allComputersStamped(s, oc->crypto()).value);
    // A plain stamp planted on an encrypted drive, one copied from another computer's name, and one under another key prove nothing.
    MemStore p;
    CHECK(writeStamp(p, nullptr, device(1), 1).ok());
    s.objects[stampKey(device(1))] = p.objects[stampKey(device(1))];
    CHECK(!allComputersStamped(s, oc->crypto()).value);
    s.objects[stampKey(device(1))] = sealed;
    CHECK(allComputersStamped(s, oc->crypto()).value);
    MemStore q;
    auto other = OwnedCrypto::make(DriveKey::generate());
    CHECK(writeStamp(q, other->crypto(), device(1), 1).ok());
    s.objects[stampKey(device(1))] = q.objects[stampKey(device(1))];
    CHECK(!allComputersStamped(s, oc->crypto()).value);
    Bytes moved = sealed;
    s.objects.erase(stampKey(device(1)));
    putBatch(s, device(2), 1, 3, oc->crypto());
    s.objects[stampKey(device(2))] = moved;   // sealed for computer 1's key text
    CHECK(!allComputersStamped(s, oc->crypto()).value);
}

TEST(protocol_a_retired_computer_is_not_asked_for_a_stamp) {
    MemStore s;
    putBatch(s, device(1), 1, 5);
    putBatch(s, device(2), 1, 3);          // an old laptop that will never write again
    joinRoster(s, device(3), 1);           // and an identity that never wrote
    std::vector<DeviceId> bad;
    CHECK(!allComputersStamped(s, nullptr, &bad).value);
    CHECK_EQ(bad.size(), size_t(2));
    CHECK(retireComputer(s, nullptr, device(2), 1, 1700000000).ok());
    CHECK(!allComputersStamped(s, nullptr, &bad).value);
    CHECK_EQ(bad.size(), size_t(1));
    CHECK(bad[0] == device(3));
    CHECK(retireComputer(s, nullptr, device(3), 0, 1700000001).ok());
    CHECK(allComputersStamped(s, nullptr, &bad).value);
    // The record: its bytes, and that a second mark leaves the first.
    auto back = decodeRetired(s.objects[retiredKey(device(2))], device(2), nullptr);
    CHECK(back.ok());
    CHECK_EQ(back.value.lastGoodSequence, uint64_t(1));
    CHECK_EQ(back.value.atSeconds, int64_t(1700000000));
    CHECK(retireComputer(s, nullptr, device(2), 5, 1800000000).ok());
    back = decodeRetired(s.objects[retiredKey(device(2))], device(2), nullptr);
    CHECK_EQ(back.value.lastGoodSequence, uint64_t(1));
    // A damaged retired record retires nobody.
    s.objects[retiredKey(device(2))] = Bytes(4, 1);
    CHECK(!allComputersStamped(s).value);
}

TEST(protocol_the_retired_record_is_sealed_on_an_encrypted_drive) {
    MemStore s;
    KeyResult made = createEncryptedDrive(s, "pw", kFast);
    auto oc = OwnedCrypto::make(made.drive.key);
    putBatch(s, device(1), 1, 3, oc->crypto());
    CHECK(!allComputersStamped(s, oc->crypto()).value);
    CHECK(retireComputer(s, oc->crypto(), device(1), 1, 1700000000).ok());
    CHECK(allComputersStamped(s, oc->crypto()).value);
    // A plain record planted on an encrypted drive retires nobody.
    MemStore p;
    CHECK(retireComputer(p, nullptr, device(1), 1, 1700000000).ok());
    s.objects[retiredKey(device(1))] = p.objects[retiredKey(device(1))];
    CHECK(!allComputersStamped(s, oc->crypto()).value);
}
