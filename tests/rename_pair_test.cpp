// Pairing of other computers' folder renames (engine/renamepair.h), and the rule move of a pair (engine/folderpolicy.h).
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "check.h"
#include "drivestate.h"
#include "folderpolicy.h"
#include "renamepair.h"

using namespace jd;

namespace {
constexpr int64_t kT0 = 1700000000000;

DeviceId dev(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    return d;
}

Recipe recipeOf(uint8_t seed, uint64_t size = 10) {
    Recipe r;
    r.size = size;
    if (size == 0) return r;
    RecipePiece p;
    p.fp.fill(seed);
    p.length = uint32_t(size);
    r.pieces.push_back(p);
    return r;
}

// A drive made of the batches the test adds, and the batches themselves (as a refresh would hand them over).
struct Rig {
    DriveState drive;
    std::map<std::string, VersionId> head;  // the version a path has now (for the base of a delete)
    std::map<DeviceId, uint64_t> next;
    std::vector<std::shared_ptr<const Batch>> all;

    struct Edit {
        bool del;
        std::string path;
        uint8_t seed;
        uint64_t size;
    };
    static Edit put(const std::string &p, uint8_t seed = 1, uint64_t size = 10) { return {false, p, seed, size}; }
    static Edit del(const std::string &p) { return {true, p, 0, 0}; }

    std::shared_ptr<const Batch> write(const DeviceId &d, int64_t timeMs, const std::vector<Edit> &edits) {
        auto b = std::make_shared<Batch>();
        b->device = d;
        b->deviceName = "x";
        b->sequence = ++next[d];
        b->lamport = b->sequence * 10 + d[0];
        b->timeMs = timeMs;
        for (const Edit &e : edits) {
            Change c;
            c.path = e.path;
            if (e.del) {
                c.kind = Change::Delete;
                c.base = head[e.path];
            } else {
                c.kind = Change::Put;
                c.recipe = recipeOf(e.seed, e.size);
                c.base = head.count(e.path) ? head[e.path] : VersionId();
            }
            b->changes.push_back(c);
            if (!e.del) head[e.path] = VersionId{d, b->sequence, uint32_t(b->changes.size() - 1)};
        }
        drive.addBatch(*b);
        all.push_back(b);
        return b;
    }
    std::vector<RenamePair> pair(const std::vector<std::shared_ptr<const Batch>> &fresh, bool first = false) {
        std::vector<std::shared_ptr<const Batch>> earlier;
        for (const auto &b : all) {
            bool isNew = false;
            for (const auto &f : fresh) isNew = isNew || f == b;
            if (!isNew) earlier.push_back(b);
        }
        return findRenamePairs(fresh, earlier, drive.state(), drive, first);
    }
};

// The files of a folder, as edits.
std::vector<Rig::Edit> filesIn(const std::string &folder, std::vector<std::string> names) {
    std::vector<Rig::Edit> v;
    uint8_t seed = 1;
    for (const std::string &n : names) v.push_back(Rig::put(folder + "/" + n, seed++));
    return v;
}
std::vector<Rig::Edit> rename(const std::string &from, const std::string &to, std::vector<std::string> names, bool dels = true) {
    std::vector<Rig::Edit> v;
    uint8_t seed = 1;
    if (dels)
        for (const std::string &n : names) v.push_back(Rig::del(from + "/" + n));
    for (const std::string &n : names) v.push_back(Rig::put(to + "/" + n, seed++));
    return v;
}
}  // namespace

TEST(rename_pair_a_clean_rename_pairs) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a", "b/c"}));
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs", "Papers", {"a", "b/c"}));
    auto got = r.pair({fresh});
    CHECK_EQ(got.size(), size_t(1));
    if (got.size() == 1) {
        CHECK_EQ(got[0].from, std::string("Docs"));
        CHECK_EQ(got[0].to, std::string("Papers"));
        CHECK(got[0].device == dev(2));
    }
}

