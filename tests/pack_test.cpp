#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#if defined(_WIN32)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif
#include "check.h"
#include "cutter.h"
#include "memstore.h"
#include "pack.h"
#include "pieceindex.h"

using namespace jd;
using jdtest::MemStore;

// Watches the biggest single allocation, so a test can prove that a crafted
// number was never turned into a big buffer. Replacing operator new affects
// the whole test program, which is fine: it only counts.
std::atomic<size_t> gBiggestAlloc{0};  // read by the journal tests too
// Bytes held right now and the most held since the last reset: lets a test
// state a memory bound. Read by the state tests.
std::atomic<size_t> gLiveBytes{0};
std::atomic<size_t> gPeakBytes{0};
// Live bytes and blocks by size class (class k holds blocks of 2^(k-1) < size <= 2^k), and the same as they stood when the
// peak last rose: a failing memory bound can then say what the bytes were.
constexpr int kClasses = 40;
std::atomic<size_t> gLiveBy[kClasses], gLiveCount[kClasses];
size_t gPeakBy[kClasses], gPeakCount[kClasses];
namespace {
int classOf(size_t n) {
    int k = 0;
    while (k + 1 < kClasses && (size_t(1) << k) < n) ++k;
    return k;
}
size_t usable(void *p) {
#if defined(_WIN32)
    return _msize(p);
#elif defined(__APPLE__)
    return malloc_size(p);
#else
    return malloc_usable_size(p);
#endif
}
void *counted(size_t n) {
    size_t seen = gBiggestAlloc.load(std::memory_order_relaxed);
    while (n > seen && !gBiggestAlloc.compare_exchange_weak(seen, n)) {}
    if (void *p = std::malloc(n ? n : 1)) {
        const size_t got = usable(p);
        const int k = classOf(got);
        gLiveBy[k].fetch_add(got, std::memory_order_relaxed);
        gLiveCount[k].fetch_add(1, std::memory_order_relaxed);
        size_t now = gLiveBytes.fetch_add(got) + got;
        size_t peak = gPeakBytes.load(std::memory_order_relaxed);
        while (now > peak) {
            if (gPeakBytes.compare_exchange_weak(peak, now)) {
                for (int i = 0; i < kClasses; ++i) {  // a diagnostic: another thread may move a count meanwhile
                    gPeakBy[i] = gLiveBy[i].load(std::memory_order_relaxed);
                    gPeakCount[i] = gLiveCount[i].load(std::memory_order_relaxed);
                }
                break;
            }
        }
        return p;
    }
    throw std::bad_alloc();
}
void release(void *p) {
    if (p) {
        const size_t got = usable(p);
        const int k = classOf(got);
        gLiveBy[k].fetch_sub(got, std::memory_order_relaxed);
        gLiveCount[k].fetch_sub(1, std::memory_order_relaxed);
        gLiveBytes.fetch_sub(got);
    }
    std::free(p);
}
}  // namespace
// What this allocator holds for a request of `n` bytes (the same count as above): a platform rounds sizes up its own way.
size_t allocatorHeld(size_t n) {
    void *p = std::malloc(n ? n : 1);
    const size_t held = p ? usable(p) : 0;
    std::free(p);
    return held;
}
// The classes where the peak held more than `before` (a copy of the live table taken earlier by liveProfile): "2^k: +bytes in +blocks".
std::vector<size_t> liveProfile() {
    std::vector<size_t> v;
    for (int i = 0; i < kClasses; ++i) v.push_back(gLiveBy[i].load());
    for (int i = 0; i < kClasses; ++i) v.push_back(gLiveCount[i].load());
    return v;
}
std::string peakProfileSince(const std::vector<size_t> &before) {
    std::string out;
    for (int i = 0; i < kClasses && before.size() == size_t(2 * kClasses); ++i) {
        const long long by = (long long)gPeakBy[i] - (long long)before[size_t(i)];
        const long long n = (long long)gPeakCount[i] - (long long)before[size_t(kClasses + i)];
        if (by == 0 && n == 0) continue;
        out += " [<=" + std::to_string(size_t(1) << i) + ": " + std::to_string(by) + " bytes in " + std::to_string(n) + " blocks]";
    }
    return out;
}
void *operator new(size_t n) { return counted(n); }
void *operator new[](size_t n) { return counted(n); }
void operator delete(void *p) noexcept { release(p); }
void operator delete[](void *p) noexcept { release(p); }
void operator delete(void *p, size_t) noexcept { release(p); }
void operator delete[](void *p, size_t) noexcept { release(p); }

