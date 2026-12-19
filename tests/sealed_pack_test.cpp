// Encrypted drives: sealed packs, keyed fingerprints, and what a reader does
// with a pack of the wrong kind or one that was tampered with.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string_view>
#include <unordered_set>
#include "check.h"
#include "filestore.h"
#include "folderstore.h"
#include "memstore.h"
#include "pack.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

extern std::atomic<size_t> gBiggestAlloc;  // pack_test.cpp

namespace {

fs::path freshDir(const char *name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (auto &x : b) x = uint8_t(g());
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    fs::create_directories(p.parent_path());
    std::ofstream o(p, std::ios::binary);
    if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// An opened encrypted drive: the key, a ring holding it, and the handle.
struct Drive {
    DriveKey key;
    Keyring ring;
    DriveCrypto dc;
    Drive() : key(DriveKey::generate()), ring(key.driveId) {
        ring.add(key.copy());
        dc.ring = &ring;
        dc.key = &key;
    }
    Drive(const Drive &) = delete;
};

// Readable text, so that a plaintext run in the bucket would be recognizable.
Bytes recognizableText(size_t n) {
    std::string s;
    for (int i = 0; s.size() < n; ++i)
        s += "Line " + std::to_string(i) + ": the customer ledger entry " + std::to_string(uint64_t(i) * 7919 % 100003) +
             " was approved by the board.\n";
    s.resize(n);
    return Bytes(s.begin(), s.end());
}

// A bucket's whole contents as one string.
std::string everything(MemStore &s) {
    std::string all;
    for (auto &kv : s.objects) {
        all += kv.first;
        all.append(kv.second.begin(), kv.second.end());
    }
    return all;
}

bool hasRunOf64(const std::string &haystack, const Bytes &plain) {
    if (plain.size() < 64) return false;
    std::unordered_set<std::string_view> windows;
    for (size_t i = 0; i + 64 <= haystack.size(); ++i) windows.insert(std::string_view(haystack.data() + i, 64));
    for (size_t i = 0; i + 64 <= plain.size(); ++i)
        if (windows.count(std::string_view(reinterpret_cast<const char *>(plain.data()) + i, 64))) return true;
    return false;
}

std::vector<std::string> packKeys(MemStore &s) {
    auto l = s.list(kPackPrefix, "", 100000);
    return l.value;
}

// Stores one file (bytes) on a drive and returns its recipe; the pack is put.
Recipe storeOne(ObjectStore &store, PieceIndex &idx, const DriveCrypto *dc, const fs::path &file) {
    FileStore f(store, idx, kPackTarget, dc);
    auto r = f.storeFile(file);
    CHECK(r.ok());
    CHECK(f.flush().ok());
    return r.value;
}

}  // namespace

TEST(sealed_round_trip_and_no_plaintext_in_the_bucket) {
    fs::path dir = freshDir("sealed-rt");
    const Bytes text = recognizableText(300000);
    const Bytes small = recognizableText(200);
    writeFile(dir / "a", text);
    writeFile(dir / "b", small);
    Drive d;
    MemStore bucket;
    PieceIndex idx;
    FileStore f(bucket, idx, kPackTarget, &d.dc);
    auto ra = f.storeFile(dir / "a");
    auto rb = f.storeFile(dir / "b");
    CHECK(ra.ok() && rb.ok() && f.flush().ok());
    CHECK(f.restoreFile(ra.value, dir / "out-a").ok());
    CHECK(f.restoreFile(rb.value, dir / "out-b").ok());
    CHECK(readFile(dir / "out-a") == text);
    CHECK(readFile(dir / "out-b") == small);
    // a fresh program that knows the key finds the same files from the bucket alone
    PieceIndex idx2;
    CHECK(idx2.rebuild(bucket, nullptr, &d.dc).ok());
    CHECK_EQ(idx2.size(), idx.size());
    FileStore g(bucket, idx2, kPackTarget, &d.dc);
    CHECK(g.restoreFile(ra.value, dir / "out-a2").ok());
    CHECK(readFile(dir / "out-a2") == text);
    // the bucket holds no 64-byte run of either file
    const std::string all = everything(bucket);
    CHECK(!hasRunOf64(all, text));
    CHECK(!hasRunOf64(all, small));
    // while a plain drive does (so the check can see anything at all)
    MemStore plainBucket;
    PieceIndex pidx;
    storeOne(plainBucket, pidx, nullptr, dir / "a");
    CHECK(hasRunOf64(everything(plainBucket), text));
    // the fingerprints are not the plain SHA-256 ones
    CHECK(ra.value.pieces[0].fp != fingerprint(text.data(), ra.value.pieces[0].length));
    fs::remove_all(dir);
}

TEST(sealed_two_drives_share_no_fingerprints_and_no_pack_names) {
    fs::path dir = freshDir("sealed-two");
    writeFile(dir / "f", randomBytes(11, 2500000));
    Drive d1, d2;
    MemStore b1, b2;
    PieceIndex i1, i2;
    Recipe r1 = storeOne(b1, i1, &d1.dc, dir / "f");
    Recipe r2 = storeOne(b2, i2, &d2.dc, dir / "f");
    CHECK_EQ(r1.pieces.size(), r2.pieces.size());
    CHECK(r1.pieces.size() >= 2);
    std::set<Fingerprint> fps;
    for (auto &p : r1.pieces) fps.insert(p.fp);
    for (auto &p : r2.pieces) CHECK(fps.count(p.fp) == 0);
    for (auto &k : packKeys(b1))
        for (auto &k2 : packKeys(b2)) CHECK(k != k2);
    // and the other drive's key cannot read the pack
    PieceIndex wrong;
    std::vector<std::string> damaged, unknown;
    CHECK(wrong.rebuild(b1, &damaged, &d2.dc, &unknown).ok());
    CHECK_EQ(wrong.size(), size_t(0));
    CHECK_EQ(damaged.size() + unknown.size(), b1.objects.size());
    fs::remove_all(dir);
}

TEST(sealed_dedup_within_a_drive_uploads_nothing_the_second_time) {
    fs::path dir = freshDir("sealed-dedup");
    writeFile(dir / "f", randomBytes(12, 1500000));
    Drive d;
    MemStore mem;
    CountingStore bucket(mem);
    PieceIndex idx;
    FileStore f(bucket, idx, kPackTarget, &d.dc);
    auto first = f.storeFile(dir / "f");
    CHECK(first.ok() && f.flush().ok());
    const int puts = bucket.puts;
    CHECK(puts >= 1);
    auto second = f.storeFile(dir / "f");
    CHECK(second.ok() && f.flush().ok());
    CHECK_EQ(bucket.puts, puts);
    CHECK(second.value.pieces.size() == first.value.pieces.size());
    for (size_t i = 0; i < first.value.pieces.size(); ++i) CHECK(first.value.pieces[i].fp == second.value.pieces[i].fp);
    // cutRecipe with the key gives the same recipe without storing
    auto cut = cutRecipe(dir / "f", &d.dc);
    CHECK(cut.ok());
    CHECK(cut.value.pieces.size() == first.value.pieces.size());
    CHECK(cut.value.pieces[0].fp == first.value.pieces[0].fp);
    fs::remove_all(dir);
}

namespace {
// Two packs holding the same pieces: two programs with empty indexes stored the same file.
struct TwoCopies {
    fs::path dir;
    Drive d;
    MemStore bucket;
    PieceIndex idx;
    Recipe recipe;
    Bytes data;
    TwoCopies(const char *name) : dir(freshDir(name)) {
        data = randomBytes(21, 3000);  // one piece
        writeFile(dir / "src", data);
        PieceIndex a, b;
        recipe = storeOne(bucket, a, &d.dc, dir / "src");
        storeOne(bucket, b, &d.dc, dir / "src");
        CHECK_EQ(bucket.objects.size(), size_t(2));
        CHECK(idx.rebuild(bucket, nullptr, &d.dc).ok());
        CHECK_EQ(idx.locations(recipe.pieces[0].fp).size(), size_t(2));
    }
    ~TwoCopies() { fs::remove_all(dir); }
};
}  // namespace

TEST(sealed_a_flipped_bit_in_a_piece_is_a_bad_location_and_the_next_is_used) {
    TwoCopies t("sealed-flip");
    PieceLocation first;
    CHECK(t.idx.find(t.recipe.pieces[0].fp, first));
    CHECK_EQ(first.length, uint32_t(3000 + kSealOverhead));
    t.bucket.objects[first.packKey][first.offset + 100] ^= 0x01;
    FileStore f(t.bucket, t.idx, kPackTarget, &t.d.dc);
    CHECK(f.restoreFile(t.recipe, t.dir / "out").ok());
    CHECK(readFile(t.dir / "out") == t.data);
    CHECK(t.idx.isBad(t.recipe.pieces[0].fp, first.packKey));
    // the same through restoreMany, on a fresh index
    PieceIndex idx2;
    CHECK(idx2.rebuild(t.bucket, nullptr, &t.d.dc).ok());
    FileStore g(t.bucket, idx2, kPackTarget, &t.d.dc);
    std::vector<FileStore::RestoreJob> jobs{{&t.recipe, t.dir / "out2.part"}};
    auto st = g.restoreMany(jobs);
    CHECK(st[0].ok());
    CHECK(readFile(t.dir / "out2.part") == t.data);
    // with both copies damaged the file is refused and nothing is left behind
    for (auto &kv : t.bucket.objects) kv.second[101] ^= 0x01;
    PieceIndex idx3;
    CHECK(idx3.rebuild(t.bucket, nullptr, &t.d.dc).ok());
    FileStore h(t.bucket, idx3, kPackTarget, &t.d.dc);
    CHECK(!h.restoreFile(t.recipe, t.dir / "out3").ok());
    CHECK(!fs::exists(t.dir / "out3"));
}

TEST(sealed_a_piece_under_another_fingerprints_entry_is_refused) {
    Drive d;
    const Bytes p1 = randomBytes(31, 1000), p2 = randomBytes(32, 1200);
    const Fingerprint f1 = keyedFingerprint(d.key, p1.data(), p1.size());
    const Fingerprint f2 = keyedFingerprint(d.key, p2.data(), p2.size());
    Bytes data;
    Bytes s1 = seal(d.key, Purpose::Pieces, p1, Bytes(f1.begin(), f1.end()));
    Bytes s2 = seal(d.key, Purpose::Pieces, p2, Bytes(f2.begin(), f2.end()));
    data.insert(data.end(), s1.begin(), s1.end());
    data.insert(data.end(), s2.begin(), s2.end());
    // an honest index, and a lying one that puts piece 2's sealed bytes under fingerprint 1
    PackEntry e1{f1, 0, uint32_t(s1.size())}, e2{f2, s1.size(), uint32_t(s2.size())};
    MemStore bucket;
    Bytes good = data;
    sealPack(good, {e1, e2}, &d.dc);
    bucket.objects["packs/good"] = good;
    Bytes lie = data;
    PackEntry l1{f1, s1.size(), uint32_t(s2.size())};
    sealPack(lie, {l1}, &d.dc);
    bucket.objects["packs/lie"] = lie;
    auto gi = readPackIndex(bucket, "packs/good", &d.dc);
    CHECK(gi.ok());
    CHECK_EQ(gi.value.size(), size_t(2));
    CHECK(readPiece(bucket, PieceLocation{"packs/good", e1.offset, e1.length}, f1, &d.dc).ok());
    CHECK(readPiece(bucket, PieceLocation{"packs/good", e2.offset, e2.length}, f2, &d.dc).ok());
    auto li = readPackIndex(bucket, "packs/lie", &d.dc);
    CHECK(li.ok());  // the index itself is well formed and sealed with the right key
    auto bad = readPiece(bucket, PieceLocation{"packs/lie", l1.offset, l1.length}, f1, &d.dc);
    CHECK(!bad.ok());
    CHECK(bad.status.code == Status::Corrupt);
    CHECK(bad.status.message.find("open") != std::string::npos);
}

TEST(sealed_a_tampered_index_makes_that_pack_unusable_and_others_still_work) {
    fs::path dir = freshDir("sealed-tamper");
    Drive d;
    MemStore bucket;
    writeFile(dir / "a", randomBytes(41, 400000));
    writeFile(dir / "b", randomBytes(42, 400000));
    PieceIndex ia, ib;
    Recipe ra = storeOne(bucket, ia, &d.dc, dir / "a");
    Recipe rb = storeOne(bucket, ib, &d.dc, dir / "b");
    CHECK_EQ(bucket.objects.size(), size_t(2));
    std::string packA;
    PieceLocation la;
    CHECK(ia.find(ra.pieces[0].fp, la));
    packA = la.packKey;
    Bytes &obj = bucket.objects[packA];
    PackTrailer tr;
    CHECK(parseTrailer(Bytes(obj.end() - kPackTrailerSize, obj.end()), obj.size(), tr, &d.dc).ok());
    CHECK_EQ(tr.version, kPackVersionSealed);
    for (uint64_t at : {tr.indexOffset, tr.indexOffset + 8, tr.indexOffset + 30, tr.indexOffset + tr.indexBytes - 1}) {
        Bytes saved = obj;
        obj[at] ^= 0x10;
        auto r = readPackIndex(bucket, packA, &d.dc);
        CHECK(!r.ok());
        CHECK(r.status.code == Status::Corrupt);
        obj = saved;
    }
    obj[tr.indexOffset + 50] ^= 0x10;
    PieceIndex idx;
    std::vector<std::string> damaged;
    CHECK(idx.rebuild(bucket, &damaged, &d.dc).ok());
    CHECK_EQ(damaged.size(), size_t(1));
    CHECK_EQ(damaged[0], packA);
    FileStore f(bucket, idx, kPackTarget, &d.dc);
    CHECK(f.restoreFile(rb, dir / "out-b").ok());
    CHECK(readFile(dir / "out-b") == readFile(dir / "b"));
    CHECK(!f.restoreFile(ra, dir / "out-a").ok());
    // put the bit back and the pack reads again
    obj[tr.indexOffset + 50] ^= 0x10;
    CHECK(readPackIndex(bucket, packA, &d.dc).ok());
    fs::remove_all(dir);
}

TEST(sealed_mixed_content_is_refused_both_ways) {
    fs::path dir = freshDir("sealed-mixed");
    writeFile(dir / "f", randomBytes(51, 300000));
    Drive d;
    MemStore bucket;
    PieceIndex pi, si;
    Recipe plainRecipe = storeOne(bucket, pi, nullptr, dir / "f");
    const std::string plainPack = packKeys(bucket)[0];
    Recipe sealedRecipe = storeOne(bucket, si, &d.dc, dir / "f");
    CHECK_EQ(bucket.objects.size(), size_t(2));
    std::string sealedPack;
    for (auto &k : packKeys(bucket)) if (k != plainPack) sealedPack = k;
    CHECK(readPackIndex(bucket, plainPack).ok());
    CHECK(readPackIndex(bucket, sealedPack, &d.dc).ok());
    auto a = readPackIndex(bucket, plainPack, &d.dc);
    CHECK(!a.ok() && a.status.code == Status::Corrupt);
    auto b = readPackIndex(bucket, sealedPack);
    CHECK(!b.ok() && b.status.code == Status::Corrupt);
    // a rebuild on each kind of drive reports the other kind's pack as damaged and uses its own
    std::vector<std::string> damaged;
    PieceIndex enc;
    CHECK(enc.rebuild(bucket, &damaged, &d.dc).ok());
    CHECK_EQ(damaged.size(), size_t(1));
    CHECK_EQ(damaged[0], plainPack);
    CHECK(enc.contains(sealedRecipe.pieces[0].fp));
    CHECK(!enc.contains(plainRecipe.pieces[0].fp));
    PieceIndex plain;
    CHECK(plain.rebuild(bucket, &damaged).ok());
    CHECK_EQ(damaged.size(), size_t(1));
    CHECK_EQ(damaged[0], sealedPack);
    CHECK(plain.contains(plainRecipe.pieces[0].fp));
    // a plain pack's piece is not readable as a sealed piece even given its location
    PieceLocation loc;
    CHECK(pi.find(plainRecipe.pieces[0].fp, loc));
    CHECK(!readPiece(bucket, loc, plainRecipe.pieces[0].fp, &d.dc).ok());
    fs::remove_all(dir);
}

TEST(sealed_a_key_number_the_drive_lacks_is_reported_apart_from_damage) {
    fs::path dir = freshDir("sealed-unknownkey");
    writeFile(dir / "f", randomBytes(61, 100000));
    Drive d;
    MemStore bucket;
    PieceIndex idx;
    storeOne(bucket, idx, &d.dc, dir / "f");
    // the same drive, a later key number, that this reader's ring does not hold
    DriveKey later = d.key.copy();
    later.number = 2;
    Keyring both(d.key.driveId);
    both.add(d.key.copy());
    both.add(std::move(later));
    DriveCrypto newer{&both, both.find(2)};
    MemStore bucket2;
    PieceIndex idx2;
    writeFile(dir / "g", randomBytes(62, 100000));
    storeOne(bucket2, idx2, &newer, dir / "g");
    const std::string key2 = packKeys(bucket2)[0];
    auto r = readPackIndex(bucket2, key2, &d.dc);  // d's ring has key 1 only
    CHECK(!r.ok());
    CHECK(r.status.code == Status::Corrupt);
    CHECK(isUnknownKey(r.status));
    CHECK(!isUnknownKey(readPackIndex(bucket, packKeys(bucket)[0], &d.dc).status));
    // a damaged index is not an unknown key
    bucket2.objects[key2][bucket2.objects[key2].size() - kPackTrailerSize - 5] ^= 1;
    CHECK(!isUnknownKey(readPackIndex(bucket2, key2, &newer).status));
    bucket2.objects[key2][bucket2.objects[key2].size() - kPackTrailerSize - 5] ^= 1;
    // rebuild: the unknown-key pack goes in its own list
    bucket.objects[key2] = bucket2.objects[key2];
    PieceIndex re;
    std::vector<std::string> damaged, unknown;
    CHECK(re.rebuild(bucket, &damaged, &d.dc, &unknown).ok());
    CHECK(damaged.empty());
    CHECK_EQ(unknown.size(), size_t(1));
    CHECK_EQ(unknown[0], key2);
    // a reader that holds both keys opens both packs
    PieceIndex both_;
    CHECK(both_.rebuild(bucket, &damaged, &newer).ok());
    CHECK(damaged.empty());
    fs::remove_all(dir);
}

TEST(sealed_truncated_and_crafted_packs_never_crash_or_over_allocate) {
    fs::path dir = freshDir("sealed-trunc");
    writeFile(dir / "f", randomBytes(71, 900000));
    Drive d;
    MemStore src;
    PieceIndex idx;
    Recipe recipe = storeOne(src, idx, &d.dc, dir / "f");
    const Bytes pack = src.objects.begin()->second;
    std::vector<size_t> cuts{0, 1, 31, 32, 33, 40, 80, pack.size() / 2, pack.size() - 80, pack.size() - 33, pack.size() - 32,
                             pack.size() - 31, pack.size() - 1};
    for (size_t cut : cuts) {
        MemStore mem;
        mem.objects["packs/x"] = Bytes(pack.begin(), pack.begin() + std::ptrdiff_t(cut));
        gBiggestAlloc = 0;
        auto r = readPackIndex(mem, "packs/x", &d.dc);
        CHECK(!r.ok());
        CHECK(gBiggestAlloc.load() <= pack.size() + 1024);
        PieceIndex rb;
        std::vector<std::string> damaged;
        CHECK(rb.rebuild(mem, &damaged, &d.dc).ok());
        CHECK_EQ(damaged.size(), size_t(1));
    }
    // a trailer that claims a huge count or index must not become a buffer
    auto setTrailer = [&](uint64_t indexOffset, uint32_t count) {
        Bytes b = pack;
        uint8_t *t = b.data() + b.size() - kPackTrailerSize;
        for (int i = 0; i < 8; ++i) t[i] = uint8_t(indexOffset >> (8 * i));
        for (int i = 0; i < 4; ++i) t[8 + i] = uint8_t(count >> (8 * i));
        return b;
    };
    for (auto [off, cnt] : std::vector<std::pair<uint64_t, uint32_t>>{{0, 0xFFFFFFFFu}, {0, uint32_t(kPackMaxEntries)},
                                                                       {UINT64_MAX, 1}, {pack.size(), 0}, {10, 3}}) {
        MemStore mem;
        mem.objects["packs/x"] = setTrailer(off, cnt);
        gBiggestAlloc = 0;
        auto r = readPackIndex(mem, "packs/x", &d.dc);
        CHECK(!r.ok());
        CHECK(gBiggestAlloc.load() <= 4096);
    }
    // a piece location that claims more than a piece can be is not fetched into a buffer
    PieceLocation huge{src.objects.begin()->first, 0, uint32_t(kMaxPiece + kSealOverhead + 1)};
    gBiggestAlloc = 0;
    CHECK(!readPiece(src, huge, recipe.pieces[0].fp, &d.dc).ok());
    CHECK(gBiggestAlloc.load() <= 4096);
    huge.length = 0xFFFFFFFFu;
    CHECK(!readPiece(src, huge, recipe.pieces[0].fp, &d.dc).ok());
    CHECK(gBiggestAlloc.load() <= 4096);
    fs::remove_all(dir);
}

namespace {
struct Counts {
    int puts, gets, ranges, tails, lists;
};
Counts runShape(const DriveCrypto *dc, const char *name) {
    fs::path src = freshDir(name), out = freshDir((std::string(name) + "-out").c_str());
    std::mt19937_64 g(99);
    std::vector<std::string> names;
    for (int i = 0; i < 1500; ++i) {
        size_t size = 1024 + size_t(g() % (19 * 1024 + 1));
        std::string n = "d" + std::to_string(i % 50) + "/f" + std::to_string(i);
        writeFile(src / n, randomBytes(50000 + uint64_t(i), size));
        names.push_back(n);
    }
    MemStore mem;
    CountingStore s(mem);
    PieceIndex index;
    FileStore fsr(s, index, kPackTarget, dc);
    std::map<std::string, Recipe> recipes;
    for (auto &n : names) {
        auto r = fsr.storeFile(src / n);
        CHECK(r.ok());
        recipes[n] = r.value;
    }
    CHECK(fsr.flush().ok());
    const int putsAfterStore = s.puts;
    // a sample, the way a restore of a few files goes, and a bigger group the whole-pack way
    std::vector<FileStore::RestoreJob> jobs;
    for (size_t i = 0; i < names.size(); i += 37) jobs.push_back({&recipes[names[i]], out / (names[i] + ".part")});
    s.gets = s.ranges = s.tails = s.lists = 0;
    auto st = fsr.restoreMany(jobs);
    int bad = 0;
    for (size_t i = 0; i < st.size(); ++i) {
        if (!st[i].ok()) ++bad;
        else {
            const fs::path orig = src / names[i * 37];
            if (readFile(jobs[i].tmp) != readFile(orig)) ++bad;
        }
    }
    CHECK_EQ(bad, 0);
    Counts c{putsAfterStore, s.gets, s.ranges, s.tails, s.lists};
    std::vector<FileStore::RestoreJob> all;
    for (size_t i = 0; i < names.size(); i += 2) all.push_back({&recipes[names[i]], out / (names[i] + ".all")});
    s.gets = s.ranges = 0;
    auto st2 = fsr.restoreMany(all);
    for (auto &x : st2) CHECK(x.ok());
    c.gets += 1000 * s.gets;
    c.ranges += 1000 * s.ranges;
    fs::remove_all(src);
    fs::remove_all(out);
    return c;
}
}  // namespace

TEST(sealed_restore_many_makes_the_same_requests_as_plain) {
    Drive d;
    Counts plain = runShape(nullptr, "sealed-shape-plain");
    Counts sealed = runShape(&d.dc, "sealed-shape-sealed");
    CHECK(plain.puts >= 1);
    CHECK_EQ(sealed.puts, plain.puts);
    CHECK_EQ(sealed.gets, plain.gets);
    CHECK_EQ(sealed.ranges, plain.ranges);
    CHECK_EQ(sealed.tails, plain.tails);
}

SLOW_TEST(sealed_speed_line_200_mb_plain_and_sealed) {
    fs::path src = freshDir("sealed-speed-src");
    writeFile(src / "big", randomBytes(81, size_t(200) << 20));
    using Clock = std::chrono::steady_clock;
    Drive d;
    for (int sealed = 0; sealed < 2; ++sealed) {
        fs::path bucket = freshDir(sealed ? "sealed-speed-b1" : "sealed-speed-b0"), out = freshDir(sealed ? "sealed-speed-o1" : "sealed-speed-o0");
        FolderStore store(bucket);
        PieceIndex idx;
        FileStore f(store, idx, kPackTarget, sealed ? &d.dc : nullptr);
        auto t0 = Clock::now();
        auto r = f.storeFile(src / "big");
        CHECK(r.ok() && f.flush().ok());
        auto t1 = Clock::now();
        CHECK(f.restoreFile(r.value, out / "big").ok());
        auto t2 = Clock::now();
        CHECK(readFile(src / "big") == readFile(out / "big"));
        std::printf("speed: %s 200 MB store %.2f s, restore %.2f s\n", sealed ? "sealed" : "plain",
                    std::chrono::duration<double>(t1 - t0).count(), std::chrono::duration<double>(t2 - t1).count());
        fs::remove_all(bucket);
        fs::remove_all(out);
    }
    fs::remove_all(src);
}

namespace {

void le(Bytes &b, uint64_t v, int n) { for (int i = 0; i < n; ++i) b.push_back(uint8_t(v >> (8 * i))); }

// The pack's own trailer bytes with another count or offset (same magic, same version).
Bytes retrailer(const Bytes &pack, uint64_t indexOffset, uint32_t count) {
    Bytes t(pack.end() - long(kPackTrailerSize), pack.end());
    for (int i = 0; i < 8; ++i) t[size_t(i)] = uint8_t(indexOffset >> (8 * i));
    for (int i = 0; i < 4; ++i) t[8 + size_t(i)] = uint8_t(count >> (8 * i));
    return t;
}

}  // namespace

TEST(sealed_the_index_is_bound_to_its_label_offset_and_count) {
    fs::path dir = freshDir("sealed-ad");
    Drive d;
    MemStore bucket;
    writeFile(dir / "a", randomBytes(61, 5000));
    PieceIndex ia;
    Recipe ra = storeOne(bucket, ia, &d.dc, dir / "a");
    PieceLocation la;
    CHECK(ia.find(ra.pieces[0].fp, la));
    const Bytes obj = bucket.objects[la.packKey];
    PackTrailer tr;
    CHECK(parseTrailer(Bytes(obj.end() - long(kPackTrailerSize), obj.end()), obj.size(), tr, &d.dc).ok());
    const Bytes blob(obj.begin() + long(tr.indexOffset), obj.end() - long(kPackTrailerSize));
    const std::string label = "JDPACKIX";
    auto ad = [&](bool withOffset, uint64_t offset, bool withCount, uint32_t count) {
        Bytes a(label.begin(), label.end());
        if (withOffset) le(a, offset, 8);
        if (withCount) le(a, count, 4);
        return a;
    };
    // The documented layout: the label, the 8-byte index offset, the 4-byte count.
    CHECK(open(d.ring, Purpose::Pieces, blob, ad(true, tr.indexOffset, true, tr.count)).ok());
    CHECK(!open(d.ring, Purpose::Pieces, blob, ad(false, 0, true, tr.count)).ok());              // no offset
    CHECK(!open(d.ring, Purpose::Pieces, blob, ad(true, tr.indexOffset, false, 0)).ok());        // no count
    CHECK(!open(d.ring, Purpose::Pieces, blob, ad(true, tr.indexOffset + 1, true, tr.count)).ok());
    CHECK(!open(d.ring, Purpose::Pieces, blob, ad(true, tr.indexOffset, true, tr.count + 1)).ok());
    fs::remove_all(dir);
}

TEST(sealed_an_index_copied_onto_another_pack_with_the_same_count_is_refused) {
    fs::path dir = freshDir("sealed-splice");
    Drive d;
    MemStore bucket;
    writeFile(dir / "x", randomBytes(62, 1000));
    writeFile(dir / "y", randomBytes(63, 3000));
    PieceIndex ix, iy;
    Recipe rx = storeOne(bucket, ix, &d.dc, dir / "x");
    Recipe ry = storeOne(bucket, iy, &d.dc, dir / "y");
    PieceLocation lx, ly;
    CHECK(ix.find(rx.pieces[0].fp, lx));
    CHECK(iy.find(ry.pieces[0].fp, ly));
    const Bytes px = bucket.objects[lx.packKey], py = bucket.objects[ly.packKey];
    PackTrailer tx, ty;
    CHECK(parseTrailer(Bytes(px.end() - long(kPackTrailerSize), px.end()), px.size(), tx, &d.dc).ok());
    CHECK(parseTrailer(Bytes(py.end() - long(kPackTrailerSize), py.end()), py.size(), ty, &d.dc).ok());
    CHECK_EQ(tx.count, ty.count);
    CHECK(tx.indexOffset < ty.indexOffset);  // x's entries lie inside y's data area
    // y's data and trailer with x's sealed index in between.
    Bytes spliced(py.begin(), py.begin() + long(ty.indexOffset));
    spliced.insert(spliced.end(), px.begin() + long(tx.indexOffset), px.end() - long(kPackTrailerSize));
    spliced.insert(spliced.end(), py.end() - long(kPackTrailerSize), py.end());
    const std::string key = packKeyFor(spliced);
    bucket.objects[key] = spliced;
    auto r = readPackIndex(bucket, key, &d.dc);
    CHECK(!r.ok());
    CHECK_EQ(r.status.code, Status::Corrupt);
    // The untouched packs still read.
    CHECK(readPackIndex(bucket, ly.packKey, &d.dc).ok());
    fs::remove_all(dir);
}

TEST(sealed_the_index_length_checks_each_refuse_their_own_case) {
    Drive d;
    const uint64_t sealOnly = kSealOverhead;
    PackTrailer tr;
    auto parse = [&](uint64_t indexOffset, uint32_t count, uint64_t room) {
        // The magic and version are a real pack's own; only the offset and count change.
        static Bytes real;
        if (real.empty()) {
            fs::path dir = freshDir("sealed-len");
            MemStore bucket;
            PieceIndex idx;
            writeFile(dir / "a", randomBytes(64, 500));
            Recipe r = storeOne(bucket, idx, &d.dc, dir / "a");
            PieceLocation l;
            idx.find(r.pieces[0].fp, l);
            const Bytes &o = bucket.objects[l.packKey];
            real.assign(o.end() - long(kPackTrailerSize), o.end());
            fs::remove_all(dir);
        }
        Bytes full = retrailer(real, indexOffset, count);
        return parseTrailer(full, indexOffset + room + kPackTrailerSize, tr, &d.dc);
    };
    CHECK(parse(100, 3, 3 * kPackEntrySize + sealOnly).ok());
    Status shortRoom = parse(100, 0, sealOnly - 1);
    CHECK_EQ(shortRoom.code, Status::Corrupt);
    CHECK(shortRoom.message.find("index is too short") != std::string::npos);
    Status tooMany = parse(100, 4, 3 * kPackEntrySize + sealOnly);
    CHECK_EQ(tooMany.code, Status::Corrupt);
    CHECK(tooMany.message.find("entry count too large") != std::string::npos);
    Status mismatch = parse(100, 2, 3 * kPackEntrySize + sealOnly);  // room for 3, count 2: a gap
    CHECK_EQ(mismatch.code, Status::Corrupt);
    CHECK(mismatch.message.find("does not match count") != std::string::npos);
    Status slack = parse(100, 3, 3 * kPackEntrySize + sealOnly + 5);
    CHECK_EQ(slack.code, Status::Corrupt);
    CHECK(slack.message.find("does not match count") != std::string::npos);
    // parseIndex also wants exactly the bytes the trailer says.
    PackTrailer good;
    good.version = kPackVersionSealed;
    good.count = 1;
    good.indexOffset = 100;
    good.indexBytes = kPackEntrySize + sealOnly;
    std::vector<PackEntry> out;
    Status wrongSize = parseIndex(Bytes(good.indexBytes - 1, 0), good, out, &d.dc);
    CHECK_EQ(wrongSize.code, Status::Corrupt);
    CHECK(wrongSize.message.find("index size") != std::string::npos);
}

// The size guess used to choose between one whole-pack read and piece ranges must be exact for both kinds of drive: a sealed pack's index
// carries kSealOverhead more bytes (seed 8023: a guess 48 bytes short read a pack whole with just under half of it wanted).
TEST(sealed_pack_size_estimate_is_the_object_size) {
    fs::path dir = freshDir("sealed-size");
    writeFile(dir / "a", randomBytes(7, 5000));
    writeFile(dir / "b", randomBytes(8, 3000));
    for (int sealed = 0; sealed < 2; ++sealed) {
        Drive d;
        MemStore bucket;
        PieceIndex idx;
        FileStore f(bucket, idx, kPackTarget, sealed ? &d.dc : nullptr);
        CHECK(f.storeFile(dir / "a").ok() && f.storeFile(dir / "b").ok() && f.flush().ok());
        const auto keys = packKeys(bucket);
        CHECK(!keys.empty());
        for (const std::string &k : keys) {
            auto obj = bucket.get(k);
            CHECK(obj.ok());
            CHECK_EQ(idx.packSizeEstimate(k, sealed != 0), uint64_t(obj.value.size()));
            // and the same from an index rebuilt from the bucket alone
            PieceIndex fresh;
            CHECK(fresh.rebuild(bucket, nullptr, sealed ? &d.dc : nullptr).ok());
            CHECK_EQ(fresh.packSizeEstimate(k, sealed != 0), uint64_t(obj.value.size()));
        }
    }
    fs::remove_all(dir);
}
