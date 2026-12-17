// How a running computer learns, within one ordinary poll, of a computer it has never heard of: the roster
// (engine/roster.h), and what it costs in requests.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include "check.h"
#include "device.h"
#include "drivestate.h"
#include "memstore.h"
#include "platform.h"
#include "roster.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

// Forwards to another store; a test hangs a function on the writes that must not replace.
class HookStore : public ObjectStore {
public:
    explicit HookStore(ObjectStore &in) : in_(in) {}
    std::function<void(const std::string &)> beforePutIfAbsent;
    // Answers a write or a ranged read of a key in place of the store: return true after filling in the answer.
    std::function<bool(const std::string &, Status &)> failPutIfAbsent;
    std::function<bool(const std::string &, Result<Bytes> &)> answerRange;
    int rosterPuts = 0, rosterRanges = 0;  // requests that named a roster key
    Status put(const std::string &k, const Bytes &d) override { return in_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        if (k.compare(0, 7, "roster/") == 0) ++rosterPuts;
        if (beforePutIfAbsent) beforePutIfAbsent(k);
        Status forced;
        if (failPutIfAbsent && failPutIfAbsent(k, forced)) return forced;
        return in_.putIfAbsent(k, d);
    }
    Result<Bytes> get(const std::string &k) override { return in_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        if (k.compare(0, 7, "roster/") == 0) ++rosterRanges;
        Result<Bytes> forced;
        if (answerRange && answerRange(k, forced)) return forced;
        return in_.getRange(k, o, l);
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return in_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return in_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return in_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return in_.listFolders(p, n); }
    Status remove(const std::string &k) override { return in_.remove(k); }

private:
    ObjectStore &in_;
};

struct Node {
    fs::path root, state;
    std::unique_ptr<HookStore> hook;
    std::unique_ptr<CountingStore> store;
    std::unique_ptr<Device> dev;
    int64_t *clock = nullptr;
    Node(const fs::path &base, const std::string &name, MemStore &mem, int64_t *now,
         std::shared_ptr<const OwnedCrypto> crypto = nullptr, size_t changesPerBatch = 0) {
        root = base / name / "folder";
        state = base / name / "state";
        fs::create_directories(root);
        hook.reset(new HookStore(mem));
        store.reset(new CountingStore(*hook));
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = "Computer " + name;
        o.checkpointEveryBatches = ~0ull;
        o.checkpointEveryMs = 0;
        o.crypto = std::move(crypto);
        if (changesPerBatch) o.changesPerBatch = changesPerBatch;
        dev.reset(new Device(*store, root, state, o));
        clock = now;
        dev->hooks.clock = [now]() { return *now; };
    }
    void write(const std::string &rel, const std::string &text) {
        static int counter = 0;
        const fs::path p = root / rel;
        fs::create_directories(p.parent_path());
        {
            std::ofstream o(p, std::ios::binary | std::ios::trunc);
            o << text;
        }
        setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
    }
    bool has(const std::string &rel) const { return fs::exists(root / rel); }
};

fs::path freshBase(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

constexpr int64_t kStart = 1800000000000LL;

// One poll as the app makes it: the search for computers is asked for only when the schedule says so.
Result<PollSummary> appPoll(Node &n, bool &findDue) {
    auto p = n.dev->poll(findDue);
    if (p.ok()) findDue = p.value.nextPollFindsDevices;
    return p;
}

std::vector<std::string> rosterKeys(MemStore &mem) {
    std::vector<std::string> keys;
    for (const auto &kv : mem.objects)
        if (kv.first.compare(0, 7, "roster/") == 0) keys.push_back(kv.first);
    return keys;
}

bool contains(const Bytes &hay, const std::string &needle) {
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}
}  // namespace

TEST(a_running_computer_sees_a_new_computers_first_files_within_one_poll_interval) {
    const fs::path base = freshBase("roster_join");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    auto first = appPoll(b, findDue);  // B starts first: nothing is in the bucket yet
    CHECK(first.ok());
    CHECK(!first.value.somethingNew);
    Node a(base, "A", mem, &now);
    a.write("hello.txt", "from the second computer");
    CHECK(a.dev->sync().ok());  // A joins and publishes its first files
    now = first.value.nextPollAtMs;  // exactly one ordinary poll interval after B's first poll
    CHECK_EQ(now - kStart, kPollActiveMs);
    auto p = appPoll(b, findDue);
    CHECK(p.ok());
    CHECK(!p.value.listed);  // the ordinary poll: no search of the journal folders
    CHECK(p.value.somethingNew);
    if (p.value.somethingNew) CHECK(b.dev->pull().ok());  // as the app: it pulls only when the poll found news
    CHECK(b.has("hello.txt"));
}

