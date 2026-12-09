#include "testmain.h"

#include "historyrig.h"
#include "historyscreens.h"
#include "mainwindow.h"

#include "app/filescreen.h"

#include <QAbstractItemModel>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QThread>
#include <QTableView>
#include <QTest>

using namespace jdtest;
using namespace histrig;
using jd::DayPreview;
using jd::DeletedFilesPage;
using jd::HistoryModel;
using jd::PreviewLine;
using jd::RestoreDayPage;
using jd::VersionHistoryPage;

namespace {

// A plan as the model words it, for a folder that has `moves` newer files (a test builds one the way the model's own wording function does).
DayPreview plan(quint64 goBack, quint64 bringBack, quint64 newer, bool newerMoves)
{
    DayPreview p;
    p.valid = true;
    p.moment = fixedNow().addDays(-4);
    p.momentText = QStringLiteral("November 26 at 2:14 PM");
    p.goBackFiles = goBack;
    p.bringBackFiles = bringBack;
    p.newerFiles = newer;
    p.downloadBytes = (goBack + bringBack) * 1000;
    p.nothingToDo = goBack + bringBack + newer == 0;
    p.canApply = !p.nothingToDo;
    p.explanation = HistoryModel::previewLines(p, goBack, bringBack, newer, 0, 0, newerMoves, us());
    for (const PreviewLine &l : p.explanation) p.lines << l.text;
    return p;
}

template <class W> QList<QLabel *> labelsNamed(W &w, const char *name) { return w.template findChildren<QLabel *>(QLatin1String(name)); }

QPushButton *buttonNamed(QWidget &w, const char *name) { return w.findChild<QPushButton *>(QLatin1String(name)); }

// Is it there to be pressed (made, shown, and not disabled)?
bool canPress(QWidget &page, const char *name)
{
    QPushButton *b = buttonNamed(page, name);
    return b && b->isVisibleTo(&page) && b->isEnabled();
}

} // namespace

class HistoryScreenTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    int m_n = 0;
    QString bucket()
    {
        const QString b = m_dir.filePath(QString("bucket%1").arg(m_n));
        QDir().mkpath(b);
        return b;
    }
    QString root() { return m_dir.filePath(QString("r%1").arg(m_n)); }
    static int rows(QTableView *t) { return t && t->model() ? t->model()->rowCount() : -1; }

