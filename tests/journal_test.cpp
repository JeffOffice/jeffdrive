#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <random>
#include "check.h"
#include "checkpoint.h"
#include "journal.h"
#include "journal_golden.h"
#include "memstore.h"

using namespace jd;
using jdtest::MemStore;

extern std::atomic<size_t> gBiggestAlloc;  // counted in pack_test.cpp

namespace {

DeviceId dev(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    d[15] = uint8_t(n * 7 + 1);
    return d;
}

Fingerprint fp(uint8_t n) {
    Fingerprint f{};
    f.fill(n);
    return f;
}

Recipe recipe(uint8_t seed, int pieces = 2) {
    Recipe r;
    for (int i = 0; i < pieces; ++i) {
        r.pieces.push_back({fp(uint8_t(seed + i)), uint32_t(1000 + i)});
        r.size += 1000 + uint64_t(i);
    }
    return r;
}

Change put(const std::string &path, uint8_t seed, VersionId base = {}) {
    Change c;
    c.kind = Change::Put;
    c.path = path;
    c.base = base;
    c.recipe = recipe(seed);
    c.mtimeMs = 1700000000123LL + seed;
    c.executable = seed % 2 == 1;
    return c;
}
Change del(const std::string &path, VersionId base = {}) {
    Change c;
    c.kind = Change::Delete;
    c.path = path;
    c.base = base;
    return c;
}
Change folder(const std::string &path) {
    Change c;
    c.kind = Change::Folder;
    c.path = path;
    return c;
}

// A version 3 batch: several tests below patch bytes at offsets counted from its end, and it has no Free section.
Batch sample() {
    Batch b;
    b.version = 3;
    b.device = dev(1);
    b.deviceName = "Jeff's laptop \xC3\xA9";
    b.sequence = 3;
    b.lamport = 9;
    b.timeMs = 1700000000000LL;
    VersionId base;
    base.device = dev(2);
    base.sequence = 4;
    base.index = 5;
    b.changes = {put("docs/a.txt", 1, base), del("old/b.txt", base), folder("empty/dir"), put("z", 2)};
    b.changes[3].recipe = Recipe{};  // an empty file
    return b;
}

bool same(const Change &a, const Change &b) {
    return a.kind == b.kind && a.path == b.path && a.base == b.base && a.recipe.size == b.recipe.size &&
           a.recipe.pieces.size() == b.recipe.pieces.size() &&
           std::equal(a.recipe.pieces.begin(), a.recipe.pieces.end(), b.recipe.pieces.begin(),
                      [](const RecipePiece &x, const RecipePiece &y) { return x.fp == y.fp && x.length == y.length; }) &&
           a.mtimeMs == b.mtimeMs && a.executable == b.executable && a.marks == b.marks && a.replaces == b.replaces;
}

VersionId vid(uint8_t d, uint64_t seq, uint32_t idx = 0) {
    VersionId v;
    v.device = dev(d);
    v.sequence = seq;
    v.index = idx;
    return v;
}

// The first change of a one-change batch, with `n` replaced versions: where its list starts and the bytes of the batch.
Batch oneChange(Change c) {
    Batch b;
    b.device = dev(1);
    b.deviceName = "A";
    b.sequence = 1;
    b.lamport = 5;
    b.timeMs = 1700000000000LL;
    b.changes = {std::move(c)};
    return b;
}
// Offset of the marks byte of the first change in a version 3 batch of device name "A" and path "p".
constexpr size_t kFirstMarks = 8 + 4 + 16 + 8 + 8 + 8 + 4 + 1 + 4 + 1 + (4 + 1) + 28;

}  // namespace

TEST(journal_key_rule) {
    DeviceId d = dev(0xAB);
    std::string k = journalKey(d, 42);
    CHECK_EQ(k.size(), size_t(8 + 32 + 1 + 12));
    CHECK_EQ(k.substr(0, 8), "journal/");
    CHECK_EQ(k.substr(8, 2), "ab");
    CHECK_EQ(k.substr(k.size() - 13), "/000000000042");
    DeviceId d2;
    uint64_t s;
    CHECK(parseJournalKey(k, d2, s));
    CHECK(d2 == d);
    CHECK_EQ(s, uint64_t(42));
    CHECK(!parseJournalKey(journalKey(d, 0), d2, s));  // sequences start at 1
    CHECK(!parseJournalKey(k + "0", d2, s));
    CHECK(!parseJournalKey("journal/xyz/000000000042", d2, s));
    // keys sort in sequence order, which listing relies on
    CHECK(journalKey(d, 9) < journalKey(d, 10));
}

TEST(journal_batch_round_trip) {
    Batch b = sample();
    auto enc = encodeBatch(b);
    CHECK(enc.ok());
    auto dec = decodeBatch(enc.value, journalKey(b.device, b.sequence));
    CHECK(dec.ok());
    const Batch &d = dec.value;
    CHECK_EQ(d.version, b.version);
    CHECK(d.device == b.device);
    CHECK_EQ(d.deviceName, b.deviceName);
    CHECK_EQ(d.sequence, b.sequence);
    CHECK_EQ(d.lamport, b.lamport);
    CHECK_EQ(d.timeMs, b.timeMs);
    CHECK_EQ(d.changes.size(), b.changes.size());
    for (size_t i = 0; i < d.changes.size() && i < b.changes.size(); ++i) CHECK(same(d.changes[i], b.changes[i]));
    // the same batch always makes the same bytes
    CHECK(encodeBatch(d).value == enc.value);
}

TEST(journal_bad_paths_refused_on_write_and_read) {
    const char *bad[] = {"", "/abs", "a//b", "a/", "./a", "a/./b", "a/../b", "..", ".", "a/b/", "tab\there",
                         "nul\x01x", "del\x7f", "\xC2\x85next", "bad\xFF" "utf8", "over\xC0\xAF", "sur\xED\xA0\x80"};
    for (const char *p : bad) {
        CHECK(!validPath(p));
        Batch b = sample();
        b.changes = {folder(p)};
        CHECK_EQ(encodeBatch(b).status.code, Status::BadArgument);
    }
    CHECK(validPath("a/b.txt"));
    CHECK(validPath("..a/.b/c..d"));
    CHECK(validPath("caf\xC3\xA9/\xE2\x82\xAC"));
    CHECK(!validPath(std::string(kMaxPathBytes + 1, 'a')));
    // a crafted object with a bad path is refused on read: patch a valid one
    Batch b = sample();
    b.changes = {folder("abc")};
    Bytes enc = encodeBatch(b).value;
    std::string key = journalKey(b.device, b.sequence);
    CHECK(decodeBatch(enc, key).ok());
    Bytes evil = enc;
    evil[evil.size() - 4 - 2] = '/';  // "a/c" is still fine
    CHECK(decodeBatch(evil, key).ok());
    evil[evil.size() - 4 - 1] = '/';  // "a//" has an empty part
    CHECK_EQ(decodeBatch(evil, key).status.code, Status::Corrupt);
    evil = enc;
    evil[evil.size() - 1] = 0x01;
    CHECK_EQ(decodeBatch(evil, key).status.code, Status::Corrupt);
}

