// The Leave Out list: engine/leaveout.h, and what a device does with it. The rule that matters most: leaving a name out never
// deletes, moves, or changes anything, on this disk or in the drive.
#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include "check.h"
#include "device.h"
#include "export.h"
#include "history.h"
#include "journal.h"
#include "leaveout.h"
#include "memstore.h"
#include "platform.h"

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

constexpr int64_t kStart = 1900000000000ll;

Bytes bytesOf(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (auto &x : b) x = uint8_t(g());
    return b;
}

Bytes slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void put(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::hours(24) + std::chrono::seconds(++counter));
}

// Two computers, A and B, on one drive, and a clock the test moves. Each has its own Leave Out list.
struct Pair {
    fs::path base;
    MemStore mem;
    int64_t now = kStart;
    struct Comp {
        fs::path root, state;
        std::unique_ptr<Device> dev;
    } c[2];
    explicit Pair(const std::string &name, std::vector<std::string> listA = {}, std::vector<std::string> listB = {}) {
        base = fs::path(JD_TEST_TMP) / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        for (int i = 0; i < 2; ++i) {
            c[i].root = base / (i ? "b-folder" : "a-folder");
            c[i].state = base / (i ? "b-state" : "a-state");
            fs::create_directories(c[i].root);
            Device::Options o;
            o.reserveBytes = 1 << 20;
            o.displayName = i ? "Desktop" : "Laptop";
            o.packTarget = 64 * 1024;
            o.leaveOut = i ? listB : listA;
            c[i].dev.reset(new Device(mem, c[i].root, c[i].state, o));
            c[i].dev->hooks.clock = [this]() { return now; };
        }
    }
    ~Pair() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    Device &dev(int i) { return *c[i].dev; }
    const fs::path &root(int i) const { return c[i].root; }
    void tick(int64_t ms = 1000) { now += ms; }
    SyncSummary sync(int i) {
        auto r = dev(i).sync();
        CHECK(r.ok());
        return r.ok() ? r.value : SyncSummary();
    }
    void both() { sync(0); sync(1); sync(0); sync(1); }
    // Every change either computer ever journaled, of one kind.
    size_t journaled(Change::Kind kind) {
        size_t n = 0;
        JournalReader reader(mem);
        auto devs = reader.devices();
        CHECK(devs.ok());
        for (const DeviceId &d : devs.value) {
            auto got = reader.readAfter(d, 0);
            CHECK(got.ok());
            for (const Batch &b : got.value)
                for (const Change &ch : b.changes) n += ch.kind == kind;
        }
        return n;
    }
    size_t journaledFileChanges() { return journaled(Change::Put) + journaled(Change::Delete); }
    bool inDrive(int i, const std::string &path) { return dev(i).knownDriveState().files.count(path) != 0; }
};

std::set<std::string> filesUnder(const fs::path &root) {
    std::set<std::string> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) out.insert(fs::relative(it->path(), root).generic_string());
    return out;
}

size_t countWith(const fs::path &root, const Bytes &b) {
    size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file() && slurp(it->path()) == b) ++n;
    return n;
}

const std::vector<std::string> kTmp = {"*.tmp"};

}  // namespace

// ---- the matcher

