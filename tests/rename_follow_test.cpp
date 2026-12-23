// Following other computers' folder renames (design 7, slice S5b): a rename another computer made moves this computer's folder rules
// (the rule at the old folder and every rule below it), writes nothing when the option is off, and survives a power cut.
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

struct Cut {};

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

const Bytes k1 = randomBytes(11, 20000), k2 = randomBytes(12, 30000), k3 = randomBytes(13, 25000), k4 = randomBytes(14, 21000);

FolderPolicy keepAllExcept(std::initializer_list<std::pair<const char *, FolderRule>> rules) {
    FolderPolicy p;
    for (const auto &r : rules) p.byFolder[r.first] = r.second;
    return p;
}

// A: a plain computer; B: one that chooses folders and has pulled once under `policy`.
struct Pair {
    fs::path base;
    MemStore mem;
    Node a, b;
    Pair(const std::string &name, bool bChooses = true) : base(freshDir(name)), a(base, "A", mem), b(base, "B", mem, bChooses) {}
};
}  // namespace

TEST(rename_follow_an_off_folder_renamed_elsewhere_stays_off_under_its_new_name) {
    Pair p("rename_follow_off");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "sub" / "two.bin", k2);
    writeFile(p.a.root / "Notes" / "n.txt", k3);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    CHECK(!fs::exists(p.b.root / "Photos"));
    CHECK(fs::exists(p.b.root / "Notes" / "n.txt"));
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    const PullSummary s = p.b.sync();
    // The rule moved (C3: the old folder has nothing left on the drive, so it is dropped), nothing came down, and the files are listed.
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Pictures", FolderRule::Off}}));
    CHECK(!fs::exists(p.b.root / "Pictures"));
    CHECK_EQ(s.fetched, uint64_t(0));
    CHECK(paths(p.b.dev->onlineList()) == (std::set<std::string>{"Pictures/one.bin", "Pictures/sub/two.bin"}));
    CHECK(fs::exists(p.b.root / "Notes" / "n.txt"));
    // A second look at the same drive writes nothing, and a rule the person removes stays removed.
    CHECK(p.b.dev->setPolicy(FolderPolicy()).ok());
    p.b.restart();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy());
}

TEST(rename_follow_the_rules_below_the_old_folder_move_with_it) {
    Pair p("rename_follow_below");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "Fav" / "two.bin", k2);
    writeFile(p.a.root / "Photos" / "Raw" / "three.bin", k3);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}, {"Photos/Fav", FolderRule::Keep}})).ok());
    p.b.sync();
    CHECK(fs::exists(p.b.root / "Photos" / "Fav" / "two.bin"));
    CHECK(!fs::exists(p.b.root / "Photos" / "one.bin"));
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Pictures", FolderRule::Off}, {"Pictures/Fav", FolderRule::Keep}}));
    CHECK(fs::exists(p.b.root / "Pictures" / "Fav" / "two.bin"));
    CHECK(!fs::exists(p.b.root / "Pictures" / "one.bin"));
    CHECK(!fs::exists(p.b.root / "Pictures" / "Raw"));
    CHECK(paths(p.b.dev->onlineList()) == (std::set<std::string>{"Pictures/one.bin", "Pictures/Raw/three.bin"}));
}

TEST(rename_follow_a_folder_kept_only_by_an_ancestor_gets_its_own_keep_rule_where_nothing_keeps_it) {
    Pair p("rename_follow_c4");
    writeFile(p.a.root / "Docs" / "top.txt", k1);
    writeFile(p.a.root / "Docs" / "Sub" / "a.txt", k2);
    writeFile(p.a.root / "Docs" / "Sub" / "b.txt", k3);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(FolderPolicy::chooseFolders({"Docs"})).ok());  // default off, Docs kept: Docs/Sub is kept by the ancestor only
    p.b.sync();
    CHECK(fs::exists(p.b.root / "Docs" / "Sub" / "a.txt"));
    fs::rename(p.a.root / "Docs" / "Sub", p.a.root / "Sub");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs", "Sub"}));
    CHECK(fs::exists(p.b.root / "Sub" / "a.txt"));
    CHECK(fs::exists(p.b.root / "Sub" / "b.txt"));
    CHECK(fs::exists(p.b.root / "Docs" / "top.txt"));
    CHECK(paths(p.b.dev->onlineList()).empty());
}