TEST(two_computers_that_join_at_the_same_moment_both_end_in_the_roster) {
    const fs::path base = freshBase("roster_race");
    MemStore mem;
    int64_t now = kStart;
    Node c(base, "C", mem, &now);
    bool findDue = false;
    CHECK(appPoll(c, findDue).ok());
    Node a(base, "A", mem, &now), b(base, "B", mem, &now);
    CHECK(a.dev->pull().ok());  // both have looked at the empty roster
    CHECK(b.dev->pull().ok());
    // A is between its look and its write: B takes number 1 first.
    bool raced = false;
    a.hook->beforePutIfAbsent = [&](const std::string &k) {
        if (k != rosterKey(1) || raced) return;
        raced = true;
        CHECK(b.dev->publish().ok());  // (B has nothing yet: no entry) ...
        mem.objects[rosterKey(1)] = encodeRosterEntry(b.dev->id(), 1, nullptr);
    };
    a.write("a.txt", "a");
    CHECK(a.dev->sync().ok());
    CHECK(raced);
    CHECK_EQ(rosterKeys(mem).size(), size_t(2));
    auto e1 = decodeRosterEntry(mem.objects[rosterKey(1)], 1, nullptr);
    auto e2 = decodeRosterEntry(mem.objects[rosterKey(2)], 2, nullptr);
    CHECK(e1.ok() && e2.ok());
    CHECK(e1.value == b.dev->id());
    CHECK(e2.value == a.dev->id());
    // And two computers that really publish together, one after the other: three entries for three.
    b.write("b.txt", "b");
    CHECK(b.dev->sync().ok());
    CHECK_EQ(rosterKeys(mem).size(), size_t(2));  // B was already named
    now += kPollActiveMs;
    auto p = appPoll(c, findDue);
    CHECK(p.ok());
    CHECK_EQ(p.value.newDevices, uint64_t(2));
    CHECK(c.dev->pull().ok());
    CHECK(c.has("a.txt") && c.has("b.txt"));
}

TEST(with_no_roster_a_new_computer_waits_for_the_scheduled_list_and_the_next_publish_makes_the_roster) {
    const fs::path base = freshBase("roster_missing");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    CHECK(appPoll(b, findDue).ok());
    Node a(base, "A", mem, &now);  // an old drive's computer: it publishes, then the roster is gone
    a.write("one.txt", "1");
    CHECK(a.dev->sync().ok());
    for (const std::string &k : rosterKeys(mem)) mem.objects.erase(k);
    now += kPollActiveMs;
    auto p = appPoll(b, findDue);
    CHECK(p.ok() && !p.value.somethingNew && p.value.newDevices == 0);  // as before the roster: not found yet
    p = appPoll(b, findDue = true);  // the scheduled list finds it
    CHECK(p.ok() && p.value.listed && p.value.newDevices == 1);
    CHECK(b.dev->pull().ok());
    CHECK(b.has("one.txt"));
    // A is started again and publishes: it sees it is not named, and names itself.
    a.dev.reset(new Device(*a.store, a.root, a.state, Device::Options()));
    a.dev.reset();
    Node a2(base, "A", mem, &now);
    a2.write("two.txt", "2");
    CHECK(a2.dev->sync().ok());
    CHECK_EQ(rosterKeys(mem).size(), size_t(1));
    // ... and a computer that has never heard of A learns it from the roster alone.
    Node d(base, "D", mem, &now);
    CHECK(d.dev->poll().ok());
    CHECK(d.dev->pull().ok());
    CHECK(d.has("two.txt"));
}