TEST(leaveout_a_pattern_matches_one_name_with_star_and_question) {
    CHECK(LeaveOutList::matchOne("*.tmp", "a.tmp"));
    CHECK(LeaveOutList::matchOne("*.tmp", ".tmp"));
    CHECK(!LeaveOutList::matchOne("*.tmp", "a.tmp.txt"));
    CHECK(LeaveOutList::matchOne("~$*", "~$report.docx"));
    CHECK(!LeaveOutList::matchOne("~$*", "a~$"));
    CHECK(LeaveOutList::matchOne(".~lock.*#", ".~lock.a.odt#"));
    CHECK(!LeaveOutList::matchOne(".~lock.*#", ".~lock.a.odt"));
    CHECK(LeaveOutList::matchOne("a?c", "abc"));
    CHECK(!LeaveOutList::matchOne("a?c", "ac"));
    CHECK(!LeaveOutList::matchOne("a?c", "abbc"));
    CHECK(LeaveOutList::matchOne("a*b*c", "aXXbYYc"));
    CHECK(LeaveOutList::matchOne("a*b*c", "abc"));
    CHECK(!LeaveOutList::matchOne("a*b*c", "aXXbYY"));
    CHECK(LeaveOutList::matchOne("Thumbs.db", "Thumbs.db"));
    // Everything else is itself: no brackets, no escapes, no regular expressions.
    CHECK(LeaveOutList::matchOne("a[1].txt", "a[1].txt"));
    CHECK(!LeaveOutList::matchOne("a[1].txt", "a1.txt"));
    CHECK(!LeaveOutList::matchOne("a.b", "aXb"));
    CHECK(LeaveOutList::matchOne("(x)+", "(x)+"));
    // A question mark is one character, not one byte.
    CHECK(LeaveOutList::matchOne("caf?", "caf\xC3\xA9"));
    CHECK(!LeaveOutList::matchOne("caf??", "caf\xC3\xA9"));
    // A long run of stars and near misses takes no longer than the sizes allow (and gives the right answer).
    CHECK(!LeaveOutList::matchOne("*a*a*a*a*a*a*a*a*a*a*b", std::string(250, 'a')));
    CHECK(LeaveOutList::matchOne("*a*a*a*a*a*a*a*a*a*a*b", std::string(250, 'a') + "b"));
}

TEST(leaveout_matching_ignores_letter_case) {
    CHECK(LeaveOutList::matchOne("thumbs.db", "THUMBS.DB"));
    CHECK(LeaveOutList::matchOne("*.TMP", "report.tmp"));
    CHECK(LeaveOutList::matchOne("Node_Modules", "node_modules"));
    // Latin letters with marks, Greek, and Cyrillic fold; so does the capital of a pair written with two bytes.
    CHECK(LeaveOutList::matchOne("caf\xC3\xA9", "CAF\xC3\x89"));            // é and É
    CHECK(LeaveOutList::matchOne("\xC3\xBC" "ber*", "\xC3\x9C" "BER.tmp"));  // ü and Ü
    CHECK(LeaveOutList::matchOne("\xCE\xB1\xCE\xB2\xCE\xB3", "\xCE\x91\xCE\x92\xCE\x93"));  // αβγ and ΑΒΓ
    CHECK(LeaveOutList::matchOne("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82", "\xD0\x9F\xD0\xA0\xD0\x98\xD0\x92\xD0\x95\xD0\xA2"));  // привет
    CHECK(LeaveOutList::matchOne("\xC5\x82\xC3\xB3" "d\xC5\xBA", "\xC5\x81\xC3\x93" "D\xC5\xB9"));  // Latin Extended-A: łódź
    // Letters of another script match only themselves; a different letter never matches.
    CHECK(LeaveOutList::matchOne("\xE6\x97\xA5\xE6\x9C\xAC", "\xE6\x97\xA5\xE6\x9C\xAC"));
    CHECK(!LeaveOutList::matchOne("a", "b"));
    CHECK(!LeaveOutList::matchOne("\xC3\xA9", "e"));
    // A name that is not valid UTF-8 can still match by its bytes.
    CHECK(LeaveOutList::matchOne("a\xFF" "b*", "A\xFF" "bc"));
}

