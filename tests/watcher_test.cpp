// The folder watchers: what they report for changes made in a real folder, and what they leave out.
// The native one (inotify on Linux) is run for real, with bounded waits that end as soon as the answer is
// in; the scanning one is driven with a pretend clock, so no test sleeps for a scan period.
#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>
#include "check.h"
#include "platform.h"
#include "watcher.h"

using namespace jd;
namespace fs = std::filesystem;

namespace {

fs::path watchDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}

void put(const fs::path &p, const std::string &text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
}

int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void merge(WatchChanges &into, WatchChanges more) {
    into.rescanAll = into.rescanAll || more.rescanAll;
    into.paths.insert(into.paths.end(), more.paths.begin(), more.paths.end());
}

// Serves the watcher until `done(seen)` holds or `limitMs` real milliseconds pass; everything it reported is in `seen`.
template <class Done>
bool pumpUntil(FolderWatcher &w, WatchChanges &seen, Done done, int limitMs = 5000) {
    const int64_t end = steadyMs() + limitMs;
    for (;;) {
        w.service(steadyMs());
        merge(seen, w.take());
        if (done(seen)) return true;
        if (steadyMs() >= end) return false;
        w.wait(10);
    }
}


bool names(const WatchChanges &c, const std::string &path) {
    for (const WatchedPath &w : c.paths)
        if (w.path == path) return true;
    return false;
}

WatchOptions optionsFor(const fs::path &root) {
    WatchOptions o;
    o.root = root;
    return o;
}

int64_t wallMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// For a scanning watcher that should find every file at rest: the wall clock is an hour on.
void filesAreOld(WatchOptions &o) {
    o.wallClockMs = [] { return wallMs() + 3600 * 1000; };
}

// Makes the changes of the test in `root` one step at a time, calling `look` after each with the names the step
// should show; the same steps are run against both kinds of watcher.
template <class Look>
void changeSteps(const fs::path &root, Look look) {
    put(root / "a.txt", "one");
    look(std::vector<std::string>{"a.txt"});
    put(root / "a.txt", "one and more");  // a different size
    look(std::vector<std::string>{"a.txt"});
    fs::create_directories(root / "dir");
    look(std::vector<std::string>{"dir"});
    put(root / "dir" / "b.txt", "bee");
    look(std::vector<std::string>{"dir/b.txt"});
    fs::rename(root / "dir" / "b.txt", root / "dir" / "c.txt");
    look(std::vector<std::string>{"dir/b.txt", "dir/c.txt"});
    fs::rename(root / "dir", root / "folder");
    look(std::vector<std::string>{"dir", "folder"});
    put(root / "folder" / "d.txt", "dee");  // the watch moved with the folder
    look(std::vector<std::string>{"folder/d.txt"});
    fs::remove(root / "a.txt");
    look(std::vector<std::string>{"a.txt"});
    fs::remove_all(root / "folder");
    look(std::vector<std::string>{"folder", "folder/c.txt"});
}

}  // namespace

#ifdef __linux__
TEST(watcher_native_sees_create_modify_rename_delete) {
    const fs::path root = watchDir("w_native_steps");
    auto w = makeFolderWatcher(optionsFor(root));
    CHECK(w->start());
    changeSteps(root, [&](std::vector<std::string> want) {
        WatchChanges seen;
        const bool got = pumpUntil(*w, seen, [&](const WatchChanges &c) {
            for (const std::string &n : want)
                if (!c.covers(n)) return false;
            return true;
        });
        CHECK(got);
        if (!got) {
            std::string have;
            for (const WatchedPath &p : seen.paths) have += " " + p.path;
            std::cout << "   wanted " << want[0] << ", saw:" << have << "\n";
        }
    });
}

#endif

