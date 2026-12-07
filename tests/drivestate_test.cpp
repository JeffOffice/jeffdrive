#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <random>
#include "check.h"
#include "drivestate.h"
#include "memstore.h"

#include <atomic>

using namespace jd;

extern std::atomic<size_t> gLiveBytes, gPeakBytes;  // counted in pack_test.cpp

namespace {

constexpr int64_t kT0 = 1700000000000LL;  // 2023-11-14 22:13:20 UTC
constexpr int64_t kHour = 3600LL * 1000;

DeviceId dev(uint8_t n) {
    DeviceId d{};
    d[0] = n;
    return d;
}

Recipe recipe(uint8_t content) {
    Recipe r;
    Fingerprint f{};
    f.fill(content);
    r.pieces.push_back({f, 100u + content});
    r.size = 100u + content;
    return r;
}

VersionId vid(uint8_t d, uint64_t seq, uint32_t idx = 0) {
    VersionId v;
    v.device = dev(d);
    v.sequence = seq;
    v.index = idx;
    return v;
}

Change put(const std::string &path, uint8_t content, VersionId base = {}) {
    Change c;
    c.kind = Change::Put;
    c.path = path;
    c.base = base;
    c.recipe = recipe(content);
    c.mtimeMs = kT0 + content;
    c.executable = content % 5 == 0;
    return c;
}
Change del(const std::string &path, VersionId base = {}) {
    Change c;
    c.kind = Change::Delete;
    c.path = path;
    c.base = base;
    return c;
}
Change folder(const std::string &path) {
    Change c;
    c.kind = Change::Folder;
    c.path = path;
    return c;
}

Batch batch(uint8_t d, uint64_t seq, uint64_t lamport, int64_t time, std::vector<Change> changes,
            const char *name = nullptr) {
    Batch b;
    b.device = dev(d);
    b.deviceName = name ? name : std::string(1, char('A' + d - 1));
    b.sequence = seq;
    b.lamport = lamport;
    b.timeMs = time;
    b.changes = std::move(changes);
    return b;
}

State build(const std::vector<Batch> &bs) {
    DriveState s;
    for (const Batch &b : bs) s.addBatch(b);
    return s.state();
}

const FileEntry *file(const State &s, const std::string &path) {
    auto it = s.files.find(path);
    return it == s.files.end() ? nullptr : &it->second;
}
bool hasContent(const FileEntry *e, uint8_t content) { return e && e->size == 100u + content; }
size_t copies(const State &s) {
    size_t n = 0;
    for (auto &kv : s.files) n += kv.second.conflictCopy;
    return n;
}

}  // namespace

TEST(state_edit_then_edit_on_one_device) {
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                     batch(1, 2, 2, kT0 + 1, {put("f.txt", 2, vid(1, 1))})});
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "f.txt"), 2));
    CHECK(file(s, "f.txt")->version == vid(1, 2));
    CHECK(!file(s, "f.txt")->conflictCopy);
}

TEST(state_edit_seen_by_the_other_device_is_no_conflict) {
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                     batch(2, 1, 2, kT0 + 1, {put("f.txt", 2, vid(1, 1))}),
                     batch(1, 2, 3, kT0 + 2, {put("f.txt", 3, vid(2, 1))})});
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "f.txt"), 3));
}

TEST(state_two_edits_from_one_base_make_a_conflict_copy) {
    // A's clock is earlier, so A keeps the name; B's version is beside it.
    State s = build({batch(1, 1, 1, kT0, {put("dir/f.txt", 1)}),
                     batch(1, 2, 2, kT0 + 1, {put("dir/f.txt", 2, vid(1, 1))}),
                     batch(2, 1, 5, kT0 + 2 * kHour, {put("dir/f.txt", 3, vid(1, 1))}, "Kitchen PC")});
    CHECK_EQ(s.files.size(), size_t(2));
    CHECK(hasContent(file(s, "dir/f.txt"), 2));
    const FileEntry *c = file(s, "dir/f (changed on Kitchen PC, 2023-11-15).txt");
    CHECK(c != nullptr);
    if (c) {
        CHECK(c->conflictCopy);
        CHECK_EQ(c->conflictOf, "dir/f.txt");
        CHECK(c->version == vid(2, 1));
        CHECK(hasContent(c, 3));
    }
    CHECK(s.folders.count("dir") == 1);
    // the other way round: B's clock is earlier, so B keeps the name
    s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}),
               batch(1, 2, 9, kT0, {put("f.txt", 2, vid(1, 1))}),
               batch(2, 1, 4, kT0, {put("f.txt", 3, vid(1, 1))})});
    CHECK(hasContent(file(s, "f.txt"), 3));
    CHECK(hasContent(file(s, "f (changed on A, 2023-11-14).txt"), 2));
    // the same clock: the lower device id keeps the name
    s = build({batch(2, 1, 4, kT0, {put("f.txt", 3)}), batch(1, 1, 4, kT0, {put("f.txt", 2)})});
    CHECK(hasContent(file(s, "f.txt"), 2));
    CHECK(file(s, "f (changed on B, 2023-11-14).txt") != nullptr);
}

TEST(state_three_way_conflict) {
    State s = build({batch(1, 1, 3, kT0, {put("f", 1)}), batch(2, 1, 1, kT0, {put("f", 2)}),
                     batch(3, 1, 2, kT0, {put("f", 3)})});
    CHECK_EQ(s.files.size(), size_t(3));
    CHECK(hasContent(file(s, "f"), 2));  // the earliest clock
    CHECK(hasContent(file(s, "f (changed on C, 2023-11-14)"), 3));
    CHECK(hasContent(file(s, "f (changed on A, 2023-11-14)"), 1));
    CHECK_EQ(copies(s), size_t(2));
}

TEST(state_identical_edits_are_one) {
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                     batch(1, 2, 2, kT0, {put("f.txt", 7, vid(1, 1))}),
                     batch(2, 1, 3, kT0, {put("f.txt", 7, vid(1, 1))})});
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(file(s, "f.txt")->version == vid(1, 2));  // the earliest of the twins
}

TEST(state_a_delete_never_beats_an_edit) {
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}), batch(1, 2, 2, kT0, {del("f.txt", vid(1, 1))}),
                     batch(2, 1, 2, kT0, {put("f.txt", 5, vid(1, 1))})});
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "f.txt"), 5));
    CHECK_EQ(copies(s), size_t(0));
    // delete and edit by the same pair, in the other clock order
    s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}), batch(1, 2, 9, kT0, {del("f.txt", vid(1, 1))}),
               batch(2, 1, 2, kT0, {put("f.txt", 5, vid(1, 1))})});
    CHECK(hasContent(file(s, "f.txt"), 5));
    CHECK_EQ(s.files.size(), size_t(1));
}

TEST(state_both_delete) {
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}), batch(1, 2, 2, kT0, {del("f.txt", vid(1, 1))}),
                     batch(2, 1, 2, kT0, {del("f.txt", vid(1, 1))})});
    CHECK(s.files.empty());
}

TEST(state_delete_then_put_again_by_another_device) {
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}), batch(1, 2, 2, kT0, {del("f.txt", vid(1, 1))}),
                     batch(2, 1, 3, kT0, {put("f.txt", 2, vid(1, 2))})});
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "f.txt"), 2));
}

TEST(state_keeping_a_conflict_copy_settles_it_and_the_main_path_moves_on) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(2, 1, 3, kT0, {put("f.txt", 3, vid(1, 1))})};
    State s = build(bs);
    const std::string copy = "f (changed on B, 2023-11-14).txt";
    CHECK(hasContent(file(s, "f.txt"), 2));
    CHECK(file(s, copy) && file(s, copy)->conflictCopy);
    // C keeps the copy: a put at the copy's name whose base is the copy's version
    bs.push_back(batch(3, 1, 4, kT0, {put(copy, 3, file(s, copy)->version)}));
    s = build(bs);
    CHECK_EQ(copies(s), size_t(0));
    CHECK(hasContent(file(s, copy), 3));  // an ordinary file now
    CHECK(hasContent(file(s, "f.txt"), 2));
    // A edits f.txt from the winner: the main path moves on, the kept copy stays
    bs.push_back(batch(1, 3, 5, kT0, {put("f.txt", 4, vid(1, 2))}));
    s = build(bs);
    CHECK_EQ(s.files.size(), size_t(2));
    CHECK(hasContent(file(s, "f.txt"), 4));
    CHECK(hasContent(file(s, copy), 3));
    CHECK_EQ(copies(s), size_t(0));
}

TEST(state_deleting_a_conflict_copy_settles_it) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(2, 1, 3, kT0, {put("f.txt", 3, vid(1, 1))})};
    bs.push_back(batch(1, 3, 4, kT0, {del("f (changed on B, 2023-11-14).txt", vid(2, 1))}));
    State s = build(bs);
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "f.txt"), 2));
}

TEST(state_editing_the_winner_alone_leaves_the_other_head) {
    // Without settling the copy first, the other head still stands, and its
    // earlier clock takes the name from the newer edit. Known, see the report.
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}), batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                     batch(2, 1, 3, kT0, {put("f.txt", 3, vid(1, 1))}),
                     batch(1, 3, 6, kT0, {put("f.txt", 4, vid(1, 2))})});
    CHECK(hasContent(file(s, "f.txt"), 3));
    CHECK(hasContent(file(s, "f (changed on A, 2023-11-14).txt"), 4));
}

TEST(state_conflict_name_collisions) {
    // a real file already has the conflict name
    State s = build({batch(1, 1, 1, kT0, {put("f.txt", 1)}), batch(2, 1, 2, kT0, {put("f.txt", 2)}),
                     batch(3, 1, 1, kT0, {put("f (changed on B, 2023-11-14).txt", 9)})});
    CHECK(hasContent(file(s, "f (changed on B, 2023-11-14).txt"), 9));
    CHECK(hasContent(file(s, "f (changed on B, 2023-11-14) 2.txt"), 2));
    CHECK_EQ(copies(s), size_t(1));
    // two copies with the same device name and day
    s = build({batch(1, 1, 1, kT0, {put("g", 1)}), batch(2, 1, 2, kT0, {put("g", 2)}, "Same"),
               batch(3, 1, 3, kT0, {put("g", 3)}, "Same"), batch(4, 1, 4, kT0, {put("g", 4)}, "Same")});
    CHECK(hasContent(file(s, "g"), 1));
    CHECK(hasContent(file(s, "g (changed on Same, 2023-11-14)"), 2));
    CHECK(hasContent(file(s, "g (changed on Same, 2023-11-14) 2"), 3));
    CHECK(hasContent(file(s, "g (changed on Same, 2023-11-14) 3"), 4));
    // a name without an extension, a hidden file, and a device name with a slash
    s = build({batch(1, 1, 1, kT0, {put(".rc", 1)}), batch(2, 1, 2, kT0, {put(".rc", 2)}, "a/b")});
    CHECK(file(s, ".rc (changed on a_b, 2023-11-14)") != nullptr);
    s = build({batch(1, 1, 1, 0, {put("x.tar.gz", 1)}), batch(2, 1, 2, -1, {put("x.tar.gz", 2)})});
    CHECK(file(s, "x.tar (changed on B, 1969-12-31).gz") != nullptr);
}

