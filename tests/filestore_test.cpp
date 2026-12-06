#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <random>
#include "check.h"
#include "filestore.h"
#include "folderstore.h"
#include "memstore.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const char *name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

// Bytes from a fixed seed. Uses the engine's raw output only, which is the
// same on every compiler (the distributions in <random> are not).
Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v = g();
        for (int k = 0; k < 8; ++k) b[i + size_t(k)] = uint8_t(v >> (8 * k));
    }
    for (; i < n; ++i) b[i] = uint8_t(g());
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    fs::create_directories(p.parent_path());
    std::ofstream o(p, std::ios::binary);
    if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
}

bool sameContents(const fs::path &a, const fs::path &b) {
    std::error_code ec;
    if (fs::file_size(a, ec) != fs::file_size(b, ec)) return false;
    std::ifstream x(a, std::ios::binary), y(b, std::ios::binary);
    Bytes bx(1 << 20), by(1 << 20);
    while (x && y) {
        x.read(reinterpret_cast<char *>(bx.data()), std::streamsize(bx.size()));
        y.read(reinterpret_cast<char *>(by.data()), std::streamsize(by.size()));
        if (x.gcount() != y.gcount()) return false;
        if (!std::equal(bx.begin(), bx.begin() + x.gcount(), by.begin())) return false;
    }
    return true;
}

// A tree with a fixed seed: a few thousand small files (some empty) in nested
// folders, one 40 MB file, and two identical 5 MB files.
std::vector<std::string> makeTree(const fs::path &root, int smallFiles) {
    std::mt19937_64 g(424242);
    std::vector<std::string> names;
    for (int i = 0; i < smallFiles; ++i) {
        size_t size = (i % 20 == 0) ? 0 : 1 + size_t(g() % 30000);
        std::string name = "d" + std::to_string(i % 37) + "/s" + std::to_string(i % 5) + "/f" + std::to_string(i) + ".dat";
        writeFile(root / name, randomBytes(1000 + uint64_t(i), size));
        names.push_back(name);
    }
    writeFile(root / "big/forty.bin", randomBytes(40, 40u << 20));
    Bytes five = randomBytes(5, 5u << 20);
    writeFile(root / "big/five-a.bin", five);
    writeFile(root / "big/five-b.bin", five);
    for (const char *n : {"big/forty.bin", "big/five-a.bin", "big/five-b.bin"}) names.push_back(n);
    return names;
}

Status storeAll(FileStore &fsr, const fs::path &root, const std::vector<std::string> &names,
                std::map<std::string, Recipe> &recipes) {
    for (auto &n : names) {
        auto r = fsr.storeFile(root / n);
        if (!r.ok()) return r.status;
        recipes[n] = r.value;
    }
    return fsr.flush();
}

size_t leftoversIn(const fs::path &dir) {
    size_t n = 0;
    std::error_code ec;
    for (auto &e : fs::recursive_directory_iterator(dir, ec)) {
        (void)e;
        ++n;
    }
    return n;
}

}  // namespace

