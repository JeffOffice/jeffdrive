#pragma once
// Everything the Status page says, as plain data: the headline, the lines under it, the progress, the buttons that apply,
// the problem rows with their sentences and what to do, and the Recent list. No widgets and no clock: the time is handed
// in, so a test can say what time it is. The page only shows what is here.

#include "syncstatus.h"
#include "trayicons.h"

#include <QDateTime>
#include <QLocale>
#include <QString>
#include <vector>

namespace jd {

enum class RowAction { None, OpenFolder, TryAgain, EnterKeys, DeleteAll, Dismiss, Choose, DismissChoiceProblem };

struct ActionButton {
    RowAction action = RowAction::None;
    QString label;
    bool operator==(const ActionButton &o) const { return action == o.action && label == o.label; }
};

// One problem, in words. "file" is where it is (a name, or the drive's folder); "advice" is what the person can do.
struct ProblemRow {
    IssueKind kind = IssueKind::Other;
    QString sentence;
    QString file;            // the path as the drive knows it (relative), or the folder's own path for a missing folder
    QString advice;
    qint64 count = 1;        // how many files or names the sentence stands for
    QString target;          // OpenFolder: the file whose folder to show (absolute); empty: the drive's folder
    bool needsYou = true;    // false: a note (a file in use, a kept conflict, scanning instead of watching)
    std::vector<ActionButton> actions;   // the first is the main one
    bool operator==(const ProblemRow &o) const;
};

struct RecentRow {
    QString name;            // relative path
    QString path;            // absolute path (what a click shows in its folder); empty with no folder
    QString what;            // "Added here", "Changed on Laptop", "Deleted on another computer"
    QString when;            // "10:42 AM", "Yesterday"
    bool operator==(const RecentRow &o) const { return name == o.name && path == o.path && what == o.what && when == o.when; }
};

struct StatusView {
    TrayMark mark = TrayMark::None;
    QString headline;
    QString detail;          // the line under the headline
    QString extra;           // a second line (not connected: since when and when the next try is)
    // Syncing
    bool showProgress = false;
    int permille = -1;       // 0..1000, or -1 when the amount is not known (the bar then just moves)
    QString activity;        // "Uploading 23 of 214 files"
    QString amount;          // "1.2 MB of 3.4 MB"
    QString current;         // "Uploading “Budget 2026.xlsx”" while it is sent, else "Uploaded “Budget 2026.xlsx”"
    QString trayLine;        // what the tray's tooltip and menu say: "Syncing · Uploading 23 of 214 files", "Up to date, except 1 file"
    // Buttons
    bool setUpVisible = false, openFolderVisible = false, openFolderEnabled = false, pauseVisible = false, pauseIsResume = false;
    bool retryVisible = false, reenterVisible = false;
    // The cards
    QString folder;          // "" when there is none
    QString files;           // "12,480 files" (empty: not known)
    std::vector<ProblemRow> problems;
    std::vector<RecentRow> recent;
    qint64 nextChangeMs = -1;   // the text depends on the time (a countdown, "5 minutes ago"): when it next changes (-1: it does not)
    bool operator==(const StatusView &o) const;
    bool operator!=(const StatusView &o) const { return !(*this == o); }
};

class StatusModel {
public:
    // The most files the Recent list shows (the design's "last ten").
    static constexpr int kRecentMax = 10;

    // `folder`: the drive's folder on this computer ("" if none).
    static StatusView view(const SyncStatus &status, const QDateTime &now, const QString &folder, const QLocale &locale = QLocale());

    // The problem rows for these issues: one row for each kind of problem (each file or name of the same kind goes into
    // its row's count), none twice, the ones that need the person first. `folder` fills in a missing folder's place.
    static std::vector<ProblemRow> problemRows(const std::vector<Issue> &issues, const QString &folder, const QLocale &locale = QLocale());
    static bool needsThePerson(IssueKind kind);
    // What a Try Again button says while its retry is running.
    static QString busyLabel();

    // The folder to show for `path` (a file or folder of the drive, absolute): its own folder, or the nearest one that still exists
    // inside the drive's folder, or the drive's folder. Never one outside the drive's folder (empty when there is no drive folder).
    static QString folderToShow(const QString &driveFolder, const QString &path);

    // "3:42 PM" today, "Yesterday", otherwise the short date.
    static QString whenText(const QDateTime &at, const QDateTime &now, const QLocale &locale = QLocale());
};

// How big the pass now running is, and how far. The runner says what is left, not the total or what is done: this works both
// out. Done never goes back; a plan that grows while it runs only grows the total. A pass the other way is a new pass.
class PassTotals {
public:
    // Call with each status; `inPass` false ends the pass.
    void update(bool inPass, bool uploading, qint64 filesLeft, qint64 bytesLeft);
    qint64 files() const { return m_files; }
    qint64 bytes() const { return m_bytes; }
    qint64 filesDone() const { return m_filesDone; }
    qint64 bytesDone() const { return m_bytesDone; }

private:
    bool m_in = false, m_uploading = false;
    qint64 m_files = 0, m_bytes = 0, m_filesDone = 0, m_bytesDone = 0;
};

} // namespace jd