TEST(state_rename_is_a_delete_and_a_put) {
    State s = build({batch(1, 1, 1, kT0, {put("old.txt", 1)}),
                     batch(1, 2, 2, kT0, {del("old.txt", vid(1, 1)), put("new/name.txt", 1)})});
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "new/name.txt"), 1));
    CHECK(s.folders.count("new") == 1);
}

TEST(state_folders_empty_and_implied) {
    State s = build({batch(1, 1, 1, kT0, {folder("empty/inner"), put("a/b/c.txt", 1)})});
    CHECK(s.folders.count("empty/inner") == 1);
    CHECK(s.folders.count("a") == 1);
    CHECK(s.folders.count("a/b") == 1);
    CHECK(s.folders.count("empty") == 1);  // a folder record implies its parents
    CHECK_EQ(s.folders.size(), size_t(4));
    // deleting the folder path removes only the explicit record; the file keeps its folders
    s = build({batch(1, 1, 1, kT0, {folder("empty/inner"), folder("a/b"), put("a/b/c.txt", 1)}),
               batch(1, 2, 2, kT0, {del("empty/inner"), del("a/b")})});
    CHECK(s.folders.count("empty/inner") == 0);
    CHECK(s.folders.count("a/b") == 1);
    CHECK(file(s, "a/b/c.txt") != nullptr);
    // a later folder change brings the record back; the latest one wins
    s = build({batch(1, 1, 1, kT0, {folder("x")}), batch(1, 2, 2, kT0, {del("x")}),
               batch(2, 1, 3, kT0, {folder("x")})});
    CHECK(s.folders.count("x") == 1);
    s = build({batch(1, 1, 1, kT0, {folder("x")}), batch(2, 1, 3, kT0, {del("x")})});
    CHECK(s.folders.count("x") == 0);
    // a file's folders disappear with the file
    s = build({batch(1, 1, 1, kT0, {put("p/q.txt", 1)}), batch(1, 2, 2, kT0, {del("p/q.txt", vid(1, 1))})});
    CHECK(s.folders.empty());
}

TEST(state_a_folder_record_implies_its_parents) {
    State s = build({batch(1, 1, 1, kT0, {folder("a/b/c")})});
    CHECK(s.folders.count("a") == 1);
    CHECK(s.folders.count("a/b") == 1);
    CHECK(s.folders.count("a/b/c") == 1);
    CHECK_EQ(s.folders.size(), size_t(3));
    // the parents stay only as long as some record or file needs them
    s = build({batch(1, 1, 1, kT0, {folder("a/b/c")}), batch(1, 2, 2, kT0, {del("a/b/c")})});
    CHECK(s.folders.empty());
}

namespace {
// Every order the batches can be read in gives the same state.
void checkEveryOrder(std::vector<Batch> bs, const std::function<void(const State &)> &check) {
    std::vector<size_t> idx(bs.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    do {
        std::vector<Batch> v;
        for (size_t i : idx) v.push_back(bs[i]);
        check(build(v));
    } while (std::next_permutation(idx.begin(), idx.end()));
}

// Every order, one batch at a time with state() after each: the last state equals a one-shot build of that order, every
// prefix state equals a fresh build of that prefix, and adding every batch a second time changes nothing. `check` sees
// the last state of each order.
void checkEveryOrderStepwise(std::vector<Batch> bs, const std::function<void(const State &)> &check) {
    std::vector<size_t> idx(bs.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    do {
        std::vector<Batch> v;
        DriveState step;
        State last;
        for (size_t i : idx) {
            v.push_back(bs[i]);
            CHECK(step.addBatch(bs[i]));
            last = step.state();
            CHECK(last == build(v));
        }
        for (size_t i : idx) CHECK(!step.addBatch(bs[i]));
        CHECK(step.state() == last);
        check(last);
    } while (std::next_permutation(idx.begin(), idx.end()));
}
}  // namespace

namespace {
// The example of the rule: A removes folder d3 and saves a file d3, while B
// adds d3/y. Batches 1 and 2 are A's, batch 3 is B's.
std::vector<Batch> swapExample() {
    return {batch(1, 1, 1, kT0, {put("d3/x", 1)}),
            batch(1, 2, 2, kT0, {del("d3/x", vid(1, 1)), put("d3", 7)}),
            batch(2, 1, 3, kT0 + 2 * kHour, {put("d3/y", 4)}, "B")};
}
const char *kShadowCopy = "d3 (changed on A, 2023-11-14)";
}  // namespace

TEST(state_a_file_with_files_under_its_name_moves_aside_as_a_copy) {
    checkEveryOrder(swapExample(), [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK(hasContent(file(s, "d3/y"), 4));
        const FileEntry *c = file(s, kShadowCopy);
        CHECK(c != nullptr);
        if (c) {
            CHECK(c->conflictCopy);
            CHECK_EQ(c->conflictOf, "d3");
            CHECK(c->version == vid(1, 2, 1));
            CHECK(hasContent(c, 7));
        }
        CHECK(file(s, "d3") == nullptr);
        CHECK(s.folders.count("d3") == 1);
    });
}

TEST(state_shadowing_works_at_every_level) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("a", 1)}), batch(2, 1, 2, kT0, {put("a/b", 2)}, "B"),
                             batch(3, 1, 3, kT0, {put("a/b/c.txt", 3)}, "C")};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(3));
        CHECK(hasContent(file(s, "a/b/c.txt"), 3));
        CHECK(hasContent(file(s, "a (changed on A, 2023-11-14)"), 1));
        CHECK(hasContent(file(s, "a/b (changed on B, 2023-11-14)"), 2));
        CHECK(s.folders.count("a") == 1 && s.folders.count("a/b") == 1);
    });
}

TEST(state_an_empty_folder_record_does_not_shadow_a_file) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}), batch(2, 1, 2, kT0, {folder("f")}),
                             batch(2, 2, 3, kT0, {folder("f/g/h")})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f"), 1) && !file(s, "f")->conflictCopy);
        CHECK(s.folders.empty());  // the records are ignored while the file is there
    });
}

TEST(state_a_shadowed_file_comes_back_when_what_is_under_it_goes) {
    std::vector<Batch> bs = swapExample();
    bs.push_back(batch(2, 2, 4, kT0 + 3 * kHour, {del("d3/y", vid(2, 1))}, "B"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "d3"), 7) && !file(s, "d3")->conflictCopy);
        CHECK(s.folders.empty());
    });
}

TEST(state_settling_a_shadow_copy_by_edit_delete_or_rename) {
    const VersionId copyVer = vid(1, 2, 1);
    {  // an edit keeps the copy at its name; the file at d3 is superseded for good
        std::vector<Batch> bs = swapExample();
        bs.push_back(batch(2, 2, 4, kT0, {put(kShadowCopy, 9, copyVer)}, "B"));
        checkEveryOrder(bs, [&](const State &s) {
            CHECK_EQ(s.files.size(), size_t(2));
            CHECK(hasContent(file(s, kShadowCopy), 9) && !file(s, kShadowCopy)->conflictCopy);
            CHECK(hasContent(file(s, "d3/y"), 4));
            CHECK(file(s, "d3") == nullptr);
        });
        // and when d3/y goes away later, d3 does not come back
        bs.push_back(batch(2, 3, 5, kT0, {del("d3/y", vid(2, 1))}, "B"));
        State s = build(bs);
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(file(s, "d3") == nullptr && file(s, kShadowCopy) != nullptr);
    }
    {  // a delete of the copy
        std::vector<Batch> bs = swapExample();
        bs.push_back(batch(2, 2, 4, kT0, {del(kShadowCopy, copyVer)}, "B"));
        bs.push_back(batch(2, 3, 5, kT0, {del("d3/y", vid(2, 1))}, "B"));
        checkEveryOrder(bs, [](const State &s) { CHECK(s.files.empty() && s.folders.empty()); });
    }
    {  // a rename is a delete of the copy and a put elsewhere
        std::vector<Batch> bs = swapExample();
        bs.push_back(batch(2, 2, 4, kT0, {del(kShadowCopy, copyVer), put("moved", 7, copyVer)}, "B"));
        checkEveryOrder(bs, [](const State &s) {
            CHECK_EQ(s.files.size(), size_t(2));
            CHECK(hasContent(file(s, "moved"), 7));
            CHECK(file(s, "d3") == nullptr && file(s, kShadowCopy) == nullptr);
        });
    }
}

TEST(state_a_shadowed_file_that_had_a_conflict_copy_and_names_that_are_taken) {
    // Two heads at d3 (A and C) and B's d3/y: both versions leave the name, as
    // copies with their own device names. A file already at A's copy name makes
    // the shadow copy take " 2".
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("d3", 7)}), batch(3, 1, 2, kT0, {put("d3", 8)}, "C"),
                             batch(2, 1, 3, kT0, {put("d3/y", 4)}, "B"),
                             batch(4, 1, 4, kT0, {put(kShadowCopy, 5)}, "D")};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(4));
        CHECK(file(s, "d3") == nullptr);
        CHECK(hasContent(file(s, kShadowCopy), 5));
        CHECK(hasContent(file(s, "d3 (changed on A, 2023-11-14) 2"), 7));
        CHECK(hasContent(file(s, "d3 (changed on C, 2023-11-14)"), 8));
        CHECK(hasContent(file(s, "d3/y"), 4));
    });
}

TEST(state_twins_then_one_edited_leave_no_copy) {
    // A and B make the same edit from one base; A keeps the name. A then
    // edits again. B's twin is content the path already had and moved on from.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 7, vid(1, 1))}),
                             batch(2, 1, 3, kT0, {put("f.txt", 7, vid(1, 1))}),
                             batch(1, 3, 4, kT0, {put("f.txt", 8, vid(1, 2))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 8));
    });
    // before the edit the twins are still one file
    checkEveryOrder({bs[0], bs[1], bs[2]}, [](const State &s) { CHECK_EQ(s.files.size(), size_t(1)); });
}

TEST(state_a_head_equal_to_an_older_superseded_version_is_dropped) {
    // B writes content 1 from nothing, but the path had content 1 once and moved on.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(2, 1, 3, kT0, {put("f.txt", 1)})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 2));
    });
    // different content at the same path is still a conflict
    bs[2] = batch(2, 1, 3, kT0, {put("f.txt", 3)});
    checkEveryOrder(bs, [](const State &s) { CHECK_EQ(copies(s), size_t(1)); });
}

TEST(state_going_back_to_older_content_is_an_edit_not_a_twin) {
    // A's own revert has the older content in its history; it must keep the path.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {put("f.txt", 1, vid(1, 2))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 1));
    });
}

TEST(state_twins_then_one_deleted_keep_the_other) {
    // Dropping every head would lose the file; a delete never beats an edit.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 7, vid(1, 1))}),
                             batch(2, 1, 3, kT0, {put("f.txt", 7, vid(1, 1))}),
                             batch(1, 3, 4, kT0, {del("f.txt", vid(1, 2))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 7));
    });
}

