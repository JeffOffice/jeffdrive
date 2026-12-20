// What asking "anything new?" costs in requests: measured on a drive of three
// computers and 2,000 files, and the month's ledger behind the idle-cost bar.
#include <algorithm>
#include <cstdio>
#include "check.h"
#include "idle_rig.h"

using namespace jd;
using namespace jdtest;

namespace {
// 2,000 files across three computers, all synced everywhere.
void build(IdleRig &r) {
    r.fill(0, 1000, 1);
    r.fill(1, 600, 2);
    r.fill(2, 400, 3);
    for (int round = 0; round < 2; ++round)
        for (auto &c : r.pcs) CHECK(c.dev->sync().ok());
}
// The same, without the computer that has not joined yet.
void build3(IdleRig &r) {
    r.fill(0, 1000, 1);
    r.fill(1, 600, 2);
    r.fill(2, 400, 3);
    for (int round = 0; round < 2; ++round)
        for (int i = 0; i < 3; ++i) CHECK(r.pcs[size_t(i)].dev->sync().ok());
}
}  // namespace

namespace {
bool hasFile(IdleRig &r, int i, const std::string &rel) { return std::filesystem::exists(r.pcs[size_t(i)].root / rel); }

// The most any one journal object was asked for by this computer's store.
int mostAskedJournalKey(CountingStore &c) {
    int most = 0;
    for (const auto &kv : c.asked)
        if (kv.first.compare(0, 8, "journal/") == 0) most = std::max(most, kv.second);
    return most;
}
void forget(CountingStore &c) { c.asked.clear(); }
}  // namespace

TEST(poll_with_nothing_new_is_one_small_request_per_other_computer_and_no_list) {
    IdleRig r("poll_idle", 3);
    build(r);
    CountingStore &a = *r.pcs[0].store;
    const auto before = a.counts();
    auto p = r.pcs[0].dev->poll();
    CHECK(p.ok());
    CHECK(!p.value.somethingNew);
    CHECK_EQ(p.value.newBatches, uint64_t(0));
    const auto d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(0));
    CHECK_EQ(d.range + d.get + d.head, uint64_t(3));  // B and C, one probe each, and the roster's next number
    CHECK_EQ(d.total(), uint64_t(3));
    CHECK_EQ(p.value.storeRequests, uint64_t(3));
    CHECK_EQ(d.bytesIn, uint64_t(0));
}

TEST(a_quiet_pull_and_sync_make_one_delimiter_list_and_one_probe_per_computer) {
    IdleRig r("pull_idle", 3);
    build(r);
    CountingStore &a = *r.pcs[0].store;
    const int folders0 = a.folderLists;
    auto before = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    auto d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(1));  // the journal folders, to hear of a new computer
    CHECK_EQ(a.folderLists - folders0, 1);
    CHECK_EQ(d.total(), uint64_t(4));  // the list, two probes, and the roster's next number
    before = a.counts();
    CHECK(r.pcs[0].dev->sync().ok());
    d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(1));
    CHECK_EQ(d.total(), uint64_t(4));
}

TEST(poll_reads_a_new_batch_and_the_pull_after_it_asks_for_no_journal_object_again) {
    IdleRig r("poll_found", 3);
    build(r);
    CountingStore &a = *r.pcs[0].store;
    idleWrite(r.pcs[1].root / "d0" / "new.txt", idleBytes(99, 500));
    CHECK(r.pcs[1].dev->publish().ok());
    forget(a);
    auto before = a.counts();
    auto p = r.pcs[0].dev->poll();
    CHECK(p.ok());
    CHECK(p.value.somethingNew);
    CHECK_EQ(p.value.newBatches, uint64_t(1));
    auto d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(0));
    CHECK_EQ(d.total(), uint64_t(4));  // B's new batch, B's next (not there), C's next (not there), the roster's next
    CHECK(!hasFile(r, 0, "d0/new.txt"));  // poll changes nothing on disk
    before = a.counts();
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));
    CHECK(hasFile(r, 0, "d0/new.txt"));
    d = a.counts() - before;
    // the pull reads the pack the batch announced (two requests, no list of packs/) and fetches the piece
    CHECK_EQ(d.list, uint64_t(0));
    CHECK(d.total() <= 4);
    CHECK_EQ(mostAskedJournalKey(a), 1);
    // and a second pull is a plain quiet one
    before = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK_EQ((a.counts() - before).total(), uint64_t(4));  // list of folders, two probes, and the roster's next number
}