TEST(leaveout_refuses_a_pattern_that_breaks_a_limit_and_says_why) {
    CHECK(LeaveOutList::check("*.tmp") == LeaveOutFault::None);
    CHECK(LeaveOutList::check("") == LeaveOutFault::Empty);
    CHECK(LeaveOutList::check(std::string(100, 'a')) == LeaveOutFault::None);
    CHECK(LeaveOutList::check(std::string(101, 'a')) == LeaveOutFault::TooLong);
    CHECK(LeaveOutList::check("a/b") == LeaveOutFault::HasSlash);
    CHECK(LeaveOutList::check("/") == LeaveOutFault::HasSlash);
    CHECK(LeaveOutList::check("a\\b") == LeaveOutFault::HasBackslash);
    CHECK(LeaveOutList::check("a\tb") == LeaveOutFault::HasControl);
    CHECK(LeaveOutList::check(std::string("a\0b", 3)) == LeaveOutFault::HasControl);
    CHECK(LeaveOutList::check("a\nb") == LeaveOutFault::HasControl);
    CHECK(LeaveOutList::check("a\x7F") == LeaveOutFault::HasControl);
    CHECK(LeaveOutList::check("a\xFF") == LeaveOutFault::NotText);
    // A pattern that would leave out every name is refused: after repeated stars are collapsed it must hold a character that
    // is neither `*` nor `?`.
    CHECK(LeaveOutList::check("*") == LeaveOutFault::OnlyWildcards);
    CHECK(LeaveOutList::check("**") == LeaveOutFault::OnlyWildcards);
    CHECK(LeaveOutList::check("*?*") == LeaveOutFault::OnlyWildcards);
    CHECK(LeaveOutList::check("?") == LeaveOutFault::OnlyWildcards);
    CHECK(LeaveOutList::check("*.*") == LeaveOutFault::None);
    CHECK(LeaveOutList::check("*a*") == LeaveOutFault::None);
    // Every fault has words.
    for (LeaveOutFault f : {LeaveOutFault::Empty, LeaveOutFault::TooLong, LeaveOutFault::HasSlash, LeaveOutFault::HasBackslash,
                            LeaveOutFault::HasControl, LeaveOutFault::NotText, LeaveOutFault::OnlyWildcards})
        CHECK(std::string(leaveOutFaultText(f)).size() > 10);
    // A list takes at most 200 patterns and ignores the invalid ones.
    std::vector<std::string> many;
    for (int i = 0; i < 205; ++i) many.push_back("n" + std::to_string(i) + ".x");
    many.push_back("*");
    LeaveOutList l(many);
    CHECK_EQ(l.patterns().size(), kLeaveOutMaxPatterns);
    CHECK(l.matches("n199.x"));
    CHECK(!l.matches("n200.x"));
    LeaveOutList bad({"*", "a/b", "ok.tmp"});
    CHECK_EQ(bad.patterns().size(), size_t(1));
    CHECK(LeaveOutList::contains({"Thumbs.db"}, "THUMBS.DB"));
    CHECK(!LeaveOutList::contains({"Thumbs.db"}, "thumbs.dbx"));
}

TEST(leaveout_the_defaults_are_the_seven_names) {
    const std::vector<std::string> want = {"*.tmp", "~$*", ".~lock.*#", "Thumbs.db", "desktop.ini", ".DS_Store", "node_modules"};
    CHECK(LeaveOutList::defaults() == want);
    for (const std::string &p : want) CHECK(LeaveOutList::check(p) == LeaveOutFault::None);
    LeaveOutList l(LeaveOutList::defaults());
    CHECK(l.matches("x.TMP"));
    CHECK(l.matches("~$a.docx"));
    CHECK(l.matches(".~lock.a.odt#"));
    CHECK(l.matches("thumbs.db"));
    CHECK(l.matches("Desktop.ini"));
    CHECK(l.matches(".ds_store"));
    CHECK(l.matches("node_modules"));
    CHECK(!l.matches("notes.txt"));
    // The engine's own reserved names are handled as before, and are not on the list.
    for (const std::string &p : want) CHECK(p.compare(0, 4, ".jd-") != 0);
}

TEST(leaveout_a_path_is_left_out_when_any_of_its_names_matches) {
    LeaveOutList l(std::vector<std::string>{"*.tmp", "node_modules"});
    CHECK(l.matchesPath("a.tmp"));
    CHECK(l.matchesPath("d/e/a.tmp"));
    CHECK(l.matchesPath("web/node_modules/x/y.js"));
    CHECK(l.matchesPath("node_modules"));
    CHECK(l.matchesPath("dir.tmp/inner.txt"));
    CHECK(!l.matchesPath("web/src/y.js"));
    CHECK(!l.matchesPath("a.tmp.d/y.js"));
    CHECK(!LeaveOutList().matchesPath("anything/at/all"));
}

// ---- R3a: a left-out file is not uploaded, and nothing sync does changes it