// ---- a twin made by a computer that lost its records (same bytes, no base) ----
// B is the first version (content 1). V (content 7, base B) is C's, and T (content 7, no base) is what C's
// new identity published when it scanned the folder again. P is made later from V.
namespace {
std::vector<Batch> twinBatches() {
    return {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
            batch(3, 1, 2, kT0, {put("f.txt", 7, vid(1, 1))}, "C"),
            batch(4, 1, 3, kT0, {put("f.txt", 7)}, "C again")};
}
}  // namespace

TEST(state_a_twin_without_a_base_does_not_outrank_an_edit_made_from_what_it_twins) {
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(2, 1, 5, kT0, {put("f.txt", 9, vid(3, 1))}, "B"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK_EQ(copies(s), size_t(0));
        CHECK(hasContent(file(s, "f.txt"), 9));
    });
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    CHECK_EQ(ds.history("f.txt").size(), size_t(4));  // the twin is kept in the history
}

TEST(state_a_stale_copy_can_still_bring_back_a_deleted_file_known_limit) {
    // KNOWN LIMIT (docs/design.md): with a delete head at the path the stale-copy rule is off, because a restore of
    // a deleted file looks the same (a put with no base and the deleted bytes). So a computer that lost its records
    // and published the old bytes again brings the deleted file back. A future fix must change this test on purpose.
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(2, 1, 5, kT0, {del("f.txt", vid(3, 1))}, "B"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 7));
    });
}

TEST(state_going_back_to_content_that_a_twin_shares_still_keeps_the_restore) {
    // 1; 2 on 1; 1 again on 2: the restore has the bytes of a superseded version but sits on top of its successor.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {put("f.txt", 1, vid(1, 2))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 1));
    });
    // and with a twin without a base beside the first version, the restore is still the file
    bs.push_back(batch(4, 1, 1, kT0, {put("f.txt", 1)}, "C again"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 1));
        CHECK(file(s, "f.txt")->version == vid(1, 3));
    });
}

TEST(state_a_twin_that_was_edited_keeps_its_line_as_a_conflict) {
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(2, 1, 5, kT0, {put("f.txt", 9, vid(3, 1))}, "B"));
    bs.push_back(batch(4, 2, 6, kT0, {put("f.txt", 12, vid(4, 1))}, "C again"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 9));
    });
}

TEST(state_three_twins_and_an_edit_leave_only_the_edit) {
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(5, 1, 4, kT0, {put("f.txt", 7)}, "C third"));
    bs.push_back(batch(2, 1, 6, kT0, {put("f.txt", 9, vid(3, 1))}, "B"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 9));
    });
}

TEST(state_an_edit_made_from_the_twin_and_the_original_are_both_kept) {
    // The original has a base, so it is an edit, not a stale copy, and the base graph cannot tell it from seed 15903
    // (see the test above): nothing is lost; the earlier of the two keeps the name, the other is a conflict copy.
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(2, 1, 5, kT0, {put("f.txt", 9, vid(4, 1))}, "B"));
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 7));
    });
}

TEST(state_twin_rule_gives_one_state_in_every_arrival_order) {
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(5, 1, 4, kT0, {put("f.txt", 7)}, "C third"));
    bs.push_back(batch(2, 1, 6, kT0, {put("f.txt", 9, vid(3, 1))}, "B"));
    bs.push_back(batch(4, 2, 7, kT0, {put("f.txt", 12, vid(4, 1))}, "C again"));
    const State first = build(bs);
    CHECK_EQ(first.files.size(), size_t(2));
    std::vector<size_t> idx(bs.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    size_t orders = 0;
    do {
        std::vector<Batch> v;
        for (size_t i : idx) v.push_back(bs[i]);
        CHECK(build(v) == first);
        ++orders;
    } while (std::next_permutation(idx.begin(), idx.end()));
    CHECK_EQ(orders, size_t(720));
}

TEST(state_twin_rule_is_cheap_on_a_path_with_20000_versions) {
    // A chain of 10,000 edits, then 10,000 more heads: some twins of the first version with no base (dropped
    // at once), some restores of it on top of the chain (kept).
    auto chg = [](uint32_t content, VersionId base) {
        Change c;
        c.kind = Change::Put;
        c.path = "f.txt";
        c.base = base;
        Fingerprint f{};
        for (int k = 0; k < 4; ++k) f[size_t(k)] = uint8_t(content >> (8 * k));
        c.recipe.pieces.push_back({f, 100});
        c.recipe.size = 100;
        c.mtimeMs = kT0;
        return c;
    };
    const int chain = 10000;
    DriveState ds;
    for (int i = 1; i <= chain; ++i) ds.addBatch(batch(1, uint64_t(i), uint64_t(i), kT0, {chg(uint32_t(i), i == 1 ? VersionId() : vid(1, uint64_t(i - 1)))}));
    for (int i = 1; i <= chain; ++i) {
        // twin of content 1 without a base on even i, restore of content 1 on chain version i on odd i
        VersionId base = i % 2 ? vid(1, uint64_t(1 + (i % 4000)) ) : VersionId();
        ds.addBatch(batch(2, uint64_t(i), uint64_t(chain + i), kT0, {chg(1, base)}));
    }
    auto t0 = std::chrono::steady_clock::now();
    State s = ds.state();
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ds.versionCount() == 20000);
    CHECK(!s.files.empty());
    CHECK(secs < 5.0);
}

TEST(state_a_version_whose_base_has_not_arrived) {
    Batch a1 = batch(1, 1, 1, kT0, {put("f.txt", 1)});
    Batch a2 = batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))});
    Batch b1 = batch(2, 1, 3, kT0, {put("f.txt", 3, vid(1, 2))});
    DriveState s;
    s.addBatch(b1);  // its base, A's second batch, is not here yet
    State early = s.state();
    CHECK_EQ(early.files.size(), size_t(1));
    CHECK(hasContent(file(early, "f.txt"), 3));
    s.addBatch(a1);
    s.addBatch(a2);
    State late = s.state();
    CHECK(late == build({a1, a2, b1}));
    CHECK_EQ(late.files.size(), size_t(1));
    CHECK(hasContent(file(late, "f.txt"), 3));
    CHECK(s.addBatch(a2) == false);  // a repeat is ignored
    CHECK(s.state() == late);
    CHECK_EQ(s.batchCount(), size_t(3));
}

TEST(state_a_crafted_loop_of_bases_does_not_lose_the_file) {
    State s = build({batch(1, 1, 1, kT0, {put("f", 1, vid(2, 1))}), batch(2, 1, 1, kT0, {put("f", 2, vid(1, 1))})});
    CHECK(file(s, "f") != nullptr);
    // a base naming itself, or a later version, counts for nothing
    s = build({batch(1, 1, 1, kT0, {put("f", 1, vid(1, 1)), put("f", 2, vid(1, 1, 5))})});
    CHECK(file(s, "f") != nullptr);
    CHECK_EQ(s.files.size(), size_t(2));
}

TEST(state_history_of_a_path) {
    DriveState s;
    s.addBatch(batch(2, 1, 4, kT0 + 5, {put("f", 3, vid(1, 1))}, "Kitchen PC"));
    s.addBatch(batch(1, 1, 1, kT0, {put("f", 1), put("other", 9)}, "Laptop"));
    s.addBatch(batch(1, 2, 5, kT0 + 9, {del("f", vid(1, 1))}, "Laptop"));
    auto h = s.history("f");
    CHECK_EQ(h.size(), size_t(3));
    if (h.size() == 3) {
        CHECK(h[0].version == vid(1, 1));
        CHECK_EQ(h[0].deviceName, "Laptop");
        CHECK_EQ(h[0].timeMs, kT0);
        CHECK(h[0].kind == Change::Put);
        CHECK_EQ(h[0].recipe.size, uint64_t(101));
        CHECK(h[1].version == vid(2, 1));
        CHECK_EQ(h[1].deviceName, "Kitchen PC");
        CHECK(h[2].kind == Change::Delete);
    }
    CHECK(s.history("nothing").empty());
}

TEST(state_as_of_a_time) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}), batch(1, 2, 2, kT0 + 10, {put("f", 2, vid(1, 1))}),
                             batch(2, 1, 3, kT0 + 20, {put("f", 3, vid(1, 1)), folder("d")}),
                             batch(1, 3, 4, kT0 + 30, {del("f", vid(1, 2))})};
    DriveState s;
    for (auto &b : bs) s.addBatch(b);
    CHECK(s.stateAsOf(kT0 - 1).files.empty());
    CHECK(hasContent(file(s.stateAsOf(kT0 + 5), "f"), 1));
    CHECK(hasContent(file(s.stateAsOf(kT0 + 10), "f"), 2));
    State at20 = s.stateAsOf(kT0 + 20);
    CHECK_EQ(at20.files.size(), size_t(2));
    CHECK(at20.folders.count("d") == 1);
    CHECK(at20 == build({bs[0], bs[1], bs[2]}));
    State now = s.stateAsOf(kT0 + 1000);
    CHECK(now == s.state());
    CHECK(hasContent(file(now, "f"), 3));  // the delete does not beat B's edit
}

// ---- the key property: the same batches always give the same state ----

TEST(state_two_computers_starting_with_the_same_file_then_one_edits_leave_no_copy) {
    // Both have the file and neither has a base: the same edit made twice.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(2, 1, 2, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 3, kT0, {put("f.txt", 2, vid(1, 1))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 2));
    });
    checkEveryOrder({bs[0], bs[1]}, [](const State &s) { CHECK_EQ(s.files.size(), size_t(1)); });
}

TEST(state_a_head_with_old_content_and_another_base_is_a_conflict_copy) {
    // B's put equals the first version's content but is based on the second: a
    // different edit that happens to match old content, so the user sees it.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {put("f.txt", 3, vid(1, 2))}),
                             batch(2, 1, 4, kT0, {put("f.txt", 1, vid(1, 2))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 3));
    });
}

TEST(state_a_concurrent_edit_equal_to_old_content_does_not_come_back_as_the_name) {
    // seed 15903: 1; 2; delete; 3; C edits 3 to 4; E writes 1 on 3; B edits C's 4 to 2.
    // E's edit is a visible conflict copy. B, whose user changes the original
    // path, keeps the copy first in the same batch; the name then holds B's edit.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {del("f.txt", vid(1, 2))}),
                             batch(1, 4, 4, kT0, {put("f.txt", 3)}),
                             batch(3, 1, 5, kT0, {put("f.txt", 4, vid(1, 4))}),
                             batch(4, 1, 6, kT0, {put("f.txt", 1, vid(1, 4))})};
    checkEveryOrder(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK(hasContent(file(s, "f.txt"), 4));
        CHECK_EQ(copies(s), size_t(1));
    });
    std::string copyName;
    {
        State s = build(bs);
        for (auto &kv : s.files)
            if (kv.second.conflictCopy) copyName = kv.first;
    }
    bs.push_back(batch(2, 1, 7, kT0, {put(copyName, 1, vid(4, 1)), put("f.txt", 2, vid(3, 1))}));
    checkEveryOrder(bs, [&](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(0));
        CHECK(hasContent(file(s, "f.txt"), 2));
        CHECK(hasContent(file(s, copyName), 1));
    });
}