TEST(rename_follow_a_kept_folder_moved_under_a_kept_one_adds_no_rule) {
    Pair p("rename_follow_nochange");
    writeFile(p.a.root / "Docs" / "Sub" / "a.txt", k1);
    writeFile(p.a.root / "Docs" / "top.txt", k2);
    writeFile(p.a.root / "Other" / "x.txt", k3);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(FolderPolicy::chooseFolders({"Docs", "Other"})).ok());
    p.b.sync();
    fs::rename(p.a.root / "Docs" / "Sub", p.a.root / "Other" / "Sub");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs", "Other"}));  // N already has a rule above it: nothing is written
    CHECK(fs::exists(p.b.root / "Other" / "Sub" / "a.txt"));
}

TEST(rename_follow_with_the_option_off_no_rule_is_edited) {
    Pair p("rename_follow_c8");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    p.b.options.folderChoice = false;  // the program starts again with the option off on a computer whose pin says it was used
    p.b.restart();
    p.b.sync();
    CHECK(p.b.dev->oo());
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
}

TEST(rename_follow_a_first_read_pairs_nothing) {
    Pair p("rename_follow_first");
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();  // an empty drive
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();  // the first batches this computer has read
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
}

TEST(rename_follow_a_lost_policy_is_not_written) {
    Pair p("rename_follow_lost");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    std::ofstream(p.b.state / "policy", std::ios::trunc) << "junk\n";
    p.b.restart();
    p.b.sync();
    CHECK(p.b.dev->policyLost());
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->policyLost());
    std::ifstream in(p.b.state / "policy");
    std::string line;
    std::getline(in, line);
    CHECK_EQ(line, std::string("junk"));
}

TEST(rename_follow_a_cut_after_the_rule_is_written_is_repaired_by_the_next_read) {
    Pair p("rename_follow_cut");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.dev->hooks.afterRulePair = [] { throw Cut(); };
    bool cut = false;
    try {
        (void)p.b.dev->pull();
    } catch (const Cut &) {
        cut = true;
    }
    CHECK(cut);
    p.b.restart();  // the cache was not saved: the batches are read again
    int fired = 0;
    p.b.dev->hooks.afterRulePair = [&] { ++fired; };
    const PullSummary s = p.b.sync();
    CHECK_EQ(fired, 0);  // the rule is already there: nothing to write
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Pictures", FolderRule::Off}}));
    CHECK_EQ(s.fetched, uint64_t(0));
    CHECK(!fs::exists(p.b.root / "Pictures"));
    CHECK(paths(p.b.dev->onlineList()) == (std::set<std::string>{"Pictures/one.bin", "Pictures/two.bin"}));
}

TEST(rename_follow_a_move_into_a_folder_that_has_files_is_not_a_rename) {
    Pair p("rename_follow_negative");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    writeFile(p.a.root / "Pictures" / "old.bin", k4);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    fs::rename(p.a.root / "Photos" / "one.bin", p.a.root / "Pictures" / "one.bin");
    fs::rename(p.a.root / "Photos" / "two.bin", p.a.root / "Pictures" / "two.bin");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
    CHECK(fs::exists(p.b.root / "Pictures" / "one.bin"));  // an ordinary arrival, by the rule of its place
}

std::string ownHex(const Node &n) {
    std::ifstream in(n.state / "device");
    std::string head, id;
    std::getline(in, head);
    std::getline(in, id);
    return id;
}

// S5 review, MUST 1: a rename inside one parent moves the rule even though the shared parent has a rule of its own.
TEST(rename_follow_a_rename_inside_a_parent_with_its_own_rule_moves_the_rule) {
    Pair p("rename_follow_same_parent");
    writeFile(p.a.root / "Work" / "Docs" / "a.txt", k1);
    writeFile(p.a.root / "Work" / "other.txt", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Work", FolderRule::Off}, {"Work/Docs", FolderRule::Keep}})).ok());
    p.b.sync();
    CHECK(fs::exists(p.b.root / "Work" / "Docs" / "a.txt"));
    fs::rename(p.a.root / "Work" / "Docs", p.a.root / "Work" / "Docs2");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Work", FolderRule::Off}, {"Work/Docs2", FolderRule::Keep}}));
    CHECK(fs::exists(p.b.root / "Work" / "Docs2" / "a.txt"));
}

// MUST 2: this computer still holds something under the old folder that the rename did not carry: the rule is copied, not moved.
TEST(rename_follow_a_file_not_yet_published_under_the_old_folder_keeps_the_old_rule) {
    Pair p("rename_follow_unpublished");
    writeFile(p.a.root / "Docs" / "a.txt", k1);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(FolderPolicy::chooseFolders({"Docs"})).ok());
    p.b.sync();
    writeFile(p.b.root / "Docs" / "mine.txt", k3);  // not published yet
    fs::rename(p.a.root / "Docs", p.a.root / "Docs2");
    p.a.sync();
    auto g = p.b.dev->pull();
    CHECK(g.ok());
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs", "Docs2"}));
    CHECK(fs::exists(p.b.root / "Docs" / "mine.txt"));
}

