// Drive checkpoints: a computer that joins reads one object instead of every batch of every computer.
// The main test is equality: a joiner that starts from a checkpoint and reads the batches after it ends
// with exactly the state of one that read everything. The rest is what a bucket may do to a checkpoint
// (every damage is skipped and the full read happens), and when a computer writes and deletes them.
#include <algorithm>
#include <cstddef>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include "check.h"
#include "checkpoint.h"
#include "device.h"
#include "drivekey.h"
#include "idle_rig.h"
#include "memstore.h"
#include "platform.h"

using namespace jd;
using namespace jdtest;
namespace fs = std::filesystem;

extern std::atomic<size_t> gBiggestAlloc;  // counted in pack_test.cpp

namespace {

// Forwards to another store, counts the lists of checkpoint/, and can hide that folder (a reader that
// never sees a checkpoint: the reference that reads everything).
class Spy : public ObjectStore {
public:
    Spy(ObjectStore &in, bool hideIt) : in_(in) { hide = hideIt; }
    int checkpointLists = 0;
    bool hide = false;
    uint64_t biggestRange = 0, wholeGets = 0;  // of checkpoint objects: the longest range asked for, and gets without a range
    Status put(const std::string &k, const Bytes &d) override { return in_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return in_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override {
        if (k.compare(0, 11, "checkpoint/") == 0) ++wholeGets;
        return in_.get(k);
    }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        if (k.compare(0, 11, "checkpoint/") == 0) biggestRange = std::max(biggestRange, l);
        return in_.getRange(k, o, l);
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return in_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return in_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        if (p.compare(0, 11, "checkpoint/") == 0) {
            ++checkpointLists;
            if (hide) return {};
        }
        return in_.list(p, a, n);
    }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return in_.listFolders(p, n); }
    Status remove(const std::string &k) override { return in_.remove(k); }

private:
    ObjectStore &in_;
};

struct Pc {
    fs::path root, state;
    std::unique_ptr<Spy> spy;
    std::unique_ptr<CountingStore> store;
    std::unique_ptr<Device> dev;
};

struct Rig {
    MemStore mem;
    fs::path base;
    std::shared_ptr<const OwnedCrypto> crypto;
    int64_t now = 1800000000000LL;
    uint64_t every;
    int64_t everyMs;
    uint64_t maxBytes = 0, maxChanges = 0;  // the test limits of every computer added from now on
    std::vector<std::unique_ptr<Pc>> pcs;
    bool wasDurable;
    Rig(const std::string &name, bool encrypted, uint64_t everyBatches = 5, int64_t ms = 3600000) : every(everyBatches), everyMs(ms) {
        wasDurable = durableCalls();
        setDurableCalls(false);  // a model of a power cut is not what these tests are about, and the flushes cost minutes
        base = fs::path(JD_TEST_TMP) / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        if (encrypted) crypto = OwnedCrypto::make(DriveKey::generate());
    }
    ~Rig() {
        setDurableCalls(wasDurable);
        pcs.clear();
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    // A new computer (a new state folder). `reference`: it never sees a checkpoint and never writes one.
    Pc &add(const std::string &name, bool reference = false) {
        auto p = std::make_unique<Pc>();
        p->root = base / name / "folder";
        p->state = base / name / "state";
        fs::create_directories(p->root);
        p->spy.reset(new Spy(mem, reference));
        p->store.reset(new CountingStore(*p->spy));
        Device::Options o;
        o.displayName = name;
        o.reserveBytes = 1 << 20;
        o.packTarget = 64 << 10;
        o.crypto = crypto;
        o.checkpointEveryBatches = reference ? ~0ull : every;
        o.checkpointEveryMs = everyMs;
        o.checkpointMaxBytes = maxBytes;
        o.checkpointMaxChanges = maxChanges;
        p->dev.reset(new Device(*p->store, p->root, p->state, o));
        p->dev->hooks.clock = [this] { return now; };
        pcs.push_back(std::move(p));
        return *pcs.back();
    }
    Pc &pc(size_t i) { return *pcs[i]; }
    void sync(size_t i) {
        auto r = pc(i).dev->sync();
        CHECK(r.ok());
        if (!r.ok()) std::printf("  sync: %s\n", r.status.message.c_str());
    }
    std::vector<std::string> checkpoints() {
        std::vector<std::string> v;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 11, "checkpoint/") == 0) v.push_back(kv.first);
        return v;
    }
    size_t journalBatches() {
        size_t n = 0;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 8, "journal/") == 0) ++n;
        return n;
    }
};

int stampCounter = 0;
void put(const fs::path &p, const std::string &text) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o << text;
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++stampCounter) * 1000 + 123);
}

// Three computers, edits, a conflict, a delete, a rename, an empty folder, and enough batches (with the
// clock moving) that checkpoints are written; then the clock stops, a fourth computer joins and writes
// (so it is not in the newest checkpoint's list), and the first two write more (the tail).
void buildScenario(Rig &r) {
    r.add("A");
    r.add("B");
    r.add("C");
    for (int i = 0; i < 8; ++i) put(r.pc(0).root / "d" / ("a" + std::to_string(i) + ".txt"), "alpha " + std::to_string(i));
    r.sync(0);
    r.sync(1);
    r.sync(2);
    put(r.pc(0).root / "shared.txt", "version zero");
    r.sync(0);
    r.sync(1);
    put(r.pc(0).root / "shared.txt", "edited by A");
    put(r.pc(1).root / "shared.txt", "edited by B, longer");
    r.sync(0);
    r.sync(1);
    r.sync(0);
    r.sync(1);
    fs::remove(r.pc(0).root / "d" / "a1.txt");
    fs::create_directories(r.pc(1).root / "moved");
    fs::rename(r.pc(1).root / "d" / "a2.txt", r.pc(1).root / "moved" / "a2.txt");
    fs::create_directories(r.pc(0).root / "empty folder");
    r.sync(0);
    r.sync(1);
    r.sync(2);
    for (int round = 0; round < 10; ++round) {
        r.now += 2 * 3600 * 1000;
        put(r.pc(0).root / "rounds" / ("a" + std::to_string(round)), "round " + std::to_string(round) + " from A");
        put(r.pc(1).root / "rounds" / ("b" + std::to_string(round)), "round " + std::to_string(round) + " from B");
        if (round % 3 == 2) fs::remove(r.pc(0).root / "d" / ("a" + std::to_string(round / 3 + 3) + ".txt"));
        r.sync(0);
        r.sync(1);
    }
    r.add("D");
    put(r.pc(3).root / "from_d.txt", "written by a computer the checkpoint does not list");
    r.sync(3);
    for (int i = 0; i < 4; ++i) {
        put(r.pc(0).root / "tail" / ("a" + std::to_string(i)), "tail A " + std::to_string(i));
        put(r.pc(1).root / "tail" / ("b" + std::to_string(i)), "tail B " + std::to_string(i));
        r.sync(0);
        r.sync(1);
    }
}