namespace {

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (auto &x : b) x = uint8_t(g());
    return b;
}

std::vector<Bytes> somePieces(uint64_t seed, int count) {
    std::vector<Bytes> v;
    for (int i = 0; i < count; ++i) v.push_back(randomBytes(seed + uint64_t(i), 100 + size_t(i) * 337));
    return v;
}

// Builds a pack from pieces with the writer and returns its key.
std::string writePack(ObjectStore &s, PieceIndex &idx, const std::vector<Bytes> &pieces) {
    PackWriter w(s, idx);
    for (auto &p : pieces) CHECK(w.add(p.data(), p.size()).ok());
    CHECK(w.flush().ok());
    auto keys = s.list(kPackPrefix, "", 10);
    CHECK_EQ(keys.value.size(), size_t(1));
    return keys.value.empty() ? std::string() : keys.value[0];
}

void put32(Bytes &b, size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) b[at + size_t(i)] = uint8_t(v >> (8 * i)); }
void put64(Bytes &b, size_t at, uint64_t v) { for (int i = 0; i < 8; ++i) b[at + size_t(i)] = uint8_t(v >> (8 * i)); }

// Where the trailer's fields sit, counted from the start of the trailer.
constexpr size_t kTrIndexOffset = 0, kTrCount = 8, kTrEntrySize = 12, kTrVersion = 16, kTrReserved = 20, kTrMagic = 24;

// A good pack of 5 pieces, as raw bytes, and the size of its piece area.
struct Good {
    Bytes bytes;
    size_t dataSize = 0;
    size_t trailerAt() const { return bytes.size() - kPackTrailerSize; }
};
Good goodPack() {
    MemStore s;
    PieceIndex idx;
    Good g;
    std::string key = writePack(s, idx, somePieces(7, 5));
    g.bytes = s.objects[key];
    g.dataSize = g.bytes.size() - kPackTrailerSize - 5 * kPackEntrySize;
    return g;
}

// Copying through a call the compiler may not see through keeps GCC from a
// false "uninitialized" warning about the copy of a vector under our operator new.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
Bytes copyOf(const Bytes &b) { return b; }

// What reading a pack did: how it ended, whether it ended before any piece was
// read (the index itself was refused), the biggest single allocation, and the
// biggest range any request asked of the store.
struct Outcome {
    Status status;
    bool refusedAtIndex = false;
    size_t biggestAlloc = 0;
    uint64_t biggestRange = 0;
};

// Puts `pack` in a fresh store, reads it as a pack, then every piece in it.
Outcome readEverything(const Bytes &pack) {
    MemStore mem;
    mem.put("packs/x", pack);
    jdtest::CountingStore s(mem);
    Outcome o;
    gBiggestAlloc = 0;
    auto idx = readPackIndex(s, "packs/x");
    if (!idx.ok()) {
        o.status = idx.status;
        o.refusedAtIndex = true;
    } else {
        for (auto &e : idx.value) {
            PieceLocation loc{"packs/x", e.offset, e.length};
            auto p = readPiece(s, loc, e.fp);
            if (!p.ok()) { o.status = p.status; break; }
        }
    }
    o.biggestAlloc = gBiggestAlloc;
    o.biggestRange = s.biggestRangeAsked;
    return o;
}

}  // namespace

