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
    Status put(const std::string &k, const Bytes &d) override { return in_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override {
        if (beforePutIfAbsent) beforePutIfAbsent(k);
        return in_.putIfAbsent(k, d);
    }
    Result<Bytes> get(const std::string &k) override { return in_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return in_.getRange(k, o, l); }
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
         std::shared_ptr<const OwnedCrypto> crypto = nullptr) {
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

TEST(a_roster_that_names_a_computer_with_no_journal_costs_one_more_request_and_nothing_else) {
    const fs::path base = freshBase("roster_stale");
    MemStore mem;
    int64_t now = kStart;
    Node b(base, "B", mem, &now);
    bool findDue = false;
    CHECK(appPoll(b, findDue).ok());
    DeviceId ghost{};
    ghost[0] = 0x77;
    mem.objects[rosterKey(1)] = encodeRosterEntry(ghost, 1, nullptr);
    now += kPollActiveMs;
    auto p = appPoll(b, findDue);
    CHECK(p.ok());
    CHECK_EQ(p.value.newDevices, uint64_t(1));
    CHECK_EQ(p.value.newBatches, uint64_t(0));
    CHECK(b.dev->pull().ok());
    const auto before = b.store->counts();
    now += kPollActiveMs;
    p = appPoll(b, findDue);
    CHECK(p.ok() && !p.value.somethingNew);
    CHECK_EQ((b.store->counts() - before).total(), uint64_t(2));  // the ghost's journal, the roster's next number
    Node a(base, "A", mem, &now);  // a real computer joins after the ghost
    a.write("real.txt", "r");
    CHECK(a.dev->sync().ok());
    now += kPollActiveMs;
    p = appPoll(b, findDue);
    CHECK(p.ok() && p.value.somethingNew);
    CHECK(b.dev->pull().ok());
    CHECK(b.has("real.txt"));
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
    // The first publish makes one put more than a later one, and nothing else is different in the writes.
    CHECK_EQ(firstSync.put, laterSync.put + 1);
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