namespace {
void treeRoundTripDedupAndRebuild(int smallFiles) {
    fs::path src = freshDir("fs-src"), out = freshDir("fs-out"), bucket = freshDir("fs-bucket");
    auto names = makeTree(src, smallFiles);
    FolderStore store(bucket);
    CountingStore counted(store);
    PieceIndex index;
    FileStore fsr(counted, index);
    std::map<std::string, Recipe> recipes;
    CHECK(storeAll(fsr, src, names, recipes).ok());
    CHECK(counted.puts >= 1);
    std::printf("filestore: %zu files stored in %d packs, %zu distinct pieces\n", names.size(), counted.puts.load(), index.size());

    // every file comes back byte for byte
    int bad = 0;
    for (auto &n : names) {
        Status st = fsr.restoreFile(recipes[n], out / n);
        if (!st.ok() || !sameContents(src / n, out / n)) {
            if (++bad < 4) jdtest::fail(__FILE__, __LINE__, "file differs after restore: " + n + " " + st.message);
        }
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(recipes["big/forty.bin"].size, uint64_t(40) << 20);
    CHECK_EQ(recipes["d0/s0/f0.dat"].size, uint64_t(0));  // an empty file has no pieces
    CHECK(recipes["d0/s0/f0.dat"].pieces.empty());
    CHECK(fs::exists(out / "d0/s0/f0.dat") && fs::file_size(out / "d0/s0/f0.dat") == 0);

    // the two identical files are one set of pieces
    const Recipe &a = recipes["big/five-a.bin"], &b = recipes["big/five-b.bin"];
    CHECK_EQ(a.pieces.size(), b.pieces.size());
    CHECK(a.pieces.size() >= 2);
    for (size_t i = 0; i < a.pieces.size() && i < b.pieces.size(); ++i) CHECK(a.pieces[i].fp == b.pieces[i].fp);
    size_t totalPieces = 0;
    for (auto &kv : recipes) totalPieces += kv.second.pieces.size();
    CHECK_EQ(index.size(), totalPieces - a.pieces.size());  // everything else is distinct random data

    // storing the whole tree again puts nothing
    int putsBefore = counted.puts;
    std::map<std::string, Recipe> again;
    CHECK(storeAll(fsr, src, names, again).ok());
    CHECK_EQ(counted.puts, putsBefore);
    for (auto &n : names) CHECK(again[n].pieces.size() == recipes[n].pieces.size() && again[n].size == recipes[n].size);
    // a second computer, which has only the bucket: also puts nothing
    PieceIndex index2;
    CHECK(index2.rebuild(counted).ok());
    CHECK_EQ(index2.size(), index.size());
    FileStore other(counted, index2);
    std::map<std::string, Recipe> third;
    CHECK(storeAll(other, src, names, third).ok());
    CHECK_EQ(counted.puts, putsBefore);

    // the rebuilt index restores the same files
    fs::path out2 = freshDir("fs-out2");
    bad = 0;
    for (size_t i = 0; i < names.size(); ++i) {  // every 7th small file and all the big ones (each restore syncs the disk)
        const std::string &n = names[i];
        if (i % 7 != 0 && i + 3 < names.size()) continue;
        if (!other.restoreFile(third[n], out2 / n).ok() || !sameContents(src / n, out2 / n)) ++bad;
    }
    CHECK_EQ(bad, 0);
    fs::remove_all(src);
    fs::remove_all(out);
    fs::remove_all(out2);
    fs::remove_all(bucket);
}
}  // namespace

TEST(filestore_tree_round_trip_dedup_and_rebuild) { treeRoundTripDedupAndRebuild(300); }
SLOW_TEST(filestore_slow_tree_of_3000_small_files_round_trip) { treeRoundTripDedupAndRebuild(3000); }

TEST(filestore_few_requests_for_many_small_files) {
    fs::path src = freshDir("fs-many");
    std::mt19937_64 g(99);
    std::vector<std::string> names;
    uint64_t total = 0;
    for (int i = 0; i < 5000; ++i) {
        size_t size = 1024 + size_t(g() % (19 * 1024 + 1));
        std::string n = "d" + std::to_string(i % 50) + "/f" + std::to_string(i);
        writeFile(src / n, randomBytes(50000 + uint64_t(i), size));
        names.push_back(n);
        total += size;
    }
    MemStore mem;
    CountingStore s(mem);
    PieceIndex index;
    FileStore fsr(s, index);
    std::map<std::string, Recipe> recipes;
    CHECK(storeAll(fsr, src, names, recipes).ok());
    std::printf("requests: 5000 files, %llu KB, stored with %d puts\n", (unsigned long long)(total / 1024), s.puts.load());
    CHECK(s.puts < 20);
    CHECK(s.puts >= 1);
    CHECK_EQ(s.gets, 0);
    // and a sample restores, from the packs, with one range request per piece
    fs::path out = freshDir("fs-many-out");
    s.ranges = 0;
    size_t pieces = 0;
    int bad = 0;
    for (size_t i = 0; i < names.size(); i += 10) {  // a sample: each restore syncs the disk
        const std::string &n = names[i];
        pieces += recipes[n].pieces.size();
        if (!fsr.restoreFile(recipes[n], out / n).ok() || !sameContents(src / n, out / n)) ++bad;
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(size_t(s.ranges), pieces);
    fs::remove_all(src);
    fs::remove_all(out);
}

TEST(filestore_damaged_pack_leaves_no_file) {
    fs::path src = freshDir("fs-dmg-src"), bucket = freshDir("fs-dmg-bucket"), out = freshDir("fs-dmg-out");
    writeFile(src / "f", randomBytes(31, 3u << 20));
    FolderStore store(bucket);
    PieceIndex index;
    FileStore fsr(store, index);
    auto r = fsr.storeFile(src / "f");
    CHECK(r.ok());
    CHECK(fsr.flush().ok());
    Recipe recipe = r.value;
    auto keys = store.list("packs/", "", 10).value;
    CHECK_EQ(keys.size(), size_t(1));
    fs::path packFile = bucket / keys[0];
    CHECK(fsr.restoreFile(recipe, out / "ok").ok());
    CHECK(sameContents(src / "f", out / "ok"));
    fs::remove(out / "ok");

    Bytes good = store.get(keys[0]).value;
    // one flipped byte in the middle of the data, so the last piece is fine
    // and the failure comes after good pieces were already written
    Bytes bad = good;
    bad[good.size() / 2] ^= 0x01;
    CHECK(store.put(keys[0], bad).ok());
    Status st = fsr.restoreFile(recipe, out / "target");
    CHECK(st.code == Status::Corrupt);
    CHECK(!fs::exists(out / "target"));
    CHECK_EQ(leftoversIn(out), size_t(0));  // not even a temporary file

    // an older file already at the target is left alone
    writeFile(out / "target", Bytes{1, 2, 3});
    CHECK(!fsr.restoreFile(recipe, out / "target").ok());
    CHECK_EQ(fs::file_size(out / "target"), uintmax_t(3));
    fs::remove(out / "target");

    // truncated pack
    Bytes cut(good.begin(), good.begin() + long(good.size() / 3));
    CHECK(store.put(keys[0], cut).ok());
    CHECK(!fsr.restoreFile(recipe, out / "target").ok());
    CHECK(!fs::exists(out / "target"));
    CHECK_EQ(leftoversIn(out), size_t(0));

    // pack gone
    CHECK(store.remove(keys[0]).ok());
    CHECK(fsr.restoreFile(recipe, out / "target").code == Status::NotFound);
    CHECK(!fs::exists(out / "target"));
    CHECK_EQ(leftoversIn(out), size_t(0));

    // and a repaired bucket restores again
    CHECK(store.put(keys[0], good).ok());
    CHECK(fsr.restoreFile(recipe, out / "target").ok());
    CHECK(sameContents(src / "f", out / "target"));
    fs::remove_all(src);
    fs::remove_all(bucket);
    fs::remove_all(out);
}

TEST(filestore_refuses_a_false_recipe) {
    fs::path src = freshDir("fs-rec-src"), out = freshDir("fs-rec-out");
    writeFile(src / "f", randomBytes(8, 600000));
    MemStore mem;
    PieceIndex index;
    FileStore fsr(mem, index);
    auto r = fsr.storeFile(src / "f");
    CHECK(r.ok() && fsr.flush().ok());
    const Recipe good = r.value;
    auto expectRefused = [&](const char *what, const Recipe &rc) {
        Status st = fsr.restoreFile(rc, out / "t");
        if (st.ok() || fs::exists(out / "t") || leftoversIn(out) != 0)
            jdtest::fail(__FILE__, __LINE__, std::string("false recipe accepted: ") + what);
    };
    { Recipe x = good; x.size += 1; expectRefused("size too big", x); }
    { Recipe x = good; x.size -= 1; expectRefused("size too small", x); }
    { Recipe x = good; x.pieces[0].length += 1; expectRefused("length differs from the index", x); }
    { Recipe x = good; x.pieces[0].length = 0xFFFFFFFFu; x.size = 0xFFFFFFFFull; expectRefused("huge length", x); }
    { Recipe x = good; x.pieces[0].fp[0] ^= 1; expectRefused("unknown piece", x); }
    { Recipe x = good; x.pieces.push_back(x.pieces[0]); expectRefused("extra piece", x); }
    { Recipe x = good; x.pieces.clear(); expectRefused("no pieces, size says more", x); }
    { Recipe x; x.size = 0; x.pieces = good.pieces; expectRefused("size says empty, pieces say more", x); }
    { Recipe x = good; x.pieces.push_back(RecipePiece{x.pieces[0].fp, 0xFFFFFFFFu}); x.size = UINT64_MAX; expectRefused("sizes that wrap", x); }
    CHECK(fsr.restoreFile(good, out / "t").ok());
    fs::remove_all(src);
    fs::remove_all(out);
}

TEST(filestore_unreadable_source) {
    fs::path src = freshDir("fs-nosrc");
    MemStore mem;
    PieceIndex index;
    FileStore fsr(mem, index);
    CHECK(!fsr.storeFile(src / "missing").ok());
    CHECK(!fsr.storeFile(src).ok());  // a folder is not a file
    // and a failure does not disturb the next file
    writeFile(src / "ok", randomBytes(1, 1000));
    CHECK(fsr.storeFile(src / "ok").ok());
    fs::remove_all(src);
}

SLOW_TEST(filestore_speed_line) {
    fs::path src = freshDir("fs-speed-src"), bucket = freshDir("fs-speed-bucket"), out = freshDir("fs-speed-out");
    writeFile(src / "forty", randomBytes(40, 40u << 20));
    FolderStore store(bucket);
    PieceIndex index;
    FileStore fsr(store, index);
    using Clock = std::chrono::steady_clock;
    auto t0 = Clock::now();
    auto r = fsr.storeFile(src / "forty");
    CHECK(r.ok() && fsr.flush().ok());
    auto t1 = Clock::now();
    CHECK(fsr.restoreFile(r.value, out / "forty").ok());
    auto t2 = Clock::now();
    CHECK(sameContents(src / "forty", out / "forty"));
    double store_s = std::chrono::duration<double>(t1 - t0).count();
    double restore_s = std::chrono::duration<double>(t2 - t1).count();
    std::printf("speed: store 40 MB %.0f MB/s, restore %.0f MB/s (folder bucket; Release build only means anything)\n",
                40 / store_s, 40 / restore_s);
    fs::remove_all(src);
    fs::remove_all(bucket);
    fs::remove_all(out);
}

namespace {
struct ManyRig {
    fs::path src = freshDir("fs-many-src"), out = freshDir("fs-many-out2");
    MemStore mem;
    CountingStore counted{mem};
    PieceIndex index;
    FileStore fsr{counted, index};
    std::vector<std::string> names;
    std::map<std::string, Recipe> recipes;
    ManyRig() {
        for (int i = 0; i < 30; ++i) names.push_back("f" + std::to_string(i));
        names.push_back("big");
        for (int i = 0; i < 30; ++i) writeFile(src / names[size_t(i)], randomBytes(700 + uint64_t(i), 10000));
        writeFile(src / "big", randomBytes(777, 1000000));
        CHECK(storeAll(fsr, src, names, recipes).ok());
        counted.gets = counted.ranges = 0;
    }
    ~ManyRig() {
        fs::remove_all(src);
        fs::remove_all(out);
    }
    std::vector<Status> restore(const std::vector<std::string> &which) {
        std::vector<FileStore::RestoreJob> jobs;
        for (const std::string &n : which) jobs.push_back({&recipes[n], out / n});
        return fsr.restoreMany(jobs);
    }
};
}  // namespace

TEST(filestore_restore_many_uses_ranges_when_little_is_wanted_and_merges_close_ones) {
    ManyRig r;
    auto st = r.restore({"f0", "f1", "f2", "f20"});
    for (const Status &s : st) CHECK(s.ok());
    CHECK_EQ(r.counted.gets, 0);
    CHECK_EQ(r.counted.ranges, 1);  // f0 to f2 touch, and f20 lies 170 KB on (under 256 KB): one request for all
    CHECK_EQ(r.counted.tails, 0);   // the index is known: no trailer or index is read
    for (const char *n : {"f0", "f1", "f2", "f20"}) CHECK(sameContents(r.src / n, r.out / n));
}

namespace {
// One pack of three 40 KB files with fillers between them (150 KB and 300 KB), then two of 7 and 8 MB (one pack, 15.6 MB).
struct GapRig {
    fs::path src = freshDir("fs-gap-src"), out = freshDir("fs-gap-out");
    MemStore mem;
    CountingStore counted{mem};
    PieceIndex index;
    FileStore fsr{counted, index};
    std::map<std::string, Recipe> recipes;
    GapRig() {
        const std::vector<std::pair<std::string, size_t>> files = {
            {"a", 40000}, {"gap1", 150000}, {"c", 40000}, {"gap2", 300000}, {"e", 40000}, {"rest1", 7000000}, {"rest2", 8000000}};
        std::vector<std::string> names;
        uint64_t seed = 9100;
        for (const auto &f : files) {
            writeFile(src / f.first, randomBytes(seed++, f.second));
            names.push_back(f.first);
        }
        CHECK(storeAll(fsr, src, names, recipes).ok());
        counted.gets = counted.ranges = counted.tails = 0;
        counted.bytesGot = 0;
    }
    ~GapRig() {
        fs::remove_all(src);
        fs::remove_all(out);
    }
    std::vector<Status> restore(const std::vector<std::string> &which) {
        std::vector<FileStore::RestoreJob> jobs;
        for (const std::string &n : which) jobs.push_back({&recipes[n], out / n});
        return fsr.restoreMany(jobs);
    }
};
}  // namespace

TEST(filestore_restore_many_merges_ranges_under_256_kb_apart_and_not_further) {
    GapRig r;
    for (const Status &s : r.restore({"a", "c"})) CHECK(s.ok());
    CHECK_EQ(r.counted.ranges, 1);  // a and c are 150 KB apart: one request, not two
    CHECK(r.counted.bytesGot < 400000);  // and only those bytes, not the pack
    CHECK_EQ(r.counted.tails, 0);
    CHECK(sameContents(r.src / "a", r.out / "a") && sameContents(r.src / "c", r.out / "c"));
    r.counted.ranges = 0;
    r.counted.bytesGot = 0;
    for (const Status &s : r.restore({"c", "e"})) CHECK(s.ok());
    // c and e are 300 KB apart: two ranges, and two requests would cost more than the bytes between them: one
    // request for everything from c to e (not the pack: its index is known, and nothing after e is wanted)
    CHECK_EQ(r.counted.ranges, 1);
    CHECK_EQ(r.counted.tails, 0);  // no trailer or index asked for again
    CHECK_EQ(r.counted.bytesGot, 380000);  // c to e: 40 KB + 300 KB + 40 KB, nothing before c or after e, nothing of the index
    CHECK(sameContents(r.src / "e", r.out / "e"));
}

TEST(filestore_restore_many_gets_ranges_for_under_half_and_the_whole_pack_for_half_or_more) {
    GapRig r;
    for (const Status &s : r.restore({"a", "gap1", "c"})) CHECK(s.ok());  // 230 KB of 15.6 MB
    CHECK_EQ(r.counted.ranges, 1);
    CHECK(r.counted.bytesGot < 400000);
    r.counted.ranges = 0;
    r.counted.bytesGot = 0;
    for (const Status &s : r.restore({"rest1"})) CHECK(s.ok());  // 45%: more than a third, under a half
    CHECK_EQ(r.counted.ranges, 1);
    CHECK(r.counted.bytesGot < 8000000);
    r.counted.ranges = 0;
    r.counted.bytesGot = 0;
    for (const Status &s : r.restore({"rest1", "rest2"})) CHECK(s.ok());  // 96%
    CHECK_EQ(r.counted.ranges, 1);
    CHECK_EQ(r.counted.bytesGot, 15000000);  // all of rest1 and rest2 came, in one request, and not the 570 KB before them, nor the index or the trailer (the pack is more than 15.57 MB)
    CHECK_EQ(r.counted.tails, 0);
}

// Wanting three small files far apart in a small pack: three requests would cost more than the bytes between them
// (under 8 MB each).
TEST(filestore_restore_many_gets_a_small_pack_whole_rather_than_in_many_ranges) {
    fs::path src = freshDir("fs-worth-src"), out = freshDir("fs-worth-out");
    MemStore mem;
    CountingStore counted{mem};
    PieceIndex index;
    FileStore fsr{counted, index};
    std::vector<std::string> names;
    std::map<std::string, Recipe> recipes;
    for (int i = 0; i < 5; ++i) {
        names.push_back("w" + std::to_string(i));
        writeFile(src / names.back(), randomBytes(9300 + uint64_t(i), 100000));
        names.push_back("x" + std::to_string(i));
        writeFile(src / names.back(), randomBytes(9400 + uint64_t(i), 500000));
    }
    CHECK(storeAll(fsr, src, names, recipes).ok());
    counted.gets = counted.ranges = counted.tails = 0;
    counted.bytesGot = 0;
    std::vector<FileStore::RestoreJob> jobs;
    for (const char *n : {"w0", "w2", "w4"}) jobs.push_back({&recipes[n], out / n});  // 3 ranges, 300 KB of 3.1 MB
    for (const Status &s : fsr.restoreMany(jobs)) CHECK(s.ok());
    CHECK_EQ(counted.ranges, 1);
    CHECK_EQ(counted.bytesGot, 2500000);  // one request from the first piece wanted to the last (the pack is 3.1 MB), not the whole pack, nor the index or the trailer
    CHECK_EQ(counted.tails, 0);
    for (const char *n : {"w0", "w2", "w4"}) CHECK(sameContents(src / n, out / n));
    fs::remove_all(src);
    fs::remove_all(out);
}

// One 1 MB file in the middle of a big pack costs one ranged get of its own bytes, whether the pack target is 16 or 64 MB.
TEST(filestore_restoring_one_file_from_a_large_pack_reads_only_its_bytes) {
    for (size_t targetMb : {size_t(16), size_t(64)}) {
        fs::path src = freshDir("fs-big-src"), out = freshDir("fs-big-out");
        MemStore mem;
        CountingStore counted{mem};
        PieceIndex index;
        FileStore fsr{counted, index, targetMb << 20};
        std::vector<std::string> names;
        std::map<std::string, Recipe> recipes;
        for (int i = 0; i < 56; ++i) {
            names.push_back("m" + std::to_string(i));
            writeFile(src / names.back(), randomBytes(9500 + uint64_t(i), 1000000));
        }
        CHECK(storeAll(fsr, src, names, recipes).ok());
        size_t packs = 0;
        for (const auto &kv : mem.objects) packs += kv.first.compare(0, 6, "packs/") == 0;
        CHECK_EQ(packs, targetMb == 16 ? size_t(4) : size_t(1));  // 56 MB: 16 MB packs hold 17 files each, a 64 MB pack all
        counted.gets = counted.ranges = counted.tails = 0;
        counted.bytesGot = 0;
        std::vector<FileStore::RestoreJob> jobs;
        jobs.push_back({&recipes["m30"], out / "m30"});
        for (const Status &st : fsr.restoreMany(jobs)) CHECK(st.ok());
        CHECK_EQ(counted.gets, 0);
        CHECK_EQ(counted.ranges, 1);
        CHECK_EQ(counted.bytesGot.load(), uint64_t(1000000));
        CHECK(sameContents(src / "m30", out / "m30"));
        fs::remove_all(src);
        fs::remove_all(out);
    }
}

TEST(filestore_restore_many_checks_every_piece_and_fails_only_the_damaged_file) {
    ManyRig r;
    auto keys = r.mem.list(kPackPrefix, "", 10);
    CHECK_EQ(keys.value.size(), size_t(1));
    auto pack = r.mem.get(keys.value[0]);
    PieceLocation where;
    CHECK(r.index.find(r.recipes["f5"].pieces[0].fp, where));
    pack.value[size_t(where.offset) + 3] ^= 0x55;
    CHECK(r.mem.put(keys.value[0], pack.value).ok());
    auto st = r.restore({"f4", "f5", "f6"});  // by ranges
    CHECK(st[0].ok() && st[2].ok());
    CHECK_EQ(int(st[1].code), int(Status::Corrupt));
    CHECK(!fs::exists(r.out / "f5"));
    CHECK(sameContents(r.src / "f4", r.out / "f4") && sameContents(r.src / "f6", r.out / "f6"));
    std::vector<std::string> all(r.names.begin(), r.names.end());
    auto st2 = r.restore(all);  // the whole pack
    int bad = 0;
    for (size_t i = 0; i < st2.size(); ++i) bad += st2[i].ok() ? 0 : 1;
    CHECK_EQ(bad, 1);
}

// A piece may be in two packs. When every location is on the bad list, each is looked at once more: a pack
// that was written again under its own name is good again, and the first one tried may still be rotten.
TEST(filestore_restore_many_tries_every_location_of_a_piece_whose_locations_are_all_bad) {
    fs::path dir = freshDir("fs_bad_locations");
    MemStore store;
    PieceIndex index;
    const Bytes data = randomBytes(5, 2000);  // one piece
    writeFile(dir / "src", data);
    Recipe recipe;
    {
        FileStore fsx(store, index);
        auto r = fsx.storeFile(dir / "src");
        CHECK(r.ok());
        recipe = r.value;
        CHECK(fsx.flush().ok());
    }
    CHECK_EQ(recipe.pieces.size(), size_t(1));
    PieceLocation first;
    CHECK(index.find(recipe.pieces[0].fp, first));
    // a second pack with the same piece, then the first one rots
    Bytes pack2 = data;  // with another piece after it, so that it is not the very same pack
    const Bytes other = randomBytes(6, 300);
    pack2.insert(pack2.end(), other.begin(), other.end());
    PackEntry e, e2;
    e.fp = recipe.pieces[0].fp;
    e.length = uint32_t(data.size());
    e2.fp = fingerprint(other.data(), other.size());
    e2.offset = data.size();
    e2.length = uint32_t(other.size());
    sealPack(pack2, {e, e2});
    const std::string key2 = packKeyFor(pack2);
    CHECK(store.put(key2, pack2).ok());
    index.add(e.fp, key2, 0, e.length);
    store.objects[first.packKey][10] ^= 0x40;
    index.markBad(e.fp, first.packKey);
    index.markBad(e.fp, key2);  // marked while it too was damaged; it has healed since
    FileStore fsx(store, index);
    std::vector<FileStore::RestoreJob> jobs;
    jobs.push_back({&recipe, dir / "out.part"});
    auto got = fsx.restoreMany(jobs);
    CHECK(got[0].ok());
    if (!got[0].ok()) std::printf("  restoreMany: %s\n", got[0].message.c_str());
    CHECK(sameContents(dir / "src", dir / "out.part"));
    CHECK(!index.isBad(e.fp, key2));   // it verified, so it is off the list
    CHECK(index.isBad(e.fp, first.packKey));
}

namespace {
// A pool that counts the jobs submitted and not yet waited for or discarded.
class CountingPool : public TransferPool {
public:
    explicit CountingPool(std::shared_ptr<TransferPool> inner) : in_(std::move(inner)) {}
    size_t workers() const override { return in_->workers(); }
    Ticket submit(std::function<void()> job) override {
        const int n = ++out;
        int p = peak.load();
        while (n > p && !peak.compare_exchange_weak(p, n)) {}
        return in_->submit(std::move(job));
    }
    void wait(Ticket t) override { in_->wait(t); --out; }
    void discard(Ticket t) override { in_->discard(t); --out; }
    std::atomic<int> out{0}, peak{0};

private:
    std::shared_ptr<TransferPool> in_;
};
}  // namespace

namespace {
// A store that notes how many requests are in it at once.
class ActiveStore : public ObjectStore {
public:
    explicit ActiveStore(ObjectStore &inner) : inner_(inner) {}
    std::atomic<int> active{0}, maxActive{0};
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { Enter in(*this); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { Enter in(*this); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { Enter in(*this); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    struct Enter {
        explicit Enter(ActiveStore &s) : s_(s) {
            const int now = ++s_.active;
            int seen = s_.maxActive;
            while (seen < now && !s_.maxActive.compare_exchange_weak(seen, now)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        ~Enter() { --s_.active; }
        ActiveStore &s_;
    };
    ObjectStore &inner_;
};

struct ParRig {
    fs::path src, out;
    MemStore mem;
    PieceIndex index;
    std::vector<std::string> names;
    std::map<std::string, Recipe> recipes;
    explicit ParRig(const std::string &tag, int count = 24, size_t size = 300000, size_t packTarget = 64 * 1024)
        : src(freshDir(("fs-par-src" + tag).c_str())), out(freshDir(("fs-par-out" + tag).c_str())) {
        for (int i = 0; i < count; ++i) names.push_back("f" + std::to_string(i));
        for (int i = 0; i < count; ++i) writeFile(src / names[size_t(i)], randomBytes(900 + uint64_t(i), size));
        FileStore w(mem, index, packTarget);
        CHECK(storeAll(w, src, names, recipes).ok());
    }
    std::vector<FileStore::RestoreJob> jobs() {
        std::vector<FileStore::RestoreJob> j;
        for (const std::string &n : names) j.push_back({&recipes[n], out / n});
        return j;
    }
    bool same() {
        for (const std::string &n : names)
            if (!sameContents(src / n, out / n)) return false;
        return true;
    }
    ~ParRig() {
        std::error_code ec;
        fs::remove_all(src, ec);
        fs::remove_all(out, ec);
    }
};
}  // namespace

TEST(restore_opens_and_writes_pieces_on_the_workers_and_holds_the_workers_worth_of_replies) {
    ParRig rig("1");
    ActiveStore store(rig.mem);
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(store, rig.index, 64 * 1024, nullptr, &pool);
    std::mutex m;
    std::set<std::thread::id> openedOn, writtenOn;
    size_t opened = 0;
    FileStore::Probe probe;
    // The first worker to open (and to write) waits, a few seconds at most, until a second worker has too, so that
    // "on at least two workers" is forced by the order of events and not by how the threads are scheduled.
    auto meet = [&](std::set<std::thread::id> &on) {
        std::unique_lock<std::mutex> l(m);
        on.insert(std::this_thread::get_id());
        for (int i = 0; i < 3000 && on.size() < 2; ++i) {
            l.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            l.lock();
        }
    };
    probe.opened = [&] { { std::lock_guard<std::mutex> l(m); ++opened; } meet(openedOn); };
    probe.written = [&] { meet(writtenOn); };
    fsr.setProbe(probe);
    auto got = fsr.restoreMany(rig.jobs());
    for (const Status &s : got) CHECK(s.ok());
    CHECK(opened >= rig.names.size());
    CHECK(openedOn.count(std::this_thread::get_id()) == 0);   // every piece was opened on a worker
    CHECK(openedOn.size() >= 2);
    CHECK(writtenOn.count(std::this_thread::get_id()) == 0);  // and written there: the caller only takes the fetches in
    CHECK(writtenOn.size() >= 2);
    CHECK(store.maxActive.load() <= 4);                       // at most the workers' worth of replies held
    CHECK_EQ(pool.out.load(), 0);
    CHECK(rig.same());
}

TEST(two_workers_write_into_files_at_the_same_moment) {
    ParRig rig("2");
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(rig.mem, rig.index, 64 * 1024, nullptr, &pool);
    std::atomic<int> inside{0}, most{0};
    std::atomic<bool> first{true};
    FileStore::Probe probe;
    probe.written = [&] {
        const int now = ++inside;
        int seen = most;
        while (seen < now && !most.compare_exchange_weak(seen, now)) {}
        if (first.exchange(false)) {  // the first writer waits (a few seconds at most) for a second one to come
            for (int i = 0; i < 3000 && inside.load() < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        --inside;
    };
    fsr.setProbe(probe);
    for (const Status &s : fsr.restoreMany(rig.jobs())) CHECK(s.ok());
    CHECK(most.load() >= 2);
    CHECK(rig.same());
}

namespace {
// A store that counts the requests for each key and how many are inside it at once. With `limit` set, a request
// waits (up to 3 s) until that many are inside it, unless too few requests are left to ever fill it: a pool that
// lets its window run dry makes the wait run out, which is counted.
class WindowStore : public ObjectStore {
public:
    WindowStore(ObjectStore &inner, size_t limit, size_t total, int delayMs) : inner_(inner), limit_(limit), total_(total), delayMs_(delayMs) {}
    std::atomic<int> maxActive{0}, timeouts{0};
    std::map<std::string, int> asked;
    std::vector<int> atStart;  // how many were inside when each request began
    std::vector<std::pair<std::chrono::steady_clock::time_point, int>> events;  // (time, inside) at each start and end
    std::atomic<uint64_t> bytes{0};
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { Enter in(*this, k); auto r = inner_.get(k); bytes += r.value.size(); return r; }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        Enter in(*this, k);
        auto r = inner_.getRange(k, o, l);
        bytes += r.value.size();
        return r;
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { Enter in(*this, k); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }
    size_t requests() { std::lock_guard<std::mutex> l(m_); return started_; }

private:
    struct Enter {
        Enter(WindowStore &s, const std::string &key) : s_(s) {
            std::unique_lock<std::mutex> lock(s_.m_);
            ++s_.asked[key];
            ++s_.started_;
            const int now = ++s_.active;
            if (now > s_.maxActive) s_.maxActive = now;
            s_.cv_.notify_all();
            if (s_.limit_ > 0) {
                auto full = [&] { return size_t(s_.active) >= s_.limit_ || s_.started_ + (s_.limit_ - size_t(s_.active)) > s_.total_; };
                if (!s_.cv_.wait_for(lock, std::chrono::seconds(3), full)) ++s_.timeouts;
            }
            s_.atStart.push_back(s_.active);
            s_.events.push_back({std::chrono::steady_clock::now(), s_.active});
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(s_.delayMs_));
        }
        ~Enter() {
            std::lock_guard<std::mutex> lock(s_.m_);
            --s_.active;
            s_.events.push_back({std::chrono::steady_clock::now(), s_.active});
            s_.cv_.notify_all();
        }
        WindowStore &s_;
    };
    ObjectStore &inner_;
    const size_t limit_, total_;
    const int delayMs_;
    std::mutex m_;
    std::condition_variable cv_;
    std::atomic<int> active{0};
    size_t started_ = 0;
};

size_t packsIn(MemStore &mem) {
    size_t n = 0;
    for (const auto &kv : mem.objects) n += kv.first.compare(0, 6, "packs/") == 0;
    return n;
}
uint64_t packBytesIn(MemStore &mem) {
    uint64_t n = 0;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) n += kv.second.size();
    return n;
}
}  // namespace

TEST(restore_stream_asks_for_each_pack_once_and_hands_files_over_in_groups) {
    ParRig rig("s1", 40, 1500000, 400 * 1024);
    const size_t packs = packsIn(rig.mem);
    std::printf("  %zu packs\n", packs);
    CHECK(packs >= 20);
    WindowStore store(rig.mem, 0, 0, 0);
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(store, rig.index, 64 * 1024, nullptr, &pool);
    FileStore::RestoreOptions o;
    o.groupSize = 3;
    std::vector<std::vector<size_t>> groups;
    std::set<size_t> seen;
    auto got = fsr.restoreStream(rig.jobs(), {}, o, [&](const std::vector<size_t> &part) {
        for (size_t j : part) {
            CHECK(seen.insert(j).second);  // a file is handed over once
            CHECK(sameContents(rig.src / rig.names[j], rig.out / rig.names[j]));  // finished and closed when it is handed over
        }
        groups.push_back(part);
        return true;
    });
    for (const Status &s : got) CHECK(s.ok());
    CHECK_EQ(seen.size(), rig.names.size());
    CHECK(groups.size() >= 8);
    CHECK(rig.same());
    CHECK_EQ(store.asked.size(), packs);
    for (const auto &kv : store.asked) CHECK_EQ(kv.second, 1);  // nothing fetched twice
    CHECK_EQ(store.requests(), packs);
    CHECK(store.bytes.load() <= packBytesIn(rig.mem) + packBytesIn(rig.mem) / 50);
    // the control: files restored three at a time, as a pull did before, ask for a pack that two groups share twice
    WindowStore control(rig.mem, 0, 0, 0);
    FileStore old(control, rig.index, 64 * 1024, nullptr, &pool);
    for (size_t at = 0; at < rig.names.size(); at += 3) {
        std::vector<FileStore::RestoreJob> part;
        const auto all = rig.jobs();
        for (size_t k = at; k < std::min(at + 3, all.size()); ++k) part.push_back({all[k].recipe, rig.out / ("again_" + rig.names[k])});
        for (const Status &s : old.restoreMany(part)) CHECK(s.ok());
    }
    CHECK(control.requests() > packs);
}

namespace {
// A store whose requests wait until the test lets each one go (by the number it was started as), and that counts
// how many are inside it. Nothing here depends on how fast the machine is.
class LatchStore : public ObjectStore {
public:
    explicit LatchStore(ObjectStore &inner) : inner_(inner) {}
    std::map<std::string, int> asked;
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { Hold h(*this, k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { Hold h(*this, k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { Hold h(*this, k); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }
    void let(size_t number) { std::lock_guard<std::mutex> l(m_); letGo_.insert(number); cv_.notify_all(); }
    void letAll() { std::lock_guard<std::mutex> l(m_); all_ = true; cv_.notify_all(); }
    // Waits (ten seconds at most) until `started` requests have begun and `inside` are in the store.
    bool settle(size_t started, int inside) {
        std::unique_lock<std::mutex> l(m_);
        return cv_.wait_for(l, std::chrono::seconds(10), [&] { return started_ == started && inside_ == inside; });
    }
    int mostInside() { std::lock_guard<std::mutex> l(m_); return most_; }

private:
    struct Hold {
        Hold(LatchStore &s, const std::string &key) : s_(s) {
            std::unique_lock<std::mutex> l(s_.m_);
            ++s_.asked[key];
            const size_t me = s_.started_++;
            s_.most_ = std::max(s_.most_, ++s_.inside_);
            s_.cv_.notify_all();
            s_.cv_.wait(l, [&] { return s_.all_ || s_.letGo_.count(me) != 0; });
        }
        ~Hold() {
            std::lock_guard<std::mutex> l(s_.m_);
            --s_.inside_;
            s_.cv_.notify_all();
        }
        LatchStore &s_;
    };
    ObjectStore &inner_;
    std::mutex m_;
    std::condition_variable cv_;
    std::set<size_t> letGo_;
    bool all_ = false;
    size_t started_ = 0;
    int inside_ = 0, most_ = 0;
};

// While the oldest request is held back for good, or the caller is held inside a hand-over, the connections stay
// full: each request that ends is replaced by the next one, however many have ended since the caller last took
// one in.
void connectionsStayFull(bool holdOldest, bool holdCaller, const char *tag) {
    const size_t conns = 4, steps = 40;
    ParRig rig(tag, 40, 1500000, 400 * 1024);
    CHECK(packsIn(rig.mem) > steps + 2 * conns + 10);
    LatchStore store(rig.mem);
    auto fetch = makeThreadPool(int(conns)), process = makeThreadPool(2);
    FileStore fsr(store, rig.index, 64 * 1024, nullptr, fetch.get());
    FileStore::RestoreOptions o;
    o.pool = fetch.get();
    o.process = process.get();
    o.connections = conns;
    o.groupSize = holdCaller ? 2 : 1000;
    std::mutex cbM;
    std::condition_variable cbCv;
    bool inHandOver = false, handOverOpen = false;
    std::vector<Status> got;
    std::thread run([&] {
        got = fsr.restoreStream(rig.jobs(), {}, o, [&](const std::vector<size_t> &) {
            std::unique_lock<std::mutex> l(cbM);
            inHandOver = true;
            cbCv.notify_all();
            cbCv.wait(l, [&] { return handOverOpen; });
            return true;
        });
    });
    // The window fills at once and never holds more than the limit.
    CHECK(store.settle(conns, int(conns)));
    size_t released = 0;
    bool stayed = true;
    for (size_t k = holdOldest ? 1 : 0; k < steps && stayed; ++k) {
        if (holdCaller && k == 12) {  // by now two files are done: the caller is inside its hand-over, and stays there
            std::unique_lock<std::mutex> l(cbM);
            CHECK(cbCv.wait_for(l, std::chrono::seconds(10), [&] { return inHandOver; }));
        }
        store.let(k);
        ++released;
        stayed = store.settle(conns + released, int(conns));  // the ended request was replaced: exactly the limit again
        CHECK(stayed);
    }
    CHECK_EQ(store.mostInside(), int(conns));
    {
        std::lock_guard<std::mutex> l(cbM);
        handOverOpen = true;
        cbCv.notify_all();
    }
    store.letAll();
    run.join();
    for (const Status &s : got) CHECK(s.ok());
    CHECK(rig.same());
    CHECK_EQ(store.mostInside(), int(conns));
    for (const auto &kv : store.asked) CHECK_EQ(kv.second, 1);
    CHECK_EQ(fsr.stats().peakFetching, uint64_t(conns));
}
}  // namespace

TEST(restore_stream_keeps_every_connection_busy_while_the_oldest_fetch_is_slow) {
    connectionsStayFull(true, false, "s2a");
}

TEST(restore_stream_keeps_every_connection_busy_while_the_caller_is_held_in_a_hand_over) {
    connectionsStayFull(false, true, "s2b");
}

TEST(restore_stream_busy_threads_stay_in_budget_while_more_fetches_are_in_flight) {
    for (int mode = 0; mode < 2; ++mode) {  // 0: a process pool of two, 1: the fetch threads themselves, two at a time
        ParRig rig("s3" + std::to_string(mode), 40, 1500000, 400 * 1024);
        // limit 3: a request waits until three are inside, so "more in flight than threads busy" is forced
        WindowStore store(rig.mem, 3, packsIn(rig.mem), 6);
        auto fetch = makeThreadPool(8), process = makeThreadPool(2);
        FileStore fsr(store, rig.index, 64 * 1024, nullptr, fetch.get());
        std::atomic<int> busy{0}, mostBusy{0};
        FileStore::Probe probe;
        probe.opened = [&] {
            const int now = ++busy;
            int seen = mostBusy;
            while (seen < now && !mostBusy.compare_exchange_weak(seen, now)) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            --busy;
        };
        fsr.setProbe(probe);
        FileStore::RestoreOptions o;
        o.pool = fetch.get();
        o.process = mode == 0 ? process.get() : nullptr;
        o.connections = 8;
        o.busy = 2;
        for (const Status &s : fsr.restoreStream(rig.jobs(), {}, o, nullptr)) CHECK(s.ok());
        CHECK(rig.same());
        CHECK(mostBusy.load() <= 2);
        CHECK(mostBusy.load() >= 1);
        CHECK(store.maxActive.load() > 2);                  // more requests in flight than threads busy
        CHECK(fsr.stats().peakBusy <= 2);
        CHECK(fsr.stats().peakFetching > 2);
        CHECK(fsr.stats().peakHeld <= 10);                  // connections + 2 replies
    }
}

TEST(restore_stream_holds_back_files_it_may_not_open_and_makes_them_in_a_later_pass) {
    for (size_t cap : {size_t(3), kMaxOpenFiles}) {
        ParRig rig("s4", 40, 1500000, 400 * 1024);
        WindowStore store(rig.mem, 0, 0, 0);
        CountingPool pool(makeThreadPool(4));
        FileStore fsr(store, rig.index, 64 * 1024, nullptr, &pool);
        auto jobs = rig.jobs();
        std::mt19937 g(5);  // the files in an order unlike the packs': every pack serves several files
        std::shuffle(jobs.begin(), jobs.end(), g);
        FileStore::RestoreOptions o;
        o.maxOpen = cap;
        for (const Status &s : fsr.restoreStream(jobs, {}, o, nullptr)) CHECK(s.ok());
        CHECK(rig.same());
        CHECK(fsr.stats().peakOpen <= cap);
        std::printf("  cap %zu: peak open %llu\n", cap, (unsigned long long)fsr.stats().peakOpen);
        if (cap == 3) CHECK(fsr.stats().peakOpen >= 1);
        else CHECK(fsr.stats().peakOpen > 3);  // the cap, not the data, kept it small
    }
    // Many files that finish together: each is one piece, so each is opened for its last piece only. Counted by the
    // hooks at the real opens and closes, not by the store's own accounting. With cap 3 the first file to open waits
    // (events: until a fourth is open; two seconds is only a way out for an engine that never lets a fourth open).
    for (size_t cap : {size_t(1), size_t(3), kMaxOpenFiles}) {
        ParRig rig("s4b", 80, 20000, 400 * 1024);
        CountingPool pool(makeThreadPool(4));
        FileStore fsr(rig.mem, rig.index, 64 * 1024, nullptr, &pool);
        std::mutex m;
        std::condition_variable cv;
        size_t now = 0, most = 0;
        bool released = false;
        FileStore::Probe probe;
        probe.tempOpened = [&] {
            std::unique_lock<std::mutex> lock(m);
            most = std::max(most, ++now);
            cv.notify_all();
            if (cap == 3 && !released) {
                cv.wait_for(lock, std::chrono::seconds(2), [&] { return most > cap; });
                released = true;
                cv.notify_all();
            }
        };
        probe.tempClosed = [&] {
            std::lock_guard<std::mutex> lock(m);
            --now;
        };
        fsr.setProbe(probe);
        FileStore::RestoreOptions o;
        o.maxOpen = cap;
        for (const Status &s : fsr.restoreStream(rig.jobs(), {}, o, nullptr)) CHECK(s.ok());
        CHECK(rig.same());
        CHECK(most >= 1);
        CHECK(most <= cap);
        CHECK(fsr.stats().peakOpen <= cap);
        std::printf("  small files, cap %zu: most open %zu, store's peak %llu\n", cap, most, (unsigned long long)fsr.stats().peakOpen);
    }
}

// A thread turned away from the one open place must not make the store's own count of open files read one too many
// (Nov 30: peakOpen was 2 with cap 1, about 1 run in 40, while the hooks saw never more than one real file open).
// The first turn-away is stretched, and the first open is held until it has begun, so the two overlap every run.
TEST(a_refused_open_does_not_raise_the_files_open_the_store_reports) {
    ParRig rig("s4c", 40, 20000, 400 * 1024);
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(rig.mem, rig.index, 64 * 1024, nullptr, &pool);
    std::mutex m;
    std::condition_variable cv;
    size_t now = 0, most = 0;
    bool refused = false, waited = false, stretched = false;
    FileStore::Probe probe;
    probe.tempOpened = [&] {
        std::unique_lock<std::mutex> lock(m);
        most = std::max(most, ++now);
        if (!waited) {
            waited = true;
            cv.wait_for(lock, std::chrono::seconds(2), [&] { return refused; });
        }
    };
    probe.tempClosed = [&] {
        std::lock_guard<std::mutex> lock(m);
        --now;
    };
    probe.slotRefused = [&] {
        {
            std::lock_guard<std::mutex> lock(m);
            refused = true;
            cv.notify_all();
            if (stretched) return;
            stretched = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    };
    fsr.setProbe(probe);
    FileStore::RestoreOptions o;
    o.maxOpen = 1;
    for (const Status &s : fsr.restoreStream(rig.jobs(), {}, o, nullptr)) CHECK(s.ok());
    CHECK(rig.same());
    CHECK(refused);
    CHECK(most == 1);
    CHECK(fsr.stats().peakOpen == 1);
}

// ---- a file keeps what was written into it, for the next call of the same pull

namespace {
// Files of two or three pieces, one piece to a pack. `idx` knows every pack but the ones named in `unknown`.
struct KeepRig : ParRig {
    CountingStore counted{mem};
    PieceIndex idx;
    explicit KeepRig(const std::string &tag, int count = 6) : ParRig(tag, count, 2500000, 64 * 1024) {}
    std::string packOf(const std::string &name, size_t piece) {
        const auto at = index.locations(recipes[name].pieces[piece].fp);
        CHECK(!at.empty());
        return at.empty() ? std::string() : at[0].packKey;
    }
    void learnAllBut(const std::set<std::string> &unknown) {
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 6, "packs/") == 0 && !unknown.count(kv.first)) CHECK(idx.addPack(counted, kv.first).ok());
        counted.gets = counted.ranges = 0;
        counted.bytesGot = 0;
    }
    uint64_t sizeOf(const std::string &name) { return fs::file_size(src / name); }
};
}  // namespace

// The last piece of f0 is in a pack the index does not know and that no hint names: f0 fails with NotFound after its
// other pieces were written, and the temporary file stays with a mask of them. The caller then learns the pack, and
// the next call fetches that one piece only. A stale temporary file, longer than the file, at another job's name is
// emptied as usual. Both files come out exactly right.
TEST(a_file_kept_for_a_second_call_is_not_fetched_again_and_a_stale_temp_elsewhere_is_emptied) {
    KeepRig rig("keep1");
    const std::string a = rig.names[0], b = rig.names[1], c = rig.names[2];
    CHECK(rig.recipes[a].pieces.size() >= 2);
    CHECK(rig.recipes[c].pieces.size() >= 2);
    const std::string lastA = rig.packOf(a, rig.recipes[a].pieces.size() - 1);
    const std::string lastC = rig.packOf(c, rig.recipes[c].pieces.size() - 1);
    CHECK(lastA != lastC);
    rig.learnAllBut({lastA, lastC});
    FileStore fs1(rig.counted, rig.idx);
    std::vector<char> mask;
    const std::vector<FileStore::Hint> hint = {{lastC, 0}};  // c's last piece comes with its pack read whole; a's is in none
    {
        std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}, {&rig.recipes[c], rig.out / c}};
        auto st = fs1.restoreStream(jobs, hint, FileStore::RestoreOptions(), nullptr);
        CHECK_EQ(int(st[0].code), int(Status::NotFound));
        CHECK(st[1].ok());
        CHECK(fs::exists(rig.out / a));  // kept for the next call
        CHECK(mask.size() > rig.recipes[a].pieces.size());  // a flag for each piece, then the tag of the recipe
        size_t have = 0;
        for (size_t i = 0; i < rig.recipes[a].pieces.size(); ++i) have += mask[i] != 0;
        CHECK_EQ(have, rig.recipes[a].pieces.size() - 1);
    }
    CHECK(rig.idx.addPack(rig.counted, lastA).ok());
    {  // a stale file, longer than b, at b's name
        std::ofstream(rig.out / b, std::ios::binary) << std::string(rig.sizeOf(b) + 5000, 'x');
        rig.counted.gets = rig.counted.ranges = 0;
        rig.counted.bytesGot = 0;
        std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}, {&rig.recipes[b], rig.out / b}};
        auto st = fs1.restoreStream(jobs, {}, FileStore::RestoreOptions(), nullptr);
        CHECK(st[0].ok());
        CHECK(st[1].ok());
        // what a had written is not fetched again: the bytes that came are b's, and a's last piece
        const uint64_t last = rig.recipes[a].pieces.back().length;
        CHECK(rig.counted.bytesGot <= rig.sizeOf(b) + last + 3 * 64 * 1024);
    }
    CHECK(sameContents(rig.src / a, rig.out / a));
    CHECK(sameContents(rig.src / b, rig.out / b));
    CHECK(sameContents(rig.src / c, rig.out / c));
}

// What a kept file's mask says is written must be on the disk. A close that fails (the buffered bytes of a small piece
// are written at the close) fails the file's write: the temporary file is removed, the mask is emptied, and the
// next call makes the whole file.
TEST(a_kept_file_whose_close_fails_is_not_kept_and_the_next_call_makes_it_whole) {
    KeepRig rig("keep3");
    const std::string a = rig.names[0];
    const std::string lastA = rig.packOf(a, rig.recipes[a].pieces.size() - 1);
    const std::string lastX = rig.packOf(rig.names[1], rig.recipes[rig.names[1]].pieces.size() - 1);
    rig.learnAllBut({lastA, lastX});  // (the hint names lastX, so a piece found in no known pack is looked for, not failed at once)
    FileStore fs1(rig.counted, rig.idx);
    FileStore::Probe probe;
    std::atomic<int> faults{0};
    probe.closeFault = [&](const std::string &path) {
        const bool mine = fs::path(path).filename() == a;
        faults += mine;
        return mine;
    };
    fs1.setProbe(probe);
    std::vector<char> mask;
    {
        std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}};
        auto st = fs1.restoreStream(jobs, {{lastX, 0}}, FileStore::RestoreOptions(), nullptr);
        CHECK(!st[0].ok());
        CHECK(faults.load() >= 1);
        CHECK(!fs::exists(rig.out / a));
        CHECK(mask.empty());
    }
    fs1.setProbe({});
    CHECK(rig.idx.addPack(rig.counted, lastA).ok());
    std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}};
    auto st = fs1.restoreStream(jobs, {}, FileStore::RestoreOptions(), nullptr);
    CHECK(st[0].ok());
    CHECK(sameContents(rig.src / a, rig.out / a));
}

namespace {
// Pass one of a file `a` whose last piece is in a pack the index does not know: a kept temporary file and its mask.
struct KeptA {
    KeepRig rig;
    std::string a, lastA;
    std::vector<char> mask;
    std::unique_ptr<FileStore> fs1;
    explicit KeptA(const char *tag) : rig(tag) {
        a = rig.names[0];
        lastA = rig.packOf(a, rig.recipes[a].pieces.size() - 1);
        const std::string lastX = rig.packOf(rig.names[1], rig.recipes[rig.names[1]].pieces.size() - 1);
        rig.learnAllBut({lastA, lastX});
        fs1.reset(new FileStore(rig.counted, rig.idx));
        std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}};
        auto st = fs1->restoreStream(jobs, {{lastX, 0}}, FileStore::RestoreOptions(), nullptr);
        CHECK_EQ(int(st[0].code), int(Status::NotFound));
        CHECK(fs::exists(rig.out / a));
        CHECK(!mask.empty());
        CHECK(rig.idx.addPack(rig.counted, lastA).ok());
    }
    // The second call, for recipe `r` (default: a's own) into a's temporary name.
    Status second(const Recipe *r = nullptr) {
        std::vector<FileStore::RestoreJob> jobs = {{r ? r : &rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}};
        return fs1->restoreStream(jobs, {}, FileStore::RestoreOptions(), nullptr)[0];
    }
};
}  // namespace