TEST(watcher_scanning_sees_the_same_changes) {
    const fs::path root = watchDir("w_scan_steps");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    CHECK(w->scanning());
    int64_t now = 0;
    w->service(now);
    changeSteps(root, [&](std::vector<std::string> want) {
        now += 1000;
        // A change in the middle of the scan period is not seen until the scan is due.
        w->service(now - 1);
        CHECK(!w->pending());
        w->service(now);
        WatchChanges c = w->take();
        // The scan names the folders it found different; each name the step touched is under one of them.
        for (const std::string &n : want) CHECK(c.covers(n));
        CHECK(c.any());
    });
}

TEST(watcher_scanning_waits_for_its_period) {
    const fs::path root = watchDir("w_scan_period");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 30000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(1000);
    CHECK_EQ(w->nextServiceMs(), int64_t(31000));
    put(root / "x.txt", "x");
    w->service(30999);
    CHECK(!w->pending());
    w->service(31000);
    CHECK(w->pending());
    WatchChanges c = w->take();
    CHECK(c.covers("x.txt"));
    // Nothing changed since: the next scan reports nothing, and the next one is a period later.
    w->service(61000);
    CHECK(!w->pending());
    CHECK_EQ(w->nextServiceMs(), int64_t(91000));
}

// A scanning watcher's picture of the folder is from its own last look. A publish pass reads the whole folder, so it publishes a file
// that was made after that look; the watcher is told what the pass saw, or the file's removal before the next scan shows nowhere
// (found on macOS: a file made between the watcher's start and the first sync, removed again at once, stayed on the drive).
TEST(watcher_scanning_reports_a_file_made_after_its_look_that_a_publish_walk_saw_and_that_is_then_removed) {
    const fs::path root = watchDir("w_scan_told_gone");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    put(root / "made.txt", "x");
    put(root / "sub" / "deep.txt", "y");
    w->seen("made.txt", fileFacts(root / "made.txt"));
    w->seen("sub", fileFacts(root / "sub"));
    w->seen("sub/deep.txt", fileFacts(root / "sub" / "deep.txt"));
    fs::remove_all(root / "sub");
    fs::remove(root / "made.txt");
    w->service(1000);
    WatchChanges c = w->take();
    CHECK(c.covers("made.txt"));
    CHECK(c.covers("sub/deep.txt"));
    CHECK(c.covers("sub"));
    // Said once: the walk's picture is dropped with the scan.
    w->service(2000);
    CHECK(!w->pending());
}

TEST(watcher_scanning_reports_a_file_the_walk_saw_changed_and_that_was_then_put_back) {
    const fs::path root = watchDir("w_scan_told_back");
    put(root / "doc.txt", "aaaa");
    const int64_t first = fileFacts(root / "doc.txt").mtimeMs;
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    put(root / "doc.txt", "bbbb");
    setModifiedTime(root / "doc.txt", first + 5000);  // the walk read it so
    w->seen("doc.txt", fileFacts(root / "doc.txt"));
    put(root / "doc.txt", "aaaa");
    setModifiedTime(root / "doc.txt", first);  // and it is as the watcher first saw it again
    w->service(1000);
    CHECK(w->take().covers("doc.txt"));
}

TEST(watcher_scanning_says_nothing_extra_when_the_walk_and_the_scan_agree) {
    const fs::path root = watchDir("w_scan_told_same");
    put(root / "old.txt", "o");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    w->seen("old.txt", fileFacts(root / "old.txt"));       // as the watcher saw it
    w->seen("state/x", fileFacts(root / "state" / "x"));   // (not there, not known: the same)
    w->service(1000);
    CHECK(!w->pending());
    // A file made and kept: the scan reports it as it always did, and the walk's word adds nothing.
    put(root / "kept.txt", "k");
    w->seen("kept.txt", fileFacts(root / "kept.txt"));
    w->service(2000);
    WatchChanges c = w->take();
    CHECK(c.covers("kept.txt"));
    CHECK_EQ(c.paths.size(), size_t(1));
    w->service(3000);
    CHECK(!w->pending());
}

