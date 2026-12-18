#pragma once
// The real sync runner, seen from the app. It owns the store, the Device, and
// the SyncRunner, turns the runner's status (delivered on the runner's thread)
// into queued calls on this one, and feeds the controller. Pause, Resume, and
// Quit go the other way.

#include "comebackmodel.h"
#include "conflictnotice.h"
#include "driveconfig.h"
#include "emblemmarks.h"
#include "statuscoalescer.h"
#include "statustracker.h"
#include "storetuning.h"
#include "syncstatus.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QTimer>
#include <memory>
#include <set>
#include <string>

#include "device.h"
#include "drivecrypto.h"
#include "store.h"
#include "syncrunner.h"

namespace jd {

class SyncController;

class RunnerBridge : public QObject {
    Q_OBJECT
public:
    struct Setup {
        std::unique_ptr<ObjectStore> store;
        QString folder;
        QString stateFolder;
        Device::Options device;      // displayName is set from the computer's name
        QString computerName;
        RunnerOptions runner;        // folder, stateFolder, and onStatus are filled in here
        // Moves one file to the system's Trash or Recycle Bin (comebackmodel.h: moveFileToTrash, when empty); a test gives its own.
        std::function<bool(const std::filesystem::path &)> trash;
    };

    // Takes over `controller` (its state comes from the runner from now on). Does not start the runner.
    RunnerBridge(SyncController *controller, Setup setup, QObject *parent = nullptr);
    ~RunnerBridge() override;   // stops the runner

    // Opens the store the config names and makes a bridge over it. Null, with the controller showing "needs you" or
    // "not connected", when the store or the drive's key cannot be opened.
    // `tuning`: the live limits, the proxy, and the worker count the settings give.
    static std::unique_ptr<RunnerBridge> open(SyncController *controller, const DriveConfig &config, const QString &stateFolder,
                                              const StoreTuning &tuning = StoreTuning());

    void start();
    // From the runner (already on this thread): thinned out to a few a second, except news. Public so a test can feed it.
    void offer(const RunnerStatus &st);
    // Is a status waiting its turn (thinned out, not yet delivered)?
    bool statusWaiting() const { return m_coalescer.waiting(); }
    // Asks the drive to try again now (after a failure; a person's pause stays).
    void tryAgain();
    // The person chose Delete All on the empty-folder notice that showed `shown` files.
    void deleteAll(qint64 shown);
    // The person dismissed the kept-copies card.
    void dismissKeptCopies();
    // While the runner's task is an export, the status says "Exporting…" where it would say "Restoring…".
    void setExporting(bool on) { m_exporting = on; }
    // Does this status say something new, as against what was last delivered (a state, problems, a pause, a retry time, the
    // kind of pass)? Progress inside one state is not urgent and is thinned out; this is.
    static bool isUrgent(const RunnerStatus &previous, const RunnerStatus &next);
    // Stops the runner (it asks the pass in progress to pause) and returns once its thread has ended.
    void quit();
    SyncRunner &runner() { return *m_runner; }
    // Files the drive deleted that this computer still holds, and the person's answer for them (comebackmodel.h).
    ComebackModel *comeback() { return &m_comeback; }
    // Linux: puts the file manager marks (emblemmarks.h) on this drive's folder. Does nothing on other systems, where no mark is written, and when
    // the environment has JD_NO_FILE_MARKS. `leaveOut`: this computer's Leave Out list. Call after start().
    void enableMarks(const QString &stateFolder, const std::vector<std::string> &leaveOut);
    // Ends the marks now (true: takes them off first; quit() ends them by the settings otherwise). Returns at once: a worker thread does the rest.
    void stopMarks(bool remove);
    // The Leave Out list changed: the marks follow it. Returns at once.
    void setMarksLeaveOut(const std::vector<std::string> &leaveOut);
    // For the program's last step: waits for the marks to be off, for at most the time they were given to end in (a few seconds), and then goes on.
    void waitMarksStopped();

    // The runner's words as the app says them. `runnerNowMs` is the runner's clock now, `now` the app's.
    static SyncStatus toStatus(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now);

Q_SIGNALS:
    // Conflict copies the drive reports that were not reported before (their names, not their paths).
    void conflictCopiesKept(const QList<jd::ConflictCopy> &copies);

private:
    void apply(const RunnerStatus &st);
    void deliver(const RunnerStatus &st);
    void flush();
    SyncController *m_controller;
    QString m_folder;
    std::unique_ptr<ObjectStore> m_store;   // (before the runner: the device uses it)
    StatusTracker m_tracker;
    Coalescer<RunnerStatus> m_coalescer{200};
    RunnerStatus m_delivered;
    bool m_haveDelivered = false;
    QElapsedTimer m_elapsed;
    QTimer m_flush, m_refresh;
    bool m_quit = false;
    bool m_exporting = false;
    std::set<std::pair<std::string, std::string>> m_seenConflicts;   // the copies already reported (by copy path and other path)
    std::shared_ptr<RunnerClock> m_clock;
    std::unique_ptr<SyncRunner> m_runner;
    std::unique_ptr<ComebackBackend> m_choiceBackend;
    ComebackModel m_comeback;   // (after the runner: it waits for an answer under way, which the runner's thread carries out)
    std::unique_ptr<FileMarks> m_marks;
};

} // namespace jd
