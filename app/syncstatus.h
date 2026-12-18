#pragma once
// What JeffDrive is doing, as the tray menu and the Status page say it. Plain
// data and one function that words it: no widgets, no clock, no files.

#include <QDateTime>
#include <QLocale>
#include <QString>
#include <vector>

namespace jd {

// What the Status page can say about one thing that is wrong or worth knowing (the engine's problem kinds, plus the few the
// app tells apart itself: a file the engine could not read for no reason it knows, and no more folder watches).
enum class IssueKind {
    AccessDenied, StorageFull, BucketGone, FolderMissing, DiskFull, DamagedPiece, CouldNotRead, FileNoPermission, NameNotAllowed, Other,
    TooManyFiles, FileInUse, FileLocked, FileLockedIncoming, ConflictKept, NameClash, FolderEmpty, KeptCopy,
    AwaitingChoice, HeldUnsure, ChoiceFailed, DriveTooNew
};
struct Issue {
    IssueKind kind = IssueKind::Other;
    QString path;            // relative to the drive's folder ("" when the issue is not about one file)
    QString otherPath;       // ConflictKept: the other version; NameClash: the name this computer holds instead; KeptCopy: the name the file had; HeldUnsure: why it is held; ChoiceFailed: why it stayed
    qint64 count = 0;        // files this issue stands for when the list names only some of them (0: not counted)
    bool stillWaits = true;  // ChoiceFailed: the engine still has the file in its waiting set (false: it dropped it, and the person is not asked again)
    bool keepFailed = false; // ChoiceFailed: the answer was Keep as Copies (else Delete Here)
    bool operator==(const Issue &o) const { return kind == o.kind && path == o.path && otherPath == o.otherPath && count == o.count && stillWaits == o.stillWaits && keepFailed == o.keepFailed; }
};
// A file that was sent or fetched, for the Recent list.
struct RecentEntry {
    enum Kind { Added, Changed, Deleted };
    QString path;            // relative to the drive's folder
    Kind kind = Changed;
    bool here = true;        // this computer made the change
    QString computer;        // the other computer's name, when known
    QDateTime at;
    bool operator==(const RecentEntry &o) const { return path == o.path && kind == o.kind && here == o.here && computer == o.computer && at == o.at; }
};

struct SyncStatus {
    // Starting: the drive's keys are being fetched from the password store (the window is already up). CannotStart: they could not
    // be (the store is locked and stayed so, or is not there); `reason` says why, and the person can try again.
    enum class State { UpToDate, Syncing, Paused, NeedsYou, NotConnected, Starting, CannotStart };

    State state = State::UpToDate;
    bool setUp = false;          // a drive is set up on this computer
    qint64 fileCount = 0;        // files in the drive (up to date)
    qint64 filesLeft = 0;        // files still to send or fetch (syncing)
    qint64 bytesLeft = 0;        // bytes still to send or fetch
    bool leftIsEstimate = false; // the counts above are a guess (a scan has not finished counting)
    qint64 secondsLeft = -1;     // negative: not known yet
    int problemCount = 0;        // things that need the person (needs you)
    QDateTime pausedUntil;       // invalid: until the person resumes
    QString reason;              // CannotStart: the plain sentence about why
    // What the Status page shows beyond the tray's line (filled by StatusTracker; all of it may be empty).
    bool exporting = false;      // restoring: the task is an export (it says "Exporting…")
    bool restoring = false;      // syncing: the pass is a restore from history (it says "Restoring…", with no upload or download counts)
    bool uploading = false;      // syncing: sending (true) or fetching (false)
    qint64 filesTotal = 0;       // files in this pass so far (it only grows), 0 when not known
    qint64 bytesTotal = 0;       // bytes in this pass so far (it only grows), 0 when not known
    qint64 filesDone = 0;        // files finished in this pass (it never goes back)
    qint64 bytesDone = 0;        // bytes finished in this pass (it never goes back)
    QString currentFile;         // syncing: the file being sent or fetched now (relative path; empty between files)
    QString lastFile;            // syncing: the file finished last (relative path)
    RecentEntry::Kind lastFileKind = RecentEntry::Changed;   // ... and what happened to it
    bool heldByApp = false;      // paused: by the program (not by the person); `heldReason` says why when it is known
    QString heldReason;
    QDateTime lastChecked;       // up to date: when the drive was last looked at
    QDateTime notConnectedSince;
    QDateTime retryAt;           // not connected: when the next try is made
    std::vector<Issue> issues;   // everything the runner lists, as the engine reports it
    std::vector<RecentEntry> recent;   // newest first
    bool keysMissing = false;    // CannotStart: the settings name a drive but its keys are gone from the password store (they can be typed again)

    bool operator==(const SyncStatus &o) const;
    bool operator!=(const SyncStatus &o) const { return !(*this == o); }

    // With no drive set up: "JeffDrive is not set up yet". Otherwise
    // "Up to date · 12,480 files", "Syncing 214 files · about 6 minutes left",
    // "Paused", "1 problem needs you", "Not connected". Numbers are grouped
    // as `locale` does it.
    QString sentence(const QLocale &locale = QLocale()) const;
    // The big line of the Status page: "Everything is up to date" for an up-to-date drive, otherwise the tray's sentence.
    QString headline(const QLocale &locale = QLocale()) const;
    // The second line of the Status page: when a pause ends ("Resumes at
    // 3:42 PM"); empty when there is nothing more to say.
    QString detail(const QDateTime &now, const QLocale &locale = QLocale()) const;
    // The tray shows these two as the paused look, but only Paused is a pause
    // the person can end with Resume Syncing.
    bool canRetry() const { return setUp && state == State::CannotStart; }
    bool looksPaused() const { return state == State::Paused || state == State::NotConnected; }
};

// "less than a minute", "about 6 minutes", "about 1 hour", "about 3 hours".
QString timeLeftText(qint64 seconds, const QLocale &locale = QLocale());

} // namespace jd