bool sameView(Rig &r, Device &a, Device &b) {
    const State sa = a.knownDriveState(), sb = b.knownDriveState();
    if (!(sa == sb)) {
        std::printf("  states differ: files %zu vs %zu, folders %zu vs %zu, notnamed %llu vs %llu\n", sa.files.size(), sb.files.size(),
                    sa.folders.size(), sb.folders.size(), (unsigned long long)sa.copiesNotNamed, (unsigned long long)sb.copiesNotNamed);
        return false;
    }
    for (const auto &p : r.pcs) {
        uint64_t x = 0, y = 0;
        const bool kx = a.knownSequence(p->dev->id(), x), ky = b.knownSequence(p->dev->id(), y);
        (void)kx; (void)ky;
        if (x != y) {
            std::printf("  sequence differs for %s: %d/%llu vs %d/%llu\n", p->dev->name().c_str(), kx, (unsigned long long)x, ky, (unsigned long long)y);
            return false;
        }
    }
    return true;
}

std::map<std::string, std::string> imageOf(const fs::path &root) {
    std::map<std::string, std::string> m;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string rel = fs::relative(it->path(), root).generic_string();
        if (it->is_directory()) m[rel + "/"] = "";
        else if (it->is_regular_file()) {
            std::ifstream in(it->path(), std::ios::binary);
            m[rel] = std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
    }
    return m;
}

// The checkpoint view of a joiner and the full-read view of another must be one and the same.
void joinersAgree(Rig &r, const char *tag, int expectCheckpoint, uint64_t expectRejected = 0) {
    Pc &full = r.add(std::string("full-") + tag, true);
    CHECK(full.dev->pull().ok());
    Pc &cp = r.add(std::string("cp-") + tag);
    CHECK(cp.dev->pull().ok());
    if (expectCheckpoint >= 0) CHECK_EQ(cp.dev->openReport().checkpointUsed, expectCheckpoint != 0);
    CHECK_EQ(full.dev->openReport().checkpointUsed, false);
    CHECK(cp.dev->openReport().checkpointsRejected >= expectRejected);
    CHECK(sameView(r, *full.dev, *cp.dev));
    CHECK(imageOf(full.root) == imageOf(cp.root));
    CHECK(!imageOf(cp.root).empty());
}

// Opens a checkpoint object into its content and writes one back, for forging.
Bytes plainBodyOf(Rig &r, const std::string &key) {
    const Bytes &obj = r.mem.objects[key];
    if (!r.crypto) return obj;
    Opened o = open(*r.crypto->crypto()->ring, Purpose::Journals, obj, checkpointAssociated(key));
    CHECK(o.ok());
    return o.data;
}
Bytes sealedFor(const std::shared_ptr<const OwnedCrypto> &c, const Bytes &body, const std::string &key) {
    return c ? seal(*c->crypto()->key, Purpose::Journals, body, checkpointAssociated(key)) : body;
}
CheckpointContent contentOf(Rig &r, const std::string &key) {
    auto c = decodeCheckpoint(r.mem.objects[key], key, r.crypto ? r.crypto->crypto() : nullptr);
    CHECK(c.ok());
    return c.value;
}
std::vector<CheckpointSource> sourcesOf(const CheckpointContent &c) {
    std::vector<CheckpointSource> out;
    size_t at = 0;
    for (const auto &p : c.positions) {
        CheckpointSource s;
        s.device = p.first;
        for (uint64_t i = 0; i < p.second; ++i) s.batches.push_back(std::make_shared<const Batch>(c.batches[at++]));
        out.push_back(std::move(s));
    }
    return out;
}
void put32le(Bytes &b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void put64le(Bytes &b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i))); }
Bytes bodyStart(uint32_t version, uint32_t devices) {
    const uint8_t magic[8] = {'J', 'D', 'C', 'K', 'P', 'T', 0x1A, '\n'};
    Bytes b(magic, magic + 8);
    put32le(b, version);
    put32le(b, devices);
    return b;
}

// Every checkpoint in the bucket is changed (the newest is not the only one a reader may fall back to).
void tamperAll(Rig &r, const std::function<Bytes(const std::string &key, const Bytes &obj)> &f) {
    for (const std::string &k : r.checkpoints()) {
        Bytes changed = f(k, r.mem.objects[k]);
        r.mem.objects[k] = std::move(changed);
    }
}

}  // namespace

TEST(the_default_rule_is_five_hundred_batches_and_one_a_day) {
    Device::Options o;
    CHECK_EQ(o.checkpointEveryBatches, uint64_t(500));
    CHECK_EQ(o.checkpointEveryMs, int64_t(24) * 3600 * 1000);
}

TEST(a_checkpoint_name_sorts_by_total_and_only_exact_names_parse) {
    DeviceId d{};
    d[15] = 0xAB;
    const std::string k = checkpointKey(1900, d);
    CHECK_EQ(k, std::string("checkpoint/000000001900-000000000000000000000000000000ab"));
    uint64_t total = 0;
    DeviceId w{};
    CHECK(parseCheckpointKey(k, total, w) && total == 1900 && w == d);
    CHECK(checkpointKey(99, d) < checkpointKey(100, d));
    CHECK(checkpointKey(999, d) < checkpointKey(1000, d));
    CHECK(!parseCheckpointKey("checkpoint/000000000000-000000000000000000000000000000ab", total, w));  // total 0
    CHECK(!parseCheckpointKey("checkpoint/00000000190-000000000000000000000000000000ab", total, w));
    CHECK(!parseCheckpointKey("checkpoint/000000001900-000000000000000000000000000000AB", total, w));
    CHECK(!parseCheckpointKey(k + "x", total, w));
    CHECK(!parseCheckpointKey("checkpoints/000000001900-000000000000000000000000000000ab", total, w));
}

TEST(a_joiner_that_starts_from_a_checkpoint_has_exactly_the_state_of_a_full_read_plain) {
    Rig r("ckpt_equal_plain", false);
    buildScenario(r);
    CHECK(r.checkpoints().size() >= 1);
    joinersAgree(r, "x", 1);
    // the conflict is in what both ended with
    bool copy = false;
    for (const auto &kv : imageOf(r.pc(r.pcs.size() - 1).root))
        if (kv.first.find("shared (changed on") == 0) copy = true;
    CHECK(copy);
    // D is not in the newest checkpoint's list: the joiner took it from its first batch
    uint64_t dseq = 0;
    CHECK(r.pc(r.pcs.size() - 1).dev->knownSequence(r.pc(3).dev->id(), dseq) && dseq >= 1);
}

