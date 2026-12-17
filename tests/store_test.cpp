#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include "check.h"
#include "folderstore.h"
#include "memstore.h"

using namespace jd;
namespace fs = std::filesystem;

namespace {
fs::path freshDir(const char *name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}
Bytes bytes(const std::string &s) { return Bytes(s.begin(), s.end()); }
std::string str(const Bytes &b) { return std::string(b.begin(), b.end()); }
}  // namespace

TEST(store_round_trip) {
    FolderStore s(freshDir("rt"));
    CHECK(s.put("packs/ab/cd", bytes("hello")).ok());
    auto g = s.get("packs/ab/cd");
    CHECK(g.ok());
    CHECK_EQ(str(g.value), std::string("hello"));
    auto e = s.exists("packs/ab/cd");
    CHECK(e.ok() && e.value);
    auto n = s.exists("packs/none");
    CHECK(n.ok() && !n.value);
    CHECK(s.get("packs/none").status.code == Status::NotFound);
    CHECK(s.put("empty", Bytes()).ok());
    auto z = s.get("empty");
    CHECK(z.ok() && z.value.empty());
    CHECK(s.remove("packs/ab/cd").ok());
    CHECK(!s.exists("packs/ab/cd").value);
    CHECK(s.remove("packs/ab/cd").ok());  // removing twice is fine
}

namespace {
void foldersOf(ObjectStore &s) {
    for (const char *k : {"journal/b/000000000001", "journal/b/000000000002", "journal/a/000000000001", "journal/stray",
                          "packs/x/y", "journal/c/z/deep"})
        CHECK(s.put(k, bytes("1")).ok());
    auto f = s.listFolders("journal/", 10);
    CHECK(f.ok());
    CHECK((f.value == std::vector<std::string>{"journal/a/", "journal/b/", "journal/c/"}));
    auto two = s.listFolders("journal/", 2);
    CHECK((two.value == std::vector<std::string>{"journal/a/", "journal/b/"}));
    auto top = s.listFolders("", 10);
    CHECK((top.value == std::vector<std::string>{"journal/", "packs/"}));
    auto deep = s.listFolders("journal/c/", 10);
    CHECK((deep.value == std::vector<std::string>{"journal/c/z/"}));
    CHECK(s.listFolders("nope/", 10).value.empty());
    CHECK(s.remove("journal/a/000000000001").ok());
    CHECK((s.listFolders("journal/", 10).value == std::vector<std::string>{"journal/b/", "journal/c/"}));
}
}  // namespace
TEST(store_list_folders_folderstore) { FolderStore s(freshDir("lf")); foldersOf(s); }
TEST(store_list_folders_memstore) { jdtest::MemStore m; foldersOf(m); }

TEST(store_ranges) {
    FolderStore s(freshDir("range"));
    s.put("o", bytes("0123456789"));
    CHECK_EQ(str(s.getRange("o", 0, 4).value), std::string("0123"));
    CHECK_EQ(str(s.getRange("o", 3, 3).value), std::string("345"));
    CHECK_EQ(str(s.getRange("o", 8, 100).value), std::string("89"));   // past the end: cut
    CHECK_EQ(str(s.getRange("o", 9, 1).value), std::string("9"));      // last byte
    auto at = s.getRange("o", 10, 5);                                  // at the end
    CHECK(at.ok() && at.value.empty());
    auto past = s.getRange("o", 1000, 5);
    CHECK(past.ok() && past.value.empty());
    auto zero = s.getRange("o", 2, 0);
    CHECK(zero.ok() && zero.value.empty());
    auto huge = s.getRange("o", 1, UINT64_MAX);                        // no overflow
    CHECK(huge.ok());
    CHECK_EQ(str(huge.value), std::string("123456789"));
    CHECK(s.getRange("missing", 0, 1).status.code == Status::NotFound);
}