TEST(a_damaged_roster_entry_is_skipped_and_the_list_still_finds_the_computer) {
    for (int how = 0; how < 3; ++how) {
        const fs::path base = freshBase("roster_damaged" + std::to_string(how));
        MemStore mem;
        int64_t now = kStart;
        Node b(base, "B", mem, &now);
        bool findDue = false;
        CHECK(appPoll(b, findDue).ok());
        Node a(base, "A", mem, &now);
        a.write("x.txt", "x");
        CHECK(a.dev->sync().ok());
        Bytes &o = mem.objects[rosterKey(1)];
        if (how == 0) o[2] ^= 0x10;  // the id of a plain entry is not sealed: a flip there only names another computer (the stale case)
        else if (how == 1) o.resize(o.size() / 2);
        else o.assign(5000, 0x41);  // too long to be an entry
        now += kPollActiveMs;
        auto p = appPoll(b, findDue);
        CHECK(p.ok());
        CHECK(!p.value.somethingNew);  // nothing read from a damaged entry
        const auto before = b.store->counts();
        p = appPoll(b, findDue);  // and the damaged number is not asked for again
        CHECK(p.ok());
        CHECK_EQ((b.store->counts() - before).total(), uint64_t(1));  // only the roster next number: A is not known
        p = appPoll(b, findDue = true);
        CHECK(p.ok() && p.value.newDevices == 1);
        CHECK(b.dev->pull().ok());
        CHECK(b.has("x.txt"));
    }
}

TEST(a_roster_name_with_no_journal_costs_the_probation_asks_in_all_and_then_nothing) {
    const fs::path base = freshBase("roster_stale");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    CHECK(appPoll(b, findDue).ok());
    DeviceId ghost{};
    ghost[0] = 0x77;
    mem.objects[rosterKey(1)] = encodeRosterEntry(ghost, 1, nullptr);
    uint64_t extra = 0;
    for (int i = 0; i < 8; ++i) {
        now += kPollActiveMs;
        const auto before = b.store->counts();
        auto p = appPoll(b, findDue);
        CHECK(p.ok());
        CHECK(!p.value.somethingNew);  // a name with no journal is not news: no new schedule, no pull
        CHECK_EQ(p.value.newDevices, uint64_t(0));
        const auto d = b.store->counts() - before;
        CHECK_EQ(d.list, uint64_t(0));
        // The quiet cost is the next roster number; the first poll also read the entry itself.
        const uint64_t base1 = i == 0 ? 2 : 1;
        extra += d.total() - base1;
        if (i >= int(kRosterProbationAsks)) CHECK_EQ(d.total(), uint64_t(1));
    }
    CHECK_EQ(extra, uint64_t(kRosterProbationAsks));
    // Dropped names are not saved: a restart does not ask for the ghost either (the roster is read again, once).
    b.dev.reset(new Device(*b.store, b.root, b.state, Device::Options()));
    Node a(base, "A", mem, &now);  // a real computer joins after the ghost
    a.write("real.txt", "r");
    CHECK(a.dev->sync().ok());
    now += kPollActiveMs;
    auto p = appPoll(b, findDue);
    CHECK(p.ok() && p.value.somethingNew);
    CHECK(b.dev->pull().ok());
    CHECK(b.has("real.txt"));
}

TEST(a_roster_name_whose_journal_appears_on_a_later_probation_poll_is_kept) {
    const fs::path base = freshBase("roster_late");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    CHECK(appPoll(b, findDue).ok());
    Node a(base, "A", mem, &now);
    CHECK(a.dev->pull().ok());  // opened: it has its id
    mem.objects[rosterKey(1)] = encodeRosterEntry(a.dev->id(), 1, nullptr);  // named, nothing written yet
    now += kPollActiveMs;
    auto p = appPoll(b, findDue);
    CHECK(p.ok() && !p.value.somethingNew && p.value.newDevices == 0);
    a.write("late.txt", "l");
    CHECK(a.dev->sync().ok());  // it finds its own name: no second entry
    CHECK_EQ(rosterKeys(mem).size(), size_t(1));
    now += kPollActiveMs;
    p = appPoll(b, findDue);
    CHECK(p.ok() && p.value.somethingNew && p.value.newDevices == 1);
    CHECK(b.dev->pull().ok());
    CHECK(b.has("late.txt"));
    const auto before = b.store->counts();
    now += kPollActiveMs;
    p = appPoll(b, findDue);
    CHECK(p.ok() && !p.value.somethingNew);
    CHECK_EQ((b.store->counts() - before).total(), uint64_t(2));  // A's next batch, the roster's next number
}