TEST(path_rules_are_the_same_on_every_system) {
    // each of these would land outside the folder, or on a device, or in a
    // stream, on some system
    const char *bad[] = {"..\\..\\x\\evil.bat", "C:\\x", "f.txt:stream", "a\\b", "a:b", "a*b", "a?b", "a\"b", "a<b", "a>b",
                         "a|b", "dir/trailing.", "dir/trailing ", "trailing./x", "space /x", "CON", "con", "dir/Prn.txt",
                         "AUX.tar.gz", "nul", "COM1", "com9.txt", "LPT1", "lpt9.x", "x/.jd-12345678-1", ".jd-keep/a"};
    for (const char *p : bad) {
        CHECK(!validPath(p));
        Batch b = sample();
        b.changes = {folder(p)};
        CHECK_EQ(encodeBatch(b).status.code, Status::BadArgument);
    }
    CHECK(validPath("COM0"));
    CHECK(validPath("COM10"));
    CHECK(validPath("console/x"));
    CHECK(validPath("a.b/c d/e-f_g"));
    CHECK(validPath("jd-x/.jd/a.jd-b"));
    // 64 parts pass, 65 do not; 255 bytes in a part pass, 256 do not
    auto deep = [](int parts) {
        std::string s;
        for (int i = 0; i < parts; ++i) s += (i ? "/a" : "a");
        return s;
    };
    CHECK(validPath(deep(64)));
    CHECK(!validPath(deep(65)));
    CHECK(validPath("d/" + std::string(255, 'x')));
    CHECK(!validPath("d/" + std::string(256, 'x')));
    CHECK(validPath(std::string(255, 'x') + "/" + std::string(255, 'y')));
    // a crafted object is refused on read too
    Batch b = sample();
    b.changes = {folder("abcd")};
    Bytes enc = encodeBatch(b).value;
    std::string key = journalKey(b.device, b.sequence);
    CHECK(decodeBatch(enc, key).ok());
    for (char c : std::string("\\:*?\"<>|")) {
        Bytes evil = enc;
        evil[evil.size() - 2] = uint8_t(c);
        CHECK_EQ(decodeBatch(evil, key).status.code, Status::Corrupt);
    }
    Bytes evil = enc;
    evil[evil.size() - 1] = '.';
    CHECK_EQ(decodeBatch(evil, key).status.code, Status::Corrupt);
    // the whole batch goes, not just the one change
    b.changes = {folder("fine"), folder("abcd")};
    enc = encodeBatch(b).value;
    CHECK(decodeBatch(enc, key).ok());
    enc[enc.size() - 1] = ' ';
    CHECK_EQ(decodeBatch(enc, key).status.code, Status::Corrupt);
}

TEST(journal_clock_and_sequence_have_a_ceiling) {
    const uint64_t top = uint64_t(1) << 62;
    Batch b = sample();
    b.lamport = top;
    auto enc = encodeBatch(b);
    CHECK(enc.ok());
    const std::string key = journalKey(b.device, b.sequence);
    CHECK(decodeBatch(enc.value, key).ok());
    b.lamport = top + 1;
    CHECK_EQ(encodeBatch(b).status.code, Status::BadArgument);
    // a crafted object: the clock field (after magic 8, version 4, device 16, sequence 8) set to 2^64 - 1
    b.lamport = 5;
    Bytes evil = encodeBatch(b).value;
    CHECK(decodeBatch(evil, key).ok());
    for (int i = 0; i < 8; ++i) evil[36 + size_t(i)] = 0xFF;
    CHECK_EQ(decodeBatch(evil, key).status.code, Status::Corrupt);
    // just above the ceiling is refused, the ceiling itself is not
    for (int i = 0; i < 8; ++i) evil[36 + size_t(i)] = uint8_t((top + 1) >> (8 * i));
    CHECK_EQ(decodeBatch(evil, key).status.code, Status::Corrupt);
    for (int i = 0; i < 8; ++i) evil[36 + size_t(i)] = uint8_t(top >> (8 * i));
    CHECK(decodeBatch(evil, key).ok());
    // the sequence in the header (and the key) above the ceiling
    Bytes seqEvil = encodeBatch(b).value;
    for (int i = 0; i < 8; ++i) seqEvil[28 + size_t(i)] = uint8_t((top + 1) >> (8 * i));
    CHECK_EQ(decodeBatch(seqEvil, key).status.code, Status::Corrupt);
    b.sequence = top + 1;
    CHECK_EQ(encodeBatch(b).status.code, Status::BadArgument);
}

TEST(journal_bad_batches_refused_on_write) {
    Batch b = sample();
    b.deviceName = "";
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.deviceName = "line\nbreak";
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.sequence = 0;
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.changes[0].recipe.size += 1;  // does not match its pieces
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.changes[2].base = b.changes[0].base;  // a folder has no base
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.version = kMaxJournalVersion + 1;
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.packs.assign(kMaxAnnouncedPacks + 1, Fingerprint{});
    CHECK(!encodeBatch(b).ok());
}

TEST(journal_writer_refuses_to_overwrite) {
    MemStore s;
    JournalWriter w(s, dev(1), "A");
    auto r1 = w.append({put("a", 1)}, 1000);
    CHECK(r1.ok());
    CHECK_EQ(r1.value.sequence, uint64_t(1));
    CHECK_EQ(r1.value.lamport, uint64_t(1));
    CHECK(s.objects.count(journalKey(dev(1), 1)) == 1);
    // a second writer for the same device that thinks it is at sequence 1
    JournalWriter again(s, dev(1), "A");
    auto bad = again.append({put("b", 2)}, 1000);
    CHECK_EQ(bad.status.code, Status::Exists);
    CHECK_EQ(s.objects.size(), size_t(1));
    // resume() finds the end of its own journal and the clock
    CHECK(again.resume().ok());
    CHECK_EQ(again.nextSequence(), uint64_t(2));
    CHECK_EQ(again.lamportSeen(), uint64_t(1));
    CHECK(again.append({put("b", 2)}, 2000).ok());
    CHECK(!w.append({}, 1).ok());  // an empty batch is refused
}