TEST(a_joiner_that_starts_from_a_checkpoint_has_exactly_the_state_of_a_full_read_encrypted) {
    Rig r("ckpt_equal_enc", true);
    buildScenario(r);
    CHECK(r.checkpoints().size() >= 1);
    // sealed: no path or name can be read in a checkpoint
    for (const std::string &k : r.checkpoints()) {
        const std::string s(r.mem.objects[k].begin(), r.mem.objects[k].end());
        CHECK(s.find("shared.txt") == std::string::npos);
        CHECK(s.find("JDCKPT") == std::string::npos);
    }
    joinersAgree(r, "x", 1);
}

TEST(a_device_with_a_local_cache_never_reads_a_checkpoint) {
    Rig r("ckpt_cache_first", false);
    buildScenario(r);
    Pc &a = r.pc(0);
    const int lists0 = a.spy->checkpointLists;
    // a restart with its cache
    a.dev.reset();
    Device::Options o;
    o.displayName = "A";
    o.reserveBytes = 1 << 20;
    o.packTarget = 64 << 10;
    o.checkpointEveryBatches = ~0ull;
    a.dev.reset(new Device(*a.store, a.root, a.state, o));
    CHECK(a.dev->pull().ok());
    CHECK_EQ(a.spy->checkpointLists, lists0);
    CHECK(!a.dev->openReport().checkpointUsed);
    // a joiner that wrote a batch of its own and then lost its cache (keeps its snapshot) also reads in full
    Pc &d = r.pc(3);
    for (fs::directory_iterator it(d.state / "cache"), end; it != end; ++it) fs::remove(it->path());
    const int lists1 = d.spy->checkpointLists;
    d.dev.reset(new Device(*d.store, d.root, d.state, o));
    CHECK(d.dev->pull().ok());
    CHECK_EQ(d.spy->checkpointLists, lists1);
    CHECK(!d.dev->openReport().checkpointUsed);
}

TEST(joining_with_a_checkpoint_costs_one_list_one_get_a_check_per_computer_and_the_tail) {
    Rig r("ckpt_counts", false, 40, 0);
    // 60 batches in all from three computers; the first writer that reaches 40 folded writes one
    r.add("A");
    r.add("B");
    r.add("C");
    for (int i = 0; i < 20; ++i)
        for (size_t p = 0; p < 3; ++p) {
            put(r.pc(p).root / ("f" + std::to_string(p) + "_" + std::to_string(i)), "x" + std::to_string(i));
            r.sync(p);
        }
    CHECK_EQ(r.checkpoints().size(), size_t(1));
    uint64_t total = 0;
    DeviceId w;
    CHECK(parseCheckpointKey(r.checkpoints()[0], total, w));
    const uint64_t tail = r.journalBatches() - total;
    CHECK(tail > 0);
    Pc &j = r.add("J");
    const auto before = j.store->counts();
    auto p = j.dev->poll();
    CHECK(p.ok());
    const auto d = j.store->counts() - before;
    std::printf("  JOIN with a checkpoint at %llu of %zu batches: %s\n", (unsigned long long)total, r.journalBatches(), d.text().c_str());
    // 3 lists: checkpoint/, the journal folders, and policy/. Gets: the checkpoint, one check batch for each of the 3
    // computers, the tail, and for each computer the next batch that is not there.
    CHECK_EQ(d.list, uint64_t(3));   // (and the list of policy/ that open() makes)
    // The roster adds its entries (one for each of the 3 computers) and the next number that is not there.
    CHECK_EQ(d.get + d.range, uint64_t(1 + 3 + tail + 3 + 3 + 1));
    CHECK(j.dev->openReport().checkpointUsed);
    CHECK_EQ(j.dev->openReport().checkpointBatches, total);
    // the same drive without it: every batch once
    Pc &f = r.add("F", true);
    const auto fb = f.store->counts();
    CHECK(f.dev->poll().ok());
    const auto fd = f.store->counts() - fb;
    CHECK_EQ(fd.get + fd.range, uint64_t(r.journalBatches() + 3 + 3 + 1));
    CHECK(fd.list == 3);
}

TEST(a_checkpoint_that_does_not_open_or_parse_is_skipped_and_the_whole_drive_is_read) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_bad_enc" : "ckpt_bad_plain", enc);
        buildScenario(r);
        const auto saved = r.mem.objects;
        int n = 0;
        auto reset = [&] { r.mem.objects = saved; };
        // truncated
        tamperAll(r, [](const std::string &, const Bytes &o) { return Bytes(o.begin(), o.begin() + std::ptrdiff_t(o.size() / 2)); });
        joinersAgree(r, ("trunc" + std::to_string(n++)).c_str(), 0, 1);
        reset();
        // a bit flipped in the middle (on a plain drive only its digest catches a flip inside a path)
        tamperAll(r, [](const std::string &, const Bytes &o) { Bytes b = o; b[b.size() / 2] ^= 0x10; return b; });
        joinersAgree(r, ("flip" + std::to_string(n++)).c_str(), 0, 1);
        reset();
        // on a plain drive a flip inside a path still reads as a batch: only the digest sees it
        if (!enc) {
            tamperAll(r, [](const std::string &, const Bytes &o) {
                Bytes b = o;
                const std::string needle = "a0.txt";
                auto at = std::search(b.begin(), b.end(), needle.begin(), needle.end());
                if (at != b.end()) *(at + 5) = 'u';
                return b;
            });
            joinersAgree(r, "digest", 0, 1);
            reset();
        }
        // empty, and a long tail of junk
        tamperAll(r, [](const std::string &, const Bytes &) { return Bytes(); });
        joinersAgree(r, ("empty" + std::to_string(n++)).c_str(), 0, 1);
        reset();
        tamperAll(r, [](const std::string &, const Bytes &o) { Bytes b = o; b.insert(b.end(), 1000, 0x41); return b; });
        joinersAgree(r, ("junk" + std::to_string(n++)).c_str(), 0, 1);
        reset();
    }
}

TEST(a_checkpoint_of_another_drive_or_the_wrong_kind_is_skipped) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_kind_enc" : "ckpt_kind_plain", enc);
        buildScenario(r);
        const auto saved = r.mem.objects;
        auto other = OwnedCrypto::make(DriveKey::generate());
        // the same content, sealed for another drive; the reverse of the kind this drive has
        std::shared_ptr<const OwnedCrypto> wrong = other;
        tamperAll(r, [&](const std::string &k, const Bytes &) {
            auto content = contentOf(r, k);
            auto o = encodeCheckpoint(sourcesOf(content), k, wrong->crypto());
            CHECK(o.ok());
            return o.value;
        });
        joinersAgree(r, "otherdrive", 0, 1);
        r.mem.objects = saved;
        // an encrypted drive's checkpoint in plain form, and a plain drive's in sealed form
        tamperAll(r, [&](const std::string &k, const Bytes &) {
            auto content = contentOf(r, k);
            auto o = encodeCheckpoint(sourcesOf(content), k, enc ? nullptr : other->crypto());
            CHECK(o.ok());
            return o.value;
        });
        joinersAgree(r, "kind", 0, 1);
    }
}