TEST(leaveout_a_left_out_file_is_not_uploaded_and_is_never_touched) {
    Pair p("lo_a", kTmp);
    put(p.root(0) / "keep.txt", bytesOf(1, 3000));
    put(p.root(0) / "x.tmp", bytesOf(2, 3000));
    put(p.root(0) / "d/y.tmp", bytesOf(3, 3000));
    const SyncSummary s = p.sync(0);
    CHECK(p.inDrive(0, "keep.txt"));
    CHECK(!p.inDrive(0, "x.tmp"));
    CHECK(!p.inDrive(0, "d/y.tmp"));
    CHECK_EQ(s.published.skippedLeftOut, uint64_t(2));
    CHECK_EQ(s.published.skipped, uint64_t(0));
    CHECK_EQ(s.published.putsJournaled, uint64_t(1));
    p.both();
    CHECK(filesUnder(p.root(1)) == std::set<std::string>({"keep.txt"}));
    // Editing, deleting, and recreating a left-out file journals nothing.
    const size_t before = p.journaledFileChanges();
    put(p.root(0) / "x.tmp", bytesOf(4, 4000));
    fs::remove(p.root(0) / "d/y.tmp");
    p.both();
    CHECK_EQ(p.journaledFileChanges(), before);
    CHECK(slurp(p.root(0) / "x.tmp") == bytesOf(4, 4000));
    CHECK(!p.inDrive(1, "x.tmp"));
}

// ---- R3b: a pattern added after a file was synced makes this computer stop looking, and nothing is deleted

TEST(leaveout_a_pattern_added_later_journals_no_delete_and_the_drive_keeps_the_file) {
    Pair p("lo_b");
    put(p.root(0) / "s.tmp", bytesOf(10, 5000));
    put(p.root(0) / "keep.txt", bytesOf(11, 2000));
    p.both();
    CHECK(fs::exists(p.root(1) / "s.tmp"));
    CHECK_EQ(p.journaled(Change::Delete), size_t(0));
    p.dev(0).setLeaveOut(kTmp);
    // The file is edited, then deleted, on the computer that now leaves it out.
    p.tick();
    put(p.root(0) / "s.tmp", bytesOf(12, 5100));
    const size_t puts = p.journaled(Change::Put);
    p.both();
    CHECK_EQ(p.journaled(Change::Put), puts);
    fs::remove(p.root(0) / "s.tmp");
    const SyncSummary s = p.sync(0);
    p.both();
    CHECK_EQ(s.published.deletesJournaled, uint64_t(0));
    CHECK_EQ(p.journaled(Change::Delete), size_t(0));
    CHECK(p.inDrive(0, "s.tmp"));
    CHECK(p.inDrive(1, "s.tmp"));
    CHECK(slurp(p.root(1) / "s.tmp") == bytesOf(10, 5000));   // the other computer keeps its copy, as it was
    // And with the file still on this disk: it simply stays, unchanged, and is not uploaded again.
    Pair q("lo_b2");
    put(q.root(0) / "s.tmp", bytesOf(13, 5000));
    q.both();
    q.dev(0).setLeaveOut(kTmp);
    q.both();
    CHECK(slurp(q.root(0) / "s.tmp") == bytesOf(13, 5000));
    CHECK_EQ(q.journaled(Change::Delete), size_t(0));
    CHECK(q.inDrive(1, "s.tmp"));
}

// ---- R3c: a drive file whose name is on the list is not downloaded; a delete or rename of it does nothing here

TEST(leaveout_a_drive_file_with_a_left_out_name_is_not_downloaded_and_its_delete_does_nothing) {
    Pair p("lo_c", kTmp);
    put(p.root(1) / "keep.txt", bytesOf(20, 2000));
    put(p.root(1) / "x.tmp", bytesOf(21, 2000));
    put(p.root(1) / "d/y.tmp", bytesOf(22, 2000));
    put(p.root(0) / "x.tmp", bytesOf(23, 2500));   // this computer's own file at the same name: never replaced
    p.both();
    CHECK(p.inDrive(1, "x.tmp"));
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"keep.txt", "x.tmp"}));
    CHECK(!fs::exists(p.root(0) / "d"));
    CHECK(slurp(p.root(0) / "x.tmp") == bytesOf(23, 2500));
    CHECK(p.inDrive(0, "x.tmp"));
    // Another computer deletes and renames them: nothing happens here.
    p.tick();
    fs::remove(p.root(1) / "x.tmp");
    fs::rename(p.root(1) / "d/y.tmp", p.root(1) / "d/z.tmp");
    p.both();
    CHECK(!p.inDrive(0, "x.tmp"));
    CHECK(slurp(p.root(0) / "x.tmp") == bytesOf(23, 2500));
    CHECK(!fs::exists(p.root(0) / "d"));
    CHECK_EQ(p.journaled(Change::Delete) >= 2, true);   // B's own deletes are in the drive; A wrote none of them
    // A file this computer synced before the name was on its list is not removed by another's delete either.
    Pair q("lo_c2");
    put(q.root(0) / "s.tmp", bytesOf(24, 3000));
    q.both();
    q.dev(1).setLeaveOut(kTmp);
    q.tick();
    fs::remove(q.root(0) / "s.tmp");
    q.both();
    CHECK(!q.inDrive(1, "s.tmp"));
    CHECK(slurp(q.root(1) / "s.tmp") == bytesOf(24, 3000));
}