// A temporary file that was cut short while it was kept holds nothing of what the mask says: the mask and the file
// are given up and the file is made from nothing.
TEST(a_kept_file_that_was_cut_short_is_made_again_from_nothing) {
    KeptA k("keep4");
    fs::resize_file(k.rig.out / k.a, 10);
    CHECK(k.second().ok());
    CHECK(sameContents(k.rig.src / k.a, k.rig.out / k.a));
}

// A kept file replaced by a longer one (its bytes where the mask says, then more): it ends exactly as long as the file.
TEST(a_kept_file_that_grew_comes_out_exactly_as_long_as_the_file) {
    KeptA k("keep5");
    fs::resize_file(k.rig.out / k.a, k.rig.sizeOf(k.a) + 5000);
    const Status st = k.second();
    CHECK(st.ok());
    CHECK_EQ(fs::file_size(k.rig.out / k.a), k.rig.sizeOf(k.a));
    CHECK(sameContents(k.rig.src / k.a, k.rig.out / k.a));
}

// A mask kept for one file does not apply to another file of the same number of pieces.
TEST(a_kept_mask_of_another_file_with_as_many_pieces_is_not_believed) {
    KeptA k("keep6");
    std::string other;
    for (const std::string &n : k.rig.names)
        if (n != k.a && k.rig.recipes[n].pieces.size() == k.rig.recipes[k.a].pieces.size()) { other = n; break; }
    CHECK(!other.empty());
    CHECK(k.second(&k.rig.recipes[other]).ok());
    CHECK(sameContents(k.rig.src / other, k.rig.out / k.a));
}