TEST(a_checkpoint_replayed_under_another_name_is_skipped) {
    // another total: the positions do not add up to the name (both kinds of drive)
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_replay_enc" : "ckpt_replay_plain", enc);
        buildScenario(r);
        std::map<std::string, Bytes> copies;
        for (const std::string &k : r.checkpoints()) {
            uint64_t t;
            DeviceId w;
            CHECK(parseCheckpointKey(k, t, w));
            copies[checkpointKey(t + 1000, w)] = r.mem.objects[k];
        }
        for (const std::string &k : r.checkpoints()) r.mem.objects.erase(k);
        for (const auto &kv : copies) r.mem.objects[kv.first] = kv.second;
        joinersAgree(r, "total", 0, 1);
    }
    // the same total, another writer: on an encrypted drive the name is part of what was sealed
    Rig r("ckpt_replay_name", true);
    buildScenario(r);
    std::map<std::string, Bytes> copies;
    for (const std::string &k : r.checkpoints()) {
        uint64_t t;
        DeviceId w;
        CHECK(parseCheckpointKey(k, t, w));
        w[0] ^= 0x55;
        copies[checkpointKey(t, w)] = r.mem.objects[k];
    }
    for (const std::string &k : r.checkpoints()) r.mem.objects.erase(k);
    for (const auto &kv : copies) r.mem.objects[kv.first] = kv.second;
    joinersAgree(r, "name", 0, 1);
}

TEST(a_checkpoint_that_is_ahead_of_the_journal_is_skipped) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_ahead_enc" : "ckpt_ahead_plain", enc);
        buildScenario(r);
        // the bucket loses A's batch that the newest checkpoint ends A's list with (a restored older copy)
        const std::string newest = r.checkpoints().back();
        auto content = contentOf(r, newest);
        const DeviceId a = r.pc(0).dev->id();
        uint64_t pos = 0;
        for (const auto &p : content.positions)
            if (p.first == a) pos = p.second;
        CHECK(pos > 1);
        for (const std::string &k : r.checkpoints()) {
            auto c = contentOf(r, k);
            for (const auto &p : c.positions)
                if (p.first == a) pos = std::max(pos, p.second);
        }
        r.mem.objects.erase(journalKey(a, pos));
        // the later batches of A stay: a reader that does not check goes over the gap
        joinersAgree(r, "ahead", -1, 1);
    }
}

TEST(a_checkpoint_that_differs_from_the_journal_it_names_is_skipped) {
    Rig r("ckpt_differs", true);  // a holder of the key (or a bug) wrote a checkpoint with a changed batch
    buildScenario(r);
    tamperAll(r, [&](const std::string &k, const Bytes &) {
        auto content = contentOf(r, k);
        auto src = sourcesOf(content);
        auto changed = std::make_shared<Batch>(*src[0].batches.back());
        changed->deviceName = "someone else";
        src[0].batches.back() = changed;
        auto o = encodeCheckpoint(src, k, r.crypto->crypto());
        CHECK(o.ok());
        return o.value;
    });
    joinersAgree(r, "differs", 0, 1);
}

TEST(a_checkpoint_with_huge_counts_is_refused_without_work) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_huge_enc" : "ckpt_huge_plain", enc);
        buildScenario(r);
        const std::string key0 = r.checkpoints().back();
        uint64_t total;
        DeviceId w;
        CHECK(parseCheckpointKey(key0, total, w));
        auto craft = [&](const std::string &tag, uint64_t keyTotal, const Bytes &body) {
            for (const std::string &k : r.checkpoints()) r.mem.objects.erase(k);
            const std::string k = checkpointKey(keyTotal, w);
            r.mem.objects[k] = sealedFor(r.crypto, body, k);
            joinersAgree(r, tag.c_str(), 0, 1);
        };
        const auto saved = r.mem.objects;
        {  // 4,294,967,295 computers
            Bytes b = bodyStart(1, 0xFFFFFFFFu);
            craft("devices", total, b);
        }
        r.mem.objects = saved;
        {  // one computer at position 900 billion
            Bytes b = bodyStart(1, 1);
            b.insert(b.end(), 16, 7);
            put64le(b, 900000000000ull);
            craft("position", 900000000000ull, b);
        }
        r.mem.objects = saved;
        {  // a batch of 4,294,967,295 bytes
            Bytes b = bodyStart(1, 1);
            b.insert(b.end(), 16, 7);
            put64le(b, 1);
            put32le(b, 0xFFFFFFFFu);
            b.insert(b.end(), 100, 0);
            craft("length", 1, b);
        }
        r.mem.objects = saved;
        {  // a signature field longer than the object
            auto content = contentOf(r, key0);
            auto o = encodeCheckpoint(sourcesOf(content), key0, r.crypto ? r.crypto->crypto() : nullptr);
            CHECK(o.ok());
            Bytes plain = r.crypto ? [&] { Opened op = open(*r.crypto->crypto()->ring, Purpose::Journals, o.value, checkpointAssociated(key0)); return op.data; }() : o.value;
            for (int i = 0; i < 4; ++i) plain[plain.size() - 4 + size_t(i)] = 0xFF;
            craft("signature", total, plain);
        }
    }
}

TEST(a_checkpoint_of_an_unknown_version_is_skipped_and_a_signature_field_is_skipped_by_a_reader) {
    Rig r("ckpt_version", true);
    buildScenario(r);
    const std::string key = r.checkpoints().back();
    const auto saved = r.mem.objects;
    Bytes plain = plainBodyOf(r, key);
    // the version is the 4 bytes after the magic
    Bytes v2 = plain;
    v2[8] = 2;
    bool unknown = false;
    auto d = decodeCheckpoint(sealedFor(r.crypto, v2, key), key, r.crypto->crypto(), &unknown);
    CHECK(!d.ok());
    CHECK(unknown);
    tamperAll(r, [&](const std::string &k, const Bytes &) {
        Bytes b = plainBodyOf(r, k);
        b[8] = 2;
        return sealedFor(r.crypto, b, k);
    });
    joinersAgree(r, "version", 0, 1);
    for (const auto &kv : saved) r.mem.objects[kv.first] = kv.second;
    // a signature in the field (a later version writes one) is skipped by this reader
    auto content = contentOf(r, key);
    auto o = encodeCheckpoint(sourcesOf(content), key, r.crypto->crypto());
    CHECK(o.ok());
    Opened op = open(*r.crypto->crypto()->ring, Purpose::Journals, o.value, checkpointAssociated(key));
    Bytes withSig = op.data;
    for (int i = 0; i < 4; ++i) withSig[withSig.size() - 4 + size_t(i)] = 0;
    withSig[withSig.size() - 4] = 5;
    withSig.insert(withSig.end(), {1, 2, 3, 4, 5});
    CHECK(decodeCheckpoint(sealedFor(r.crypto, withSig, key), key, r.crypto->crypto()).ok());
    {  // a signature longer than a reader skips, though the bytes are there
        Bytes longSig = withSig;
        longSig.resize(longSig.size() - 9);
        for (int i = 0; i < 4; ++i) longSig.push_back(uint8_t((70000u >> (8 * i)) & 0xFF));
        longSig.insert(longSig.end(), 70000, 0);
        CHECK(!decodeCheckpoint(sealedFor(r.crypto, longSig, key), key, r.crypto->crypto()).ok());
    }
    Bytes trailing = withSig;
    trailing.push_back(9);
    CHECK(!decodeCheckpoint(sealedFor(r.crypto, trailing, key), key, r.crypto->crypto()).ok());
}

