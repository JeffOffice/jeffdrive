// Starting up and catching up: batches announce the packs they hold, a restart reads a local cache of
// the journals instead of the bucket, and what happens when the cache or the announcements are wrong.
#include <algorithm>
#include <cstdio>
#include <fstream>
#include "check.h"
#include "idle_rig.h"
#include "pollschedule.h"
#include "pieceindex.h"

using namespace jd;
using namespace jdtest;
namespace fs = std::filesystem;

namespace {

// The newest batch of a computer, read straight from the bucket.
Batch lastBatch(IdleRig &r, int i) {
    const std::string prefix = journalPrefix(r.pcs[size_t(i)].dev->id());
    std::string last;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) last = std::max(last, kv.first);
    Batch none;
    if (last.empty()) return none;
    auto b = decodeBatch(r.mem.objects[last], last);
    CHECK(b.ok());
    return b.value;
}

size_t journalObjects(IdleRig &r) {
    size_t n = 0;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 8, "journal/") == 0) ++n;
    return n;
}

// The files of the local cache (the state folder's "cache" folder).
std::vector<fs::path> cacheFiles(const fs::path &state) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(state / "cache", ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file()) out.push_back(it->path());
    std::sort(out.begin(), out.end());
    return out;
}

bool hasFile(IdleRig &r, int i, const std::string &rel) { return fs::exists(r.pcs[size_t(i)].root / rel); }

// A small drive that all three computers have read.
void smallDrive(IdleRig &r) {
    buildLongDrive(r, 60);
    for (auto &c : r.pcs) CHECK(c.dev->sync().ok());
}

void flipByte(const fs::path &p) {
    std::fstream f(p, std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(0, std::ios::end);
    const auto size = f.tellg();
    f.seekp(size / 2);
    char c = 0;
    f.seekg(size / 2);
    f.get(c);
    f.seekp(size / 2);
    f.put(char(c ^ 0x55));
}

}  // namespace

TEST(a_batch_names_the_packs_its_writer_finished_since_the_one_before) {
    IdleRig r("start_announce", 3);
    smallDrive(r);
    const size_t before = packsInBucket(r.mem);
    fillFifty(r, 1, 11);
    CHECK(r.pcs[1].dev->publish().ok());
    const size_t added = packsInBucket(r.mem) - before;
    CHECK(added >= 4);
    Batch b = lastBatch(r, 1);
    CHECK_EQ(b.packs.size(), added);
    for (const Fingerprint &name : b.packs) CHECK(r.mem.objects.count("packs/" + toHex(name)) == 1);
    // the next batch, with no new pack, names none
    fs::remove(r.pcs[1].root / "fifty" / "f11_0");
    CHECK(r.pcs[1].dev->publish().ok());
    CHECK_EQ(lastBatch(r, 1).packs.size(), size_t(0));
}

TEST(a_pull_after_new_packs_lists_no_packs_and_reads_only_the_announced_ones) {
    IdleRig r("start_nolist", 3);
    smallDrive(r);
    CountingStore &a = *r.pcs[0].store;
    const size_t before = packsInBucket(r.mem);
    fillFifty(r, 1, 12);
    CHECK(r.pcs[1].dev->publish().ok());
    const size_t added = packsInBucket(r.mem) - before;
    const auto c0 = a.counts();
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(50));
    const auto d = a.counts() - c0;
    CHECK_EQ(d.list, uint64_t(2));   // the journal folders, and policy/ (read once at open)  // only the journal folders
    // folders, the batch and two misses, the roster's next number, and each new pack once, whole (its index comes from the same bytes)
    CHECK_EQ(d.total(), 1 + 3 + 1 + added);
}

TEST(a_poll_never_reads_a_pack) {
    IdleRig r("start_pollpacks", 3);
    smallDrive(r);
    CountingStore &a = *r.pcs[0].store;
    fillFifty(r, 1, 13);
    CHECK(r.pcs[1].dev->publish().ok());
    const auto c0 = a.counts();
    auto p = r.pcs[0].dev->poll();
    CHECK(p.ok() && p.value.somethingNew);
    CHECK_EQ((a.counts() - c0).total(), uint64_t(4));  // the new batch, the two next ones that are not there, and the roster next number
    for (const auto &kv : a.asked) CHECK(kv.first.compare(0, 6, "packs/") != 0 || kv.second <= 2);
}

