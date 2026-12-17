#pragma once
// Puts the marks of a drive's folder on the files, as emblems a file manager draws (Nautilus, Nemo, Caja read GIO's `metadata::emblems`;
// Dolphin does not). It asks a MarkIndex what each path looks like and keeps what it has written, so only changes are written.
//
// - Writing never happens on the thread that draws the window: a worker thread of its own writes in batches of MarkSettings::batchSize
//   with a rest between batches, and holds at most MarkSettings::maxMarks marks.
// - Reconcile at start: what was written in earlier runs is kept in a journal (appended before each batch is written). At start it is
//   read back, and once the first full scan is done, a mark that no longer fits is taken off or put right. So a mark left by a crash, a
//   quit that left marks on purpose, or a file changed meanwhile does not stay wrong.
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
#include <set>
#include <string>
#include <unordered_map>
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
        uint64_t queued = 0;                               // changes handed to the worker
        uint64_t walks = 0;                                // walks of the folders
    };

    explicit FileMarks(Options options, QObject *parent = nullptr);
    ~FileMarks() override;   // stops without taking marks off

    // Where the system's marks live and what they are named, for the app: null when this system has no marks.
    static std::unique_ptr<FileMarks> forDrive(const std::string &folder, const std::string &stateFolder, const std::vector<std::string> &leaveOut,
                                               std::function<MarkSnapshot()> source, const MarkSettings &settings = MarkSettings());

    bool removeOnQuit() const { return m_o.settings.removeOnQuit; }
    bool active() const { return m_worker != nullptr; }
    // Reads the journal and starts the worker, which walks the folders once.
    void start();
    // Something may have changed: looks at the runner once the least gap has passed (never at once, never more often).
    void poke();
    // One look: what each path should show, against what is shown. `nowMs` is any steady clock (it spaces the walks).
    void refresh(const MarkSnapshot &snapshot, int64_t nowMs);
    // Ends the writing; true: takes off the marks (at most quitRemoveMax, quickly) first. Does nothing the second time.
    void stop(bool removeMarks);
    // Tests: waits until the worker has nothing left to write or walk.
    void waitIdle();

    Counts counts() const;
    // Paths that show one of our emblems as far as this program knows, with the emblem.
    const std::map<std::string, std::string> &shown() const { return m_shown; }
    const MarkIndex &index() const { return m_index; }

private:
    std::string absolute(const std::string &rel) const;
    std::string emblemFor(Mark m) const;
    void enqueue(const std::string &path, const std::string &emblem);
    void loadJournal();
    void writeJournal();

    Options m_o;
    MarkIndex m_index;
    std::unique_ptr<MarkWorker> m_worker;
    std::map<std::string, std::string> m_shown;   // path -> emblem written (or on its way)
    std::set<std::string> m_gaveUp;               // writes that failed: not tried again until the next walk
    std::set<std::string> m_folders, m_files;     // what the last walk found, and folders seen since
    uint64_t m_lastPulls = 0;
    int64_t m_lastWalkMs = 0;
    uint64_t m_queued = 0, m_walks = 0;
    bool m_pullSeen = false;
    bool m_started = false, m_stopped = false, m_walkAsked = false;
    QTimer m_timer;
    QElapsedTimer m_clock;
};

}  // namespace jd