namespace {

struct Simulation {
    std::vector<std::vector<Batch>> log;  // by device, in sequence order
    std::vector<Batch> all() const {
        std::vector<Batch> v;
        for (auto &l : log) v.insert(v.end(), l.begin(), l.end());
        return v;
    }
};

Simulation simulate(uint64_t seed, int devices, int steps, int pathCount) {
    std::mt19937_64 g(seed);
    jdtest::MemStore store;
    std::vector<DriveState> views{size_t(devices)};
    std::vector<JournalWriter> writers;
    for (int d = 0; d < devices; ++d)
        writers.emplace_back(store, dev(uint8_t(d + 1)), std::string("Computer ") + char('A' + d));
    Simulation sim;
    sim.log.resize(size_t(devices));
    std::vector<std::vector<size_t>> delivered(size_t(devices), std::vector<size_t>(size_t(devices), 0));
    std::vector<std::string> pool;
    for (int i = 0; i < pathCount; ++i) {
        std::string dir = "d" + std::to_string(i % 7) + "/";
        pool.push_back(i % 3 == 0 ? "f" + std::to_string(i) : dir + "f" + std::to_string(i) + (i % 2 ? ".txt" : ""));
        // paths under another path's name, so some files get shadowed
        if (i % 10 == 4) pool.push_back("f" + std::to_string(i - i % 3) + "/in");
        if (i % 10 == 6) pool.push_back(dir + "f" + std::to_string(i - 1) + ".txt/in/deep");
    }
    int64_t clock = kT0;
    for (int step = 0; step < steps; ++step) {
        size_t d = size_t(g() % uint64_t(devices));
        clock += int64_t(g() % 90000);
        if (g() % 100 < 35) {  // a sync: read some of another device's batches
            size_t o = size_t(g() % uint64_t(devices));
            if (o == d) continue;
            size_t upto = std::min(sim.log[o].size(), delivered[d][o] + 1 + size_t(g() % 4));
            for (; delivered[d][o] < upto; ++delivered[d][o]) {
                const Batch &b = sim.log[o][delivered[d][o]];
                views[d].addBatch(b);
                writers[d].observe(b.lamport);
            }
            continue;
        }
        State st = views[d].state();
        std::vector<Change> changes;
        for (int n = 1 + int(g() % 3); n > 0; --n) {
            std::string path = pool[g() % pool.size()];
            if (g() % 100 < 12 && !st.files.empty()) {  // act on a file the state shows, a copy included
                auto it = st.files.begin();
                std::advance(it, std::ptrdiff_t(g() % st.files.size()));
                path = it->first;
            }
            auto it = st.files.find(path);
            VersionId base = it == st.files.end() ? VersionId{} : it->second.version;
            uint64_t k = g() % 100;
            if (k < 60) changes.push_back(put(path, uint8_t(g() % 6), base));
            else if (k < 85) changes.push_back(del(path, base));
            else changes.push_back(folder(path + "_dir"));
        }
        auto r = writers[d].append(std::move(changes), clock + int64_t(d) * 20000);
        CHECK(r.ok());
        if (!r.ok()) return sim;
        views[d].addBatch(r.value);
        sim.log[d].push_back(r.value);
    }
    return sim;
}

}  // namespace

TEST(state_same_batches_same_state_whatever_the_order) {
    Simulation sim = simulate(20261127, 3, 3500, 300);
    std::vector<Batch> all = sim.all();
    size_t changeCount = 0;
    for (auto &b : all) changeCount += b.changes.size();
    CHECK(changeCount > 4000);
    State ref = build(all);
    size_t conflicts = copies(ref);
    CHECK(conflicts >= 30);  // the test would mean little without conflicts
    size_t shadowCopies = 0;  // copies of a file whose name is a folder in the state
    for (auto &kv : ref.files) shadowCopies += kv.second.conflictCopy && ref.folders.count(kv.second.conflictOf);
    CHECK(shadowCopies >= 5);
    CHECK(ref.files.size() > 50);
    std::printf("  simulation: %zu batches, %zu changes, %zu files, %zu conflict copies, %zu folders\n", all.size(),
                changeCount, ref.files.size(), conflicts, ref.folders.size());

    std::mt19937_64 g(99);
    // (b) 20 interleavings that keep each device's own order
    for (int round = 0; round < 20; ++round) {
        std::vector<size_t> next(sim.log.size(), 0);
        DriveState s;
        for (size_t left = all.size(); left > 0; --left) {
            size_t d;
            do d = size_t(g() % sim.log.size()); while (next[d] == sim.log[d].size());
            s.addBatch(sim.log[d][next[d]++]);
        }
        CHECK(s.state() == ref);
    }
    // (c) incrementally, reading in random chunk sizes and asking for the state in between
    for (int round = 0; round < 5; ++round) {
        std::vector<size_t> next(sim.log.size(), 0);
        DriveState s;
        size_t added = 0;
        while (added < all.size()) {
            size_t d = size_t(g() % sim.log.size());
            size_t chunk = 1 + size_t(g() % 40);
            for (; chunk > 0 && next[d] < sim.log[d].size(); --chunk, ++added) s.addBatch(sim.log[d][next[d]++]);
            if (g() % 3 == 0) s.state();
        }
        CHECK(s.state() == ref);
    }
    // not required, but true of this design: any order at all, even within a device
    std::vector<Batch> shuffled = all;
    for (int round = 0; round < 5; ++round) {
        std::shuffle(shuffled.begin(), shuffled.end(), g);
        CHECK(build(shuffled) == ref);
    }
    // state as of a time equals the state built from only the batches up to it
    DriveState full;
    for (auto &b : all) full.addBatch(b);
    for (int i = 0; i < 6; ++i) {
        int64_t t = kT0 + int64_t(g() % uint64_t(all.back().timeMs - kT0 + 100000));
        std::vector<Batch> upto;
        for (auto &b : all)
            if (b.timeMs <= t) upto.push_back(b);
        CHECK(full.stateAsOf(t) == build(upto));
    }
}

TEST(state_deep_paths_stay_inside_a_memory_bound) {
    // 2,000 paths of the greatest depth the rules allow (64 parts), each as
    // long as they allow (4,095 bytes), none sharing a folder: the worst case
    // for a state that keeps every parent folder.
    Batch b = batch(1, 1, 1, kT0, {});
    size_t pathBytes = 0;
    for (int i = 0; i < 2000; ++i) {
        std::string p;
        for (int part = 0; part < 64; ++part) {
            std::string name = std::to_string(i * 64 + part) + "-";
            name.append(63 - name.size(), 'x');
            p += (part ? "/" : "") + name;
        }
        CHECK(validPath(p));
        pathBytes += p.size();
        b.changes.push_back(put(p, uint8_t(i)));
    }
    DriveState d;
    d.addBatch(b);
    const size_t before = gLiveBytes;
    gPeakBytes = gLiveBytes.load();
    State s = d.state();
    const size_t peak = gPeakBytes - before;
    CHECK_EQ(s.files.size(), size_t(2000));
    CHECK_EQ(s.folders.size(), size_t(2000 * 63));
    // every folder string is a prefix of its path, so the state may hold each
    // path's bytes about 32 times over (63 prefixes of an average half length)
    // and nothing more than the overhead of the sets themselves
    printf("  deep paths: %zu path bytes, state peak %zu bytes (%.1f x)\n", pathBytes, peak, double(peak) / double(pathBytes));
    CHECK(peak < pathBytes * 48);
}

namespace {
// Two computers each write `path` with no base: the first keeps the name and
// the second's version becomes a conflict copy. Returns the copies' paths.
std::vector<std::string> copyPathsOf(const std::string &path, const std::string &deviceName, int64_t time = kT0 + 2 * kHour,
                                     uint64_t *notNamed = nullptr, size_t count = 1) {
    std::vector<Change> b1 = {put(path, 1)};
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, b1)};
    for (size_t i = 0; i < count; ++i)
        bs.push_back(batch(2, uint64_t(i + 1), 5 + i, time, {put(path, uint8_t(2 + i))}, deviceName.c_str()));
    State s = build(bs);
    if (notNamed) *notNamed = s.copiesNotNamed;
    std::vector<std::string> out;
    for (auto &kv : s.files)
        if (kv.second.conflictCopy) out.push_back(kv.first);
    return out;
}
}  // namespace

TEST(state_conflict_names_always_fit) {
    // a name of 255 bytes: the stem gives way, from its end
    const std::string longName = std::string(251, 'n') + ".txt";
    CHECK_EQ(longName.size(), size_t(255));
    auto c = copyPathsOf("d/" + longName, "Kitchen PC");
    CHECK_EQ(c.size(), size_t(1));
    if (!c.empty()) {
        CHECK(validPath(c[0]));
        const std::string last = c[0].substr(c[0].rfind('/') + 1);
        CHECK(last.size() <= 255);
        CHECK_EQ(last.size(), size_t(255));  // as much of the stem as fits
        CHECK_EQ(last.substr(last.size() - 40), " (changed on Kitchen PC, 2023-11-15).txt");
        CHECK_EQ(last.substr(0, 10), std::string(10, 'n'));
    }
    // a stem of two-byte characters is cut between characters, never inside one
    std::string accents;
    for (int i = 0; i < 126; ++i) accents += "\xC3\xA9";  // 252 bytes
    c = copyPathsOf(accents + ".md", "B");
    CHECK_EQ(c.size(), size_t(1));
    if (!c.empty()) {
        CHECK(validPath(c[0]));
        CHECK(c[0].size() <= 255);
        const size_t stem = c[0].find(" (changed");
        CHECK(stem != std::string::npos && stem % 2 == 0);
    }
    // a device name is cut to 64 bytes, at a character boundary
    c = copyPathsOf("f.txt", std::string(200, 'D'));
    CHECK_EQ(c.size(), size_t(1));
    if (!c.empty()) CHECK_EQ(c[0], "f (changed on " + std::string(64, 'D') + ", 2023-11-15).txt");
    std::string wide;
    for (int i = 0; i < 100; ++i) wide += "\xC3\xA9";
    c = copyPathsOf("f.txt", wide);
    if (!c.empty()) {
        CHECK_EQ(c.size(), size_t(1));
        CHECK_EQ(c[0], "f (changed on " + wide.substr(0, 64) + ", 2023-11-15).txt");
    }
    // the whole path stays within 4,096: fifteen folders of 255 bytes, and a long name
    std::string dirs;
    for (int i = 0; i < 15; ++i) dirs += std::string(255, char('a' + i)) + "/";
    const std::string deepName = dirs + std::string(254, 'z');
    CHECK(validPath(deepName));
    c = copyPathsOf(deepName, "Kitchen PC");
    CHECK_EQ(c.size(), size_t(1));
    if (!c.empty()) {
        CHECK(validPath(c[0]));
        CHECK(c[0].size() <= kMaxPathBytes);
    }
    // two copies of a long name from one device and day: " 2" fits too
    c = copyPathsOf("d/" + longName, "Kitchen PC", kT0 + 2 * kHour, nullptr, 2);
    CHECK_EQ(c.size(), size_t(2));
    for (const std::string &p : c) CHECK(validPath(p) && p.substr(p.rfind('/') + 1).size() <= 255);
    if (c.size() == 2) CHECK(c[0] != c[1]);
}

