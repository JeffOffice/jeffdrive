// Device::moveOnline (design 4.8, C5, C6; slice S5d): the Rename of an off folder, done on the drive. One batch of Deletes and then Puts of the same
// recipes at the new names, no bytes read or uploaded, the rule added first and moved only when every file went, per-file skips reported.
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include <sys/stat.h>
#include "check.h"
#include "device.h"
#include "journal.h"
#include "memstore.h"
#include "pack.h"
#include "platform.h"

namespace jd {
struct DeviceMoveAccess {
    static void park(Device &d, const std::string &p) { d.parked_[p] = d.folder_ / ".parked-by-the-test"; }
};
}  // namespace jd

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

struct Cut {};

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

const Bytes k1 = randomBytes(31, 20000), k2 = randomBytes(32, 30000), k3 = randomBytes(33, 25000);

FolderPolicy offRules(std::initializer_list<const char *> off) {
    FolderPolicy p;
    for (const char *f : off) p.byFolder[f] = FolderRule::Off;
    return p;
}

std::vector<OnlineDelete> listed(Node &n, const std::string &folder) {
    std::vector<OnlineDelete> out;
    for (const OnlineFile &f : n.dev->onlineList(folder).files) out.push_back({f.path, f.version});
    return out;
}

std::set<std::string> paths(const OnlineList &l) {
    std::set<std::string> out;
    for (const OnlineFile &f : l.files) out.insert(f.path);
    return out;
}

size_t ownBatches(ObjectStore &store, const DeviceId &id) {
    JournalReader reader(store);
    return reader.readAfter(id, 0).value.size();
}

// A makes Photos/one.bin, Photos/sub/two.bin and Notes/n.txt; B keeps all but Photos and has pulled: the two photos are online-only on B.
struct Pair {
    fs::path base;
    MemStore mem;
    Node a, b;
    explicit Pair(const std::string &name) : base(freshDir(name)), a(base, "A", mem), b(base, "B", mem, true) {
        writeFile(a.root / "Photos" / "one.bin", k1);
        writeFile(a.root / "Photos" / "sub" / "two.bin", k2);
        writeFile(a.root / "Notes" / "n.txt", k3);
        a.sync();
        CHECK(b.dev->setPolicy(offRules({"Photos"})).ok());
        b.sync();
        CHECK(!fs::exists(b.root / "Photos"));
    }
};

}  // namespace

TEST(move_online_renames_an_off_folder_on_the_drive_in_one_batch_without_downloading) {
    Pair p("move_online_clean");
    const size_t before = ownBatches(p.mem, p.b.dev->id());
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK(r.value.refused.empty());
    CHECK_EQ(r.value.moved, uint64_t(2));
    CHECK(r.value.skipped.empty());
    CHECK(r.value.ruleMoved);
    CHECK_EQ(ownBatches(p.mem, p.b.dev->id()), before + 1);  // deletes and puts together: no power cut can leave deletes without puts
    CHECK(p.b.dev->folderPolicy() == offRules({"Pictures"}));
    CHECK(paths(p.b.dev->onlineList()) == (std::set<std::string>{"Pictures/one.bin", "Pictures/sub/two.bin"}));
    const PullSummary s = p.b.sync();
    CHECK_EQ(s.fetched, uint64_t(0));
    CHECK(!fs::exists(p.b.root / "Pictures"));
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Pictures" / "one.bin") && fs::exists(p.a.root / "Pictures" / "sub" / "two.bin"));
    CHECK(!fs::exists(p.a.root / "Photos" / "one.bin"));
    CHECK(fs::exists(p.a.root / "Notes" / "n.txt"));
}

TEST(move_online_a_file_another_computer_changed_is_skipped_and_the_old_rule_stays) {
    Pair p("move_online_headmoved");
    const auto shown = listed(p.b, "Photos");
    writeFile(p.a.root / "Photos" / "one.bin", k3);  // another computer saves a new version after the list was made
    p.a.sync();
    auto r = p.b.dev->moveOnline("Photos", "Pictures", shown);
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(1));
    CHECK_EQ(r.value.skipped.size(), size_t(1));
    CHECK(r.value.skipped[0].path == "Photos/one.bin");
    CHECK(!r.value.ruleMoved);
    CHECK(p.b.dev->folderPolicy() == offRules({"Photos", "Pictures"}));  // C5b: the new rule is added, the old one stays
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Photos" / "one.bin"));
    CHECK(fs::exists(p.a.root / "Pictures" / "sub" / "two.bin"));
    CHECK(!fs::exists(p.a.root / "Photos" / "sub"));
}

