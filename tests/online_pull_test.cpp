// Online-only files, the pull's rows (design 4.4): a drive file this computer has no record of is not brought here when the folder it is in
// is off, and nothing else changes. The same rule decides which pieces the pull asks for, and Device::onlineList says what was held back.
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

Bytes randomBytes(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

void writeFile(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct Node {
    fs::path root, state;
    ObjectStore *store;
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, bool folderChoice = false)
        : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        options.displayName = name;
        options.reserveBytes = 1 << 20;
        options.packTarget = 1 << 20;
        options.folderChoice = folderChoice;
        fs::create_directories(root);
        restart();
    }
    void restart() { dev.reset(new Device(*store, root, state, options)); }
    PullSummary sync() {
        auto p = dev->publish();
        CHECK(p.ok());
        auto g = dev->pull();
        CHECK(g.ok());
        return g.value;
    }
};

std::set<std::string> paths(const OnlineList &l) {
    std::set<std::string> out;
    for (const OnlineFile &f : l.files) out.insert(f.path);
    return out;
}

const Bytes kSmall = randomBytes(1, 20000);
const Bytes kBig = randomBytes(2, 300000);
const Bytes kOther = randomBytes(3, 5000);
const Bytes kHuge = randomBytes(4, 1100000);
const Bytes kWork = randomBytes(5, 2200000);

}  // namespace

TEST(online_pull_a_file_of_an_off_folder_with_no_record_is_not_brought_and_is_listed) {
    fs::path base = freshDir("online_pull_basic");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Work" / "plan.txt", kSmall);
    writeFile(a.root / "Photos" / "big.bin", kBig);
    writeFile(a.root / "Photos" / "2020" / "one.bin", kOther);
    writeFile(a.root / "top.txt", kOther);
    a.sync();
    Node b(base, "B", mem, true);
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());  // default off, Work kept
    const PullSummary s = b.sync();
    CHECK(fs::exists(b.root / "Work" / "plan.txt"));
    CHECK(readFile(b.root / "Work" / "plan.txt") == kSmall);
    CHECK(!fs::exists(b.root / "Photos"));  // not even the folder
    CHECK(!fs::exists(b.root / "top.txt"));
    CHECK_EQ(s.onlineOnly, uint64_t(3));
    CHECK_EQ(s.fetched, uint64_t(1));
    CHECK_EQ(s.policyHeld, uint64_t(0));
    const OnlineList l = b.dev->onlineList();
    CHECK(!l.policyLost);
    CHECK_EQ(l.total, uint64_t(3));
    CHECK_EQ(l.totalBytes, uint64_t(kBig.size() + 2 * kOther.size()));
    CHECK(paths(l) == (std::set<std::string>{"Photos/big.bin", "Photos/2020/one.bin", "top.txt"}));
    for (const OnlineFile &f : l.files)
        if (f.path == "Photos/big.bin") CHECK_EQ(f.size, uint64_t(kBig.size()));
    // By folder, and with a limit: the total is of all of them.
    const OnlineList under = b.dev->onlineList("Photos");
    CHECK(paths(under) == (std::set<std::string>{"Photos/big.bin", "Photos/2020/one.bin"}));
    const OnlineList one = b.dev->onlineList("", 1);
    CHECK_EQ(one.files.size(), size_t(1));
    CHECK_EQ(one.total, uint64_t(3));
    CHECK(!one.files.empty() && one.files[0].path == "Photos/2020/one.bin");  // by path
    CHECK(b.dev->onlineList("Phot").files.empty());     // a folder, not a prefix of a name
    // A second pull has nothing to do, and the list is the same.
    const PullSummary again = b.sync();
    CHECK_EQ(again.fetched, uint64_t(0));
    CHECK_EQ(again.onlineOnly, uint64_t(3));
    CHECK_EQ(b.dev->onlineList().total, uint64_t(3));
    // Nothing is published for a file that is not here.
    auto p = b.dev->publish();
    CHECK(p.ok() && p.value.batchesWritten == 0);
}