// MUST 3: a folder off only by a rule above it that arrives where this computer keeps things is written off at its new name.
TEST(rename_follow_a_folder_off_by_an_ancestor_arriving_in_a_kept_place_gets_an_off_rule) {
    Pair p("rename_follow_off_arrives_kept");
    writeFile(p.a.root / "Archive" / "Old" / "x.bin", k1);
    writeFile(p.a.root / "Archive" / "keep.txt", k2);
    writeFile(p.a.root / "Docs" / "d.txt", k3);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Archive", FolderRule::Off}})).ok());
    p.b.sync();
    CHECK(!fs::exists(p.b.root / "Archive"));
    fs::rename(p.a.root / "Archive" / "Old", p.a.root / "Docs" / "Old");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Archive", FolderRule::Off}, {"Docs/Old", FolderRule::Off}}));
    CHECK(!fs::exists(p.b.root / "Docs" / "Old"));
    CHECK(paths(p.b.dev->onlineList()).count("Docs/Old/x.bin") == 1);
}

// MUST 4: batches of an identity this computer gave up are its own, not another computer's.
TEST(rename_follow_a_retired_identity_of_this_computer_is_not_another_computer) {
    Pair p("rename_follow_retired");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    std::string id, line;
    {
        std::ifstream in(p.a.state / "device");
        std::getline(in, line);
        std::getline(in, id);
    }
    std::ofstream(p.b.state / "retired", std::ios::trunc) << id << "\n";
    p.b.restart();
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
}

// SHOULD 5: a cache that was lost does not make the old batches new.
TEST(rename_follow_a_lost_cache_does_not_pair_old_batches_again) {
    Pair p("rename_follow_lost_cache");
    writeFile(p.b.root / "mine.txt", k4);  // this computer has a journal of its own, so the drive is not empty when it starts
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Pictures", FolderRule::Off}}));
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());  // the person's own choice afterwards
    p.b.dev.reset();
    std::error_code ec;
    for (fs::directory_iterator it(p.b.state / "cache", ec), end; !ec && it != end; it.increment(ec)) {  // what the cache held of the other computer is gone
        const std::string n = it->path().filename().string();
        if (n.compare(0, 2, "j-") == 0 && n.find(ownHex(p.b)) != 2) fs::remove(it->path(), ec);
    }
    p.b.restart();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
}

// SHOULD 6: shapes of renames that are easy to get wrong.
TEST(rename_follow_a_chain_of_renames_in_one_refresh_ends_at_the_last_name) {
    Pair p("rename_follow_chain");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    fs::rename(p.a.root / "Photos", p.a.root / "Pics");
    p.a.sync();
    fs::rename(p.a.root / "Pics", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Pictures", FolderRule::Off}}));
}

TEST(rename_follow_a_swap_of_two_folders_pairs_nothing) {
    Pair p("rename_follow_swap");
    writeFile(p.a.root / "X" / "one.bin", k1);
    writeFile(p.a.root / "Y" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"X", FolderRule::Off}})).ok());
    p.b.sync();
    fs::rename(p.a.root / "X", p.a.root / "T");
    fs::rename(p.a.root / "Y", p.a.root / "X");
    fs::rename(p.a.root / "T", p.a.root / "Y");
    p.a.sync();
    p.b.sync();
    // Neither folder's files arrive under the other with the same names and bytes, so nothing pairs: each place keeps its own rule.
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"X", FolderRule::Off}}));
}

TEST(rename_follow_a_rename_and_a_rename_back_ends_where_it_began) {
    Pair p("rename_follow_back");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Pictures", FolderRule::Off}}));
    fs::rename(p.a.root / "Pictures", p.a.root / "Photos");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
}

TEST(rename_follow_a_rename_into_a_left_out_folder_moves_nothing) {
    Pair p("rename_follow_left_out");
    writeFile(p.a.root / "Photos" / "one.bin", k1);
    writeFile(p.a.root / "Photos" / "two.bin", k2);
    p.a.sync();
    CHECK(p.b.dev->setPolicy(keepAllExcept({{"Photos", FolderRule::Off}})).ok());
    p.b.sync();
    p.a.dev->setLeaveOut({"Pictures"});
    fs::rename(p.a.root / "Photos", p.a.root / "Pictures");
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == keepAllExcept({{"Photos", FolderRule::Off}}));
}