TEST(rename_pair_a_first_read_pairs_nothing) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a"}));
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs", "Papers", {"a"}));
    CHECK_EQ(r.pair({fresh}, true).size(), size_t(0));
    CHECK_EQ(r.pair({fresh}, false).size(), size_t(1));
}

TEST(rename_pair_a_folder_below_another_pairs_with_a_top_level_one) {
    // C1: Docs/Sub moved to Sub: O is Docs/Sub, N is Sub (a common-suffix rule would find O = Docs and N = the root)
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs/Sub", {"a", "b"}));
    r.write(dev(1), kT0 + 10, {Rig::put("Docs/keep", 9)});
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs/Sub", "Sub", {"a", "b"}));
    auto got = r.pair({fresh});
    CHECK_EQ(got.size(), size_t(1));
    if (got.size() == 1) {
        CHECK_EQ(got[0].from, std::string("Docs/Sub"));
        CHECK_EQ(got[0].to, std::string("Sub"));
    }
}

TEST(rename_pair_the_topmost_emptied_folder_is_the_old_one) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs/Sub", {"a"}));
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs/Sub", "Archive/Docs/Sub", {"a"}));
    auto got = r.pair({fresh});
    // Docs holds nothing else, so O is Docs and N is Archive/Docs (the same relative path, Sub/a)
    CHECK_EQ(got.size(), size_t(1));
    if (got.size() == 1) {
        CHECK_EQ(got[0].from, std::string("Docs"));
        CHECK_EQ(got[0].to, std::string("Archive/Docs"));
    }
}

TEST(rename_pair_one_matching_name_is_enough_for_a_file_set_of_one) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"only"}));
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs", "Docs2", {"only"}));
    CHECK_EQ(r.pair({fresh}).size(), size_t(1));
}

TEST(rename_pair_a_file_left_under_the_old_folder_is_no_pair) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a", "b"}));
    // b is not deleted (still there): only a leaves
    auto fresh = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::put("Papers/a", 1)});
    CHECK_EQ(r.pair({fresh}).size(), size_t(0));
}

TEST(rename_pair_split_across_batches_pairs_when_the_second_is_fresh) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a", "b"}));
    auto first = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::del("Docs/b")});
    auto second = r.write(dev(2), kT0 + 2000, {Rig::put("Papers/a", 1), Rig::put("Papers/b", 2)});
    CHECK_EQ(r.pair({first}).size(), size_t(0));  // the puts are not there yet
    auto got = r.pair({second});
    CHECK_EQ(got.size(), size_t(1));
    // but a later, unrelated batch of d does not pair it again (nothing of the pair is fresh)
    auto third = r.write(dev(2), kT0 + 3000, {Rig::put("Other/z", 7)});
    CHECK_EQ(r.pair({third}).size(), size_t(0));
}

TEST(rename_pair_a_case_only_rename_pairs) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a"}));
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs", "docs", {"a"}));
    auto got = r.pair({fresh});
    CHECK_EQ(got.size(), size_t(1));
    if (got.size() == 1) CHECK_EQ(got[0].to, std::string("docs"));
}

TEST(rename_pair_a_partial_set_is_no_pair) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a", "b"}));
    auto fresh = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::del("Docs/b"), Rig::put("Papers/a", 1)});
    CHECK_EQ(r.pair({fresh}).size(), size_t(0));
    Rig q;
    q.write(dev(1), kT0, filesIn("Docs", {"a"}));
    auto f2 = q.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::put("Papers/a", 1), Rig::put("Papers/extra", 5)});
    CHECK_EQ(q.pair({f2}).size(), size_t(0));  // N holds a file that was not under O
}

TEST(rename_pair_the_two_minute_edge) {
    for (int64_t late : {kRenamePairWindowMs, kRenamePairWindowMs + 1}) {
        Rig r;
        r.write(dev(1), kT0, filesIn("Docs", {"a", "b"}));
        auto dels = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::del("Docs/b")});
        auto puts = r.write(dev(2), kT0 + 1000 + late, {Rig::put("Papers/a", 1), Rig::put("Papers/b", 2)});
        CHECK_EQ(r.pair({puts}).size(), late == kRenamePairWindowMs ? size_t(1) : size_t(0));
    }
}

