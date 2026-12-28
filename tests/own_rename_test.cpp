// The own-rename rule (design 7, "Own renames", slice S5c): a folder this computer's person renames keeps its rule, whether the rule is the
// folder's own or an enclosing one, even when one file could not be read; off follows only on strong evidence; a move into a folder that has files
// is no rename; the rule is written before anything is journaled, so a power cut between the two is repaired by the next walk.
#include <sys/stat.h>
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
    void sync() {
        auto p = dev->publish();
        CHECK(p.ok());
        auto g = dev->pull();
        CHECK(g.ok());
    }
};

const Bytes k1 = randomBytes(21, 20000), k2 = randomBytes(22, 30000), k3 = randomBytes(23, 25000), k4 = randomBytes(24, 21000);

FolderPolicy rules(FolderRule def, std::initializer_list<std::pair<const char *, FolderRule>> r) {
    FolderPolicy p;
    p.defaultRule = def;
    for (const auto &x : r) p.byFolder[x.first] = x.second;
    return p;
}

// A: a plain computer that makes the files; B: a computer that chooses folders and has pulled them under `policy`.
struct Pair {
    fs::path base;
    MemStore mem;
    Node a, b;
    Pair(const std::string &name) : base(freshDir(name)), a(base, "A", mem), b(base, "B", mem, true) {}
    void start(const FolderPolicy &policy) {
        a.sync();
        CHECK(b.dev->setPolicy(policy).ok());
        b.sync();
    }
};

}  // namespace

TEST(own_rename_a_kept_folder_on_a_default_off_computer_keeps_its_rule_at_the_new_name) {
    Pair p("own_rename_kept");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    writeFile(p.a.root / "Other" / "o.bin", k3);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    CHECK(fs::exists(p.b.root / "Docs" / "a.bin"));
    CHECK(!fs::exists(p.b.root / "Other"));
    fs::rename(p.b.root / "Docs", p.b.root / "Documents2");
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Documents2"}));
    p.a.sync();  // the rename reached the drive as it was: the files are at the new name, and nowhere else
    CHECK(fs::exists(p.a.root / "Documents2" / "a.bin") && fs::exists(p.a.root / "Documents2" / "b.bin"));
    CHECK(!fs::exists(p.a.root / "Docs"));
    CHECK(fs::exists(p.b.root / "Documents2" / "a.bin"));
}

TEST(own_rename_one_unreadable_file_does_not_hide_the_rename) {
    Pair p("own_rename_unreadable");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    writeFile(p.a.root / "Docs" / "c.bin", k3);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    fs::rename(p.b.root / "Docs", p.b.root / "Documents2");
    chmod((p.b.root / "Documents2" / "b.bin").c_str(), 0);
    auto pub = p.b.dev->publish();
    CHECK(pub.ok());
    CHECK(pub.value.skipped > 0);
    // Two of three came back with the same bytes and the third could not be read: the rule follows (without it the new name is off).
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Documents2"}));
    chmod((p.b.root / "Documents2" / "b.bin").c_str(), 0644);
    p.b.sync();
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Documents2" / "b.bin"));
}

TEST(own_rename_a_folder_kept_only_by_an_ancestor_moved_to_a_default_off_place_is_kept) {
    Pair p("own_rename_ancestor");
    writeFile(p.a.root / "Docs" / "top.bin", k1);
    writeFile(p.a.root / "Docs" / "Sub" / "x.bin", k2);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    CHECK(fs::exists(p.b.root / "Docs" / "Sub" / "x.bin"));
    fs::rename(p.b.root / "Docs" / "Sub", p.b.root / "Sub");
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs", "Sub"}));
    CHECK(fs::exists(p.b.root / "Sub" / "x.bin"));
}

TEST(own_rename_into_a_folder_that_has_files_is_no_rename) {
    Pair p("own_rename_existing");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "z.bin", k4);
    writeFile(p.a.root / "Other" / "o.bin", k3);
    p.start(FolderPolicy::chooseFolders({"Docs", "Other"}));
    CHECK(p.b.dev->setPolicy(FolderPolicy::chooseFolders({"Docs"})).ok());
    fs::rename(p.b.root / "Docs" / "a.bin", p.b.root / "Other" / "a.bin");
    int fired = 0;
    p.b.dev->hooks.afterOwnRulePair = [&] { ++fired; };
    p.b.sync();
    CHECK_EQ(fired, 0);
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs"}));
}

TEST(own_rename_a_name_that_matches_nothing_is_no_rename) {
    Pair p("own_rename_nomatch");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Keep" / "k.bin", k3);
    p.start(FolderPolicy::chooseFolders({"Docs", "Keep"}));
    fs::remove_all(p.b.root / "Docs");
    writeFile(p.b.root / "New" / "other.bin", k2);  // not a name of Docs
    int fired = 0;
    p.b.dev->hooks.afterOwnRulePair = [&] { ++fired; };
    p.b.sync();
    CHECK_EQ(fired, 0);
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs", "Keep"}));
}

