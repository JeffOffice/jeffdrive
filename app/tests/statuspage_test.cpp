#include "testmain.h"

#include "mainwindow.h"
#include "statusmodel.h"
#include "statuspage.h"
#include "statustestdata.h"
#include "synccontroller.h"

#include "app/theme.h"

#include <QApplication>
#include <QDir>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>

using jd::StatusModel;
using jd::StatusPage;
using jd::SyncController;

using namespace jdtest;

class StatusPageTests : public QObject {
    Q_OBJECT
    static void setRecent(SyncStatus &s, const QList<RecentEntry> &l)
    {
        for (const RecentEntry &e : l) s.recent.push_back(e);
    }
    static int cards(QWidget *p) { return int(p->findChildren<QWidget *>("problemCard").size()); }

private Q_SLOTS:
    void eachStateHasItsVisibleForm()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus up = make(S::UpToDate);
        up.lastChecked = fixedNow().addSecs(-5);
        SyncStatus paused = make(S::Paused);
        paused.pausedUntil = QDateTime(fixedNow().date(), QTime(15, 20));
        SyncStatus off = make(S::NotConnected);
        off.notConnectedSince = QDateTime(fixedNow().date(), QTime(14, 10));
        off.retryAt = fixedNow().addSecs(12);
        SyncStatus noStart = make(S::CannotStart);
        noStart.reason = "The password store is locked.";
        SyncStatus keys = noStart;
        keys.keysMissing = true;
        SyncStatus needs = make(S::NeedsYou);
        needs.issues = {issue(IssueKind::AccessDenied)};
        for (const SyncStatus &s : {up, syncingUp(), paused, off, make(S::Starting), noStart, keys, needs, SyncStatus()}) {
            c.setStatus(s);
            const jd::StatusView v = StatusModel::view(s, fixedNow(), kFolder);
            QCOMPARE(label(&page, "statusLine")->text(), v.headline);
            QCOMPARE(shown(&page, "statusDetail"), v.detail);
            QCOMPARE(shown(&page, "statusExtra"), v.extra);
            QCOMPARE(shown(&page, "statusActivity"), v.activity);
            QCOMPARE(shown(&page, "statusAmount"), v.amount);
            QCOMPARE(shown(&page, "statusCurrent"), v.current);
            QProgressBar *bar = page.findChild<QProgressBar *>("statusProgress");
            QCOMPARE(bar->isVisibleTo(&page), v.showProgress);
            QCOMPARE(button(&page, "setUp")->isVisibleTo(&page), v.setUpVisible);
            QCOMPARE(button(&page, "openFolder")->isVisibleTo(&page), v.openFolderVisible);
            QCOMPARE(button(&page, "pause")->isVisibleTo(&page), v.pauseVisible);
            QCOMPARE(button(&page, "retry")->isVisibleTo(&page), v.retryVisible);
            QCOMPARE(button(&page, "reenterKeys")->isVisibleTo(&page), v.reenterVisible);
            QCOMPARE(button(&page, "pause")->text(), v.pauseIsResume ? QString("Resume Syncing") : QString("Pause Syncing"));
            QCOMPARE(cards(&page), int(v.problems.size()));
        }
        // the ones the design draws, in the page's own words
        c.setStatus(syncingUp());
        QCOMPARE(shown(&page, "statusActivity"), QString("Uploading 23 of 214 files"));
        QProgressBar *bar = page.findChild<QProgressBar *>("statusProgress");
        QVERIFY(bar->isVisibleTo(&page));
        QCOMPARE(bar->maximum(), 1000);
        QCOMPARE(bar->value(), 352);
        c.setStatus(make(S::Syncing));   // an unknown size: the bar moves instead
        QCOMPARE(bar->maximum(), 0);
        c.setStatus(up);
        QVERIFY(!bar->isVisibleTo(&page));
        QCOMPARE(shown(&page, "statusDetail"), QString::fromUtf8("Checked just now · 12,480 files"));
        QCOMPARE(label(&page, "folderValue")->text(), kFolder);
    }
    void theProblemsListShowsOneCardPerProblem()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = make(S::NeedsYou);
        s.issues = {issue(IssueKind::AccessDenied), issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12), issue(IssueKind::CouldNotRead, "Trip photos/IMG_0413.jpg", 12),
                    issue(IssueKind::ConflictKept, "Budget 2026 (changed on Laptop).xlsx", 0, "Budget 2026.xlsx")};
        c.setStatus(s);
        QCOMPARE(label(&page, "statusLine")->text(), QString("2 problems need you"));
        const auto cardList = page.findChildren<QWidget *>("problemCard");
        QCOMPARE(cardList.size(), 3);   // (the two unreadable files are one card)
        QWidget *first = cardList[0];
        QCOMPARE(first->findChild<QLabel *>("problemSentence")->text(), QString("Your storage service turned down JeffDrive's access keys."));
        QVERIFY(first->findChild<QLabel *>("problemAdvice")->text().startsWith("Nothing has been lost."));
        QVERIFY(!first->findChild<QLabel *>("problemFile")->isVisibleTo(&page));
        QCOMPARE(first->findChild<QPushButton *>("problemAction0")->text(), QString::fromUtf8("Enter the Keys Again…"));
        QCOMPARE(first->findChild<QPushButton *>("problemAction1")->text(), QString("Try Again"));
        QWidget *second = cardList[1];
        QCOMPARE(second->findChild<QLabel *>("problemSentence")->text(), QString("12 files could not be read."));
        QCOMPARE(second->findChild<QLabel *>("problemFile")->text(), QString("Trip photos/IMG_0412.jpg and 11 more"));
        QVERIFY(!second->findChild<QPushButton *>("problemAction1"));
        // the cause goes: the card goes
        s.issues = {issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12)};
        c.setStatus(s);
        QCOMPARE(cards(&page), 1);
        s.state = S::UpToDate;
        s.issues.clear();
        c.setStatus(s);
        QCOMPARE(cards(&page), 0);
    }
    void theActionsOfACardDoWhatTheySay()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        QSignalSpy keys(&page, &StatusPage::reenterKeysRequested), retry(&page, &StatusPage::retryRequested);
        QSignalSpy folder(&page, &StatusPage::openFolderRequested), inFolder(&page, &StatusPage::showInFolderRequested);
        SyncStatus s = make(S::NeedsYou);
        s.issues = {issue(IssueKind::AccessDenied)};
        c.setStatus(s);
        button(&page, "problemAction0")->click();
        QCOMPARE(keys.count(), 1);
        button(&page, "problemAction1")->click();
        QCOMPARE(retry.count(), 1);
        s.issues = {issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg")};
        c.setStatus(s);
        button(&page, "problemAction0")->click();
        QCOMPARE(inFolder.count(), 1);
        QCOMPARE(inFolder.at(0).at(0).toString(), kFolder + "/Trip photos/IMG_0412.jpg");
        QCOMPARE(folder.count(), 0);
        s.issues = {issue(IssueKind::FolderMissing)};
        c.setStatus(s);
        QCOMPARE(button(&page, "problemAction0")->text(), QString("Try Again"));
    }
    void recentListsTheLastFilesAndAClickShowsTheirFolder()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        QSignalSpy inFolder(&page, &StatusPage::showInFolderRequested);
        SyncStatus s = make(S::UpToDate);
        setRecent(s, sampleRecent());
        c.setStatus(s);
        const auto rows = page.findChildren<QPushButton *>("recentRow");
        QCOMPARE(rows.size(), 3);
        QCOMPARE(rows[0]->findChild<QLabel *>("recentName")->text(), QString("Budget 2026.xlsx"));
        QCOMPARE(rows[0]->findChild<QLabel *>("recentWhat")->text(), QString("Changed on Laptop"));
        QCOMPARE(rows[0]->findChild<QLabel *>("recentWhen")->text().replace(QChar(0x202F), QLatin1Char(' ')), QString("10:42 AM"));
        QCOMPARE(rows[2]->findChild<QLabel *>("recentWhen")->text(), QString("Yesterday"));
        rows[1]->click();
        QCOMPARE(inFolder.count(), 1);
        QCOMPARE(inFolder.at(0).at(0).toString(), kFolder + "/Letters/Zoning appeal.docx");
        s.recent.clear();
        c.setStatus(s);
        QCOMPARE(page.findChildren<QPushButton *>("recentRow").size(), 0);
        QVERIFY(!label(&page, "recentHeading")->isVisibleTo(&page));
    }
    void aThemeChangeRebuildsTheRowsWithoutDoublingThem()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = make(S::NeedsYou);
        setRecent(s, sampleRecent());
        s.issues = {issue(IssueKind::AccessDenied)};
        c.setStatus(s);
        QEvent change(QEvent::ApplicationPaletteChange);
        QApplication::sendEvent(&page, &change);
        QCOMPARE(page.findChildren<QPushButton *>("recentRow").size(), 3);
        QCOMPARE(page.findChildren<QWidget *>("problemCard").size(), 1);
        QVERIFY(page.findChildren<QWidget *>("recentLine").size() == 2);
        for (QPushButton *b : page.findChildren<QPushButton *>("recentRow")) QVERIFY(b->height() >= b->findChild<QLabel *>("recentName")->sizeHint().height());
    }
    void nothingIsRepaintedWhenNothingVisibleChanged()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = syncingUp();
        c.setStatus(s);
        const int base = page.updateCount();
        c.setStatus(s);
        s.secondsLeft = 90;   // (not shown while the numbers are a guess)
        s.leftIsEstimate = true;
        c.setStatus(s);
        QCOMPARE(page.updateCount(), base);
        s.filesLeft = 190;
        c.setStatus(s);
        QCOMPARE(page.updateCount(), base + 1);
        // a timer tick with the same words changes nothing either
        page.tick();
        QCOMPARE(page.updateCount(), base + 1);
    }
    void tickKeepsACountdownCurrent()
    {
        QDateTime t = fixedNow();
        SyncController c([&t] { return t; });
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus off = make(S::NotConnected);
        off.retryAt = t.addSecs(12);
        c.setStatus(off);
        QCOMPARE(shown(&page, "statusExtra"), QString("Trying again in 12 seconds."));
        t = t.addSecs(5);
        page.tick();
        QCOMPARE(shown(&page, "statusExtra"), QString("Trying again in 7 seconds."));
    }
    void theMainWindowCarriesThePage()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        jd::MainWindow w(&c, true);
        QSignalSpy inFolder(&w, &jd::MainWindow::showInFolderRequested);
        w.show();
        SyncStatus s = make(S::UpToDate);
        setRecent(s, sampleRecent());
        c.setStatus(s);
        QPushButton *row = w.findChild<QPushButton *>("recentRow");
        QVERIFY(row);
        row->click();
        QCOMPARE(inFolder.count(), 1);
    }
};

JD_TEST(StatusPageTests);
#include "statuspage_test.moc"