TEST(store_tail) {
    FolderStore s(freshDir("tail"));
    s.put("o", bytes("0123456789"));
    auto t = s.getTail("o", 4);
    CHECK(t.ok());
    CHECK_EQ(str(t.value.bytes), std::string("6789"));
    CHECK_EQ(t.value.objectSize, uint64_t(10));
    auto all = s.getTail("o", 100);  // longer than the object: the whole object
    CHECK_EQ(str(all.value.bytes), std::string("0123456789"));
    CHECK_EQ(all.value.objectSize, uint64_t(10));
    auto none = s.getTail("o", 0);
    CHECK(none.ok() && none.value.bytes.empty());
    CHECK_EQ(none.value.objectSize, uint64_t(10));
    auto huge = s.getTail("o", UINT64_MAX);
    CHECK(huge.ok());
    CHECK_EQ(huge.value.bytes.size(), size_t(10));
    s.put("empty", Bytes());
    auto e = s.getTail("empty", 8);
    CHECK(e.ok() && e.value.bytes.empty());
    CHECK_EQ(e.value.objectSize, uint64_t(0));
    CHECK(s.getTail("missing", 1).status.code == Status::NotFound);
    CHECK(s.getTail("../x", 1).status.code == Status::InvalidKey);
}

TEST(store_list) {
    FolderStore s(freshDir("list"));
    for (const char *k : {"b/2", "a/1", "b/1", "c", "a/2", "ab"}) s.put(k, bytes("x"));
    auto all = s.list("", "", 100);
    CHECK(all.ok());
    std::vector<std::string> want = {"a/1", "a/2", "ab", "b/1", "b/2", "c"};
    CHECK(all.value == want);
    CHECK((s.list("a/", "", 100).value == std::vector<std::string>{"a/1", "a/2"}));
    CHECK((s.list("a", "", 100).value == std::vector<std::string>{"a/1", "a/2", "ab"}));
    CHECK((s.list("", "a/2", 100).value == std::vector<std::string>{"ab", "b/1", "b/2", "c"}));
    CHECK((s.list("b/", "b/1", 100).value == std::vector<std::string>{"b/2"}));
    CHECK((s.list("", "", 2).value == std::vector<std::string>{"a/1", "a/2"}));
    CHECK((s.list("", "a/2", 2).value == std::vector<std::string>{"ab", "b/1"}));
    CHECK(s.list("", "", 0).value.empty());
    CHECK(s.list("zzz", "", 10).value.empty());
    CHECK(s.list("", "c", 10).value.empty());
    // paging through everything one at a time reproduces the full list
    std::vector<std::string> paged;
    std::string after;
    for (int i = 0; i < 20; ++i) {
        auto r = s.list("", after, 1);
        if (r.value.empty()) break;
        paged.push_back(r.value[0]);
        after = r.value[0];
    }
    CHECK(paged == want);
}

TEST(store_refuses_bad_keys) {
    FolderStore s(freshDir("keys"));
    std::vector<std::string> bad = {
        "", "..", "../x", "a/../b", "a/..", "/abs", "a//b", "a/", "./a", "a/./b", ".",
        "a\\b", "\\a", "C:/x", "C:x", std::string("a\0b", 3), "a\nb", ".jdtmp/x", ".jdtmp",
        "dir/trail.", "dir/trail ", std::string(FolderStore::kMaxKeyLength + 1, 'k')};
    for (const auto &k : bad) {
        CHECK(!FolderStore::keyIsValid(k));
        CHECK(s.put(k, bytes("x")).code == Status::InvalidKey);
        CHECK(s.get(k).status.code == Status::InvalidKey);
        CHECK(s.getRange(k, 0, 1).status.code == Status::InvalidKey);
        CHECK(s.exists(k).status.code == Status::InvalidKey);
        CHECK(s.remove(k).code == Status::InvalidKey);
    }
    CHECK(FolderStore::keyIsValid(std::string(FolderStore::kMaxKeyLength, 'k')));
    CHECK(FolderStore::keyIsValid("journal/laptop/0000000042"));
    CHECK(FolderStore::keyIsValid("a.b/c-d_e"));
    // nothing was written outside the folder or inside it
    CHECK(s.list("", "", 100).value.empty());
    CHECK(!fs::exists(fs::path(JD_TEST_TMP) / "x"));
}

TEST(store_put_replaces_whole) {
    FolderStore s(freshDir("replace"));
    s.put("k", bytes("a long first version"));
    s.put("k", bytes("short"));
    CHECK_EQ(str(s.get("k").value), std::string("short"));
    s.put("k", bytes("a much longer second version than before"));
    CHECK_EQ(str(s.get("k").value), std::string("a much longer second version than before"));
    CHECK_EQ(s.list("", "", 10).value.size(), size_t(1));
}

