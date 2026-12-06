#pragma once
// Everything the Share Link page needs, as plain data and calls: no widgets.
//
// A share link is a readable copy of one file, NOT encrypted, kept under "shared/" in the bucket (engine/share.h). This model
// makes them, lists them, makes a fresh link for one, stops one, and sweeps away the ones that expired. Nothing about shares is
// kept on this computer: no setting, no file, no log line. A link is only ever in the signal that hands it to the page.
//
// Nothing here waits for the network on the window thread. Two worker threads of the model's own do the work (one for sending a
// file, one for everything else, so a list can be read while a large file goes up); each job opens its own store the way the
// drive's other code does (makeStore), over the same DriveConfig the runner was opened with, so the secret is loaded in one place.
// Answers come back on the window thread as signals. The model must live on the window (application) thread.
// The destructor stops a send at its next part and drops what is waiting, then waits at most Options::quitWaitMs (2 s) for the
// two threads; one still inside a network request (the engine has no way to cancel one) is let go: everything a thread touches is
// owned by shared_ptr, it posts nothing once the model is gone, and it ends by itself when its request does. A Stop Sharing that
// was not confirmed before quit is not done: the row only goes away when the service confirms, so the share is still there.
//
// One model belongs to one drive configuration. The owner destroys it and makes a new one when the drive is disconnected,
// reconnected, or its keys change. (The model keeps no passphrase and no drive key: a share needs neither.)

#include "driveconfig.h"
#include "storetuning.h"

#include <QDateTime>
#include <QLocale>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVector>

#include <deque>
#include <functional>
#include <memory>
#include <string>

namespace jd {

class S3Store;
class SyncController;
struct ShareEnv;
struct ShareLink;
struct SweepCursor;
struct SyncStatus;

// The four lifetimes a person may choose. (The engine allows any time up to 7 days; the page offers these.)
enum class ShareLifetime { OneHour, OneDay, ThreeDays, SevenDays };

enum class ShareProblemKind {
    None,
    NotConnected,      // no drive is set up here, or its keys are missing
    NotSupported,      // this drive's storage cannot make links (for example, a folder used for trials)
    FolderMissing,     // the JeffDrive folder is not there
    OutsideFolder,     // the file is not inside the JeffDrive folder
    IsLink,            // the file is a shortcut (symbolic link)
    NotAFile,          // a folder or something else that is not an ordinary file
    Missing,           // there is no such file
    NameNotAllowed,    // the file's name cannot be used in a link
    Busy,              // a file is already being sent
    ClockDisagrees,    // this computer's clock and the service's differ by more than 15 minutes
    AccessDenied,      // the service refused the keys
    Unreachable,       // no network, or the service did not answer
    FileChanged,       // the file could not be read, or changed while it was sent
    TookTooLong,       // the link would have expired before the file was sent
    Expired,           // the share has expired
    Gone,              // the share is not in the bucket any more
    NoSuchRow,         // the row is not in the list
    Failed             // anything else
};

struct ShareProblem {
    ShareProblemKind kind = ShareProblemKind::None;
    QString sentence;
    bool ok() const { return kind == ShareProblemKind::None; }
};

struct ShareProgress {
    qint64 sent = 0, total = 0;   // bytes of the file sent so far (a large file counts as each of its parts is done)
};

// A link, the file's name, and when the link expires. The one place a link is held; never logged.
struct ShareReady {
    QString name;
    QString link;
    QDateTime expiry;
};

struct ShareRow {
    enum class State { Live, Expired };   // Expired: past its time, still in the bucket until the cleanup takes it
    QString key;          // the engine's key (the model's own handle; the page does not show it)
    QString name;         // the file's name
    QDateTime expiry;     // local time
    QString expiryText;   // "May 24, 2:14 PM"
    QString expiresText;  // "expires in 3 days", or "expired"
    State state = State::Live;
};

struct ShareSweep {
    int removed = 0, aborted = 0, failed = 0;
    bool more = false;
    bool clockRefused = false;
    ShareProblem problem;   // the sweep could not run (the service did not answer, and so on)
};

class ShareModel : public QObject {
    Q_OBJECT
public:
    struct Options {
        DriveConfig config;                     // what the runner was opened with: the folder and the keys (loaded once, by loadDriveConfig)
        StoreTuning tuning;                     // the proxy and limits the settings give
        // Opens the S3 store for one job; null: makeStore(config, tuning), which must give an S3 store. Called on a worker thread.
        std::function<std::unique_ptr<S3Store>(QString *error)> openStore;
        std::function<int64_t()> now;           // this computer's clock, seconds since 1970; null: the system's
        std::function<qint64()> steadyMs;       // null: a steady clock (progress gap, sweep cap)
        QLocale locale;
        int quitWaitMs = 2000;                  // the destructor waits this long for the two threads, then lets go of them
        int progressGapMs = 200;                // at most one progress signal per this
        int tickMs = 30000;                     // how often the "expires in" words are made again
        int firstSweepMs = 30000;               // from the first "up to date" to the first sweep
        int sweepEveryMs = 3600 * 1000;         // between sweeps
        int sweepAgainMs = 2000;                // between two sweeps when the first said "more"
        int maxSweepsPerHour = 12;              // sweeps started within any hour (the cursor is kept; the next hour goes on)
        size_t sweepWork = 500;                 // removals one sweep may make
        size_t maxShares = 5000, maxScanned = 20000;   // the list's limits
    };

