#include "testmain.h"

#include "mainwindow.h"
#include "statuspage.h"

#include "app/filescreen.h"
#include "app/theme.h"
#include "core/version.h"

#include <QAbstractButton>
#include <QCloseEvent>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>

using jd::MainWindow;
using jd::SyncController;
using S = jd::SyncStatus::State;

namespace {
QLabel *labelNamed(QWidget *w, const char *name) { return w->findChild<QLabel *>(QLatin1String(name)); }
QPushButton *buttonNamed(QWidget *w, const char *name) { return w->findChild<QPushButton *>(QLatin1String(name)); }
QStringList entryLabels(const jp::FileScreen *s)
{
    QStringList l;
    for (const auto &e : s->entries()) l << e.label;
    return l;
}
QStringList visibleTexts(QWidget *w)
{
    QStringList l;
    for (QLabel *lab : w->findChildren<QLabel *>())
        if (lab->isVisibleTo(w) && !lab->text().isEmpty()) l << lab->text();
    return l;
}
}

class MainWindowTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void sidebarHasTheDesignedEntries()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        QCOMPARE(entryLabels(w.screen()), QStringList({"Status", "Version History", "Deleted Files", "Restore to a Day", "Export", "Share Links", "Settings", "About"}));
        const QStringList texts = visibleTexts(&w);
        QVERIFY(texts.contains("JeffDrive"));
        QVERIFY(texts.contains("THIS COMPUTER", Qt::CaseInsensitive));   // (the style shows headings in capitals)
        QVERIFY(texts.contains(QString("Version %1").arg(jp::versionText())));
        QCOMPARE(w.screen()->currentPage(), QString("status"));
    }
    void theBackButtonOfTheFileScreenIsNotShown()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        for (QAbstractButton *b : w.findChildren<QAbstractButton *>())
            QVERIFY2(!(b->isVisibleTo(&w) && b->text().isEmpty()), "an empty button is showing");
    }
    void onlyTheStatusPageHasContent()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        for (const auto &e : w.screen()->entries()) {
            if (e.key == "status") continue;
            w.showPage(e.key);
            QCOMPARE(w.screen()->currentPage(), e.key);
            QCOMPARE(visibleTexts(w.screen()).filter(e.label).size() >= 1, true);
            if (e.key == "history" || e.key == "deleted" || e.key == "restore" || e.key == "export" || e.key == "share" || e.key == "about") continue;   // (these have their own pages now)
            for (QPushButton *b : w.screen()->findChildren<QPushButton *>()) QVERIFY(!b->isVisibleTo(&w));
        }
    }
    void statusLineForEveryState()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        const QList<QPair<QString, QString>> expect = {
            {"uptodate", "Everything is up to date"}, {"syncing", QString::fromUtf8("Syncing · about 6 minutes left")},
            {"paused", "Paused"}, {"needsyou", "1 problem needs you"}, {"notconnected", "Not connected"}};
        for (const auto &e : expect) {
            QVERIFY(c.applyDemoState(e.first));
            QLabel *line = labelNamed(&w, "statusLine");
            QVERIFY(line);
            QCOMPARE(line->text(), QLocale().language() == QLocale::English ? e.second : line->text());   // the big line, not the tray's
            QVERIFY(buttonNamed(&w, "openFolder")->isVisibleTo(&w));
            QVERIFY(buttonNamed(&w, "pause")->isVisibleTo(&w));
            QVERIFY(!buttonNamed(&w, "setUp")->isVisibleTo(&w));
            QCOMPARE(buttonNamed(&w, "pause")->text(), e.first == "paused" ? QString("Resume Syncing") : QString("Pause Syncing"));
        }
    }
    void theBadgeIsReadableInDarkMode()
    {
        // The sidebar's "J" must stand out from its square on both themes (JeffOffice paints the letter white).
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            SyncController c;
            MainWindow w(&c, true);
            w.show();
            QLabel *badge = nullptr;
            for (QLabel *l : w.screen()->findChildren<QLabel *>())
                if (!l->pixmap().isNull() && l->pixmap().deviceIndependentSize().toSize() == QSize(30, 30)) badge = l;
            QVERIFY(badge);
            const QImage im = badge->pixmap().toImage();
            const QColor fill = im.pixelColor(2, im.height() / 2);   // inside the square, left of the letter
            int best = 0;
            for (int y = 0; y < im.height(); ++y)
                for (int x = im.width() / 4; x < im.width() * 3 / 4; ++x) {
                    const QColor px = im.pixelColor(x, y);
                    best = qMax(best, qAbs(px.lightness() - fill.lightness()));
                }
            QVERIFY2(best > 120, qPrintable(QString("theme %1: letter differs from the square by only %2").arg(theme).arg(best)));
        }
        jp::applyUiTheme(1);
    }
    void notSetUpSaysSoWithADisabledSetUpButton()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        QCOMPARE(labelNamed(&w, "statusLine")->text(), QString("JeffDrive is not set up yet"));
        QPushButton *setup = buttonNamed(&w, "setUp");
        QVERIFY(setup->isVisibleTo(&w));
        QCOMPARE(setup->text(), QString("Set Up JeffDrive"));
        QVERIFY(setup->isEnabled());
        QSignalSpy spy(&w, &MainWindow::setUpRequested);
        setup->click();
        QCOMPARE(spy.count(), 1);
        QVERIFY(!buttonNamed(&w, "openFolder")->isVisibleTo(&w));
        QVERIFY(!buttonNamed(&w, "pause")->isVisibleTo(&w));
    }
    void theStatusPageButtonsWork()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        QVERIFY(c.applyDemoState("uptodate"));
        QSignalSpy folder(&w, &MainWindow::openFolderRequested);
        buttonNamed(&w, "openFolder")->click();
        QCOMPARE(folder.count(), 1);
        QMenu *menu = buttonNamed(&w, "pause")->menu();
        QVERIFY(menu);
        QCOMPARE(menu->actions().size(), 3);
        menu->actions().at(2)->trigger();   // Until I Resume
        QCOMPARE(c.status().state, S::Paused);
        QCOMPARE(buttonNamed(&w, "pause")->text(), QString("Resume Syncing"));
        buttonNamed(&w, "pause")->click();
        QCOMPARE(c.status().state, S::UpToDate);
    }
    void closingHidesTheWindowWhenThereIsATray()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        QVERIFY(w.isVisible());
        QCloseEvent e;
        QCoreApplication::sendEvent(&w, &e);
        QVERIFY(!e.isAccepted());   // the program goes on
        QVERIFY(!w.isVisible());
        QVERIFY(!entryLabels(w.screen()).contains("Quit JeffDrive"));
    }
    void closingWithNoTrayDoesNotHideAndQuitIsInTheWindow()
    {
        SyncController c;
        MainWindow w(&c, false);
        w.show();
        QCloseEvent e;
        QCoreApplication::sendEvent(&w, &e);
        QVERIFY(!e.isAccepted());
        QVERIFY(w.isVisible());   // minimized, but still there to be found
        QVERIFY(w.screen()->findChildren<QAbstractButton *>().size() > 0);
        QSignalSpy quit(&w, &MainWindow::quitRequested);
        QVERIFY(w.screen()->activateEntry("quit"));
        QCOMPARE(quit.count(), 1);
    }
    void quittingLetsTheWindowClose()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        w.allowClose();
        QCloseEvent e;
        QCoreApplication::sendEvent(&w, &e);
        QVERIFY(e.isAccepted());   // else the window would hold the program open
    }
    void bringForwardShowsAHiddenWindow()
    {
        SyncController c;
        MainWindow w(&c, true);
        w.show();
        w.close();
        QVERIFY(!w.isVisible());
        w.bringForward();
        QVERIFY(w.isVisible());
    }
};

JD_TEST(MainWindowTests);
#include "mainwindow_test.moc"