TEST(pack_round_trip_by_byte_range) {
    MemStore mem;
    jdtest::CountingStore s(mem);
    PieceIndex idx;
    auto pieces = somePieces(1, 12);
    std::string key = writePack(s, idx, pieces);
    CHECK_EQ(s.puts, 1);
    // the key is the hash of the whole pack
    CHECK_EQ(key, packKeyFor(mem.objects[key]));
    CHECK_EQ(key.compare(0, 6, "packs/"), 0);
    CHECK_EQ(key.size(), size_t(6 + 64));

    // reading the index takes exactly two range requests and never a whole get
    s.tails = s.ranges = s.gets = 0;
    auto entries = readPackIndex(s, key);
    CHECK(entries.ok());
    CHECK_EQ(s.tails, 1);
    CHECK_EQ(s.ranges, 1);
    CHECK_EQ(s.gets, 0);
    CHECK_EQ(entries.value.size(), pieces.size());
    uint64_t at = 0;
    for (size_t i = 0; i < pieces.size(); ++i) {
        const PackEntry &e = entries.value[i];
        CHECK(e.fp == fingerprint(pieces[i].data(), pieces[i].size()));
        CHECK_EQ(e.offset, at);  // pieces sit one after another
        CHECK_EQ(size_t(e.length), pieces[i].size());
        at += e.length;
        s.ranges = 0;
        auto p = readPiece(s, PieceLocation{key, e.offset, e.length}, e.fp);
        CHECK(p.ok() && p.value == pieces[i]);
        CHECK_EQ(s.ranges, 1);  // one request per piece
    }
    CHECK_EQ(s.gets, 0);
    // the writer also told the index
    CHECK_EQ(idx.size(), pieces.size());
    PieceLocation loc;
    CHECK(idx.find(entries.value[3].fp, loc));
    CHECK_EQ(loc.packKey, key);
    CHECK_EQ(loc.offset, entries.value[3].offset);
}

TEST(pack_same_pieces_same_key) {
    MemStore a, b;
    PieceIndex ia, ib;
    auto pieces = somePieces(2, 9);
    std::string ka = writePack(a, ia, pieces);
    std::string kb = writePack(b, ib, pieces);
    CHECK_EQ(ka, kb);
    CHECK(a.objects[ka] == b.objects[kb]);
    // a different order is a different pack
    MemStore c;
    PieceIndex ic;
    auto swapped = pieces;
    std::swap(swapped[0], swapped[1]);
    CHECK(writePack(c, ic, swapped) != ka);
}

TEST(pack_writer_dedups_and_seals_at_target) {
    MemStore mem;
    jdtest::CountingStore s(mem);
    PieceIndex idx;
    PackWriter w(s, idx, 64 * 1024);
    Bytes same = randomBytes(5, 1000);
    CHECK(w.add(same.data(), same.size()).ok());
    CHECK(w.add(same.data(), same.size()).ok());  // earlier in this pack: skipped
    CHECK(w.flush().ok());
    CHECK_EQ(s.puts, 1);
    CHECK_EQ(idx.size(), size_t(1));
    auto entries = readPackIndex(s, mem.objects.begin()->first);
    CHECK_EQ(entries.value.size(), size_t(1));
    CHECK(w.add(same.data(), same.size()).ok());  // in the index: skipped
    CHECK(w.flush().ok());
    CHECK_EQ(s.puts, 1);                          // nothing new, nothing put
    CHECK(w.flush().ok());                        // an empty flush puts nothing
    CHECK_EQ(s.puts, 1);

    // 100 distinct 10 KB pieces with a 64 KB target: seals as it goes, never
    // splits a piece, and the last pack is small.
    MemStore mem2;
    PieceIndex idx2;
    PackWriter w2(mem2, idx2, 64 * 1024);
    for (int i = 0; i < 100; ++i) {
        Bytes p = randomBytes(1000 + uint64_t(i), 10 * 1024);
        CHECK(w2.add(p.data(), p.size()).ok());
        for (auto &kv : mem2.objects)  // never holds more than one pack plus the piece that overflowed it
            CHECK(kv.second.size() <= 64 * 1024 + 10 * 1024 + 7 * kPackEntrySize + kPackTrailerSize);
    }
    CHECK(w2.flush().ok());
    CHECK_EQ(idx2.size(), size_t(100));
    CHECK_EQ(w2.packsPut(), mem2.objects.size());
    CHECK_EQ(mem2.objects.size(), size_t(15));  // 7 pieces (70 KB) seal a pack: 14 packs of 7, one of 2
    size_t smallest = SIZE_MAX;
    for (auto &kv : mem2.objects) smallest = std::min(smallest, kv.second.size());
    CHECK(smallest < 64 * 1024);
    // a piece bigger than the target stays whole
    MemStore mem3;
    PieceIndex idx3;
    PackWriter w3(mem3, idx3, 1000);
    Bytes big = randomBytes(77, 5000);
    CHECK(w3.add(big.data(), big.size()).ok());
    CHECK_EQ(mem3.objects.size(), size_t(1));
    auto ents = readPackIndex(mem3, mem3.objects.begin()->first);
    CHECK_EQ(ents.value.size(), size_t(1));
    CHECK_EQ(size_t(ents.value[0].length), size_t(5000));
    // impossible pieces are refused
    CHECK(w3.add(big.data(), 0).status.code == Status::BadArgument);
    Bytes huge(kMaxPiece + 1, 1);
    CHECK(w3.add(huge.data(), huge.size()).status.code == Status::BadArgument);
}