    static constexpr int kDefaultLifetimeIndex = 3;   // 7 days

    explicit ShareModel(Options options, QObject *parent = nullptr);
    ~ShareModel() override;

    // The sync controller whose status tells the model when the drive is up to date and when syncing is paused (by the person, or held back
    // by the program for the metered connection or the battery: the runner's one answer, which the controller shows as Paused).
    // A second call replaces the first; nullptr lets go of the controller.
    void setController(SyncController *controller);
    // The same, fed by hand (a test, or the controller's change): the cleanup waits for the first UpToDate, and starts only while the
    // current status is UpToDate (a due sweep waits for the next one while syncing, offline, paused, or needing the person).
    void noteStatus(const SyncStatus &status);

    // ---- The lifetimes
    static QList<ShareLifetime> lifetimes();                 // the four, shortest first
    static ShareLifetime defaultLifetime() { return ShareLifetime::SevenDays; }
    static int lifetimeSeconds(ShareLifetime l);
    static QString lifetimeLabel(ShareLifetime l);           // "1 hour", "1 day", "3 days", "7 days"

    // ---- Making a share
    // Looks at the path first (no network): a refusal is returned and nothing else happens. Otherwise the send starts and the answer comes as
    // shareFinished or shareFailed (or shareCancelled).
    ShareProblem share(const QString &localPath, ShareLifetime lifetime = ShareLifetime::SevenDays);
    void cancelShare();
    bool sharing() const { return m_sharing; }
    // The path rule alone: a regular file inside the drive's folder, not a link, symlinks and ".." resolved. `resolved` gets the real path.
    static ShareProblem checkFile(const QString &folder, const QString &localPath, QString *resolved = nullptr);

    // ---- The list
    void refresh();
    bool loading() const { return m_loading; }
    bool loaded() const { return m_loaded; }
    const QVector<ShareRow> &rows() const { return m_rows; }
    int rowCount() const { return int(m_rows.size()); }
    bool truncated() const { return m_truncated; }       // more shares than were read
    int skipped() const { return m_skipped; }            // keys under shared/ that are not shares (left alone)
    void updateWords();                                  // makes the times and "expires in" words again (a timer does it, too)

    // Both take the share's key (ShareRow::key), never a row number: the list can change while a question is on the screen.
    // A second call for a key that has one running does nothing.
    // A new link for the time that remains; answered by linkReady or linkFailed.
    ShareProblem copyLink(const QString &key);
    // Stop Sharing: the object is removed; the row goes away when the service says so (stopped), else stopFailed.
    ShareProblem stop(const QString &key);

