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
    // The program on computer i starts again (same folder, same state folder) with this list.
    void restart(int i, const std::vector<std::string> &list) {
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = i ? "Desktop" : "Laptop";
        o.packTarget = 64 * 1024;
        o.leaveOut = list;
        c[i].dev.reset(new Device(mem, c[i].root, c[i].state, o));
        c[i].dev->hooks.clock = [this]() { return now; };
    }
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
    // The changes of one kind that computer i itself journaled.
    size_t journaledBy(int i, Change::Kind kind) {
        size_t n = 0;
        JournalReader reader(mem);
        auto got = reader.readAfter(dev(i).id(), 0);
        CHECK(got.ok());
        if (!got.ok()) return 0;
        for (const Batch &b : got.value)
            for (const Change &ch : b.changes) n += ch.kind == kind;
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
    // The micro sign (U+00B5) and the Greek mu (U+03BC, and the capital U+039C) are one letter once folded.
    CHECK(LeaveOutList::matchOne("\xC2\xB5" "m*", "\xCE\xBC" "M.tmp"));
    CHECK(LeaveOutList::matchOne("\xCE\x9C" "x", "\xC2\xB5" "X"));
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
    // What a list does not take is not lost without a word: the list names each one and says why.
    CHECK_EQ(bad.refused().size(), size_t(2));
    if (bad.refused().size() == 2) {
        CHECK(bad.refused()[0].pattern == "*" && bad.refused()[0].fault == LeaveOutFault::OnlyWildcards);
        CHECK(bad.refused()[1].pattern == "a/b" && bad.refused()[1].fault == LeaveOutFault::HasSlash);
    }
    CHECK_EQ(l.refused().size(), size_t(6));   // five over the limit, and the star after them
    if (l.refused().size() == 6) {
        CHECK(l.refused()[0].overLimit && l.refused()[0].pattern == "n200.x");
        CHECK(l.refused()[5].overLimit && l.refused()[5].pattern == "*");   // over the limit, so never checked
    }
    CHECK(LeaveOutList(std::vector<std::string>{"a.tmp"}).refused().empty());
    CHECK(LeaveOutList::contains({"Thumbs.db"}, "THUMBS.DB"));
    CHECK(!LeaveOutList::contains({"Thumbs.db"}, "thumbs.dbx"));
}

TEST(leaveout_a_list_folds_each_pattern_once_and_scans_many_names_fast) {
    std::vector<std::string> pats;
    for (int i = 0; i < 200; ++i) pats.push_back("Pat" + std::to_string(i) + "*.Ext" + std::to_string(i));
    const uint64_t before = LeaveOutList::patternFolds();
    LeaveOutList l(pats);
    CHECK_EQ(l.patterns().size(), size_t(200));
    size_t hits = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 20000; ++i) {
        hits += l.matches("name" + std::to_string(i) + ".txt");
        hits += l.matchesPath("dir/sub" + std::to_string(i % 50) + "/file" + std::to_string(i) + ".bin");
    }
    hits += l.matches("PAT7 x.ext7") + l.matchesPath("a/b/pat199.EXT199/c.txt");
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK_EQ(hits, size_t(2));
    CHECK_EQ(LeaveOutList::patternFolds() - before, uint64_t(200));   // folded when the list was made, never again
    CHECK(secs < 20.0);   // a very loose sanity bound; the counter above is the real check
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
    CHECK_EQ(p.journaledBy(0, Change::Delete), size_t(0));   // A wrote no delete
    CHECK(p.journaledBy(1, Change::Delete) >= 2);            // B's own deletes are in the drive
    // A file this computer synced before the name was on its list is not removed by another's delete either.
    Pair q("lo_c2");
    put(q.root(0) / "s.tmp", bytesOf(24, 3000));
    put(q.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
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
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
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
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"proj/scratch.tmp", "proj/sub/more.tmp", "zz-keep.txt"}));
    CHECK(slurp(p.root(0) / "proj/scratch.tmp") == bytesOf(32, 100));
    // No conflict copy, and no delete was undone: the drive does not have the folder, and this computer did not journal it back.
    const State s = p.dev(1).knownDriveState();
    CHECK_EQ(s.files.size(), size_t(1));  // (zz-keep.txt)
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

// ---- R3e again: a file that was synced, then left out, then taken off the list is still known as a synced version