TEST(pack_failed_put_can_be_retried) {
    struct Flaky : MemStore {
        bool failing = true;
        Status put(const std::string &k, const Bytes &d) override {
            if (failing) return Status::error(Status::IoError, "bucket unreachable");
            return MemStore::put(k, d);
        }
    } s;
    PieceIndex idx;
    PackWriter w(s, idx);
    Bytes p = randomBytes(11, 3000), q = randomBytes(12, 2000);
    CHECK(w.add(p.data(), p.size()).ok());
    CHECK(w.flush().code == Status::IoError);
    CHECK(idx.size() == 0);  // nothing is findable until its pack is really stored
    CHECK(w.add(q.data(), q.size()).ok());
    s.failing = false;
    CHECK(w.flush().ok());
    CHECK_EQ(s.objects.size(), size_t(1));
    CHECK_EQ(idx.size(), size_t(2));  // the pack still held both pieces, unharmed
    auto ents = readPackIndex(s, s.objects.begin()->first);
    CHECK(ents.ok() && ents.value.size() == 2);
    for (auto &e : ents.value) CHECK(readPiece(s, PieceLocation{s.objects.begin()->first, e.offset, e.length}, e.fp).ok());
}

TEST(pack_index_rebuilds_from_store) {
    MemStore s;
    PieceIndex built;
    {
        PackWriter w(s, built, 32 * 1024);
        for (int i = 0; i < 60; ++i) {
            Bytes p = randomBytes(9000 + uint64_t(i), 4000 + size_t(i) * 10);
            CHECK(w.add(p.data(), p.size()).ok());
        }
        CHECK(w.flush().ok());
    }
    CHECK(built.size() == 60);
    s.put("journal/x/1", Bytes{1, 2, 3});  // not a pack: never listed under packs/
    PieceIndex rebuilt;
    std::vector<std::string> damaged;
    CHECK(rebuilt.rebuild(s, &damaged).ok());
    CHECK(damaged.empty());
    CHECK_EQ(rebuilt.size(), built.size());
    CHECK_EQ(rebuilt.packCount(), built.packCount());
    for (int i = 0; i < 60; ++i) {
        Bytes p = randomBytes(9000 + uint64_t(i), 4000 + size_t(i) * 10);
        Fingerprint fp = fingerprint(p.data(), p.size());
        PieceLocation a, b;
        CHECK(built.find(fp, a) && rebuilt.find(fp, b));
        CHECK(a.packKey == b.packKey && a.offset == b.offset && a.length == b.length);
        auto got = readPiece(s, b, fp);
        CHECK(got.ok() && got.value == p);
    }
    // a damaged pack is skipped and named; the others still load
    Bytes junk = randomBytes(3, 500);
    s.put("packs/0000junk", junk);
    PieceIndex again;
    damaged.clear();
    CHECK(again.rebuild(s, &damaged).ok());
    CHECK((damaged == std::vector<std::string>{"packs/0000junk"}));
    CHECK_EQ(again.size(), built.size());
}