TEST(journal_clock_is_one_more_than_largest_seen) {
    MemStore s;
    JournalWriter w(s, dev(1), "A");
    CHECK_EQ(w.append({put("a", 1)}, 1).value.lamport, uint64_t(1));
    w.observe(10);
    w.observe(4);
    CHECK_EQ(w.append({put("a", 2)}, 2).value.lamport, uint64_t(11));
    CHECK_EQ(w.append({put("a", 3)}, 3).value.lamport, uint64_t(12));
}

TEST(journal_reader_stops_at_a_gap_and_continues) {
    MemStore s;
    JournalWriter w(s, dev(1), "A");
    for (int i = 0; i < 5; ++i) CHECK(w.append({put("f" + std::to_string(i), uint8_t(i))}, 100 + i).ok());
    JournalWriter other(s, dev(2), "B");
    CHECK(other.append({folder("x")}, 5).ok());
    Bytes held = s.objects[journalKey(dev(1), 3)];
    s.objects.erase(journalKey(dev(1), 3));
    JournalReader r(s);
    auto devs = r.devices();
    CHECK(devs.ok());
    CHECK_EQ(devs.value.size(), size_t(2));
    CHECK(devs.value[0] == dev(1));
    CHECK(devs.value[1] == dev(2));
    auto got = r.readAfter(dev(1), 0);
    CHECK(got.ok());
    CHECK_EQ(got.value.size(), size_t(2));  // 1 and 2; 4 and 5 wait for 3
    s.objects[journalKey(dev(1), 3)] = held;
    got = r.readAfter(dev(1), 2);
    CHECK_EQ(got.value.size(), size_t(3));
    CHECK_EQ(got.value[0].sequence, uint64_t(3));
    CHECK_EQ(got.value[2].sequence, uint64_t(5));
    CHECK_EQ(r.readAfter(dev(1), 5).value.size(), size_t(0));
    CHECK_EQ(r.readAfter(dev(1), 1, 2).value.size(), size_t(2));
    CHECK_EQ(r.readAfter(dev(9), 0).value.size(), size_t(0));
    // a gap right at the start: nothing is read
    s.objects.erase(journalKey(dev(2), 1));
    CHECK(r.devices().value.size() == 1);
    s.objects.erase(journalKey(dev(1), 1));
    CHECK_EQ(r.readAfter(dev(1), 0).value.size(), size_t(0));
}

TEST(journal_reader_reports_a_damaged_batch_after_the_good_ones) {
    MemStore s;
    JournalWriter w(s, dev(1), "A");
    for (int i = 0; i < 3; ++i) CHECK(w.append({put("f", uint8_t(i))}, i).ok());
    s.objects[journalKey(dev(1), 2)][0] ^= 0xFF;
    auto got = JournalReader(s).readAfter(dev(1), 0);
    CHECK_EQ(got.status.code, Status::Corrupt);
    CHECK_EQ(got.value.size(), size_t(1));
}

TEST(journal_reader_ignores_other_objects_and_lists_each_device_once) {
    MemStore s;
    s.put("packs/abc", Bytes{1});
    s.put("journal/notadevice/000000000001", Bytes{1});
    for (uint8_t i = 1; i <= 4; ++i) {
        JournalWriter w(s, dev(i), "D");
        CHECK(w.append({put("a", i)}, 1).ok());
        CHECK(w.append({put("a", i)}, 2).ok());
    }
    auto d = JournalReader(s).devices();
    CHECK(d.ok());
    CHECK_EQ(d.value.size(), size_t(4));
}

TEST(journal_damage_is_refused_cleanly) {
    Batch b = sample();
    Bytes ok = encodeBatch(b).value;
    std::string key = journalKey(b.device, b.sequence);
    // every truncation
    for (size_t n = 0; n < ok.size(); ++n) {
        Bytes t(ok.begin(), ok.begin() + std::ptrdiff_t(n));
        CHECK_EQ(decodeBatch(t, key).status.code, Status::Corrupt);
    }
    Bytes extra = ok;
    extra.push_back(0);
    CHECK_EQ(decodeBatch(extra, key).status.code, Status::Corrupt);
    Bytes m = ok;
    m[0] ^= 1;
    CHECK_EQ(decodeBatch(m, key).status.code, Status::Corrupt);
    Bytes v = ok;
    v[8] = uint8_t(kJournalVersion + 1);  // unknown version
    Bytes old = ok;
    old[8] = 1;  // the form before batches named packs: not read
    CHECK_EQ(decodeBatch(old, key).status.code, Status::Corrupt);
    CHECK_EQ(decodeBatch(v, key).status.code, Status::Corrupt);
    // the header must match its own key: another device, another sequence
    CHECK_EQ(decodeBatch(ok, journalKey(dev(9), b.sequence)).status.code, Status::Corrupt);
    CHECK_EQ(decodeBatch(ok, journalKey(b.device, b.sequence + 1)).status.code, Status::Corrupt);
    CHECK_EQ(decodeBatch(ok, "journal/garbage").status.code, Status::Corrupt);
}

TEST(journal_lying_counts_do_not_allocate) {
    Batch b = sample();
    std::string key = journalKey(b.device, b.sequence);
    Bytes ok = encodeBatch(b).value;
    // header: magic 8, version 4, device 16, seq 8, lamport 8, time 8, name len 4
    const size_t nameLenAt = 8 + 4 + 16 + 8 + 8 + 8;
    const size_t countAt = nameLenAt + 4 + b.deviceName.size();
    for (uint32_t lie : {0xFFFFFFFFu, 0x7FFFFFFFu, 1000000u, 100000u}) {
        Bytes x = ok;
        for (int i = 0; i < 4; ++i) x[countAt + size_t(i)] = uint8_t(lie >> (8 * i));
        gBiggestAlloc = 0;
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
        CHECK(gBiggestAlloc <= ok.size() * 4 + 1024);
        Bytes n = ok;
        for (int i = 0; i < 4; ++i) n[nameLenAt + size_t(i)] = uint8_t(lie >> (8 * i));
        gBiggestAlloc = 0;
        CHECK_EQ(decodeBatch(n, key).status.code, Status::Corrupt);
        CHECK(gBiggestAlloc <= ok.size() * 4 + 1024);
    }
    // a path length and a piece count that lie
    Batch one;
    one.version = 3;  // (the offsets below count from the end of a version 3 batch)
    one.device = b.device;
    one.deviceName = "A";
    one.sequence = b.sequence;
    one.lamport = 1;
    one.changes = {put("p", 1)};
    Bytes o = encodeBatch(one).value;
    const size_t c0 = 8 + 4 + 16 + 8 + 8 + 8 + 4 + 1 + 4;  // the first change starts here
    for (size_t at : {c0 + 1, o.size() - 4 - 2 * 36 - 4}) {     // path length, piece count
        Bytes x = o;
        for (int i = 0; i < 4; ++i) x[at + size_t(i)] = 0xFF;
        gBiggestAlloc = 0;
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
        CHECK(gBiggestAlloc <= o.size() * 4 + 1024);
    }
}