TEST(state_a_copy_that_cannot_be_named_is_left_out_and_counted) {
    // the folders alone leave no room for even an empty stem and the date
    std::string dirs;
    for (int i = 0; i < 15; ++i) dirs += std::string(255, 'a') + "/";
    dirs += std::string(240, 'b') + "/";
    CHECK_EQ(dirs.size(), size_t(4080 + 1));
    const std::string path = dirs + "a.t";
    CHECK(validPath(path));
    uint64_t notNamed = 0;
    auto c = copyPathsOf(path, "B", kT0 + 2 * kHour, &notNamed);
    CHECK_EQ(c.size(), size_t(0));
    CHECK_EQ(notNamed, uint64_t(1));
    // an extension so long that the date cannot fit beside it
    const std::string path2 = "a." + std::string(249, 'x');
    CHECK(validPath(path2));
    c = copyPathsOf(path2, "B", kT0 + 2 * kHour, &notNamed);
    CHECK_EQ(c.size(), size_t(0));
    CHECK_EQ(notNamed, uint64_t(1));
    // the same everywhere: order of reading does not change it
    c = copyPathsOf("a.txt", "B", kT0 + 2 * kHour, &notNamed);
    CHECK_EQ(c.size(), size_t(1));
    CHECK_EQ(notNamed, uint64_t(0));
}

TEST(state_the_date_in_a_conflict_name_is_exact_for_odd_times) {
    auto dateFor = [](int64_t t) {
        auto c = copyPathsOf("f.txt", "B", t);
        return c.size() == 1 ? c[0] : std::string("?");
    };
    CHECK_EQ(dateFor(0), "f (changed on B, 1970-01-01).txt");
    CHECK_EQ(dateFor(-1), "f (changed on B, 1969-12-31).txt");
    CHECK_EQ(dateFor(-62135596800000LL), "f (changed on B, 0001-01-01).txt");
    CHECK_EQ(dateFor(-62135596800001LL), "f (changed on B, 0001-01-01).txt");  // year 0: the nearest limit
    CHECK_EQ(dateFor(INT64_MIN), "f (changed on B, 0001-01-01).txt");
    CHECK_EQ(dateFor(253402300799999LL), "f (changed on B, 9999-12-31).txt");
    CHECK_EQ(dateFor(253402300800000LL), "f (changed on B, 9999-12-31).txt");  // year 10000: the nearest limit
    CHECK_EQ(dateFor(INT64_MAX), "f (changed on B, 9999-12-31).txt");
}

namespace {
// One batch of n puts at one path, no bases: n heads of n different contents
// (plus every fourth one a twin of an earlier one), so n copies need names.
double headsAtOnePath(int n, size_t expectFiles) {
    Batch b = batch(1, 1, 1, kT0, {}, "Kitchen PC");
    for (int i = 0; i < n; ++i) {
        Change c = put("dir/a.txt", 1);
        const int content = i % 4 == 3 ? i - 3 : i;  // every fourth repeats the one before it
        c.recipe.size = 1 + uint64_t(content);
        c.recipe.pieces[0].length = uint32_t(1 + content);
        c.recipe.pieces[0].fp = Fingerprint{};
        c.recipe.pieces[0].fp[0] = uint8_t(content);
        c.recipe.pieces[0].fp[1] = uint8_t(content >> 8);
        c.recipe.pieces[0].fp[2] = uint8_t(content >> 16);
        b.changes.push_back(std::move(c));
    }
    DriveState d;
    d.addBatch(b);
    auto t0 = std::chrono::steady_clock::now();
    State s = d.state();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK_EQ(s.files.size(), expectFiles);
    // the earliest version keeps the name; every copy has its own name and number
    const FileEntry *main = file(s, "dir/a.txt");
    CHECK(main != nullptr && main->version == vid(1, 1, 0));
    CHECK(file(s, "dir/a (changed on Kitchen PC, 2023-11-14).txt") != nullptr);
    CHECK(file(s, "dir/a (changed on Kitchen PC, 2023-11-14) 2.txt") != nullptr);
    CHECK(file(s, "dir/a (changed on Kitchen PC, 2023-11-14) " + std::to_string(expectFiles - 1) + ".txt") != nullptr);
    CHECK(file(s, "dir/a (changed on Kitchen PC, 2023-11-14) " + std::to_string(expectFiles) + ".txt") == nullptr);
    return secs;
}
}  // namespace

TEST(state_thousands_of_heads_at_one_path_take_no_quadratic_time) {
    // 5,000 puts: 3,750 distinct contents, so 3,750 files at the path and its copies
    const double secs = headsAtOnePath(5000, 3750);
    printf("  5,000 puts at one path: %.3f s\n", secs);
    CHECK(secs < 1.5);  // the pairwise code took several seconds
}

SLOW_TEST(state_speed_100000_heads_at_one_path) {
    const double secs = headsAtOnePath(100000, 75000);
    printf("  100,000 puts at one path: %.2f s\n", secs);
    CHECK(secs < 30.0);
}

SLOW_TEST(state_speed_200000_changes) {
    // Printed, not asserted. Three devices, 100 changes a batch, each mostly in its own third of the paths.
    std::mt19937_64 g(5);
    const int perBatch = 100, batchesPerDevice = 667, paths = 60000;
    std::vector<Batch> all;
    std::vector<std::vector<VersionId>> last(3, std::vector<VersionId>(paths));
    for (int s = 1; s <= batchesPerDevice; ++s)
        for (int d = 0; d < 3; ++d) {
            Batch b = batch(uint8_t(d + 1), uint64_t(s), uint64_t(s), kT0 + s * 1000, {});
            for (int i = 0; i < perBatch; ++i) {
                int p = g() % 10 ? int(g() % (paths / 3)) * 3 + d : int(g() % paths);
                Change c;
                c.kind = g() % 10 ? Change::Put : Change::Delete;
                c.path = "dir" + std::to_string(p % 500) + "/file" + std::to_string(p);
                c.base = last[size_t(d)][size_t(p)];
                if (c.kind == Change::Put) {
                    Fingerprint f{};
                    for (int k = 0; k < 8; ++k) f[size_t(k)] = uint8_t(g());
                    c.recipe.pieces.push_back({f, 5000});
                    c.recipe.size = 5000;
                }
                last[size_t(d)][size_t(p)] = vid(uint8_t(d + 1), uint64_t(s), uint32_t(i));
                b.changes.push_back(std::move(c));
            }
            all.push_back(std::move(b));
        }
    size_t changes = all.size() * size_t(perBatch);
    auto t0 = std::chrono::steady_clock::now();
    DriveState st;
    for (auto &b : all) st.addBatch(std::move(b));
    State s = st.state();
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  speed: %zu changes, 3 devices: %.2f s to put together (%zu files, %zu copies); about %.0f MB held\n",
                changes, secs, s.files.size(), copies(s), double(st.approxBytes()) / 1e6);
    CHECK(s.files.size() > 1000);
}

// ---- order independence, one batch at a time (the state after every batch is the state of those batches) ----

TEST(state_a_base_at_another_path_that_arrives_last_re_resolves_the_owner) {
    // u0 and u1 at q (u1 edits u0). K, at q with u0's bytes, has as its base W at another path p. While W is unread K
    // has no counted base and is a stale copy of u0. When W arrives K has a base, so q must be worked out again.
    std::vector<Batch> bs = {batch(2, 1, 1, kT0, {put("p", 5)}),
                             batch(1, 1, 2, kT0, {put("q", 1)}),
                             batch(1, 2, 3, kT0, {put("q", 2, vid(1, 1))}),
                             batch(3, 1, 4, kT0, {put("q", 1, vid(2, 1))}, "C")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "q"), 2));
        CHECK(file(s, "p") == nullptr);
    });
}

TEST(state_stepwise_helper_agrees_with_one_shot_builds) {
    // the twin sequence
    std::vector<Batch> twins = twinBatches();
    twins.push_back(batch(2, 1, 5, kT0, {put("f.txt", 9, vid(3, 1))}, "B"));
    checkEveryOrderStepwise(twins, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f.txt"), 9));
    });
    // seed 15903, with the keep of the copy and the edit of the name in one batch
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f.txt", 1)}),
                             batch(1, 2, 2, kT0, {put("f.txt", 2, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {del("f.txt", vid(1, 2))}),
                             batch(1, 4, 4, kT0, {put("f.txt", 3)}),
                             batch(3, 1, 5, kT0, {put("f.txt", 4, vid(1, 4))}),
                             batch(4, 1, 6, kT0, {put("f.txt", 1, vid(1, 4))})};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK(hasContent(file(s, "f.txt"), 4));
        CHECK_EQ(copies(s), size_t(1));
    });
    std::string copyName;
    for (auto &kv : build(bs).files)
        if (kv.second.conflictCopy) copyName = kv.first;
    bs.push_back(batch(2, 1, 7, kT0, {put(copyName, 1, vid(4, 1)), put("f.txt", 2, vid(3, 1))}));
    checkEveryOrderStepwise(bs, [](const State &s) { CHECK(file(s, "f.txt") != nullptr); });
}

TEST(state_a_replayed_batch_changes_nothing) {
    std::vector<Batch> bs = twinBatches();
    bs.push_back(batch(2, 1, 5, kT0, {put("f.txt", 9, vid(3, 1))}, "B"));
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    const State once = ds.state();
    const size_t bytes = ds.approxBytes();
    for (const Batch &b : bs) CHECK(!ds.addBatch(b));
    CHECK(ds.state() == once);
    CHECK_EQ(ds.batchCount(), bs.size());
    CHECK_EQ(ds.approxBytes(), bytes);
}

// ---- the replaces list: a put or delete that also supersedes versions holding its base's bytes ----

namespace {
Change putR(const std::string &path, uint8_t content, VersionId base, std::vector<VersionId> replaces) {
    Change c = put(path, content, base);
    c.replaces = std::move(replaces);
    return c;
}
// Recipes with a chosen size and pieces: equal size with other pieces, the same pieces in another order, size 0 with none.
Recipe recipeShaped(uint64_t size, std::vector<std::pair<uint8_t, uint32_t>> pieces) {
    Recipe r;
    r.size = size;
    for (const auto &p : pieces) {
        Fingerprint f{};
        f.fill(p.first);
        r.pieces.push_back({f, p.second});
    }
    return r;
}
Change putShaped(const std::string &path, Recipe r, VersionId base = {}) {
    Change c;
    c.kind = Change::Put;
    c.path = path;
    c.base = base;
    c.recipe = std::move(r);
    c.mtimeMs = kT0;
    return c;
}
VersionId idOfFile(const State &s, const std::string &path) {
    const FileEntry *e = file(s, path);
    return e ? e->version : VersionId{};
}
}  // namespace