TEST(a_pull_without_a_poll_finds_the_batch_without_a_list_of_journals_and_rereads_no_old_pack) {
    IdleRig r("pull_found", 3);
    build(r);
    CountingStore &a = *r.pcs[0].store;
    idleWrite(r.pcs[2].root / "d3" / "fresh.txt", idleBytes(98, 900));
    CHECK(r.pcs[2].dev->publish().ok());
    const auto before = a.counts();
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    CHECK(hasFile(r, 0, "d3/fresh.txt"));
    const auto d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(1));  // the journal folders only
    CHECK(d.total() <= 8);          // folders, batch, two misses, the new pack's two reads, the piece
}

TEST(a_poll_after_a_poll_that_found_nothing_does_not_hide_a_later_batch) {
    IdleRig r("poll_twice", 3);
    build(r);
    CHECK(!r.pcs[0].dev->poll().value.somethingNew);
    CHECK(r.pcs[0].dev->pull().ok());
    idleWrite(r.pcs[1].root / "late.txt", idleBytes(97, 400));
    CHECK(r.pcs[1].dev->publish().ok());
    CHECK(r.pcs[0].dev->poll().value.somethingNew);
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "late.txt"));
    // a pull straight after a quiet poll is the poll's answer; the next poll sees a later change
    CHECK(!r.pcs[0].dev->poll().value.somethingNew);
    idleWrite(r.pcs[2].root / "later.txt", idleBytes(96, 400));
    CHECK(r.pcs[2].dev->publish().ok());
    CHECK(r.pcs[0].dev->sync().ok());  // sync asks afresh: publish first, then the pull
    CHECK(hasFile(r, 0, "later.txt"));
}

TEST(a_computer_never_seen_is_found_by_the_scheduled_list_and_read_from_the_start) {
    IdleRig r("poll_discover", 4);
    build3(r);
    CountingStore &a = *r.pcs[0].store;
    r.fill(3, 30, 7);
    CHECK(r.pcs[3].dev->sync().ok());  // the fourth computer joins
    // (a drive from before the roster: with it, the ordinary poll finds the computer; see roster_test.cpp)
    for (auto it = r.mem.objects.begin(); it != r.mem.objects.end();)
        it = it->first.compare(0, 7, "roster/") == 0 ? r.mem.objects.erase(it) : std::next(it);
    const int folders0 = a.folderLists;
    auto before = a.counts();
    auto p = r.pcs[0].dev->poll(false);
    CHECK(p.ok());
    CHECK(!p.value.somethingNew);  // not looked for: not known
    CHECK_EQ((a.counts() - before).list, uint64_t(0));
    before = a.counts();
    p = r.pcs[0].dev->poll(true);
    CHECK(p.ok());
    CHECK(p.value.listed);
    CHECK_EQ(p.value.newDevices, uint64_t(1));
    CHECK(p.value.somethingNew);
    CHECK(p.value.newBatches >= 1);
    auto d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(1));
    CHECK_EQ(a.folderLists - folders0, 1);
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "d0/f7_0"));
    // the next scheduled search finds nobody new
    p = r.pcs[0].dev->poll(true);
    CHECK(p.ok() && p.value.listed && p.value.newDevices == 0 && !p.value.somethingNew);
}

