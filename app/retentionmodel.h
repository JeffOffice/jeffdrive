#pragma once
// How long the drive keeps old versions and deleted files (engine/policy.h), as the Drives tab sees it. Every request runs on the
// sync runner's own thread (a request to the bucket never blocks the window) and its answer comes back on the window's thread. Nothing here
// removes anything from the bucket.

#include "cleanplan.h"
#include "policy.h"
#include "syncrunner.h"

#include <QByteArray>
#include <QDateTime>
#include <QObject>
#include <QString>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace jd {

struct RetentionView {
    bool known = false;               // false: the drive could not be asked (not connected, no answer)
    quint64 chosenDays = 0;           // what was chosen last (kForeverDays: Forever)
    quint64 effectiveDays = 0;        // what the drive keeps by now (never shorter than chosen)
    bool pending = false;             // a shorter choice is waiting its 7 days
    QDateTime takesEffect;            // when it takes effect (the computer's time zone); valid only while pending
    bool canUndo = false;
    quint64 previousDays = 0;         // what Undo writes
    QByteArray newestDevice;          // the newest setting this view was made from: an Undo names it, and is refused when it is no longer the newest
    quint64 newestNumber = 0;
    QDateTime now;                    // the drive's own time when this was read (a shorter choice's "takes effect" day is counted from it)
    quint64 unreadable = 0;           // settings of computers that could not be read: the drive keeps everything until they can
};

// What cleanup would do on this drive (engine/cleanplan.h), asked for by the person and read from the bucket: nothing is removed.
struct CleanupView {
    bool known = false;               // false: the drive could not be read
    bool figuresKnown = false;        // the figures below are real (every computer's records could be read)
    quint64 freeableBytes = 0;        // "Can be freed now"
    quint64 heldBytes = 0;            // "Held by pieces still in use"
    bool refused = false;             // a plan would be refused, and why (a jd::Why as an int)
    int why = 0;
    bool paused = false;              // cleanup is paused for the whole drive until a computer is marked as gone
    QString computer;                 // the computer it is about (paused)
    QByteArray device;                // ... and its id, for "This computer is gone for good"
    QDateTime since;                  // from when its records cannot be read, when known
    bool canRetire = false;           // "This computer is gone for good" may be offered for `device` (its records truly cannot be read, or it never stamped)
    bool aboutThisComputer = false;   // `device` is this computer itself: it cannot mark itself as gone
    bool listProven = false;          // the bucket passed the list check: only then are the figures "can be freed now"
    bool listAnswered = false;        // the bucket's list check has an answer: not proven then means the service lagged (cleanup is off)
    QString reason;                   // the refusal in plain words, from the engine
    QString lastReason;               // the engine's own sentence for why the last run did not go on (empty: not kept, a run from an older build)
    QDateTime lastRun;                // the last cleanup this computer ran (invalid: none yet)
    quint64 lastMoved = 0;            // ... what it moved to the drive's trash
    quint64 lastEmptied = 0;          // ... and what it removed from there for good
    bool lastPolicyWait = false;      // ... or why it did not go on: the setting was changed less than a day ago
    quint64 lastRestored = 0;         // ... and what it put back from the trash because it was needed again
    enum class LastRun { None, Done, PolicyWait, Refused, Waiting, Failed };
    LastRun lastOutcome = LastRun::None;   // how the last real run ended
    QDateTime lastChecked;            // the latest look at the drive, when it found nothing changed since the last run
    bool lastUnchanged = false;
};

class RetentionModel : public QObject {
    Q_OBJECT
public:
    // `runner` is not owned and must outlive the model (null: every request says "not connected").
    explicit RetentionModel(SyncRunner *runner, QObject *parent = nullptr);
    ~RetentionModel() override;

    // Asks the drive what it keeps by; answers with changed().
    void refresh();
    // Writes a new choice (days; kForeverDays for Forever) made while the drive showed `seenDays`; answers with changed(), or
    // failed() (and changed() too when the drive's setting was another one: the view is refreshed). One change or Undo at a
    // time: one asked while another is still under way is dropped (the window disables its buttons meanwhile).
    void choose(quint64 days, quint64 seenDays);
    // Writes the value before the pending shorter choice again, if the newest setting is still the one the view named; answers like choose().
    void undo(const QByteArray &newestDevice, quint64 newestNumber);
    // Reads the whole drive to say what cleanup would free (it may take a while on a big drive); answers with cleanupChanged(). Reads only.
    void checkCleanup();
    // "This computer is gone for good" (O4): marks another computer as retired (retired/<id>), then checks again and answers with cleanupChanged().
    void retireComputer(const QByteArray &device);

Q_SIGNALS:
    void changed(const jd::RetentionView &view);
    void cleanupChanged(const jd::CleanupView &view);
    void failed(const QString &why);

private:
    enum class Op { Read, Set, Undo, Cleanup, Retire };
    void start(Op op, quint64 days, quint64 seenDays, const QByteArray &device, quint64 number);
    SyncRunner *m_runner;
    std::shared_ptr<bool> m_alive;
    std::mutex m_mutex;
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> m_threads;
    // One request at a time, in the order asked: a later choice never lands before an earlier one.
    std::mutex m_serial;
    bool m_writing = false;   // a change or Undo is under way (the window's thread only)
};

} // namespace jd

Q_DECLARE_METATYPE(jd::RetentionView)
Q_DECLARE_METATYPE(jd::CleanupView)
