#include "testmain.h"

#include "statuscoalescer.h"
#include "statusmodel.h"
#include "runnerbridge.h"
#include "statustracker.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using jd::ActionButton;
using jd::Issue;
using jd::IssueKind;
using jd::ProblemRow;
using jd::RecentEntry;
using jd::RowAction;
using jd::StatusModel;
using jd::StatusView;
using jd::SyncStatus;
using jd::TrayMark;
using S = SyncStatus::State;

namespace {
const QLocale en(QLocale::English, QLocale::UnitedStates);
const QDateTime now(QDate(2026, 11, 30), QTime(14, 20));
const QString folder = QStringLiteral("/home/alex/JeffDrive");

SyncStatus make(S state)
{
    SyncStatus s;
    s.setUp = true;
    s.state = state;
    s.fileCount = 12480;
    return s;
}
// (the locale may write the space before AM or PM as a narrow no-break space; the sentences are compared with a plain one)
QString plain(QString t) { return t.replace(QChar(0x202F), QLatin1Char(' ')).replace(QChar(0x00A0), QLatin1Char(' ')); }
StatusView view(const SyncStatus &s) { return StatusModel::view(s, now, folder, en); }
Issue issue(IssueKind k, const QString &path = QString(), qint64 count = 0, const QString &other = QString())
{
    Issue i;
    i.kind = k;
    i.path = path;
    i.count = count;
    i.otherPath = other;
    return i;
}
QStringList labels(const ProblemRow &r)
{
    QStringList l;
    for (const ActionButton &a : r.actions) l << a.label;
    return l;
}
jd::Problem problem(jd::ProblemKind k, const std::string &path = std::string(), uint64_t count = 0, const std::string &message = std::string())
{
    jd::Problem p;
    p.kind = k;
    p.path = path;
    p.count = count;
    p.message = message;
    return p;
}
}

class StatusModelTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    // ---- the states
    void upToDateSaysWhenItLastChecked()
    {
        SyncStatus s = make(S::UpToDate);
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Everything is up to date"));
        QCOMPARE(v.detail, QString("12,480 files"));   // (never checked: only the count)
        QCOMPARE(v.mark, TrayMark::Check);
        s.lastChecked = now.addSecs(-30);
        QCOMPARE(plain(view(s).detail), QString::fromUtf8("Checked just now · 12,480 files"));
        s.lastChecked = now.addSecs(-300);
        QCOMPARE(plain(view(s).detail), QString::fromUtf8("Checked 5 minutes ago · 12,480 files"));
        s.lastChecked = now.addSecs(-61);
        QCOMPARE(plain(view(s).detail), QString::fromUtf8("Checked 1 minute ago · 12,480 files"));
        s.lastChecked = now.addSecs(-3 * 3600);
        QCOMPARE(plain(view(s).detail), QString::fromUtf8("Last checked at 11:20 AM · 12,480 files"));
        s.lastChecked = now.addDays(-1);
        QCOMPARE(plain(view(s).detail), QString::fromUtf8("Last checked 11/29/26 at 2:20 PM · 12,480 files"));
        s.fileCount = 1;
        s.lastChecked = now;
        QCOMPARE(plain(view(s).detail), QString::fromUtf8("Checked just now · 1 file"));
        QCOMPARE(view(s).nextChangeMs, qint64(60000));   // (the minute turns over in a minute)
        s.lastChecked = now.addSecs(-61);
        QCOMPARE(view(s).nextChangeMs, qint64(59000));
        s.lastChecked = now.addSecs(-3 * 3600);   // (a time of day: it changes at midnight, when the date is added)
        QCOMPARE(view(s).nextChangeMs, now.msecsTo(QDateTime(now.date().addDays(1), QTime(0, 0))));
        s.lastChecked = QDateTime();
        QCOMPARE(view(s).nextChangeMs, qint64(-1));
        QVERIFY(!view(s).showProgress);
    }
    void syncingShowsWhatItIsDoing()
    {
        SyncStatus s = make(S::Syncing);
        s.uploading = true;
        s.filesTotal = 214;
        s.filesLeft = 191;
        s.filesDone = 23;
        s.bytesTotal = 3565158;
        s.bytesLeft = 3565158 - 1258291;
        s.bytesDone = 1258291;
        s.lastFile = "Budget 2026.xlsx";
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Syncing"));   // (the line under it counts: one number scheme)
        QCOMPARE(v.mark, TrayMark::Arrows);
        QVERIFY(v.showProgress);
        QCOMPARE(v.activity, QString("Uploading 23 of 214 files"));
        QCOMPARE(v.amount, QString::fromUtf8("1.2 MB of 3.4 MB · 35%"));   // (what the bar shows)
        QCOMPARE(v.permille, 352);
        QCOMPARE(v.current, QString::fromUtf8("Uploaded \u201cBudget 2026.xlsx\u201d"));
        // the file in flight wins over the one finished last, and says what is happening to it now
        s.currentFile = "Budget 2027.xlsx";
        QCOMPARE(view(s).current, QString::fromUtf8("Uploading \u201cBudget 2027.xlsx\u201d"));
        s.currentFile.clear();   // (between files: the last finished one again)
        QCOMPARE(view(s).current, QString::fromUtf8("Uploaded \u201cBudget 2026.xlsx\u201d"));
        s.uploading = false;
        s.currentFile = "Trip photos/IMG_0412.jpg";
        QCOMPARE(view(s).current, QString::fromUtf8("Downloading \u201cTrip photos/IMG_0412.jpg\u201d"));
        s.currentFile.clear();
        s.lastFile = "Trip photos/IMG_0412.jpg";
        v = view(s);
        QCOMPARE(v.activity, QString("Downloading 23 of 214 files"));
        QCOMPARE(v.current, QString::fromUtf8("Downloaded \u201cTrip photos/IMG_0412.jpg\u201d"));
        QVERIFY(!view(make(S::UpToDate)).showProgress);
    }
    void theTrayLineIsThePagesOwnWords()
    {
        SyncStatus s = make(S::Syncing);
        s.uploading = true;
        s.filesTotal = 214;
        s.filesDone = 23;
        s.filesLeft = 191;
        QCOMPARE(view(s).trayLine, QString::fromUtf8("Syncing \u00b7 Uploading 23 of 214 files"));
        s.uploading = false;
        QCOMPARE(view(s).trayLine, QString::fromUtf8("Syncing \u00b7 Downloading 23 of 214 files"));
        // a drive with nothing waiting is "Up to date" with its file count; while a file waits it never says that
        s = make(S::UpToDate);
        QCOMPARE(view(s).trayLine, QString::fromUtf8("Up to date \u00b7 12,480 files"));
        s.issues = {issue(IssueKind::FileLocked, "Budget 2026.xlsx")};
        QCOMPARE(view(s).trayLine, QString("Up to date, except 1 file"));
        QCOMPARE(view(s).trayLine, view(s).headline);
        s.issues = {issue(IssueKind::FileInUse, "a.db"), issue(IssueKind::FileInUse, "b.db"), issue(IssueKind::CouldNotRead, "c.db", 3)};
        QCOMPARE(view(s).trayLine, view(s).headline);
        QVERIFY(view(s).trayLine.startsWith("Up to date, except"));
        // the other states are the page's headline
        s = make(S::NeedsYou);
        s.issues = {issue(IssueKind::AccessDenied)};
        QCOMPARE(view(s).trayLine, QString("1 problem needs you"));
        QCOMPARE(view(make(S::Paused)).trayLine, QString("Paused"));
        QCOMPARE(view(make(S::NotConnected)).trayLine, QString("Not connected"));
        QCOMPARE(view(SyncStatus()).trayLine, QString("JeffDrive is not set up yet"));
    }
    void syncingWithAnUnknownSizeJustMoves()
    {
        SyncStatus s = make(S::Syncing);
        s.uploading = true;
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Syncing"));
        QCOMPARE(v.activity, QString("Uploading files"));
        QCOMPARE(v.amount, QString());
        QCOMPARE(v.permille, -1);
        QVERIFY(v.showProgress);
        QVERIFY(v.current.isEmpty());
        s.uploading = false;
        QCOMPARE(view(s).activity, QString("Downloading files"));
        s.filesTotal = 1;
        s.filesLeft = 1;
        QCOMPARE(view(s).activity, QString("Downloading 0 of 1 file"));
        // by files when the bytes are not known (the label then says the same thing as the bar)
        s.filesTotal = 40;
        s.filesLeft = 30;
        s.filesDone = 10;
        QCOMPARE(view(s).permille, 250);
        // a done that is more than the total (the guess was low) cannot go above 1000, and the label never says more than the total
        s.filesDone = 50;
        QCOMPARE(view(s).permille, 1000);
        QCOMPARE(view(s).activity, QString("Downloading 40 of 40 files"));
        s.filesDone = 0;
        QCOMPARE(view(s).permille, 0);
    }
    void aTimeLeftIsShownOnlyWhenItIsSteady()
    {
        SyncStatus s = make(S::Syncing);
        s.filesTotal = s.filesLeft = 214;
        s.secondsLeft = 360;
        s.leftIsEstimate = false;
        QCOMPARE(view(s).headline, QString::fromUtf8("Syncing · about 6 minutes left"));
        s.leftIsEstimate = true;   // (a guess from what the watcher saw)
        QCOMPARE(view(s).headline, QString("Syncing"));
        s.leftIsEstimate = false;
        s.secondsLeft = -1;        // (under 3 seconds of data)
        QCOMPARE(view(s).headline, QString("Syncing"));
    }
    void pausedSaysByWhomAndUntilWhen()
    {
        SyncStatus s = make(S::Paused);
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Paused"));
        QCOMPARE(plain(v.detail), QString("Paused by you. It stays paused until you resume."));
        QCOMPARE(v.mark, TrayMark::Pause);
        QVERIFY(v.pauseIsResume);
        s.pausedUntil = QDateTime(now.date(), QTime(15, 20));
        QCOMPARE(plain(view(s).detail), QString("Paused by you. Resumes at 3:20 PM."));
        s.pausedUntil = QDateTime(now.date().addDays(1), QTime(6, 0));
        QCOMPARE(plain(view(s).detail), QString("Paused by you. Resumes Tuesday, December 1, 2026 at 6:00 AM."));
        QVERIFY(!view(make(S::UpToDate)).pauseIsResume);
    }
    void notConnectedSaysSinceWhenAndWhenItTriesAgain()
    {
        SyncStatus s = make(S::NotConnected);
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Not connected"));
        QCOMPARE(v.detail, QString("JeffDrive will sync when the connection is back."));
        QCOMPARE(v.extra, QString());
        QCOMPARE(v.mark, TrayMark::Pause);   // (the design: no connection shows as paused, not as a problem)
        s.notConnectedSince = QDateTime(now.date(), QTime(14, 10));
        QCOMPARE(plain(view(s).extra), QString("Not connected since 2:10 PM."));
        s.retryAt = now.addSecs(12);
        QCOMPARE(plain(view(s).extra), QString("Not connected since 2:10 PM. Trying again in 12 seconds."));
        QCOMPARE(view(s).nextChangeMs, qint64(1000));   // (the second turns over in a second)
        s.retryAt = now.addMSecs(11500);
        QCOMPARE(view(s).nextChangeMs, qint64(500));
        s.retryAt = now.addMSecs(1200);   // (rounded up: never "in 0 seconds" while it waits)
        QCOMPARE(plain(view(s).extra), QString("Not connected since 2:10 PM. Trying again in 2 seconds."));
        s.retryAt = now.addMSecs(1000);
        QCOMPARE(plain(view(s).extra), QString("Not connected since 2:10 PM. Trying again in 1 second."));
        s.retryAt = now.addSecs(-1);
        QCOMPARE(plain(view(s).extra), QString("Not connected since 2:10 PM. Trying again now."));
        QCOMPARE(view(s).nextChangeMs, qint64(-1));
        s.notConnectedSince = now.addDays(-1);
        s.retryAt = QDateTime();
        QCOMPARE(plain(view(s).extra), QString("Not connected since 11/29/26 at 2:20 PM."));
        QVERIFY(view(s).problems.empty());   // not a problem
    }
    void startingAndCouldNotStart()
    {
        StatusView v = view(make(S::Starting));
        QCOMPARE(v.headline, QString("Starting JeffDrive"));
        QCOMPARE(v.mark, TrayMark::Arrows);
        QVERIFY(!v.pauseVisible && !v.retryVisible);
        SyncStatus s = make(S::CannotStart);
        s.reason = "The password store is locked.";
        v = view(s);
        QCOMPARE(v.headline, QString("JeffDrive could not start"));
        QCOMPARE(v.detail, QString("The password store is locked."));
        QCOMPARE(v.mark, TrayMark::Exclamation);
        QVERIFY(v.retryVisible && !v.reenterVisible && !v.pauseVisible);
        s.keysMissing = true;
        QVERIFY(view(s).reenterVisible);
    }
    void notSetUp()
    {
        const StatusView v = view(SyncStatus());
        QCOMPARE(v.headline, QString("JeffDrive is not set up yet"));
        QVERIFY(v.setUpVisible);
        QVERIFY(!v.openFolderVisible && !v.pauseVisible && !v.retryVisible && !v.reenterVisible);
        QCOMPARE(v.mark, TrayMark::None);
        QVERIFY(v.problems.empty() && v.recent.empty());
        QVERIFY(v.folder.isEmpty());
    }
    void buttonsFollowTheState()
    {
        StatusView v = view(make(S::UpToDate));
        QVERIFY(v.openFolderVisible && v.openFolderEnabled && v.pauseVisible && !v.setUpVisible && !v.retryVisible);
        QVERIFY(!StatusModel::view(make(S::UpToDate), now, QString(), en).openFolderEnabled);
        for (S st : {S::Syncing, S::NotConnected, S::NeedsYou, S::Paused}) QVERIFY(view(make(st)).pauseVisible);
        QCOMPARE(v.folder, folder);
        QCOMPARE(v.files, QString("12,480 files"));
    }
    void theHeadlineCountsTheProblemsOnTheScreen()
    {
        SyncStatus s = make(S::NeedsYou);
        s.problemCount = 14;   // (the runner counts every file; the page shows one problem for them)
        s.issues = {issue(IssueKind::CouldNotRead, "a.txt", 14), issue(IssueKind::CouldNotRead, "b.txt", 14), issue(IssueKind::AccessDenied)};
        QCOMPARE(view(s).headline, QString("2 problems need you"));
        s.issues = {issue(IssueKind::CouldNotRead, "a.txt", 14)};
        QCOMPARE(view(s).headline, QString("1 problem needs you"));
        QCOMPARE(view(s).mark, TrayMark::Exclamation);
        s.issues.clear();   // (a needs-you with nothing listed: the runner's own count)
        QCOMPARE(view(s).headline, QString("14 problems need you"));
    }

    void theLastFileLineSaysWhatHappenedInTheRightWords()
    {
        SyncStatus s = make(S::Syncing);
        s.uploading = true;
        s.filesTotal = 4;
        s.filesLeft = 3;
        s.filesDone = 1;
        s.lastFile = "gone.txt";
        s.lastFileKind = RecentEntry::Deleted;
        QCOMPARE(view(s).current, QString::fromUtf8("Removed \u201cgone.txt\u201d"));
        s.lastFileKind = RecentEntry::Added;
        QCOMPARE(view(s).current, QString::fromUtf8("Uploaded \u201cgone.txt\u201d"));
        s.lastFileKind = RecentEntry::Changed;
        QCOMPARE(view(s).current, QString::fromUtf8("Uploaded \u201cgone.txt\u201d"));
        s.uploading = false;
        QCOMPARE(view(s).current, QString::fromUtf8("Downloaded \u201cgone.txt\u201d"));
        s.lastFileKind = RecentEntry::Deleted;
        QCOMPARE(view(s).current, QString::fromUtf8("Removed \u201cgone.txt\u201d"));
    }
    void theBarAndTheAmountSayTheSameThing()
    {
        SyncStatus s = make(S::Syncing);
        s.uploading = true;
        s.filesTotal = 2;
        s.filesLeft = 1;
        s.filesDone = 1;
        s.bytesTotal = 1000;
        s.bytesLeft = 990;
        s.bytesDone = 10;
        const StatusView v = view(s);
        QCOMPARE(v.permille, 10);   // (one of two files, but 1% of the bytes: the bar goes by the bytes, and says so)
        QVERIFY(v.amount.endsWith("1%"));
        QCOMPARE(v.activity, QString("Uploading 1 of 2 files"));
    }
    void upToDateIsNotSaidWhileAFileIsWaiting()
    {
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::FileInUse, "Mail.db")};
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Up to date, except 1 file"));
        QVERIFY(v.mark != TrayMark::Check);
        QVERIFY(v.mark != TrayMark::Exclamation);
        s.issues = {issue(IssueKind::FileInUse, "Mail.db", 12)};
        QCOMPARE(view(s).headline, QString("Up to date, except 12 files"));
        s.issues = {issue(IssueKind::FileInUse, "a.db"), issue(IssueKind::FileInUse, "b.db"), issue(IssueKind::CouldNotRead, "c.db", 3)};
        QCOMPARE(view(s).headline, QString("Up to date, except 5 files"));
        // a kept conflict, and not watching every folder, do not hold it back
        s.issues = {issue(IssueKind::ConflictKept, "B (x).xlsx", 0, "B.xlsx"), issue(IssueKind::TooManyFiles)};
        v = view(s);
        QCOMPARE(v.headline, QString("Everything is up to date"));
        QCOMPARE(v.mark, TrayMark::Check);
        // what needs the person keeps the red headline
        s = make(S::NeedsYou);
        s.issues = {issue(IssueKind::AccessDenied), issue(IssueKind::FileInUse, "Mail.db")};
        QCOMPARE(view(s).headline, QString("1 problem needs you"));
        QCOMPARE(view(s).mark, TrayMark::Exclamation);
    }
    void aPauseByTheProgramHasItsOwnSentence()
    {
        SyncStatus s = make(S::Paused);
        s.heldByApp = true;
        StatusView v = view(s);
        QCOMPARE(v.detail, QString("Paused by JeffDrive. It will go on by itself."));
        QVERIFY(!v.pauseVisible);   // (there is nothing for the person to resume)
        s.heldReason = "this computer is on battery power";
        QCOMPARE(view(s).detail, QString("Paused by JeffDrive because this computer is on battery power. It will go on by itself."));
        s.heldByApp = false;
        QCOMPARE(view(s).detail, QString("Paused by you. It stays paused until you resume."));
        QVERIFY(view(s).pauseVisible);
    }
    void manyKeptConflictsAreOneCard()
    {
        std::vector<Issue> list;
        for (int i = 0; i < 3; ++i) list.push_back(issue(IssueKind::ConflictKept, QString("F%1 (changed on Laptop).txt").arg(i), 0, QString("F%1.txt").arg(i)));
        QCOMPARE(StatusModel::problemRows(list, folder, en).size(), size_t(3));   // (up to three have a card each)
        for (int i = 3; i < 14; ++i) list.push_back(issue(IssueKind::ConflictKept, QString("F%1 (changed on Laptop).txt").arg(i), 0, QString("F%1.txt").arg(i)));
        const auto rows = StatusModel::problemRows(list, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("Both versions of 14 files were kept."));
        QCOMPARE(rows[0].count, qint64(14));
        QCOMPARE(labels(rows[0]), QStringList({"Show Them"}));
        QCOMPARE(rows[0].actions[0].action, RowAction::OpenFolder);
        QVERIFY(rows[0].target.isEmpty());   // (the drive's folder)
        QVERIFY(!rows[0].needsYou);
    }
    void aNameClashHasItsOwnRowThatNamesBothFiles()
    {
        auto rows = StatusModel::problemRows({issue(IssueKind::NameClash, "Sub/q.dat", 0, "Q.dat")}, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].kind, IssueKind::NameClash);
        QCOMPARE(rows[0].sentence, QString::fromUtf8("\u201cq.dat\u201d was not synced, because \u201cQ.dat\u201d is already in the same folder and this computer treats capital and small letters as the same."));
        QCOMPARE(rows[0].advice, QString("Nothing has been lost. Rename one of the files on a computer that has both."));
        QCOMPARE(rows[0].file, QString("Sub/q.dat"));
        QVERIFY(!rows[0].needsYou);
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "a.dat", 3, "A.dat"), issue(IssueKind::NameClash, "b.dat", 3, "B.dat")}, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("3 files were not synced, because this computer cannot have two names in the same folder that differ only in capital letters."));
        QCOMPARE(rows[0].count, qint64(3));
        // the row's folder button lands on the file that is on the disk
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "Sub/q.dat", 0, "Q.dat")}, folder, en);
        QCOMPARE(rows[0].target, folder + "/Sub/Q.dat");
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "q.dat", 0, "Q.dat")}, folder, en);
        QCOMPARE(rows[0].target, folder + "/Q.dat");
        // names that differ in more than capitals (accents written two ways, a short name) do not get the sentence about capitals
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "Report.docx", 0, "REPORT~1.DOC")}, folder, en);
        QCOMPARE(rows[0].sentence, QString::fromUtf8("\u201cReport.docx\u201d was not synced, because this computer treats its name as the same as \u201cREPORT~1.DOC\u201d, which is already in the same folder."));
        // names are plain text: markup, and a percent sign that looks like a place for the next name, are shown as they are
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "<b>x%2.txt", 0, "<B>X%2.txt")}, folder, en);
        QCOMPARE(rows[0].sentence, QString::fromUtf8("\u201c<b>x%2.txt\u201d was not synced, because \u201c<B>X%2.txt\u201d is already in the same folder and this computer treats capital and small letters as the same."));
    }
    void aLookAlikeNameClashSaysTheNamesLookTheSameAndAnythingElseKeepsTheOldWords()
    {
        // one accented letter stored two ways: e + combining acute, then the single composed letter
        const QString decomposed = QString("re") + QChar(0x0301) + QString("sume") + QChar(0x0301) + QString(".doc");
        const QString composed = QString("r") + QChar(0x00e9) + QString("sum") + QChar(0x00e9) + QString(".doc");
        QVERIFY(decomposed != composed);
        auto rows = StatusModel::problemRows({issue(IssueKind::NameClash, "Sub/" + decomposed, 0, composed)}, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("A second file named \u201c") + decomposed + QString("\u201d was not synced. Its name looks the same as one already in the folder but is stored differently, and this computer treats the two as the same."));
        QCOMPARE(rows[0].sentence.count(decomposed), 1);
        QCOMPARE(rows[0].advice, QString("Nothing has been lost. Rename either file on a computer that has both."));
        // a short name looks different: today's words and advice
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "PROGRA~1", 0, "Program Files")}, folder, en);
        QCOMPARE(rows[0].sentence, QString::fromUtf8("\u201cPROGRA~1\u201d was not synced, because this computer treats its name as the same as \u201cProgram Files\u201d, which is already in the same folder."));
        QCOMPARE(rows[0].advice, QString("Nothing has been lost. Rename one of the files on a computer that has both."));
        // capitals only: the owner's sentence
        rows = StatusModel::problemRows({issue(IssueKind::NameClash, "q.dat", 0, "Q.dat")}, folder, en);
        QVERIFY(rows[0].sentence.contains("treats capital and small letters as the same."));
        QCOMPARE(rows[0].advice, QString("Nothing has been lost. Rename one of the files on a computer that has both."));
    }
    void aNameClashCountsInTheUpToDateHeadlineAndGoesWhenTheListEmpties()
    {
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::NameClash, "q.dat", 0, "Q.dat")};
        StatusView v = view(s);
        QCOMPARE(v.headline, QString("Up to date, except 1 file"));
        QCOMPARE(v.problems.size(), size_t(1));
        s.issues = {issue(IssueKind::NameClash, "q.dat", 4, "Q.dat"), issue(IssueKind::FileInUse, "Mail.db")};
        QCOMPARE(view(s).headline, QString("Up to date, except 5 files"));
        s.issues.clear();
        v = view(s);
        QCOMPARE(v.headline, QString("Everything is up to date"));
        QVERIFY(v.problems.empty());
    }
    void aRowSaysWhichFolderItShows()
    {
        // one file: its folder; many files, or none: the drive's folder
        auto rows = StatusModel::problemRows({issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 1)}, folder, en);
        QCOMPARE(rows[0].target, folder + "/Trip photos/IMG_0412.jpg");
        rows = StatusModel::problemRows({issue(IssueKind::CouldNotRead, "a.txt", 12)}, folder, en);
        QVERIFY(rows[0].target.isEmpty());
        rows = StatusModel::problemRows({issue(IssueKind::FileInUse, "a.db"), issue(IssueKind::FileInUse, "b.db")}, folder, en);
        QVERIFY(rows[0].target.isEmpty());
        rows = StatusModel::problemRows({issue(IssueKind::ConflictKept, "Sub/B (x).xlsx", 0, "Sub/B.xlsx")}, folder, en);
        QCOMPARE(rows[0].target, folder + "/Sub/B (x).xlsx");
        QVERIFY(StatusModel::problemRows({issue(IssueKind::AccessDenied)}, folder, en)[0].target.isEmpty());
    }
    void aFolderThatIsGoneShowsTheNearestOneThatIsNot()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString drive = dir.filePath("drive");
        QVERIFY(QDir().mkpath(drive + "/Trip/2026"));
        QFile f(drive + "/Trip/2026/a.jpg");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/Trip/2026/a.jpg"), drive + "/Trip/2026");   // (the file's own folder)
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/Trip/2026/gone.jpg"), drive + "/Trip/2026");
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/Trip/Nope/Deeper/gone.jpg"), drive + "/Trip");
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/Nope/gone.jpg"), drive);
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/top.txt"), drive);
        // never outside the drive's folder
        QCOMPARE(StatusModel::folderToShow(drive, dir.path() + "/other/x.txt"), drive);
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/../elsewhere/x.txt"), drive);
        QCOMPARE(StatusModel::folderToShow(drive, drive + "/Trip/../../x.txt"), drive);
        QVERIFY(QDir().mkpath(dir.filePath("outside")));
        QString why;
        const bool linked = jdtest::makeLink(dir.filePath("outside"), drive + "/Link", &why);   // (a link that leaves the folder)
