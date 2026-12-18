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
#include <QPushButton>
#include <QSignalSpy>
#include <QProgressBar>
#include <QRegularExpression>
#include <QTimer>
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
    void aHeldIncomingFileCardShowsItsAdvice()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::FileLockedIncoming, "Mail.db", 1)};
        c.setStatus(s);
        const auto cardList = page.findChildren<QWidget *>("problemCard");
        QCOMPARE(cardList.size(), 1);
        QCOMPARE(cardList[0]->findChild<QLabel *>("problemSentence")->text(), QString("A file is open in another program."));
        QCOMPARE(cardList[0]->findChild<QLabel *>("problemFile")->text(), QString("Mail.db"));
        QCOMPARE(cardList[0]->findChild<QLabel *>("problemAdvice")->text(), QString("A newer version is waiting. JeffDrive will bring it in when this file is closed."));
        QVERIFY(!cardList[0]->findChild<QLabel *>("problemAdvice")->isHidden());
        s.issues = {issue(IssueKind::FileLockedIncoming, "Mail.db", 3)};
        c.setStatus(s);
        QCOMPARE(page.findChildren<QWidget *>("problemCard").last()->findChild<QLabel *>("problemAdvice")->text(),
                 QString("Newer versions are waiting. JeffDrive will bring them in when these files are closed."));
        // a card that has advice still shows it
        s.issues = {issue(IssueKind::FileLocked, "Mail.db", 1)};
        c.setStatus(s);
        QVERIFY(!page.findChildren<QWidget *>("problemCard").last()->findChild<QLabel *>("problemAdvice")->isHidden());
    }
    void theKeptCopiesCardIsDismissedWithItsButton()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.resize(900, 700);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::KeptCopy, "f1 (kept copy 1).txt", 1, "f1.txt")};
        c.setStatus(s);
        const auto cardList = page.findChildren<QWidget *>("problemCard");
        QCOMPARE(cardList.size(), 1);
        QCOMPARE(cardList[0]->findChild<QLabel *>("problemSentence")->text(), QString("1 file was kept as a copy."));
        QCOMPARE(cardList[0]->findChild<QPushButton *>("problemAction1")->text(), QString("Dismiss"));
        QSignalSpy spy(&page, &StatusPage::dismissKeptCopiesRequested);
        QTest::mouseClick(cardList[0]->findChild<QPushButton *>("problemAction1"), Qt::LeftButton);
        QCOMPARE(spy.count(), 1);
    }
    void theWaitingCardsButtonsAskForTheNoticeAndDismissTheFailures()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.resize(900, 700);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::AwaitingChoice, "a.txt", 1), issue(IssueKind::ChoiceFailed, "a.txt", 1, "The Trash would not take it.")};
        c.setStatus(s);
        const auto cardList = page.findChildren<QWidget *>("problemCard");
        QCOMPARE(cardList.size(), 2);
        QSignalSpy choose(&page, &StatusPage::choiceRequested), dismiss(&page, &StatusPage::dismissChoiceProblemRequested);
        QCOMPARE(cardList[0]->findChild<QLabel *>("problemSentence")->text(), QString("1 file is waiting for your choice."));
        QTest::mouseClick(cardList[0]->findChild<QPushButton *>("problemAction0"), Qt::LeftButton);
        QCOMPARE(choose.count(), 1);
        QCOMPARE(dismiss.count(), 0);
        QCOMPARE(cardList[1]->findChild<QLabel *>("problemFile")->text(), QString("a.txt: The Trash would not take it."));
        QPushButton *d = nullptr;
        for (QPushButton *b : cardList[1]->findChildren<QPushButton *>()) if (b->text() == "Dismiss") d = b;
        QVERIFY(d);
        QTest::mouseClick(d, Qt::LeftButton);
        QCOMPARE(dismiss.count(), 1);
        QCOMPARE(choose.count(), 1);
    }
    void aNameClashCardShowsBothNamesAsPlainTextAndGoesWithTheClash()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.resize(900, 700);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::NameClash, "<b>q.dat", 0, "<B>Q.dat")};
        c.setStatus(s);
        const auto cards = page.findChildren<QWidget *>("problemCard");
        QCOMPARE(cards.size(), 1);
        QLabel *sentence = cards[0]->findChild<QLabel *>("problemSentence");
        QCOMPARE(sentence->text(), QString::fromUtf8("\u201c<b>q.dat\u201d was not synced, because \u201c<B>Q.dat\u201d is already in the same folder and this computer treats capital and small letters as the same."));
        QCOMPARE(sentence->textFormat(), Qt::PlainText);
        QCOMPARE(label(&page, "statusLine")->text(), QString("Up to date, except 1 file"));
        s.issues.clear();
        c.setStatus(s);
        QCOMPARE(page.findChildren<QWidget *>("problemCard").size(), 0);
    }
    void aLookAlikeNameClashSentenceWrapsAtTheMinimumWidthWithoutClipping()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.resize(page.minimumSizeHint().width(), 700);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.issues = {issue(IssueKind::NameClash, QString("re") + QChar(0x0301) + QString("sume") + QChar(0x0301) + QString(".doc"), 0, QString("r") + QChar(0x00e9) + QString("sum") + QChar(0x00e9) + QString(".doc"))};
        c.setStatus(s);
        const auto cards = page.findChildren<QWidget *>("problemCard");
        QCOMPARE(cards.size(), 1);
        QLabel *sentence = cards[0]->findChild<QLabel *>("problemSentence");
        QVERIFY(sentence->text().startsWith("A second file named"));
        QVERIFY(sentence->wordWrap());
        QTRY_VERIFY(sentence->height() >= sentence->heightForWidth(sentence->width()));
        QTRY_VERIFY(cards[0]->height() >= cards[0]->minimumSizeHint().height());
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
        s.issues = {issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12)};   // (many files: the drive's folder)
        c.setStatus(s);
        button(&page, "problemAction0")->click();
        QCOMPARE(folder.count(), 1);
        QCOMPARE(inFolder.count(), 1);
        s.issues = {issue(IssueKind::FolderMissing)};
        c.setStatus(s);
        QCOMPARE(button(&page, "problemAction0")->text(), QString("Try Again"));
        // The empty folder: Try Again is the main button, Delete All says how many files the person was shown.
        QSignalSpy deleteAll(&page, &StatusPage::deleteAllRequested);
        s.issues = {issue(IssueKind::FolderEmpty, QString(), 1240)};
        c.setStatus(s);
        QCOMPARE(button(&page, "problemAction0")->text(), QString("Try Again"));
        QCOMPARE(button(&page, "problemAction1")->text(), QString("Delete All"));
        QCOMPARE(label(&page, "problemSentence")->text(), QString("This folder is empty."));
        button(&page, "problemAction1")->click();
        QCOMPARE(deleteAll.count(), 1);
        QCOMPARE(deleteAll.at(0).at(0).toLongLong(), qint64(1240));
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
        s.filesDone = 24;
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
    void aBurstOfCountUpdatesCreatesNoNewRowWidgets()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = make(S::NeedsYou);
        setRecent(s, sampleRecent());
        s.issues = {issue(IssueKind::AccessDenied), issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12), issue(IssueKind::FileInUse, "Mail.db", 2)};
        c.setStatus(s);
        for (QPushButton *b : page.findChildren<QPushButton *>("recentRow")) QVERIFY(b->styleSheet().isEmpty());   // (styled once, on the list)
        struct Counter : QObject {
            QWidget *page;
            int added = 0;
            bool eventFilter(QObject *o, QEvent *e) override
            {
                if (e->type() == QEvent::ChildAdded && o->isWidgetType() && (o == page || page->isAncestorOf(static_cast<QWidget *>(o)))) ++added;
                return false;
            }
        } counter;
        counter.page = &page;
        qApp->installEventFilter(&counter);
        const auto cardsBefore = page.findChildren<QWidget *>("problemCard");
        const auto rowsBefore = page.findChildren<QPushButton *>("recentRow");
        const int updates = page.updateCount();
        for (int i = 0; i < 100; ++i) {
            s.issues = {issue(IssueKind::AccessDenied), issue(IssueKind::CouldNotRead, "Trip photos/IMG_0412.jpg", 12 + i), issue(IssueKind::FileInUse, "Mail.db", 2 + i)};
            s.fileCount = 12480 + i;
            c.setStatus(s);
        }
        qApp->removeEventFilter(&counter);
        QVERIFY(page.updateCount() >= updates + 99);   // (all but the first changed what is shown)
        QCOMPARE(counter.added, 0);
        QCOMPARE(page.findChildren<QWidget *>("problemCard"), cardsBefore);
        QCOMPARE(page.findChildren<QPushButton *>("recentRow"), rowsBefore);
        QCOMPARE(cardsBefore[1]->findChild<QLabel *>("problemSentence")->text(), QString("111 files could not be read."));
        // a click after an update acts on what the row says now
        QSignalSpy folder(&page, &StatusPage::openFolderRequested);
        button(&page, "problemAction0")->click();   // (the first card has no folder button: the keys one)
        s.issues = {issue(IssueKind::CouldNotRead, "New/one.txt", 1)};
        c.setStatus(s);
        QSignalSpy inFolder(&page, &StatusPage::showInFolderRequested);
        button(&page, "problemAction0")->click();
        QCOMPARE(inFolder.count(), 1);
        QCOMPARE(inFolder.at(0).at(0).toString(), kFolder + "/New/one.txt");
    }
    void thePageFormatsWithTheLocaleItIsGivenWithoutMixingStyles()
    {
        const QLocale before = QLocale();
        QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.lastChecked = fixedNow().addSecs(-30);
        setRecent(s, sampleRecent());
        c.setStatus(s);
        const QString detail = shown(&page, "statusDetail");
        const QString recentWhen = page.findChildren<QPushButton *>("recentRow")[0]->findChild<QLabel *>("recentWhen")->text();
        QLocale::setDefault(before);
        QCOMPARE(detail, QString::fromUtf8("Checked just now · 12.480 files"));   // (the number as a German writes it)
        QCOMPARE(recentWhen, QString("10:42"));   // (a 24-hour clock, with no AM or PM)
        QVERIFY(!label(&page, "filesValue")->text().contains(','));
    }
    void thePauseButtonDrawsItsOwnArrow()
    {
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            SyncController c(fixedNow);
            c.setFolder(kFolder);
            StatusPage page(&c);
            c.setStatus(make(S::UpToDate));
            page.show();
            QPushButton *pause = button(&page, "pause");
            QVERIFY(pause->menu());
            const QImage img = pause->grab().toImage();
            const int w = img.width(), h = img.height();
            const QColor bg = img.pixelColor(w - 3, h / 2);
            auto differs = [&](int x, int y) {
                const QColor p = img.pixelColor(x, y);
                return qAbs(p.red() - bg.red()) + qAbs(p.green() - bg.green()) + qAbs(p.blue() - bg.blue()) > 150;
            };
            int arrow = 0, corner = 0;
            for (int y = h / 2 - 6; y <= h / 2 + 6; ++y)
                for (int x = w - 30; x < w - 6; ++x) arrow += differs(x, y);
            for (int y = h - 8; y < h - 3; ++y)
                for (int x = w - 16; x < w - 3; ++x) corner += differs(x, y);
            QVERIFY2(arrow >= 8, qPrintable(QString("theme %1: only %2 arrow pixels").arg(theme).arg(arrow)));
            QVERIFY2(corner == 0, qPrintable(QString("theme %1: %2 pixels in the corner").arg(theme).arg(corner)));
        }
        jp::applyUiTheme(1);
    }
    void tryAgainIgnoresClicksWhileARetryIsRunning()
    {
        SyncController c(fixedNow);
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        QSignalSpy retry(&page, &StatusPage::retryRequested);
        SyncStatus s = make(S::CannotStart);
        s.reason = "The password store is locked.";
        c.setStatus(s);
        button(&page, "retry")->click();
        button(&page, "retry")->click();
        QCOMPARE(retry.count(), 1);
        QVERIFY(!button(&page, "retry")->isEnabled());
        s.reason = "The password store is still locked.";   // the next status
        c.setStatus(s);
        QVERIFY(button(&page, "retry")->isEnabled());
        // and the same in a problem card
        SyncStatus n = make(S::NeedsYou);
        n.issues = {issue(IssueKind::DiskFull)};
        c.setStatus(n);
        button(&page, "problemAction0")->click();
        QVERIFY(!button(&page, "problemAction0")->isEnabled());
        button(&page, "problemAction0")->click();
        QCOMPARE(retry.count(), 2);
        n.issues = {issue(IssueKind::DiskFull), issue(IssueKind::AccessDenied)};
        c.setStatus(n);
        for (QPushButton *b : page.findChildren<QPushButton *>(QRegularExpression("problemAction"))) QVERIFY(b->isEnabled());
    }
    void theTimerStopsWhenThePageIsHiddenAndDoesNotRestartOnARefresh()
    {
        QDateTime t = fixedNow();
        SyncController c([&t] { return t; });
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        QTimer *timer = page.findChild<QTimer *>("tickTimer");
        QVERIFY(timer);
        SyncStatus off = make(S::NotConnected);
        off.retryAt = t.addSecs(12);
        c.setStatus(off);
        QVERIFY(timer->isActive());
        const int id = timer->timerId();
        off.fileCount = 12481;   // (a refresh with the same countdown)
        c.setStatus(off);
        QCOMPARE(timer->timerId(), id);
        page.hide();
        QVERIFY(!timer->isActive());
        page.show();
        QVERIFY(timer->isActive());
        page.window()->setWindowState(Qt::WindowMinimized);
        QTRY_VERIFY(!timer->isActive());
        page.window()->setWindowState(Qt::WindowNoState);
        QTRY_VERIFY(timer->isActive());
    }
    void checkedMinutesAgoTurnsOverWithinTwoSeconds()
    {
        QDateTime t = fixedNow();
        SyncController c([&t] { return t; });
        c.setFolder(kFolder);
        StatusPage page(&c);
        page.show();
        SyncStatus s = make(S::UpToDate);
        s.lastChecked = t.addSecs(-59 - 60);   // 1 minute 59 seconds ago
        c.setStatus(s);
        QVERIFY(shown(&page, "statusDetail").startsWith("Checked 1 minute ago"));
        QTimer *timer = page.findChild<QTimer *>("tickTimer");
        QVERIFY(timer->isActive());
        QVERIFY2(timer->interval() <= 2000, qPrintable(QString::number(timer->interval())));
        t = t.addMSecs(timer->interval());
        page.tick();
        QVERIFY(shown(&page, "statusDetail").startsWith("Checked 2 minutes ago"));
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