// The same, but the pack that holds the missing piece is damaged: the second call fails the file, its temporary
// file (kept from the first call) is removed, the mask is emptied, and the other file of the call is fine.
TEST(a_kept_file_whose_second_call_fails_is_removed_and_the_others_are_fine) {
    KeepRig rig("keep2");
    const std::string a = rig.names[0], b = rig.names[1], c = rig.names[2];
    const std::string lastA = rig.packOf(a, rig.recipes[a].pieces.size() - 1);
    const std::string lastC = rig.packOf(c, rig.recipes[c].pieces.size() - 1);
    rig.learnAllBut({lastA, lastC});
    FileStore fs1(rig.counted, rig.idx);
    std::vector<char> mask;
    {
        std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}, {&rig.recipes[c], rig.out / c}};
        auto st = fs1.restoreStream(jobs, {{lastC, 0}}, FileStore::RestoreOptions(), nullptr);
        CHECK_EQ(int(st[0].code), int(Status::NotFound));
        CHECK(fs::exists(rig.out / a));
    }
    CHECK(rig.idx.addPack(rig.counted, lastA).ok());
    rig.mem.objects[lastA][1000] ^= 0x40;  // damaged after its index was read
    std::vector<FileStore::RestoreJob> jobs = {{&rig.recipes[a], rig.out / a, nullptr, fs::path(), &mask}, {&rig.recipes[b], rig.out / b}};
    auto st = fs1.restoreStream(jobs, {}, FileStore::RestoreOptions(), nullptr);
    CHECK(!st[0].ok());
    CHECK(st[1].ok());
    CHECK(!fs::exists(rig.out / a));
    CHECK(mask.empty());
    CHECK(sameContents(rig.src / b, rig.out / b));
}