// ---- R3d: a folder another computer deleted stays here while it holds left-out files

TEST(leaveout_a_deleted_folder_stays_while_it_holds_left_out_files) {
    Pair p("lo_d", kTmp);
    put(p.root(0) / "proj/a.txt", bytesOf(30, 2000));
    put(p.root(0) / "proj/sub/b.txt", bytesOf(31, 2000));
    p.both();
    CHECK(fs::exists(p.root(1) / "proj/sub/b.txt"));
    put(p.root(0) / "proj/scratch.tmp", bytesOf(32, 100));
    put(p.root(0) / "proj/sub/more.tmp", bytesOf(33, 100));
    p.both();
    p.tick();
    fs::remove_all(p.root(1) / "proj");
    p.both();
    p.both();
    // The synced files are gone as usual; the folders that hold left-out files stay, with them, and nothing else appeared.
    CHECK(!fs::exists(p.root(0) / "proj/a.txt"));
    CHECK(!fs::exists(p.root(0) / "proj/sub/b.txt"));
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"proj/scratch.tmp", "proj/sub/more.tmp"}));
    CHECK(slurp(p.root(0) / "proj/scratch.tmp") == bytesOf(32, 100));
    // No conflict copy, and no delete was undone: the drive does not have the folder, and this computer did not journal it back.
    const State s = p.dev(1).knownDriveState();
    CHECK(s.files.empty());
    CHECK(!s.folders.count("proj"));
    CHECK(!s.folders.count("proj/sub"));
    CHECK(!fs::exists(p.root(1) / "proj"));
    CHECK_EQ(p.journaled(Change::Folder), size_t(0));
    // When the left-out files are gone, the empty folders go at the next pull.
    fs::remove(p.root(0) / "proj/scratch.tmp");
    fs::remove(p.root(0) / "proj/sub/more.tmp");
    p.both();
    CHECK(!fs::exists(p.root(0) / "proj"));
}

// ---- R3e: a pattern removed later treats matching files as ordinary new or changed files

TEST(leaveout_a_pattern_removed_later_uploads_the_matching_files) {
    Pair p("lo_e", kTmp);
    put(p.root(0) / "n.tmp", bytesOf(40, 3000));
    put(p.root(0) / "w/m.tmp", bytesOf(41, 3000));
    p.both();
    CHECK(!p.inDrive(0, "n.tmp"));
    p.dev(0).setLeaveOut({});
    p.both();
    CHECK(p.inDrive(1, "n.tmp"));
    CHECK(p.inDrive(1, "w/m.tmp"));
    CHECK(slurp(p.root(1) / "n.tmp") == bytesOf(40, 3000));
    CHECK(slurp(p.root(1) / "w/m.tmp") == bytesOf(41, 3000));
    CHECK(slurp(p.root(0) / "n.tmp") == bytesOf(40, 3000));
}