TEST(journal_random_corruption_is_survived) {
    Batch b = sample();
    for (int i = 0; i < 20; ++i) b.changes.push_back(put("dir/file" + std::to_string(i), uint8_t(i + 3)));
    std::string key = journalKey(b.device, b.sequence);
    Bytes ok = encodeBatch(b).value;
    std::mt19937_64 g(20261127);
    size_t worst = 0;
    int accepted = 0;
    // 2,000 random byte changes in all: a few per round
    for (int round = 0; round < 700; ++round) {
        Bytes x = ok;
        for (size_t i = 0, n = 1 + g() % 5; i < n; ++i) x[g() % x.size()] = uint8_t(g());
        gBiggestAlloc = 0;
        auto r = decodeBatch(x, key);
        worst = std::max<size_t>(worst, gBiggestAlloc);
        if (r.ok()) {
            ++accepted;
            CHECK(encodeBatch(r.value).ok());  // whatever is accepted is a valid batch
        } else {
            CHECK_EQ(r.status.code, Status::Corrupt);
        }
    }
    CHECK(worst <= ok.size() * 4 + 1024);
    CHECK(accepted < 700);
    // one object with 2,000 bytes changed at once
    Bytes big = ok;
    big.insert(big.end(), 4000, 7);
    for (int i = 0; i < 2000; ++i) big[g() % big.size()] = uint8_t(g());
    gBiggestAlloc = 0;
    CHECK(decodeBatch(big, key).status.code == Status::Corrupt);
    CHECK(gBiggestAlloc <= big.size() * 4 + 1024);
}

TEST(journal_batch_size_limits) {
    Batch b;
    b.device = dev(1);
    b.deviceName = "A";
    b.sequence = 1;
    b.lamport = 1;
    for (size_t i = 0; i < kMaxChangesPerBatch; ++i) {
        Change c;
        c.kind = Change::Folder;
        c.path = "d" + std::to_string(i);
        b.changes.push_back(c);
    }
    CHECK_EQ(kMaxChangesPerBatch, size_t(100000));
    CHECK(kChangesPerWrittenBatch < kMaxChangesPerBatch);
    Result<Bytes> r = encodeBatch(b);
    CHECK(r.ok());
    if (r.ok()) CHECK_EQ(decodeBatch(r.value, journalKey(b.device, 1)).value.changes.size(), kMaxChangesPerBatch);
    b.changes.push_back(b.changes.back());
    CHECK(!encodeBatch(b).ok());
}

TEST(journal_an_oversize_object_at_the_next_key_is_damaged_and_barely_fetched) {
    MemStore mem;
    const std::string key = journalKey(dev(1), 1);
    mem.objects[key] = Bytes(200u << 20, 0x41);
    jdtest::CountingStore cs(mem);
    JournalReader reader(cs, nullptr);
    std::string damaged;
    auto got = reader.readAfter(dev(1), 0, 10, &damaged);
    CHECK(!got.ok());
    CHECK_EQ(got.status.code, Status::Corrupt);
    CHECK_EQ(damaged, key);
    CHECK(got.value.empty());
    CHECK(cs.bytesGot <= kMaxBatchObjectBytes + 1);
}

TEST(journal_batch_names_its_packs_and_the_count_is_checked) {
    Batch b = sample();
    for (uint8_t i = 1; i <= 3; ++i) {
        Fingerprint f{};
        f.fill(i);
        b.packs.push_back(f);
    }
    auto enc = encodeBatch(b);
    CHECK(enc.ok());
    const std::string key = journalKey(b.device, b.sequence);
    auto dec = decodeBatch(enc.value, key);
    CHECK(dec.ok());
    CHECK(dec.value.packs == b.packs);
    // a count that the bytes cannot hold, and one over the limit, are refused without allocating from them
    Bytes lie = enc.value;
    const size_t at = lie.size() - 3 * 32 - 4;
    for (uint32_t n : {uint32_t(4), uint32_t(kMaxAnnouncedPacks + 1), uint32_t(0xFFFFFFFFu)})
        for (int i = 0; i < 4; ++i) {
            lie[at + size_t(i)] = uint8_t(n >> (8 * i));
            if (i == 3) CHECK_EQ(decodeBatch(lie, key).status.code, Status::Corrupt);
        }
    // the biggest allowed list is written and read
    b.packs.assign(kMaxAnnouncedPacks, Fingerprint{});
    CHECK(encodeBatch(b).ok());
}

// ---- version 3: marks and the replaces list on every put and delete ----

TEST(journal_v3_round_trips_lists_on_a_put_and_a_delete) {
    Batch b = sample();
    b.changes[0].replaces = {vid(2, 7), vid(3, 1, 4), vid(2, 7, 1)};
    b.changes[0].marks = 0x05;
    b.changes[1].replaces = {vid(9, 9)};
    b.changes[1].marks = 0xFF;
    b.changes[3].replaces = {};
    CHECK_EQ(b.version, uint32_t(3));
    auto enc = encodeBatch(b);
    CHECK(enc.ok());
    auto dec = decodeBatch(enc.value, journalKey(b.device, b.sequence));
    CHECK(dec.ok());
    CHECK_EQ(dec.value.version, uint32_t(3));
    CHECK_EQ(dec.value.changes.size(), b.changes.size());
    for (size_t i = 0; i < dec.value.changes.size() && i < b.changes.size(); ++i) CHECK(same(dec.value.changes[i], b.changes[i]));
    CHECK_EQ(dec.value.changes[0].replaces.size(), size_t(3));
    CHECK_EQ(dec.value.changes[1].replaces.size(), size_t(1));
    CHECK_EQ(int(dec.value.changes[0].marks), 0x05);
    CHECK_EQ(int(dec.value.changes[1].marks), 0xFF);
    CHECK(dec.value.changes[2].replaces.empty());  // a folder
    CHECK(encodeBatch(dec.value).value == enc.value);
    // a name of the batch's own is accepted as written
    b.changes[0].replaces = {vid(1, 3), vid(1, 4)};
    CHECK(decodeBatch(encodeBatch(b).value, journalKey(b.device, b.sequence)).ok());
}