TEST(only_the_four_highest_checkpoint_names_are_tried) {
    Rig r("ckpt_four", false);
    buildScenario(r);
    const auto good = r.checkpoints();
    DeviceId w{};
    for (int i = 1; i <= 4; ++i) {
        w[0] = uint8_t(i);
        r.mem.objects[checkpointKey(900000 + uint64_t(i), w)] = Bytes(100, 0);  // names that sort above, with junk inside
    }
    r.mem.objects["checkpoint/not-a-checkpoint"] = Bytes(10, 1);
    Pc &full = r.add("full", true);
    CHECK(full.dev->pull().ok());
    Pc &cp = r.add("cp");
    CHECK(cp.dev->pull().ok());
    CHECK(!cp.dev->openReport().checkpointUsed);
    CHECK_EQ(cp.dev->openReport().checkpointsRejected, uint64_t(4));
    for (const std::string &k : good) CHECK_EQ(cp.store->asked.count(k), size_t(0));  // never reached
    CHECK(sameView(r, *full.dev, *cp.dev));
}

TEST(a_checkpoint_is_written_after_enough_batches_and_not_more_than_once_in_the_time_and_own_two_are_kept) {
    Rig r("ckpt_rule", false, 5, 3600 * 1000);
    r.add("A");
    r.add("B");
    Device &a = *r.pc(0).dev;
    auto step = [&](size_t who, int i) {
        put(r.pc(who).root / ("f" + std::to_string(who) + "_" + std::to_string(i)), "n" + std::to_string(i));
        auto p = r.pc(who).dev->publish();
        CHECK(p.ok());
        return p.value.checkpointsWritten;
    };
    uint64_t written = 0;
    for (int i = 0; i < 4; ++i) written += step(0, i);
    CHECK_EQ(written, uint64_t(0));  // 4 batches: fewer than 5
    CHECK_EQ(r.checkpoints().size(), size_t(0));
    written += step(0, 4);
    CHECK_EQ(written, uint64_t(1));  // the fifth
    CHECK_EQ(r.checkpoints().size(), size_t(1));
    CHECK_EQ(r.checkpoints()[0].substr(11, 12), std::string("000000000005"));
    // five more batches in the same hour: enough batches, not enough time
    for (int i = 5; i < 10; ++i) written += step(0, i);
    CHECK_EQ(written, uint64_t(1));
    // after the hour, the next batch brings it
    r.now += 3600 * 1000;
    written += step(0, 10);
    CHECK_EQ(written, uint64_t(2));
    CHECK_EQ(r.checkpoints().size(), size_t(2));
    // B reads A's journal and writes its own batches: A's checkpoint counts as B's newest known one
    CHECK(r.pc(1).dev->pull().ok());
    uint64_t bw = 0;
    r.now += 3600 * 1000;
    for (int i = 0; i < 4; ++i) bw += step(1, i);
    CHECK_EQ(bw, uint64_t(0));  // 15 folded, newest known 11: 4 since
    r.now += 3600 * 1000;
    bw += step(1, 4);           // 5 since
    CHECK_EQ(bw, uint64_t(1));
    // A writes two more: it keeps its own newest two only, and never touches B's
    uint64_t aw = 0;
    for (int round = 0; round < 3; ++round) {
        r.now += 3600 * 1000;
        for (int i = 0; i < 5; ++i) aw += step(0, 100 + round * 10 + i);
    }
    CHECK(aw >= 2);
    size_t ownA = 0, ownB = 0;
    for (const std::string &k : r.checkpoints()) {
        uint64_t t;
        DeviceId w;
        CHECK(parseCheckpointKey(k, t, w));
        if (w == a.id()) ++ownA;
        if (w == r.pc(1).dev->id()) ++ownB;
    }
    CHECK_EQ(ownA, size_t(2));
    CHECK_EQ(ownB, size_t(1));
    // the time of the last write survives a restart: a new Device does not write at once
    Device::Options o;
    o.displayName = "A";
    o.reserveBytes = 1 << 20;
    o.packTarget = 64 << 10;
    o.checkpointEveryBatches = 1;
    o.checkpointEveryMs = 3600 * 1000;
    r.pc(0).dev.reset(new Device(*r.pc(0).store, r.pc(0).root, r.pc(0).state, o));
    r.pc(0).dev->hooks.clock = [&r] { return r.now; };
    auto before = r.checkpoints();
    put(r.pc(0).root / "after_restart", "x");
    auto p = r.pc(0).dev->publish();
    CHECK(p.ok());
    CHECK_EQ(p.value.checkpointsWritten, uint64_t(0));
    CHECK(r.checkpoints() == before);
}

TEST(a_checkpoint_over_the_object_limit_is_not_written_and_is_counted) {
    Rig r("ckpt_toolarge", false, 5, 0);
    r.add("A");
    r.pc(0).dev.reset();
    Device::Options o;
    o.displayName = "A";
    o.reserveBytes = 1 << 20;
    o.packTarget = 64 << 10;
    o.checkpointEveryBatches = 5;
    o.checkpointEveryMs = 0;
    o.checkpointMaxBytes = 600;  // a small limit, so that a few batches pass it
    r.pc(0).dev.reset(new Device(*r.pc(0).store, r.pc(0).root, r.pc(0).state, o));
    uint64_t big = 0, written = 0;
    for (int i = 0; i < 12; ++i) {
        put(r.pc(0).root / ("a_rather_long_file_name_number_" + std::to_string(i) + "_to_use_up_room.txt"), "n" + std::to_string(i));
        auto p = r.pc(0).dev->publish();
        CHECK(p.ok());
        big += p.value.checkpointsTooLarge;
        written += p.value.checkpointsWritten;
    }
    CHECK(big >= 1);
    CHECK_EQ(written, uint64_t(0));
    CHECK_EQ(r.checkpoints().size(), size_t(0));
}