TEST(own_rename_off_follows_only_on_strong_evidence) {
    // A folder off by its own rule (its files are still on this disk: nothing frees them yet) renamed with a stranger beside the files: weak, no rule moves.
    {
        Pair p("own_rename_off_weak");
        writeFile(p.a.root / "Big" / "a.bin", k1);
        writeFile(p.a.root / "Big" / "b.bin", k2);
        p.a.sync();
        p.b.sync();
        CHECK(p.b.dev->setPolicy(rules(FolderRule::Keep, {{"Big", FolderRule::Off}})).ok());
        fs::rename(p.b.root / "Big", p.b.root / "Big2");
        writeFile(p.b.root / "Big2" / "stranger.bin", k4);
        p.b.sync();
        CHECK(p.b.dev->folderPolicy() == rules(FolderRule::Keep, {{"Big", FolderRule::Off}}));
    }
    // The same rename with nothing else in the folder: strong, the rule moves.
    {
        Pair p("own_rename_off_strong");
        writeFile(p.a.root / "Big" / "a.bin", k1);
        writeFile(p.a.root / "Big" / "b.bin", k2);
        p.a.sync();
        p.b.sync();
        CHECK(p.b.dev->setPolicy(rules(FolderRule::Keep, {{"Big", FolderRule::Off}})).ok());
        fs::rename(p.b.root / "Big", p.b.root / "Big2");
        p.b.sync();
        CHECK(p.b.dev->folderPolicy() == rules(FolderRule::Keep, {{"Big2", FolderRule::Off}}));
    }
}

TEST(own_rename_weak_evidence_still_keeps_a_kept_folder) {
    Pair p("own_rename_weak_keep");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    // A stranger beside the files makes the evidence weak; a kept folder arriving where nothing keeps it is still kept (a false keep costs nothing).
    fs::rename(p.b.root / "Docs", p.b.root / "Docs2");
    writeFile(p.b.root / "Docs2" / "other.bin", randomBytes(99, 5000));
    p.b.sync();
    CHECK(p.b.dev->folderPolicy().ruleFor("Docs2/a.bin") == FolderRule::Keep);
    CHECK(p.b.dev->folderPolicy().ruleFor("Docs2/other.bin") == FolderRule::Keep);
}

TEST(own_rename_the_old_rule_stays_when_another_computer_still_has_files_under_it) {
    Pair p("own_rename_keepold");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    fs::rename(p.b.root / "Docs", p.b.root / "Docs2");
    writeFile(p.a.root / "Docs" / "late.bin", k2);  // another computer adds a file under the old name before this one publishes
    CHECK(p.a.dev->publish().ok());
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs", "Docs2"}));
    CHECK(fs::exists(p.b.root / "Docs" / "late.bin"));
}

TEST(own_rename_a_cut_after_the_rule_is_written_is_repaired_by_the_next_walk) {
    Pair p("own_rename_cut");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    fs::rename(p.b.root / "Docs", p.b.root / "Docs2");
    p.b.dev->hooks.afterOwnRulePair = [] { throw Cut(); };
    bool cut = false;
    try {
        (void)p.b.dev->publish();
    } catch (const Cut &) {
        cut = true;
    }
    CHECK(cut);
    p.a.sync();  // nothing of the rename is journaled yet
    CHECK(fs::exists(p.a.root / "Docs" / "a.bin"));
    CHECK(!fs::exists(p.a.root / "Docs2"));
    p.b.restart();
    int fired = 0;
    p.b.dev->hooks.afterOwnRulePair = [&] { ++fired; };
    p.b.sync();
    CHECK_EQ(fired, 0);  // the rule is there (N has a rule: nothing more is written)
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs2"}));
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Docs2" / "a.bin") && !fs::exists(p.a.root / "Docs"));
}

TEST(own_rename_a_real_delete_changes_no_rule_and_still_deletes) {
    Pair p("own_rename_delete");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    fs::remove_all(p.b.root / "Docs");
    writeFile(p.b.root / "Keep" / "k.bin", k2);  // (a file elsewhere: the folder is not empty, so no hold)
    int fired = 0;
    p.b.dev->hooks.afterOwnRulePair = [&] { ++fired; };
    p.b.sync();
    p.a.sync();
    CHECK_EQ(fired, 0);
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs"}));
    CHECK(!fs::exists(p.a.root / "Docs" / "a.bin"));
}

TEST(own_rename_with_the_option_off_writes_no_policy) {
    const fs::path base = freshDir("own_rename_off_option");
    MemStore mem;
    Node a(base, "A", mem), b(base, "B", mem);
    writeFile(a.root / "Docs" / "a.bin", k1);
    a.sync();
    b.sync();
    fs::rename(b.root / "Docs", b.root / "Docs2");
    b.sync();
    CHECK(!fs::exists(b.state / "policy"));
    a.sync();
    CHECK(fs::exists(a.root / "Docs2" / "a.bin"));
}

