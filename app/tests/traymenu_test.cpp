#include "testmain.h"

#include "synccontroller.h"
#include "traymenu.h"

#include <QAction>
#include <QMenu>
#include <QSignalSpy>
#include <QTest>

using jd::SyncController;
using jd::SyncStatus;
using jd::TrayMenu;
using S = SyncStatus::State;

namespace {

// The menu as plain lines: "-" is a separator, "> " lists a submenu's items, "(off)" marks one that cannot be chosen.
QStringList describe(const QMenu *menu, const QString &indent = QString())
{
    QStringList lines;
    for (const QAction *a : menu->actions()) {
        if (a->isSeparator()) { lines << indent + "-"; continue; }
        lines << indent + a->text() + (a->isEnabled() ? "" : " (off)");
        if (a->menu()) lines << describe(a->menu(), indent + "    ");
    }
    return lines;
}

QAction *find(const QMenu *menu, const QString &text)
{
    for (QAction *a : menu->actions())
        if (a->text() == text) return a;
    return nullptr;
}

SyncStatus make(S state)
{
    SyncStatus s;
    s.setUp = true;
    s.state = state;
    s.fileCount = 12480;
    s.filesLeft = 214;
    s.secondsLeft = 360;
    s.problemCount = 1;
    return s;
}

QStringList common(const QString &status, const QString &pauseLine, bool statusOn = false)
{
    QStringList l;
    l << status + (statusOn ? "" : " (off)") << "-" << "Open JeffDrive Folder" << "Open JeffDrive" << "Share a File\u2026" << "Recently Changed" << "    Nothing yet (off)" << "-";
    if (pauseLine.isEmpty()) l << "Pause Syncing" << "    For 1 Hour" << "    Until Tomorrow" << "    Until I Resume";
    else l << pauseLine;
    l << "Settings" << "-" << "Quit JeffDrive";
    return l;
}

}

class TrayMenuTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void menuForEveryState()
    {
        SyncController c;
        c.setFolder("/some/folder");
        TrayMenu m(&c);
        c.setStatus(make(S::UpToDate));
        QCOMPARE(describe(m.menu()), common(QString::fromUtf8("Up to date · 12,480 files"), QString()));
        c.setStatus(make(S::Syncing));
        QCOMPARE(describe(m.menu()), common(QString::fromUtf8("Syncing · Downloading files · about 6 minutes left"), QString()));
        c.setStatus(make(S::NeedsYou));
        QCOMPARE(describe(m.menu()), common("1 problem needs you", QString(), true));
        c.setStatus(make(S::Paused));
        QCOMPARE(describe(m.menu()), common("Paused", "Resume Syncing"));
        c.setStatus(make(S::NotConnected));
        QCOMPARE(describe(m.menu()), common("Not connected", QString()));
    }
    void theStatusLineSaysWhatThePageSays()
    {
        SyncController c;
        c.setFolder("/some/folder");
        TrayMenu m(&c);
        SyncStatus s = make(S::Syncing);
        s.uploading = true;
        s.filesTotal = 214;
        s.filesDone = 23;
        s.filesLeft = 191;
        s.secondsLeft = -1;
        c.setStatus(s);
        QCOMPARE(m.menu()->actions().first()->text(), QString::fromUtf8("Syncing \u00b7 Uploading 23 of 214 files"));
        s.secondsLeft = 360;
        c.setStatus(s);
        QCOMPARE(m.menu()->actions().first()->text(), QString::fromUtf8("Syncing \u00b7 Uploading 23 of 214 files \u00b7 about 6 minutes left"));
        // a file that waits: never plain "Up to date"
        s = make(S::UpToDate);
        s.issues = {jd::Issue{jd::IssueKind::FileLocked, "Budget 2026.xlsx", QString(), 0}};
        c.setStatus(s);
        QCOMPARE(m.menu()->actions().first()->text(), QString("Up to date, except 1 file"));
        s.issues.clear();
        c.setStatus(s);
        QCOMPARE(m.menu()->actions().first()->text(), QString::fromUtf8("Up to date \u00b7 12,480 files"));
        // the picture beside the line is the page's too: no check mark while a file waits
        s.issues = {jd::Issue{jd::IssueKind::FileInUse, "Mail.db", QString(), 0}};
        c.setStatus(s);
        const QImage waiting = m.menu()->actions().first()->icon().pixmap(16).toImage();
        s.issues.clear();
        c.setStatus(s);
        QVERIFY(waiting != m.menu()->actions().first()->icon().pixmap(16).toImage());
    }
    void menuBeforeSetUp()
    {
        SyncController c;
        TrayMenu m(&c);
        const QStringList expect = {"JeffDrive is not set up yet (off)", "Set Up JeffDrive\u2026", "-", "Open JeffDrive Folder (off)", "Open JeffDrive", "Recently Changed (off)", "    Nothing yet (off)", "-",
                                    "Pause Syncing (off)", "    For 1 Hour", "    Until Tomorrow", "    Until I Resume", "Settings", "-", "Quit JeffDrive"};
        QCOMPARE(describe(m.menu()), expect);
    }
    void setUpIsOfferedOnlyWhileThereIsNoDrive()
    {
        SyncController c;
        TrayMenu m(&c);
        QAction *setup = find(m.menu(), "Set Up JeffDrive\u2026");
        QVERIFY(setup);
        QSignalSpy spy(&m, &TrayMenu::setUpRequested);
        setup->trigger();
        QCOMPARE(spy.count(), 1);
        c.setStatus(make(S::UpToDate));
        QVERIFY(!find(m.menu(), "Set Up JeffDrive\u2026"));
    }
    void problemLineOpensTheStatusPage()
    {
        SyncController c;
        TrayMenu m(&c);
        c.setStatus(make(S::NeedsYou));
        QSignalSpy spy(&m, &TrayMenu::showStatusRequested);
        m.menu()->actions().first()->trigger();
        QCOMPARE(spy.count(), 1);
    }
    void otherStatusLinesDoNothing()
    {
        SyncController c;
        TrayMenu m(&c);
        c.setStatus(make(S::UpToDate));
        QVERIFY(!m.menu()->actions().first()->isEnabled());
    }
    void recentlyChangedListsTheLastTenAndShowsOneInItsFolder()
    {
        SyncController c;
        c.setFolder("/some/folder");
        TrayMenu m(&c);
        c.setStatus(make(S::UpToDate));
        QStringList files;
        for (int i = 0; i < 14; ++i) files << QString("/some/folder/Docs/File %1.txt").arg(i);
        c.setRecentFiles(files);
        QMenu *recent = find(m.menu(), "Recently Changed")->menu();
        QCOMPARE(recent->actions().size(), 10);
        QCOMPARE(recent->actions().first()->text(), QString("File 0.txt"));
        QSignalSpy spy(&m, &TrayMenu::showInFolderRequested);
        recent->actions().at(2)->trigger();
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.first().first().toString(), files.at(2));
    }
    void pauseChoicesChangeTheModel()
    {
        QDateTime now(QDate(2026, 11, 30), QTime(9, 0));
        SyncController c([&now] { return now; });
        TrayMenu m(&c);
        c.setStatus(make(S::UpToDate));
        QMenu *pause = find(m.menu(), "Pause Syncing")->menu();
        find(pause, "For 1 Hour")->trigger();
        QCOMPARE(c.status().state, S::Paused);
        QCOMPARE(c.status().pausedUntil, QDateTime(QDate(2026, 11, 30), QTime(10, 0)));
        // now the menu offers Resume
        QVERIFY(find(m.menu(), "Pause Syncing") == nullptr);
        find(m.menu(), "Resume Syncing")->trigger();
        QCOMPARE(c.status().state, S::UpToDate);
        pause = find(m.menu(), "Pause Syncing")->menu();
        find(pause, "Until Tomorrow")->trigger();
        QCOMPARE(c.status().pausedUntil, QDateTime(QDate(2026, 12, 1), QTime(6, 0)));
        find(m.menu(), "Resume Syncing")->trigger();
        find(find(m.menu(), "Pause Syncing")->menu(), "Until I Resume")->trigger();
        QCOMPARE(c.status().state, S::Paused);
        QVERIFY(!c.status().pausedUntil.isValid());
    }
    void commandsSendTheirSignals()
    {
        SyncController c;
        c.setFolder("/some/folder");
        TrayMenu m(&c);
        c.setStatus(make(S::UpToDate));
        QSignalSpy folder(&m, &TrayMenu::openFolderRequested), window(&m, &TrayMenu::openWindowRequested), settings(&m, &TrayMenu::showSettingsRequested), quit(&m, &TrayMenu::quitRequested);
        find(m.menu(), "Open JeffDrive Folder")->trigger();
        find(m.menu(), "Open JeffDrive")->trigger();
        find(m.menu(), "Settings")->trigger();
        find(m.menu(), "Quit JeffDrive")->trigger();
        QCOMPARE(folder.count(), 1);
        QCOMPARE(window.count(), 1);
        QCOMPARE(settings.count(), 1);
        QCOMPARE(quit.count(), 1);
    }
};

JD_TEST(TrayMenuTests);
#include "traymenu_test.moc"
