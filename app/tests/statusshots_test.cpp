#include "testmain.h"

#include "mainwindow.h"
#include "statuspage.h"
#include "statustestdata.h"
#include "synccontroller.h"

#include "app/theme.h"

#include <QDir>
#include <QTest>

using namespace jdtest;
using jd::StatusModel;
using jd::SyncController;

// Pictures for people to look at: runs only when JD_STATUS_SHOT_DIR names a folder (applyUiTheme changes the whole program's style).
class StatusShotTests : public QObject {
    Q_OBJECT
    QString m_dir;
    int m_n = 0;

    void shoot(const QString &name, SyncStatus s, bool recent = false, int height = 640, int width = 900)
    {
        ++m_n;
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            SyncController c(fixedNow);
            c.setFolder(kFolder);
            SyncStatus shown = s;   // (a copy: both themes get the same three files)
            if (recent) setRecentOn(shown);
            c.setStatus(shown);
            jd::MainWindow w(&c, true);
            w.resize(width, height);
            w.show();
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            QVERIFY(w.grab().save(QStringLiteral("%1/%2-%3-%4.png").arg(m_dir).arg(m_n, 2, 10, QLatin1Char('0')).arg(name, theme == 1 ? "light" : "dark")));
        }
    }
    static void setRecentOn(SyncStatus &s)
    {
        for (const RecentEntry &e : sampleRecent()) s.recent.push_back(e);
    }

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_STATUS_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_STATUS_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }
    void states()
    {
        SyncStatus up = make(S::UpToDate);
        up.lastChecked = fixedNow().addSecs(-120);
        shoot("up-to-date", up, true);
        shoot("syncing-upload", syncingUp(), true);
        SyncStatus flying = syncingUp();   // the file being sent now
        flying.currentFile = "Budget 2026.xlsx";
        shoot("syncing-upload-file-in-flight", flying, true);
        SyncStatus down = syncingUp();
        down.uploading = false;
        down.filesTotal = 40;
        down.filesLeft = 31;
        down.filesDone = 9;
        down.bytesTotal = 250 * 1024 * 1024;
        down.bytesLeft = 190 * 1024 * 1024;
        down.bytesDone = 60 * 1024 * 1024;
        down.lastFile = "Trip photos/IMG_0412.jpg";
        down.secondsLeft = 360;
        shoot("syncing-download", down, true);
        down.currentFile = "Trip photos/IMG_0412.jpg";
        shoot("syncing-download-file-in-flight", down, true);
        down.currentFile.clear();
        SyncStatus unknown = make(S::Syncing);
        unknown.uploading = true;
        shoot("syncing-unknown-size", unknown);
        SyncStatus paused = make(S::Paused);
        paused.pausedUntil = QDateTime(fixedNow().date(), QTime(15, 20));
        shoot("paused-for-an-hour", paused);
        shoot("paused-until-resumed", make(S::Paused));
        SyncStatus off = make(S::NotConnected);
        off.notConnectedSince = QDateTime(fixedNow().date(), QTime(14, 10));
        off.retryAt = fixedNow().addSecs(12);
        shoot("not-connected", off);
        shoot("starting", make(S::Starting));
        SyncStatus noStart = make(S::CannotStart);
        noStart.reason = "The password store is locked.";
        shoot("could-not-start", noStart);
        noStart.keysMissing = true;
        noStart.reason = "JeffDrive has no keys for this drive. They may have been removed from the password store.";
        shoot("keys-missing", noStart);
        shoot("not-set-up", SyncStatus());
        // up to date, except a file that waits (the headline does not say "everything")
        SyncStatus waiting = make(S::UpToDate);
        waiting.lastChecked = fixedNow().addSecs(-30);
        waiting.issues = {issue(IssueKind::FileInUse, "Mail.db")};
        shoot("up-to-date-except-a-file", waiting, true);
        waiting.issues = {issue(IssueKind::FileInUse, "Mail.db", 12)};
        shoot("up-to-date-except-12-files", waiting);
        // paused by the program, with and without a reason
        SyncStatus held = make(S::Paused);
        held.heldByApp = true;
        shoot("paused-by-jeffdrive", held);
        held.heldReason = "this computer is on battery power";
        shoot("paused-by-jeffdrive-with-reason", held);
        // a pass whose upload is done and whose download has not begun
        SyncStatus between = syncingUp();
        between.filesLeft = 0;
        between.filesDone = between.filesTotal;
        between.bytesLeft = 0;
        between.bytesDone = between.bytesTotal;
        shoot("syncing-between-upload-and-download", between, true);
    }
    void problems()
    {
        struct Case { QString name; Issue issue; };
        const QList<Case> cases = {
            {"file-in-use", issue(IssueKind::FileInUse, "Mail.db")},
            {"file-locked", issue(IssueKind::FileLocked, "Budget 2026.xlsx")},
            {"file-no-permission", issue(IssueKind::FileNoPermission, "Letters/Zoning appeal.docx")},
            {"could-not-read", issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12)},
            {"name-not-allowed", issue(IssueKind::NameNotAllowed, "Notes: draft?.txt")},
            {"folder-missing", issue(IssueKind::FolderMissing)},
            {"folder-empty", issue(IssueKind::FolderEmpty, QString(), 1240)},
            {"access-denied", issue(IssueKind::AccessDenied)},
            {"storage-full", issue(IssueKind::StorageFull)},
            {"bucket-gone", issue(IssueKind::BucketGone)},
            {"disk-full", issue(IssueKind::DiskFull)},
            {"too-many-files", issue(IssueKind::TooManyFiles)},
            {"damaged-piece", issue(IssueKind::DamagedPiece)},
            {"conflict-kept", issue(IssueKind::ConflictKept, "Budget 2026 (changed on Laptop).xlsx", 0, "Budget 2026.xlsx")},
            {"other", issue(IssueKind::Other)},
        };
        for (const Case &c : cases) {
            SyncStatus s = make(StatusModel::needsThePerson(c.issue.kind) ? S::NeedsYou : S::UpToDate);
            s.issues = {c.issue};
            if (s.state == S::UpToDate) s.lastChecked = fixedNow().addSecs(-30);
            shoot("problem-" + c.name, s);
        }
        SyncStatus many = make(S::NeedsYou);
        many.issues = {issue(IssueKind::AccessDenied), issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12), issue(IssueKind::FileInUse, "Mail.db"),
                       issue(IssueKind::ConflictKept, "Budget 2026 (changed on Laptop).xlsx", 0, "Budget 2026.xlsx")};
        shoot("problems-several", many, true, 820);
        // fourteen kept conflicts are one card
        SyncStatus conflicts = make(S::UpToDate);
        conflicts.lastChecked = fixedNow().addSecs(-30);
        for (int i = 0; i < 14; ++i)
            conflicts.issues.push_back(issue(IssueKind::ConflictKept, QString("Budget %1 (changed on Laptop).xlsx").arg(i), 0, QString("Budget %1.xlsx").arg(i)));
        shoot("conflicts-many", conflicts, true);
        // a few conflicts: a card each
        SyncStatus three = make(S::UpToDate);
        three.lastChecked = fixedNow().addSecs(-30);
        for (int i = 0; i < 3; ++i)
            three.issues.push_back(issue(IssueKind::ConflictKept, QString("Budget %1 (changed on Laptop).xlsx").arg(i), 0, QString("Budget %1.xlsx").arg(i)));
        shoot("conflicts-three", three, false, 820);
        // files kept as copies: one, and many (the first three named)
        SyncStatus kept = make(S::UpToDate);
        kept.lastChecked = fixedNow().addSecs(-30);
        kept.issues = {issue(IssueKind::KeptCopy, "Budget 2026 (kept copy 1).xlsx", 1, "Budget 2026.xlsx")};
        shoot("kept-copy", kept, false, 640, 640);
        kept.issues.clear();
        for (int i = 1; i <= 5; ++i) kept.issues.push_back(issue(IssueKind::KeptCopy, QString("Letters/Letter %1 (kept copy 1).docx").arg(i), 12, QString("Letters/Letter %1.docx").arg(i)));
        shoot("kept-copies", kept, false, 640, 640);
        // a name clash: the long sentence wraps (a narrow window, so that it does)
        SyncStatus clash = make(S::UpToDate);
        clash.lastChecked = fixedNow().addSecs(-30);
        clash.issues = {issue(IssueKind::NameClash, "Reports/q.dat", 0, "Q.dat")};
        shoot("name-clash", clash, false, 560, 560);
        // a look-alike clash: one accented letter stored two ways
        clash.issues = {issue(IssueKind::NameClash, QString("Reports/re") + QChar(0x0301) + QString("sume") + QChar(0x0301) + QString(".doc"), 0, QString("r") + QChar(0x00e9) + QString("sum") + QChar(0x00e9) + QString(".doc"))};
        shoot("name-look-alike", clash, false, 560, 560);
    }
};

JD_TEST(StatusShotTests);
#include "statusshots_test.moc"