TEST(online_pull_with_oo_false_every_file_comes_and_the_summary_says_nothing_of_the_feature) {
    fs::path base = freshDir("online_pull_off");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Photos" / "big.bin", kBig);
    a.sync();
    Node b(base, "B", mem, true);  // may choose folders, and has not: today's program
    CHECK(!b.dev->oo());
    const PullSummary s = b.sync();
    CHECK(fs::exists(b.root / "Photos" / "big.bin"));
    CHECK_EQ(s.onlineOnly, uint64_t(0));
    CHECK(!b.dev->oo());
    CHECK(b.dev->onlineList().files.empty());
    // A policy that keeps everything: the same.
    Node c(base, "C", mem, true);
    CHECK(c.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    CHECK_EQ(c.sync().onlineOnly, uint64_t(0));
    CHECK(fs::exists(c.root / "Photos" / "big.bin"));
}

TEST(online_pull_the_skipped_files_add_no_bytes_to_the_whole_pack_estimate) {
    fs::path base = freshDir("online_pull_bytes");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Work" / "small.bin", kSmall);
    writeFile(a.root / "Photos" / "big.bin", kBig);  // one batch, one pack: the pack is mostly the off file
    a.sync();
    Node b(base, "B", mem, true);
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
    const PullSummary s = b.sync();
    CHECK(readFile(b.root / "Work" / "small.bin") == kSmall);
    CHECK(s.bytesDownloaded < kBig.size() / 2);  // the big file's pieces were never asked for (a whole pack would be over 300000)
    // The other way: with the policy keeping Photos the whole pack is the better read.
    Node c(base, "C", mem, true);
    CHECK(c.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    const PullSummary all = c.sync();
    CHECK(all.bytesDownloaded >= kBig.size());
}

TEST(online_pull_a_resident_file_in_an_off_folder_stays_current_and_a_new_one_is_held_back) {
    fs::path base = freshDir("online_pull_resident");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Photos" / "a.bin", kSmall);
    a.sync();
    Node b(base, "B", mem, true);
    CHECK(b.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    b.sync();
    CHECK(readFile(b.root / "Photos" / "a.bin") == kSmall);
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({})).ok());  // everything off now; nothing is removed
    CHECK(readFile(b.root / "Photos" / "a.bin") == kSmall);
    writeFile(a.root / "Photos" / "a.bin", kOther);  // edited elsewhere
    writeFile(a.root / "Photos" / "b.bin", kBig);    // new elsewhere
    a.sync();
    const PullSummary s = b.sync();
    CHECK(readFile(b.root / "Photos" / "a.bin") == kOther);  // D5: it stays current
    CHECK(!fs::exists(b.root / "Photos" / "b.bin"));
    CHECK_EQ(s.onlineOnly, uint64_t(1));
    CHECK(paths(b.dev->onlineList()) == (std::set<std::string>{"Photos/b.bin"}));
    // The file another computer deletes goes from here too.
    fs::remove(a.root / "Photos" / "a.bin");
    a.sync();
    b.sync();
    CHECK(!fs::exists(b.root / "Photos" / "a.bin"));
    // A file of the same name the person made here, which the drive does not have, is theirs: published, not held back.
    writeFile(b.root / "Photos" / "mine.bin", kOther);
    b.sync();
    a.sync();
    CHECK(readFile(a.root / "Photos" / "mine.bin") == kOther);
}

TEST(online_pull_turning_a_folder_back_on_brings_its_files) {
    fs::path base = freshDir("online_pull_back_on");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Photos" / "p.bin", kSmall);
    a.sync();
    Node b(base, "B", mem, true);
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({})).ok());
    b.sync();
    CHECK(!fs::exists(b.root / "Photos"));
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({"Photos"})).ok());
    const PullSummary s = b.sync();
    CHECK(readFile(b.root / "Photos" / "p.bin") == kSmall);
    CHECK_EQ(s.onlineOnly, uint64_t(0));
    CHECK(b.dev->onlineList().files.empty());
}

TEST(online_pull_with_the_policy_lost_nothing_is_downloaded_and_what_is_here_stays_current) {
    fs::path base = freshDir("online_pull_lost");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Work" / "w.bin", kSmall);
    a.sync();
    Node b(base, "B", mem, true);
    CHECK(b.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    b.sync();
    CHECK(fs::exists(b.root / "Work" / "w.bin"));
    b.dev.reset();
    fs::remove(b.state / "policy");
    b.restart();
    writeFile(a.root / "Work" / "w.bin", kOther);
    writeFile(a.root / "Work" / "new.bin", kBig);
    a.sync();
    const PullSummary s = b.sync();
    CHECK(b.dev->policyLost());
    CHECK(readFile(b.root / "Work" / "w.bin") == kOther);  // a file it has a record of is still brought up to date
    CHECK(!fs::exists(b.root / "Work" / "new.bin"));
    CHECK_EQ(s.policyHeld, uint64_t(1));
    CHECK_EQ(s.onlineOnly, uint64_t(0));
    const OnlineList l = b.dev->onlineList();
    CHECK(l.policyLost);
    CHECK(paths(l) == (std::set<std::string>{"Work/new.bin"}));
    // The person answers again: keep everything. The held-back file comes.
    CHECK(b.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    b.sync();
    CHECK(readFile(b.root / "Work" / "new.bin") == kBig);
    CHECK(!b.dev->onlineList().policyLost);
}

TEST(online_pull_a_name_on_the_leave_out_list_is_counted_as_left_out_not_as_online) {
    fs::path base = freshDir("online_pull_leaveout");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Photos" / "keep.bin", kSmall);
    writeFile(a.root / "Photos" / "skip.tmpx", kOther);
    a.sync();
    Node b(base, "B", mem, true);
    b.dev->setLeaveOut({"*.tmpx"});
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({})).ok());
    const PullSummary s = b.sync();
    CHECK_EQ(s.leftOut, uint64_t(1));
    CHECK_EQ(s.onlineOnly, uint64_t(1));
    CHECK(paths(b.dev->onlineList()) == (std::set<std::string>{"Photos/keep.bin"}));
}

