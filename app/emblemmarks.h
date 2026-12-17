#pragma once
// Puts the marks of a drive's folder on the files, as emblems a file manager draws (Nautilus, Nemo, Caja read GIO's `metadata::emblems`;
// Dolphin does not). It asks a MarkIndex what each path looks like and keeps what it has written, so only changes are written.
//
// - Nothing here waits for the disk or for the system's metadata service on the thread that draws the window. A worker thread of its own
//   does all of it: it takes the runner's news (refresh), works out what each path should show, walks the folders, and writes in batches of
//   MarkSettings::batchSize with a rest between batches, holding at most MarkSettings::maxMarks marks. The calls of the window's thread only
//   hand something over and return. Each call to the system is cancelled after MarkSettings::callTimeoutMs.
// - Quit: stop(true) hands the worker a time to finish by (MarkSettings::quitDeadlineMs in all); it takes marks off until then, and the
//   program may wait for it, for at most that long (waitStopped). Marks it did not reach stay; the next start takes them off.
// - A mark is only ever written to, or taken off, a path that is checked first: a plain relative path of names (no "..", no empty name), every one
//   of them a real folder (or, last, a file or folder) and no link, with a real parent inside the drive's folder. The journal says which drive's
//   folder it is for, and is not used for another; it is read by the worker, and not at all when over a size cap.
// - Reconcile at start: the journal holds every path that may have a mark of ours: a path goes in before the call that writes the mark, and
//   comes out only after a call that took it off (or found the path gone) has answered. So a removal that failed, or that a quit cut short,
//   is still in it. At start, once the folders are walked and the first full scan is done, the earlier run is not trusted: every path in the
//   walk (the folders; with every file marked, the files too) and every path of the journal is looked at, our emblem comes off wherever it is
//   not wanted now, and what is wanted is written or found right. Marks left by a quit that ran out of time, a crash, or a lost journal go
//   at the next start; until then they show what they showed.
// - An open folder window does not redraw by itself (measured on Nautilus 48 and Nemo 6.4): a mark shows when the folder is opened or reloaded.
// - Left out names (the Leave Out list) and the engine's own ".jd-" files are never marked.

#include "emblembackend.h"
#include "markindex.h"
#include "marksettings.h"

#include <QObject>
#include <QElapsedTimer>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace jd {

class MarkWorker;

class FileMarks : public QObject {
public:
    struct Options {
        std::string folder;                       // the drive's folder (absolute)
        std::string journalPath;                  // where what was written is kept between runs (empty: not kept)
        std::vector<std::string> leaveOut;        // this computer's Leave Out list
        MarkSettings settings;
        std::unique_ptr<EmblemBackend> backend;   // null: the marks do nothing
        std::function<MarkSnapshot()> source;     // what poke() asks the runner for
    };
    struct Counts {
        uint64_t written = 0, unchanged = 0, failed = 0;   // answers of the backend
        uint64_t queued = 0;                               // changes the worker decided on
        uint64_t walks = 0;                                // walks of the folders
        uint64_t refused = 0;                              // paths not written to, because they are not plain paths inside the drive's folder
        uint64_t gone = 0;                                 // paths that were not there any more (not a failure of the system's marks)
    };

    explicit FileMarks(Options options, QObject *parent = nullptr);
    ~FileMarks() override;   // ends the worker without taking marks off, and does not wait for it

    // Where the system's marks live and what they are named, for the app: null when this system has no marks.
    static std::unique_ptr<FileMarks> forDrive(const std::string &folder, const std::string &stateFolder, const std::vector<std::string> &leaveOut,
                                               std::function<MarkSnapshot()> source, const MarkSettings &settings = MarkSettings());

    bool removeOnQuit() const { return m_o.settings.removeOnQuit; }
    bool active() const { return m_worker != nullptr; }
    // Starts the worker, which reads the journal and walks the folders once.
    void start();
    // Something may have changed: looks at the runner once the least gap has passed (never at once, never more often).
    void poke();
    // Hands the worker one look at the runner's news. `nowMs` is any steady clock (it spaces the walks). Returns at once.
    void refresh(const MarkSnapshot &snapshot, int64_t nowMs);
    // The Leave Out list changed: marks come off what it now leaves out, and go on what it no longer does (after a new walk). Returns at once.
    void setLeaveOut(const std::vector<std::string> &leaveOut);
    // Ends the writing, and returns at once. true: the worker first takes the marks off, for at most MarkSettings::quitDeadlineMs. Does nothing the second time.
    void stop(bool removeMarks);
    // Waits up to `maxMs` for the worker to be over (after stop); true when it is. For the program's last step and for tests, never for a window's thread otherwise.
    bool waitStopped(int maxMs);
    // Tests: waits until the worker has nothing left to write or walk.
    void waitIdle();

    Counts counts() const;
    // Tests, once waitIdle() returned: paths that show one of our emblems as far as the worker knows, with the emblem.
    std::map<std::string, std::string> shown() const;

private:
    Options m_o;
    std::shared_ptr<MarkWorker> m_worker;
    bool m_started = false, m_stopped = false;
    QTimer m_timer;
    QElapsedTimer m_clock;
};

}  // namespace jd