const std::vector<std::string> kDat = {"*.dat"};

TEST(leaveout_a_synced_left_out_unchanged_file_is_updated_by_an_ordinary_pull_when_back) {
    Pair p("lo_park1");
    const Bytes v1 = bytesOf(100, 3000), v2 = bytesOf(101, 3300);
    put(p.root(0) / "x.dat", v1);
    p.both();
    CHECK(slurp(p.root(1) / "x.dat") == v1);
    p.dev(0).setLeaveOut(kDat);
    p.sync(0);
    p.tick();
    put(p.root(1) / "x.dat", v2);   // B edits it in the drive; A leaves it out and does not see it
    p.both();
    CHECK(slurp(p.root(0) / "x.dat") == v1);
    p.dev(0).setLeaveOut({});
    p.both();
    p.both();
    CHECK(slurp(p.root(0) / "x.dat") == v2);
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"x.dat"}));   // no conflict copy
    CHECK(filesUnder(p.root(1)) == std::set<std::string>({"x.dat"}));
    CHECK(slurp(p.root(1) / "x.dat") == v2);
    CHECK_EQ(p.journaled(Change::Delete), size_t(0));
    CHECK_EQ(p.journaled(Change::Put), size_t(2));   // A's first, B's edit: A put nothing more
}

TEST(leaveout_a_synced_left_out_file_edited_meanwhile_is_an_ordinary_edit_when_back) {
    Pair p("lo_park2");
    const Bytes v1 = bytesOf(102, 3000), v3 = bytesOf(103, 3200);
    put(p.root(0) / "x.dat", v1);
    p.both();
    p.dev(0).setLeaveOut(kDat);
    p.sync(0);
    p.tick();
    put(p.root(0) / "x.dat", v3);
    p.both();
    CHECK_EQ(p.journaled(Change::Put), size_t(1));   // left out: not uploaded
    p.dev(0).setLeaveOut({});
    p.both();
    p.both();
    CHECK_EQ(p.journaled(Change::Put), size_t(2));
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"x.dat"}));   // an edit of the synced version, not a conflict
    CHECK(filesUnder(p.root(1)) == std::set<std::string>({"x.dat"}));
    CHECK(slurp(p.root(1) / "x.dat") == v3);
}

TEST(leaveout_a_synced_left_out_file_deleted_meanwhile_is_not_a_delete_when_back) {
    Pair p("lo_park3");
    const Bytes v1 = bytesOf(104, 3000);
    put(p.root(0) / "x.dat", v1);
    p.both();
    p.dev(0).setLeaveOut(kDat);
    p.sync(0);
    p.tick();
    fs::remove(p.root(0) / "x.dat");
    p.both();
    p.dev(0).setLeaveOut({});
    const SyncSummary s = p.sync(0);
    p.both();
    // Leaving out never deletes: the drive's file comes back down as an ordinary download.
    CHECK_EQ(s.published.deletesJournaled, uint64_t(0));
    CHECK_EQ(p.journaled(Change::Delete), size_t(0));
    CHECK(slurp(p.root(0) / "x.dat") == v1);
    CHECK(p.inDrive(1, "x.dat"));
    CHECK(slurp(p.root(1) / "x.dat") == v1);
}

TEST(leaveout_a_parked_file_that_became_a_folder_is_dropped_without_a_delete) {
    Pair p("lo_park4");
    put(p.root(0) / "x.dat", bytesOf(105, 3000));
    p.both();
    p.dev(0).setLeaveOut(kDat);
    p.sync(0);
    fs::remove(p.root(0) / "x.dat");
    put(p.root(0) / "x.dat/inner.txt", bytesOf(106, 1000));
    p.dev(0).setLeaveOut({});
    p.both();
    p.both();
    CHECK(slurp(p.root(0) / "x.dat/inner.txt") == bytesOf(106, 1000));
    CHECK(p.inDrive(1, "x.dat/inner.txt") || p.inDrive(1, "x.dat"));   // nothing was lost
}

