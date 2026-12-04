#include "testmain.h"

#include "exportmodel.h"
#include "exportpage.h"
#include "historyrig.h"
#include "mainwindow.h"

#include <QCheckBox>
#include <QDateEdit>
#include <QDirIterator>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSignalSpy>
#include <QThread>
#include <QTest>

#include <atomic>

using namespace jdtest;
using namespace histrig;
using jd::ExportModel;
using jd::ExportPage;
using jd::ExportProgress;
using jd::ExportSummary;
using jd::HistoryModel;

namespace {

QPushButton *button(QWidget &w, const char *name) { return w.findChild<QPushButton *>(QLatin1String(name)); }
QLabel *label(QWidget &w, const char *name) { return w.findChild<QLabel *>(QLatin1String(name)); }
void click(QWidget &w, const char *name)
{
    QPushButton *b = button(w, name);
    QVERIFY2(b, name);
    QVERIFY2(b->isEnabled(), name);
    QTest::mouseClick(b, Qt::LeftButton);
}

// Every file under `folder`, as its path below it and its bytes (the export's own marker and temporary folder left out).
QMap<QString, QByteArray> filesUnder(const QString &folder)
{
    QMap<QString, QByteArray> out;
    QDirIterator it(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    const QDir base(folder);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString rel = base.relativeFilePath(path);
        if (rel.startsWith(QLatin1String(".jd-"))) continue;
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) out.insert(rel, f.readAll());
    }
    return out;
}

ExportModel::Options slowOptions(int msPerFile)
{
    ExportModel::Options o;
    o.engine.filesPerRound = 1;
    o.progressGapMs = 0;
    o.killAt = [msPerFile](const std::string &point, const std::string &) {
        if (point == "placed") QThread::msleep(unsigned(msPerFile));
        return false;
    };
    return o;
}

ExportSummary many(quint64 failed, quint64 listed)
{
    ExportSummary s;
    s.written = 7;
    s.failed = failed;
    s.filesTotal = 7 + failed;
    for (quint64 i = 0; i < listed; ++i) {
        s.failedPaths << QStringLiteral("docs/file %1.txt").arg(i);
        s.failedReasons << QStringLiteral("the file could not be read");
    }
    return s;
}

} // namespace

class ExportPageTests : public QObject {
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
    QString out(const char *name = "out")
    {
        const QString d = m_dir.filePath(QString("%1%2").arg(name).arg(m_n));
        return d;
    }
    // A drive of `n` files on two computers (so that the other has read what the first published).
    void fill(Comp &a, Comp &b, int n)
    {
        for (int i = 0; i < n; ++i) put(a, b, QString("d%1/file%2.bin").arg(i % 3).arg(i), randomBytes(200 + i * 13, unsigned(i + 1)));
    }
    ExportPage::Step stepOf(ExportPage &p) { return p.step(); }

private Q_SLOTS:
    void init() { ++m_n; }

    void exportIsDisabledUntilADestinationIsChosen()
    {
        ExportPage page;
        page.setDriveFolder("/home/alex/JeffDrive");
        page.show();
        QPushButton *go = button(page, "exportButton");
        QVERIFY(go);
        QVERIFY(go->isVisible());
        QVERIFY(!go->isEnabled());
        page.chooseDestination = [] { return QString("/home/alex/Exports/Drive"); };
        click(page, "chooseDestination");
        QVERIFY(go->isEnabled());
        QCOMPARE(label(page, "destinationPath")->text(), QString("/home/alex/Exports/Drive"));
        // a plain sentence states the rules before they are hit
        QVERIFY(label(page, "destinationRule")->isVisible());
        QCOMPARE(label(page, "destinationRule")->text(), QString("Choose an empty folder outside your JeffDrive folder."));
        // no choice at all (the dialog was closed) leaves it as it was
        page.chooseDestination = [] { return QString(); };
        click(page, "chooseDestination");
        QVERIFY(go->isEnabled());
        QCOMPARE(page.destination(), QString("/home/alex/Exports/Drive"));
    }

