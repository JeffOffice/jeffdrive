// engine/nameclash.h: which entry of a folder stands where a differently spelled name is wanted. Pure: the disk's answer is handed in.
#include <map>
#include "check.h"
#include "nameclash.h"

using namespace jd;

TEST(nameclash_the_entry_the_disk_says_is_the_same_place_is_the_clash) {
    const std::vector<std::string> in = {"a.txt", "Q.dat", "z"};
    CHECK(clashingEntry(in, "q.dat", [](const std::string &e) { return e == "Q.dat"; }) == "Q.dat");
}

TEST(nameclash_a_folder_that_holds_the_wanted_name_itself_has_no_clash) {
    const std::vector<std::string> in = {"Q.dat", "q.dat"};
    CHECK(clashingEntry(in, "q.dat", [](const std::string &) { return true; }).empty());
}

TEST(nameclash_no_entry_in_the_place_means_no_clash) {
    const std::vector<std::string> in = {"a.txt", "b.txt"};
    CHECK(clashingEntry(in, "q.dat", [](const std::string &) { return false; }).empty());
    CHECK(clashingEntry({}, "q.dat", [](const std::string &) { return true; }).empty());
}

namespace {
// A disk in memory: folder -> names; every wanted place that is not listed exactly "exists" (as on a disk that folds case).
struct StubDisk {
    std::map<std::string, std::vector<std::string>> folders;
    std::map<std::string, std::string> heldAt;   // wanted place -> the entry that is the same place
    int listings = 0, listThrows = 0;
    NameClashFinder finder(size_t detailMax = 50) {
        return NameClashFinder(
            [this](const std::string &f, std::vector<std::string> &n) {
                ++listings;
                if (listThrows) throw 1;
                auto it = folders.find(f);
                if (it == folders.end()) return false;
                n = it->second;
                return true;
            },
            [this](const std::string &rel) { return heldAt.count(rel) != 0; },
            [this](const std::string &f, const std::string &e, const std::string &rel) { return (f.empty() ? e : f + "/" + e) == heldAt[rel]; }, detailMax);
    }
};
}  // namespace

TEST(nameclash_many_skipped_paths_in_one_folder_list_it_once) {
    StubDisk d;
    d.folders[""] = {"a"};
    d.folders["a"] = {"x1", "x2", "x3"};
    NameClashFinder f = d.finder();
    for (const char *p : {"a/x1", "a/x2", "a/x3", "a/x1"}) f.note(p);
    CHECK_EQ(d.listings, 2);   // "" and "a", once each
    CHECK_EQ(f.total(), uint64_t(0));
}

TEST(nameclash_past_fifty_clashes_are_counted_and_not_looked_at_one_by_one) {
    StubDisk d;
    d.folders[""] = {"d"};
    for (int i = 0; i < 60; ++i) {
        const std::string n = std::to_string(100 + i);
        d.folders["d"].push_back("X" + n);
        d.heldAt["d/x" + n] = "d/X" + n;
    }
    NameClashFinder f = d.finder();
    for (int i = 0; i < 60; ++i) f.note("d/x" + std::to_string(100 + i));
    CHECK_EQ(f.total(), uint64_t(60));
    CHECK_EQ(f.detail().size(), size_t(50));
    CHECK_EQ(d.listings, 2);
    CHECK(f.detail().count("d/x100") && f.detail().at("d/x100") == "X100");
}

TEST(nameclash_a_clashing_folder_is_one_clash_at_the_folder) {
    StubDisk d;
    d.folders[""] = {"Docs"};
    d.heldAt["docs"] = "Docs";
    NameClashFinder f = d.finder();
    f.note("docs/a.txt");
    f.note("docs/b.txt");
    f.note("docs/sub/c.txt");
    CHECK_EQ(f.total(), uint64_t(1));
    CHECK(f.detail().size() == 1 && f.detail().begin()->first == "docs" && f.detail().begin()->second == "Docs");
}

TEST(nameclash_nothing_there_and_a_listing_that_throws_record_nothing) {
    StubDisk d;
    d.folders[""] = {"a"};
    NameClashFinder f = d.finder();
    f.note("zzz/q");   // not on the disk at all
    CHECK_EQ(f.total(), uint64_t(0));
    StubDisk t;
    t.listThrows = 1;
    NameClashFinder g = t.finder();
    g.note("a/b");
    CHECK_EQ(g.total(), uint64_t(0));
}