TEST(a_store_that_refuses_roster_writes_does_not_stop_a_publish_and_is_not_asked_again) {
    for (int how = 0; how < 1; ++how) {   // access refused: it will not go away (a lost connection is the next two tests)
        const fs::path base = freshBase("roster_refused" + std::to_string(how));
        MemStore mem;
        int64_t now = kStart;
        Node a(base, "A", mem, &now);
        const Status::Code code = how == 0 ? Status::AccessRefused : how == 1 ? Status::IoError : Status::Unavailable;
        a.hook->failPutIfAbsent = [&](const std::string &k, Status &s) {
            if (k.compare(0, 7, "roster/") != 0) return false;
            s = Status::error(code, "refused");
            return true;
        };
        a.write("one.txt", "1");
        CHECK(a.dev->sync().ok());
        CHECK_EQ(a.hook->rosterPuts, 1);
        CHECK(!mem.objects.empty());
        bool batch = false;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 8, "journal/") == 0) batch = true;
        CHECK(batch);
        a.write("two.txt", "2");
        const int puts = a.hook->rosterPuts, reads = a.hook->rosterRanges;
        CHECK(a.dev->sync().ok());
        CHECK_EQ(a.hook->rosterPuts, puts);  // not asked again in this run
        CHECK_EQ(a.hook->rosterRanges, reads);
    }
}

TEST(a_lost_connection_on_the_join_write_is_retried_and_the_roster_still_finds_a_newcomer) {
    for (int how = 0; how < 2; ++how) {
        const fs::path base = freshBase("roster_lost" + std::to_string(how));
        MemStore mem;
        int64_t now = kStart;
        Node a(base, "A", mem, &now);
        int lost = 1;
        a.hook->failPutIfAbsent = [&](const std::string &k, Status &s) {
            if (k.compare(0, 7, "roster/") != 0 || lost == 0) return false;
            --lost;
            s = Status::error(how == 0 ? Status::IoError : Status::Unavailable, "connection lost");
            return true;
        };
        a.write("one.txt", "1");
        CHECK(a.dev->sync().ok());
        CHECK_EQ(a.hook->rosterPuts, 1);
        CHECK(rosterKeys(mem).empty());   // not in the roster yet
        bool findDue = false;
        auto first = appPoll(a, findDue);
        CHECK(first.ok());
        // A newcomer joins the roster and publishes its first files.
        Node c(base, "C", mem, &now);
        c.write("hello.txt", "from the newcomer");
        CHECK(c.dev->sync().ok());
        // The ordinary poll (no search of the journal folders) still learns of it from the roster, with no restart.
        now = first.value.nextPollAtMs;
        auto p = appPoll(a, findDue);
        CHECK(p.ok());
        CHECK(!p.value.listed);
        CHECK(p.value.somethingNew);   // before the fix: the failed join had turned roster reads off for the run
        if (p.value.somethingNew) CHECK(a.dev->pull().ok());
        CHECK(a.has("hello.txt"));
        // The next publish joins again: one more write, and now A is named.
        a.write("two.txt", "2");
        CHECK(a.dev->sync().ok());
        CHECK_EQ(a.hook->rosterPuts, 2);
        CHECK_EQ(rosterKeys(mem).size(), size_t(2));
        a.write("three.txt", "3");
        CHECK(a.dev->sync().ok());
        CHECK_EQ(a.hook->rosterPuts, 2);   // named now: no more writes
    }
}

TEST(a_join_that_keeps_failing_for_a_temporary_reason_is_tried_once_per_publish) {
    const fs::path base = freshBase("roster_lost_again");
    MemStore mem;
    int64_t now = kStart;
    Node a(base, "A", mem, &now, nullptr, 1);   // one change to a batch: several batches in a publish
    a.hook->failPutIfAbsent = [&](const std::string &k, Status &s) {
        if (k.compare(0, 7, "roster/") != 0) return false;
        s = Status::error(Status::Unavailable, "no connection");
        return true;
    };
    for (int i = 0; i < 3; ++i) {
        a.write("f" + std::to_string(i) + ".txt", std::to_string(i));
        a.write("g" + std::to_string(i) + ".txt", std::to_string(i));
        CHECK(a.dev->sync().ok());
        CHECK_EQ(a.hook->rosterPuts, i + 1);   // one try for the publish, not one for each of its batches
    }
}