TEST(a_probe_that_answers_403_for_a_missing_key_is_confirmed_once_with_a_list) {
    MemStore shared;
    ForbiddenMissingStore forbidden(shared);
    IdleRig r("poll_403", 3, &forbidden);
    r.fill(1, 300, 2);
    r.fill(2, 200, 3);
    for (int round = 0; round < 2; ++round)
        for (int i = 1; i < 3; ++i) CHECK(r.pcs[size_t(i)].dev->sync().ok());
    CountingStore &a = *r.pcs[0].store;
    // the first start of the third computer: its probes past the ends of the two journals answer 403
    auto before = a.counts();
    auto p = r.pcs[0].dev->poll();
    CHECK(p.ok());
    auto d = a.counts() - before;
    // the checkpoint folder (a start with nothing of its own looks for a checkpoint: none yet), the folders of the
    // journals, one list to confirm the first 403, and (a start looks for computers, and where
    // 403 means "not there" that look checks each journal once with a list) one more for the second computer: the
    // first one's check was that confirmation, and the one read of policy/ that open() makes
    CHECK_EQ(d.list, uint64_t(5));
    CHECK(r.pcs[0].dev->pull().ok());
    // the meaning is remembered: nothing new costs one probe each, and no list
    before = a.counts();
    p = r.pcs[0].dev->poll();
    CHECK(p.ok() && !p.value.somethingNew);
    d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(0));
    CHECK_EQ(d.total(), uint64_t(3));  // two probes and the roster's next number
    // news still gets through
    idleWrite(r.pcs[1].root / "news.txt", idleBytes(95, 300));
    CHECK(r.pcs[1].dev->publish().ok());
    p = r.pcs[0].dev->poll();
    CHECK(p.ok() && p.value.somethingNew);
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK(hasFile(r, 0, "news.txt"));
    CHECK(hasFile(r, 0, "d0/f2_0"));
}

TEST(a_403_for_a_batch_that_is_there_is_an_error_not_nothing_new) {
    MemStore shared;
    ForbiddenMissingStore forbidden(shared);
    IdleRig r("poll_403_real", 3, &forbidden);
    r.fill(1, 300, 2);
    r.fill(2, 200, 3);
    for (int round = 0; round < 2; ++round)
        for (int i = 1; i < 3; ++i) CHECK(r.pcs[size_t(i)].dev->sync().ok());
    idleWrite(r.pcs[1].root / "secret.txt", idleBytes(94, 300));
    CHECK(r.pcs[1].dev->publish().ok());
    for (const auto &kv : shared.objects)
        if (kv.first.compare(0, 8, "journal/") == 0) forbidden.denied.insert(kv.first);
    auto p = r.pcs[0].dev->poll();
    CHECK(!p.ok());
    CHECK(p.status.code == Status::AccessRefused);
    CHECK(!r.pcs[0].dev->pull().ok());
}

// ---------------------------------------------------------------- the ledger

#include "pollschedule.h"

// Three computers, nothing changing, 30 days. Each is in use 8 hours a day (the other 16 it is off or asleep and
// asks nothing), keeps its program running all month, and asks by the schedule: poll() on the due times, with a
// search for new computers when the schedule says so. The program's own start (its full read) is not part of the
// month: it happens once, before the count starts. The counts print so docs/services.md can price them.
SLOW_TEST(ledger_three_computers_nothing_changing_for_a_simulated_month) {
    IdleRig r("ledger", 3);
    build(r);
    constexpr int64_t kDayMs = 24 * 3600 * 1000, kUseMs = 8 * 3600 * 1000;
    constexpr int kDays = 30;
    RequestCounts start[3];
    for (int i = 0; i < 3; ++i) start[i] = r.pcs[size_t(i)].store->counts();
    RequestCounts total;
    int polls[3] = {0, 0, 0}, searches[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        PollSchedule sched(0);
        // the three computers come on at different hours, which changes nothing about their own cost
        const int64_t offset = int64_t(i) * 3600 * 1000;
        for (int day = 0; day < kDays; ++day) {
            const int64_t wake = day * kDayMs + offset, end = wake + kUseMs;
            sched.localChange(wake);  // the user is back
            for (int64_t t = wake;;) {
                t = std::max(t, sched.nextPollAtMs());
                if (t >= end) break;
                const bool find = sched.findDevicesDue(t);
                auto p = r.pcs[size_t(i)].dev->poll(find);
                CHECK(p.ok());
                CHECK(!p.value.somethingNew);
                sched.polled(t, p.value.somethingNew, find);
                ++polls[i];
                if (find) ++searches[i];
            }
        }
    }
    for (int i = 0; i < 3; ++i) {
        const RequestCounts c = r.pcs[size_t(i)].store->counts() - start[i];
        std::printf("  computer %c: %d polls, %d searches for computers; %s\n", 'A' + i, polls[i], searches[i], c.text().c_str());
        CHECK_EQ(c.put + c.del, uint64_t(0));
        CHECK_EQ(c.bytesIn + c.bytesOut, uint64_t(0));
        CHECK_EQ(c.list, uint64_t(searches[i]));
        CHECK_EQ(c.get + c.range + c.head, uint64_t(polls[i]) * 3);  // one probe for each of the two others, and the roster's next number
        total += c;
    }
    std::printf("  all three, 30 days: %s\n", total.text().c_str());
    std::printf("  LEDGER list %llu get %llu\n", (unsigned long long)total.list, (unsigned long long)(total.get + total.range + total.head));
    CHECK(total.list < 1000);
    CHECK(total.get + total.range + total.head < 34000);
}