TEST(pack_hostile_trailers_and_indexes) {
    const Good g = goodPack();
    CHECK(readEverything(g.bytes).status.ok());
    const size_t t = g.trailerAt();
    const size_t idxAt = g.dataSize;
    // Each of these is damage in the trailer or index, so the index itself
    // must be refused (not left for the piece check to catch later), without
    // a large buffer and without asking the bucket for more than the object holds.
    auto expectCorrupt = [&](const char *what, Bytes b) {
        Outcome o = readEverything(b);
        if (o.status.code != Status::Corrupt || !o.refusedAtIndex)
            jdtest::fail(__FILE__, __LINE__, std::string("index not refused cleanly: ") + what);
        if (o.biggestAlloc > 64 * 1024) jdtest::fail(__FILE__, __LINE__, std::string("large allocation: ") + what);
        if (o.biggestRange > b.size()) jdtest::fail(__FILE__, __LINE__, std::string("asked for too much: ") + what);
    };
    { Bytes b = copyOf(g.bytes); b[t + kTrMagic] ^= 1; expectCorrupt("wrong magic", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrVersion, 2); expectCorrupt("unknown version", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrVersion, 0); expectCorrupt("version zero", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrReserved, 1); expectCorrupt("reserved not zero", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrEntrySize, 45); expectCorrupt("entry size", b); }
    { Bytes b = copyOf(g.bytes); put64(b, t + kTrIndexOffset, b.size()); expectCorrupt("index offset at end", b); }
    { Bytes b = copyOf(g.bytes); put64(b, t + kTrIndexOffset, UINT64_MAX); expectCorrupt("index offset huge", b); }
    { Bytes b = copyOf(g.bytes); put64(b, t + kTrIndexOffset, UINT64_MAX - 10); expectCorrupt("index offset wraps", b); }
    { Bytes b = copyOf(g.bytes); put64(b, t + kTrIndexOffset, idxAt - 1); expectCorrupt("index offset too early", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrCount, 0xFFFFFFFFu); expectCorrupt("count 2^32-1", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrCount, 6); expectCorrupt("count one too many", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrCount, 4); expectCorrupt("count one too few", b); }
    { Bytes b = copyOf(g.bytes); put32(b, t + kTrCount, uint32_t(kPackMaxEntries + 1)); expectCorrupt("count over the cap", b); }
    // entry 0: offset + length wraps around
    { Bytes b = copyOf(g.bytes); put64(b, idxAt + 32, UINT64_MAX - 10); put32(b, idxAt + 40, 20); expectCorrupt("offset+length wraps", b); }
    { Bytes b = copyOf(g.bytes); put64(b, idxAt + 32, 0); put32(b, idxAt + 40, 0xFFFFFFFFu); expectCorrupt("length huge", b); }
    { Bytes b = copyOf(g.bytes); put64(b, idxAt + 32, g.dataSize - 5); put32(b, idxAt + 40, 10); expectCorrupt("piece runs into the index", b); }
    { Bytes b = copyOf(g.bytes); put64(b, idxAt + 32, g.dataSize); put32(b, idxAt + 40, 1); expectCorrupt("piece starts in the index", b); }
    { Bytes b = copyOf(g.bytes); put32(b, idxAt + 40, 0); expectCorrupt("empty piece", b); }
    { Bytes b = copyOf(g.bytes); put32(b, idxAt + 40, uint32_t(kMaxPiece + 1)); put64(b, idxAt + 32, 0);
      expectCorrupt("piece over the largest allowed", b); }
    // too short to hold a trailer, and the empty object
    { Bytes b(g.bytes.begin(), g.bytes.begin() + 31); expectCorrupt("31 bytes", b); }
    { expectCorrupt("empty", Bytes()); }
    // truncated at every length: always an error, never a crash
    for (size_t n = 0; n < g.bytes.size(); n += 7) {
        Bytes b(g.bytes.begin(), g.bytes.begin() + std::ptrdiff_t(n));
        Outcome o = readEverything(b);
        CHECK(!o.status.ok());
        CHECK(o.biggestAlloc <= 64 * 1024);
    }
    // the trailer of a pack missing from the store
    MemStore s;
    CHECK(readPackIndex(s, "packs/none").status.code == Status::NotFound);
}