TEST(journal_v2_batch_reads_with_no_list_and_re_encodes_identically) {
    Batch b = sample();
    b.version = 2;
    auto enc2 = encodeBatch(b);
    CHECK(enc2.ok());
    CHECK_EQ(int(enc2.value[8]), 2);
    auto dec = decodeBatch(enc2.value, journalKey(b.device, b.sequence));
    CHECK(dec.ok());
    CHECK_EQ(dec.value.version, uint32_t(2));
    for (const Change &c : dec.value.changes) {
        CHECK_EQ(int(c.marks), 0);
        CHECK(c.replaces.empty());
    }
    CHECK(encodeBatch(dec.value).value == enc2.value);
    // version 3 of the same batch has 3 more bytes for each put and delete (3 of the 4 changes)
    Batch b3 = sample();
    CHECK_EQ(encodeBatch(b3).value.size(), enc2.value.size() + 3 * 3);
}

TEST(journal_v2_batch_with_a_list_is_refused_at_encode) {
    Batch b = sample();
    b.version = 2;
    b.changes[0].replaces = {vid(2, 1)};
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.version = 2;
    b.changes[1].marks = 1;
    CHECK(!encodeBatch(b).ok());
    // a folder carries no list in version 3 either
    b = sample();
    b.changes[2].marks = 1;
    CHECK(!encodeBatch(b).ok());
    b = sample();
    b.changes[2].replaces = {vid(2, 1)};
    CHECK(!encodeBatch(b).ok());
}

TEST(journal_refuses_n_above_4096) {
    Change c = put("p", 1);
    for (uint64_t j = 1; j <= 4096; ++j) c.replaces.push_back(vid(2, j));
    Batch b = oneChange(c);
    CHECK(encodeBatch(b).ok());
    CHECK(decodeBatch(encodeBatch(b).value, journalKey(b.device, b.sequence)).ok());
    b.changes[0].replaces.push_back(vid(2, 4097));
    CHECK(!encodeBatch(b).ok());
    // a reader refuses one that claims 4097, even with the bytes there
    Bytes x = encodeBatch(oneChange(c)).value;
    const size_t after = kFirstMarks + 3 + 4096 * 28;
    x.insert(x.begin() + long(after), 28, 0);
    x[after] = 2;  // a plausible id: device byte 2, sequence 1
    x[after + 16] = 1;
    x[kFirstMarks + 1] = uint8_t(4097 & 0xFF);
    x[kFirstMarks + 2] = uint8_t(4097 >> 8);
    auto r = decodeBatch(x, journalKey(dev(1), 1));
    CHECK_EQ(r.status.code, Status::Corrupt);
    CHECK(r.status.message.find("too many replaced versions in one change") != std::string::npos);
}

TEST(journal_refuses_a_list_longer_than_the_batch) {
    Change c = put("p", 1);
    c.replaces = {vid(2, 1), vid(2, 2)};
    Bytes ok = encodeBatch(oneChange(c)).value;
    const std::string key = journalKey(dev(1), 1);
    CHECK(decodeBatch(ok, key).ok());
    for (uint16_t lie : {uint16_t(3), uint16_t(100), uint16_t(4096)}) {
        Bytes x = ok;
        x[kFirstMarks + 1] = uint8_t(lie & 0xFF);
        x[kFirstMarks + 2] = uint8_t(lie >> 8);
        gBiggestAlloc = 0;
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
        CHECK(gBiggestAlloc <= ok.size() * 4 + 1024);
    }
    // every cut of the object is refused, whether it ends inside the list or after it
    for (size_t n = 0; n < ok.size(); ++n) CHECK_EQ(decodeBatch(Bytes(ok.begin(), ok.begin() + long(n)), key).status.code, Status::Corrupt);
}

TEST(journal_refuses_a_zero_id_in_a_list) {
    Change c = put("p", 1);
    c.replaces = {vid(2, 1), vid(2, 2)};
    c.replaces[1].sequence = 0;
    CHECK(!encodeBatch(oneChange(c)).ok());  // a writer never writes one
    c.replaces[1].sequence = 2;
    Bytes x = encodeBatch(oneChange(c)).value;
    const size_t second = kFirstMarks + 3 + 28;
    std::fill(x.begin() + long(second), x.begin() + long(second) + 28, uint8_t(0));  // the all-zero "none"
    CHECK_EQ(decodeBatch(x, journalKey(dev(1), 1)).status.code, Status::Corrupt);
    // an id with sequence 0 and other bytes is damaged too
    x = encodeBatch(oneChange(c)).value;
    std::fill(x.begin() + long(second) + 16, x.begin() + long(second) + 24, uint8_t(0));
    CHECK_EQ(decodeBatch(x, journalKey(dev(1), 1)).status.code, Status::Corrupt);
}

TEST(journal_refuses_the_same_id_twice_in_one_list) {
    Change c = put("p", 1);
    c.replaces = {vid(2, 1), vid(2, 2), vid(2, 1)};
    CHECK(!encodeBatch(oneChange(c)).ok());  // a writer never writes one
    c.replaces = {vid(2, 1), vid(2, 2)};
    Bytes x = encodeBatch(oneChange(c)).value;
    CHECK(decodeBatch(x, journalKey(dev(1), 1)).ok());
    const size_t first = kFirstMarks + 3;
    std::copy(x.begin() + long(first), x.begin() + long(first) + 28, x.begin() + long(first) + 28);  // the second id is the first again
    auto r = decodeBatch(x, journalKey(dev(1), 1));
    CHECK_EQ(r.status.code, Status::Corrupt);
    CHECK(r.status.message.find("the same replaced version twice") != std::string::npos);
    // the same id in two changes is fine
    Batch b = oneChange(c);
    b.changes.push_back(put("q", 1));
    b.changes[1].replaces = c.replaces;
    CHECK(decodeBatch(encodeBatch(b).value, journalKey(b.device, b.sequence)).ok());
}