TEST(move_online_a_name_the_drive_already_has_is_not_replaced) {
    Pair p("move_online_taken");
    writeFile(p.a.root / "Pictures" / "one.bin", k3);
    p.a.sync();
    p.b.sync();
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(1));
    CHECK_EQ(r.value.skipped.size(), size_t(1));
    CHECK(r.value.skipped[0].path == "Photos/one.bin");
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Photos" / "one.bin"));
    CHECK(fs::exists(p.a.root / "Pictures" / "one.bin"));
    CHECK(p.a.dev->publish().ok());
}

TEST(move_online_a_folder_with_files_on_this_computer_is_refused_and_writes_nothing) {
    Pair p("move_online_resident");
    CHECK(p.b.dev->setPolicy(FolderPolicy()).ok());
    p.b.sync();
    CHECK(fs::exists(p.b.root / "Photos" / "one.bin"));
    CHECK(p.b.dev->setPolicy(offRules({"Photos"})).ok());  // off again, but the files are on the disk
    const size_t before = ownBatches(p.mem, p.b.dev->id());
    auto r = p.b.dev->moveOnline("Photos", "Pictures", std::vector<OnlineDelete>());
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    CHECK_EQ(r.value.moved, uint64_t(0));
    CHECK_EQ(ownBatches(p.mem, p.b.dev->id()), before);
    CHECK(p.b.dev->folderPolicy() == offRules({"Photos"}));
}

TEST(move_online_is_refused_with_the_option_off_and_for_bad_names) {
    const fs::path base = freshDir("move_online_refused");
    MemStore mem;
    Node a(base, "A", mem), b(base, "B", mem);
    writeFile(a.root / "Photos" / "one.bin", k1);
    a.sync();
    b.sync();
    auto r = b.dev->moveOnline("Photos", "Pictures", std::vector<OnlineDelete>());
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    Pair p("move_online_names");
    for (const char *to : {"Photos/inside", "", "/abs", "Photos"}) {
        auto q = p.b.dev->moveOnline("Photos", to, listed(p.b, "Photos"));
        CHECK(q.ok());
        CHECK(!q.value.refused.empty());
    }
    CHECK(p.b.dev->folderPolicy() == offRules({"Photos"}));
}

TEST(move_online_a_folder_too_big_for_one_batch_is_refused) {
    Pair p("move_online_cap");
    p.b.options.changesPerBatch = 3;  // two files need four changes
    p.b.restart();
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK(!r.value.refused.empty());
    CHECK_EQ(r.value.moved, uint64_t(0));
}

TEST(move_online_a_stop_before_the_batch_writes_nothing_and_a_second_try_moves_everything) {
    Pair p("move_online_kill_before");
    const size_t before = ownBatches(p.mem, p.b.dev->id());
    p.b.dev->hooks.beforeMoveOnlineBatch = [] { return true; };
    const auto shown = listed(p.b, "Photos");
    auto r = p.b.dev->moveOnline("Photos", "Pictures", shown);
    CHECK(!r.ok() || r.value.moved == 0);
    CHECK_EQ(ownBatches(p.mem, p.b.dev->id()), before);
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Photos" / "one.bin"));
    p.b.restart();
    auto again = p.b.dev->moveOnline("Photos", "Pictures", shown);
    CHECK(again.ok());
    CHECK_EQ(again.value.moved, uint64_t(2));
    CHECK(again.value.ruleMoved);
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Pictures" / "sub" / "two.bin") && !fs::exists(p.a.root / "Photos" / "one.bin"));
}

TEST(move_online_a_stop_after_the_batch_leaves_the_move_whole_and_nothing_downloaded) {
    Pair p("move_online_kill_after");
    p.b.dev->hooks.afterMoveOnlineBatch = [] { return true; };
    const auto shown = listed(p.b, "Photos");
    auto r = p.b.dev->moveOnline("Photos", "Pictures", shown);
    CHECK(!r.ok());
    p.b.restart();
    const PullSummary s = p.b.sync();
    CHECK_EQ(s.fetched, uint64_t(0));  // the new rule was written first: Pictures is off, so nothing comes down
    CHECK(!fs::exists(p.b.root / "Pictures"));
    CHECK(p.b.dev->folderPolicy().ruleFor("Pictures/one.bin") == FolderRule::Off);
    CHECK(paths(p.b.dev->onlineList()) == (std::set<std::string>{"Pictures/one.bin", "Pictures/sub/two.bin"}));
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Pictures" / "one.bin") && !fs::exists(p.a.root / "Photos" / "one.bin"));
    auto again = p.b.dev->moveOnline("Photos", "Pictures", shown);  // (the old name has no files now)
    CHECK(again.ok());
    CHECK(!again.value.refused.empty());
}