TEST(a_stop_after_the_packs_and_before_the_batch_loses_no_announcement_and_uploads_nothing_twice) {
    IdleRig r("start_stop_packs", 3);
    smallDrive(r);
    fillFifty(r, 1, 14);
    const size_t packsBefore = packsInBucket(r.mem), batchesBefore = journalObjects(r);
    r.pcs[1].dev->hooks.stopAfterPacks = [] { return true; };
    CHECK(!r.pcs[1].dev->publish().ok());
    const size_t added = packsInBucket(r.mem) - packsBefore;
    CHECK(added >= 4);
    CHECK_EQ(journalObjects(r), batchesBefore);
    r.restart(1);
    CountingStore &b = *r.pcs[1].store;
    const auto c0 = b.counts();
    CHECK(r.pcs[1].dev->publish().ok());
    CHECK_EQ(packsInBucket(r.mem), packsBefore + added);  // nothing stored a second time
    CHECK_EQ((b.counts() - c0).put, uint64_t(1));          // the batch alone
    CHECK_EQ(lastBatch(r, 1).packs.size(), added);          // and it names every pack the stopped run made
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "fifty/f14_49"));
}

TEST(a_stop_after_the_batch_and_before_the_cache_write_restarts_cleanly) {
    IdleRig r("start_stop_cache", 3);
    smallDrive(r);
    fillFifty(r, 1, 15);
    const size_t packsBefore = packsInBucket(r.mem), batchesBefore = journalObjects(r);
    r.pcs[1].dev->hooks.stopBeforeCacheWrite = [] { return true; };
    CHECK(!r.pcs[1].dev->publish().ok());
    const size_t added = packsInBucket(r.mem) - packsBefore;
    CHECK_EQ(journalObjects(r), batchesBefore + 1);
    r.restart(1);
    CountingStore &b = *r.pcs[1].store;
    const auto c0 = b.counts();
    auto p = r.pcs[1].dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.batchesWritten, uint64_t(0));  // the batch is found, not written twice
    CHECK_EQ((b.counts() - c0).put, uint64_t(0));
    CHECK_EQ(journalObjects(r), batchesBefore + 1);
    CHECK_EQ(packsInBucket(r.mem), packsBefore + added);
    CHECK_EQ(lastBatch(r, 1).packs.size(), added);
    // and the announcement is not repeated by the batch after it
    fs::remove(r.pcs[1].root / "fifty" / "f15_0");
    CHECK(r.pcs[1].dev->publish().ok());
    CHECK_EQ(lastBatch(r, 1).packs.size(), size_t(0));
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "fifty/f15_49"));
}

TEST(a_restart_with_nothing_new_costs_one_list_and_one_probe_per_computer) {
    IdleRig r("start_restart", 3);
    smallDrive(r);
    CountingStore &a = *r.pcs[0].store;
    r.restart(0);
    const auto c0 = a.counts();
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    const auto d = a.counts() - c0;
    CHECK_EQ(d.list, uint64_t(2));   // the journal folders, and policy/ (read once at open)
    // the journal folders, the next batch of each of the three, and the roster: its three entries (24 bytes each) and the next number
    CHECK_EQ(d.total(), uint64_t(9));
    CHECK_EQ(d.bytesIn, uint64_t(3 * 24));
    // and the restarted computer knows what the others did: a change of theirs comes through
    fillFifty(r, 2, 16);
    CHECK(r.pcs[2].dev->publish().ok());
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "fifty/f16_3"));
}

TEST(a_restart_reads_only_what_is_new_and_a_known_pack_is_not_read_again) {
    IdleRig r("start_restart_new", 3);
    smallDrive(r);
    fillFifty(r, 1, 17);
    CHECK(r.pcs[1].dev->publish().ok());
    const size_t packs = packsInBucket(r.mem);
    CHECK(r.pcs[0].dev->pull().ok());  // knows the packs
    r.restart(0);
    CHECK(r.pcs[0].dev->pull().ok());
    CountingStore &a = *r.pcs[0].store;
    a.asked.clear();
    // deleting a file here and pulling again must not read any pack index again
    fs::remove(r.pcs[1].root / "fifty" / "f17_1");
    CHECK(r.pcs[1].dev->publish().ok());
    CHECK(r.pcs[0].dev->pull().ok());
    for (const auto &kv : a.asked) CHECK(kv.first.compare(0, 6, "packs/") != 0);
    CHECK_EQ(packsInBucket(r.mem), packs);
}