// Case 20086: P (1); A edits it to 7; T is a copy of 7 with no base; D (7) has base T and names A. One file, D.
TEST(state_equal_bytes_heads_with_different_bases_named_leaves_one_file) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(1, 2, 2, kT0, {put("f", 7, vid(1, 1))}),
                             batch(3, 1, 3, kT0, {put("f", 7)}, "C"),
                             batch(2, 1, 4, kT0, {putR("f", 7, vid(3, 1), {vid(1, 2)})}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(idOfFile(s, "f") == vid(2, 1));
    });
    // without the name, the two equal-bytes heads are one file and the earlier of them is it
    bs[3] = batch(2, 1, 4, kT0, {put("f", 7, vid(3, 1))}, "B");
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(idOfFile(s, "f") == vid(1, 2));
    });
}

TEST(state_a_flag_only_change_that_names_the_twin_keeps_its_flag) {
    // D has A's bytes with the executable flag set, from the twin T; it names A, so its flag is the file's
    Change d = putR("f", 7, vid(3, 1), {vid(1, 2)});
    d.executable = true;
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(1, 2, 2, kT0, {put("f", 7, vid(1, 1))}),
                             batch(3, 1, 3, kT0, {put("f", 7)}, "C"),
                             batch(2, 1, 4, kT0, {d}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(idOfFile(s, "f") == vid(2, 1));
        CHECK(file(s, "f") && file(s, "f")->executable);
    });
    // not naming it, A's flag (the earlier head's) is the file's
    bs[3].changes[0].replaces.clear();
    checkEveryOrderStepwise(bs, [](const State &s) { CHECK(file(s, "f") && !file(s, "f")->executable); });
}

TEST(state_a_twin_named_by_the_edit_is_superseded) {
    // V (7) from P; T is a copy of V's bytes with no base; E edits V and names T. A delete at the path (D0) turns the
    // stale-copy rule off, so only the name keeps T from showing as a conflict copy.
    for (bool withDelete : {false, true}) {
        std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                                 batch(1, 2, 2, kT0, {put("f", 7, vid(1, 1))}),
                                 batch(3, 1, 3, kT0, {put("f", 7)}, "C"),
                                 batch(2, 1, 4, kT0, {putR("f", 9, vid(1, 2), {vid(3, 1)})}, "B")};
        if (withDelete) bs.push_back(batch(5, 1, 1, kT0, {del("f")}, "E"));
        checkEveryOrderStepwise(bs, [](const State &s) {
            CHECK_EQ(s.files.size(), size_t(1));
            CHECK(hasContent(file(s, "f"), 9));
        });
        DriveState ds;
        for (const Batch &b : bs) ds.addBatch(b);
        CHECK_EQ(ds.liveHeads("f"), size_t(1));
    }
    // and the same edit without the name leaves T a conflict copy (the stale-copy rule is off beside the delete)
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(1, 2, 2, kT0, {put("f", 7, vid(1, 1))}),
                             batch(3, 1, 3, kT0, {put("f", 7)}, "C"),
                             batch(2, 1, 4, kT0, {put("f", 9, vid(1, 2))}, "B"),
                             batch(5, 1, 1, kT0, {del("f")}, "E")};
    CHECK_EQ(copies(build(bs)), size_t(1));
}

TEST(state_a_stale_twin_with_a_lower_key_than_the_edit_is_dropped) {
    // F1: V (1) edited to E1; T is a stale copy of V (no base); E2 edits E1 with a key above T's. No delete: T is dropped.
    // (V has a base, P: a twin of a version with no base is dropped as the same edit made twice, delete or not.)
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 0)}),
                             batch(1, 2, 2, kT0, {put("f", 1, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {put("f", 2, vid(1, 2))}),
                             batch(3, 1, 4, kT0, {put("f", 1)}, "C"),
                             batch(2, 1, 5, kT0, {put("f", 3, vid(1, 3))}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f"), 3));
    });
}

TEST(state_the_same_with_a_delete_at_the_path_shows_the_twin_as_today) {
    // With a delete at the path the stale-copy rule is off: T and E2 are both heads and the lower key (T) takes the name.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 0)}),
                             batch(1, 2, 2, kT0, {put("f", 1, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {put("f", 2, vid(1, 2))}),
                             batch(3, 1, 4, kT0, {put("f", 1)}, "C"),
                             batch(2, 1, 5, kT0, {put("f", 3, vid(1, 3))}, "B"),
                             batch(5, 1, 1, kT0, {del("f")}, "E")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f"), 1));
    });
}

TEST(state_a_late_independent_same_bytes_file_is_dropped_as_today) {
    // A and B create the same bytes with no base; E edits A's and names B's. T, a third computer's late scan of the same
    // bytes, has no base and no delete is at the path: it is dropped, and the file is E.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(2, 1, 1, kT0, {put("f", 1)}, "B"),
                             batch(1, 2, 2, kT0, {putR("f", 2, vid(1, 1), {vid(2, 1)})}),
                             batch(3, 1, 5, kT0, {put("f", 1)}, "C")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f"), 2));
    });
}

TEST(state_mutual_replaces_with_equal_lamport_leave_the_lower_device_superseded) {
    // A (device 1) and B (device 2) have one clock value and name each other. Of the two entries only the higher key's
    // counts: A's put is superseded, B's is the file.
    std::vector<Batch> bs = {batch(1, 1, 5, kT0, {putR("f", 3, {}, {vid(2, 1)})}),
                             batch(2, 1, 5, kT0, {putR("f", 4, {}, {vid(1, 1)})}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f"), 4));
        CHECK(idOfFile(s, "f") == vid(2, 1));
    });
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    CHECK_EQ(ds.liveHeads("f"), size_t(1));
    // a put that names itself keeps its place
    std::vector<Batch> self = {batch(1, 1, 5, kT0, {putR("f", 3, {}, {vid(1, 1, 0)})})};
    checkEveryOrderStepwise(self, [](const State &s) { CHECK(hasContent(file(s, "f"), 3)); });
}

TEST(state_a_replace_to_a_higher_key_is_ignored) {
    // A (lamport 2) names B (lamport 5): B is a later version, so the name counts for nothing; both stay heads
    std::vector<Batch> bs = {batch(1, 1, 2, kT0, {putR("f", 3, {}, {vid(2, 1)})}),
                             batch(2, 1, 5, kT0, {put("f", 4)}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f"), 3));
    });
    // the same clock value, the lower device naming the higher: the name counts for nothing
    bs = {batch(1, 1, 5, kT0, {putR("f", 3, {}, {vid(2, 1)})}), batch(2, 1, 5, kT0, {put("f", 4)}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) { CHECK_EQ(s.files.size(), size_t(2)); });
    // the same batch: the next change of it has the higher index
    bs = {batch(1, 1, 5, kT0, {putR("f", 3, {}, {vid(1, 1, 1)}), put("f", 4)})};
    checkEveryOrderStepwise(bs, [](const State &s) { CHECK_EQ(s.files.size(), size_t(2)); });
}

TEST(state_a_replace_naming_another_path_is_ignored) {
    // F (at f) names G (at g), which has a lower key: g is not superseded, in whatever order they arrive
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("g", 3)}),
                             batch(2, 1, 2, kT0, {putR("f", 3, {}, {vid(1, 1)})}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK(hasContent(file(s, "f"), 3));
        CHECK(hasContent(file(s, "g"), 3));
        CHECK_EQ(s.files.size(), size_t(2));
    });
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    CHECK_EQ(ds.liveHeads("g"), size_t(1));
    // with the name read before its target
    DriveState late;
    late.addBatch(bs[1]);
    CHECK_EQ(late.state().files.size(), size_t(1));
    late.addBatch(bs[0]);
    CHECK_EQ(late.state().files.size(), size_t(2));
}

TEST(state_a_replace_whose_target_arrives_later_counts) {
    // The edit names a twin it can only name once it has read it. Read in this order, one batch at a time, with state()
    // between: E, then T. A delete at the path keeps the stale-copy rule from hiding T on its own.
    Batch p0 = batch(1, 1, 1, kT0, {put("f", 5)});
    Batch v = batch(1, 2, 2, kT0, {put("f", 7, vid(1, 1))});
    Batch t = batch(3, 1, 3, kT0, {put("f", 7)}, "C");
    Batch e = batch(2, 1, 4, kT0, {putR("f", 9, vid(1, 2), {vid(3, 1)})}, "B");
    Batch d0 = batch(5, 1, 1, kT0, {del("f")}, "E");
    DriveState ds;
    for (const Batch &b : {d0, p0, v, e}) ds.addBatch(b);
    State early = ds.state();
    CHECK_EQ(early.files.size(), size_t(1));  // T unread: E (9) is the only head
    ds.addBatch(t);
    State late = ds.state();
    CHECK(late == build({d0, p0, v, e, t}));
    CHECK_EQ(late.files.size(), size_t(1));  // T is read now, and E names it
    CHECK(hasContent(file(late, "f"), 9));
    CHECK_EQ(ds.liveHeads("f"), size_t(1));
    // T read before E: T is a second head until E is read
    DriveState ds2;
    for (const Batch &b : {d0, p0, v, t}) ds2.addBatch(b);
    CHECK_EQ(ds2.liveHeads("f"), size_t(2));
    CHECK_EQ(copies(ds2.state()), size_t(0));  // V's line is a head with T's bytes: one file
    ds2.addBatch(e);
    CHECK(ds2.state() == late);
    CHECK_EQ(ds2.liveHeads("f"), size_t(1));
}

TEST(state_a_path_that_ever_had_a_delete_keeps_r3_off) {
    // V (1, from P) at f; a delete d of V; a re-create c (2) on d; T, a stale copy of V's bytes with no base. d is superseded by
    // c, but a delete was at the path, so T is not dropped as a stale copy: it shows as a conflict copy, as at 84761f6.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 0)}),
                             batch(1, 2, 2, kT0, {put("f", 1, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {del("f", vid(1, 2))}),
                             batch(2, 1, 4, kT0, {put("f", 2, vid(1, 3))}, "B"),
                             batch(3, 1, 5, kT0, {put("f", 1)}, "C")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f"), 2));
    });
    // the delete superseded by a replaces entry (a put with no base that names it) is a delete at the path just the same
    bs[3] = batch(2, 1, 4, kT0, {putR("f", 2, {}, {vid(1, 3)})}, "B");
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
        CHECK(hasContent(file(s, "f"), 2));
    });
}

TEST(state_a_re_create_with_a_delete_base_is_not_dropped_by_r2) {
    // c1 (X, no base) is deleted by d2; A re-creates X on d2. B edited c1 to Y meanwhile. The re-create has the bytes of
    // c1, a version that is superseded, but its base is d2 and not c1's none, so it is its own edit and stays a head.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(2, 1, 2, kT0, {del("f", vid(1, 1))}, "B"),
                             batch(3, 1, 3, kT0, {put("f", 1, vid(2, 1))}, "C"),
                             batch(4, 1, 4, kT0, {put("f", 6, vid(1, 1))}, "D")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(2));
        CHECK_EQ(copies(s), size_t(1));
    });
    // alone, the re-create is the file
    bs.pop_back();
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(idOfFile(s, "f") == vid(3, 1));
    });
}

