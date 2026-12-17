#pragma once
// Everything the Version History, Deleted Files, and Restore to a Day screens need, as plain data and calls: no widgets.
//
// Every question and every restore goes through SyncRunner::runTask on the runner's own thread, from a thread of this model's,
// so no call here waits for the engine. Answers come back on the window thread as signals. The model must live on the
// window (application) thread, and the runner must outlive it. The destructor stops the restore in progress at its next file,
// drops what is waiting, and joins its thread (which returns once the runner has finished with it), so nothing the model's
// jobs hold can outlive it.
//
// One restore at a time (a second is refused with a sentence); lists and the preview wait their turn behind it on the runner.

#include "history.h"
#include "syncrunner.h"

#include <QDateTime>
#include <QLocale>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimeZone>
#include <memory>
#include <vector>

class QTimer;

namespace jd {

namespace detail {
struct RestoreR;   // what a restore job hands back (in historymodel.cpp)
}

// How a request ended as far as getting to the engine goes.
enum class Fate {
    Done,           // the engine answered (it may still have refused: see the sentence)
    NotConnected,   // no drive is set up here: there is no runner
    NotRunning,     // the runner is not running, or stopped before the job ran
    Failed          // the job threw, or the engine could not answer
};

enum class Avail { Available, NotAvailable, MayNotBeAvailable };

struct VersionRow {
    QDateTime when;
    QString whenText;        // "Today, 2:14 PM", "Yesterday, 4:15 PM", "November 26, 2:14 PM"
    qint64 size = 0;
    QString sizeText;        // "412 KB"
    QString computer;
    bool current = false;
    bool isDelete = false;   // the file was deleted here (there is nothing to restore from this row)
    Avail avail = Avail::Available;
    QString availText;       // "" when available; else "Not available" or "May not be available" (the bucket's answer, never the age)
    QString keptText;        // "Kept until December 24" while a retention that is not Forever still promises the version; else ""
};

struct DeletedRow {
    QString path;
    QString name;
    QString folder;          // "" for the drive's top folder
    QDateTime when;
    QString whenText;
    QString computer;
    qint64 size = 0;
    QString sizeText;
    Avail avail = Avail::Available;
    QString availText;
    QString keptText;        // as in VersionRow
};

// One line of the explanation a Restore to a Day preview gives. The screen draws `emphasized` lines in bold; the text has no markup.
struct PreviewLine {
    enum Kind { Opening, NothingToChange, GoBack, BringBack, MovesToDeleted, NewerLeft, NewerKept, CannotRestore, LeftOut, Download, Reassurance };
    Kind kind = Opening;
    QString text;
    bool emphasized = false;   // true only for MovesToDeleted
};

// A plan for Restore to a Day. `stamp` is what Restore To it must be handed back with.
struct DayPreview {
    bool valid = false;
    QDateTime moment;
    QString folder;
    QString momentText;      // "November 26 at 2:14 PM"
    quint64 goBackFiles = 0, goBackBytes = 0;
    quint64 bringBackFiles = 0, bringBackBytes = 0;
    quint64 newerFiles = 0, newerBytes = 0;
    quint64 sameFiles = 0;
    quint64 unavailableFiles = 0, unavailableBytes = 0;
    quint64 leftOutFiles = 0;           // not in the counts above: their names are on this computer's Leave Out list, so an apply skips them
    quint64 downloadBytes = 0;          // what apply fetches: the two kinds that change, less what cannot be had
    QStringList unavailablePaths;       // the first few (at most kUnavailableListed), each with no reason of its own: they share one
    std::vector<PreviewLine> explanation;   // the sentences, ready to show, in order
    QStringList lines;                  // the same texts, in the same order
    bool nothingToDo = false;
    bool canApply = false;              // false when nothing would change: restore is not offered
    DriveStamp stamp;                   // the moment and the drive as the plan saw them
};

struct RestoreProgress {
    quint64 filesDone = 0, filesTotal = 0;   // filesTotal 0: not known
    quint64 bytesDone = 0, bytesTotal = 0;   // bytesTotal 0: not known
    QString current;                         // the file just finished (the engine names a file when it ends)
    QString text;                            // "Restoring 3 of 12 files"
};

struct RestoreReport {
    enum class Kind { Version, Copy, DeletedFile, DeletedFolder, Day };
    enum class State { Done, Cancelled, Refused, NotConnected, NotRunning, Failed };
    Kind kind = Kind::Version;
    State state = State::Done;
    QString headline;
    QStringList details;       // one sentence each: kept copies, files that could not be restored, and why
    QStringList keptCopies;    // names of copies made of unsaved changes (the sentences above name them too)
    quint64 restored = 0;      // files put back (Done or Cancelled)
    quint64 notRestored = 0;   // files that could not be (see headline and details)
    quint64 bytes = 0;         // what they came to
    bool canContinue = false;  // cancelled: running it again continues
    bool moreFailures = false; // there were more failures than the engine names
};

struct HistoryProblem {
    Fate fate = Fate::Done;
    QString sentence;
};

struct Started {
    bool ok = false;
    QString reason;   // when refused: a sentence the screen can show
};

class HistoryModel : public QObject {
    Q_OBJECT
public:
    struct Options {
        std::function<QDateTime()> now;        // null: the system's
        QLocale locale;                        // dates, numbers, sizes
        QTimeZone zone = QTimeZone::LocalTime; // the day a time falls on
        int pageSize = 50;
        int watchMs = 1000;                    // how often the runner is asked whether the drive changed
        int progressGapMs = 200;               // at most one progress signal per this
        std::function<qint64()> steadyMs;      // null: a steady clock (the progress gap is measured on it)
        HistoryOptions engine;
        bool drivePolicy = true;               // the engine's retention is the drive's effective setting (read now and then); false: engine.retentionMs as given (tests)
        std::function<bool(const std::string &, const std::string &)> killAt;   // tests only: History::killAt (a test slows each file here)
        std::function<void()> onTask;          // tests only: called on the runner's thread as each job starts (it may block or throw)
    };
    // Tests and the export model: asked before a restore starts; a sentence says other work (an export) is running and the restore
    // must wait. (A restore is the work this model refuses to run beside an export.)
    std::function<QString()> otherWork;
    static constexpr int kUnavailableListed = 50;
    static constexpr int kKeptListed = 10;