// With room for one open file, files are held back and made in later passes of one call. A piece that is damaged
// fails its file there; the temporary file is removed and every other file is right.
TEST(files_held_back_for_a_later_pass_leave_nothing_behind_when_one_of_them_fails) {
    ParRig rig("held-fail", 30, 1500000, 400 * 1024);
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(rig.mem, rig.index, 64 * 1024, nullptr, &pool);
    const std::string bad = rig.names[17];
    const auto at = rig.index.locations(rig.recipes[bad].pieces[1].fp);
    CHECK(!at.empty());
    rig.mem.objects[at[0].packKey][at[0].offset + 10] ^= 0x01;
    auto jobs = rig.jobs();
    std::mt19937 g(9);
    std::shuffle(jobs.begin(), jobs.end(), g);
    FileStore::RestoreOptions o;
    o.maxOpen = 1;
    auto st = fsr.restoreStream(jobs, {}, o, nullptr);
    for (size_t i = 0; i < jobs.size(); ++i) {
        const std::string n = jobs[i].tmp.filename().string();
        if (n == bad) {
            CHECK(!st[i].ok());
            CHECK(!fs::exists(jobs[i].tmp));
        } else {
            CHECK(st[i].ok());
            CHECK(sameContents(rig.src / n, rig.out / n));
        }
    }
    size_t files = 0;
    for (auto &e : fs::directory_iterator(rig.out)) files += e.is_regular_file();
    CHECK_EQ(files, rig.names.size() - 1);
}