TEST(leaveout_a_pattern_removed_later_with_a_different_drive_version_keeps_both_by_the_ordinary_rules) {
    Pair p("lo_e2", kTmp);
    const Bytes mine = bytesOf(50, 3000), theirs = bytesOf(51, 3500);
    put(p.root(1) / "n.tmp", theirs);
    put(p.root(0) / "n.tmp", mine);
    p.both();
    CHECK(slurp(p.root(0) / "n.tmp") == mine);   // left out: not replaced
    CHECK(p.inDrive(1, "n.tmp"));
    p.dev(0).setLeaveOut({});
    p.both();
    p.both();
    // Nothing was overwritten silently: both versions exist on both computers (one under a conflict name).
    for (int i = 0; i < 2; ++i) {
        CHECK_EQ(countWith(p.root(i), mine), size_t(1));
        CHECK_EQ(countWith(p.root(i), theirs), size_t(1));
    }
    CHECK_EQ(filesUnder(p.root(0)).size(), size_t(2));
}

// ---- a folder whose name matches leaves out everything beneath it

TEST(leaveout_a_folder_pattern_leaves_out_a_deep_tree_in_both_directions) {
    Pair p("lo_deep", {"node_modules"});
    put(p.root(0) / "web/src/app.js", bytesOf(60, 1000));
    put(p.root(0) / "web/node_modules/a/b/c/d.js", bytesOf(61, 1000));
    put(p.root(0) / "web/node_modules/e.js", bytesOf(62, 1000));
    put(p.root(1) / "web/lib/node_modules/q/r.js", bytesOf(63, 1000));
    put(p.root(1) / "web/lib/ok.js", bytesOf(64, 1000));
    const SyncSummary s = p.sync(0);
    CHECK_EQ(s.published.skippedLeftOut, uint64_t(1));   // the folder, once
    p.both();
    p.both();
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"web/src/app.js", "web/node_modules/a/b/c/d.js", "web/node_modules/e.js",
                                                          "web/lib/ok.js"}));
    CHECK(!fs::exists(p.root(0) / "web/lib/node_modules"));
    CHECK(p.inDrive(1, "web/lib/node_modules/q/r.js"));     // B has no list: its tree went up
    CHECK(!p.inDrive(1, "web/node_modules/a/b/c/d.js"));
    CHECK(!p.inDrive(1, "web/node_modules/e.js"));
    CHECK(p.inDrive(1, "web/src/app.js"));
    CHECK(p.dev(0).knownDriveState().folders.count("web/node_modules") == 0);
    // Deleting the folder on this disk deletes nothing in the drive.
    fs::remove_all(p.root(0) / "web/node_modules");
    p.both();
    CHECK_EQ(p.journaled(Change::Delete), size_t(0));
}

// ---- R4: history lists matching files and refuses to restore them here; Restore to a Day skips and counts them

TEST(leaveout_history_lists_a_left_out_file_but_will_not_restore_it_here) {
    Pair p("lo_hist", {}, kTmp);
    p.dev(1).hooks.clock = [&p]() { return p.now; };
    put(p.root(0) / "x.tmp", bytesOf(70, 3000));
    put(p.root(0) / "ok.txt", bytesOf(71, 3000));
    p.sync(0);
    p.tick(5000);
    put(p.root(0) / "x.tmp", bytesOf(72, 3100));
    put(p.root(0) / "gone.tmp", bytesOf(73, 3000));
    p.sync(0);
    p.tick(5000);
    fs::remove(p.root(0) / "gone.tmp");
    p.sync(0);
    p.both();
    CHECK(!fs::exists(p.root(1) / "x.tmp"));
    History h(p.dev(1));
    auto v = h.versions("x.tmp", 0, 100);
    CHECK(v.ok());
    CHECK_EQ(v.value.items.size(), size_t(2));
    auto del = h.deleted("", DeletedCursor(), 100);
    CHECK(del.ok());
    bool listed = false;
    for (const auto &d : del.value.items) listed = listed || d.path == "gone.tmp";
    CHECK(listed);
    if (v.value.items.size() < 2) return;
    RestoreOutcome o = h.restoreVersion("x.tmp", v.value.items[1].id);
    CHECK(o.result == RestoreResult::LeftOut);
    CHECK(!fs::exists(p.root(1) / "x.tmp"));
    RestoreOutcome o2 = h.restoreDeleted("gone.tmp");
    CHECK(o2.result == RestoreResult::LeftOut);
    CHECK(!fs::exists(p.root(1) / "gone.tmp"));
    // Not under another name either, and the folder restore counts them.
    CHECK(h.restoreVersion("x.tmp", v.value.items[1].id, "other.txt").result == RestoreResult::LeftOut);
    FolderRestore f = h.restoreDeletedFolder("");
    CHECK_EQ(f.leftOut, uint64_t(1));
    CHECK_EQ(f.restored, uint64_t(0));
    CHECK_EQ(f.otherFailures, uint64_t(0));
    CHECK(!fs::exists(p.root(1) / "gone.tmp"));
    // A file whose name is not on the list restores as always.
    p.dev(1).setLeaveOut({});
    CHECK(h.restoreDeleted("gone.tmp").result == RestoreResult::Restored);
}