TEST(store_ignores_killed_put) {
    fs::path root = freshDir("killed");
    FolderStore s(root);
    s.put("real", bytes("ok"));
    // what a put killed between "write temp file" and "rename" leaves behind
    fs::create_directories(root / FolderStore::kTempDir);
    std::ofstream(root / FolderStore::kTempDir / "half-1234", std::ios::binary) << "partial";
    std::ofstream(root / FolderStore::kTempDir / "real", std::ios::binary) << "partial";
    CHECK((s.list("", "", 100).value == std::vector<std::string>{"real"}));
    CHECK_EQ(str(s.get("real").value), std::string("ok"));
    CHECK(!s.exists("half-1234").value);
    CHECK(s.get(std::string(FolderStore::kTempDir) + "/half-1234").status.code == Status::InvalidKey);
    // a later put still works with the leftovers present
    CHECK(s.put("other", bytes("fine")).ok());
    CHECK_EQ(s.list("", "", 100).value.size(), size_t(2));
}

namespace {
void putIfAbsentRules(ObjectStore &s) {
    CHECK(s.putIfAbsent("j/1", bytes("first")).ok());
    Status again = s.putIfAbsent("j/1", bytes("second"));
    CHECK(again.code == Status::Exists);
    CHECK_EQ(str(s.get("j/1").value), std::string("first"));  // the object was left alone
    CHECK(s.put("j/1", bytes("third")).ok());                 // an ordinary put still replaces
    CHECK_EQ(str(s.get("j/1").value), std::string("third"));
    CHECK(s.putIfAbsent("j/1", bytes("x")).code == Status::Exists);
    CHECK(s.putIfAbsent("j/empty", Bytes()).ok());
    CHECK(s.putIfAbsent("j/empty", bytes("x")).code == Status::Exists);
    CHECK(s.remove("j/1").ok());
    CHECK(s.putIfAbsent("j/1", bytes("again")).ok());          // after a delete the key is free
    CHECK_EQ(str(s.get("j/1").value), std::string("again"));
}
}  // namespace

TEST(store_put_if_absent_folder) {
    fs::path root = freshDir("pia");
    FolderStore s(root);
    putIfAbsentRules(s);
    CHECK(s.putIfAbsent("../x", bytes("y")).code == Status::InvalidKey);
    // a refused put leaves no temp file behind
    size_t temps = 0;
    for (auto &e : fs::directory_iterator(root / FolderStore::kTempDir)) { (void)e; ++temps; }
    CHECK_EQ(temps, size_t(0));
}

TEST(store_put_if_absent_memory) {
    jdtest::MemStore s;
    putIfAbsentRules(s);
}

// serviceTime(): a store with no service of its own answers by this computer's clock unless a test gave it one.
TEST(store_service_time_is_the_given_clock_or_this_computers) {
    const fs::path dir = fs::temp_directory_path() / "jd_store_service_time_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    FolderStore f(dir);
    const int64_t before = int64_t(std::time(nullptr));
    auto own = f.serviceTime();
    CHECK(own.ok() && own.value >= before && own.value <= before + 5);
    f.setServiceClock([] { return int64_t(123456); });
    auto set = f.serviceTime();
    CHECK(set.ok() && set.value == 123456);
    jdtest::MemStore mem;
    auto mown = mem.serviceTime();
    CHECK(mown.ok() && mown.value >= before && mown.value <= before + 5);
    mem.serviceClock = [] { return int64_t(777); };
    CHECK(mem.serviceTime().value == 777);
    mem.serviceClockFails = true;
    CHECK(!mem.serviceTime().ok());
    fs::remove_all(dir, ec);
}