TEST(online_pull_the_computers_own_conflict_copy_is_brought_though_its_folder_is_off) {
    fs::path base = freshDir("online_pull_own_copy");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Photos" / "x.bin", kSmall);
    a.sync();
    Node b(base, "B", mem, true);
    CHECK(b.dev->setPolicy(FolderPolicy::keepEverything()).ok());
    b.sync();
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({})).ok());  // off now; x.bin is here and stays
    writeFile(a.root / "Photos" / "x.bin", kBig);    // both edit the same version
    writeFile(b.root / "Photos" / "x.bin", kOther);
    a.sync();  // A's edit comes first and keeps the name
    b.sync();  // B's edit becomes a conflict copy
    b.sync();
    CHECK(readFile(b.root / "Photos" / "x.bin") == kBig);
    size_t mine = 0;
    for (const auto &e : fs::directory_iterator(b.root / "Photos"))
        if (e.path().filename() != "x.bin" && readFile(e.path()) == kOther) ++mine;
    CHECK_EQ(mine, size_t(1));  // the person's own bytes are on this disk, not only in the drive
    CHECK(b.dev->onlineList().files.empty());
    // A file of the other computer is held back as before.
    writeFile(a.root / "Photos" / "y.bin", kSmall);
    a.sync();
    b.sync();
    CHECK(!fs::exists(b.root / "Photos" / "y.bin"));
}

namespace {

// Passes every request on and notes what the packs were asked for: (pack, first byte, bytes answered).
class PackReadLog : public ObjectStore {
public:
    explicit PackReadLog(ObjectStore &inner) : inner_(inner) {}
    struct Read {
        std::string key;
        uint64_t offset, got;
    };
    std::vector<Read> reads;
    Status put(const std::string &k, const Bytes &d) override { return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override {
        auto r = inner_.get(k);
        note(k, 0, r.value.size());
        return r;
    }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        auto r = inner_.getRange(k, o, l);
        note(k, o, r.value.size());
        return r;
    }
    Result<Tail> getTail(const std::string &k, uint64_t l) override {
        auto r = inner_.getTail(k, l);
        note(k, r.value.objectSize - r.value.bytes.size(), r.value.bytes.size());
        return r;
    }
    Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    Result<std::vector<ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override { return inner_.listTimed(p, a, n); }
    Status copy(const std::string &f, const std::string &t) override { return inner_.copy(f, t); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { return inner_.remove(k); }
    Result<int64_t> serviceTime() override { return inner_.serviceTime(); }

private:
    void note(const std::string &k, uint64_t o, uint64_t got) {
        std::lock_guard<std::mutex> lock(m_);
        if (k.compare(0, 6, kPackPrefix) == 0) reads.push_back({k, o, got});
    }
    std::mutex m_;
    ObjectStore &inner_;
};

}  // namespace

TEST(online_pull_no_read_takes_in_a_piece_of_a_pack_that_holds_only_off_files) {
    // The off file's bytes alone, stored by another drive: its pieces' fingerprints (the same bytes make the same pieces).
    std::set<Fingerprint> offFps;
    {
        fs::path base = freshDir("online_pull_packs_probe");
        MemStore probe;
        Node p(base, "P", probe);
        writeFile(p.root / "Photos" / "p.bin", kHuge);
        p.sync();
        for (const auto &kv : probe.objects)
            if (kv.first.compare(0, 6, kPackPrefix) == 0) {
                auto idx = readPackIndex(probe, kv.first);
                CHECK(idx.ok());
                for (const PackEntry &e : idx.value) offFps.insert(e.fp);
            }
    }
    CHECK(!offFps.empty());
    fs::path base = freshDir("online_pull_packs");
    MemStore mem;
    Node a(base, "A", mem);
    writeFile(a.root / "Photos" / "p.bin", kHuge);
    writeFile(a.root / "Work" / "w.bin", kWork);  // one batch of two or more packs; most of its bytes are wanted by a computer that keeps Work
    a.sync();
    size_t offOnly = 0;
    std::map<std::string, std::vector<PackEntry>> entries;
    for (const auto &kv : mem.objects) {
        if (kv.first.compare(0, 6, kPackPrefix) != 0) continue;
        auto idx = readPackIndex(mem, kv.first);
        CHECK(idx.ok());
        bool only = true;
        for (const PackEntry &e : idx.value) only = only && offFps.count(e.fp);
        offOnly += only;
        if (only) entries[kv.first] = idx.value;
    }
    CHECK(offOnly >= 1);  // (the test's own setup: a pack with nothing a computer that keeps Work wants)
    PackReadLog log(mem);
    Node b(base, "B", log, true);
    CHECK(b.dev->setPolicy(FolderPolicy::chooseFolders({"Work"})).ok());
    b.sync();
    CHECK(readFile(b.root / "Work" / "w.bin") == kWork);
    CHECK(!fs::exists(b.root / "Photos"));
    size_t overlapping = 0;
    for (const PackReadLog::Read &r : log.reads) {
        auto it = entries.find(r.key);
        if (it == entries.end()) continue;
        for (const PackEntry &e : it->second)
            if (e.offset < r.offset + r.got && r.offset < e.offset + e.length) { ++overlapping; break; }
    }
    CHECK_EQ(overlapping, size_t(0));
}