TEST(leaveout_restore_to_a_day_skips_left_out_files_both_ways_and_counts_them) {
    Pair p("lo_day");
    put(p.root(0) / "a.txt", bytesOf(80, 3000));
    put(p.root(0) / "back.tmp", bytesOf(81, 3000));
    put(p.root(0) / "gone.tmp", bytesOf(82, 3000));
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "a.txt", bytesOf(83, 3100));
    put(p.root(0) / "back.tmp", bytesOf(84, 3100));    // goes back
    fs::remove(p.root(0) / "gone.tmp");                // comes back
    put(p.root(0) / "new.tmp", bytesOf(85, 3000));     // newer
    put(p.root(0) / "new.txt", bytesOf(86, 3000));     // newer, not left out
    p.both();
    CHECK(fs::exists(p.root(1) / "new.tmp"));
    p.dev(1).setLeaveOut(kTmp);   // from now on this computer leaves them out; it holds them, synced
    History h(p.dev(1));
    auto plan = h.diffAsOf(then, "", false, nullptr);
    CHECK(plan.ok());
    CHECK_EQ(plan.value.goBackFiles, uint64_t(1));
    CHECK_EQ(plan.value.bringBackFiles, uint64_t(0));
    CHECK_EQ(plan.value.newerFiles, uint64_t(1));
    CHECK_EQ(plan.value.leftOutFiles, uint64_t(3));
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore r = h.applyAsOf(then, "", ao);
    CHECK(r.status.ok());
    CHECK_EQ(r.restored, uint64_t(1));
    CHECK_EQ(r.movedToDeleted, uint64_t(1));
    CHECK_EQ(r.newerKept, uint64_t(0));
    CHECK_EQ(r.leftOut, uint64_t(3));
    CHECK_EQ(r.otherFailures, uint64_t(0));
    CHECK(slurp(p.root(1) / "a.txt") == bytesOf(80, 3000));
    CHECK(!fs::exists(p.root(1) / "new.txt"));
    // Not brought back, not replaced, and not taken out as newer: this computer's files are as they were.
    CHECK(slurp(p.root(1) / "back.tmp") == bytesOf(84, 3100));
    CHECK(slurp(p.root(1) / "new.tmp") == bytesOf(85, 3000));
    CHECK(!fs::exists(p.root(1) / "gone.tmp"));
    p.both();
    CHECK(p.inDrive(0, "new.tmp"));
}

// ---- export ignores the list: it exports the drive

TEST(leaveout_export_writes_every_file_of_the_drive_whatever_the_list_says) {
    // A computer without a list put these in the drive.
    Pair q("lo_export_src");
    put(q.root(0) / "keep.txt", bytesOf(90, 2000));
    put(q.root(0) / "x.tmp", bytesOf(91, 2000));
    put(q.root(0) / "node_modules/n.js", bytesOf(92, 2000));
    q.sync(0);
    q.dev(1).setLeaveOut({"*.tmp", "node_modules"});
    q.sync(1);
    CHECK(!fs::exists(q.root(1) / "x.tmp"));
    const fs::path dest = q.base / "out";
    ExportOptions o;
    o.driveId = "test-drive";
    ExportResult x = exportDrive(q.dev(1), dest, o, ExportControl());
    CHECK(x.status.ok());
    CHECK(slurp(dest / "x.tmp") == bytesOf(91, 2000));
    CHECK(slurp(dest / "node_modules/n.js") == bytesOf(92, 2000));
    CHECK(slurp(dest / "keep.txt") == bytesOf(90, 2000));
}