TEST(move_online_into_a_kept_place_gets_an_off_rule_so_nothing_downloads) {
    Pair p("move_online_into_kept");
    auto r = p.b.dev->moveOnline("Photos", "Notes/Photos", listed(p.b, "Photos"));  // (Notes is kept: the default is keep)
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(2));
    CHECK(p.b.dev->folderPolicy().ruleFor("Notes/Photos/one.bin") == FolderRule::Off);
    const PullSummary s = p.b.sync();
    CHECK_EQ(s.fetched, uint64_t(0));
    CHECK(!fs::exists(p.b.root / "Notes" / "Photos"));
}

Bytes readWhole(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool skippedHas(const MoveOnlineResult &r, const std::string &path) {
    for (const OnlineMoveSkip &s : r.skipped)
        if (s.path == path && !s.reason.empty()) return true;
    return false;
}

// MUST 6: a destination with anything on this computer's disk (a file, or a folder), a record, or a parked name is skipped, with a reason.
TEST(move_online_a_destination_on_this_computers_disk_is_skipped_file_or_folder) {
    Pair p("move_online_dest_disk");
    writeFile(p.b.root / "Pictures" / "one.bin", k3);  // a file the person made, not yet published
    fs::create_directories(p.b.root / "Pictures" / "sub" / "two.bin");  // a folder at the other name
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(0));
    CHECK(skippedHas(r.value, "Photos/one.bin"));
    CHECK(skippedHas(r.value, "Photos/sub/two.bin"));
    CHECK(!r.value.ruleMoved);
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Photos" / "one.bin") && fs::exists(p.a.root / "Photos" / "sub" / "two.bin"));
}

TEST(move_online_a_destination_with_a_record_here_is_skipped) {
    Pair p("move_online_dest_record");
    writeFile(p.a.root / "Pictures" / "one.bin", k3);
    p.a.sync();
    p.b.sync();  // B has Pictures/one.bin on its disk and a record of it
    CHECK(fs::exists(p.b.root / "Pictures" / "one.bin"));
    writeFile(p.a.root / "Pictures" / "one.bin", k3);
    fs::remove(p.a.root / "Pictures" / "one.bin");
    p.a.sync();  // the drive no longer has the name; B has not pulled that
    fs::remove(p.b.root / "Pictures" / "one.bin");  // gone from B's disk by hand: only the record is left
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(1));
    CHECK(skippedHas(r.value, "Photos/one.bin"));
}

TEST(move_online_a_parked_destination_is_skipped) {
    Pair p("move_online_dest_parked");
    DeviceMoveAccess::park(*p.b.dev, "Pictures/one.bin");
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(1));
    CHECK(skippedHas(r.value, "Photos/one.bin"));
}

// MUST 7: a destination the Leave Out list matches is skipped; one under the person's own keep rule is still moved (the new name gets an off rule).
TEST(move_online_a_destination_on_the_leave_out_list_is_skipped_but_an_own_keep_rule_is_not) {
    {
        Pair p("move_online_dest_leaveout");
        p.b.dev->setLeaveOut({"Pictures"});  // (matches the new folder's name, not the old one's)
        auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
        CHECK(r.ok());
        CHECK_EQ(r.value.moved, uint64_t(0));
        CHECK(skippedHas(r.value, "Photos/one.bin") && skippedHas(r.value, "Photos/sub/two.bin"));
        p.a.sync();
        CHECK(fs::exists(p.a.root / "Photos" / "one.bin") && !fs::exists(p.a.root / "Pictures"));
    }
    {
        Pair p("move_online_dest_ownkeep");
        FolderPolicy keep = offRules({"Photos"});
        keep.byFolder["Pictures"] = FolderRule::Keep;
        CHECK(p.b.dev->setPolicy(keep).ok());
        auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
        CHECK(r.ok());
        CHECK_EQ(r.value.moved, uint64_t(2));
        CHECK(r.value.skipped.empty());
    }
}

// SHOULD 8: the old rule goes only when the drive has nothing left under the old folder; a rule below it that was not copied stays.
TEST(move_online_a_rule_below_the_old_folder_that_could_not_be_copied_stays) {
    Pair p("move_online_rule_below");
    FolderPolicy rules = offRules({"Photos"});
    rules.byFolder["Pictures"] = FolderRule::Off;      // the new place has a rule of its own: the rules below Photos are not copied
    rules.byFolder["Photos/deep"] = FolderRule::Keep;  // no file under it
    CHECK(p.b.dev->setPolicy(rules).ok());
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK(r.value.ruleMoved);
    CHECK(p.b.dev->folderPolicy().byFolder.count("Photos/deep") == 1);  // not erased: renameBlocked kept it from being copied
    CHECK(p.b.dev->folderPolicy().byFolder.count("Photos") == 0);
}