TEST(watcher_scanning_reports_a_file_the_walk_found_gone_that_is_back) {
    const fs::path root = watchDir("w_scan_told_back_again");
    put(root / "f.txt", "f");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    w->seen("f.txt", FileFacts());  // the walk found no file there (and the drive has one: it was deleted)
    w->service(1000);
    CHECK(w->take().covers("f.txt"));
}

// A walk that read the file as A (the scan's picture) after one that read it as B must not make the watcher forget B: the drive may
// hold B (the second walk can fail or be paused before it journals anything).
TEST(watcher_scanning_keeps_what_an_earlier_walk_saw_when_a_later_walk_agrees_with_the_scan) {
    const fs::path root = watchDir("w_scan_told_keep");
    put(root / "doc.txt", "aaaa");
    const int64_t first = fileFacts(root / "doc.txt").mtimeMs;
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    put(root / "doc.txt", "bbbb");
    setModifiedTime(root / "doc.txt", first + 5000);
    w->seen("doc.txt", fileFacts(root / "doc.txt"));  // walk 1 published this
    put(root / "doc.txt", "aaaa");
    setModifiedTime(root / "doc.txt", first);
    w->seen("doc.txt", fileFacts(root / "doc.txt"));  // walk 2 read it as the scan saw it, and did not finish
    w->service(1000);
    CHECK(w->take().covers("doc.txt"));
    w->service(2000);
    CHECK(!w->pending());
}

// The folder gone is not a wave of deletions: what the walks told is not turned into reports of removed files.
TEST(watcher_scanning_does_not_report_what_a_walk_told_when_the_folder_is_lost) {
    const fs::path root = watchDir("w_scan_told_lost");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    put(root / "made.txt", "x");
    w->seen("made.txt", fileFacts(root / "made.txt"));
    const fs::path away = fs::path(root.string() + "_away");
    std::error_code ec;
    fs::remove_all(away, ec);
    fs::rename(root, away);
    w->service(1000);
    CHECK(w->rootLost());
    CHECK(!w->take().covers("made.txt"));
    fs::rename(away, root);
    w->service(2000);
    CHECK(!w->rootLost());
}

#ifdef __linux__
// After the native kind has run out of watches and the scanning kind has taken over, that one needs to be told what a walk saw and
// what a pull put in place, as it is on every system without a native kind.
TEST(watcher_after_the_hand_over_a_file_a_walk_saw_and_that_is_removed_before_the_scan_is_reported) {
    const fs::path root = watchDir("w_handover_told");
    WatchOptions o = optionsFor(root);
    o.failWatchAt = 1;  // only the root gets a watch
    o.scanPeriodMs = 1000;
    filesAreOld(o);
    auto w = makeFolderWatcher(o);
    CHECK(w->start());
    fs::create_directories(root / "new");
    WatchChanges seen;
    CHECK(pumpUntil(*w, seen, [&](const WatchChanges &) { return w->scanning(); }));
    const int64_t t0 = steadyMs();
    w->service(t0);
    w->take();
    put(root / "walked.txt", "x");
    put(root / "pulled.txt", "y");
    w->seen("walked.txt", fileFacts(root / "walked.txt"));
    w->adopt({"pulled.txt"}, t0);
    fs::remove(root / "walked.txt");
    fs::remove(root / "pulled.txt");
    w->service(t0 + 100000);
    WatchChanges c = w->take();
    CHECK(c.covers("walked.txt"));
    CHECK(c.covers("pulled.txt"));
    w->stop();
}
#endif

#ifdef __linux__
TEST(watcher_new_folder_race_files_made_before_the_watch) {
    const fs::path root = watchDir("w_race");
    auto w = makeFolderWatcher(optionsFor(root));
    CHECK(w->start());
    // The folder and what is in it are made before the watcher has read a single event, so the file is made
    // before the new folder has a watch of its own.
    put(root / "n1" / "n2" / "early.txt", "early");
    WatchChanges seen;
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) { return c.covers("n1/n2/early.txt"); }));
    // And a file made after: the new folders have their watches by now.
    put(root / "n1" / "n2" / "late.txt", "late");
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) { return c.covers("n1/n2/late.txt"); }));
    CHECK(names(seen, "n1/n2/late.txt"));
}