TEST(journal_refuses_more_than_100000_ids_in_a_batch) {
    // 25 puts of 4000 ids is exactly 100,000; one more id is refused by writer and reader
    Batch b;
    b.version = 3;  // (the offsets below count from the end of a version 3 batch)
    b.device = dev(1);
    b.deviceName = "A";
    b.sequence = 1;
    b.lamport = 5;
    for (int i = 0; i < 25; ++i) {
        Change c = put("p" + std::to_string(i), 1);
        for (uint64_t j = 1; j <= 4000; ++j) c.replaces.push_back(vid(2, j));
        b.changes.push_back(c);
    }
    auto enc = encodeBatch(b);
    CHECK(enc.ok());
    CHECK(decodeBatch(enc.value, journalKey(b.device, b.sequence)).ok());
    b.changes[24].replaces.push_back(vid(2, 4001));
    CHECK(!encodeBatch(b).ok());
    // the reader: a 26th put with an empty list and no pieces, then 28 bytes spliced in and its n set to 1
    Change z = put("z", 1);
    z.recipe = Recipe{};
    b.changes[24].replaces.pop_back();
    b.changes.push_back(z);
    Bytes y = encodeBatch(b).value;
    CHECK(decodeBatch(y, journalKey(b.device, b.sequence)).ok());
    const size_t start = y.size() - 4 - (1 + 5 + 28 + 1 + 2 + 8 + 8 + 1 + 4);  // where the 26th change starts
    const size_t nAt = start + 1 + 5 + 28 + 1;
    y.insert(y.begin() + long(nAt + 2), 28, 0);
    y[nAt + 2] = 2;
    y[nAt + 2 + 16] = 1;
    y[nAt] = 1;
    auto r = decodeBatch(y, journalKey(b.device, b.sequence));
    CHECK_EQ(r.status.code, Status::Corrupt);
    CHECK(r.status.message.find("too many replaced versions in one batch") != std::string::npos);
}

TEST(journal_marks_ff_re_encodes_exactly_and_a_checkpoint_with_it_agrees) {
    Batch b = sample();
    b.changes[0].marks = 0xFF;
    b.changes[1].marks = 0x80;
    b.changes[1].replaces = {vid(2, 2)};
    const Bytes enc = encodeBatch(b).value;
    Batch d = decodeBatch(enc, journalKey(b.device, b.sequence)).value;
    CHECK_EQ(int(d.changes[0].marks), 0xFF);
    CHECK_EQ(int(d.changes[1].marks), 0x80);
    CHECK(encodeBatch(d).value == enc);
    // inside a checkpoint: read back, the batch re-encodes to the same bytes (what verify compares)
    Batch first = b;
    first.sequence = 1;
    Batch second = oneChange(put("q", 3));
    second.sequence = 2;
    second.changes[0].marks = 0x7E;
    second.changes[0].replaces = {vid(1, 1), vid(1, 1, 1)};
    CheckpointSource src;
    src.device = b.device;
    src.batches = {std::make_shared<const Batch>(first), std::make_shared<const Batch>(second)};
    const std::string cpKey = checkpointKey(2, b.device);
    auto cp = encodeCheckpoint({src}, cpKey, nullptr);
    CHECK(cp.ok());
    auto back = decodeCheckpoint(cp.value, cpKey, nullptr);
    CHECK(back.ok());
    CHECK_EQ(back.value.batches.size(), size_t(2));
    if (back.value.batches.size() == 2) {
        CHECK(encodeBatch(back.value.batches[0]).value == encodeBatch(first).value);
        CHECK(encodeBatch(back.value.batches[1]).value == encodeBatch(second).value);
        CHECK_EQ(int(back.value.batches[0].changes[0].marks), 0xFF);
        CHECK_EQ(int(back.value.batches[1].changes[0].marks), 0x7E);
    }
}

TEST(journal_a_flipped_byte_in_n_fails_closed) {
    Change c = put("p", 1);
    c.replaces = {vid(2, 1), vid(2, 2), vid(2, 3)};
    const Bytes ok = encodeBatch(oneChange(c)).value;
    const std::string key = journalKey(dev(1), 1);
    CHECK(decodeBatch(ok, key).ok());
    for (size_t at : {kFirstMarks + 1, kFirstMarks + 2})
        for (int bit = 0; bit < 8; ++bit) {
            Bytes x = ok;
            x[at] ^= uint8_t(1 << bit);
            auto r = decodeBatch(x, key);
            CHECK_EQ(r.status.code, Status::Corrupt);
        }
}

// ---- version 4: Free records (docs/format.md, "Free records")

namespace {

Bytes fromHex(const std::string &h) {
    Bytes o;
    for (size_t i = 0; i + 1 < h.size(); i += 2) o.push_back(uint8_t(std::stoi(h.substr(i, 2), nullptr, 16)));
    return o;
}

// Encoded by the encoder as it was before version 4 (tests/journal_golden.h builds the batches).
const char *const kGoldenV3[] = {
    "4a444a524e4c1a0a0300000001000000000000000000000000000008030000000000000009000000000000000068e5cf8b010000100000004a6566662773206c6170746f7020c3a904000000010a000000646f63732f612e7478740200000000000000000000000000000f040000000000000005000000f102000200000000000000000000000000000f04000000000000000500000003000000000000000000000000000016070000000000000001000000d1070000000000007c68e5cf8b01000001020000000101010101010101010101010101010101010101010101010101010101010101e80300000202020202020202020202020202020202020202020202020202020202020202e903000002090000006f6c642f622e7478740200000000000000000000000000000f0400000000000000050000000200000309000000656d7074792f64697201010000007a00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000010000005a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a",
    "4a444a524e4c1a0a020000000400000000000000000000000000001d010000000000000001000000000000000500000000000000030000006f6c64020000000103000000612f6200000000000000000000000000000000000000000000000000000000bb0b000000000000b3ffffffffffffff00030000000909090909090909090909090909090909090909090909090909090909090909e80300000a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0a0ae90300000b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0bea0300000204000000676f6e650000000000000000000000000000000000000000000000000000000000000000",
    "4a444a524e4c1a0a0300000005000000000000000000000000000024e703000000000000a00f000000000000010000000000000001000000410100000003040000006f6e6c7900000000",
};

Batch freeBatch(std::vector<std::string> paths, std::vector<Change> changes = {}) {
    Batch b;
    b.version = 4;
    b.device = dev(1);
    b.deviceName = "A";
    b.sequence = 6;
    b.lamport = 20;
    b.timeMs = 1700000000000LL;
    b.changes = std::move(changes);
    for (auto &p : paths) b.freed.push_back({p});
    return b;
}

const std::string kKey6 = journalKey(dev(1), 6);

// The offset where a version 4 batch of device name "A" with no changes and no packs has its Free count.
constexpr size_t kFreeCountAt = 8 + 4 + 16 + 8 + 8 + 8 + 4 + 1 + 4 + 4;

}  // namespace