TEST(verify_checks_the_newest_checkpoint_against_its_own_state_and_reports_a_mismatch) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_verify_enc" : "ckpt_verify_plain", enc);
        buildScenario(r);
        auto v = r.pc(0).dev->verify();
        CHECK(v.ok());
        CHECK_EQ(v.value.checkpointsChecked, uint64_t(1));
        CHECK_EQ(v.value.checkpointMismatches, uint64_t(0));
        const std::string newest = r.checkpoints().back();
        const auto saved = r.mem.objects;
        // a checkpoint with a batch that is not the journal's
        {
            auto content = contentOf(r, newest);
            auto src = sourcesOf(content);
            auto changed = std::make_shared<Batch>(*src[0].batches[0]);
            changed->deviceName = "someone else";
            src[0].batches[0] = changed;
            auto o = encodeCheckpoint(src, newest, r.crypto ? r.crypto->crypto() : nullptr);
            CHECK(o.ok());
            r.mem.objects[newest] = o.value;
            auto v2 = r.pc(0).dev->verify();
            CHECK(v2.ok());
            CHECK_EQ(v2.value.checkpointMismatches, uint64_t(1));
            CHECK_EQ(v2.value.checkpointDiffers, uint64_t(1));
            CHECK(v2.value.checkpointDetail.find(newest) != std::string::npos);
        }
        r.mem.objects = saved;
        // one that does not open
        r.mem.objects[newest].resize(r.mem.objects[newest].size() / 2);
        auto v3 = r.pc(0).dev->verify();
        CHECK(v3.ok());
        CHECK_EQ(v3.value.checkpointMismatches, uint64_t(1));
        CHECK_EQ(v3.value.checkpointUndecodable, uint64_t(1));
        CHECK(v3.value.checkpointDetail.find(newest) != std::string::npos);
    }
}

TEST(verify_says_which_case_a_checkpoint_mismatch_is) {
    // A good checkpoint over a journal batch that is damaged in the bucket (a flipped bit): the computer cannot read the
    // batch, so the checkpoint is "ahead of the journals" here, and is counted as that case and no other.
    Rig r("ckpt_verify_ahead", true);
    buildScenario(r);
    const std::string newest = r.checkpoints().back();
    auto content = contentOf(r, newest);
    auto src = sourcesOf(content);
    const Batch &first = *src[0].batches[0];
    const std::string key = journalKey(first.device, first.sequence);
    CHECK(r.mem.objects.count(key) == 1);
    r.mem.objects[key][r.mem.objects[key].size() / 2] ^= 1;
    auto v = r.pc(0).dev->verify();
    CHECK(v.ok());
    CHECK_EQ(v.value.checkpointMismatches, uint64_t(1));
    CHECK_EQ(v.value.checkpointAhead, uint64_t(1));
    CHECK_EQ(v.value.checkpointGone + v.value.checkpointUndecodable + v.value.checkpointDiffers, uint64_t(0));
    CHECK(v.value.checkpointDetail.find("lack") != std::string::npos);
}

SLOW_TEST(a_joiner_on_a_drive_of_two_thousand_batches_with_a_checkpoint_at_nineteen_hundred) {
    idleCheckpointBatches = 1900;
    IdleRig r("ckpt_long", 3);
    buildLongDrive(r, 1900);
    idleCheckpointBatches = ~0ull;
    size_t checkpoints = 0;
    std::string key;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 11, "checkpoint/") == 0) { ++checkpoints; key = kv.first; }
    CHECK_EQ(checkpoints, size_t(1));
    uint64_t total = 0;
    DeviceId w;
    CHECK(parseCheckpointKey(key, total, w));
    CHECK(total >= 1900);
    // about a hundred more batches after it, in turn
    for (int i = 0; i < 100; ++i) {
        const size_t pc = size_t(i % 3);
        idleWrite(r.pcs[pc].root / "later" / ("g" + std::to_string(i)), idleBytes(uint64_t(i) + 9000, 400));
        CHECK(r.pcs[pc].dev->publish().ok());
    }
    size_t journals = 0;
    for (const auto &kv : r.mem.objects)
        if (kv.first.compare(0, 8, "journal/") == 0) ++journals;
    CountingStore &c = *r.pcs[2].store;
    r.newComputerIn(2, "pc2c");
    const auto before = c.counts();
    CHECK(r.pcs[2].dev->poll().ok());
    const auto d = c.counts() - before;
    std::printf("  JOIN with a checkpoint at %llu of %zu batches: %s\n", (unsigned long long)total, journals, d.text().c_str());
    CHECK_EQ(d.list, uint64_t(3));   // (and the list of policy/ that open() makes)
    CHECK_EQ(d.get + d.range, uint64_t(1 + 3 + (journals - total) + 3 + 3 + 1));  // and the roster's three entries and next number
    CHECK(r.pcs[2].dev->openReport().checkpointUsed);
    CHECK_EQ(r.pcs[2].dev->openReport().checkpointBatches, total);
    // then the files, as in the "a new computer joins" row of docs/services.md: only the packs its files need
    CHECK(r.pcs[2].dev->pull().ok());
    const auto all = c.counts() - before;
    std::printf("  JOIN with a checkpoint, poll and then pull: %s\n", all.text().c_str());
    CHECK(all.get + all.range < 600);  // the tail and the 100 later files' packs, not 2,000 batches
}

// ---- the three limits of a checkpoint: computers in sorted order, the object size, and the change count

namespace {

bool sortedWithoutRepeats(const CheckpointContent &c) {
    for (size_t i = 1; i < c.positions.size(); ++i)
        if (!(c.positions[i - 1].first < c.positions[i].first)) return false;
    return true;
}
uint64_t changesIn(const CheckpointContent &c) {
    uint64_t n = 0;
    for (const Batch &b : c.batches) n += b.changes.size();
    return n;
}
// Only the newest checkpoint stays, so a reader that refuses it has no older one to fall back to.
std::string keepOnlyNewest(Rig &r) {
    const std::string newest = r.checkpoints().back();
    for (const std::string &k : r.checkpoints())
        if (k != newest) r.mem.objects.erase(k);
    return newest;
}

}  // namespace