TEST(watcher_overflow_says_rescan_everything) {
    const fs::path root = watchDir("w_overflow");
    WatchOptions o = optionsFor(root);
    bool overflow = false;
    o.forceOverflow = [&] {
        const bool was = overflow;
        overflow = false;
        return was;
    };
    auto w = makeFolderWatcher(o);
    CHECK(w->start());
    w->service(0);
    CHECK(!w->take().rescanAll);
    overflow = true;
    w->service(1);
    WatchChanges c = w->take();
    CHECK(c.rescanAll);
    CHECK(c.covers("anything/at/all"));
    // Once taken, it is not said again.
    w->service(2);
    CHECK(!w->take().any());
}

TEST(watcher_out_of_watches_falls_back_to_scanning) {
    const fs::path root = watchDir("w_enospc");
    fs::create_directories(root / "a");
    fs::create_directories(root / "b");
    fs::create_directories(root / "c");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    o.failWatchAt = 2;  // the root and one folder get a watch; the third is refused
    filesAreOld(o);
    auto w = makeFolderWatcher(o);
    CHECK(w->start());
    CHECK(w->scanning());
    CHECK(w->ranOutOfWatches());
    w->service(0);
    // It starts by saying everything may have changed, once.
    CHECK(w->take().rescanAll);
    // Every folder is covered, including the ones the system refused: changes there are seen by the scan.
    put(root / "c" / "x.txt", "x");
    w->service(1000);
    CHECK(w->take().covers("c/x.txt"));
    // A native watcher with room says none of it.
    WatchOptions ok = optionsFor(root);
    auto w2 = makeFolderWatcher(ok);
    CHECK(w2->start());
    CHECK(!w2->ranOutOfWatches());
}

TEST(watcher_out_of_watches_when_a_new_folder_appears) {
    const fs::path root = watchDir("w_enospc_late");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    o.failWatchAt = 1;  // only the root
    auto w = makeFolderWatcher(o);
    CHECK(w->start());
    CHECK(!w->scanning());
    fs::create_directories(root / "new");
    WatchChanges seen;
    CHECK(pumpUntil(*w, seen, [&](const WatchChanges &) { return w->scanning(); }));
    CHECK(w->ranOutOfWatches());
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) { return c.rescanAll; }));
}

#endif

TEST(watcher_never_reports_temporary_names_or_the_state_folder) {
    #ifdef __linux__
    const int firstKind = 0;
#else
    const int firstKind = 1;  // only the scanning watcher exists here
#endif
    for (int kind = firstKind; kind < 2; ++kind) {
        const fs::path root = watchDir(kind == 0 ? "w_ignore_native" : "w_ignore_scan");
        const fs::path state = root / ".state";
        fs::create_directories(state);
        fs::create_directories(root / "sub");
        WatchOptions o = optionsFor(root);
        o.stateFolder = state;
        o.scanPeriodMs = 1000;
        filesAreOld(o);
        auto w = kind == 0 ? makeFolderWatcher(o) : makeScanningWatcher(o);
        CHECK(w->start());
        w->service(0);
        put(root / ".jd-0123abcd-1", "temp");
        put(root / "sub" / ".jd-0123abcd-2.jdpart1", "temp");
        put(state / "snapshot", "state");
        put(state / "cache" / "journal", "state");
        put(root / "sub" / "real.txt", "real");  // the control: reported, and after the others were made
        WatchChanges seen;
        int64_t now = 0;
        const bool got = pumpUntil(*w, seen, [&](const WatchChanges &c) {
            if (kind == 1) w->service(now += 1000);
            return c.covers("sub/real.txt");
        });
        CHECK(got);
        for (const WatchedPath &p : seen.paths) {
            CHECK(p.path.find(".jd-") == std::string::npos);
            CHECK(p.path.find(".state") == std::string::npos);
        }
        // The scan reports a folder, which says nothing of names; check what it covers instead.
        CHECK(kind == 1 || !seen.covers(".state/snapshot"));
    }
}