TEST(leaveout_a_parked_file_survives_the_program_starting_again) {
    Pair p("lo_park5");
    const Bytes v1 = bytesOf(107, 3000), v2 = bytesOf(108, 3300);
    put(p.root(0) / "x.dat", v1);
    p.both();
    p.dev(0).setLeaveOut(kDat);
    p.sync(0);
    p.tick();
    put(p.root(1) / "x.dat", v2);
    p.both();
    p.restart(0, kDat);   // parked, saved, and the program starts again with the list still in force
    p.both();
    CHECK(slurp(p.root(0) / "x.dat") == v1);
    p.restart(0, {});     // and again, with the name off the list
    p.both();
    p.both();
    CHECK(slurp(p.root(0) / "x.dat") == v2);
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"x.dat"}));
    CHECK_EQ(p.journaled(Change::Put), size_t(2));
    CHECK_EQ(p.journaled(Change::Delete), size_t(0));
}

// ---- a folder that holds only left-out files stands where the drive has a file of that name

TEST(leaveout_a_drive_file_blocked_by_a_folder_of_left_out_files_is_reported) {
    Pair p("lo_block", kTmp);
    put(p.root(0) / "x/scratch.tmp", bytesOf(110, 500));
    put(p.root(1) / "x", bytesOf(111, 800));   // a FILE named x on the drive
    p.sync(1);
    PullSummary got;
    for (int i = 0; i < 2; ++i) {
        auto r = p.dev(0).sync();
        CHECK(r.ok());
        if (r.ok()) got = r.value.pulled;
    }
    CHECK(slurp(p.root(0) / "x/scratch.tmp") == bytesOf(110, 500));   // nothing of ours is touched
    CHECK_EQ(got.waiting, uint64_t(1));
    CHECK_EQ(got.blockedByLeftOut.size(), size_t(1));
    if (got.blockedByLeftOut.size() == 1) CHECK(got.blockedByLeftOut[0] == "x");
    // A folder that holds a file that is not left out is an ordinary conflict of a folder and a file: not reported as this.
    put(p.root(0) / "y/keep.txt", bytesOf(112, 500));
    put(p.root(1) / "y", bytesOf(113, 800));
    p.sync(1);
    auto r = p.dev(0).sync();
    CHECK(r.ok());
    if (r.ok()) {
        const auto &b = r.value.pulled.blockedByLeftOut;
        CHECK(std::find(b.begin(), b.end(), "y") == b.end());
    }
}

// ---- more of what the lead asked for: restore with removeNewer, a case pair, a folder rename, and kills

TEST(leaveout_restore_to_a_day_with_remove_newer_keeps_a_folder_that_holds_left_out_files) {
    Pair p("lo_day2");
    put(p.root(0) / "a.txt", bytesOf(120, 3000));
    p.sync(0);
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    put(p.root(0) / "newdir/new.txt", bytesOf(121, 3000));
    put(p.root(0) / "newdir/x.tmp", bytesOf(122, 3000));
    put(p.root(0) / "emptied/only.txt", bytesOf(123, 3000));
    p.both();
    CHECK(fs::exists(p.root(1) / "newdir/x.tmp"));
    p.dev(1).setLeaveOut(kTmp);
    History h(p.dev(1));
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore r = h.applyAsOf(then, "", ao);
    CHECK(r.status.ok());
    CHECK(!fs::exists(p.root(1) / "newdir/new.txt"));        // newer, not left out: removed
    CHECK(!fs::exists(p.root(1) / "emptied"));               // nothing left in it: the folder goes
    CHECK(fs::is_directory(p.root(1) / "newdir"));           // holds a left-out file: stays
    CHECK(slurp(p.root(1) / "newdir/x.tmp") == bytesOf(122, 3000));
    CHECK(slurp(p.root(1) / "a.txt") == bytesOf(120, 3000));
    CHECK_EQ(p.journaledBy(1, Change::Delete), size_t(0));
}