TEST(journal_v4_a_batch_without_free_records_encodes_to_the_bytes_of_version_3) {
    const auto bs = jdgolden::batches();
    CHECK_EQ(bs.size(), sizeof(kGoldenV3) / sizeof(kGoldenV3[0]));
    for (size_t i = 0; i < bs.size() && i < sizeof(kGoldenV3) / sizeof(kGoldenV3[0]); ++i) {
        auto e = encodeBatch(bs[i]);
        CHECK(e.ok());
        CHECK(e.value == fromHex(kGoldenV3[i]));
        auto d = decodeBatch(fromHex(kGoldenV3[i]), journalKey(bs[i].device, bs[i].sequence));
        CHECK(d.ok());
        CHECK_EQ(d.value.version, bs[i].version);
        CHECK(d.value.freed.empty());
        CHECK(encodeBatch(d.value).value == fromHex(kGoldenV3[i]));
    }
}

// What a version 5 batch is, worked out from the version 3 golden bytes and not from the encoder: the same bytes with the
// version field (bytes 8 to 11) set to 5 and the Free section appended (a count of 0).
Bytes v5From(const char *v3Hex) {
    Bytes b = fromHex(v3Hex);
    b[8] = 5;
    b.insert(b.end(), 4, 0);
    return b;
}

TEST(journal_v5_a_batch_encodes_to_the_golden_bytes_of_its_version_3_form_with_the_stamp) {
    const auto bs = jdgolden::batches();
    for (size_t i : {size_t(0), size_t(2)}) {
        Batch b = bs[i];
        CHECK_EQ(b.version, uint32_t(3));
        b.version = 5;
        auto e = encodeBatch(b);
        CHECK(e.ok());
        CHECK(e.value == v5From(kGoldenV3[i]));
        auto d = decodeBatch(v5From(kGoldenV3[i]), journalKey(b.device, b.sequence));
        CHECK(d.ok());
        CHECK_EQ(d.value.version, uint32_t(5));
        CHECK(d.value.freed.empty());
        CHECK(encodeBatch(d.value).value == v5From(kGoldenV3[i]));
    }
    // The batches written before the stamp are still read, whatever their version.
    for (size_t i = 0; i < 3; ++i) CHECK(decodeBatch(fromHex(kGoldenV3[i]), journalKey(bs[i].device, bs[i].sequence)).ok());
}

TEST(journal_v5_a_writer_writes_version_5_plain_and_sealed) {
    const auto bs = jdgolden::batches();
    CHECK_EQ(kJournalVersion, uint32_t(5));
    // Plain: append writes the version 3 golden batch as a version 5 one.
    MemStore s;
    JournalWriter w(s, bs[2].device, "A", 999, 3999);
    auto r = w.append(bs[2].changes, bs[2].timeMs);
    CHECK(r.ok());
    CHECK_EQ(r.value.version, uint32_t(5));
    CHECK(s.objects[journalKey(bs[2].device, 999)] == v5From(kGoldenV3[2]));
    // Sealed: the plain content of the sealed object is those bytes.
    DriveKey k = DriveKey::generate();
    auto oc = OwnedCrypto::make(k);
    MemStore s2;
    JournalWriter w2(s2, bs[2].device, "A", 999, 3999, oc->crypto());
    CHECK(w2.append(bs[2].changes, bs[2].timeMs).ok());
    const std::string key = journalKey(bs[2].device, 999);
    Opened o = open(*oc->crypto()->ring, Purpose::Journals, s2.objects[key], Bytes(key.begin(), key.end()));
    CHECK(o.ok());
    CHECK(o.data == v5From(kGoldenV3[2]));
}

TEST(journal_v4_round_trips_with_none_one_and_many_free_records) {
    for (size_t n : {size_t(0), size_t(1), size_t(2), size_t(1000)}) {
        std::vector<std::string> paths;
        for (size_t i = 0; i < n; ++i) paths.push_back("dir" + std::to_string(i % 7) + "/file " + std::to_string(i) + ".txt");
        Batch b = freeBatch(paths, {put("keep.txt", 1)});
        b.packs = {fp(3)};
        auto e = encodeBatch(b);
        CHECK(e.ok());
        auto d = decodeBatch(e.value, kKey6);
        CHECK(d.ok());
        CHECK_EQ(d.value.version, uint32_t(4));
        CHECK_EQ(d.value.freed.size(), n);
        CHECK(d.value.freed == b.freed);
        CHECK_EQ(d.value.changes.size(), size_t(1));
        CHECK_EQ(d.value.packs.size(), size_t(1));
        CHECK(encodeBatch(d.value).value == e.value);  // encode(decode(x)) == x, also for 0 records
    }
}

TEST(journal_v4_keeps_the_order_and_repeats_of_paths_as_written) {
    Batch b = freeBatch({"z", "a", "z", "m/n"});
    auto d = decodeBatch(encodeBatch(b).value, kKey6);
    CHECK(d.ok());
    CHECK(d.value.freed == b.freed);
}

TEST(journal_v4_a_batch_of_only_free_records_has_no_changes) {
    Batch b = freeBatch({"gone/a.txt", "gone/b.txt"});
    auto e = encodeBatch(b);
    CHECK(e.ok());
    auto d = decodeBatch(e.value, kKey6);
    CHECK(d.ok());
    CHECK(d.value.changes.empty());
    CHECK_EQ(d.value.freed.size(), size_t(2));
    // And through the writer: it takes a sequence number and a clock value, and sets the version itself (always 5).
    MemStore s;
    JournalWriter w(s, dev(1), "A");
    auto r = w.append({}, 1000, {}, {{"x/y"}, {"z"}});
    CHECK(r.ok());
    CHECK_EQ(r.value.version, uint32_t(5));
    CHECK_EQ(r.value.sequence, uint64_t(1));
    CHECK_EQ(w.nextSequence(), uint64_t(2));
    CHECK(w.append({put("a", 1)}, 2000).ok());  // the next ordinary batch is version 5 too
    JournalReader rd(s);
    auto got = rd.readAfter(dev(1), 0);
    CHECK(got.ok());
    CHECK_EQ(got.value.size(), size_t(2));
    if (got.value.size() == 2) {
        CHECK_EQ(got.value[0].freed.size(), size_t(2));
        CHECK_EQ(got.value[0].freed[1].path, std::string("z"));
        CHECK_EQ(got.value[1].version, uint32_t(5));
        CHECK(got.value[1].freed.empty());
        CHECK_EQ(got.value[1].lamport, uint64_t(2));
    }
    // Neither nothing at all, nor too many records in one written batch.
    CHECK_EQ(w.append({}, 3000).status.code, Status::BadArgument);
    std::vector<FreeRecord> many(kFreesPerWrittenBatch + 1, FreeRecord{"p"});
    CHECK_EQ(w.append({}, 3000, {}, many).status.code, Status::BadArgument);
    many.pop_back();
    CHECK(w.append({}, 3000, {}, many).ok());
}