TEST(watcher_wake_ends_a_wait_and_is_not_lost) {
    const fs::path root = watchDir("w_wake");
    for (int kind = 0; kind < 2; ++kind) {
        auto w = kind == 0 ? makeFolderWatcher(optionsFor(root)) : makeScanningWatcher(optionsFor(root));
        CHECK(w->start());
        // A wake before the wait: the wait returns at once.
        w->wake();
        const int64_t t0 = steadyMs();
        w->wait(20000);
        CHECK(steadyMs() - t0 < 5000);
        // A wake from another thread during the wait.
        std::thread t([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            w->wake();
        });
        const int64_t t1 = steadyMs();
        w->wait(20000);
        CHECK(steadyMs() - t1 < 5000);
        t.join();
    }
}

#ifdef __linux__
namespace {
int openFds() {
    int n = 0;
    for (auto &e : fs::directory_iterator("/proc/self/fd")) {
        (void)e;
        ++n;
    }
    return n;
}
}  // namespace

TEST(watcher_overflow_walks_the_tree_again_so_new_folders_are_watched) {
    const fs::path root = watchDir("w_overflow_rewalk");
    WatchOptions o = optionsFor(root);
    bool overflow = false;
    o.forceOverflow = [&] {
        const bool was = overflow;
        overflow = false;
        return was;
    };
    auto w = makeFolderWatcher(o);
    CHECK(w->start());
    w->service(0);
    // Folders are made while the queue overflows: their events are lost, and so is the news of the folders.
    fs::create_directories(root / "n1" / "n2");
    overflow = true;
    w->service(1);
    CHECK(w->take().rescanAll);
    // A file saved in one of them afterward is still reported, by name.
    put(root / "n1" / "n2" / "saved.txt", "saved");
    WatchChanges seen;
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) {
        for (const WatchedPath &p : c.paths)
            if (p.path == "n1/n2/saved.txt") return true;
        return false;
    }));
}

TEST(watcher_root_removed_and_made_again_is_watched_again) {
    const fs::path root = watchDir("w_root_lost");
    fs::create_directories(root / "sub");
    auto w = makeFolderWatcher(optionsFor(root));
    CHECK(w->start());
    CHECK(!w->rootLost());
    fs::remove_all(root);
    WatchChanges seen;
    CHECK(pumpUntil(*w, seen, [&](const WatchChanges &) { return w->rootLost(); }));
    fs::create_directories(root / "sub");
    CHECK(pumpUntil(*w, seen, [&](const WatchChanges &) { return !w->rootLost(); }));
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) { return c.rescanAll; }));
    // The watches stand again, in the root and in the folders under it.
    seen = WatchChanges();
    put(root / "again.txt", "again");
    put(root / "sub" / "deeper.txt", "deeper");
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) {
        bool a = false, b = false;
        for (const WatchedPath &p : c.paths) {
            a = a || p.path == "again.txt";
            b = b || p.path == "sub/deeper.txt";
        }
        return a && b;
    }));
}

TEST(watcher_restart_after_the_fallback_is_native_again_and_leaks_nothing) {
    const fs::path root = watchDir("w_restart");
    WatchOptions o = optionsFor(root);
    o.failWatchAt = 1;  // only the root gets a watch
    auto w = makeFolderWatcher(o);
    auto cycle = [&] {
        CHECK(w->start());
        CHECK(!w->scanning());
        fs::create_directories(root / "new");
        WatchChanges seen;
        CHECK(pumpUntil(*w, seen, [&](const WatchChanges &) { return w->scanning(); }));
        w->stop();
        fs::remove_all(root / "new");
    };
    cycle();
    const int fds = openFds();
    for (int i = 0; i < 50; ++i) cycle();
    CHECK_EQ(openFds(), fds);
    // Left alone, it is a native watcher again.
    CHECK(w->start());
    CHECK(!w->scanning());
    CHECK(!w->ranOutOfWatches());
    put(root / "x.txt", "x");
    WatchChanges seen;
    CHECK(pumpUntil(*w, seen, [](const WatchChanges &c) { return c.covers("x.txt"); }));
    w->stop();
}