TEST(leaveout_a_case_pair_is_left_out_by_one_pattern) {
    Pair p("lo_case", kTmp);
    put(p.root(0) / "A.TMP", bytesOf(130, 1000));
    put(p.root(0) / "a.tmp", bytesOf(131, 1100));
    put(p.root(0) / "keep.txt", bytesOf(132, 1000));
    // A disk that ignores letter case holds one of the two names only: the test has nothing to say there.
    const bool both = fs::exists(p.root(0) / "A.TMP") && filesUnder(p.root(0)).size() == 3;
    const SyncSummary s = p.sync(0);
    CHECK(!p.inDrive(0, "A.TMP"));
    CHECK(!p.inDrive(0, "a.tmp"));
    CHECK(p.inDrive(0, "keep.txt"));
    CHECK_EQ(s.published.skippedLeftOut, both ? uint64_t(2) : uint64_t(1));
    p.both();
    CHECK(!fs::exists(p.root(1) / "A.TMP") && !fs::exists(p.root(1) / "a.tmp"));
    if (both) {
        CHECK(slurp(p.root(0) / "A.TMP") == bytesOf(130, 1000));
        CHECK(slurp(p.root(0) / "a.tmp") == bytesOf(131, 1100));
    }
    // The other computer sends both names: neither comes here, whichever way the letters are written.
    Pair q("lo_case2", kTmp);
    put(q.root(1) / "Up.TMP", bytesOf(133, 800));
    put(q.root(1) / "up.tmp", bytesOf(134, 800));
    q.both();
    CHECK(filesUnder(q.root(0)).empty());
}

TEST(leaveout_a_folder_renamed_by_the_user_takes_its_left_out_files_along_untouched) {
    Pair p("lo_rename");
    put(p.root(0) / "dir1/a.txt", bytesOf(140, 2000));
    put(p.root(0) / "dir1/s.tmp", bytesOf(141, 2000));   // synced before the name was left out
    p.both();
    CHECK(p.inDrive(1, "dir1/s.tmp"));
    p.dev(0).setLeaveOut(kTmp);
    put(p.root(0) / "dir1/l.tmp", bytesOf(142, 2000));    // never synced
    p.sync(0);
    p.tick();
    fs::rename(p.root(0) / "dir1", p.root(0) / "dir2");
    p.both();
    p.both();
    // Left-out files moved with their folder, untouched.
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"dir2/a.txt", "dir2/s.tmp", "dir2/l.tmp"}));
    CHECK(slurp(p.root(0) / "dir2/s.tmp") == bytesOf(141, 2000));
    CHECK(slurp(p.root(0) / "dir2/l.tmp") == bytesOf(142, 2000));
    // The synced file follows the ordinary rename rules (the old name deleted, the new one put); the drive keeps the old copy
    // of the left-out file, and has no copy under the new folder.
    CHECK(p.inDrive(1, "dir2/a.txt"));
    CHECK(!p.inDrive(1, "dir1/a.txt"));
    CHECK(p.inDrive(1, "dir1/s.tmp"));
    CHECK(!p.inDrive(1, "dir2/s.tmp"));
    CHECK(!p.inDrive(1, "dir2/l.tmp"));
    CHECK_EQ(p.journaledBy(0, Change::Delete), size_t(1));   // dir1/a.txt only
    CHECK(slurp(p.root(1) / "dir1/s.tmp") == bytesOf(141, 2000));
    CHECK(slurp(p.root(1) / "dir2/a.txt") == bytesOf(140, 2000));
}