// listTimed(): each key with its LastModified. A folder store says the file's own modification time (whole seconds).
TEST(store_list_timed_folder_gives_the_files_modification_time) {
    FolderStore s(freshDir("listtimed"));
    const int64_t before = int64_t(std::time(nullptr));
    CHECK(s.put("a/one", bytes("1")).ok());
    CHECK(s.put("a/two", bytes("22")).ok());
    CHECK(s.put("b/three", bytes("3")).ok());
    const int64_t after = int64_t(std::time(nullptr));
    auto l = s.listTimed("a/", "", 10);
    CHECK(l.ok() && l.value.size() == 2);
    if (l.value.size() == 2) {
        CHECK_EQ(l.value[0].key, std::string("a/one"));
        CHECK_EQ(l.value[1].key, std::string("a/two"));
        for (const ListedObject &o : l.value) CHECK(o.modified >= before - 2 && o.modified <= after + 2);
    }
    // the same keys as list(), with the same start-after and limit rules
    auto plain = s.list("", "a/one", 2);
    auto timed = s.listTimed("", "a/one", 2);
    CHECK(plain.ok() && timed.ok() && plain.value.size() == timed.value.size() && timed.value.size() == 2);
    for (size_t i = 0; i < plain.value.size() && i < timed.value.size(); ++i) CHECK_EQ(plain.value[i], timed.value[i].key);
    // an older file says its older time
    const fs::path p = freshDir("listtimed") / "old";
    { std::ofstream o(p, std::ios::binary); o << "x"; }
    std::error_code ec;
    fs::last_write_time(p, fs::last_write_time(p, ec) - std::chrono::hours(48), ec);
    CHECK(!ec);
    auto old = s.listTimed("old", "", 5);
    CHECK(old.ok() && old.value.size() == 1 && old.value[0].modified < before - 47 * 3600 && old.value[0].modified > before - 49 * 3600);
}

// The memory store's times are the ones a test sets, else the moment of the write by the clock it was given.
TEST(store_list_timed_memory_gives_set_or_stamped_times) {
    jdtest::MemStore m;
    int64_t clock = 1000;
    m.modifiedClock = [&] { return clock; };
    CHECK(m.put("k/a", bytes("a")).ok());
    clock = 2000;
    CHECK(m.putIfAbsent("k/b", bytes("b")).ok());
    m.objects["k/raw"] = bytes("r");   // put straight in: no stamp, so no time is made up
    m.setModified("k/a", 1500);
    auto l = m.listTimed("k/", "", 10);
    CHECK(l.ok() && l.value.size() == 3);
    if (l.value.size() == 3) {
        CHECK_EQ(l.value[0].modified, int64_t(1500));
        CHECK_EQ(l.value[1].modified, int64_t(2000));
        CHECK_EQ(l.value[2].modified, kNoTime);
    }
    CHECK(m.remove("k/a").ok());
    CHECK(m.modified.count("k/a") == 0);
}

// A store with no times of its own answers listTimed through list(), every time unknown (never zero).
TEST(store_list_timed_default_says_unknown) {
    struct Plain : ObjectStore {
        Status put(const std::string &, const Bytes &) override { return {}; }
        Status putIfAbsent(const std::string &, const Bytes &) override { return {}; }
        Result<Bytes> get(const std::string &) override { return {}; }
        Result<Bytes> getRange(const std::string &, uint64_t, uint64_t) override { return {}; }
        Result<Tail> getTail(const std::string &, uint64_t) override { return {}; }
        Result<bool> exists(const std::string &) override { return {}; }
        Result<std::vector<std::string>> list(const std::string &, const std::string &, size_t) override {
            Result<std::vector<std::string>> r;
            r.value = {"x", "y"};
            return r;
        }
        Result<std::vector<std::string>> listFolders(const std::string &, size_t) override { return {}; }
        Status remove(const std::string &) override { return {}; }
    } plain;
    auto l = plain.listTimed("", "", 10);
    CHECK(l.ok() && l.value.size() == 2 && l.value[0].key == "x" && l.value[0].modified == kNoTime && l.value[1].modified == kNoTime);
}

// copy(): the object under the new key, the old one still there; a missing source is NotFound and nothing is made.
static void copyRules(ObjectStore &s) {
    CHECK(s.put("src/one", bytes("hello")).ok());
    CHECK(s.copy("src/one", "dst/one").ok());
    auto g = s.get("dst/one");
    CHECK(g.ok() && str(g.value) == "hello");
    CHECK(s.get("src/one").ok());
    CHECK(s.put("dst/one", bytes("old")).ok());
    CHECK(s.copy("src/one", "dst/one").ok());   // replaces what is there
    CHECK_EQ(str(s.get("dst/one").value), std::string("hello"));
    CHECK(s.copy("src/none", "dst/none").code == Status::NotFound);
    CHECK(!s.exists("dst/none").value);
}
TEST(store_copy_folder) {
    FolderStore s(freshDir("copy"));
    copyRules(s);
}
TEST(store_copy_memory) {
    jdtest::MemStore s;
    copyRules(s);
}