TEST(state_a_list_of_4096_hidden_twins_leaves_one_head) {
    std::vector<VersionId> twins;
    std::vector<Batch> twinBatches;
    for (uint64_t i = 1; i <= 4096; ++i) {
        twinBatches.push_back(batch(3, i, 2, kT0, {put("f", 7)}, "C"));
        twins.push_back(vid(3, i));
    }
    Batch v = batch(1, 1, 1, kT0, {put("f", 7)});
    Batch e = batch(2, 1, 10, kT0, {putR("f", 9, vid(1, 1), twins)}, "B");
    for (int order = 0; order < 2; ++order) {
        DriveState ds;
        if (order == 0) {
            ds.addBatch(v);
            for (const Batch &b : twinBatches) ds.addBatch(b);
            ds.addBatch(e);
        } else {
            ds.addBatch(e);
            for (const Batch &b : twinBatches) ds.addBatch(b);
            ds.addBatch(v);
        }
        State s = ds.state();
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f"), 9));
        CHECK_EQ(ds.liveHeads("f"), size_t(1));
    }
}

TEST(state_a_replace_does_not_give_a_put_a_base) {
    // V (1) is edited to 2, so V is superseded. T has no base and only names V (a replace, not a base): it is still a
    // stale copy of V with no counted base, and no delete is at the path, so it is dropped.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 0)}),
                             batch(1, 2, 2, kT0, {put("f", 1, vid(1, 1))}),
                             batch(1, 3, 3, kT0, {put("f", 2, vid(1, 2))}),
                             batch(3, 1, 4, kT0, {putR("f", 1, {}, {vid(1, 2)})}, "C")};
    checkEveryOrderStepwise(bs, [](const State &s) {
        CHECK_EQ(s.files.size(), size_t(1));
        CHECK(hasContent(file(s, "f"), 2));
    });
}

TEST(state_same_bytes_means_size_and_pieces_not_size_alone) {
    // equal size, other pieces: not a twin of a superseded version; the same pieces in another order: not one either
    const Recipe a = recipeShaped(30, {{1, 10}, {2, 20}});
    const Recipe sameSizeOtherPieces = recipeShaped(30, {{3, 10}, {2, 20}});
    const Recipe sameOtherOrder = recipeShaped(30, {{2, 20}, {1, 10}});
    for (const Recipe &other : {sameSizeOtherPieces, sameOtherOrder}) {
        std::vector<Batch> bs = {batch(1, 1, 1, kT0, {putShaped("f", a)}),
                                 batch(1, 2, 2, kT0, {putShaped("f", recipeShaped(7, {{9, 7}}), vid(1, 1))}),
                                 batch(2, 1, 3, kT0, {putShaped("f", other)}, "B")};
        checkEveryOrderStepwise(bs, [](const State &s) {
            CHECK_EQ(s.files.size(), size_t(2));
            CHECK_EQ(copies(s), size_t(1));
        });
    }
    // the same pieces are a twin: dropped
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {putShaped("f", a)}),
                             batch(1, 2, 2, kT0, {putShaped("f", recipeShaped(7, {{9, 7}}), vid(1, 1))}),
                             batch(2, 1, 3, kT0, {putShaped("f", a)}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) { CHECK_EQ(s.files.size(), size_t(1)); });
    // size 0 with no pieces
    bs = {batch(1, 1, 1, kT0, {putShaped("f", Recipe{})}),
          batch(1, 2, 2, kT0, {putShaped("f", recipeShaped(7, {{9, 7}}), vid(1, 1))}),
          batch(2, 1, 3, kT0, {putShaped("f", Recipe{})}, "B")};
    checkEveryOrderStepwise(bs, [](const State &s) { CHECK_EQ(s.files.size(), size_t(1)); });
}

// ---- chooseNames: what a user's put or delete at a path names, from the state it was made in ----

namespace {
// What chooseNames makes of `c` in the state `bs` give.
Change named(const std::vector<Batch> &bs, Change c) {
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    const State s = ds.state();
    chooseNames(ds, s, c);
    return c;
}
std::vector<VersionId> ids(std::initializer_list<VersionId> l) { return std::vector<VersionId>(l); }
// Case 18: V, S (base V), A2 (base S) shown; S' is S's bytes and base V, hidden (a repeat of the superseded S).
std::vector<Batch> case18() {
    return {batch(1, 1, 1, kT0, {put("f", 1)}),
            batch(1, 2, 2, kT0, {put("f", 2, vid(1, 1))}),
            batch(1, 3, 3, kT0, {put("f", 3, vid(1, 2))}),
            batch(2, 1, 4, kT0, {put("f", 2, vid(1, 1))}, "B")};
}
}  // namespace

TEST(names_head_accessor_tells_shown_copy_and_hidden_apart) {
    std::vector<Batch> bs = case18();
    bs.push_back(batch(3, 1, 5, kT0, {put("f", 6, vid(1, 1))}, "C"));  // another edit of V: a copy
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    const State s = ds.state();
    const std::vector<HeadRef> h = ds.heads("f");
    CHECK_EQ(h.size(), size_t(3));
    if (h.size() != 3) return;
    CHECK(h[0].version == vid(1, 3) && h[0].show == HeadRef::Shown);
    CHECK(h[1].version == vid(2, 1) && h[1].show == HeadRef::Hidden);
    CHECK(h[2].version == vid(3, 1) && h[2].show == HeadRef::Copy);
    CHECK(h[0].lamport == 3 && versionBefore(h[0], h[1]) && !versionBefore(h[1], h[0]));
    VersionRef r;
    CHECK(ds.findVersion(vid(1, 1), r) && r.kind == Change::Put && r.lamport == 1);
    CHECK(!ds.findVersion(vid(9, 9), r));
    CHECK(ds.heads("never").empty());
}

TEST(names_hidden_base_shown_head_with_other_bytes_not_named) {
    const Change c = named(case18(), put("f", 9, vid(2, 1)));
    CHECK(c.replaces.empty());
    CHECK(c.base == vid(2, 1));
}

TEST(names_hidden_base_shown_head_with_other_bytes_not_named_by_a_delete) {
    const Change c = named(case18(), del("f", vid(2, 1)));
    CHECK(c.replaces.empty());
    CHECK(c.base == vid(2, 1));
}

TEST(names_no_base_names_nothing_when_a_file_shows) {
    // V shown, T a hidden twin of it: a put or delete with no base names neither.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 7)}), batch(2, 1, 2, kT0, {put("f", 7)}, "B")};
    Change c = named(bs, put("f", 9));
    CHECK(c.replaces.empty() && c.base.none());
    c = named(bs, del("f"));
    CHECK(c.replaces.empty() && c.base.none());
}

TEST(names_head_with_other_bytes_not_named) {
    // Case 9: E and B's edit are both heads of V; the edit of B's line does not name E.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 3)}),
                                   batch(1, 2, 2, kT0, {put("f", 1, vid(1, 1))}),
                                   batch(2, 1, 3, kT0, {put("f", 2, vid(1, 1))}, "B")};
    const Change c = named(bs, put("f", 9, vid(2, 1)));
    CHECK(c.replaces.empty());
}

TEST(names_equal_bytes_shown_head_with_key_below_base_is_named) {
    // Cases 7 and 8: A (shown, base P), T no base, D (base T) hidden behind A; an edit or restore on D's line names A.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                                   batch(1, 2, 2, kT0, {put("f", 7, vid(1, 1))}),
                                   batch(3, 1, 3, kT0, {put("f", 7)}, "C"),
                                   batch(2, 1, 4, kT0, {put("f", 7, vid(3, 1))}, "B")};
    Change c = named(bs, put("f", 9, vid(2, 1)));
    CHECK(c.replaces == ids({vid(1, 2)}));
    c = named(bs, put("f", 7, vid(2, 1)));
    CHECK(c.replaces == ids({vid(1, 2)}));
    // A put also names a hidden head with the base's bytes whatever its key: here the base is A and D (key above) is hidden.
    c = named(bs, put("f", 9, vid(1, 2)));
    CHECK(c.replaces == ids({vid(2, 1)}));
}

TEST(names_equal_bytes_shown_head_with_key_above_base_not_named) {
    // Case 21: V (X); A takes V to Y and back to X (A3, shown); B edits V into W. An edit based on V names neither.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                                   batch(1, 2, 2, kT0, {put("f", 2, vid(1, 1))}),
                                   batch(1, 3, 3, kT0, {put("f", 1, vid(1, 2))}),
                                   batch(2, 1, 4, kT0, {put("f", 5, vid(1, 1))}, "B")};
    const Change c = named(bs, put("f", 9, vid(1, 1)));
    CHECK(c.replaces.empty());
}

TEST(names_a_delete_never_names_the_shown_head) {
    // Key above the base's (case 22): V (X); C takes it to Y and restores X (R, shown). A's delete has base V.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(3, 1, 2, kT0, {put("f", 2, vid(1, 1))}, "C"),
                             batch(3, 2, 3, kT0, {put("f", 1, vid(3, 1))}, "C")};
    Change c = named(bs, del("f", vid(1, 1)));
    CHECK(c.replaces.empty());
    // Key below the base's (M3): H (shown) and b (hidden twin, higher key) hold X. A delete of b leaves H alone; a put names it.
    bs = {batch(1, 1, 1, kT0, {put("f", 1)}), batch(2, 1, 5, kT0, {put("f", 1)}, "B")};
    c = named(bs, del("f", vid(2, 1)));
    CHECK(c.replaces.empty());
    c = named(bs, put("f", 9, vid(2, 1)));
    CHECK(c.replaces == ids({vid(1, 1)}));
}

TEST(names_a_delete_names_a_hidden_equal_bytes_head) {
    // Cases 2 and 16: V (shown) and a hidden twin T of its bytes: a delete based on V names T.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 7)}), batch(2, 1, 2, kT0, {put("f", 7)}, "B")};
    const Change c = named(bs, del("f", vid(1, 1)));
    CHECK(c.replaces == ids({vid(2, 1)}));
    CHECK(c.base == vid(1, 1));
}

TEST(names_a_put_names_a_copy_head_with_equal_bytes_and_key_below_base) {
    // X shown; Cp (bytes 7) a conflict copy; b (bytes 7, higher key) hidden behind Cp. An edit of b names Cp.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 3)}),
                                   batch(2, 1, 2, kT0, {put("f", 7)}, "B"),
                                   batch(3, 1, 5, kT0, {put("f", 7)}, "C")};
    DriveState ds;
    for (const Batch &b : bs) ds.addBatch(b);
    const State s = ds.state();
    CHECK_EQ(copies(s), size_t(1));
    Change c = put("f", 9, vid(3, 1));
    chooseNames(ds, s, c);
    CHECK(c.replaces == ids({vid(2, 1)}));
    // ... but a delete based on b never names a copy.
    c = del("f", vid(3, 1));
    chooseNames(ds, s, c);
    CHECK(c.replaces.empty());
}