TEST(journal_v4_the_version_field_is_what_makes_the_difference) {
    Batch b = freeBatch({"a"});
    Bytes e = encodeBatch(b).value;
    const std::string key = kKey6;
    CHECK(decodeBatch(e, key).ok());
    // Read as version 3 the same bytes carry a tail (the count and the record) that version 3 does not have.
    Bytes as3 = e;
    as3[8] = 3;
    CHECK_EQ(decodeBatch(as3, key).status.code, Status::Corrupt);
    // A version 4 header with the tail of version 3 (no count) is cut short.
    Batch plain = freeBatch({});
    plain.version = 3;
    Bytes e3 = encodeBatch(plain).value;
    CHECK(decodeBatch(e3, key).ok());
    Bytes as4 = e3;
    as4[8] = 4;
    CHECK_EQ(decodeBatch(as4, key).status.code, Status::Corrupt);
    // A version 3 batch never carries records; version 5 has the layout of 4, and version 6 is not read.
    Batch r3 = freeBatch({"a"});
    r3.version = 3;
    CHECK_EQ(encodeBatch(r3).status.code, Status::BadArgument);
    Bytes as5 = e;
    as5[8] = 5;
    CHECK(decodeBatch(as5, key).ok());
    Bytes as6 = e;
    as6[8] = 6;
    CHECK_EQ(decodeBatch(as6, key).status.code, Status::Corrupt);
}

TEST(journal_v4_hostile_free_sections_are_refused) {
    const std::string key = kKey6;
    Batch b = freeBatch({"abc", "de"});
    const Bytes ok = encodeBatch(b).value;
    CHECK(decodeBatch(ok, key).ok());
    // Every cut of the object inside the section is damage, never a half-read batch.
    for (size_t len = kFreeCountAt - 4; len < ok.size(); ++len) {
        Bytes x(ok.begin(), ok.begin() + long(len));
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
    // A huge count, and one the bytes cannot hold.
    for (uint32_t n : {0xFFFFFFFFu, 100001u, 3u}) {
        Bytes x = ok;
        for (int i = 0; i < 4; ++i) x[kFreeCountAt + size_t(i)] = uint8_t(n >> (8 * i));
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
    {  // the biggest count a reader takes, in a small object, reserves nothing for the claim
        Bytes x = ok;
        for (int i = 0; i < 4; ++i) x[kFreeCountAt + size_t(i)] = uint8_t(kMaxFreesPerBatch >> (8 * i));
        gBiggestAlloc = 0;
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
        CHECK(gBiggestAlloc <= x.size() * 4 + 1024);
    }
    {  // a count of 1 with two records left: junk after the last record
        Bytes x = ok;
        x[kFreeCountAt] = 1;
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
    {  // trailing junk
        Bytes x = ok;
        x.push_back(0);
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
    {  // an unknown kind
        for (uint8_t kind : {uint8_t(0), uint8_t(2), uint8_t(255)}) {
            Bytes x = ok;
            x[kFreeCountAt + 4] = kind;
            CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
        }
    }
    {  // a path longer than a path may be (the length field says so)
        Bytes x = ok;
        x[kFreeCountAt + 5] = 0x01;
        x[kFreeCountAt + 6] = 0x10;  // 4,097 + 1 bytes
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
    // Paths that are not valid: refused when read and when written.
    for (const char *bad : {"", "/a", "a//b", "a/../b", ".", "a\nb", "a:b", "x/.jd-tmp"}) {
        Batch w = freeBatch({bad});
        CHECK_EQ(encodeBatch(w).status.code, Status::BadArgument);
        Bytes x = ok;  // "abc" -> same length text
        const std::string t = bad;
        if (t.size() == 3) {
            std::copy(t.begin(), t.end(), x.begin() + long(kFreeCountAt + 9));
            CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
        }
    }
    {  // invalid UTF-8 in a path (a control character is refused as the path rules say)
        Bytes x = ok;
        x[kFreeCountAt + 9] = 0x01;
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
    {  // a path of 4,097 bytes is refused by the writer
        Batch w = freeBatch({std::string(4097, 'a')});
        CHECK_EQ(encodeBatch(w).status.code, Status::BadArgument);
    }
    {  // too many records for a writer, and the same count is the most a reader takes
        Batch w = freeBatch({});
        w.freed.assign(kMaxFreesPerBatch + 1, FreeRecord{"p"});
        CHECK_EQ(encodeBatch(w).status.code, Status::BadArgument);
        w.freed.pop_back();
        auto e = encodeBatch(w);
        CHECK(e.ok());
        CHECK(decodeBatch(e.value, key).ok());
    }
    {  // a version 3 batch that has Free records: bytes after the last pack name
        Bytes x = ok;
        x[8] = 3;  // the version field, right after the magic
        CHECK_EQ(decodeBatch(x, key).status.code, Status::Corrupt);
    }
}

TEST(journal_v4_the_section_counts_against_the_object_size_limit) {
    // The cap is a constant, so the test sits on its exact edge: a batch whose object is the biggest
    // a writer may write, and the same batch with one more byte in its last path. It is built once and
    // grown in place; peak memory is about 2 x 128 MiB (the batch, and the object being written).
    auto pathOf = [](size_t n) {  // n bytes, a slash after every 127 (parts short enough, none empty)
        std::string p(n, 'a');
        for (size_t i = 127; i + 1 < n; i += 128) p[i] = '/';
        return p;
    };
    const size_t fixed = encodeBatch(freeBatch({})).value.size();
    const size_t room = size_t(kMaxBatchObjectBytes) - kSealOverhead - fixed;  // bytes the records may take
    const size_t whole = room / 4100;  // records of a 4,095 byte path (5 bytes of their own)
    const size_t rest = room - whole * 4100;
    CHECK(rest >= 6 && rest - 5 <= 4095);
    Batch b = freeBatch({});
    b.freed.assign(whole, FreeRecord{pathOf(4095)});
    b.freed.push_back(FreeRecord{pathOf(rest - 5)});
    CHECK(validPath(b.freed.back().path));
    {  // the object plus its seal is exactly the cap: accepted
        auto e = encodeBatch(b);
        CHECK(e.ok());
        CHECK_EQ(e.value.size() + kSealOverhead, size_t(kMaxBatchObjectBytes));
    }
    {  // one byte more, all of it in the Free section: refused
        b.freed.back().path = pathOf(rest - 4);
        CHECK(validPath(b.freed.back().path));
        CHECK_EQ(encodeBatch(b).status.code, Status::BadArgument);
    }
}
