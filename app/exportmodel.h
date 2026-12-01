#pragma once
// Everything the Export page needs, as plain data and calls: no widgets.
//
// An export goes through SyncRunner::runTask on the runner's own thread, started from a thread of this model's, so no call here waits
// for the engine. Answers come back on the window thread as signals. The model must live on the window (application) thread, and the
// runner must outlive it. The destructor stops the export at its next round (the engine's own cancel; the sync's pause is never
// touched), and joins its thread.
//
// One export at a time. A restore and an export never run together: each refuses to start while the other runs, and says which.

#include "export.h"
#include "historymodel.h"
#include "runnerbridge.h"
#include "syncrunner.h"

#include <QDate>
#include <QDateTime>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTimeZone>
#include <atomic>
#include <functional>
#include <memory>
#include <thread>

namespace jd {

struct ExportProgress {
    quint64 filesDone = 0, filesTotal = 0;   // filesTotal 0: not known yet
    quint64 bytesTotal = 0;
    QString current;                         // the file just begun (a path in the drive)
};

// How an export that got going ended.
struct ExportSummary {
    quint64 written = 0;        // files written
    quint64 alreadyThere = 0;   // files left as they were (a resumed export)
    quint64 failed = 0;         // files that could not be written
    quint64 bytesWritten = 0;
    quint64 filesTotal = 0;
    QStringList failedPaths;    // the first kFailuresListed, and the reason of each in failedReasons (same order)
    QStringList failedReasons;
    bool cancelled = false;
    bool incomplete = false;    // part of the drive's record could not be read: files may be missing
    QString incompleteReason;   // the engine's words, as a sentence
    QString stopReason;         // the export could not go on (a sentence); empty when it ran to its end or was cancelled
};

class ExportModel : public QObject {
    Q_OBJECT
public:
    struct Options {
        std::function<QDateTime()> now;        // null: the system's
        QTimeZone zone = QTimeZone::LocalTime; // the day an as-of date means
        int progressGapMs = 200;               // at most one progress signal per this
        std::function<qint64()> steadyMs;      // null: a steady clock
        ExportOptions engine;                  // (rounds; tests make them small)
        std::function<bool(const std::string &, const std::string &)> killAt;   // tests only: ExportControl::killAt (a test slows each file here)
        std::function<void()> onTask;          // tests only: called on the runner's thread as the export starts
    };
    static constexpr int kFailuresListed = 50;

    // `runner` null: nothing is set up; every start is refused.
    explicit ExportModel(SyncRunner *runner, Options options, QObject *parent = nullptr);
    explicit ExportModel(SyncRunner *runner, QObject *parent = nullptr);
    ~ExportModel() override;

    // Starts an export into `destination`: the whole drive as it is now (`day` invalid), or as it was at the end of `day` (local time;
    // today and later days are refused); `folder` is a folder of the drive ("" is all of it). A refusal comes back here when it is plain
    // (busy, a day that has not ended); the engine's own refusals (not empty, inside the drive folder, no room) come as refused().
    Started start(const QString &destination, const QDate &day = QDate(), const QString &folder = QString());
    void cancel();
    bool running() const { return m_running; }
    // The latest day an export "as it was" can be made for (yesterday).
    QDate latestDay() const;
    // Does this folder hold an export (made or begun earlier)? Cheap: the engine's marker file is there.
    static bool holdsExport(const QString &folder);

    // A restore and an export refuse each other: the model asks the history model, and the history model asks this one.
    void setHistory(HistoryModel *history);
    // While an export runs the status says "Exporting…" instead of "Restoring…".
    void setBridge(RunnerBridge *bridge);

    static QString refusalSentence(const std::string &engineWords);
    // The engine's answer as the screens show it (the first kFailuresListed failures, the sentences). Public so a test can feed it.
    static ExportSummary summaryOf(const ExportResult &result);

Q_SIGNALS:
    void started();
    void totals(quint64 files, quint64 bytes);
    void progress(const jd::ExportProgress &progress);
    void finished(const jd::ExportSummary &summary);
    void refused(const QString &reason);
    void busyChanged();

private:
    struct Token;
    struct Done;
    void init();
    void post(std::function<void()> fn);
    void deliver(const std::shared_ptr<Done> &done, TaskResult t, const QString &failure);
    void setRunning(bool on);

    Options m_o;
    SyncRunner *m_runner;
    std::shared_ptr<bool> m_alive;
    std::shared_ptr<Token> m_token;
    std::thread m_thread;
    bool m_running = false;
    QPointer<HistoryModel> m_history;
    QPointer<RunnerBridge> m_bridge;
};

} // namespace jd

Q_DECLARE_METATYPE(jd::ExportProgress)
Q_DECLARE_METATYPE(jd::ExportSummary)