namespace {
// Two recipes with equal size and equal content hash (as the state's bucket index computes it) and different pieces: the
// last two words of the one fingerprint are changed, the second chosen so that the hash comes out the same.
std::pair<Recipe, Recipe> hashTwins() {
    constexpr uint64_t kPrime = 1099511628211ULL;
    uint64_t inv = kPrime;  // the inverse of the prime modulo 2^64, by Newton's iteration
    for (int i = 0; i < 6; ++i) inv *= 2 - kPrime * inv;
    auto mix = [&](uint64_t h, uint64_t v) {
        h = (h ^ v) * kPrime;
        return h ^ (h >> 29);
    };
    auto unmix = [&](uint64_t t, uint64_t h) {  // the v with mix(h, v) == t
        t = t ^ (t >> 29) ^ (t >> 58);
        return h ^ (t * inv);
    };
    Recipe a = recipeShaped(30, {{1, 30}});
    uint64_t w[4];
    std::memcpy(w, a.pieces[0].fp.data(), 32);
    uint64_t h = 1469598103934665603ULL ^ a.size;
    uint64_t afterThree = 0;
    for (int i = 0; i < 4; ++i) {
        if (i == 3) afterThree = mix(h, w[3]);
        h = mix(h, w[i]);
    }
    Recipe b = a;
    uint64_t v[4] = {w[0], w[1] ^ 0x5555, 0, 0};
    uint64_t hb = 1469598103934665603ULL ^ b.size;
    hb = mix(hb, v[0]);
    hb = mix(hb, v[1]);
    hb = mix(hb, w[2]);
    v[2] = w[2];
    v[3] = unmix(afterThree, hb);
    std::memcpy(b.pieces[0].fp.data(), v, 32);
    return {a, b};
}
}  // namespace

TEST(names_same_is_bytes_not_size) {
    const Recipe a = recipeShaped(30, {{1, 10}, {2, 20}});
    const Recipe others[] = {recipeShaped(30, {{3, 10}, {2, 20}}),  // equal size, other pieces
                             recipeShaped(30, {{2, 20}, {1, 10}}),  // the same pieces in another order
                             recipeShaped(30, {{1, 30}}),           // equal size, one piece
                             recipeShaped(0, {{1, 0}})};            // size 0 against size 0 with no pieces, below
    for (int i = 0; i < 4; ++i) {
        const Recipe base = i == 3 ? Recipe{} : a;
        // h (low key, a head with the other recipe) and b (higher key, a head with `base`).
        const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {putShaped("f", others[i])}),
                                       batch(2, 1, 2, kT0, {putShaped("f", base)}, "B")};
        Change c = named(bs, put("f", 9, vid(2, 1)));
        CHECK(c.replaces.empty());
        // The same recipe as b's, from another computer: it is the same bytes, and (as the lower key) is named.
        const std::vector<Batch> twin = {batch(1, 1, 1, kT0, {putShaped("f", base)}),
                                         batch(2, 1, 2, kT0, {putShaped("f", base)}, "B")};
        c = named(twin, put("f", 9, vid(2, 1)));
        CHECK(c.replaces == ids({vid(1, 1)}));
    }
    // Different pieces whose content hash is the same (the state's bucket index) are still different bytes.
    const auto collide = hashTwins();
    CHECK(!(collide.first.pieces[0].fp == collide.second.pieces[0].fp));
    const std::vector<Batch> hc = {batch(1, 1, 1, kT0, {putShaped("f", collide.first)}),
                                   batch(2, 1, 2, kT0, {putShaped("f", collide.second)}, "B")};
    CHECK(named(hc, put("f", 9, vid(2, 1))).replaces.empty());
    // Size 0 and no pieces on both sides is the same.
    const std::vector<Batch> empty = {batch(1, 1, 1, kT0, {putShaped("f", Recipe{})}), batch(2, 1, 2, kT0, {putShaped("f", Recipe{})}, "B")};
    CHECK(named(empty, put("f", 9, vid(2, 1))).replaces == ids({vid(1, 1)}));
}

TEST(names_base_not_in_s_names_nothing) {
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 7)}), batch(2, 1, 2, kT0, {put("f", 7)}, "B")};
    Change c = named(bs, put("f", 7, vid(9, 9)));
    CHECK(c.replaces.empty() && c.base == vid(9, 9));
    c = named(bs, del("f", vid(9, 9)));
    CHECK(c.replaces.empty() && c.base == vid(9, 9));
}

TEST(names_re_create_takes_the_earliest_delete_head_as_base) {
    // P deleted by two computers (D1 key lamport 2, D2 lamport 5): both are delete heads, no file.
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 1)}),
                             batch(2, 1, 5, kT0, {del("f", vid(1, 1))}, "B"),
                             batch(1, 2, 2, kT0, {del("f", vid(1, 1))})};
    Change c = named(bs, put("f", 1));
    CHECK(c.base == vid(1, 2) && c.replaces.empty());
    // A delete with no base is not a re-create.
    c = named(bs, del("f"));
    CHECK(c.base.none() && c.replaces.empty());
    // A file shows: the base stays none.
    bs.push_back(batch(3, 1, 9, kT0, {put("f", 4)}, "C"));
    c = named(bs, put("f", 1));
    CHECK(c.base.none() && c.replaces.empty());
    // No delete head: nothing is taken, for a path never seen and for one holding only a folder record.
    c = named({}, put("g", 1));
    CHECK(c.base.none());
    c = named({batch(1, 1, 1, kT0, {folder("h")})}, put("h", 1));
    CHECK(c.base.none());
}

TEST(names_keep_shaped_change_names_nothing) {
    // A put at p whose base is at another path (q): equal-bytes heads at p are left alone.
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("p", 1)}),
                                   batch(2, 1, 2, kT0, {put("p", 1)}, "B"),
                                   batch(3, 1, 3, kT0, {put("q", 1)}, "C")};
    const Change c = named(bs, put("p", 1, vid(3, 1)));
    CHECK(c.replaces.empty() && c.base == vid(3, 1));
}

TEST(names_cap_4097_hidden_twins_gives_the_4096_lowest_keys) {
    std::vector<Batch> bs = {batch(1, 1, 1, kT0, {put("f", 7)})};
    for (uint64_t i = 1; i <= 4097; ++i) bs.push_back(batch(3, i, 2, kT0, {put("f", 7)}, "C"));
    const Change c = named(bs, put("f", 9, vid(1, 1)));
    CHECK_EQ(c.replaces.size(), size_t(4096));
    for (size_t i = 0; i < c.replaces.size(); ++i)
        if (!(c.replaces[i] == vid(3, i + 1))) {
            CHECK(c.replaces[i] == vid(3, i + 1));
            break;
        }
}

TEST(names_never_names_a_delete_head) {
    // V (empty file) and a delete D with no base, both heads: a put or delete based on V names no delete (a delete has
    // an empty recipe, which would equal V's).
    const std::vector<Batch> bs = {batch(1, 1, 1, kT0, {putShaped("f", Recipe{})}), batch(2, 1, 2, kT0, {del("f")}, "B")};
    Change c = named(bs, put("f", 9, vid(1, 1)));
    CHECK(c.replaces.empty());
    c = named(bs, del("f", vid(1, 1)));
    CHECK(c.replaces.empty());
}

// ---- version 4: Free records never reach the shared view

namespace {

Batch withFree(Batch b, std::vector<std::string> paths) {
    b.version = 4;
    for (auto &p : paths) b.freed.push_back({p});
    return b;
}

std::string viewOf(DriveState &d, const std::vector<std::string> &paths) {
    std::string out;
    auto addState = [&](const State &s) {
        for (const auto &kv : s.files)
            out += kv.first + "@" + std::to_string(kv.second.version.sequence) + "." + std::to_string(kv.second.version.index) + "/" +
                   std::to_string(kv.second.size) + (kv.second.conflictCopy ? "c" : "") + ";";
        for (const auto &f : s.folders) out += "dir:" + f + ";";
        out += "|";
    };
    addState(d.state());
    addState(d.stateAsOf(kT0 + 1));
    addState(d.stateAsOf(kT0 + 100));
    for (const std::string &p : paths) {
        for (const auto &h : d.history(p)) out += p + "#" + std::to_string(h.version.sequence) + "." + std::to_string(h.version.index) + ";";
        for (const auto &v : d.versionRefs(p)) out += p + "~" + std::to_string(int(v.kind)) + ";";
        out += std::to_string(d.liveHeads(p)) + "," + std::to_string(d.heads(p).size()) + ";";
    }
    d.forEachPathTail([&](const PathTail &t) { (void)t; out += "t;"; });
    out += std::to_string(d.versionCount());
    return out;
}

}  // namespace

TEST(state_free_records_are_invisible_to_the_state_history_and_as_of_views) {
    const std::vector<std::string> paths = {"f.txt", "g.txt", "gone.txt", "nothing"};
    std::vector<Batch> plain = {batch(1, 1, 1, kT0, {put("f.txt", 1), put("gone.txt", 2), folder("dir")}),
                                batch(1, 2, 3, kT0 + 10, {put("g.txt", 3), del("gone.txt", vid(1, 1, 1))}),
                                batch(1, 3, 4, kT0 + 20, {put("f.txt", 4, vid(1, 1))})};
    std::vector<Batch> freed = plain;
    freed[0] = withFree(freed[0], {"g.txt"});  // a record in a batch with changes
    freed[2] = withFree(freed[2], {"f.txt", "dir", "gone.txt", "nothing", "f.txt"});
    // a batch of records alone between the ordinary ones, on its own computer and in the writer's own journal
    Batch only = withFree(batch(2, 1, 2, kT0 + 5, {}), {"f.txt", "g.txt"});
    Batch own = withFree(batch(1, 4, 5, kT0 + 30, {}), {"f.txt"});
    DriveState a, b;
    for (const Batch &x : plain) a.addBatch(x);
    for (const Batch &x : freed) b.addBatch(x);
    b.addBatch(only);
    b.addBatch(own);
    CHECK_EQ(b.batchCount(), size_t(5));
    CHECK_EQ(viewOf(a, paths), viewOf(b, paths));
    CHECK_EQ(a.versionCount(), b.versionCount());
    CHECK_EQ(a.maxLamport() + 1, b.maxLamport());  // the only difference: batch 4 of computer 1 took clock 5
    CHECK(b.hasBatch(dev(2), 1) && b.hasBatch(dev(1), 4));
    // the memory estimate counts the section
    DriveState c;
    c.addBatch(plain[0]);
    DriveState d;
    d.addBatch(freed[0]);
    CHECK(d.approxBytes() > c.approxBytes());
}

TEST(state_a_free_only_batch_in_the_middle_of_a_journal_keeps_the_others_in_order) {
    // sequence 1, 2 (records only), 3: the later batch is applied on top of the first as if 2 had changes
    DriveState d;
    d.addBatch(batch(1, 1, 1, kT0, {put("f.txt", 1)}));
    d.addBatch(withFree(batch(1, 2, 2, kT0 + 1, {}), {"f.txt"}));
    d.addBatch(batch(1, 3, 3, kT0 + 2, {put("f.txt", 2, vid(1, 1))}));
    State s = d.state();
    CHECK_EQ(s.files.size(), size_t(1));
    CHECK(hasContent(file(s, "f.txt"), 2));
    CHECK(file(s, "f.txt")->version == vid(1, 3));
    CHECK_EQ(d.history("f.txt").size(), size_t(2));
    CHECK_EQ(d.versionCount(), size_t(2));
}