    void aRefusedStartShowsTheReasonAndStaysOnTheForm()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 2);
        ExportModel m(a.runner());
        ExportPage page;
        page.setModel(&m);
        page.setDriveFolder(a.folder);
        page.show();
        // a folder that is not empty
        const QString full = out("full");
        jdtest::writeFile(full + "/mine.txt", "my own file");
        page.chooseDestination = [&] { return full; };
        click(page, "chooseDestination");
        click(page, "exportButton");
        QTRY_VERIFY_WITH_TIMEOUT(label(page, "destinationProblem")->isVisible(), kWait);
        QVERIFY(label(page, "destinationProblem")->text().contains("not empty"));
        QCOMPARE(page.step(), ExportPage::Step::Form);
        QVERIFY(button(page, "exportButton")->isVisible());
        QVERIFY(QFile::exists(full + "/mine.txt"));
        QCOMPARE(filesUnder(full).size(), 1);
        // inside the drive's own folder
        page.chooseDestination = [&] { return a.folder + "/exported"; };
        click(page, "chooseDestination");
        QVERIFY(!label(page, "destinationProblem")->isVisible());   // (choosing again clears the old reason)
        click(page, "exportButton");
        QTRY_VERIFY_WITH_TIMEOUT(label(page, "destinationProblem")->isVisible(), kWait);
        QVERIFY(label(page, "destinationProblem")->text().contains("apart"));
        QCOMPARE(page.step(), ExportPage::Step::Form);
        QVERIFY(!QFile::exists(a.folder + "/exported"));
    }

    void aRealExportWritesTheFilesOfTheDrive()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 7);
        put(a, b, "Letters/Zoning appeal.docx", randomBytes(5000, 99));
        ExportModel m(a.runner());
        QSignalSpy totals(&m, &ExportModel::totals), progress(&m, &ExportModel::progress), done(&m, &ExportModel::finished);
        ExportPage page;
        page.setModel(&m);
        page.setDriveFolder(a.folder);
        page.show();
        const QString dest = out();
        page.chooseDestination = [&] { return dest; };
        click(page, "chooseDestination");
        click(page, "exportButton");
        QTRY_COMPARE_WITH_TIMEOUT(page.step(), ExportPage::Step::Finished, kWait);
        QCOMPARE(done.count(), 1);
        QCOMPARE(totals.count(), 1);
        QCOMPARE(totals.first().at(0).toULongLong(), quint64(8));
        QVERIFY(progress.count() >= 1);
        QStringList named;
        for (const QList<QVariant> &p : progress) named << qvariant_cast<ExportProgress>(p.at(0)).current;
        QVERIFY2(named.contains("Letters/Zoning appeal.docx"), qPrintable(named.join(",")));
        // the same files as the drive's folder
        QCOMPARE(filesUnder(dest), filesUnder(a.folder));
        QCOMPARE(filesUnder(dest).size(), 8);
        QVERIFY(!QFileInfo::exists(dest + "/.jd-export-tmp"));
        QCOMPARE(label(page, "finishHeadline")->text(), QString("Export finished."));
        QCOMPARE(label(page, "finishWritten")->text(), QString("8 files exported."));
        QVERIFY(!label(page, "finishAlready")->isVisible());
        QVERIFY(!label(page, "incompleteWarning")->isVisible());
        QVERIFY(!page.findChild<QPlainTextEdit *>("failureList")->isVisible());
        // Open Folder opens the destination; Done goes back to the form
        QString opened;
        page.openFolder = [&](const QString &p) { opened = p; };
        click(page, "openFolder");
        QCOMPARE(opened, dest);
        click(page, "doneExport");
        QCOMPARE(page.step(), ExportPage::Step::Form);
        QVERIFY(!m.running());
    }

    void aFolderThatHoldsAnExportIsFinishedAndTheCardCountsWhatWasThere()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 5);
        ExportModel m(a.runner());
        const QString dest = out();
        {
            ExportPage page;
            page.setModel(&m);
            page.setDriveFolder(a.folder);
            page.show();
            page.chooseDestination = [&] { return dest; };
            click(page, "chooseDestination");
            QVERIFY(!label(page, "resumeNote")->isVisible());
            click(page, "exportButton");
            QTRY_COMPARE_WITH_TIMEOUT(page.step(), ExportPage::Step::Finished, kWait);
        }
        QVERIFY(ExportModel::holdsExport(dest));
        QFile::remove(dest + "/d1/file1.bin");
        ExportPage again;
        again.setModel(&m);
        again.setDriveFolder(a.folder);
        again.show();
        again.chooseDestination = [&] { return dest; };
        click(again, "chooseDestination");
        QVERIFY(label(again, "resumeNote")->isVisible());
        QVERIFY(label(again, "resumeNote")->text().contains("holds an export"));
        click(again, "exportButton");
        QTRY_COMPARE_WITH_TIMEOUT(again.step(), ExportPage::Step::Finished, kWait);
        QCOMPARE(label(again, "finishWritten")->text(), QString("1 file exported."));
        QVERIFY(label(again, "finishAlready")->isVisible());
        QCOMPARE(label(again, "finishAlready")->text(), QString("4 files were already there."));
        QCOMPARE(filesUnder(dest), filesUnder(a.folder));
    }

    void anExportAsOfADayLeavesOutANewerFile()
    {
        std::atomic<qint64> ago{0};
        Comp a(root(), "Desk", bucket(), false), b(root(), "Laptop", bucket(), false);
        for (Comp *c : {&a, &b}) {
            c->runner()->device().hooks.clock = [&ago] { return QDateTime::currentMSecsSinceEpoch() - ago.load(); };
            c->bridge->start();
        }
        constexpr qint64 kDay = 24 * 3600 * 1000;
        ago = 3 * kDay;
        put(a, b, "old.txt", randomBytes(300, 1));
        ago = 0;
        put(a, b, "new.txt", randomBytes(400, 2));
        ExportModel m(a.runner());
        QSignalSpy done(&m, &ExportModel::finished);
        QCOMPARE(m.latestDay(), QDate::currentDate().addDays(-1));
        const QString dest = out();
        QVERIFY(m.start(dest, m.latestDay()).ok);
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        const ExportSummary s = qvariant_cast<ExportSummary>(done.first().at(0));
        QCOMPARE(s.written, quint64(1));
        const QMap<QString, QByteArray> files = filesUnder(dest);
        QCOMPARE(files.keys(), QStringList{"old.txt"});
        QCOMPARE(files.value("old.txt"), randomBytes(300, 1));
        // the drive as it is now has both
        QSignalSpy again(&m, &ExportModel::finished);
        const QString nowDest = out("now");
        QVERIFY(m.start(nowDest).ok);
        QTRY_COMPARE_WITH_TIMEOUT(again.count(), 1, kWait);
        QCOMPARE(filesUnder(nowDest).keys(), (QStringList{"new.txt", "old.txt"}));
    }

    void thePageOffersTheDayBoxAndOnlyThisFolder()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 6);
        ExportModel m(a.runner());
        ExportPage page;
        page.setModel(&m);
        page.setDriveFolder(a.folder);
        page.setToday(QDate(2026, 11, 30));
        page.show();
        auto *whole = page.findChild<QRadioButton *>("wholeDrive");
        auto *asOf = page.findChild<QRadioButton *>("asOfDay");
        auto *day = page.findChild<QDateEdit *>("dayPicker");
        QVERIFY(whole && asOf && day);
        QVERIFY(whole->isChecked());
        QVERIFY(!day->isEnabled());
        asOf->click();
        QVERIFY(day->isEnabled());
        QCOMPARE(day->maximumDate(), QDate(2026, 11, 29));   // (today and later days are not offered)
        QCOMPARE(day->date(), QDate(2026, 11, 29));
        whole->click();
        // only one folder of the drive, chosen inside the drive folder only
        auto *only = page.findChild<QCheckBox *>("onlyFolder");
        QVERIFY(only);
        QVERIFY(!button(page, "onlyFolderChoose")->isEnabled());
        only->click();
        QVERIFY(button(page, "onlyFolderChoose")->isEnabled());
        QVERIFY(!button(page, "exportButton")->isEnabled());
        const QString dest = out();
        page.chooseDestination = [&] { return dest; };
        click(page, "chooseDestination");
        QVERIFY(!button(page, "exportButton")->isEnabled());   // (a folder to export must be chosen first)
        page.chooseOnlyFolder = [&] { return QString("/somewhere/else"); };
        click(page, "onlyFolderChoose");
        QVERIFY(label(page, "onlyFolderProblem")->isVisible());
        QVERIFY(!button(page, "exportButton")->isEnabled());
        page.chooseOnlyFolder = [&] { return a.folder + "/d1"; };
        click(page, "onlyFolderChoose");
        QVERIFY(!label(page, "onlyFolderProblem")->isVisible());
        QCOMPARE(label(page, "onlyFolderPath")->text(), QString("d1"));
        QVERIFY(button(page, "exportButton")->isEnabled());
        click(page, "exportButton");
        QTRY_COMPARE_WITH_TIMEOUT(page.step(), ExportPage::Step::Finished, kWait);
        const QMap<QString, QByteArray> files = filesUnder(dest);
        QCOMPARE(files.size(), 2);   // file1 and file4, written straight into the destination
        QVERIFY(files.contains("file1.bin") && files.contains("file4.bin"));
    }

    void todayAndLaterDaysAreRefused()
    {
        Comp a(root(), "Desk", bucket());
        ExportModel m(a.runner());
        const jd::Started s = m.start(out(), QDate::currentDate());
        QVERIFY(!s.ok);
        QCOMPARE(s.reason, QString("The end of that day has not come yet. Choose an earlier day, or export the drive as it is now."));
        QVERIFY(!m.start(out(), QDate::currentDate().addDays(3)).ok);
        QVERIFY(!m.running());
    }

    void cancelStopsTheExportAndThePageSaysSo()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 12);
        ExportModel m(a.runner(), slowOptions(80));
        ExportPage page;
        page.setModel(&m);
        page.setDriveFolder(a.folder);
        page.show();
        const QString dest = out();
        page.chooseDestination = [&] { return dest; };
        click(page, "chooseDestination");
        click(page, "exportButton");
        QTRY_COMPARE_WITH_TIMEOUT(page.step(), ExportPage::Step::Running, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(label(page, "exportHeadline")->text().contains("of 12 files exported"), kWait);
        // (the headline already says "0 of 12" when the total arrives, before the first file is named)
        QTRY_VERIFY_WITH_TIMEOUT(label(page, "exportCurrent")->text().startsWith("Exporting: "), kWait);
        QVERIFY(label(page, "exportCurrent")->text().contains(".bin"));
        click(page, "cancelExport");
        QTRY_COMPARE_WITH_TIMEOUT(page.step(), ExportPage::Step::Finished, kWait);
        QCOMPARE(label(page, "finishHeadline")->text(), QString("Export stopped."));
        QVERIFY(label(page, "retryNote")->isVisible());
        QCOMPARE(label(page, "retryNote")->text(), QString("Run Export again into the same folder to finish it."));
        QVERIFY(filesUnder(dest).size() < 12);
        QVERIFY(!m.running());
    }

    void anIncompleteExportShowsAWarning()
    {
        jd::ExportResult r;
        r.status = jd::Status::error(jd::Status::Corrupt, "2 record objects of the drive could not be read");
        r.incomplete = true;
        r.incompleteReason = "2 record objects of the drive could not be read, so files recorded after them are missing";
        r.written = 5;
        const ExportSummary s = ExportModel::summaryOf(r);
        QVERIFY(s.incomplete);
        QVERIFY(s.stopReason.isEmpty());
        QCOMPARE(s.incompleteReason, QString("2 record objects of the drive could not be read, so files recorded after them are missing."));
        ExportPage page;
        page.show();
        page.showSummary(s);
        QCOMPARE(page.step(), ExportPage::Step::Finished);
        QLabel *w = label(page, "incompleteWarning");
        QVERIFY(w->isVisible());
        QVERIFY(w->text().startsWith("This export may be missing files. 2 record objects"));
        QVERIFY(w->text().contains("files recorded after them are missing."));
        QVERIFY(label(page, "finishHeadline")->text().contains("may be missing files"));
        // a clean one has no warning
        ExportSummary clean;
        clean.written = 1;
        page.showSummary(clean);
        QVERIFY(!label(page, "incompleteWarning")->isVisible());
    }

    void theFailuresAreCountedAndListedFirstFiftyAsPlainText()
    {
        jd::ExportResult r;
        r.status = jd::Status::good();
        r.written = 3;
        r.failed = 120;
        for (int i = 0; i < 120; ++i) r.failures.push_back({"docs/file " + std::to_string(i) + ".txt", "the file could not be read"});
        ExportSummary s = ExportModel::summaryOf(r);
        QCOMPARE(s.failed, quint64(120));
        QCOMPARE(s.failedPaths.size(), 50);
        QCOMPARE(s.failedReasons.size(), 50);
        s.failedPaths[1] = "<b>bold</b> & <img src=x>.txt";
        s.failedReasons[1] = "<i>not</i> readable";
        ExportPage page;
        page.show();
        page.showSummary(s);
        auto *list = page.findChild<QPlainTextEdit *>("failureList");
        QVERIFY(list && list->isVisible() && list->isReadOnly());
        const QStringList lines = list->toPlainText().split('\n', Qt::SkipEmptyParts);
        QCOMPARE(lines.size(), 50);
        QCOMPARE(lines.at(0), QString("docs/file 0.txt: the file could not be read"));
        QCOMPARE(lines.at(1), QString("<b>bold</b> & <img src=x>.txt: <i>not</i> readable"));
        QCOMPARE(label(page, "failedHead")->text(), QString("120 files could not be exported. The first 50 are listed."));
        QCOMPARE(label(page, "retryNote")->text(), QString("Run Export again into the same folder to retry these."));
        QVERIFY(label(page, "retryNote")->isVisible());
        QCOMPARE(label(page, "finishHeadline")->text(), QString("Export finished, but some files could not be exported."));
        // nothing on the page is read as markup
        for (QLabel *l : page.findChildren<QLabel *>()) QVERIFY2(l->textFormat() == Qt::PlainText, qPrintable(l->objectName()));
        // one failure, fewer than the limit
        page.showSummary(many(1, 1));
        QCOMPARE(label(page, "failedHead")->text(), QString("1 file could not be exported."));
    }

    void anExportThatCouldNotGoOnSaysWhy()
    {
        jd::ExportResult r;
        r.status = jd::Status::error(jd::Status::LocalIo, "the destination disk does not have room");
        r.refused = "the destination disk does not have room";
        r.written = 4;
        const ExportSummary s = ExportModel::summaryOf(r);
        QCOMPARE(s.stopReason, QString("The destination disk does not have room."));
        ExportPage page;
        page.show();
        page.showSummary(s);
        QCOMPARE(label(page, "finishHeadline")->text(), QString("Export could not finish."));
        QVERIFY(label(page, "stopReason")->isVisible());
        QCOMPARE(label(page, "stopReason")->text(), QString("The destination disk does not have room."));
    }

    void theStatusSaysExportingWhileOneRunsAndNotAfter()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 8);
        ExportModel m(a.runner(), slowOptions(60));
        m.setBridge(a.bridge.get());
        QSignalSpy done(&m, &ExportModel::finished);
        QVERIFY(m.start(out()).ok);
        QTRY_COMPARE_WITH_TIMEOUT(a.controller.status().sentence(), QString("Exporting…"), kWait);
        QVERIFY(a.controller.status().state == jd::SyncStatus::State::Syncing);
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(a.controller.status().sentence() != QString("Exporting…"), kWait);
        QVERIFY(a.controller.status().sentence() != QString("Restoring…"));
    }

    void aSyncThatWasPausedStaysPausedAfterAnExport()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 4);
        a.controller.pause(jd::SyncController::PauseChoice::UntilResumed);
        QTRY_VERIFY_WITH_TIMEOUT(a.controller.status().state == jd::SyncStatus::State::Paused, kWait);
        ExportModel m(a.runner());
        m.setBridge(a.bridge.get());
        QSignalSpy done(&m, &ExportModel::finished);
        const QString dest = out();
        QVERIFY(m.start(dest).ok);
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QCOMPARE(filesUnder(dest).size(), 4);
        QTest::qWait(300);
        QVERIFY(a.controller.status().state == jd::SyncStatus::State::Paused);
        QCOMPARE(a.controller.status().sentence(), QString("Paused"));
        // and a cancelled export leaves it paused as well
        ExportModel slow(a.runner(), slowOptions(80));
        QSignalSpy stopped(&slow, &ExportModel::finished);
        QVERIFY(slow.start(out("again")).ok);
        slow.cancel();
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QTest::qWait(300);
        QVERIFY(a.controller.status().state == jd::SyncStatus::State::Paused);
    }

    void aRestoreAndAnExportRefuseToOverlap()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        fill(a, b, 3);
        put(a, b, "gone1.txt", randomBytes(100, 7));
        put(a, b, "gone2.txt", randomBytes(100, 8));
        gone(a, b, "gone1.txt");
        gone(a, b, "gone2.txt");
        HistoryModel h(a.runner(), opts(10));
        ExportModel m(a.runner(), slowOptions(100));
        m.setHistory(&h);
        h.openDeleted();
        QTRY_VERIFY_WITH_TIMEOUT(!h.deletedLoading() && h.deleted().size() == 2, kWait);
        // a restore is running: the export says so
        a.getDelay->store(300);
        QSignalSpy restored(&h, &HistoryModel::restoreFinished);
        QVERIFY(h.restoreDeleted(0).ok);
        QTRY_COMPARE_WITH_TIMEOUT(a.controller.status().sentence(), QString("Restoring…"), kWait);   // (a restore still says so)
        const jd::Started refused = m.start(out());
        QVERIFY(!refused.ok);
        QCOMPARE(refused.reason, QString("A restore is running right now. Wait for it to finish, then start the export."));
        QTRY_COMPARE_WITH_TIMEOUT(restored.count(), 1, kWait);
        a.getDelay->store(0);
        // an export is running: the restore says so
        QSignalSpy done(&m, &ExportModel::finished);
        QVERIFY(m.start(out()).ok);
        QVERIFY(m.running());
        const jd::Started late = h.restoreDeleted(0);
        QVERIFY(!late.ok);
        QCOMPARE(late.reason, QString("An export is running right now. Wait for it to finish, then restore."));
        // a second export is refused too
        const jd::Started second = m.start(out("second"));
        QVERIFY(!second.ok);
        QCOMPARE(second.reason, QString("Another export is still running. Wait for it to finish, or stop it first."));
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(!m.running(), kWait);
        QVERIFY(h.restoreDeleted(0).ok);
    }

    void thePageIsInTheMainWindowInPlaceOfThePlaceholder()
    {
        jd::SyncController c;
        c.setFolder("/home/alex/JeffDrive");
        jd::MainWindow w(&c, true);
        w.showPage("export");
        QVERIFY(w.findChild<ExportPage *>());
    }
};

JD_TEST(ExportPageTests);
#include "exportpage_test.moc"