TEST(watcher_wake_is_safe_during_hand_over_and_restart) {
    const fs::path root = watchDir("w_wake_race");
    WatchOptions o = optionsFor(root);
    o.failWatchAt = 1;
    auto w = makeFolderWatcher(o);
    std::atomic<bool> done{false};
    std::vector<std::thread> hammers;
    for (int i = 0; i < 3; ++i)
        hammers.emplace_back([&] {
            while (!done.load()) w->wake();
        });
    for (int i = 0; i < 40; ++i) {
        CHECK(w->start());
        fs::create_directories(root / "new");
        WatchChanges seen;
        CHECK(pumpUntil(*w, seen, [&](const WatchChanges &) { return w->scanning(); }));
        w->stop();
        fs::remove_all(root / "new");
    }
    done = true;
    for (std::thread &t : hammers) t.join();
}
#endif

TEST(watcher_state_folder_is_left_out_when_the_root_is_given_through_a_symlink) {
    const fs::path real = watchDir("w_link_real");
    const fs::path link = fs::path(JD_TEST_TMP) / "w_link_root";
    std::error_code ec;
    fs::remove(link, ec);
    fs::create_directory_symlink(real, link, ec);
    if (ec) return;  // no symlinks here
    fs::create_directories(real / ".state");
#ifdef __linux__
    const int firstKind = 0;
#else
    const int firstKind = 1;
#endif
    for (int kind = firstKind; kind < 2; ++kind) {
        WatchOptions o = optionsFor(link);
        o.stateFolder = real / ".state";  // the same folder, by its real name
        o.scanPeriodMs = 1000;
        filesAreOld(o);
        auto w = kind == 0 ? makeFolderWatcher(o) : makeScanningWatcher(o);
        CHECK(w->start());
        w->service(0);
        put(real / ".state" / "snapshot", "state");
        put(real / ".jd-0123abcd-1", "temp");
        const std::string name = "real" + std::to_string(kind) + ".txt";  // new for each kind: the folder is shared
        put(real / name, "real");
        WatchChanges seen;
        int64_t now = 0;
        const bool got = pumpUntil(*w, seen, [&](const WatchChanges &c) {
            if (kind == 1) w->service(now += 1000);
            return c.covers(name);
        });
        CHECK(got);
        if (!got) {
            std::cout << "   kind " << kind << " saw " << seen.paths.size() << " paths, all " << seen.rescanAll << "\n";
            for (const WatchedPath &p : seen.paths) std::cout << "   [" << p.path << "] " << p.folder << "\n";
        }
        for (const WatchedPath &p : seen.paths) {
            CHECK(p.path.find(".jd-") == std::string::npos);
            CHECK(p.path.find(".state") == std::string::npos);
        }
    }
    fs::remove(link, ec);
}

TEST(watcher_scanning_waits_for_a_growing_file_to_stop) {
    const fs::path root = watchDir("w_scan_growing");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    o.settleMs = 1000;  // the files are new by the real wall clock: they have just been written
    auto w = makeScanningWatcher(o);
    CHECK(w->start());
    w->service(0);
    put(root / "big.bin", "a");
    w->service(1000);  // the first look: it is new, and young
    CHECK(!w->pending());
    put(root / "big.bin", "ab");  // still being written
    w->service(2000);
    CHECK(!w->pending());
    put(root / "big.bin", "abc");
    w->service(3000);
    CHECK(!w->pending());
    // Two looks a settle time apart that agree: it is at rest.
    w->service(4000);
    CHECK(w->pending());
    CHECK(w->take().covers("big.bin"));
    // A file whose own modification time is old needs no wait.
    put(root / "old.txt", "old");
    fs::last_write_time(root / "old.txt", fs::file_time_type::clock::now() - std::chrono::hours(1));
    w->service(5000);
    CHECK(w->take().covers("old.txt"));
}

