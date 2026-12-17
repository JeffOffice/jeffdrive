#include "testmain.h"

#include "appsettings.h"
#include "drivestab.h"
#include "historyrig.h"
#include "retentionmodel.h"
#include "secretstore.h"
#include "settingspage.h"

#include <QComboBox>
#include <QDirIterator>
#include <QFile>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using namespace histrig;
using jd::CleanupView;
using jd::RetentionModel;
using jd::RetentionView;

// "Keep old versions and deleted files for", asked and saved through a real runner on a drive in a folder.
class RetentionModelTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    int m_n = 0;
    QString bucket()
    {
        const QString b = m_dir.filePath(QString("bucket%1").arg(++m_n));
        QDir().mkpath(b);
        return b;
    }
    // The next answer of the model (from the window's thread, queued).
    static RetentionView next(QSignalSpy &spy)
    {
        if (spy.isEmpty() && !spy.wait(jdtest::kWait)) return {};
        return qvariant_cast<RetentionView>(spy.takeFirst().at(0));
    }

private Q_SLOTS:
    void aDriveWithNoPolicyKeepsEverythingAndALaterShorterChoiceWaitsSevenDays()
    {
        Comp a(m_dir.filePath("r1"), "Desk", bucket());
        RetentionModel m(a.runner());
        QSignalSpy changed(&m, &RetentionModel::changed);
        m.refresh();
        RetentionView v = next(changed);
        QVERIFY(v.known);
        QCOMPARE(v.chosenDays, jd::kForeverDays);
        QVERIFY(!v.pending && !v.canUndo);
        m.choose(30, jd::kForeverDays);
        v = next(changed);
        QVERIFY(v.known);
        QCOMPARE(v.chosenDays, quint64(30));
        QCOMPARE(v.effectiveDays, jd::kForeverDays);   // (still kept: the 7 days)
        QVERIFY(v.pending && v.canUndo);
        const qint64 days = QDateTime::currentDateTime().daysTo(v.takesEffect);
        QVERIFY2(days == 6 || days == 7, qPrintable(QString::number(days)));
        m.undo(v.newestDevice, v.newestNumber);
        v = next(changed);
        QCOMPARE(v.chosenDays, jd::kForeverDays);
        QVERIFY(!v.pending && !v.canUndo);
        m.choose(365, jd::kForeverDays);   // (from Forever, shorter again)
        v = next(changed);
        QVERIFY(v.pending && v.chosenDays == 365);
    }
    void aRaisedChoiceTakesEffectAtOnce()
    {
        Comp a(m_dir.filePath("r2"), "Desk", bucket());
        RetentionModel m(a.runner());
        QSignalSpy changed(&m, &RetentionModel::changed);
        m.choose(7, jd::kForeverDays);
        RetentionView v = next(changed);
        QVERIFY(v.pending);
        m.choose(30, 7);   // (longer than the 7 days chosen, shorter than what is in force: the effective setting stays Forever until the 7 days pass)
        v = next(changed);
        QCOMPARE(v.chosenDays, quint64(30));
        QVERIFY(v.pending);
        m.choose(jd::kForeverDays, 30);
        v = next(changed);
        QCOMPARE(v.chosenDays, jd::kForeverDays);
        QVERIFY(!v.pending);
    }
    // What cleanup would free is read when asked; a computer whose records cannot be read pauses it, and "gone for good" lets it go on.
    void checkingWhatCouldBeFreedReadsTheDriveAndAPausedDriveCanBeUnpausedByRetiringTheComputer()
    {
        const QString b = bucket();
        Comp a(m_dir.filePath("r6"), "Desk", b);
        RetentionModel m(a.runner());
        QSignalSpy cleanup(&m, &RetentionModel::cleanupChanged);
        m.checkCleanup();
        QVERIFY(cleanup.wait(jdtest::kWait));
        CleanupView v = qvariant_cast<CleanupView>(cleanup.takeFirst().at(0));
        QVERIFY(v.known);
        QVERIFY(v.figuresKnown);
        QCOMPARE(v.freeableBytes, quint64(0));
        QCOMPARE(v.heldBytes, quint64(0));
        QVERIFY(!v.paused);
        // Another computer's first batch is cut short: the drive is paused, and the answer names that computer.
        const QString dir = b + "/journal/" + QString(32, QLatin1Char('a'));
        QDir().mkpath(dir);
        QFile f(dir + "/000000000001");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(40, 'x'));
        f.close();
        m.checkCleanup();
        QVERIFY(cleanup.wait(jdtest::kWait));
        v = qvariant_cast<CleanupView>(cleanup.takeFirst().at(0));
        QVERIFY(v.known);
        QVERIFY(v.refused && v.paused);
        QVERIFY(!v.figuresKnown);
        QCOMPARE(v.device.size(), 16);
        QCOMPARE(int(static_cast<unsigned char>(v.device[0])), 0xaa);
        // Retire it (the bucket gains retired/<id> and nothing else changes): the answer is no longer paused.
        const std::map<QString, QByteArray> before = [&] {
            std::map<QString, QByteArray> all;
            QDirIterator it(b, QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) { it.next(); QFile g(it.filePath()); g.open(QIODevice::ReadOnly); all[it.filePath()] = g.readAll(); }
            return all;
        }();
        m.retireComputer(v.device);
        QVERIFY(cleanup.wait(jdtest::kWait));
        v = qvariant_cast<CleanupView>(cleanup.takeFirst().at(0));
        QVERIFY(v.known);
        QVERIFY(!v.paused);
        QVERIFY(v.figuresKnown);
        int added = 0;
        QDirIterator it(b, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            if (before.count(it.filePath()) == 0) {
                ++added;
                QVERIFY2(it.filePath().contains("/retired/") || it.filePath().contains("/stamp/"), qPrintable(it.filePath()));
            } else {
                QFile g(it.filePath());
                QVERIFY(g.open(QIODevice::ReadOnly));
                QCOMPARE(g.readAll(), before.at(it.filePath()));   // (nothing that was there is changed or removed)
            }
        }
        QVERIFY(added >= 1);
        QCOMPARE(before.size() <= 100, true);
    }
    void noRunnerOrAStoppedOneSaysSo()
    {
        RetentionModel none(nullptr);
        QSignalSpy failed(&none, &RetentionModel::failed);
        none.refresh();
        QCOMPARE(failed.count(), 1);
        Comp a(m_dir.filePath("r3"), "Desk", bucket());
        RetentionModel m(a.runner());
        QSignalSpy bad(&m, &RetentionModel::failed);
        QSignalSpy changed(&m, &RetentionModel::changed);
        a.runner()->stop();
        m.choose(7, jd::kForeverDays);
        QVERIFY(bad.wait(jdtest::kWait));
        QCOMPARE(changed.count(), 0);
    }
    // The Settings page between the Drives tab and the model: what the drive says is shown, a shorter choice is asked about and saved, Undo writes the old one.
    void theSettingsPageShowsSavesAndUndoesTheChoiceThroughTheModel()
    {
        Comp a(m_dir.filePath("r5"), "Desk", bucket());
        RetentionModel m(a.runner());
        QSettings store(m_dir.filePath("page.ini"), QSettings::IniFormat);
        jd::AppSettings settings(&store, std::make_shared<jd::MemorySecretStore>());
        jd::SettingsPage page(&settings, nullptr);
        jd::DriveConfig drive;
        drive.folder = a.folder;
        drive.endpoint = "https://s3.garage.example:3900";
        drive.bucket = "b";
        drive.computerName = "Desk";
        page.setDriveSource([drive] { return std::optional<jd::DriveConfig>(drive); });
        page.setRetentionModel(&m);
        page.resize(760, 560);
        page.show();
        page.showTab("drives");
        auto *combo = page.findChild<QComboBox *>("retentionCombo");
        QVERIFY(combo);
        QTRY_VERIFY_WITH_TIMEOUT(combo->isEnabled(), jdtest::kWait);
        QCOMPARE(combo->currentText(), QString("Forever"));   // (a drive with no policy)
        combo->setCurrentIndex(combo->findText("30 days"));
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = page.findChild<QMessageBox *>("retentionQuestion")) != nullptr, jdtest::kWait);
        box->findChild<QPushButton *>("retentionChange")->click();
        auto *note = page.findChild<QLabel *>("retentionNote");
        QTRY_VERIFY_WITH_TIMEOUT(note->isVisibleTo(&page), jdtest::kWait);
        QVERIFY(note->text().startsWith("Takes effect on "));
        QCOMPARE(combo->currentText(), QString("30 days"));
        auto *undo = page.findChild<QPushButton *>("retentionUndo");
        QVERIFY(undo->isVisibleTo(&page));
        undo->click();
        QTRY_VERIFY_WITH_TIMEOUT(!note->isVisibleTo(&page), jdtest::kWait);
        QCOMPARE(combo->currentText(), QString("Forever"));
        // a longer choice is saved with no question (from Forever, none is longer: pick a shorter, wait for it, then raise it)
        combo->setCurrentIndex(combo->findText("1 year"));
        QTRY_VERIFY_WITH_TIMEOUT((box = page.findChild<QMessageBox *>("retentionQuestion")) != nullptr, jdtest::kWait);
        box->findChild<QPushButton *>("retentionChange")->click();
        QTRY_VERIFY_WITH_TIMEOUT(note->isVisibleTo(&page), jdtest::kWait);
        combo->setCurrentIndex(combo->findText("Forever"));
        QVERIFY(!page.findChild<QMessageBox *>("retentionQuestion"));
        QTRY_VERIFY_WITH_TIMEOUT(!note->isVisibleTo(&page), jdtest::kWait);
        QCOMPARE(combo->currentText(), QString("Forever"));
    }
    // S3: a choice is made against what the person SAW. When the drive's setting is another one by then, nothing is written and the
    // view is refreshed with the reason; a shorter choice cannot slip past its question that way.
    void aChoiceMadeOnAStaleViewIsRefusedAndTheViewRefreshed()
    {
        Comp a(m_dir.filePath("r6"), "Desk", bucket());
        RetentionModel m(a.runner());
        QSignalSpy changed(&m, &RetentionModel::changed);
        QSignalSpy failed(&m, &RetentionModel::failed);
        m.choose(365, jd::kForeverDays);   // another computer's choice (the window of this one still shows Forever)
        RetentionView v = next(changed);
        QCOMPARE(v.chosenDays, quint64(365));
        m.choose(30, jd::kForeverDays);    // chosen while the window showed Forever
        QVERIFY(failed.wait(jdtest::kWait));
        QCOMPARE(failed.takeFirst().at(0).toString(), QString("The setting was changed on another computer."));
        v = next(changed);
        QCOMPARE(v.chosenDays, quint64(365));   // nothing was written (a 30 would have been a shorter choice: the question was skipped)
    }
    // M3: an Undo names the newest setting its window saw. When another setting is the newest, it is refused; asked twice it is done
    // once, and the second asking is not an error.
    void anUndoOfAStaleViewIsRefusedAndASecondUndoIsNotAnError()
    {
        Comp a(m_dir.filePath("r7"), "Desk", bucket());
        RetentionModel m(a.runner());
        QSignalSpy changed(&m, &RetentionModel::changed);
        QSignalSpy failed(&m, &RetentionModel::failed);
        m.choose(30, jd::kForeverDays);
        RetentionView first = next(changed);
        QVERIFY(first.canUndo);
        m.choose(7, 30);   // a later change (the window of the Undo still has `first`)
        RetentionView second = next(changed);
        QVERIFY(second.canUndo);
        m.undo(first.newestDevice, first.newestNumber);
        QVERIFY(failed.wait(jdtest::kWait));
        QCOMPARE(failed.takeFirst().at(0).toString(), QString("The setting was changed on another computer."));
        RetentionView v = next(changed);
        QCOMPARE(v.chosenDays, quint64(7));   // nothing was undone
        // a double click on the Undo of the current view: once
        m.undo(v.newestDevice, v.newestNumber);
        m.undo(v.newestDevice, v.newestNumber);
        v = next(changed);
        QCOMPARE(v.chosenDays, jd::kForeverDays);
        QVERIFY(!v.canUndo);
        QTest::qWait(100);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(changed.count(), 0);   // (the second one was dropped)
        // and one that finds nothing waiting is a refresh, not "could not be undone"
        m.undo(v.newestDevice, v.newestNumber);
        v = next(changed);
        QCOMPARE(v.chosenDays, jd::kForeverDays);
        QCOMPARE(failed.count(), 0);
    }
    void destroyingTheModelWithARequestUnderWayIsSafe()
    {
        Comp a(m_dir.filePath("r4"), "Desk", bucket());
        {
            RetentionModel m(a.runner());
            m.choose(7, jd::kForeverDays);
            m.undo(QByteArray(), 0);
        }
        QCoreApplication::processEvents();
    }
};

JD_TEST(RetentionModelTests);
#include "retentionmodel_test.moc"