TEST(a_checkpoint_with_computers_out_of_order_or_repeated_is_refused_and_the_journals_are_read) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_order_enc" : "ckpt_order_plain", enc);
        buildScenario(r);
        for (const std::string &k : r.checkpoints()) CHECK(sortedWithoutRepeats(contentOf(r, k)));  // what a writer writes
        const std::string newest = keepOnlyNewest(r);
        const auto good = sourcesOf(contentOf(r, newest));
        CHECK(good.size() >= 2);
        uint64_t total = 0;
        DeviceId w;
        CHECK(parseCheckpointKey(newest, total, w));
        const DriveCrypto *c = r.crypto ? r.crypto->crypto() : nullptr;
        // forges: the same content with the computers in another order, with one of them twice, and the control (sorted)
        auto forge = [&](const std::string &tag, std::vector<CheckpointSource> src, bool expectUsed) {
            uint64_t t = 0;
            for (const auto &s : src) t += s.batches.size();
            for (const std::string &k : r.checkpoints()) r.mem.objects.erase(k);
            const std::string k = checkpointKey(t, w);
            auto o = encodeCheckpoint(src, k, c);
            CHECK(o.ok());
            r.mem.objects[k] = o.value;
            CHECK_EQ(decodeCheckpoint(o.value, k, c).ok(), expectUsed);
            joinersAgree(r, tag.c_str(), expectUsed ? 1 : 0, expectUsed ? 0 : 1);
        };
        forge("sorted", good, true);
        auto reversed = good;
        std::reverse(reversed.begin(), reversed.end());
        forge("reversed", reversed, false);
        auto swapped = good;
        std::swap(swapped[0], swapped[1]);
        forge("swapped", swapped, false);
        auto twice = good;
        twice.insert(twice.begin() + 1, good[0]);
        forge("twice", twice, false);
    }
}

TEST(a_checkpoint_over_the_size_limit_is_never_fetched_whole_and_the_journals_are_read) {
    for (bool enc : {false, true}) {
        Rig r(enc ? "ckpt_size_enc" : "ckpt_size_plain", enc);
        buildScenario(r);
        const std::string newest = keepOnlyNewest(r);
        const uint64_t size = r.mem.objects[newest].size();
        // the real limit: a reader asks for at most 128 MiB plus one byte, and never gets a checkpoint whole
        {
            joinersAgree(r, "real", 1);
            const Spy &s = *r.pcs.back()->spy;
            CHECK_EQ(s.biggestRange, kMaxBatchObjectBytes + 1);
            CHECK_EQ(s.wholeGets, uint64_t(0));
        }
        // a lower limit that the object just fits: used
        r.maxBytes = size;
        joinersAgree(r, "fits", 1);
        CHECK_EQ(r.pcs.back()->spy->biggestRange, size + 1);
        // one byte lower: refused, the journals are read, and no more than the limit plus one byte was asked for
        r.maxBytes = size - 1;
        joinersAgree(r, "over", 0, 1);
        CHECK_EQ(r.pcs.back()->spy->biggestRange, size);
        CHECK_EQ(r.pcs.back()->spy->wholeGets, uint64_t(0));
        CHECK(!decodeCheckpoint(r.mem.objects[newest], newest, r.crypto ? r.crypto->crypto() : nullptr, nullptr, size - 1).ok());
        CHECK(decodeCheckpoint(r.mem.objects[newest], newest, r.crypto ? r.crypto->crypto() : nullptr, nullptr, size).ok());
    }
}

TEST(a_writer_with_more_history_than_the_size_limit_holds_writes_no_checkpoint_and_publishing_succeeds) {
    // the same edits three times: with no limit one checkpoint is written, with a limit under its size none
    uint64_t sizeOfOne = 0;
    for (int variant = 0; variant < 3; ++variant) {
        Rig r("ckpt_wlimit" + std::to_string(variant), variant == 2, 5, 0);
        r.maxBytes = variant == 1 ? sizeOfOne / 2 : 0;
        r.add("A");
        uint64_t big = 0, written = 0;
        for (int i = 0; i < 12; ++i) {
            put(r.pc(0).root / ("file_number_" + std::to_string(i) + ".txt"), "n" + std::to_string(i));
            auto p = r.pc(0).dev->publish();
            CHECK(p.ok());
            big += p.value.checkpointsTooLarge;
            written += p.value.checkpointsWritten;
        }
        CHECK_EQ(r.journalBatches(), size_t(12));
        if (variant == 1) {
            CHECK(big >= 1);
            CHECK_EQ(written, uint64_t(0));
            CHECK_EQ(r.checkpoints().size(), size_t(0));
        } else {
            CHECK_EQ(big, uint64_t(0));
            CHECK(written >= 1);
            CHECK(!r.checkpoints().empty());
            if (variant == 0) sizeOfOne = r.mem.objects[r.checkpoints().front()].size();
        }
    }
    CHECK(sizeOfOne > 0);
}

TEST(a_checkpoint_with_more_changes_than_the_cap_is_refused_and_a_writer_stops_at_the_cap) {
    Rig r("ckpt_changes", false);
    buildScenario(r);
    const std::string newest = keepOnlyNewest(r);
    const uint64_t changes = changesIn(contentOf(r, newest));
    CHECK(changes > 5);
    // the reader: exactly the cap is taken, one over is refused and the journals are read
    r.maxChanges = changes;
    joinersAgree(r, "atcap", 1);
    r.maxChanges = changes - 1;
    joinersAgree(r, "overcap", 0, 1);
    CHECK(!decodeCheckpoint(r.mem.objects[newest], newest, nullptr, nullptr, 0, changes - 1).ok());
    CHECK(decodeCheckpoint(r.mem.objects[newest], newest, nullptr, nullptr, 0, changes).ok());
    // the writer: the same sources are refused one change over, flagged as too large, and written at the cap
    const auto src = sourcesOf(contentOf(r, newest));
    bool big = false;
    CHECK(!encodeCheckpoint(src, newest, nullptr, &big, 0, changes - 1).ok());
    CHECK(big);
    big = false;
    CHECK(encodeCheckpoint(src, newest, nullptr, &big, 0, changes).ok());
    CHECK(!big);
    // and a device with a low cap writes none, counts it, and publishes on
    Rig w("ckpt_changes_writer", false, 5, 0);
    w.maxChanges = 3;
    w.add("A");
    uint64_t tooLarge = 0, written = 0;
    for (int i = 0; i < 12; ++i) {
        put(w.pc(0).root / ("f" + std::to_string(i) + ".txt"), "n" + std::to_string(i));
        auto p = w.pc(0).dev->publish();
        CHECK(p.ok());
        tooLarge += p.value.checkpointsTooLarge;
        written += p.value.checkpointsWritten;
    }
    CHECK(tooLarge >= 1);
    CHECK_EQ(written, uint64_t(0));
    CHECK_EQ(w.checkpoints().size(), size_t(0));
    CHECK_EQ(w.journalBatches(), size_t(12));
}