TEST(rename_pair_a_stepped_clock_cannot_put_a_put_before_its_delete) {
    // The clock stepped back between the two batches: the put's time is earlier than the delete's, the order is the sequence.
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a"}));
    r.write(dev(2), kT0 + 100000, {Rig::del("Docs/a")});
    auto puts = r.write(dev(2), kT0 + 50000, {Rig::put("Papers/a", 1)});
    CHECK_EQ(r.pair({puts}).size(), size_t(1));
    // A put before the delete in the writer's order is never a pair, whatever the clocks say.
    Rig q;
    q.write(dev(1), kT0, filesIn("Docs", {"a"}));
    auto fresh = q.write(dev(2), kT0 + 1000, {Rig::put("Papers/a", 1), Rig::del("Docs/a")});
    CHECK_EQ(q.pair({fresh}).size(), size_t(0));
}

TEST(rename_pair_an_unequal_recipe_is_no_pair) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a"}));
    auto fresh = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::put("Papers/a", 99)});
    CHECK_EQ(r.pair({fresh}).size(), size_t(0));
}

TEST(rename_pair_empty_files_alone_are_no_pair_and_one_non_empty_file_is_enough) {
    Rig r;
    r.write(dev(1), kT0, {Rig::put("Docs/a", 0, 0), Rig::put("Docs/b", 0, 0)});
    auto fresh = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::del("Docs/b"), Rig::put("Papers/a", 0, 0), Rig::put("Papers/b", 0, 0)});
    CHECK_EQ(r.pair({fresh}).size(), size_t(0));
    Rig q;
    q.write(dev(1), kT0, {Rig::put("Docs/a", 0, 0), Rig::put("Docs/b", 4, 7)});
    auto f2 = q.write(dev(2), kT0 + 1000, {Rig::del("Docs/a"), Rig::del("Docs/b"), Rig::put("Papers/a", 0, 0), Rig::put("Papers/b", 4, 7)});
    CHECK_EQ(q.pair({f2}).size(), size_t(1));
}

TEST(rename_pair_a_folder_with_files_under_it_already_is_no_pair) {
    // a move into an existing folder: N had a drive file before
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a"}));
    r.write(dev(1), kT0 + 10, {Rig::put("Papers/old", 8)});
    auto fresh = r.write(dev(2), kT0 + 1000, rename("Docs", "Papers", {"a"}));
    CHECK_EQ(r.pair({fresh}).size(), size_t(0));
}

TEST(rename_pair_no_pairing_across_computers) {
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a"}));
    auto dels = r.write(dev(2), kT0 + 1000, {Rig::del("Docs/a")});
    auto puts = r.write(dev(3), kT0 + 2000, {Rig::put("Papers/a", 1)});
    CHECK_EQ(r.pair({dels, puts}).size(), size_t(0));
}

TEST(rename_pair_a_delete_and_an_unrelated_put_of_the_same_bytes_elsewhere_in_a_kept_file_set) {
    // copy then delete: the copy's folder pairs only if the delete took every file of O; here b stays
    Rig r;
    r.write(dev(1), kT0, filesIn("Docs", {"a", "b"}));
    auto fresh = r.write(dev(2), kT0 + 1000, {Rig::put("Copy/a", 1), Rig::put("Copy/b", 2), Rig::del("Docs/a")});
    CHECK_EQ(r.pair({fresh}).size(), size_t(0));
}

