// What asking "anything new?" costs in requests: measured on a drive of three
// computers and 2,000 files, and the month's ledger behind the idle-cost bar.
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

TEST(idle_measure_what_a_quiet_pull_and_sync_cost) {
    IdleRig r("idle_measure", 3);
    build(r);
    CountingStore &a = *r.pcs[0].store;
    auto before = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    std::printf("  idle pull:   %s\n", (a.counts() - before).text().c_str());
    before = a.counts();
    CHECK(r.pcs[0].dev->sync().ok());
    std::printf("  idle sync:   %s\n", (a.counts() - before).text().c_str());
    idleWrite(r.pcs[1].root / "d0" / "new.txt", idleBytes(99, 500));
    CHECK(r.pcs[1].dev->publish().ok());
    before = a.counts();
    auto p = r.pcs[0].dev->pull();
    CHECK(p.ok());
    CHECK_EQ(p.value.fetched, uint64_t(1));
    std::printf("  pull after one small change: %s\n", (a.counts() - before).text().c_str());
}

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
    CHECK_EQ(d.range + d.get + d.head, uint64_t(2));  // B and C, one probe each
    CHECK_EQ(d.total(), uint64_t(2));
    CHECK_EQ(p.value.storeRequests, uint64_t(2));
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
    CHECK_EQ(d.total(), uint64_t(3));
    before = a.counts();
    CHECK(r.pcs[0].dev->sync().ok());
    d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(1));
    CHECK_EQ(d.total(), uint64_t(3));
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
    CHECK_EQ(d.total(), uint64_t(3));  // B's new batch, B's next (not there), C's next (not there)
    CHECK(!hasFile(r, 0, "d0/new.txt"));  // poll changes nothing on disk
    before = a.counts();
    auto g = r.pcs[0].dev->pull();
    CHECK(g.ok());
    CHECK_EQ(g.value.fetched, uint64_t(1));
    CHECK(hasFile(r, 0, "d0/new.txt"));
    d = a.counts() - before;
    // the pull looks for the new piece's pack (one list of packs/, then that pack's two reads) and fetches the piece
    CHECK_EQ(d.list, uint64_t(1));
    CHECK(d.total() <= 5);
    CHECK_EQ(mostAskedJournalKey(a), 1);
    // and a second pull is a plain quiet one
    before = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    CHECK_EQ((a.counts() - before).total(), uint64_t(3));  // list of folders and two probes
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
    CHECK_EQ(d.list, uint64_t(2));  // the journal folders, and packs/
    CHECK(d.total() <= 9);          // folders, batch, two misses, packs/, the new pack's two reads, the piece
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
    // the folders of the journals, packs/, one list to confirm the first 403, and (a start looks for computers, and
    // where 403 means "not there" that look checks each journal once with a list) two more, one for each computer
    CHECK_EQ(d.list, uint64_t(5));
    CHECK(r.pcs[0].dev->pull().ok());
    // the meaning is remembered: nothing new costs one probe each, and no list
    before = a.counts();
    p = r.pcs[0].dev->poll();
    CHECK(p.ok() && !p.value.somethingNew);
    d = a.counts() - before;
    CHECK_EQ(d.list, uint64_t(0));
    CHECK_EQ(d.total(), uint64_t(2));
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