// ------------------------------------------------------- starting up and catching up

namespace {
struct StartupNumbers {
    RequestCounts restart, catchUp, join;
    size_t packsBefore = 0, packsAdded = 0;
    uint64_t batches = 0;
};

// a: a restart with nothing new. b: a pull after fifty changed files in new packs. c: a computer that joins.
StartupNumbers measureStartup(IdleRig &r, int batches) {
    StartupNumbers n;
    buildLongDrive(r, batches);
    n.packsBefore = packsInBucket(r.mem);
    n.batches = 0;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 8, "journal/") == 0) ++n.batches;
    CountingStore &a = *r.pcs[0].store;
    r.restart(0);
    auto before = a.counts();
    auto o = r.pcs[0].dev->pull();
    CHECK(o.ok());
    n.restart = a.counts() - before;
    fillFifty(r, 1, 77);
    CHECK(r.pcs[1].dev->publish().ok());
    n.packsAdded = packsInBucket(r.mem) - n.packsBefore;
    before = a.counts();
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(50));
    n.catchUp = a.counts() - before;
    CountingStore &c = *r.pcs[2].store;
    r.newComputerIn(2, "pc2b");
    before = c.counts();
    auto j = r.pcs[2].dev->pull();
    CHECK(j.ok());
    n.join = c.counts() - before;
    return n;
}
}  // namespace

SLOW_TEST(startup_and_catch_up_requests_on_a_long_drive) {
    IdleRig r("startup_long", 3);
    StartupNumbers n = measureStartup(r, 2000);
    std::printf("  drive: %llu batches, %zu packs, then %zu new packs\n", (unsigned long long)n.batches, n.packsBefore, n.packsAdded);
    std::printf("  STARTUP a restart:  %s\n", n.restart.text().c_str());
    std::printf("  STARTUP b catch-up: %s\n", n.catchUp.text().c_str());
    std::printf("  STARTUP c join:     %s\n", n.join.text().c_str());
    // what the state folder of the first computer holds after all of it
    uint64_t journalBytes = 0, packBytes = 0, otherBytes = 0, files = 0;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(r.pcs[0].state, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file()) continue;
        const std::string name = it->path().filename().string();
        const uint64_t size = std::filesystem::file_size(it->path());
        ++files;
        if (name.compare(0, 2, "j-") == 0) journalBytes += size;
        else if (name == "packs" || name == "unannounced") packBytes += size;
        else otherBytes += size;
    }
    std::printf("  STATE FOLDER: %llu files; journal cache %llu bytes, pack index and list %llu, the rest (snapshot, meta, identity) %llu\n",
                (unsigned long long)files, (unsigned long long)journalBytes, (unsigned long long)packBytes, (unsigned long long)otherBytes);
    // the second restart is as cheap as the first
    CountingStore &a = *r.pcs[0].store;
    r.restart(0);
    const auto before = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK_EQ((a.counts() - before).total(), uint64_t(9));  // the list, the three probes, the roster's three entries and next number, and policy/ (read once at open)
    CHECK_EQ((a.counts() - before).bytesIn, uint64_t(3 * 24));  // the roster's three entries
    CHECK_EQ(n.restart.list, uint64_t(2));  // the journal folders and policy/
    CHECK_EQ(n.restart.total(), uint64_t(9));
    CHECK_EQ(n.restart.bytesIn, uint64_t(3 * 24));  // the roster's three entries
    CHECK_EQ(n.catchUp.list, uint64_t(1));
    CHECK(n.catchUp.total() <= 4 + 2 * n.packsAdded + 50);
    CHECK_EQ(n.join.list, uint64_t(3));  // the checkpoint folder (nothing there in this drive), the journal folders, and policy/
    CHECK(n.join.total() < n.batches + 60);  // the journals once, and only the packs the files need
}