    // `runner` null: nothing is set up; every request ends NotConnected.
    explicit HistoryModel(SyncRunner *runner, Options options, QObject *parent = nullptr);
    explicit HistoryModel(SyncRunner *runner, QObject *parent = nullptr);
    ~HistoryModel() override;

    // ---- Version History
    // Starts a list for one file (replacing any list); asks for its first page. moreVersions() asks for the next.
    void openVersions(const QString &path);
    void moreVersions();
    const std::vector<VersionRow> &versions() const { return m_versions; }
    qint64 versionsTotal() const { return m_versionsTotal; }
    bool versionsHaveMore() const { return m_versionsHave < m_versionsTotal; }
    bool versionsLoading() const { return m_versionsLoading; }
    QString versionsPath() const { return m_versionsPath; }
    Started restoreVersion(int row);                         // in place
    Started saveVersionAs(int row, const QString &name);     // a copy under another name (a path inside the drive's folder)

    // ---- Deleted Files
    void openDeleted(const QString &folder = QString());
    void moreDeleted();
    const std::vector<DeletedRow> &deleted() const { return m_deleted; }
    qint64 deletedTotal() const { return m_deletedTotal; }
    bool deletedHaveMore() const { return m_deletedMore; }
    bool deletedLoading() const { return m_deletedLoading; }
    Started restoreDeleted(int row);
    Started restoreDeletedFolder(const QString &folder);     // "" is every deleted file

    // ---- Restore to a Day
    Started previewDay(const QDateTime &moment, const QString &folder = QString());
    void cancelPreview();      // stops a preview being made, or one waiting its turn
    void dropPreview();        // lets go of the memory a finished preview holds (the screen is leaving)
    Started applyDay(const DayPreview &preview);   // the preview this model made, handed back as it was

    // ---- One restore at a time
    bool restoring() const { return m_restoring; }
    bool previewing() const { return m_previewing; }
    void cancelRestore();      // stops at the next file; the report says how many were restored

    // ---- State
    HistoryProblem problem() const { return m_problem; }       // Done / empty sentence when all is well
    // The drive changed since a list was read (the sync runner pulled, or published): the lists may be out of date. Nothing is reloaded.
    bool outOfDate() const { return m_outOfDate; }
    QString outOfDateText() const;
    void checkDrive();         // asks the runner now (a timer does it, too)