TEST(a_failing_roster_read_does_not_fail_a_poll_or_an_open_and_is_tried_again_next_poll) {
    const fs::path base = freshBase("roster_read_fails");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    Node a(base, "A", mem, &now);
    a.write("one.txt", "1");
    CHECK(a.dev->sync().ok());
    bool failing = true;
    b.hook->answerRange = [&](const std::string &k, Result<Bytes> &r) {
        if (!failing || k.compare(0, 7, "roster/") != 0) return false;
        r.status = Status::error(Status::IoError, "outage");
        return true;
    };
    auto first = appPoll(b, findDue);  // the opening poll, with a roster that cannot be read
    CHECK(first.ok());
    auto lst = appPoll(b, findDue = true);
    CHECK(lst.ok() && lst.value.newDevices >= 0);
    CHECK(b.dev->pull().ok());
    CHECK(b.has("one.txt"));
    a.write("two.txt", "2");
    CHECK(a.dev->sync().ok());
    now += kPollActiveMs;
    const auto before = b.store->counts();
    auto p = appPoll(b, findDue = false);
    CHECK(p.ok() && p.value.newBatches > 0);  // the known computer's news comes through
    CHECK_EQ((b.store->counts() - before).list, uint64_t(0));  // and the device was not opened again
    CHECK(b.dev->pull().ok());
    CHECK(b.has("two.txt"));
    failing = false;  // the roster is read from where it was
    p = appPoll(b, findDue);
    CHECK(p.ok());
    CHECK_EQ(b.hook->rosterRanges > 0, true);
}

TEST(a_roster_reply_that_is_not_an_entry_is_skipped_without_failing_anything) {
    const fs::path base = freshBase("roster_big_reply");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    CHECK(appPoll(b, findDue).ok());
    Node a(base, "A", mem, &now);
    a.write("x.txt", "x");
    CHECK(a.dev->sync().ok());
    // A store that ignores the range and answers with a large body.
    b.hook->answerRange = [&](const std::string &k, Result<Bytes> &r) {
        if (k.compare(0, 7, "roster/") != 0) return false;
        auto whole = mem.get(k);
        if (!whole.ok()) { r.status = whole.status; return true; }
        r.value.assign(100000, 0x41);
        return true;
    };
    now += kPollActiveMs;
    auto p = appPoll(b, findDue);
    CHECK(p.ok() && !p.value.somethingNew);
    p = appPoll(b, findDue = true);  // the list still finds it
    CHECK(p.ok() && p.value.newDevices == 1);
}

TEST(a_join_that_cannot_finish_is_tried_once_in_a_run) {
    const fs::path base = freshBase("roster_gave_up");
    MemStore mem;
    int64_t now = kStart;
    Node a(base, "A", mem, &now);
    a.hook->failPutIfAbsent = [&](const std::string &k, Status &s) {
        if (k.compare(0, 7, "roster/") != 0) return false;
        s = Status::error(Status::Exists, "taken");  // always lost the race
        return true;
    };
    a.write("one.txt", "1");
    CHECK(a.dev->sync().ok());
    CHECK_EQ(a.hook->rosterPuts, 16);
    CHECK_EQ(a.hook->rosterRanges, 16 + 2);  // 16 tries, and the reads of the open and of the pull
    a.write("two.txt", "2");
    CHECK(a.dev->sync().ok());
    CHECK_EQ(a.hook->rosterPuts, 16);  // not tried again
    CHECK_EQ(a.hook->rosterRanges, 16 + 2 + 1);  // only the pull's one read of the next number
}

TEST(a_roster_longer_than_the_cap_is_walked_up_to_the_cap_and_then_left_alone) {
    const fs::path base = freshBase("roster_cap");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    CHECK(appPoll(b, findDue).ok());
    for (uint64_t n = 1; n <= kRosterMaxEntries + 10; ++n) {
        DeviceId junk{};
        junk[0] = uint8_t(n);
        junk[1] = uint8_t(n >> 8);
        junk[2] = 0x55;
        mem.objects[rosterKey(n)] = encodeRosterEntry(junk, n, nullptr);
    }
    const int start = b.hook->rosterRanges;
    for (int polls = 0; polls < 40; ++polls) {
        now += kPollActiveMs;
        CHECK(appPoll(b, findDue).ok());
    }
    CHECK_EQ(b.hook->rosterRanges - start, int(kRosterMaxEntries));  // the cap and no more
    const int at = b.hook->rosterRanges;
    for (int i = 0; i < 5; ++i) {
        now += kPollActiveMs;
        CHECK(appPoll(b, findDue).ok());
    }
    CHECK_EQ(b.hook->rosterRanges, at);
    // A new computer's one join walks to the cap (a refresh's worth at a time), and stops there.
    Node a(base, "A", mem, &now);
    a.write("a.txt", "a");
    CHECK(a.dev->sync().ok());
    const int puts = a.hook->rosterPuts;
    CHECK_EQ(puts, 15);
    CHECK_EQ(a.hook->rosterRanges, int(kRosterMaxEntries));
    a.write("a2.txt", "a2");
    CHECK(a.dev->sync().ok());
    CHECK_EQ(a.hook->rosterPuts, puts);
    CHECK_EQ(a.hook->rosterRanges, int(kRosterMaxEntries));
}