TEST(own_rename_while_the_unsure_marker_stands_still_writes_the_rule) {
    Pair p("own_rename_unsure");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    {
        std::ofstream o(p.b.state / "unsure", std::ios::binary | std::ios::trunc);
        o << "JDUNSURE 1\nfirst\n";
    }
    p.b.restart();
    CHECK(p.b.dev->open().ok());
    CHECK(fs::exists(p.b.state / "unsure"));
    fs::rename(p.b.root / "Docs", p.b.root / "Docs2");
    auto pub = p.b.dev->publish();
    CHECK(pub.ok());
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs2"}));
    CHECK(fs::exists(p.b.root / "Docs2" / "a.bin"));
}

TEST(own_rename_is_not_looked_at_while_the_folder_is_held) {
    Pair p("own_rename_held");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    fs::remove_all(p.b.root / "Docs");  // everything is gone: the walk holds the folder and deletes nothing
    auto first = p.b.dev->publish();
    CHECK(first.ok());
    CHECK(first.value.held);
    writeFile(p.b.root / "Docs2" / "a.bin", k1);  // a put while held: no gone list, so no rename
    int fired = 0;
    p.b.dev->hooks.afterOwnRulePair = [&] { ++fired; };
    auto second = p.b.dev->publish();
    CHECK(second.ok());
    CHECK_EQ(fired, 0);
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Docs"}));
}

// MUST 1: a folder moved into a NEW parent (Docs to Archive/Docs): the topmost new folder is Archive, yet the pair is Docs and Archive/Docs.
TEST(own_rename_into_a_new_parent_folder_keeps_the_rule_at_the_new_place) {
    Pair p("own_rename_new_parent");
    writeFile(p.a.root / "Docs" / "a.bin", k1);
    writeFile(p.a.root / "Docs" / "b.bin", k2);
    writeFile(p.a.root / "Other" / "o.bin", k3);
    p.start(FolderPolicy::chooseFolders({"Docs"}));
    CHECK(fs::exists(p.b.root / "Docs" / "a.bin"));
    fs::create_directories(p.b.root / "Archive");
    fs::rename(p.b.root / "Docs", p.b.root / "Archive" / "Docs");
    p.b.sync();
    CHECK(p.b.dev->folderPolicy() == FolderPolicy::chooseFolders({"Archive/Docs"}));
    CHECK(fs::exists(p.b.root / "Archive" / "Docs" / "a.bin"));
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Archive" / "Docs" / "a.bin") && !fs::exists(p.a.root / "Docs"));
}

// MUST 2: names that could not be read match by path only: with every name locked there is no real recipe match, so no strong evidence and an
// off folder's rule does not follow.
TEST(own_rename_only_unreadable_names_are_no_strong_evidence) {
    Pair p("own_rename_only_locked");
    writeFile(p.a.root / "Big" / "a.bin", k1);
    writeFile(p.a.root / "Big" / "b.bin", k2);
    p.a.sync();
    p.b.sync();
    CHECK(p.b.dev->setPolicy(rules(FolderRule::Keep, {{"Big", FolderRule::Off}})).ok());
    fs::rename(p.b.root / "Big", p.b.root / "Big2");
    chmod((p.b.root / "Big2" / "a.bin").c_str(), 0);
    chmod((p.b.root / "Big2" / "b.bin").c_str(), 0);
    auto pub = p.b.dev->publish();
    CHECK(pub.ok());
    CHECK(pub.value.skipped > 0);
    CHECK(p.b.dev->folderPolicy() == rules(FolderRule::Keep, {{"Big", FolderRule::Off}}));
    chmod((p.b.root / "Big2" / "a.bin").c_str(), 0644);
    chmod((p.b.root / "Big2" / "b.bin").c_str(), 0644);
}

// SHOULD 3: a file under N that the Leave Out list keeps out of the walk is a stranger: strong evidence fails (an off folder's rule stays), while a
// kept folder is still kept (weak evidence is enough there).
TEST(own_rename_a_left_out_file_under_the_new_folder_is_a_stranger) {
    {
        Pair p("own_rename_leftout_off");
        writeFile(p.a.root / "Big" / "a.bin", k1);
        writeFile(p.a.root / "Big" / "b.bin", k2);
        p.a.sync();
        p.b.sync();
        p.b.dev->setLeaveOut({"*.tmp"});
        CHECK(p.b.dev->setPolicy(rules(FolderRule::Keep, {{"Big", FolderRule::Off}})).ok());
        fs::rename(p.b.root / "Big", p.b.root / "Big2");
        writeFile(p.b.root / "Big2" / "scratch.tmp", k4);
        p.b.sync();
        CHECK(p.b.dev->folderPolicy() == rules(FolderRule::Keep, {{"Big", FolderRule::Off}}));
    }
    {
        Pair p("own_rename_leftout_keep");
        writeFile(p.a.root / "Docs" / "a.bin", k1);
        writeFile(p.a.root / "Docs" / "b.bin", k2);
        p.start(FolderPolicy::chooseFolders({"Docs"}));
        p.b.dev->setLeaveOut({"*.tmp"});
        fs::rename(p.b.root / "Docs", p.b.root / "Docs2");
        writeFile(p.b.root / "Docs2" / "scratch.tmp", k4);
        p.b.sync();
        CHECK(p.b.dev->folderPolicy().ruleFor("Docs2/a.bin") == FolderRule::Keep);
    }
}
