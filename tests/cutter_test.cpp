#include <algorithm>
#include <chrono>
#include <cstdio>
#include <set>
#include "check.h"
#include "cutter.h"
#include "fingerprint.h"

using namespace jd;

namespace {

struct Piece { Fingerprint fp; size_t size; };

uint64_t splitmix(uint64_t &s) {
    uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

std::vector<uint8_t> randomBytes(size_t n, uint64_t seed) {
    std::vector<uint8_t> b(n);
    for (size_t i = 0; i < n; i += 8) {
        uint64_t v = splitmix(seed);
        for (size_t j = 0; j < 8 && i + j < n; ++j) b[i + j] = uint8_t(v >> (8 * j));
    }
    return b;
}

// Cuts `buf` feeding `readSize` bytes at a time (0 = all at once).
std::vector<Piece> cut(const std::vector<uint8_t> &buf, size_t readSize) {
    std::vector<Piece> out;
    Cutter c([&](const uint8_t *d, size_t n) { out.push_back({fingerprint(d, n), n}); });
    if (readSize == 0) readSize = buf.size() ? buf.size() : 1;
    for (size_t i = 0; i < buf.size(); i += readSize)
        c.feed(buf.data() + i, std::min(readSize, buf.size() - i));
    c.finish();
    return out;
}

bool same(const std::vector<Piece> &a, const std::vector<Piece> &b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].size != b[i].size || a[i].fp != b[i].fp) return false;
    return true;
}

constexpr size_t MB = 1024 * 1024;

// The shared 64 MB buffer and its whole-feed cut, made once.
const std::vector<uint8_t> &big() {
    static const std::vector<uint8_t> b = randomBytes(64 * MB, 12345);
    return b;
}
const std::vector<Piece> &bigCut() {
    static const std::vector<Piece> c = cut(big(), 0);
    return c;
}

size_t newBytes(const std::vector<Piece> &before, const std::vector<Piece> &after) {
    std::set<Fingerprint> seen;
    for (auto &p : before) seen.insert(p.fp);
    size_t total = 0;
    for (auto &p : after)
        if (!seen.count(p.fp)) total += p.size;
    return total;
}

}  // namespace

TEST(cutter_empty_input) {
    CHECK(cut({}, 0).empty());
    Cutter c([&](const uint8_t *, size_t) { CHECK(false); });
    c.finish();
}

TEST(cutter_small_file_is_one_piece) {
    auto b = randomBytes(kMinPiece - 1, 7);
    auto p = cut(b, 0);
    CHECK_EQ(p.size(), size_t(1));
    CHECK_EQ(p[0].size, b.size());
    auto one = randomBytes(1, 8);
    CHECK_EQ(cut(one, 0).size(), size_t(1));
    // exactly the minimum is also one piece (there is nothing left to cut)
    auto m = randomBytes(kMinPiece, 9);
    CHECK_EQ(cut(m, 0).size(), size_t(1));
}

TEST(cutter_same_cuts_for_any_read_size) {
    const auto &whole = bigCut();
    CHECK(whole.size() > 20);
    CHECK(same(whole, cut(big(), 7)));
    CHECK(same(whole, cut(big(), 4096)));
    CHECK(same(whole, cut(big(), 1000003)));
    // one-byte reads, small buffer only
    auto small = randomBytes(3 * MB, 99);
    auto w = cut(small, 0);
    CHECK(w.size() >= 2);
    CHECK(same(w, cut(small, 1)));
}

TEST(cutter_piece_sizes) {
    const auto &p = bigCut();
    size_t total = 0;
    for (size_t i = 0; i < p.size(); ++i) {
        total += p[i].size;
        CHECK(p[i].size <= kMaxPiece);
        if (i + 1 < p.size()) CHECK(p[i].size >= kMinPiece);
    }
    CHECK_EQ(total, big().size());
    double avg = double(total) / double(p.size());
    std::printf("cutter: %zu pieces, average %.0f KB\n", p.size(), avg / 1024);
    CHECK(avg >= 0.75 * MB && avg <= 1.5 * MB);
}

// Inserting or deleting 1 MB re-uploads the pieces it touches: the edited
// piece, and the next one or two while the cut points find each other again.
// How much that is depends on how big the pieces at that spot happen to be
// (a 1 MB insert into a 3 MB piece cannot cost under 4 MB), so we try six
// spots spread over the buffer: the typical (median) spot must stay within
// 4 MB, and no spot may exceed 8 MB (the insert plus two maximum pieces).
// With fixed-size pieces the cost would be the whole rest of the file.
static const size_t kSpots[] = {9, 17, 25, 34, 41, 55};

static void report(const char *what, std::vector<size_t> costs) {
    std::sort(costs.begin(), costs.end());
    std::printf("cutter: %s 1 MB -> new-piece bytes at %zu spots:", what, costs.size());
    for (size_t c : costs) std::printf(" %zu", c);
    std::printf("\n");
    CHECK(costs[costs.size() / 2] <= 4 * MB);
}

TEST(cutter_insert_changes_few_pieces) {
    auto ins = randomBytes(MB, 777);
    std::vector<size_t> costs;
    for (size_t spot : kSpots) {
        auto edited = big();
        edited.insert(edited.begin() + spot * MB + 12345, ins.begin(), ins.end());
        size_t n = newBytes(bigCut(), cut(edited, 0));
        costs.push_back(n);
        CHECK(n >= MB);  // the inserted bytes themselves are in new pieces
        CHECK(n <= 8 * MB);
    }
    report("insert", costs);
}

TEST(cutter_delete_changes_few_pieces) {
    std::vector<size_t> costs;
    for (size_t spot : kSpots) {
        auto edited = big();
        edited.erase(edited.begin() + spot * MB + 12345, edited.begin() + (spot + 1) * MB + 12345);
        size_t n = newBytes(bigCut(), cut(edited, 0));
        costs.push_back(n);
        CHECK(n <= 8 * MB);
    }
    report("delete", costs);
}

TEST(cutter_zeros_cut_at_maximum) {
    std::vector<uint8_t> z(64 * MB, 0);
    auto p = cut(z, 0);
    CHECK_EQ(p.size(), size_t(16));
    for (auto &x : p) CHECK_EQ(x.size, kMaxPiece);
}

SLOW_TEST(cutter_speed_line) {
    auto t0 = std::chrono::steady_clock::now();
    auto p = cut(big(), 0);
    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("speed: cut + fingerprint %.0f MB/s (%zu pieces; Release build only means anything)\n",
                64.0 / s, p.size());
}