    // ---- Words (static, so a test or a screen can use them with fixed time and place)
    static QString whenText(const QDateTime &at, const QDateTime &now, const QLocale &locale);
    static QString momentText(const QDateTime &at, const QDateTime &now, const QLocale &locale);
    static QString filesText(quint64 n, const QLocale &locale);       // "1 file", "2 files"
    static QString movedSentence(quint64 n, const QLocale &locale);       // after a day restore: "38 newer files moved to Deleted Files."
    static QString newerKeptSentence(quint64 n, const QLocale &locale);   // newer files with unsaved changes, left in place
    static QString leftOutSentence(quint64 n, const QLocale &locale);   // after a day restore: files skipped for their names
    static std::vector<PreviewLine> previewLines(const DayPreview &p, quint64 goBack, quint64 bringBack, quint64 newer, quint64 newerKept, quint64 unavailable,
                                                 bool newerMoves, const QLocale &locale);
    static QString outcomeSentence(const RestoreOutcome &o);
    static QString folderEmptySentence();  // a restore into a folder that is empty where files are recorded is refused
    static QString fateSentence(Fate fate, const QString &detail = QString());

Q_SIGNALS:
    void versionsChanged();                  // a page arrived (or the list was cleared by openVersions)
    void deletedChanged();
    void listFailed(const QString &sentence);        // a list could not be read; the rows stay as they were
    void previewReady(const jd::DayPreview &preview);
    void previewFailed(const QString &sentence);
    void previewCancelled();
    void restoreStarted();
    void restoreProgress(const jd::RestoreProgress &progress);
    void restoreFinished(const jd::RestoreReport &report);
    void busyChanged();                      // restoring() or previewing() changed
    void outOfDateChanged();
    void problemChanged();

private:
    struct Core;
    struct Token;
    void init();
    QString zoneText(const QDateTime &t) const;
    void setProblem(Fate fate, const QString &detail);
    void clearProblem();
    void markBaseline();
    Started refuseIfBusy(bool forPreview) const;
    Started launchRestore(RestoreReport::Kind kind, quint64 filesTotal, quint64 bytesTotal,
                          std::function<detail::RestoreR(History &, const RestoreControl &)> act);
    void startRestore(RestoreReport::Kind kind, std::shared_ptr<Token> token);
    void finishRestore(const RestoreReport &report);
    void deliverProgress(const RestoreProgress &p);
    VersionRow rowOf(const VersionInfo &v, const QDateTime &now) const;
    DeletedRow rowOf(const DeletedFile &d, const QDateTime &now) const;
    QDateTime nowTime() const;
    void post(std::function<void()> fn);
    template <class R> void submit(std::shared_ptr<Token> token, std::function<R(History &)> work, std::function<void(Fate, const QString &, R &)> done);

    Options m_o;
    SyncRunner *m_runner;
    std::unique_ptr<Core> m_core;
    std::shared_ptr<bool> m_alive;
    QTimer *m_watch = nullptr;

    std::vector<VersionRow> m_versions;
    std::vector<VersionId> m_versionIds;
    QString m_versionsPath;
    qint64 m_versionsTotal = 0, m_versionsHave = 0;
    bool m_versionsLoading = false;
    quint64 m_versionsGen = 0;

    std::vector<DeletedRow> m_deleted;
    QString m_deletedFolder;
    qint64 m_deletedTotal = 0;
    bool m_deletedMore = false, m_deletedLoading = false;
    DeletedCursor m_deletedNext;
    quint64 m_deletedGen = 0;

    bool m_restoring = false, m_previewing = false;
    std::shared_ptr<Token> m_restoreToken, m_previewToken;
    DayPreview m_lastPreview;
    RestoreReport::Kind m_restoreKind = RestoreReport::Kind::Version;

    bool m_outOfDate = false;
    bool m_haveBaseline = false;
    uint64_t m_baseGeneration = 0;
    HistoryProblem m_problem;
};

} // namespace jd

Q_DECLARE_METATYPE(jd::DayPreview)
Q_DECLARE_METATYPE(jd::RestoreProgress)
Q_DECLARE_METATYPE(jd::RestoreReport)