TEST(a_checkpoint_that_claims_billions_of_changes_or_millions_of_batches_allocates_nothing_for_the_claim) {
    const DriveCrypto *none = nullptr;
    DeviceId dev;
    dev.fill(7);
    const std::string key1 = checkpointKey(1, dev);
    // one real batch whose change count is rewritten to 4 billion (header: magic 8, version 4, device 16, seq 8,
    // lamport 8, time 8, name length 4, name, count)
    Batch b;
    b.device = dev;
    b.deviceName = "pc";
    b.sequence = 1;
    b.lamport = 1;
    Bytes enc = encodeBatch(b).value;
    const size_t countAt = 8 + 4 + 16 + 8 + 8 + 8 + 4 + b.deviceName.size();
    for (int i = 0; i < 4; ++i) enc[countAt + size_t(i)] = 0xFF;
    Bytes body = bodyStart(1, 1);
    body.insert(body.end(), dev.begin(), dev.end());
    put64le(body, 1);
    put32le(body, uint32_t(enc.size()));
    body.insert(body.end(), enc.begin(), enc.end());
    gBiggestAlloc = 0;
    CHECK_EQ(decodeCheckpoint(body, key1, none).status.code, Status::Corrupt);
    CHECK(gBiggestAlloc <= body.size() * 4 + 1024);
    // one computer at position 1,000,000 in a 4 MiB object: as many batches as the bytes could hold, but
    // nothing is reserved for them before they are read
    Bytes many = bodyStart(1, 1);
    many.insert(many.end(), dev.begin(), dev.end());
    put64le(many, 1000000);
    many.insert(many.end(), 4u << 20, 0);
    gBiggestAlloc = 0;
    CHECK_EQ(decodeCheckpoint(many, checkpointKey(1000000, dev), none).status.code, Status::Corrupt);
    CHECK(gBiggestAlloc <= many.size() / 4);
}

TEST(checkpoint_with_lists_round_trips_and_one_over_the_limit_is_not_written) {
    auto fp = [](uint8_t n) { Fingerprint f{}; f.fill(n); return f; };
    auto id = [](uint8_t d, uint64_t seq) { VersionId v; v.device = DeviceId{}; v.device[0] = d; v.sequence = seq; return v; };
    auto source = [&](bool lists) {
        CheckpointSource src;
        src.device = DeviceId{};
        src.device[0] = 1;
        for (uint64_t seq = 1; seq <= 3; ++seq) {
            Batch b;
            b.device = src.device;
            b.deviceName = "A";
            b.sequence = seq;
            b.lamport = seq;
            Change c;
            c.kind = Change::Put;
            c.path = "f" + std::to_string(seq);
            c.recipe.pieces.push_back({fp(uint8_t(seq)), 100});
            c.recipe.size = 100;
            if (lists) {
                c.marks = uint8_t(0xF0 + seq);
                for (uint64_t k = 1; k <= 200; ++k) c.replaces.push_back(id(2, k));
            }
            b.changes.push_back(c);
            src.batches.push_back(std::make_shared<const Batch>(b));
        }
        return src;
    };
    const std::string key = checkpointKey(3, source(true).device);
    auto with = encodeCheckpoint({source(true)}, key, nullptr);
    auto without = encodeCheckpoint({source(false)}, key, nullptr);
    CHECK(with.ok() && without.ok());
    CHECK(with.value.size() > without.value.size() + 3 * 200 * 28 - 1);
    auto back = decodeCheckpoint(with.value, key, nullptr);
    CHECK(back.ok());
    CHECK_EQ(back.value.batches.size(), size_t(3));
    for (size_t i = 0; i < back.value.batches.size(); ++i) {
        CHECK_EQ(back.value.batches[i].changes[0].replaces.size(), size_t(200));
        CHECK_EQ(int(back.value.batches[i].changes[0].marks), 0xF0 + int(i) + 1);
    }
    // the smallest limit that takes the lists is refused with one byte less, and the lists need more room than none do
    auto smallest = [&](bool lists) {
        uint64_t lo = 1, hi = 1 << 20;
        while (lo < hi) {
            const uint64_t mid = (lo + hi) / 2;
            bool tooLarge = false;
            auto e = encodeCheckpoint({source(lists)}, key, nullptr, &tooLarge, mid);
            if (e.ok()) hi = mid; else lo = mid + 1;
        }
        return lo;
    };
    const uint64_t need = smallest(true), needNone = smallest(false);
    CHECK(need > needNone);
    bool tooLarge = false;
    CHECK(!encodeCheckpoint({source(true)}, key, nullptr, &tooLarge, need - 1).ok());
    CHECK(tooLarge);
    tooLarge = false;
    CHECK(encodeCheckpoint({source(true)}, key, nullptr, &tooLarge, need).ok());
    CHECK(!tooLarge);
}

// ---- version 4: a checkpoint carries Free records, and they count against the change cap

TEST(a_checkpoint_carries_free_records_and_counts_each_as_a_change) {
    DeviceId dev;
    dev.fill(9);
    auto make = [&](uint64_t seq, std::vector<std::string> frees, bool withPut) {
        Batch b;
        b.device = dev;
        b.deviceName = "pc";
        b.sequence = seq;
        b.lamport = seq;
        b.timeMs = 1000 + int64_t(seq);
        if (withPut) {
            Change c;
            c.kind = Change::Put;
            c.path = "f" + std::to_string(seq);
            Fingerprint f{};
            f.fill(uint8_t(seq));
            c.recipe.pieces.push_back({f, 10});
            c.recipe.size = 10;
            b.changes.push_back(c);
        }
        b.version = frees.empty() ? 3 : 4;  // (a checkpoint holds batches of every version it reads)
        for (auto &p : frees) b.freed.push_back({p});
        return std::make_shared<const Batch>(b);
    };
    CheckpointSource src;
    src.device = dev;
    src.batches = {make(1, {}, true), make(2, {"a/b", "c"}, false), make(3, {"d"}, true)};  // 1 + 2 + 2 = 5
    const std::string key = checkpointKey(3, dev);
    bool big = false;
    auto ok = encodeCheckpoint({src}, key, nullptr, &big, 0, 5);
    CHECK(ok.ok());
    CHECK(!big);
    auto over = encodeCheckpoint({src}, key, nullptr, &big, 0, 4);
    CHECK(!over.ok());
    CHECK(big);
    auto back = decodeCheckpoint(ok.value, key, nullptr, nullptr, 0, 5);
    CHECK(back.ok());
    CHECK_EQ(back.value.batches.size(), size_t(3));
    if (back.value.batches.size() == 3) {
        CHECK_EQ(back.value.batches[1].version, uint32_t(4));
        CHECK(back.value.batches[1].changes.empty());
        CHECK_EQ(back.value.batches[1].freed.size(), size_t(2));
        CHECK_EQ(back.value.batches[2].freed[0].path, std::string("d"));
        CHECK_EQ(back.value.batches[0].version, uint32_t(3));
    }
    CHECK(!decodeCheckpoint(ok.value, key, nullptr, nullptr, 0, 4).ok());
}