// A pause in the middle of a call with files held back: what is not finished is removed (nothing kept for a
// later pass is left behind), and the next call makes everything.
TEST(a_pause_between_passes_leaves_no_temporary_file_and_the_next_call_completes) {
    ParRig rig("held-pause", 30, 1500000, 400 * 1024);
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(rig.mem, rig.index, 64 * 1024, nullptr, &pool);
    std::atomic<bool> pause{false};
    std::atomic<int> written{0};
    fsr.setPause(&pause);
    fsr.setProbe({nullptr, [&] { if (++written == 40) pause = true; }});
    auto jobs = rig.jobs();
    std::mt19937 g(4);
    std::shuffle(jobs.begin(), jobs.end(), g);
    FileStore::RestoreOptions o;
    o.maxOpen = 1;
    auto st = fsr.restoreStream(jobs, {}, o, nullptr);
    size_t paused = 0;
    for (size_t i = 0; i < jobs.size(); ++i) {
        if (st[i].ok()) continue;
        ++paused;
        CHECK_EQ(int(st[i].code), int(Status::Paused));
        CHECK(!fs::exists(jobs[i].tmp));
    }
    CHECK(paused > 0);
    pause = false;
    fsr.setProbe({});
    for (size_t i = 0; i < jobs.size(); ++i) fs::remove(jobs[i].tmp);
    for (const Status &s : fsr.restoreStream(rig.jobs(), {}, o, nullptr)) CHECK(s.ok());
    CHECK(rig.same());
}