// SHOULD 8: with every file moved and nothing left under the old folder, its own rule goes even when the new name is covered by a rule above it
// (a rule that is not copied there, and need not be: the new name is off already).
TEST(move_online_the_old_folders_own_rule_goes_when_a_rule_above_the_new_name_covers_it) {
    Pair p("move_online_covered_new_name");
    CHECK(p.b.dev->setPolicy(offRules({"Photos", "Archive"})).ok());
    auto r = p.b.dev->moveOnline("Photos", "Archive/Photos", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(2));
    CHECK(r.value.ruleMoved);
    CHECK(p.b.dev->folderPolicy() == offRules({"Archive"}));
}

TEST(move_online_keeps_the_old_rule_when_another_computer_adds_a_file_under_it_meanwhile) {
    Pair p("move_online_late_file");
    p.b.dev->hooks.beforeMoveOnlineBatch = [&] {
        writeFile(p.a.root / "Photos" / "late.bin", k3);
        CHECK(p.a.dev->publish().ok());
        return false;
    };
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(2));
    CHECK(!r.value.ruleMoved);
    CHECK(p.b.dev->folderPolicy() == offRules({"Photos", "Pictures"}));
}

// SHOULD 9: the batch is durable and the snapshot save fails: the files are moved, and the result says so beside the error.
TEST(move_online_a_failed_save_after_the_batch_still_reports_the_files_moved) {
    Pair p("move_online_save_fails");
    p.b.dev->hooks.afterMoveOnlineBatch = [&] {
        chmod(p.b.state.c_str(), 0555);
        return false;
    };
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    chmod(p.b.state.c_str(), 0755);
    CHECK(!r.ok());
    CHECK_EQ(r.value.moved, uint64_t(2));
    p.b.restart();
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Pictures" / "one.bin") && !fs::exists(p.a.root / "Photos" / "one.bin"));
}

// C5a: another computer saves a new version between the check and the batch. The Delete is based on the old version, so it takes only that one:
// V2 stays at the old name, V1 is at the new one, nothing is lost.
TEST(move_online_a_head_that_moves_between_the_check_and_the_batch_loses_nothing) {
    Pair p("move_online_race_head");
    p.b.dev->hooks.beforeMoveOnlineBatch = [&] {
        writeFile(p.a.root / "Photos" / "one.bin", k3);  // V2
        CHECK(p.a.dev->publish().ok());
        return false;
    };
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(2));
    CHECK(!r.value.ruleMoved);  // a file is still under the old name
    p.b.sync();
    p.a.sync();
    CHECK(fs::exists(p.a.root / "Photos" / "one.bin") && readWhole(p.a.root / "Photos" / "one.bin") == k3);  // V2 at the old path
    CHECK(fs::exists(p.a.root / "Pictures" / "one.bin") && readWhole(p.a.root / "Pictures" / "one.bin") == k1);  // V1 at the new one
    CHECK(fs::exists(p.a.root / "Pictures" / "sub" / "two.bin") && readWhole(p.a.root / "Pictures" / "sub" / "two.bin") == k2);
    CHECK(!fs::exists(p.a.root / "Photos" / "sub"));
    CHECK(paths(p.b.dev->onlineList()).count("Photos/one.bin") == 1);  // still off here: Photos keeps its rule
}

// Another computer renames the same folder between the check and the batch. Both renames are on the drive: Photos is gone, the files are at both
// new names with the bytes they had (a visible second copy, nothing lost), and the Delete of the already deleted version changes nothing.
TEST(move_online_another_computer_renaming_the_same_folder_at_the_same_time_loses_nothing) {
    Pair p("move_online_race_rename");
    p.b.dev->hooks.beforeMoveOnlineBatch = [&] {
        fs::rename(p.a.root / "Photos", p.a.root / "Pictures2");
        CHECK(p.a.dev->publish().ok());
        return false;
    };
    auto r = p.b.dev->moveOnline("Photos", "Pictures", listed(p.b, "Photos"));
    CHECK(r.ok());
    CHECK_EQ(r.value.moved, uint64_t(2));
    p.b.sync();
    p.a.sync();
    p.b.sync();
    for (const char *dir : {"Pictures", "Pictures2"}) {
        CHECK(fs::exists(p.a.root / dir / "one.bin") && readWhole(p.a.root / dir / "one.bin") == k1);
        CHECK(fs::exists(p.a.root / dir / "sub" / "two.bin") && readWhole(p.a.root / dir / "sub" / "two.bin") == k2);
    }
    CHECK(!fs::exists(p.a.root / "Photos"));
    CHECK(fs::exists(p.a.root / "Notes" / "n.txt"));
    CHECK(p.a.dev->publish().ok());
    CHECK(fs::exists(p.a.root / "Pictures2" / "one.bin"));
    // On B both stay off and nothing downloads: B read A's rename while Photos still had its rule, so Pictures2 took it.
    CHECK(!fs::exists(p.b.root / "Pictures") && !fs::exists(p.b.root / "Pictures2"));
}