    // ---- Cleanup
    bool sweeping() const { return m_sweeping; }
    int sweepsInLastHour() const;
    bool sweepIsWaiting() const { return m_waitingForGate; }   // a sweep is due but the status says not now
    int sweepTimerRemainingMs() const { return m_sweepTimer.isActive() ? m_sweepTimer.remainingTime() : -1; }
    bool tickRunning() const { return m_tick.isActive(); }     // runs only while there are rows
    const DriveConfig &config() const;                          // the model's own copy: no passphrase, no drive key

    // ---- Words
    static QString expiresText(const QDateTime &expiry, const QDateTime &now);   // "expires in 3 days", or "expired"
    static QString problemSentence(ShareProblemKind kind);
    // This computer's clock, moved by what the service was last seen to differ by: the "now" the rows' words are made from.
    QDateTime serviceTime() const { return serviceNow(); }

Q_SIGNALS:
    void shareStarted();
    void shareProgress(const jd::ShareProgress &progress);
    void shareFinished(const jd::ShareReady &made);
    void shareFailed(const jd::ShareProblem &problem);
    void shareCancelled();
    void sharingChanged();
    void rowsChanged();
    void loadingChanged();
    void listFailed(const jd::ShareProblem &problem);
    void linkReady(const jd::ShareReady &made);
    void linkFailed(const jd::ShareProblem &problem);
    void stopped(const QString &name);
    void stopFailed(const jd::ShareProblem &problem);
    void swept(const jd::ShareSweep &sweep);

private:
    struct Worker;
    struct Token;
    struct Job;
    friend struct Job;
    qint64 steady() const;
    int64_t localNow() const;
    QDateTime serviceNow() const;
    ShareRow makeRow(const QString &key, const QString &name, qint64 expiry) const;
    void setRows(QVector<ShareRow> rows);
    void setSharing(bool on);
    void noteAdded(const ShareRow &row);
    void noteRemoved(const QString &key);
    void trySweep();
    void startSweep();
    void scheduleSweep(int ms);

    Options m_o;
    std::shared_ptr<const DriveConfig> m_config;   // the one copy of the drive's settings (shared with the jobs)
    std::shared_ptr<const ShareEnv> m_env;         // the one copy of what a job needs (shared, not copied per job)
    std::shared_ptr<ShareLink> m_link;             // jobs post through it; cut at destruction
    std::unique_ptr<Worker> m_sendWorker, m_otherWorker;
    std::shared_ptr<Token> m_token;
    QTimer m_tick, m_sweepTimer;

    bool m_sharing = false;
    bool m_loading = false, m_loaded = false, m_truncated = false;
    int m_skipped = 0;
    QVector<ShareRow> m_rows;
    QSet<QString> m_busyKeys;                      // keys with a Copy Link or Stop Sharing running
    QVector<ShareRow> m_addedWhileLoading;         // shares made while a list was being read (the list may not have them)
    QSet<QString> m_removedWhileLoading;           // shares gone while a list was being read (the list may still have them)
    QMetaObject::Connection m_controllerLink;
    int64_t m_offset = 0;         // seconds the service is ahead, as last measured (0 when it was not believed)

    // The cleanup
    bool m_seenUpToDate = false, m_upToDate = false, m_sweepDue = false, m_waitingForGate = false, m_sweeping = false;
    std::shared_ptr<SweepCursor> m_cursor;   // where a sweep goes on from, kept in memory only
    std::deque<qint64> m_sweepTimes;     // steady ms of the sweeps started in the last hour
};

} // namespace jd

Q_DECLARE_METATYPE(jd::ShareProgress)
Q_DECLARE_METATYPE(jd::ShareReady)
Q_DECLARE_METATYPE(jd::ShareProblem)
Q_DECLARE_METATYPE(jd::ShareSweep)