// A callback that throws: the files that were not handed over leave no temporary file behind (the one handed over
// is the caller's), and the exception goes on.
TEST(a_throwing_hand_over_leaves_no_temporary_file_of_a_file_that_failed_or_was_not_finished) {
    ParRig rig("throw", 30, 1500000, 400 * 1024);
    CountingPool pool(makeThreadPool(4));
    FileStore fsr(rig.mem, rig.index, 64 * 1024, nullptr, &pool);
    const std::string bad = rig.names[0];
    CHECK(rig.recipes[bad].pieces.size() >= 2);
    const auto at = rig.index.locations(rig.recipes[bad].pieces[1].fp);
    CHECK(!at.empty());
    rig.mem.objects[at[0].packKey][at[0].offset + 10] ^= 0x01;
    FileStore::RestoreOptions o;
    o.groupSize = 1;
    size_t calls = 0;
    std::set<std::string> handed;
    bool thrown = false;
    try {
        fsr.restoreStream(rig.jobs(), {}, o, [&](const std::vector<size_t> &part) -> bool {
            for (size_t j : part) handed.insert(rig.names[j]);
            if (++calls == rig.names.size() - 1) throw std::runtime_error("the caller gave up");
            return true;
        });
    } catch (const std::runtime_error &) {
        thrown = true;
    }
    CHECK(thrown);
    CHECK_EQ(calls, rig.names.size() - 1);
    for (const std::string &n : rig.names) CHECK_EQ(fs::exists(rig.out / n), handed.count(n) != 0);
    CHECK(!fs::exists(rig.out / bad));
}

// The same with requests still going when the callback throws: the fetches that end while the call unwinds find
// everything they use still there (a sanitizer build reports a fetch that ends after its caller's locals are gone).
TEST(a_throwing_hand_over_with_fetches_still_running_leaves_nothing_a_fetch_still_uses) {
    for (int round = 0; round < 3; ++round) {
        ParRig rig("throw-busy", 12, 1500000, 400 * 1024);
        WindowStore slow(rig.mem, 0, 0, 25);
        CountingPool pool(makeThreadPool(4));
        FileStore fsr(slow, rig.index, 64 * 1024, nullptr, &pool);
        FileStore::RestoreOptions o;
        o.groupSize = 1;
        size_t calls = 0;
        bool thrown = false;
        try {
            fsr.restoreStream(rig.jobs(), {}, o, [&](const std::vector<size_t> &) -> bool {
                if (++calls == 2) throw std::runtime_error("the caller gave up");
                return true;
            });
        } catch (const std::runtime_error &) {
            thrown = true;
        }
        CHECK(thrown);
    }
}

// ---- pieces taken from the local old version of the same path

namespace {
Bytes readBytes(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
// `count` files of 6 MB (several pieces each) stored, then each stored again with 64 KB changed in the middle: the
// new recipes share most pieces with the old ones, which are the "local" files in `old`.
struct ReuseRig {
    fs::path old = freshDir("fs-reuse-old"), out = freshDir("fs-reuse-out"), edited = freshDir("fs-reuse-new");
    MemStore mem;
    CountingStore counted{mem};
    PieceIndex index;
    FileStore fsr{counted, index};
    std::vector<std::string> names;
    std::map<std::string, Recipe> before, after;
    explicit ReuseRig(int count) {
        for (int i = 0; i < count; ++i) names.push_back("r" + std::to_string(i));
        for (const std::string &n : names) writeFile(old / n, randomBytes(9000 + uint64_t(n.size()) * 31 + uint64_t(n[1]), 6000000));
        CHECK(storeAll(fsr, old, names, before).ok());
        for (const std::string &n : names) {
            Bytes b = readBytes(old / n);
            const Bytes mid = randomBytes(5, 65536);
            std::copy(mid.begin(), mid.end(), b.begin() + 3000000);
            writeFile(edited / n, b);
        }
        CHECK(storeAll(fsr, edited, names, after).ok());
        counted.gets = counted.ranges = 0;
        counted.bytesGot = 0;
    }
    std::vector<FileStore::RestoreJob> jobs(bool withLocal) {
        std::vector<FileStore::RestoreJob> j;
        for (const std::string &n : names) j.push_back({&after[n], out / n, withLocal ? &before[n] : nullptr, withLocal ? old / n : fs::path()});
        return j;
    }
};
}  // namespace

TEST(filestore_takes_the_pieces_a_local_old_copy_holds_and_fetches_the_rest) {
    ReuseRig r(3);
    std::atomic<int> opened{0};
    r.fsr.setProbe({[&] { ++opened; }, nullptr});
    auto st = r.fsr.restoreMany(r.jobs(true));
    for (const Status &s : st) CHECK(s.ok());
    for (const std::string &n : r.names) CHECK(sameContents(r.edited / n, r.out / n));
    CHECK(r.fsr.stats().reusedPieces > 0);
    CHECK_EQ(r.fsr.stats().reuseFailed, uint64_t(0));
    size_t total = 0;
    for (const std::string &n : r.names) total += r.after[n].pieces.size();
    CHECK_EQ(size_t(opened.load()) + r.fsr.stats().reusedPieces, total);  // each piece comes from one place
    CHECK(size_t(opened.load()) < total / 2);
    // the same restore with no local copy opens every piece
    opened = 0;
    for (const std::string &n : r.names) fs::remove(r.out / n);
    for (const Status &s : r.fsr.restoreMany(r.jobs(false))) CHECK(s.ok());
    CHECK_EQ(size_t(opened.load()), total);
}

// A stretch of the local file was changed (same size) in a piece the new version shares: that piece fails its
// check, is fetched from the bucket, and the rebuilt file is exactly the new version.
TEST(filestore_fetches_a_piece_whose_local_bytes_no_longer_check_out) {
    ReuseRig r(1);
    Bytes mine = readBytes(r.old / "r0");
    mine[100000] ^= 0x01;
    mine[5900000] ^= 0x01;
    writeFile(r.old / "r0", mine);
    for (const Status &s : r.fsr.restoreMany(r.jobs(true))) CHECK(s.ok());
    CHECK(r.fsr.stats().reuseFailed >= 1);
    CHECK(r.fsr.stats().reusedPieces >= 1);
    // rebuild each piece's bytes from the recipe's own fingerprints
    Bytes got = readBytes(r.out / "r0");
    uint64_t at = 0;
    for (const RecipePiece &p : r.after["r0"].pieces) {
        CHECK(fingerprint(got.data() + at, p.length) == p.fp);
        at += p.length;
    }
    CHECK_EQ(at, uint64_t(got.size()));
}

TEST(filestore_gets_no_reuse_from_a_truncated_or_missing_local_file) {
    ReuseRig r(2);
    fs::resize_file(r.old / "r0", 1000000);
    fs::remove(r.old / "r1");
    for (const Status &s : r.fsr.restoreMany(r.jobs(true))) CHECK(s.ok());
    CHECK_EQ(r.fsr.stats().reusedPieces, uint64_t(0));
    CHECK(r.fsr.stats().reusedBytes == 0);
}

namespace {
// A barrier for the lanes of the local-piece pass: each waits (by events, 30 s only as a way out for a failing
// test) until `need` lanes hold their two files at once.
struct LaneBarrier {
    std::mutex m;
    std::condition_variable cv;
    int arrived = 0;
    void arrive(int need) {
        std::unique_lock<std::mutex> lock(m);
        ++arrived;
        cv.notify_all();
        cv.wait_for(lock, std::chrono::seconds(30), [&] { return arrived >= need; });
    }
};
}  // namespace

// Local files read are open files, and a lane holds two (the local file and the temporary one): with maxOpen of 4
// there are two lanes, forced here to be inside at once, and the peak is exactly 4.
TEST(filestore_reuse_keeps_the_files_open_inside_the_bound) {
    ReuseRig r(16);
    auto pool = makeThreadPool(4);
    FileStore::RestoreOptions o;
    o.pool = pool.get();
    o.connections = 4;
    o.maxOpen = 4;
    LaneBarrier b;
    r.fsr.setProbe({nullptr, nullptr, [&] { b.arrive(2); }});
    auto st = r.fsr.restoreStream(r.jobs(true), {}, o, nullptr);
    for (const Status &s : st) CHECK(s.ok());
    CHECK(r.fsr.stats().reusedPieces > 0);
    CHECK_EQ(r.fsr.stats().peakOpen, uint64_t(4));
    for (const std::string &n : r.names) CHECK(sameContents(r.edited / n, r.out / n));
}

// With room for one open file there is no room for a lane (two files): no reuse, and never more than one open.
// With room for two there is one lane, and the peak is two.
TEST(filestore_reuse_with_room_for_one_or_two_open_files) {
    for (size_t room = 1; room <= 2; ++room) {
        ReuseRig r(4);
        auto pool = makeThreadPool(4);
        FileStore::RestoreOptions o;
        o.pool = pool.get();
        o.connections = 4;
        o.maxOpen = room;
        auto st = r.fsr.restoreStream(r.jobs(true), {}, o, nullptr);
        for (const Status &s : st) CHECK(s.ok());
        CHECK(r.fsr.stats().peakOpen <= room);
        if (room == 1) CHECK_EQ(r.fsr.stats().reusedPieces, uint64_t(0));
        else CHECK(r.fsr.stats().reusedPieces > 0);
        for (const std::string &n : r.names) CHECK(sameContents(r.edited / n, r.out / n));
    }
}

// A piece found late (in a pack read whole because no index of it is known) comes before pieces that are located:
// each located piece is checked against its own fingerprint, so nothing is condemned and the file is right.
TEST(filestore_a_late_found_piece_does_not_shift_the_fingerprints_of_located_ones) {
    fs::path src = freshDir("fs-late-src"), out = freshDir("fs-late-out");
    MemStore mem;
    PieceIndex index;
    FileStore fsr{mem, index};
    std::map<std::string, Recipe> rx, ry;
    writeFile(src / "x", randomBytes(71, 3000000));
    CHECK(storeAll(fsr, src, {"x"}, rx).ok());
    PieceIndex index2;
    CHECK(index2.rebuild(mem).ok());  // knows the pack of x, not the next
    writeFile(src / "y", randomBytes(72, 3000000));
    CHECK(storeAll(fsr, src, {"y"}, ry).ok());
    std::string late;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0 && !index2.hasPack(kv.first)) late = kv.first;
    CHECK(!late.empty());
    Recipe r;
    r.pieces.push_back(ry["y"].pieces[0]);
    for (const RecipePiece &p : rx["x"].pieces) r.pieces.push_back(p);
    for (const RecipePiece &p : r.pieces) r.size += p.length;
    Bytes want = readBytes(src / "y");
    want.resize(r.pieces[0].length);
    const Bytes xs = readBytes(src / "x");
    want.insert(want.end(), xs.begin(), xs.end());
    FileStore f2{mem, index2};
    std::vector<FileStore::RestoreJob> jobs;
    jobs.push_back({&r, out / "m"});
    auto st = f2.restoreStream(jobs, {{late, 0}}, FileStore::RestoreOptions(), nullptr);
    CHECK(st[0].ok());
    CHECK(readBytes(out / "m") == want);
    CHECK(!index2.badChanged());  // no (piece, pack) was put on the bad list: nothing was wrongly condemned
}