#ifndef Q_OS_WIN
        QVERIFY2(linked, qPrintable(why));   // (only Windows may refuse the link; here the row must run)
#endif
        if (linked)
            QCOMPARE(StatusModel::folderToShow(drive, drive + "/Link/x.txt"), drive);
        else
            qWarning("no symbolic link here, so the row through one is not tried: %s", qPrintable(why));
        QCOMPARE(StatusModel::folderToShow(QString(), drive + "/a.txt"), QString());
    }

    // ---- the problems
    void everyKindHasASentenceAdviceAndAction()
    {
        struct Case {
            Issue in;
            QString sentence, file, advice;
            QStringList actions;
            bool needsYou;
        };
        const QString tryAgain = "Try Again", openFolder = "Open Folder", keys = QString::fromUtf8("Enter the Keys Again…");
        const QList<Case> cases = {
            {issue(IssueKind::AccessDenied), "Your storage service turned down JeffDrive's access keys.", QString(),
             "Nothing has been lost. Syncing is waiting. This usually means the keys were deleted or replaced at your storage service.", {keys, tryAgain}, true},
            {issue(IssueKind::StorageFull), "Your storage service says it is full.", QString(),
             "Nothing has been lost. Syncing is waiting. Free some space at your storage service, or raise its limit, and then try again.", {tryAgain}, true},
            {issue(IssueKind::BucketGone), "The bucket JeffDrive uses cannot be found.", QString(),
             "It may have been deleted or renamed at your storage service. Nothing on this computer was changed. Put it back, or enter the keys of a bucket that holds your drive.",
             {keys, tryAgain}, true},
            {issue(IssueKind::FolderMissing), "The JeffDrive folder is missing.", folder,
             "It may have been moved, renamed, or deleted, or its disk may be unplugged. Put it back where it was, and syncing will start again.", {tryAgain}, true},
            {issue(IssueKind::DiskFull), "This computer is out of space.", QString(),
             "Free some space on this computer, and syncing will go on. Nothing has been lost.", {tryAgain}, true},
            {issue(IssueKind::DamagedPiece), "Part of your drive in storage failed its check.", QString(),
             "The files on this computer are untouched. JeffDrive will keep trying, and another of your computers may hold a good copy.", {tryAgain}, true},
            {issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg"), "A file could not be read.", "Trip photos/IMG_0412.jpg",
             "Another program may be using it, or JeffDrive may not be allowed to open it. JeffDrive will keep trying.", {openFolder}, true},
            {issue(IssueKind::NameNotAllowed, "Notes: draft?.txt"), "A name cannot be used on this storage.", "Notes: draft?.txt",
             "Rename it, and JeffDrive will send it. Everything else keeps syncing.", {openFolder}, true},
            {issue(IssueKind::Other), "Something is stopping JeffDrive from syncing.", QString(),
             "JeffDrive will try again by itself, and you can try again now.", {tryAgain}, true},
            {issue(IssueKind::DriveTooNew), "This drive was set up by a newer JeffDrive. Update JeffDrive to open it.", QString(),
             "Nothing has been lost or changed. JeffDrive will open this drive after you update it and start it again.", {}, true},
            {issue(IssueKind::TooManyFiles), "JeffDrive cannot watch every folder at once.", QString(),
             "This computer has no more folder watches to give, so JeffDrive looks for changes every 30 seconds instead of at once. Your files are still syncing.", {}, false},
            {issue(IssueKind::FileInUse, "Mail.db"), "A file is in use and keeps changing.", "Mail.db",
             "JeffDrive will send it when it has been still for a few seconds.", {openFolder}, false},
            {issue(IssueKind::FileLocked, "Budget 2026.xlsx"), "A file is open in another program.", "Budget 2026.xlsx",
             "JeffDrive will send it when the other program lets go of it.", {openFolder}, false},
            {issue(IssueKind::FileLockedIncoming, "Budget 2026.xlsx"), "A file is open in another program.", "Budget 2026.xlsx",
             "A newer version is waiting. JeffDrive will bring it in when this file is closed.", {openFolder}, false},
            {issue(IssueKind::FileNoPermission, "Secret.txt"), "JeffDrive is not allowed to read it.", "Secret.txt",
             "Check the file's permissions. Everything else keeps syncing, and JeffDrive will keep trying.", {openFolder}, true},
            {issue(IssueKind::ConflictKept, "Budget 2026 (changed on Laptop).xlsx", 0, "Budget 2026.xlsx"), u8"Both versions of \u201cBudget 2026.xlsx\u201d were kept.",
             QString(), u8"The copy \u201cBudget 2026 (changed on Laptop).xlsx\u201d is saved beside it.", {"Show Both"}, false},
        };
        for (const Case &c : cases) {
            const auto rows = StatusModel::problemRows({c.in}, folder, en);
            QVERIFY2(rows.size() == 1, qPrintable(c.sentence));
            const ProblemRow &r = rows[0];
            QCOMPARE(r.kind, c.in.kind);
            QCOMPARE(r.sentence, c.sentence);
            QCOMPARE(r.file, c.file);
            QCOMPARE(r.advice, c.advice);
            QCOMPARE(labels(r), c.actions);
            QCOMPARE(r.needsYou, c.needsYou);
            QCOMPARE(r.count, qint64(1));
            QCOMPARE(StatusModel::needsThePerson(c.in.kind), c.needsYou);
            // plain text: no leftover placeholder, ends with a period, no doubled spaces
            for (const QString &t : {r.sentence, r.advice}) {
                QVERIFY2(!t.contains('%') && !t.contains("  "), qPrintable(t));
                QVERIFY2(t.endsWith('.'), qPrintable(t));
            }
        }
        QCOMPARE(cases.size(), 16);   // every IssueKind
        QCOMPARE(int(IssueKind::ConflictKept) + 1, 15);
    }
    void anEmptyFolderSaysHowManyFilesItHeldAndOffersDeleteAll()
    {
        const QString tryAgain = "Try Again";
        auto row = [&](qint64 n) { return StatusModel::problemRows({issue(IssueKind::FolderEmpty, QString(), n)}, folder, en)[0]; };
        ProblemRow r = row(1240);
        QCOMPARE(r.sentence, QString("This folder is empty."));
        QCOMPARE(r.file, folder);
        QCOMPARE(r.advice, QString("It held 1,240 files at the last sync. If the disk is disconnected, reconnect it. To delete these files from the drive, choose Delete All."));
        QCOMPARE(labels(r), QStringList({tryAgain, "Delete All"}));
        QCOMPARE(r.actions[1].action, RowAction::DeleteAll);
        QCOMPARE(r.count, qint64(1240));
        QVERIFY(r.needsYou);
        QCOMPARE(row(1).advice, QString("It held 1 file at the last sync. If the disk is disconnected, reconnect it. To delete this file from the drive, choose Delete All."));
        QCOMPARE(row(1).count, qint64(1));
        QVERIFY(StatusModel::needsThePerson(IssueKind::FolderEmpty));
    }
    void anEmptyFolderAfterAStoppedRestoreSaysSo()
    {
        const QString sentence = "A restore was stopped before it finished.";
        ProblemRow plain = StatusModel::problemRows({issue(IssueKind::FolderEmpty, QString(), 12)}, folder, en)[0];
        QVERIFY(!plain.advice.contains(sentence));
        ProblemRow r = StatusModel::problemRows({issue(IssueKind::FolderEmpty, QString(), 12, "restore-stopped")}, folder, en)[0];
        QVERIFY(r.advice.startsWith(plain.advice));
        QVERIFY(r.advice.endsWith(" " + sentence));
        QCOMPARE(r.actions.size(), plain.actions.size());
        // The engine's problem carries it to the row.
        jd::RunnerStatus st;
        jd::Problem p;
        p.kind = jd::ProblemKind::FolderEmpty;
        p.count = 12;
        p.otherPath = "restore-stopped";
        st.problems.push_back(p);
        QCOMPARE(jd::StatusTracker::issuesFrom(st).at(0).otherPath, QString("restore-stopped"));
        st.problems[0].otherPath.clear();
        QVERIFY(jd::StatusTracker::issuesFrom(st).at(0).otherPath.isEmpty());
    }
    void theActionsMeanWhatTheyDo()
    {
        const auto keys = StatusModel::problemRows({issue(IssueKind::AccessDenied)}, folder, en)[0];
        QCOMPARE(keys.actions.size(), size_t(2));
        QCOMPARE(keys.actions[0].action, RowAction::EnterKeys);
        QCOMPARE(keys.actions[1].action, RowAction::TryAgain);
        QCOMPARE(StatusModel::problemRows({issue(IssueKind::DiskFull)}, folder, en)[0].actions[0].action, RowAction::TryAgain);
        QCOMPARE(StatusModel::problemRows({issue(IssueKind::FileInUse, "a")}, folder, en)[0].actions[0].action, RowAction::OpenFolder);
    }
    void aRepeatedProblemIsOneRowWithACount()
    {
        auto rows = StatusModel::problemRows({issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12), issue(IssueKind::CouldNotRead, "Trip photos/IMG_0413.jpg", 12)}, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].count, qint64(12));
        QCOMPARE(rows[0].sentence, QString("12 files could not be read."));
        QCOMPARE(rows[0].file, QString("Trip photos/IMG_0412.jpg and 11 more"));
        // without a count, the files named are the count
        rows = StatusModel::problemRows({issue(IssueKind::FileInUse, "a.db"), issue(IssueKind::FileInUse, "b.db"), issue(IssueKind::FileInUse, "c.db")}, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("3 files are in use and keep changing."));
        QCOMPARE(rows[0].advice, QString("JeffDrive will send them when they have been still for a few seconds."));
        QCOMPARE(rows[0].file, QString("a.db and 2 more"));
        rows = StatusModel::problemRows({issue(IssueKind::NameNotAllowed, "a?"), issue(IssueKind::NameNotAllowed, "b:")}, folder, en);
        QCOMPARE(rows[0].sentence, QString("2 names cannot be used on this storage."));
        QCOMPARE(rows[0].advice, QString("Rename them, and JeffDrive will send them. Everything else keeps syncing."));
        rows = StatusModel::problemRows({issue(IssueKind::CouldNotRead, QString(), 1500)}, folder, en);
        QCOMPARE(rows[0].sentence, QString("1,500 files could not be read."));
        QCOMPARE(rows[0].file, QString());
    }
    void noProblemIsShownTwice()
    {
        const Issue a = issue(IssueKind::AccessDenied);
        QCOMPARE(StatusModel::problemRows({a, a, a}, folder, en).size(), size_t(1));
        const Issue f = issue(IssueKind::FileInUse, "Mail.db");
        QCOMPARE(StatusModel::problemRows({f, f}, folder, en).size(), size_t(1));
        QCOMPARE(StatusModel::problemRows({f, f}, folder, en)[0].count, qint64(1));
        // two conflicts are two rows; the same conflict twice is one
        const Issue c1 = issue(IssueKind::ConflictKept, "Budget (changed on Laptop).xlsx", 0, "Budget.xlsx");
        const Issue c2 = issue(IssueKind::ConflictKept, "Plan (changed on Laptop).docx", 0, "Plan.docx");
        QCOMPARE(StatusModel::problemRows({c1, c2, c1}, folder, en).size(), size_t(2));
    }
    void theOnesThatNeedYouComeFirst()
    {
        const auto rows = StatusModel::problemRows({issue(IssueKind::ConflictKept, "c (x).txt", 0, "c.txt"), issue(IssueKind::FileInUse, "m.db"),
                                                    issue(IssueKind::CouldNotRead, "r.txt"), issue(IssueKind::AccessDenied), issue(IssueKind::DiskFull)}, folder, en);
        QList<IssueKind> kinds;
        for (const ProblemRow &r : rows) kinds << r.kind;
        QCOMPARE(kinds, QList<IssueKind>({IssueKind::AccessDenied, IssueKind::DiskFull, IssueKind::CouldNotRead, IssueKind::FileInUse, IssueKind::ConflictKept}));
    }
    void problemsClearThemselvesWhenTheCauseGoes()
    {
        SyncStatus s = make(S::NeedsYou);
        s.issues = {issue(IssueKind::AccessDenied), issue(IssueKind::ConflictKept, "b (x).txt", 0, "b.txt")};
        QCOMPARE(view(s).problems.size(), size_t(2));
        s.state = S::UpToDate;   // the runner's next status lists only what is still wrong
        s.issues = {issue(IssueKind::ConflictKept, "b (x).txt", 0, "b.txt")};
        StatusView v = view(s);
        QCOMPARE(v.problems.size(), size_t(1));
        QCOMPARE(v.headline, QString("Everything is up to date"));
        s.issues.clear();
        QVERIFY(view(s).problems.empty());
    }

    // ---- the engine's words
    void everyEngineKindMapsToARow()
    {
        using PK = jd::ProblemKind;
        jd::RunnerStatus st;
        st.problems = {problem(PK::AccessDenied), problem(PK::BucketUnreachable), problem(PK::DiskFull), problem(PK::NameNotAllowedHere, "Notes: draft?.txt"),
                       problem(PK::FileInUse, "Mail.db"), problem(PK::FolderMissing), problem(PK::DamagedPiece), problem(PK::ConflictKept, "B (x).xlsx"),
                       problem(PK::Other, "Trip photos/IMG_0412.jpg", 3, "3 files could not be read; trying again"), problem(PK::Other, std::string(), 0, "something"),
                       problem(PK::FileLocked, "Budget 2026.xlsx", 1), problem(PK::FileNoPermission, "Secret.txt", 1), problem(PK::BucketGone), problem(PK::StorageFull), problem(PK::DriveTooNew, std::string(), 0, "This drive was set up by a newer JeffDrive.")};
        st.problems[7].otherPath = "B.xlsx";
        const auto issues = jd::StatusTracker::issuesFrom(st);
        QList<IssueKind> kinds;
        for (const Issue &i : issues) kinds << i.kind;
        // (BucketUnreachable is "not connected", never a problem)
        QCOMPARE(kinds, QList<IssueKind>({IssueKind::AccessDenied, IssueKind::DiskFull, IssueKind::NameNotAllowed, IssueKind::FileInUse, IssueKind::FolderMissing,
                                          IssueKind::DamagedPiece, IssueKind::ConflictKept, IssueKind::CouldNotRead, IssueKind::Other,
                                          IssueKind::FileLocked, IssueKind::FileNoPermission, IssueKind::BucketGone, IssueKind::StorageFull, IssueKind::DriveTooNew}));
        QCOMPARE(issues[9].path, QString("Budget 2026.xlsx"));
        QCOMPARE(issues[10].path, QString("Secret.txt"));
        QCOMPARE(issues[2].path, QString("Notes: draft?.txt"));
        QCOMPARE(issues[6].otherPath, QString("B.xlsx"));
        QCOMPARE(issues[7].count, qint64(3));
        // the words of an engine message decide nothing: a message that names a full bucket is still just "something"
        st.problems = {problem(PK::Other, std::string(), 0, "the bucket does not exist (NoSuchBucket)"), problem(PK::Other, std::string(), 0, "QuotaExceeded: the account is full")};
        const auto two = jd::StatusTracker::issuesFrom(st);
        QCOMPARE(two[0].kind, IssueKind::Other);
        QCOMPARE(two[1].kind, IssueKind::Other);
        // no more folder watches
        st.problems.clear();
        st.ranOutOfWatches = true;
        QCOMPARE(jd::StatusTracker::issuesFrom(st).at(0).kind, IssueKind::TooManyFiles);
        st.ranOutOfWatches = false;
        QVERIFY(jd::StatusTracker::issuesFrom(st).empty());
    }
    void aHeldFileThatCannotBeReplacedIsNotAHeldFileThatCannotBeSent()
    {
        // the engine tells them apart, and so does the app
        jd::RunnerStatus st;
        st.problems = {problem(jd::ProblemKind::FileLockedIncoming, "Mail.db", 1), problem(jd::ProblemKind::FileLocked, "Budget.xlsx", 1)};
        const auto issues = jd::StatusTracker::issuesFrom(st);
        QCOMPARE(issues.at(0).kind, IssueKind::FileLockedIncoming);
        QCOMPARE(issues.at(0).path, QString("Mail.db"));
        QCOMPARE(issues.at(1).kind, IssueKind::FileLocked);
        QCOMPARE(jd::RunnerBridge::toStatus(st, 0, now).problemCount, 0);   // (neither needs the person)
        // two rows, each with its own count and words; the headline counts both
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::FileLocked, "Budget.xlsx", 2), issue(IssueKind::FileLocked, "Notes.docx", 2),
                    issue(IssueKind::FileLockedIncoming, "Mail.db", 5), issue(IssueKind::FileLockedIncoming, "Photos.db", 5)};
        const auto rows = StatusModel::problemRows(s.issues, folder, en);
        QCOMPARE(rows.size(), size_t(2));
        QCOMPARE(rows[0].kind, IssueKind::FileLocked);
        QCOMPARE(rows[0].sentence, QString("2 files are open in another program."));
        QCOMPARE(rows[0].advice, QString("JeffDrive will send them when the other program lets go of them."));
        QCOMPARE(rows[0].count, qint64(2));
        QCOMPARE(rows[1].kind, IssueKind::FileLockedIncoming);
        QCOMPARE(rows[1].sentence, QString("5 files are open in another program."));
        QCOMPARE(rows[1].advice, QString("Newer versions are waiting. JeffDrive will bring them in when these files are closed."));
        QCOMPARE(rows[1].count, qint64(5));
        QCOMPARE(view(s).headline, QString("Up to date, except 7 files"));
        // one of each is two files, not one
        s.issues = {issue(IssueKind::FileLocked, "Budget.xlsx", 1), issue(IssueKind::FileLockedIncoming, "Mail.db", 1)};
        QCOMPARE(view(s).headline, QString("Up to date, except 2 files"));
    }
    void keptCopiesAreOneNoteCardThatNamesThemAndCanBeDismissed()
    {
        // the engine's kind reaches the page as its own kind, and is not a problem for the headline
        jd::RunnerStatus st;
        st.problems = {problem(jd::ProblemKind::KeptCopy, "f1 (kept copy 1).txt", 1, "")};
        st.problems[0].otherPath = "f1.txt";
        const auto issues = jd::StatusTracker::issuesFrom(st);
        QCOMPARE(issues.at(0).kind, IssueKind::KeptCopy);
        QCOMPARE(issues.at(0).otherPath, QString("f1.txt"));
        QCOMPARE(jd::RunnerBridge::toStatus(st, 0, now).problemCount, 0);
        QVERIFY(!StatusModel::needsThePerson(IssueKind::KeptCopy));
        auto rows = StatusModel::problemRows(issues, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("1 file was kept as a copy."));
        QCOMPARE(rows[0].file, QString("f1 (kept copy 1).txt"));
        QVERIFY(!rows[0].needsYou);
        QCOMPARE(rows[0].target, folder + "/f1 (kept copy 1).txt");
        QCOMPARE(rows[0].actions.size(), size_t(2));
        QCOMPARE(rows[0].actions[0].label, QString("Show in Folder"));
        QCOMPARE(rows[0].actions[1].action, jd::RowAction::Dismiss);
        // five of seven listed: the first three, then "and N more"; the count is the engine's
        std::vector<Issue> list;
        for (int i = 1; i <= 5; ++i) list.push_back(issue(IssueKind::KeptCopy, QString("f%1 (kept copy 1).txt").arg(i), 7, QString("f%1.txt").arg(i)));
        rows = StatusModel::problemRows(list, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("7 files were kept as copies."));
        QCOMPARE(rows[0].advice, QString("This computer had lost track of the folder, and these files did not match the drive. They are named “… (kept copy 1)”. Check them and delete the ones you do not need."));
        QCOMPARE(rows[0].file, QString("f1 (kept copy 1).txt\nf2 (kept copy 1).txt\nf3 (kept copy 1).txt\nand 4 more"));
        // a drive that is up to date stays up to date: the note does not make a file wait
        SyncStatus s = make(S::UpToDate);
        s.issues = list;
        QCOMPARE(view(s).headline, QString("Everything is up to date"));
    }
    void filesWaitingForTheChoiceAreOneCardThatReopensTheNotice()
    {
        std::vector<Issue> list;
        for (int i = 1; i <= 5; ++i) list.push_back(issue(IssueKind::AwaitingChoice, QString("Letters/Letter %1.docx").arg(i), 5));
        auto rows = StatusModel::problemRows(list, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("5 files are waiting for your choice."));
        QCOMPARE(rows[0].advice, QString("They were deleted from the drive earlier, and this computer still has copies. Nothing has been sent to the drive for them."));
        QCOMPARE(rows[0].file, QString("Letters/Letter 1.docx\nLetters/Letter 2.docx\nLetters/Letter 3.docx\nand 2 more"));
        QVERIFY(!rows[0].needsYou);   // (a note: the folder is not in trouble)
        QCOMPARE(rows[0].actions.size(), size_t(1));
        QCOMPARE(rows[0].actions[0].action, jd::RowAction::Choose);
        QCOMPARE(rows[0].actions[0].label, QString("Choose…"));
        rows = StatusModel::problemRows({issue(IssueKind::AwaitingChoice, "a.txt", 1)}, folder, en);
        QCOMPARE(rows[0].sentence, QString("1 file is waiting for your choice."));
        QCOMPARE(rows[0].advice, QString("It was deleted from the drive earlier, and this computer still has a copy. Nothing has been sent to the drive for it."));
        // the drive is not "everything up to date" while they wait
        SyncStatus s = make(S::UpToDate);
        s.issues = list;
        QCOMPARE(view(s).headline, QString("Up to date, except 5 files"));
    }
    void filesHeldBackAreSaidWithTheReason()
    {
        const QString why = "The drive could not be asked whether these files were deleted.";
        std::vector<Issue> list = {issue(IssueKind::HeldUnsure, "a.txt", 2, why), issue(IssueKind::HeldUnsure, "b.txt", 2, why)};
        auto rows = StatusModel::problemRows(list, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("Some files are not backed up yet."));
        QCOMPARE(rows[0].advice, why);
        QCOMPARE(rows[0].file, QString("a.txt\nb.txt"));
        QVERIFY(!rows[0].needsYou);
        QCOMPARE(rows[0].actions[0].action, jd::RowAction::TryAgain);
        SyncStatus s = make(S::UpToDate);
        s.issues = list;
        QCOMPARE(view(s).headline, QString("Up to date, except 2 files"));
    }
    void aFileThatCouldNotBeMovedToTheTrashIsNamedWithItsSentenceAndCanBeDismissed()
    {
        const QString why = "The Trash would not take it.";
        auto rows = StatusModel::problemRows({issue(IssueKind::ChoiceFailed, "a.txt", 2, why), issue(IssueKind::ChoiceFailed, "b.txt", 2, "It is on a disk with no Trash.")}, folder, en);
        QCOMPARE(rows.size(), size_t(1));
        QCOMPARE(rows[0].sentence, QString("2 files could not be deleted here."));
        QCOMPARE(rows[0].advice, QString("They are still on this computer and still wait for your choice."));
        QCOMPARE(rows[0].file, QString("a.txt: The Trash would not take it.\nb.txt: It is on a disk with no Trash."));
        QCOMPARE(rows[0].actions.back().action, jd::RowAction::DismissChoiceProblem);
        rows = StatusModel::problemRows({issue(IssueKind::ChoiceFailed, "a.txt", 1, why)}, folder, en);
        QCOMPARE(rows[0].sentence, QString("1 file could not be deleted here."));
        QCOMPARE(rows[0].advice, QString("It is still on this computer and still waits for your choice."));
        // it is not a second count of the files that wait
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::AwaitingChoice, "a.txt", 1), issue(IssueKind::ChoiceFailed, "a.txt", 1, why)};
        QCOMPARE(view(s).headline, QString("Up to date, except 1 file"));
    }
    void theChoiceCardIsTrueWhetherTheFilesStillWaitOrTheEngineDroppedThem()
    {
        auto failed = [](const QString &path, bool waits, bool keep, qint64 count) {
            Issue i = issue(IssueKind::ChoiceFailed, path, count, "It changed.");
            i.stillWaits = waits;
            i.keepFailed = keep;
            return i;
        };
        auto row = [&](std::vector<Issue> list) { return StatusModel::problemRows(list, folder, en).at(0); };
        QCOMPARE(row({failed("a.txt", true, false, 1)}).advice, QString("It is still on this computer and still waits for your choice."));
        QCOMPARE(row({failed("a.txt", false, false, 1)}).advice, QString("It is still on this computer, but it no longer waits for your choice."));
        QCOMPARE(row({failed("a.txt", false, false, 2), failed("b.txt", false, false, 2)}).advice, QString("They are still on this computer, but they no longer wait for your choice."));
        QCOMPARE(row({failed("a.txt", true, false, 2), failed("b.txt", false, false, 2)}).advice, QString("They are still on this computer. Some still wait for your choice, and the rest no longer do."));
        QCOMPARE(row({failed("a.txt", true, true, 1)}).sentence, QString("1 file could not be kept as a copy."));
        QCOMPARE(row({failed("a.txt", true, true, 2), failed("b.txt", true, true, 2)}).sentence, QString("2 files could not be kept as copies."));
        QCOMPARE(row({failed("a.txt", true, false, 1)}).sentence, QString("1 file could not be deleted here."));
    }
    void filesThatWaitForTheChoiceRaiseTheTrayMarkAndSayWhatTheyWaitFor()
    {
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::AwaitingChoice, "a.txt", 2), issue(IssueKind::AwaitingChoice, "b.txt", 2)};
        StatusView v = view(s);
        QCOMPARE(v.mark, TrayMark::Exclamation);   // (the window may be hidden to the tray: the icon is what the person sees)
        QCOMPARE(v.trayLine, QString("2 files are waiting for your choice."));
        s.issues = {issue(IssueKind::AwaitingChoice, "a.txt", 1)};
        QCOMPARE(view(s).trayLine, QString("1 file is waiting for your choice."));
        QCOMPARE(view(s).headline, QString("Up to date, except 1 file"));
        // a file held by another program is not asked of the person: the quiet icon stays
        s.issues = {issue(IssueKind::FileLocked, "a.db")};
        QCOMPARE(view(s).mark, TrayMark::None);
        // a drive that is syncing keeps its own mark and line
        s = make(S::Syncing);
        s.issues = {issue(IssueKind::AwaitingChoice, "a.txt", 1)};
        QCOMPARE(view(s).mark, TrayMark::Arrows);
    }
    void aFileTheEngineCannotReadForNoReasonItKnowsIsCouldNotRead()
    {
        jd::RunnerStatus st;
        st.problems = {problem(jd::ProblemKind::Other, "Mail.db", 1, "1 file could not be read; trying again")};
        QCOMPARE(jd::StatusTracker::issuesFrom(st).at(0).kind, IssueKind::CouldNotRead);
        // a file another program holds, and one this user may not read, are the engine's own kinds
        st.problems = {problem(jd::ProblemKind::FileLocked, "Mail.db", 1), problem(jd::ProblemKind::FileNoPermission, "Mail.db", 1)};
        const auto issues = jd::StatusTracker::issuesFrom(st);
        QCOMPARE(issues.at(0).kind, IssueKind::FileLocked);
        QCOMPARE(issues.at(1).kind, IssueKind::FileNoPermission);
        // only the one that needs the person counts as a problem for the headline
        QCOMPARE(jd::RunnerBridge::toStatus(st, 0, now).problemCount, 1);
    }

    // ---- the tracker
    void theTrackerKeepsThePassTotalAndTheDirection()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::Syncing;
        st.leftIsEstimate = true;
        st.filesLeft = 214;
        st.bytesLeft = 5000;
        SyncStatus a = t.update(st, 1000, now);
        QVERIFY(a.uploading);
        QCOMPARE(a.filesTotal, qint64(214));
        QCOMPARE(a.bytesTotal, qint64(5000));
        st.filesLeft = 200;
        st.bytesLeft = 4000;
        a = t.update(st, 2000, now);
        QCOMPARE(a.filesTotal, qint64(214));
        QCOMPARE(a.filesLeft, qint64(200));
        st.leftIsEstimate = false;   // a pull
        st.filesLeft = 7;
        st.bytesLeft = 70;
        a = t.update(st, 3000, now);
        QVERIFY(!a.uploading);
        QCOMPARE(a.filesTotal, qint64(7));   // a new pass (the other way): its own total, not the largest of both
        QCOMPARE(a.bytesTotal, qint64(70));
        st.state = jd::RunState::UpToDate;   // the pass is over: the next one starts again
        st.filesLeft = st.bytesLeft = 0;
        a = t.update(st, 4000, now);
        QCOMPARE(a.filesTotal, qint64(0));
        st.state = jd::RunState::Syncing;
        st.filesLeft = 3;
        QCOMPARE(t.update(st, 5000, now).filesTotal, qint64(3));
    }
    void theTrackerRemembersSinceWhenItWasNotConnected()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::NotConnected;
        st.retryAtMs = 9000;
        SyncStatus a = t.update(st, 4000, now);
        QCOMPARE(a.notConnectedSince, now);
        QCOMPARE(a.retryAt, now.addMSecs(5000));
        a = t.update(st, 6000, now.addSecs(2));
        QCOMPARE(a.notConnectedSince, now);   // still the first time
        st.state = jd::RunState::UpToDate;
        st.retryAtMs = 0;
        a = t.update(st, 7000, now.addSecs(3));
        QVERIFY(!a.notConnectedSince.isValid() && !a.retryAt.isValid());
        st.state = jd::RunState::NotConnected;
        a = t.update(st, 8000, now.addSecs(60));
        QCOMPARE(a.notConnectedSince, now.addSecs(60));
    }
    void theTrackerNotesWhenTheDriveWasLastLookedAt()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::UpToDate;
        QVERIFY(!t.update(st, 0, now).lastChecked.isValid());   // nothing has been looked at yet
        st.pollPasses = 1;
        QCOMPARE(t.update(st, 0, now.addSecs(1)).lastChecked, now.addSecs(1));
        QCOMPARE(t.update(st, 0, now.addSecs(100)).lastChecked, now.addSecs(1));   // nothing was looked at since
        st.pollPasses = 2;
        QCOMPARE(t.update(st, 0, now.addSecs(200)).lastChecked, now.addSecs(200));
        st.pullPasses = 1;
        QCOMPARE(t.update(st, 0, now.addSecs(300)).lastChecked, now.addSecs(300));
        st.publishPasses = 1;   // (sending is not looking)
        QCOMPARE(t.update(st, 0, now.addSecs(400)).lastChecked, now.addSecs(300));
    }
    void aCheckThatFailedOrWasPausedIsNotACheck()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::UpToDate;
        st.pollPasses = 1;
        QCOMPARE(t.update(st, 0, now).lastChecked, now);
        // a poll that failed: the pass counter goes up and the drive is not connected
        st.pollPasses = 2;
        st.state = jd::RunState::NotConnected;
        st.problems = {problem(jd::ProblemKind::BucketUnreachable)};
        QCOMPARE(t.update(st, 0, now.addSecs(10)).lastChecked, now);
        // a pass the pause cut short
        st.problems.clear();
        st.pollPasses = 3;
        st.state = jd::RunState::Paused;
        st.pausedByUser = true;
        QCOMPARE(t.update(st, 0, now.addSecs(20)).lastChecked, now);
        // one the bucket refused
        st.pausedByUser = false;
        st.pullPasses = 1;
        st.state = jd::RunState::NeedsAttention;
        st.problems = {problem(jd::ProblemKind::AccessDenied)};
        QCOMPARE(t.update(st, 0, now.addSecs(30)).lastChecked, now);
        // and the next good one counts
        st.problems.clear();
        st.state = jd::RunState::UpToDate;
        st.pollPasses = 4;
        QCOMPARE(t.update(st, 0, now.addSecs(40)).lastChecked, now.addSecs(40));
    }
    void theRunnersStartingStateIsStartingNotSyncing()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;   // (a runner's first state)
        QCOMPARE(st.state, jd::RunState::Starting);
        const SyncStatus a = t.update(st, 0, now);
        QCOMPARE(a.state, S::Starting);
        QCOMPARE(view(a).headline, QString("Starting JeffDrive"));
        QVERIFY(!view(a).showProgress);
        QCOMPARE(jd::RunnerBridge::toStatus(st, 0, now).state, S::Starting);
    }
    void notConnectedSinceSurvivesAPauseAndOnlyARealReconnectResetsIt()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::NotConnected;
        QCOMPARE(t.update(st, 0, now).notConnectedSince, now);
        st.state = jd::RunState::Paused;   // the person pauses, and resumes, while still offline
        st.pausedByUser = true;
        t.update(st, 0, now.addSecs(60));
        st.state = jd::RunState::NotConnected;
        st.pausedByUser = false;
        QCOMPARE(t.update(st, 0, now.addSecs(120)).notConnectedSince, now);
        st.state = jd::RunState::UpToDate;   // really back
        t.update(st, 0, now.addSecs(130));
        st.state = jd::RunState::NotConnected;
        QCOMPARE(t.update(st, 0, now.addSecs(200)).notConnectedSince, now.addSecs(200));
    }
    void upToDateIsNotSaidBetweenAnUploadAndItsDownload()
    {
        // What the runner really sends for a publish that is followed by a pull: Syncing all through (the runner keeps the state between
        // the two), the pass counters going up one at a time, and up to date only when the pull has ended. The tracker adds nothing.
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::UpToDate;
        t.update(st, 0, now);
        st.state = jd::RunState::Syncing;
        st.leftIsEstimate = true;
        st.uploading = true;
        st.filesLeft = 5;
        st.bytesLeft = 500;
        QCOMPARE(t.update(st, 1000, now).state, S::Syncing);
        // the publish has ended and its pull has not begun: the runner still says Syncing, sending, nothing left
        st.filesLeft = st.bytesLeft = 0;
        st.leftIsEstimate = false;
        st.publishPasses = 1;
        SyncStatus a = t.update(st, 1500, now);
        QCOMPARE(a.state, S::Syncing);
        QVERIFY(a.uploading);
        QCOMPARE(a.filesDone, qint64(5));
        QCOMPARE(a.filesTotal, qint64(5));
        QCOMPARE(view(a).headline, QString("Syncing"));
        // and a long time later (nothing holds it for a moment: the runner decides)
        QCOMPARE(t.update(st, 90000, now).state, S::Syncing);
        // the pull starts: its own pass
        st.uploading = false;
        st.filesLeft = 3;
        st.bytesLeft = 30;
        a = t.update(st, 1600, now);
        QVERIFY(!a.uploading);
        QCOMPARE(a.filesTotal, qint64(3));
        QCOMPARE(a.filesDone, qint64(0));
        // the pull is done: now it is up to date
        st.state = jd::RunState::UpToDate;
        st.filesLeft = st.bytesLeft = 0;
        st.pullPasses = 1;
        QCOMPARE(t.update(st, 1800, now).state, S::UpToDate);
        QCOMPARE(t.update(st, 9000, now).state, S::UpToDate);
    }
    void anUploadWithNoDownloadAfterItIsUpToDateAtOnce()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::Syncing;
        st.leftIsEstimate = true;
        st.uploading = true;
        st.filesLeft = 5;
        t.update(st, 1000, now);
        // the publish wrote nothing, so no pull follows: the runner says up to date, and so does the page, with no wait
        st.state = jd::RunState::UpToDate;
        st.filesLeft = 0;
        st.leftIsEstimate = false;
        st.uploading = false;
        st.publishPasses = 1;
        QCOMPARE(t.update(st, 1001, now).state, S::UpToDate);
    }
    void theFileInFlightIsCarriedAndOnlyWhileSyncing()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::Syncing;
        st.uploading = true;
        st.leftIsEstimate = true;
        st.filesLeft = 3;
        st.currentFile = "Budget 2026.xlsx";
        SyncStatus a = t.update(st, 1000, now);
        QCOMPARE(a.currentFile, QString("Budget 2026.xlsx"));
        QVERIFY(view(a).current.contains(QString::fromUtf8("Uploading \u201cBudget 2026.xlsx\u201d")));
        st.state = jd::RunState::UpToDate;
        st.currentFile.clear();
        QVERIFY(t.update(st, 2000, now).currentFile.isEmpty());
    }
    void theLastFileLineKnowsWhatHappenedToTheFile()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::UpToDate;
        t.update(st, 1000, now);
        st.state = jd::RunState::Syncing;
        st.filesLeft = 4;
        t.update(st, 1100, now);   // (the pass has begun)
        jd::RecentChange c;
        c.path = "gone.txt";
        c.kind = jd::RecentChange::Deleted;
        c.atMs = 1200;
        st.recent = {c};
        const SyncStatus a = t.update(st, 1300, now);
        QCOMPARE(a.lastFile, QString("gone.txt"));
        QCOMPARE(a.lastFileKind, RecentEntry::Deleted);
    }
    void thePassNeverGoesBackAndItsTotalOnlyGrows()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::Syncing;
        st.filesLeft = 214;
        st.bytesLeft = 2140;
        SyncStatus a = t.update(st, 1000, now);
        QCOMPARE(a.filesDone, qint64(0));
        st.filesLeft = 100;
        st.bytesLeft = 1000;
        a = t.update(st, 2000, now);
        QCOMPARE(a.filesDone, qint64(114));
        QCOMPARE(a.bytesDone, qint64(1140));
        // the plan grew by 50 files: what is done stays done, and the total grows
        st.filesLeft = 150;
        st.bytesLeft = 1500;
        a = t.update(st, 3000, now);
        QCOMPARE(a.filesDone, qint64(114));
        QCOMPARE(a.filesTotal, qint64(264));
        QCOMPARE(a.bytesDone, qint64(1140));
        QCOMPARE(a.bytesTotal, qint64(2640));
        st.filesLeft = 50;
        st.bytesLeft = 500;
        a = t.update(st, 4000, now);
        QCOMPARE(a.filesDone, qint64(214));
        QCOMPARE(a.filesTotal, qint64(264));
    }
    void theTrackerNamesTheFileFinishedLast()
    {
        jd::StatusTracker t;
        jd::RunnerStatus st;
        st.state = jd::RunState::UpToDate;
        jd::RecentChange old;
        old.path = "old.txt";
        old.atMs = 100;
        st.recent = {old};
        t.update(st, 1000, now);
        st.state = jd::RunState::Syncing;
        st.leftIsEstimate = true;
        st.filesLeft = 5;
        QCOMPARE(t.update(st, 1100, now).lastFile, QString());   // nothing finished in this pass yet
        jd::RecentChange c;
        c.path = "Budget 2026.xlsx";
        c.atMs = 1200;
        c.kind = jd::RecentChange::Changed;
        st.recent.insert(st.recent.begin(), c);
        SyncStatus a = t.update(st, 1300, now);
        QCOMPARE(a.lastFile, QString("Budget 2026.xlsx"));
        QCOMPARE(a.lastFileKind, RecentEntry::Changed);
        QCOMPARE(a.recent.size(), size_t(2));
        QCOMPARE(a.recent[0].path, QString("Budget 2026.xlsx"));
        QVERIFY(a.recent[0].here);
        QCOMPARE(a.recent[0].at, now.addMSecs(-100));
    }

    // ---- the Recent list
    void recentRowsSayWhatHappenedAndWhen()
    {
        SyncStatus s = make(S::UpToDate);
        auto entry = [](const QString &p, RecentEntry::Kind k, bool here, const QString &by, const QDateTime &at) {
            RecentEntry e;
            e.path = p;
            e.kind = k;
            e.here = here;
            e.computer = by;
            e.at = at;
            return e;
        };
        s.recent = {entry("Budget 2027.xlsx", RecentEntry::Changed, false, "Laptop", QDateTime(now.date(), QTime(10, 42))),
                    entry("Letters/Zoning appeal.docx", RecentEntry::Added, true, QString(), QDateTime(now.date(), QTime(9, 15))),
                    entry("Photos/2026/IMG_2291.jpg", RecentEntry::Deleted, false, "Laptop", now.addDays(-1)),
                    entry("old.txt", RecentEntry::Deleted, false, QString(), now.addDays(-5)),
                    entry("new.txt", RecentEntry::Changed, true, QString(), now.addSecs(-10))};
        const auto r = view(s).recent;
        QCOMPARE(r.size(), size_t(5));
        QCOMPARE(r[0].name, QString("Budget 2027.xlsx"));
        QCOMPARE(r[0].what, QString("Changed on Laptop"));
        QCOMPARE(plain(r[0].when), QString("10:42 AM"));
        QCOMPARE(r[0].path, folder + "/Budget 2027.xlsx");
        QCOMPARE(r[1].what, QString("Added here"));
        QCOMPARE(plain(r[1].when), QString("9:15 AM"));
        QCOMPARE(r[2].what, QString("Deleted on Laptop"));
        QCOMPARE(r[2].when, QString("Yesterday"));
        QCOMPARE(r[3].what, QString("Deleted on another computer"));
        QCOMPARE(r[3].when, QString("11/25/26"));
        QCOMPARE(r[4].what, QString("Changed here"));
        QCOMPARE(StatusModel::view(s, now, QString(), en).recent[0].path, QString());   // no folder: nothing to show
    }
    void recentIsBounded()
    {
        SyncStatus s = make(S::UpToDate);
        for (int i = 0; i < 50; ++i) {
            RecentEntry e;
            e.path = QString("f%1.txt").arg(i);
            e.at = now;
            s.recent.push_back(e);
        }
        const auto r = view(s).recent;
        QCOMPARE(r.size(), size_t(StatusModel::kRecentMax));
        QCOMPARE(r.front().name, QString("f0.txt"));   // newest first
    }

    // ---- cheap updates
    void aSameStatusIsTheSameView()
    {
        SyncStatus s = make(S::Syncing);
        s.filesTotal = s.filesLeft = 10;
        s.issues = {issue(IssueKind::FileInUse, "a")};
        QVERIFY(view(s) == view(s));
        SyncStatus t = s;
        t.filesDone = 1;   // (the headline no longer counts what is left: what is done is on the line under it)
        QVERIFY(view(s) != view(t));
        // what is not visible does not make a different view (the runner's counts below one file, a second of "checked")
        SyncStatus u = s;
        u.secondsLeft = 5;
        u.leftIsEstimate = true;
        QVERIFY(view(s) == view(u));
        SyncStatus up = make(S::UpToDate);
        up.lastChecked = now.addSecs(-5);
        SyncStatus up2 = up;
        up2.lastChecked = now.addSecs(-8);
        QVERIFY(view(up) == view(up2));
        QVERIFY(s == s && !(s == t));
    }
    void theCoalescerLetsAboutFivePerSecondThrough()
    {
        jd::Coalescer<int> c(200);
        int delivered = 0, last = -1;
        qint64 clock = 1000;
        // 100 messages in one second, 10 ms apart; a timer takes the waiting one when it is due
        for (int i = 0; i < 100; ++i, clock += 10) {
            if (auto v = c.take(clock)) { ++delivered; last = *v; }
            if (auto v = c.offer(i, clock)) { ++delivered; last = *v; }
        }
        QVERIFY2(delivered >= 5 && delivered <= 6, qPrintable(QString::number(delivered)));
        // the newest is never lost
        clock += 250;
        if (auto v = c.take(clock)) { ++delivered; last = *v; }
        QCOMPARE(last, 99);
        QVERIFY(!c.waiting());
    }
    void anUrgentOneDropsTheOneThatWasWaiting()
    {
        jd::Coalescer<int> c(200);
        QVERIFY(c.offer(1, 0));
        QVERIFY(!c.offer(2, 10));
        QVERIFY(c.waiting());
        QCOMPARE(*c.offer(3, 20, true), 3);   // (the state changed: it goes at once, and the older one is not sent after it)
        QVERIFY(!c.waiting());
        QVERIFY(!c.take(1000).has_value());
        QVERIFY(!c.offer(4, 30));
        c.clear();
        QVERIFY(!c.waiting());
        QVERIFY(!c.take(1000).has_value());
    }
    void theCoalescerSendsTheFirstAtOnceAndKeepsOnlyTheNewest()
    {
        jd::Coalescer<int> c(200);
        QVERIFY(c.offer(1, 0).has_value());
        QVERIFY(!c.offer(2, 50).has_value());
        QVERIFY(!c.offer(3, 80).has_value());
        QCOMPARE(c.msUntilDue(100), qint64(100));
        QVERIFY(!c.take(150).has_value());
        QCOMPARE(c.take(200).value_or(-1), 3);
        QVERIFY(!c.take(500).has_value());
        QCOMPARE(c.msUntilDue(500), qint64(0));
        QVERIFY(c.offer(4, 900).has_value());   // quiet for a while: at once again
        QVERIFY(!c.offer(5, 910).has_value());
        QCOMPARE(c.offer(6, 920, true).value_or(-1), 6);   // urgent: at once, and what waited is dropped (6 is newer)
        QVERIFY(!c.waiting());
    }
    void onlyAChangeOfNewsIsUrgent()
    {
        jd::RunnerStatus a, b;
        QVERIFY(!jd::RunnerBridge::isUrgent(a, b));
        b.filesLeft = 5;
        b.bytesLeft = 500;
        b.secondsLeft = 3;
        b.filesKnown = 10;
        jd::RecentChange c;
        c.path = "x";
        b.recent.push_back(c);
        QVERIFY(!jd::RunnerBridge::isUrgent(a, b));   // progress
        b = a;
        b.state = jd::RunState::Syncing;
        QVERIFY(jd::RunnerBridge::isUrgent(a, b));
        b = a;
        b.leftIsEstimate = true;   // a pass of the other kind
        QVERIFY(jd::RunnerBridge::isUrgent(a, b));
        b = a;
        b.problems.push_back(problem(jd::ProblemKind::AccessDenied));
        QVERIFY(jd::RunnerBridge::isUrgent(a, b));
        b = a;
        b.pausedByUser = true;
        QVERIFY(jd::RunnerBridge::isUrgent(a, b));
        b = a;
        b.retryAtMs = 5;
        QVERIFY(jd::RunnerBridge::isUrgent(a, b));
        b = a;
        b.ranOutOfWatches = true;
        QVERIFY(jd::RunnerBridge::isUrgent(a, b));
    }
};

JD_TEST(StatusModelTests);
#include "statusmodel_test.moc"