// A publish walk reads every file, and tells the watcher of a young one too, though the walk may not publish it. The watcher's own
// look must still lead to its report: a told fact only ever adds a report, it never stands for "published".
TEST(watcher_scanning_still_reports_a_young_file_the_walk_told_of_once_it_has_settled) {
    for (int existing = 0; existing < 2; ++existing) {
        const fs::path root = watchDir(existing ? "w_scan_told_young_b" : "w_scan_told_young_a");
        if (existing) {
            put(root / "doc.txt", "old");
            fs::last_write_time(root / "doc.txt", fs::file_time_type::clock::now() - std::chrono::hours(1));
        }
        WatchOptions o = optionsFor(root);
        o.scanPeriodMs = 1000;
        o.settleMs = 1000;
        auto w = makeScanningWatcher(o);
        CHECK(w->start());
        w->service(0);
        const std::string rel = existing ? "doc.txt" : "new.txt";
        put(root / rel, "young");   // (new by the real wall clock)
        w->seen(rel, fileFacts(root / rel));
        w->service(1000);   // the scan: held back
        CHECK(!w->pending());
        w->seen(rel, fileFacts(root / rel));   // a later walk reads it again
        w->service(2000);
        w->service(3000);
        WatchChanges c = w->take();
        CHECK(c.covers(rel));
    }
}

// A file that is new and still young is held back, and is in no signature yet. If it is removed meanwhile, the scanning watcher
// still has to say so: the file may have arrived through a pull, and the drive has it (found on macOS, where this is the only
// watcher: a restore removed a file that had arrived a moment before, and the deletion was never published).
TEST(watcher_scanning_reports_a_held_file_that_is_removed_before_it_settles) {
    for (int path = 0; path < 2; ++path) {   // 0: the next scan finds it gone; 1: the look at held files does
        const fs::path root = watchDir(path ? "w_scan_held_gone_b" : "w_scan_held_gone_a");
        WatchOptions o = optionsFor(root);
        o.scanPeriodMs = path ? 5000 : 1000;
        o.settleMs = 1000;
        auto w = makeScanningWatcher(o);
        CHECK(w->start());
        w->service(0);
        put(root / "pulled.txt", "x");   // (new by the real wall clock: young)
        w->service(o.scanPeriodMs);       // the scan: held back
        CHECK(!w->pending());
        fs::remove(root / "pulled.txt");
        w->service(o.scanPeriodMs + 1000);
        CHECK(w->pending());
        CHECK(w->take().covers("pulled.txt"));
        w->service(o.scanPeriodMs * 3);   // and nothing more to say
        CHECK(!w->pending());
    }
}

TEST(watcher_scanning_scan_can_be_interrupted_and_loses_nothing) {
    const fs::path root = watchDir("w_scan_interrupt");
    for (int d = 0; d < 10; ++d)
        for (int f = 0; f < 10; ++f) put(root / ("d" + std::to_string(d)) / ("f" + std::to_string(f)), "x");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
    o.scanCheckEvery = 10;
    filesAreOld(o);
    int steps = 0;
    FolderWatcher *wp = nullptr;
    bool cut = false;
    o.onScanStep = [&] {
        ++steps;
        if (cut && steps == 3) wp->wake();
    };
    auto w = makeScanningWatcher(o);
    wp = w.get();
    CHECK(w->start());
    w->service(0);
    put(root / "d9" / "new.txt", "new");
    put(root / "d0" / "new.txt", "new");
    steps = 0;
    cut = true;
    w->service(1000);
    CHECK_EQ(steps, 3);  // 120 entries are 12 checks: it stopped at the third
    CHECK(!w->pending());
    // The next scan starts afresh and finds both.
    cut = false;
    steps = 0;
    w->service(1001);
    CHECK(steps >= 10);
    WatchChanges c = w->take();
    CHECK(c.covers("d9/new.txt"));
    CHECK(c.covers("d0/new.txt"));
}