namespace {
// Local old file and new version made from two byte strings; `after` is stored, the old file is the local copy.
struct BytesRig {
    fs::path old, out, edited;
    MemStore mem;
    PieceIndex index;
    FileStore fsr{mem, index};
    Recipe before, after;
    BytesRig(const char *name, const Bytes &was, const Bytes &now) {
        old = freshDir((std::string(name) + "-old").c_str());
        out = freshDir((std::string(name) + "-out").c_str());
        edited = freshDir((std::string(name) + "-new").c_str());
        writeFile(old / "f", was);
        writeFile(edited / "f", now);
        std::map<std::string, Recipe> a, b;
        CHECK(storeAll(fsr, old, {"f"}, a).ok());
        CHECK(storeAll(fsr, edited, {"f"}, b).ok());
        before = a["f"];
        after = b["f"];
    }
};
}  // namespace

// A piece that appears at several places of the new file is written at every one of them.
TEST(filestore_reuse_writes_a_repeated_piece_at_every_position) {
    const Bytes block = randomBytes(81, 1 << 20);
    Bytes was, now;
    for (int i = 0; i < 8; ++i) was.insert(was.end(), block.begin(), block.end());
    now = was;
    const Bytes tail = randomBytes(82, 400000), tail2 = randomBytes(83, 400000);
    was.insert(was.end(), tail.begin(), tail.end());
    now.insert(now.end(), tail2.begin(), tail2.end());
    BytesRig r("fs-repeat", was, now);
    std::set<Fingerprint> distinct;
    for (const RecipePiece &p : r.after.pieces) distinct.insert(p.fp);
    CHECK(distinct.size() < r.after.pieces.size());  // the new version repeats a piece
    std::vector<FileStore::RestoreJob> jobs;
    jobs.push_back({&r.after, r.out / "f", &r.before, r.old / "f"});
    for (const Status &s : r.fsr.restoreMany(jobs)) CHECK(s.ok());
    CHECK(sameContents(r.edited / "f", r.out / "f"));
    CHECK(r.fsr.stats().reusedPieces >= r.after.pieces.size() - 2);
}

namespace {
// Flips bytes in the first big reply once armed: every piece in it fails its check.
class FlipOnceStore : public ObjectStore {
public:
    explicit FlipOnceStore(ObjectStore &inner) : inner_(inner) {}
    std::atomic<bool> armed{false};
    std::atomic<int> flipped{0};
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { return flip(inner_.get(k)); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return flip(inner_.getRange(k, o, l)); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    Result<Bytes> flip(Result<Bytes> r) {
        if (r.ok() && r.value.size() >= 65536 && armed.exchange(false)) {
            for (size_t i = 0; i < r.value.size(); i += 65536) r.value[i] ^= 0x01;
            ++flipped;
        }
        return r;
    }
    ObjectStore &inner_;
};
}  // namespace

// A fetch that fails its check once (the piece has a second copy) runs the job again: the pieces taken from the
// local file are not counted twice, the output is right, and a longer temporary file left at the same name
// does not matter.
TEST(filestore_reuse_then_a_retry_pass_gives_the_right_file_and_counts_once) {
    const Bytes was = randomBytes(91, 6000000);
    Bytes now = was;
    const Bytes mid = randomBytes(92, 70000);
    std::copy(mid.begin(), mid.end(), now.begin() + 3000000);
    BytesRig r("fs-retry", was, now);
    PieceIndex other;  // a second computer stores the new version again: a second copy of every new piece
    FileStore second{r.mem, other};
    std::map<std::string, Recipe> again;
    CHECK(storeAll(second, r.edited, {"f"}, again).ok());
    FlipOnceStore flipper(r.mem);
    PieceIndex both;
    CHECK(both.rebuild(flipper).ok());
    FileStore f3{flipper, both};
    std::set<Fingerprint> oldFps;
    for (const RecipePiece &p : r.before.pieces) oldFps.insert(p.fp);
    uint64_t candidates = 0;
    for (const RecipePiece &p : r.after.pieces) candidates += oldFps.count(p.fp);
    CHECK(candidates > 0 && candidates < r.after.pieces.size());
    {  // a stale, longer file at the temporary name
        std::ofstream stale(r.out / "f", std::ios::binary);
        const Bytes junk(10u << 20, 0xAB);
        stale.write(reinterpret_cast<const char *>(junk.data()), std::streamsize(junk.size()));
    }
    flipper.armed = true;
    std::vector<FileStore::RestoreJob> jobs;
    jobs.push_back({&r.after, r.out / "f", &r.before, r.old / "f"});
    auto st = f3.restoreMany(jobs);
    CHECK(st[0].ok());
    CHECK_EQ(flipper.flipped.load(), 1);
    CHECK(sameContents(r.edited / "f", r.out / "f"));
    CHECK_EQ(f3.stats().reusedPieces, candidates);
    CHECK_EQ(f3.stats().reuseFailed, uint64_t(0));
    CHECK_EQ(leftoversIn(r.out), size_t(1));
}

// A link in the place of the local file is never read: it is not "the file this path recorded".
TEST(filestore_reuse_never_reads_through_a_link) {
    ReuseRig r(1);
    const fs::path target = freshDir("fs-reuse-linktarget") / "same";
    fs::copy_file(r.old / "r0", target);
    fs::remove(r.old / "r0");
    std::error_code ec;
    fs::create_symlink(target, r.old / "r0", ec);
    if (ec) return;  // no links here
    for (const Status &s : r.fsr.restoreMany(r.jobs(true))) CHECK(s.ok());
    CHECK_EQ(r.fsr.stats().reusedPieces, uint64_t(0));
    CHECK(sameContents(r.edited / "r0", r.out / "r0"));
}