private Q_SLOTS:
    void init() { ++m_n; }

    void exactlyOneExplanationLineIsBoldAndItIsTheMoveToDeletedLine()
    {
        RestoreDayPage page;
        const DayPreview moves = plan(2, 3, 38, true);
        page.showPreview(moves);
        const QList<QLabel *> lines = labelsNamed(page, "explanationLine");
        QCOMPARE(lines.size(), int(moves.explanation.size()));
        QString boldText;
        int bold = 0;
        for (int i = 0; i < lines.size(); ++i) {
            QCOMPARE(lines[i]->text(), moves.explanation[size_t(i)].text);   // in the model's order, as plain sentences
            QCOMPARE(lines[i]->textFormat(), Qt::PlainText);
            if (lines[i]->font().bold()) {
                ++bold;
                boldText = lines[i]->text();
            }
        }
        QCOMPARE(bold, 1);
        bool isTheMove = false;
        for (const PreviewLine &l : moves.explanation)
            if (l.kind == PreviewLine::MovesToDeleted && l.emphasized && l.text == boldText) isTheMove = true;
        QVERIFY2(isTheMove, qPrintable(boldText));
        // without that line, nothing is bold
        const DayPreview stays = plan(2, 3, 38, false);
        page.showPreview(stays);
        const QList<QLabel *> again = labelsNamed(page, "explanationLine");
        QCOMPARE(again.size(), int(stays.explanation.size()));
        for (QLabel *l : again) QVERIFY2(!l->font().bold(), qPrintable(l->text()));
    }

    void aPlanThatChangesNothingHasNoRestoreButton()
    {
        HistoryModel m(nullptr, opts());
        RestoreDayPage page;
        page.setModel(&m);
        DayPreview nothing = plan(0, 0, 0, true);
        QVERIFY(!nothing.canApply);
        page.showPreview(nothing);
        QVERIFY(!buttonNamed(page, "restoreDay"));
        QVERIFY(canPress(page, "closeButton"));
        page.showPreview(plan(1, 0, 0, true));   // (and a plan that changes something has both)
        QVERIFY(canPress(page, "restoreDay"));
        QVERIFY(canPress(page, "cancelButton"));
    }

    void aFileNamedLikeMarkupIsShownAsItsName()
    {
        // (a drive does not hold a name with "<" in it, so the real list is given a name made of the same markup written as entities, which
        // a label that read markup would turn into tags; the restore's own words are tried with the tags themselves)
        const QString odd = "&lt;b&gt;x&lt;&#47;b&gt;.txt";
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, odd, randomBytes(100, 1));
        put(a, b, QStringLiteral("zz-keep.txt"), QByteArray("keeps the folder from being emptied"));
        gone(a, b, odd);
        HistoryModel m(a.runner(), opts(10));
        DeletedFilesPage page;
        page.setModel(&m);
        page.show();
        QTRY_COMPARE_WITH_TIMEOUT(rows(page.findChild<QTableView *>("deletedList")), 1, kWait);
        QTableView *t = page.findChild<QTableView *>("deletedList");
        QAbstractItemModel *tm = t->model();
        QCOMPARE(tm->index(0, 0).data(Qt::DisplayRole).toString(), odd);
        QVERIFY(tm->index(0, 0).data(Qt::ToolTipRole).toString().contains(odd.toHtmlEscaped()));   // (it reads markup, so it is given the name escaped)
        t->selectRow(0);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "restoreDeleted"), kWait);
        QTest::mouseClick(buttonNamed(page, "restoreDeleted"), Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(page.restoreStatus()->finished(), kWait);
        const QString tags = "<b>x</b>.txt";
        jd::RestoreProgress progress;
        progress.filesDone = 1;
        progress.filesTotal = 2;
        progress.current = tags;
        progress.text = "Restoring 1 of 2 files";
        jd::RestoreReport report;
        report.headline = "Restored \u201c" + tags + "\u201d.";
        report.details << "Your changes to \u201c" + tags + "\u201d had not been synced yet, so they were kept as \u201c<i>y</i>\u201d.";
        page.restoreStatus()->begin();
        Q_EMIT m.restoreProgress(progress);
        bool named = false;
        for (QLabel *l : page.findChildren<QLabel *>()) {
            QCOMPARE(l->textFormat(), Qt::PlainText);
            if (l->text().contains(tags)) named = true;
        }
        QVERIFY(named);   // the file just finished is named, tags and all
        Q_EMIT m.restoreFinished(report);
        QStringList shown;
        for (QLabel *l : page.findChildren<QLabel *>()) {
            QCOMPARE(l->textFormat(), Qt::PlainText);
            shown << l->text();
        }
        QVERIFY(shown.contains(report.headline));
        QVERIFY(shown.contains(report.details.first()));
    }

    void everyButtonThatStartsSomethingIsDisabledWhileARestoreRuns()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 4; ++i) put(a, b, "doc.txt", randomBytes(i * 100, unsigned(i)));
        HistoryModel m(a.runner(), opts(3));
        VersionHistoryPage page;
        page.setModel(&m);
        page.show();
        page.showFile("doc.txt");
        QTableView *t = page.findChild<QTableView *>("versionList");
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 3, kWait);
        t->selectRow(1);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "restoreVersion"), kWait);
        QVERIFY(canPress(page, "showMore"));
        QVERIFY(canPress(page, "saveCopy"));
        a.getDelay->store(80);
        QTest::mouseClick(buttonNamed(page, "restoreVersion"), Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(m.restoring(), kWait);
        for (const char *name : {"restoreVersion", "saveCopy", "showMore", "chooseFile"}) QVERIFY2(!buttonNamed(page, name)->isEnabled(), name);
        QVERIFY(canPress(page, "cancelRestore"));
        QTRY_VERIFY_WITH_TIMEOUT(!m.restoring(), kWait);
        a.getDelay->store(0);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "restoreVersion"), kWait);
        QVERIFY(canPress(page, "chooseFile"));
        // the Deleted Files and the day pages follow the same busy flag
        DeletedFilesPage deleted;
        deleted.setModel(&m);
        RestoreDayPage day;
        day.setModel(&m);
        a.getDelay->store(80);
        t->selectRow(2);
        QTest::mouseClick(buttonNamed(page, "restoreVersion"), Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(m.restoring(), kWait);
        QVERIFY(!buttonNamed(deleted, "restoreFolder")->isEnabled());
        QVERIFY(!buttonNamed(day, "previewDay")->isEnabled());
        QTRY_VERIFY_WITH_TIMEOUT(!m.restoring(), kWait);
        a.getDelay->store(0);
    }

    void aRestoreTheModelRefusesShowsItsReason()
    {
        HistoryModel m(nullptr, opts());
        RestoreDayPage page;
        page.setModel(&m);
        DayPreview stranger = plan(1, 0, 0, false);
        stranger.valid = false;   // (a plan this model did not make)
        page.showPreview(stranger);
        QVERIFY(canPress(page, "restoreDay"));
        QTest::mouseClick(buttonNamed(page, "restoreDay"), Qt::LeftButton);
        QCOMPARE(page.problemText(), QString("Preview what will change first, then restore."));
        QVERIFY(!page.restoreStatus()->running());
        QVERIFY(!m.restoring());
    }

    void showMoreAppendsTheNextPage()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 5; ++i) put(a, b, "doc.txt", randomBytes(i * 100, unsigned(i)));
        HistoryModel m(a.runner(), opts(3));
        VersionHistoryPage page;
        page.setModel(&m);
        page.show();
        page.showFile("doc.txt");
        QTableView *t = page.findChild<QTableView *>("versionList");
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 3, kWait);
        QCOMPARE(t->model()->index(0, 0).data(Qt::DisplayRole).toString().contains("current"), true);
        const QString first = t->model()->index(0, 0).data(Qt::DisplayRole).toString();
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "showMore"), kWait);
        QTest::mouseClick(buttonNamed(page, "showMore"), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 5, kWait);
        QCOMPARE(t->model()->index(0, 0).data(Qt::DisplayRole).toString(), first);   // (the first rows stay)
        QTRY_VERIFY_WITH_TIMEOUT(!buttonNamed(page, "showMore")->isVisibleTo(&page), kWait);   // nothing more to show
    }

    void aFailedListShowsTheModelsSentenceAndNoModelSaysNoDrive()
    {
        Comp a(root(), "Desk", bucket(), false);   // (a runner that is not running)
        HistoryModel m(a.runner(), opts());
        VersionHistoryPage page;
        page.setModel(&m);
        page.showFile("doc.txt");
        QTRY_COMPARE_WITH_TIMEOUT(page.problemText(), QString("JeffDrive is not running right now, so history is not available. Start JeffDrive and try again."), kWait);
        DeletedFilesPage none;
        none.setModel(nullptr);
        QCOMPARE(none.problemText(), QString("JeffDrive is not connected to a drive, so history is not available."));
        QVERIFY(!none.findChild<QPushButton *>("restoreDeleted")->isEnabled());
    }

    void theOutOfDateNoticeComesWithARefreshThatReloads()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", randomBytes(100, 1));
        HistoryModel m(a.runner(), opts(10));
        VersionHistoryPage page;
        page.setModel(&m);
        page.show();
        page.showFile("doc.txt");
        QTableView *t = page.findChild<QTableView *>("versionList");
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 1, kWait);
        QVERIFY(!page.outOfDateShown());
        put(b, a, "doc.txt", randomBytes(200, 2));
        QTRY_VERIFY_WITH_TIMEOUT(page.outOfDateShown(), kWait);
        QCOMPARE(page.findChild<QLabel *>("outOfDateText")->text(), m.outOfDateText());
        QTest::mouseClick(buttonNamed(page, "refresh"), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 2, kWait);
        QVERIFY(!page.outOfDateShown());
    }

    void aDayPlanRestoresWithProgressAndTheModelsResultSentences()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", randomBytes(100, 1));
        const QDateTime then = QDateTime::currentDateTimeUtc().addMSecs(300);
        QThread::msleep(500);
        put(b, a, "doc.txt", randomBytes(200, 2));
        HistoryModel m(a.runner(), opts(10));
        QSignalSpy ready(&m, &HistoryModel::previewReady);
        QVERIFY(m.previewDay(then).ok);
        QTRY_VERIFY_WITH_TIMEOUT(ready.count() == 1, kWait);
        const DayPreview real = qvariant_cast<DayPreview>(ready.takeFirst().at(0));
        QVERIFY(real.canApply);
        RestoreDayPage page;
        page.setModel(&m);
        page.show();
        page.showPreview(real);
        QCOMPARE(page.step(), RestoreDayPage::Step::Confirm);
        QCOMPARE(labelsNamed(page, "explanationLine").first()->text(), real.explanation.front().text);
        QTest::mouseClick(buttonNamed(page, "restoreDay"), Qt::LeftButton);
        QCOMPARE(page.step(), RestoreDayPage::Step::Restoring);
        QVERIFY(canPress(page, "cancelRestore"));
        QTRY_COMPARE_WITH_TIMEOUT(page.step(), RestoreDayPage::Step::Finished, kWait);
        QCOMPARE(page.restoreStatus()->findChild<QLabel *>("restoreHeadline")->text(), QString("Restored 1 file."));
        QVERIFY(a.has("doc.txt", randomBytes(100, 1)));
        QTest::mouseClick(buttonNamed(page, "dismissRestore"), Qt::LeftButton);
        QCOMPARE(page.step(), RestoreDayPage::Step::Pick);
        QVERIFY(canPress(page, "previewDay"));
    }

    void cancellingAPreviewGoesBackToChoosingTheDay()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", randomBytes(100, 1));
        HistoryModel m(a.runner(), opts());
        RestoreDayPage page;
        page.setToday(fixedNow().date());
        page.setModel(&m);
        page.show();
        a.getDelay->store(80);
        QTest::mouseClick(buttonNamed(page, "previewDay"), Qt::LeftButton);
        QCOMPARE(page.step(), RestoreDayPage::Step::Waiting);
        QVERIFY(canPress(page, "cancelPreview"));
        QVERIFY(!buttonNamed(page, "previewDay")->isEnabled());
        QTest::mouseClick(buttonNamed(page, "cancelPreview"), Qt::LeftButton);
        QCOMPARE(page.step(), RestoreDayPage::Step::Pick);
        QTRY_VERIFY_WITH_TIMEOUT(!m.previewing(), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "previewDay"), kWait);
        a.getDelay->store(0);
    }

    void theProgressCardNamesTheFileBeingRestoredAndItsCountAgrees()
    {
        HistoryModel m(nullptr, opts());
        RestoreDayPage page;
        page.setModel(&m);
        page.show();
        const QString file = "Trip photos/IMG_0401.jpg";
        jd::RestoreProgress p;
        p.filesDone = 0;
        p.filesTotal = 6;
        p.current = file;
        p.text = "Restoring 0 of 6 files";
        page.restoreStatus()->begin();
        Q_EMIT m.restoreProgress(p);
        QCOMPARE(page.restoreStatus()->findChild<QLabel *>("restoreCurrent")->text(), "Restoring: " + file);
        QCOMPARE(page.restoreStatus()->findChild<QLabel *>("restoreHeadline")->text(), QString("0 of 6 files restored"));
        for (QLabel *l : page.findChildren<QLabel *>()) QVERIFY2(!l->text().contains("Last restored"), qPrintable(l->text()));
        p.filesDone = 1;
        p.filesTotal = 1;
        Q_EMIT m.restoreProgress(p);
        QCOMPARE(page.restoreStatus()->findChild<QLabel *>("restoreHeadline")->text(), QString("1 of 1 file restored"));
        p.filesTotal = 0;   // not known: the model's own words
        p.text = "1 file restored so far";
        Q_EMIT m.restoreProgress(p);
        QCOMPARE(page.restoreStatus()->findChild<QLabel *>("restoreHeadline")->text(), p.text);
    }

    void restoreAllDeletedFilesAsksFirstAndCancelIsTheDefault()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        const char *names[] = {"Old/one.txt", "Old/two.txt", "three.txt"};
        for (const char *n : names) put(a, b, n, randomBytes(2048, 5));
 put(a, b, QStringLiteral("zz-keep.txt"), QByteArray("keeps the folder from being emptied"));
        for (const char *n : names) gone(a, b, n);
        HistoryModel m(a.runner(), opts(10));
        DeletedFilesPage page;
        page.setModel(&m);
        page.show();
        QTableView *t = page.findChild<QTableView *>("deletedList");
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 3, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "restoreFolder"), kWait);
        QTest::mouseClick(buttonNamed(page, "restoreFolder"), Qt::LeftButton);
        auto *box = page.findChild<QMessageBox *>("confirmRestoreAll");
        QVERIFY(box && box->isVisible());
        QVERIFY(!m.restoring());
        QCOMPARE(box->defaultButton(), box->button(QMessageBox::Cancel));
        QCOMPARE(box->button(QMessageBox::Yes)->text(), QString("Restore"));
        QVERIFY2(box->text().contains("3 files"), qPrintable(box->text()));
        QVERIFY2(box->text().contains("your whole drive"), qPrintable(box->text()));
        QVERIFY(box->informativeText().contains("They return to the folders they were deleted from."));
        box->button(QMessageBox::Cancel)->click();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!m.restoring());
        QVERIFY(!QFile::exists(a.file("three.txt")));
        QTest::mouseClick(buttonNamed(page, "restoreFolder"), Qt::LeftButton);
        box = page.findChild<QMessageBox *>("confirmRestoreAll");
        QVERIFY(box && box->isVisible());
        box->button(QMessageBox::Yes)->click();
        QTRY_VERIFY_WITH_TIMEOUT(page.restoreStatus()->finished(), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(a.has("Old/one.txt", randomBytes(2048, 5)) && a.has("three.txt", randomBytes(2048, 5)), kWait);
    }

    void theQuestionSaysOnlyWhatIsKnownAndASingleRestoreAsksNothing()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 5; ++i) put(a, b, QString("d/f%1.txt").arg(i), randomBytes(1000, unsigned(i)));
 put(a, b, QStringLiteral("zz-keep.txt"), QByteArray("keeps the folder from being emptied"));
        for (int i = 1; i <= 5; ++i) gone(a, b, QString("d/f%1.txt").arg(i));
        HistoryModel m(a.runner(), opts(2));   // two rows to a page: the list is not all here
        DeletedFilesPage page;
        page.setModel(&m);
        page.show();
        page.showFolder("d");
        QTableView *t = page.findChild<QTableView *>("deletedList");
        QTRY_COMPARE_WITH_TIMEOUT(rows(t), 2, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "restoreFolder"), kWait);
        QTest::mouseClick(buttonNamed(page, "restoreFolder"), Qt::LeftButton);
        auto *box = page.findChild<QMessageBox *>("confirmRestoreAll");
        QVERIFY(box && box->isVisible());
        QVERIFY2(box->text().contains("5 files") && box->text().contains("d"), qPrintable(box->text()));
        QVERIFY2(!box->text().contains(" KB") && !box->text().contains(" bytes"), qPrintable(box->text()));   // the size of the rest is not known
        box->button(QMessageBox::Cancel)->click();
        t->selectRow(0);
        QTRY_VERIFY_WITH_TIMEOUT(canPress(page, "restoreDeleted"), kWait);
        QTest::mouseClick(buttonNamed(page, "restoreDeleted"), Qt::LeftButton);
        QVERIFY(m.restoring() || page.restoreStatus()->isVisibleTo(&page));   // it started at once
        for (QMessageBox *q : page.findChildren<QMessageBox *>()) QVERIFY(!q->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(page.restoreStatus()->finished(), kWait);
    }

    void aPageShownLeavesNoFocusRingOnAnotherSidebarItem()
    {
        jd::SyncController c;
        c.setFolder("/home/alex/JeffDrive");
        jd::MainWindow w(&c, true);
        w.resize(900, 620);
        w.show();
        QVERIFY(QTest::qWaitForWindowActive(&w));
        auto wrongRing = [&w]() -> QString {
            QAbstractButton *checked = nullptr;
            for (QAbstractButton *b : w.screen()->findChildren<QAbstractButton *>())
                if (b->isCheckable() && b->isChecked()) checked = b;
            for (QAbstractButton *b : w.screen()->findChildren<QAbstractButton *>())
                if (b->isCheckable() && b->hasFocus() && b != checked) return b->text();
            return checked ? QString() : QStringLiteral("nothing is selected");
        };
        QCOMPARE(wrongRing(), QString());
        w.showPage("deleted");
        QCOMPARE(wrongRing(), QString());
        w.showPage("restore");
        QCOMPARE(wrongRing(), QString());
        w.showVersionHistory("/home/alex/JeffDrive/a.txt");
        QCOMPARE(wrongRing(), QString());
        // and a click on an item, as a person does
        for (QAbstractButton *b : w.screen()->findChildren<QAbstractButton *>())
            if (b->isCheckable() && !b->isChecked()) {
                QTest::mouseClick(b, Qt::LeftButton);
                break;
            }
        QCOMPARE(wrongRing(), QString());
        // a window made for another page shows it with the ring on its item from the first paint
        jd::MainWindow w2(&c, true);
        w2.showPage("deleted");
        w2.show();
        QVERIFY(QTest::qWaitForWindowActive(&w2));
        auto w2ring = [&w2]() -> QString {
            for (QAbstractButton *b : w2.screen()->findChildren<QAbstractButton *>())
                if (b->isCheckable() && b->hasFocus() && !b->isChecked()) return b->text();
            return QString();
        };
        QTRY_COMPARE(w2ring(), QString());
    }

    void aRealPreviewMovesANewerFileAndTheBoldLineIsTheMoveLine_data()
    {
        QTest::addColumn<bool>("scanning");
        QTest::newRow("this system's watcher") << false;
        QTest::newRow("the scanning watcher") << true;   // (what macOS has: a file a pull wrote and the restore removed must still be published as deleted)
    }

    void aRealPreviewMovesANewerFileAndTheBoldLineIsTheMoveLine()
    {
        QFETCH(bool, scanning);
        Comp a(root(), "Desk", bucket(), true, scanning), b(root(), "Laptop", bucket());
        put(a, b, "old.txt", randomBytes(100, 1));
        QThread::msleep(400);
        const QDateTime then = QDateTime::currentDateTimeUtc();
        QThread::msleep(400);
        put(b, a, "newer.txt", randomBytes(300, 2));
        HistoryModel m(a.runner(), opts(10));
        QSignalSpy ready(&m, &HistoryModel::previewReady);
        QVERIFY(m.previewDay(then).ok);
        QTRY_VERIFY_WITH_TIMEOUT(ready.count() == 1, kWait);
        const DayPreview real = qvariant_cast<DayPreview>(ready.takeFirst().at(0));
        QVERIFY(real.canApply);
        QCOMPARE(real.newerFiles, quint64(1));
        RestoreDayPage page;
        page.setModel(&m);
        page.show();
        page.showPreview(real);
        const QList<QLabel *> lines = labelsNamed(page, "explanationLine");
        QCOMPARE(lines.size(), int(real.explanation.size()));
        QList<QLabel *> bold;
        for (QLabel *l : lines)
            if (l->font().bold()) bold << l;
        QCOMPARE(bold.size(), 1);
        QString moveText;
        for (const PreviewLine &l : real.explanation)
            if (l.kind == PreviewLine::MovesToDeleted) moveText = l.text;
        QCOMPARE(bold.first()->text(), moveText);
        QCOMPARE(moveText, QString("1 file that did not exist then will move to Deleted Files. You can restore it from there."));
        QTest::mouseClick(buttonNamed(page, "restoreDay"), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(page.step(), RestoreDayPage::Step::Finished, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(a.file("newer.txt")), kWait);
        QVERIFY(a.has("old.txt", randomBytes(100, 1)));
        DeletedFilesPage deleted;
        deleted.setModel(&m);
        deleted.show();
        QTableView *t = deleted.findChild<QTableView *>("deletedList");
        // The restore takes the file off the disk; the drive's own sync pass then publishes that as a deletion, a moment later
        // (a long moment on a busy machine). A list read before that shows no row, as it should: the page says so by marking
        // the lists out of date. So read again, as the person would with Refresh, each time the page says the drive moved.
        QElapsedTimer waited;
        waited.start();
        for (int tries = 1;; ++tries) {
            QTRY_VERIFY_WITH_TIMEOUT(!m.deletedLoading(), kWait);
            if (rows(t) == 1) break;
            QVERIFY2(waited.elapsed() < 4 * kWait, "the deletion was never published");
            if (!m.outOfDate()) QSignalSpy(&m, &HistoryModel::outOfDateChanged).wait(2000);
            deleted.showFolder(QString());
        }
        QCOMPARE(t->model()->index(0, 0).data(Qt::DisplayRole).toString(), QString("newer.txt"));
    }

    void versionHistoryOpensOnAFileInsideTheDriveFolderOnly()
    {
        QTemporaryDir home;   // (a path that is absolute on every system, and a real one)
        QVERIFY(home.isValid());
        jd::SyncController c;
        c.setFolder(home.filePath("alex/JeffDrive"));
        jd::MainWindow w(&c, true);
        w.showVersionHistory(home.filePath("alex/JeffDrive/Finance/Budget 2027.xlsx"));
        auto *page = w.findChild<VersionHistoryPage *>();
        QVERIFY(page);
        QCOMPARE(page->file(), QString("Finance/Budget 2027.xlsx"));
        w.showVersionHistory(home.filePath("alex/Other/secret.txt"));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);   // (the page it replaced)
        page = w.findChild<VersionHistoryPage *>();
        QVERIFY(page->file().isEmpty());
        QCOMPARE(page->problemText(), QString("Choose a file inside the JeffDrive folder."));
        // the other two pages are reached from the sidebar
        w.showPage("deleted");
        QVERIFY(w.findChild<DeletedFilesPage *>());
        w.showPage("restore");
        QVERIFY(w.findChild<RestoreDayPage *>());
    }
};

JD_TEST(HistoryScreenTests);
#include "historyscreens_test.moc"