// A kill (the program stops as if the power went) at each point of a publish and of a pull, with a list in force: nothing of
// the left-out files is lost or deleted, and after the program starts again everything ends as it would have without the kill.
TEST(leaveout_a_kill_at_any_point_of_a_pass_loses_and_deletes_nothing_while_a_list_is_in_force) {
    struct Point {
        const char *name;
        std::function<void(Device &, bool *hit)> set;
    };
    const std::vector<Point> points = {
        {"stopAfterBatch", [](Device &d, bool *h) { d.hooks.stopAfterBatch = [h](size_t) { *h = true; return true; }; }},
        {"stopBeforeSnapshot", [](Device &d, bool *h) { d.hooks.stopBeforeSnapshot = [h] { *h = true; return true; }; }},
        {"stopAfterPacks", [](Device &d, bool *h) { d.hooks.stopAfterPacks = [h] { *h = true; return true; }; }},
        {"stopBeforeCacheWrite", [](Device &d, bool *h) { d.hooks.stopBeforeCacheWrite = [h] { *h = true; return true; }; }},
        {"afterDiskChange", [](Device &d, bool *h) { d.hooks.afterDiskChange = [h](const std::string &) { *h = true; return true; }; }},
        {"afterQuarantine", [](Device &d, bool *h) { d.hooks.afterQuarantine = [h](const std::string &) { *h = true; return true; }; }},
        {"stopAfterGroupRestored", [](Device &d, bool *h) { d.hooks.stopAfterGroupRestored = [h] { *h = true; return true; }; }},
        {"stopAfterGroupDurable", [](Device &d, bool *h) { d.hooks.stopAfterGroupDurable = [h] { *h = true; return true; }; }},
    };
    int n = 0;
    for (const Point &pt : points) {
        Pair p("lo_kill" + std::to_string(++n));
        const Bytes s1 = bytesOf(150, 2500), l1 = bytesOf(151, 2500);
        put(p.root(0) / "s.tmp", s1);               // synced, then left out
        put(p.root(0) / "base.txt", bytesOf(152, 2000));
        p.both();
        p.dev(0).setLeaveOut(kTmp);
        put(p.root(0) / "l.tmp", l1);               // never synced
        p.sync(0);
        p.tick();
        put(p.root(0) / "mine.txt", bytesOf(153, 2000));      // something for A to publish
        put(p.root(1) / "base.txt", bytesOf(154, 2100));      // and for A to pull: a replaced file, a new one, a left-out one
        put(p.root(1) / "theirs.txt", bytesOf(155, 2000));
        put(p.root(1) / "n.tmp", bytesOf(156, 2000));
        p.sync(1);
        bool hit = false;
        pt.set(p.dev(0), &hit);
        (void)p.dev(0).sync();          // killed somewhere
        CHECK(hit);
        if (!hit) std::cout << "  (kill point " << pt.name << " was not reached)\n";
        p.restart(0, kTmp);
        p.both();
        p.both();
        CHECK(slurp(p.root(0) / "s.tmp") == s1);
        CHECK(slurp(p.root(0) / "l.tmp") == l1);
        CHECK(!fs::exists(p.root(0) / "n.tmp"));
        CHECK(p.inDrive(1, "s.tmp"));
        CHECK(!p.inDrive(1, "l.tmp"));
        CHECK_EQ(p.journaled(Change::Delete), size_t(0));
        CHECK(slurp(p.root(0) / "base.txt") == bytesOf(154, 2100));
        CHECK(slurp(p.root(0) / "theirs.txt") == bytesOf(155, 2000));
        CHECK(slurp(p.root(1) / "mine.txt") == bytesOf(153, 2000));
        CHECK(slurp(p.root(1) / "s.tmp") == s1);
    }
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

// ---- a restore and a drive folder this computer cannot see

// B leaves out *.gz. The drive has a folder d0 whose only file is x.tar.gz; B's disk shows nothing at d0. d0 was a file at `then`.
struct HiddenFolder {
    Pair p;
    int64_t then = 0;
    explicit HiddenFolder(const std::string &name, bool filesB = false) : p(name, {}, filesB ? std::vector<std::string>() : std::vector<std::string>{"*.gz"}) {
        put(p.root(0) / "d0", bytesOf(140, 3000));
        put(p.root(0) / "keep.txt", bytesOf(141, 3000));
        p.both();
        p.tick(1000);
        then = p.now;
        p.tick(60000);
        fs::remove(p.root(0) / "d0");
        put(p.root(0) / (filesB ? "d0/y.txt" : "d0/x.tar.gz"), bytesOf(143, 2500));
        put(p.root(0) / "keep.txt", bytesOf(142, 3100));
        p.both();
    }
};

TEST(leaveout_a_restore_to_a_day_does_not_place_a_file_at_a_drive_folder_it_cannot_see) {
    HiddenFolder f("lo_hidden1");
    Pair &p = f.p;
    CHECK(!fs::exists(p.root(1) / "d0"));   // B leaves the folder's only file out: nothing of it on B's disk
    History h(p.dev(1));
    FolderRestore r = h.applyAsOf(f.then, "", ApplyOptions());
    CHECK(r.status.ok());
    CHECK_EQ(r.restored, uint64_t(1));      // keep.txt only
    CHECK_EQ(r.otherFailures, uint64_t(1));
    CHECK_EQ(r.failures.size(), size_t(1));
    if (r.failures.size() == 1) {
        CHECK(r.failures[0].result == RestoreResult::InTheWay);
        CHECK(r.failures[0].path == "d0");
        CHECK(r.failures[0].driveFolder);
    }
    CHECK(!fs::exists(p.root(1) / "d0"));
    CHECK(slurp(p.root(1) / "keep.txt") == bytesOf(141, 3000));
    // Nothing ends up under another name on either computer.
    p.both();
    CHECK(filesUnder(p.root(0)) == std::set<std::string>({"d0/x.tar.gz", "keep.txt"}));
    CHECK(filesUnder(p.root(1)) == std::set<std::string>({"keep.txt"}));
    CHECK_EQ(p.dev(1).knownDriveState().files.size(), size_t(2));
}

TEST(leaveout_a_single_file_restore_is_in_the_way_of_a_drive_folder_it_cannot_see) {
    HiddenFolder f("lo_hidden2");
    Pair &p = f.p;
    History h(p.dev(1));
    auto v = h.versions("d0", 0, 100);
    CHECK(v.ok());
    for (const auto &it : v.value.items) {
        if (it.isDelete) continue;
        RestoreOutcome o = h.restoreVersion("d0", it.id);
        CHECK(o.result == RestoreResult::InTheWay);
        CHECK(o.driveFolder);
        RestoreOutcome o2 = h.restoreVersion("d0", it.id, "d0");
        CHECK(o2.result == RestoreResult::InTheWay);
        break;
    }
    RestoreOutcome o3 = h.restoreDeleted("d0");
    CHECK(o3.result == RestoreResult::InTheWay);
    CHECK(!fs::exists(p.root(1) / "d0"));
    CHECK_EQ(p.journaledBy(1, Change::Put), size_t(0));
}

TEST(leaveout_a_drive_folder_with_no_live_file_does_not_block_a_restore) {
    Pair p("lo_hidden3", {}, {"*.gz"});
    put(p.root(0) / "d0", bytesOf(150, 3000));
    put(p.root(0) / "zz-keep.txt", bytesOf(99, 100));  // (a folder that loses its last file is asked about)
    p.both();
    p.tick(1000);
    const int64_t then = p.now;
    p.tick(60000);
    fs::remove(p.root(0) / "d0");
    fs::create_directories(p.root(0) / "d0");   // an empty folder of the drive
    p.both();
    CHECK(p.dev(1).knownDriveState().folders.count("d0") != 0);
    CHECK(p.dev(1).knownDriveState().files.count("d0") == 0);
    std::error_code ec;
    fs::remove_all(p.root(1) / "d0", ec);       // and nothing of it on B's disk
    History h(p.dev(1));
    FolderRestore r = h.applyAsOf(then, "", ApplyOptions());
    CHECK(r.status.ok());
    CHECK_EQ(r.restored, uint64_t(1));
    CHECK_EQ(r.otherFailures, uint64_t(0));
    CHECK(slurp(p.root(1) / "d0") == bytesOf(150, 3000));
}

TEST(leaveout_a_drive_folder_of_files_this_computer_syncs_is_in_the_way_as_before) {
    HiddenFolder f("lo_hidden4", true);
    Pair &p = f.p;
    CHECK(fs::is_directory(p.root(1) / "d0"));   // B syncs y.txt: its disk has the folder
    History h(p.dev(1));
    FolderRestore r = h.applyAsOf(f.then, "", ApplyOptions());
    CHECK(r.status.ok());
    CHECK_EQ(r.restored, uint64_t(1));
    CHECK_EQ(r.otherFailures, uint64_t(1));
    CHECK_EQ(r.failures.size(), size_t(1));
    if (r.failures.size() == 1) {
        CHECK(r.failures[0].result == RestoreResult::InTheWay);
        CHECK(!r.failures[0].driveFolder);       // the folder is on this disk: the ordinary wording
    }
    CHECK(slurp(p.root(1) / "d0/y.txt") == bytesOf(143, 2500));
}

TEST(leaveout_a_restore_with_remove_newer_deletes_nothing_it_cannot_see_under_a_drive_folder) {
    HiddenFolder f("lo_hidden5");
    Pair &p = f.p;
    History h(p.dev(1));
    ApplyOptions ao;
    ao.removeNewer = true;
    FolderRestore r = h.applyAsOf(f.then, "", ao);
    CHECK(r.status.ok());
    CHECK_EQ(r.restored, uint64_t(1));
    CHECK_EQ(r.otherFailures, uint64_t(1));
    CHECK(!fs::exists(p.root(1) / "d0"));
    p.both();
    CHECK_EQ(p.journaledBy(1, Change::Delete), size_t(0));
    CHECK(slurp(p.root(0) / "d0/x.tar.gz") == bytesOf(143, 2500));
    CHECK(p.dev(1).knownDriveState().files.count("d0/x.tar.gz") != 0);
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