TEST(a_damaged_or_missing_cache_file_is_read_from_the_bucket_again) {
    for (int kind = 0; kind < 4; ++kind) {
        IdleRig r("start_rot" + std::to_string(kind), 3);
        smallDrive(r);
        const auto files = cacheFiles(r.pcs[0].state);
        CHECK(!files.empty());
        size_t hit = 0;
        for (const fs::path &f : files) {
            if (kind == 0) { flipByte(f); ++hit; }
            else if (kind == 1) { fs::remove(f); ++hit; }
            else if (kind == 2) { fs::resize_file(f, fs::file_size(f) / 2); ++hit; }
            else { std::ofstream(f, std::ios::trunc); ++hit; }
        }
        CHECK(hit > 0);
        fillFifty(r, 1, 20 + uint64_t(kind));
        CHECK(r.pcs[1].dev->publish().ok());
        r.restart(0);
        auto g = r.pcs[0].dev->pull();
        CHECK(g.ok());
        CHECK(hasFile(r, 0, "fifty/f" + std::to_string(20 + kind) + "_49"));
        CHECK(r.pcs[0].dev->openReport().cacheFilesDamaged > 0 || kind == 1);
        // the same state as a computer that never lost anything
        IdleRig::Same same = r.sameFilesAsOthers(0);
        CHECK(same.equal);
        // and the next restart is cheap again once the cache is rewritten
        CHECK(r.pcs[0].dev->sync().ok());
        r.restart(0);
        CountingStore &a = *r.pcs[0].store;
        const auto c0 = a.counts();
        CHECK(r.pcs[0].dev->pull().ok());
        CHECK_EQ((a.counts() - c0).total(), uint64_t(9));  // as above: the roster's three entries and the next number are in it, and policy/
    }
}

TEST(an_own_journal_shorter_than_the_cache_says_is_found_at_the_first_append_and_read_in_full) {
    IdleRig r("start_diverged", 3);
    smallDrive(r);
    const std::string prefix = journalPrefix(r.pcs[1].dev->id());
    std::string last;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) last = std::max(last, kv.first);
    r.restart(1);
    CHECK(r.pcs[1].dev->pull().ok());
    r.mem.objects.erase(last);  // the bucket lost this computer's newest batch
    fillFifty(r, 1, 31);
    auto p = r.pcs[1].dev->publish();
    CHECK(p.ok());
    CHECK(r.pcs[1].dev->openReport().cacheIgnored);
    // no gap in the journal: every sequence up to the newest is there
    std::vector<std::string> keys;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) keys.push_back(kv.first);
    std::sort(keys.begin(), keys.end());
    for (size_t i = 0; i < keys.size(); ++i) {
        DeviceId d;
        uint64_t seq = 0;
        CHECK(parseJournalKey(keys[i], d, seq));
        CHECK_EQ(seq, uint64_t(i + 1));
    }
    r.newComputerIn(0, "pc0b");  // the others' own copies of the lost batch are not the drive's any more
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "fifty/f31_49"));
}

TEST(a_piece_in_no_announced_pack_is_found_by_the_one_fallback_list) {
    IdleRig r("start_fallback", 3);
    smallDrive(r);
    fillFifty(r, 1, 40);
    CHECK(r.pcs[1].dev->publish().ok());
    // the announcing batch is damaged: rewritten here without its pack names
    const Batch b = lastBatch(r, 1);
    Batch bare = b;
    bare.packs.clear();
    const std::string key = journalKey(b.device, b.sequence);
    r.mem.objects[key] = encodeBatch(bare).value;
    CountingStore &a = *r.pcs[0].store;
    const auto c0 = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "fifty/f40_49"));
    CHECK_EQ((a.counts() - c0).list, uint64_t(2));  // the folders, and the one fallback list of packs/
    const auto c1 = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK_EQ((a.counts() - c1).list, uint64_t(1));
}

TEST(an_announced_pack_that_is_gone_fails_its_files_and_is_not_fatal) {
    IdleRig r("start_missingpack", 3);
    smallDrive(r);
    fillFifty(r, 1, 41);
    CHECK(r.pcs[1].dev->publish().ok());
    const Batch b = lastBatch(r, 1);
    CHECK(!b.packs.empty());
    r.mem.objects.erase("packs/" + toHex(b.packs[0]));
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    CHECK(g.value.failed > 0);
    CHECK(g.value.fetched > 0 && g.value.fetched < 50);
    // a later change by the same computer still arrives
    idleWrite(r.pcs[1].root / "later.txt", idleBytes(555, 400));
    CHECK(r.pcs[1].dev->publish().ok());
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "later.txt"));
}