TEST(on_an_encrypted_drive_the_roster_holds_no_name_and_opens_only_where_it_was_written) {
    const fs::path base = freshBase("roster_encrypted");
    MemStore mem;
    int64_t now = kStart;
    auto crypto = OwnedCrypto::make(DriveKey::generate());
    Node b(base, "B", mem, &now, crypto);
    bool findDue = false;
    auto first = appPoll(b, findDue);
    CHECK(first.ok());
    Node a(base, "A", mem, &now, crypto);
    a.write("secret.txt", "s");
    CHECK(a.dev->sync().ok());
    CHECK_EQ(rosterKeys(mem).size(), size_t(1));
    const Bytes &o = mem.objects[rosterKey(1)];
    CHECK_EQ(o.size(), size_t(8 + 16 + kSealOverhead));
    CHECK(!contains(o, "Computer A"));
    CHECK(!contains(o, "Computer"));
    const DeviceId id = a.dev->id();
    CHECK(std::search(o.begin(), o.end(), id.begin(), id.end()) == o.end());  // not even the id
    CHECK(decodeRosterEntry(o, 1, crypto->crypto()).ok());
    CHECK(!decodeRosterEntry(o, 2, crypto->crypto()).ok());  // a copy under another number does not open
    CHECK(!decodeRosterEntry(o, 1, nullptr).ok());
    auto other = OwnedCrypto::make(DriveKey::generate());
    CHECK(!decodeRosterEntry(o, 1, other->crypto()).ok());
    now = first.value.nextPollAtMs;
    auto p = appPoll(b, findDue);
    CHECK(p.ok() && !p.value.listed && p.value.somethingNew);
    CHECK(b.dev->pull().ok());
    CHECK(b.has("secret.txt"));
}

TEST(a_poll_costs_one_request_per_other_computer_and_one_for_the_roster_and_a_first_publish_one_put) {
    const fs::path base = freshBase("roster_counts");
    MemStore mem;
    int64_t now = kStart;
    Node a(base, "A", mem, &now), b(base, "B", mem, &now);
    a.write("a.txt", "a");
    b.write("b.txt", "b");
    auto before = a.store->counts();
    CHECK(a.dev->sync().ok());
    const auto firstSync = a.store->counts() - before;
    CHECK(b.dev->sync().ok());
    CHECK(a.dev->sync().ok());
    a.write("a2.txt", "a2");
    before = a.store->counts();
    CHECK(a.dev->sync().ok());
    const auto laterSync = a.store->counts() - before;
    // The first publish makes two puts more than a later one (the roster entry, and the stamp object the open leaves, protocol.h), and nothing else is different in the writes.
    CHECK_EQ(firstSync.put, laterSync.put + 2);
    CHECK_EQ(rosterKeys(mem).size(), size_t(2));
    // A quiet poll: B's next batch, and the roster's next number.
    before = a.store->counts();
    auto p = a.dev->poll();
    CHECK(p.ok() && !p.value.somethingNew);
    auto d = a.store->counts() - before;
    CHECK_EQ(d.list, uint64_t(0));
    CHECK_EQ(d.range + d.get + d.head, uint64_t(2));
    CHECK_EQ(d.total(), uint64_t(2));
    CHECK_EQ(p.value.storeRequests, uint64_t(2));
    CHECK_EQ(d.bytesIn, uint64_t(0));
    // Two more computers have joined: one more request per computer, and the roster is still one.
    Node c(base, "C", mem, &now), e(base, "E", mem, &now);
    c.write("c.txt", "c");
    e.write("e.txt", "e");
    CHECK(c.dev->sync().ok());
    CHECK(e.dev->sync().ok());
    p = a.dev->poll();
    CHECK(p.ok() && p.value.newDevices == 2);
    before = a.store->counts();
    p = a.dev->poll();
    CHECK(p.ok());
    d = a.store->counts() - before;
    CHECK_EQ(d.total(), uint64_t(4));  // B, C, E, and the roster
    CHECK_EQ(d.list, uint64_t(0));
}