TEST(rename_pair_a_rename_too_large_for_the_window_falls_back) {
    // 200 batches a second apart: the puts after the first two minutes are outside the window
    Rig r;
    std::vector<std::string> names;
    for (int i = 0; i < 400; ++i) names.push_back("f" + std::to_string(i));
    r.write(dev(1), kT0, filesIn("Docs", names));
    std::vector<std::shared_ptr<const Batch>> fresh;
    std::vector<Rig::Edit> dels;
    for (const std::string &n : names) dels.push_back(Rig::del("Docs/" + n));
    fresh.push_back(r.write(dev(2), kT0 + 1000, dels));
    for (int i = 0; i < 200; ++i) {
        std::vector<Rig::Edit> puts;
        for (int j = 0; j < 2; ++j) puts.push_back(Rig::put("Papers/" + names[size_t(i * 2 + j)], uint8_t(i * 2 + j + 1)));
        fresh.push_back(r.write(dev(2), kT0 + 2000 + int64_t(i) * 1000, puts));
    }
    CHECK_EQ(r.pair(fresh).size(), size_t(0));
}

TEST(folderpolicy_withRuleMoved_adds_the_new_folder_and_drops_the_old_one) {
    FolderPolicy p = FolderPolicy::chooseFolders({"Docs", "Docs/Sub", "Pics"});
    FolderPolicy q = p.withRuleMoved("Docs", "Papers");
    CHECK(q.byFolder.count("Papers") && q.byFolder.at("Papers") == FolderRule::Keep);
    CHECK(!q.byFolder.count("Docs"));
    CHECK(q.byFolder.count("Papers/Sub") && !q.byFolder.count("Docs/Sub") && q.byFolder.count("Pics"));  // the rules below move too; the others stay
    FolderPolicy c = p.withRuleMoved("Docs", "Papers", true);
    CHECK(c.byFolder.count("Docs") && c.byFolder.count("Papers") && c.byFolder.count("Docs/Sub") && c.byFolder.count("Papers/Sub"));
    // no rule at the old folder, or one already at or above the new one: nothing changes
    CHECK(p.withRuleMoved("Nope", "Papers") == p);
    CHECK(p.withRuleMoved("Docs", "Pics/Inner") == p);
    CHECK(p.withRuleMoved("Docs", "Docs") == p);
}

TEST(folderpolicy_hasRuleAtOrAbove_cuts_at_a_slash) {
    FolderPolicy p = FolderPolicy::chooseFolders({"Docs", "Photos/2026"});
    CHECK(p.hasRuleAtOrAbove("Docs"));
    CHECK(p.hasRuleAtOrAbove("Docs/Sub/Deep"));
    CHECK(p.hasRuleAtOrAbove("Photos/2026"));
    CHECK(!p.hasRuleAtOrAbove("Photos"));
    CHECK(!p.hasRuleAtOrAbove("Docs2"));
    CHECK(!FolderPolicy::keepEverything().hasRuleAtOrAbove("Docs"));
}

TEST(folderpolicy_a_rule_shared_by_the_old_and_new_folder_does_not_block_the_move) {
    FolderPolicy p;
    p.byFolder["Work"] = FolderRule::Off;
    p.byFolder["Work/Docs"] = FolderRule::Keep;
    const FolderPolicy q = p.withRuleMoved("Work/Docs", "Work/Docs2");
    CHECK(!q.byFolder.count("Work/Docs") && q.byFolder.at("Work/Docs2") == FolderRule::Keep && q.byFolder.at("Work") == FolderRule::Off);
    // a rule only the new place has still wins
    FolderPolicy r = p;
    r.byFolder["Other"] = FolderRule::Off;
    CHECK(r.withRuleMoved("Work/Docs", "Other/Docs") == r);
}

TEST(folderpolicy_withRenameFollowed_writes_off_for_a_folder_off_by_an_ancestor_arriving_kept) {
    FolderPolicy p = FolderPolicy::keepEverything();
    p.byFolder["Archive"] = FolderRule::Off;
    const FolderPolicy q = p.withRenameFollowed("Archive/Old", "Docs/Old");
    CHECK(q.byFolder.size() == 2 && q.byFolder.at("Docs/Old") == FolderRule::Off);
    CHECK(p.withRenameFollowed("Archive/Old", "Archive/Older") == p);  // the same rule on both sides: nothing to write
}
