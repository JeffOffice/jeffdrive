// The folder watchers: what they report for changes made in a real folder, and what they leave out.
// The native one (inotify on Linux) is run for real, with bounded waits that end as soon as the answer is
// in; the scanning one is driven with a pretend clock, so no test sleeps for a scan period.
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

TEST(watcher_scanning_sees_the_same_changes) {
    const fs::path root = watchDir("w_scan_steps");
    WatchOptions o = optionsFor(root);
    o.scanPeriodMs = 1000;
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

TEST(watcher_never_reports_temporary_names_or_the_state_folder) {
    for (int kind = 0; kind < 2; ++kind) {
        const fs::path root = watchDir(kind == 0 ? "w_ignore_native" : "w_ignore_scan");
        const fs::path state = root / ".state";
        fs::create_directories(state);
        fs::create_directories(root / "sub");
        WatchOptions o = optionsFor(root);
        o.stateFolder = state;
        o.scanPeriodMs = 1000;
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