TEST(poll_says_when_the_next_one_is_due) {
    IdleRig r("start_nextpoll", 3);
    smallDrive(r);
    int64_t now = 1000000000;
    r.pcs[0].dev->hooks.clock = [&] { return now; };
    r.restart(0);
    r.pcs[0].dev->hooks.clock = [&] { return now; };
    auto p = r.pcs[0].dev->poll();
    CHECK(p.ok());
    CHECK_EQ(p.value.nextPollAtMs, now + kPollActiveMs);
    now += kPollQuietAfterMs + 1000;
    p = r.pcs[0].dev->poll();
    CHECK(p.ok());
    CHECK_EQ(p.value.nextPollAtMs, now + kPollStepOneMs);
    // something found: back to the active interval
    fillFifty(r, 1, 50);
    CHECK(r.pcs[1].dev->publish().ok());
    now += 70 * 1000;
    p = r.pcs[0].dev->poll();
    CHECK(p.ok() && p.value.somethingNew);
    CHECK_EQ(p.value.nextPollAtMs, now + kPollActiveMs);
}

TEST(the_cache_of_a_computer_that_hears_of_many_small_batches_stays_a_few_files) {
    IdleRig r("start_segments", 3);
    smallDrive(r);
    for (int i = 0; i < 40; ++i) {
        idleWrite(r.pcs[1].root / ("many" + std::to_string(i)), idleBytes(900 + uint64_t(i), 300));
        CHECK(r.pcs[1].dev->publish().ok());
        auto p = r.pcs[0].dev->poll();  // each poll reads one batch and writes it to the cache
        CHECK(p.ok() && p.value.somethingNew);
    }
    size_t files = 0;
    const std::string mine = toHex(r.pcs[1].dev->id());
    for (const fs::path &f : cacheFiles(r.pcs[0].state))
        if (f.filename().string().find(mine) != std::string::npos) ++files;
    CHECK(files >= 1 && files <= 17);
    CHECK(r.pcs[0].dev->pull().ok());
    r.restart(0);
    CountingStore &a = *r.pcs[0].store;
    const auto c0 = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK_EQ((a.counts() - c0).total(), uint64_t(9));  // as above: the roster's three entries and the next number are in it, and policy/
    CHECK(hasFile(r, 0, "many39"));
    CHECK(r.pcs[0].dev->openReport().cacheFilesDamaged == 0);
}

TEST(a_pack_index_file_is_read_back_whole_and_a_changed_byte_is_refused) {
    PieceIndex a;
    for (int p = 0; p < 3; ++p) {
        Bytes seed(8, uint8_t(p));
        const std::string key = "packs/" + toHex(fingerprint(seed.data(), seed.size()));
        for (int i = 0; i < 5; ++i) {
            Bytes piece(4, uint8_t(p * 10 + i));
            a.add(fingerprint(piece.data(), piece.size()), key, uint64_t(i) * 100, 40 + uint32_t(i));
        }
    }
    Bytes shared(4, uint8_t(7));  // the same piece in two packs
    a.add(fingerprint(shared.data(), shared.size()), "packs/" + std::string(64, 'a'), 0, 9);
    a.add(fingerprint(shared.data(), shared.size()), "packs/" + std::string(64, 'b'), 0, 9);
    const Bytes saved = a.save();
    PieceIndex b;
    CHECK(b.load(saved));
    CHECK_EQ(b.size(), a.size());
    CHECK_EQ(b.packCount(), a.packCount());
    CHECK_EQ(b.locations(fingerprint(shared.data(), shared.size())).size(), size_t(2));
    CHECK_EQ(b.save().size(), saved.size());
    for (size_t at : {size_t(3), saved.size() / 2, saved.size() - 1}) {
        Bytes bad = saved;
        bad[at] ^= 1;
        PieceIndex c;
        CHECK(!c.load(bad));
        CHECK_EQ(c.size(), size_t(0));
    }
    Bytes shortened(saved.begin(), saved.end() - 5);
    PieceIndex d;
    CHECK(!d.load(shortened));
    CHECK(!d.load(Bytes()));
}