TEST(pack_damaged_piece_bytes_are_never_returned) {
    MemStore s;
    PieceIndex idx;
    auto pieces = somePieces(3, 6);
    std::string key = writePack(s, idx, pieces);
    auto entries = readPackIndex(s, key).value;
    for (size_t i = 0; i < pieces.size(); ++i) {
        Bytes saved = s.objects[key];
        s.objects[key][entries[i].offset + entries[i].length / 2] ^= 0x10;  // one flipped bit
        auto bad = readPiece(s, PieceLocation{key, entries[i].offset, entries[i].length}, entries[i].fp);
        CHECK(bad.status.code == Status::Corrupt);
        CHECK(bad.value.empty());
        // the other pieces are still good
        size_t other = (i + 1) % pieces.size();
        auto ok = readPiece(s, PieceLocation{key, entries[other].offset, entries[other].length}, entries[other].fp);
        CHECK(ok.ok() && ok.value == pieces[other]);
        s.objects[key] = saved;
    }
    // asking for a piece with the wrong fingerprint or a wrong range
    auto wrongFp = readPiece(s, PieceLocation{key, entries[0].offset, entries[0].length}, entries[1].fp);
    CHECK(wrongFp.status.code == Status::Corrupt);
    auto pastEnd = readPiece(s, PieceLocation{key, s.objects[key].size() + 5, 100}, entries[0].fp);
    CHECK(!pastEnd.ok());
    auto wrap = readPiece(s, PieceLocation{key, UINT64_MAX - 3, 100}, entries[0].fp);
    CHECK(!wrap.ok());
    auto huge = readPiece(s, PieceLocation{key, 0, 0xFFFFFFFFu}, entries[0].fp);
    CHECK(huge.status.code == Status::Corrupt);
    // a truncated pack: the pieces that lie in the cut part fail, never return short data
    s.objects[key].resize(s.objects[key].size() / 2);
    int failed = 0;
    for (size_t i = 0; i < pieces.size(); ++i) {
        auto r = readPiece(s, PieceLocation{key, entries[i].offset, entries[i].length}, entries[i].fp);
        if (!r.ok()) ++failed; else CHECK(r.value == pieces[i]);
    }
    CHECK(failed > 0);
}

TEST(pack_random_corruption_never_crashes) {
    const Good g = goodPack();
    std::mt19937_64 rng(20261127);
    int errors = 0, accepted = 0;
    size_t worst = 0;
    for (int round = 0; round < 2000; ++round) {
        Bytes b = copyOf(g.bytes);
        int flips = 1 + int(rng() % 4);
        for (int k = 0; k < flips; ++k) {
            // half of the hits land on the trailer and index, where the numbers are
            size_t span = (rng() & 1) ? kPackTrailerSize + 5 * kPackEntrySize : b.size();
            size_t at = b.size() - 1 - size_t(rng() % span);
            switch (rng() % 3) {
                case 0: b[at] ^= uint8_t(1u << (rng() % 8)); break;
                case 1: b[at] = uint8_t(rng()); break;
                default: b[at] = (rng() & 1) ? 0xFF : 0x00; break;
            }
        }
        if (round % 5 == 0) b.resize(size_t(rng() % (b.size() + 1)));
        Outcome o = readEverything(b);
        worst = std::max(worst, o.biggestAlloc);
        (o.status.ok() ? accepted : errors)++;
        CHECK(o.status.code == Status::Ok || o.status.code == Status::Corrupt);
        CHECK(o.biggestRange <= b.size());
    }
    CHECK(worst <= 64 * 1024);
    CHECK(errors > 1000);  // most damage is caught (the rest is in data bytes that were hit only by chance of no-op edits)
    (void)accepted;
}

TEST(pack_an_oversize_object_at_a_pack_name_is_damaged_and_barely_fetched) {
    MemStore mem;
    const std::string key = std::string(kPackPrefix) + std::string(64, 'a');
    mem.objects[key] = Bytes(200u << 20, 0x41);
    jdtest::CountingStore cs(mem);
    auto whole = readWholePack(cs, key);
    CHECK(!whole.ok());
    CHECK_EQ(whole.status.code, Status::Corrupt);
    CHECK(cs.bytesGot <= kMaxPackObjectBytes + 1);
    // Even with a trailer that says it is a pack, the index of an oversize object is never asked for.
    cs.bytesGot = 0;
    auto idx = readPackIndex(cs, key, nullptr);
    CHECK(!idx.ok());
    CHECK(cs.bytesGot <= kPackTrailerSize);
}
