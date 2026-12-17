#pragma once
// What the file manager marks do, in one place. The two owner choices are the first two fields; the rest are caps and pace.
// (Linux marks are emblems a file manager draws: see emblemmarks.h. Nothing here is shown to the person yet.)

#include <cstddef>
#include <string>

namespace jd {

struct MarkSettings {
    // OWNER CHOICE 1: which files get a mark.
    //   FoldersAndUnsynced: every folder (a check when everything in it is in sync), and a file only while it is syncing or has a problem.
    //   EveryFile: every file too (a check on each file in sync), up to maxMarks of them: past that, files in sync are left unmarked.
    enum class Scope { FoldersAndUnsynced, EveryFile };
    Scope scope = Scope::FoldersAndUnsynced;
    // OWNER CHOICE 2: when the app quits. true: the marks it set are taken off (for at most quitDeadlineMs; the rest at the next
    // start). false: they stay, and the next start puts right what changed meanwhile.
    bool removeOnQuit = true;

    // Pace and caps. Marks are written by a worker thread of their own, never the one that draws the window.
    int batchSize = 20;               // writes in a batch
    int batchGapMs = 100;             // the worker rests this long between batches (200 writes a second at most: 100,000 would take over eight minutes, which maxMarks below prevents)
    size_t maxMarks = 20000;          // the most marks held at once; folders and trouble come first, then files in sync
    int quitDeadlineMs = 3000;        // when the app quits, marks are taken off for at most this long in all (without the rest between batches); the rest go at the next start
    int callTimeoutMs = 3000;         // one write or read of the system's marks that takes longer is cancelled and counts as a failure
    int updateGapMs = 1000;           // at least this long between two looks at what changed
    int rescanGapMs = 30000;          // at least this long between two walks of the folders after a pull
    size_t snapshotMax = 5000;        // changed paths asked of the runner in one look (MarkSnapshot::truncated says there were more)

    // The emblem names. They are JeffDrive's own (the icons are in the hicolor theme under emblems/, resources/emblems/, which every Linux
    // package installs), so a person's own emblem on a file (emblem-important, say) is never taken for ours: this program adds and removes
    // these three names and no other value of `metadata::emblems`.
    std::string emblemSynced = "jeffdrive-synced";
    std::string emblemSyncing = "jeffdrive-syncing";
    std::string emblemProblem = "jeffdrive-problem";
};

}  // namespace jd
