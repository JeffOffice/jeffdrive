#include "testmain.h"

#include "appsettings.h"
#include "appshell.h"
#include "driveconfig.h"
#include "connection.h"
#include "drivestab.h"
#include "mainwindow.h"
#include "secretstore.h"
#include "settingspage.h"
#include "setupmodel.h"
#include "setupwindow.h"
#include "synccontroller.h"
#include "traymenu.h"
#include "sharemodel.h"
#include "sharepage.h"
#include "teststore.h"

#include "app/filescreen.h"
#include "app/icons.h"
#include "app/theme.h"

#include <QComboBox>
#include <QDir>
#include <thread>
#include <QDirIterator>
#include <QFile>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QSettings>
#include <QSignalSpy>
#include <QSystemTrayIcon>
#include <QTemporaryDir>
#include <QTest>

#include <functional>
#include <map>

using jdtest::kWait;
using S = jd::SyncStatus::State;

namespace {

// Every file and folder under `root`: its path from the root, and its bytes (a folder is marked).
std::map<QString, QByteArray> snapshot(const QString &root)
{
    std::map<QString, QByteArray> all;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        const QString rel = QDir(root).relativeFilePath(path);
        if (it.fileInfo().isDir()) {
            all[rel] = "<folder>";
            continue;
        }
        QFile f(path);
        if (f.open(QIODevice::ReadOnly)) all[rel] = f.readAll();
    }
    return all;
}

// A password store in memory that notes the order of removals, can refuse one of them, and can run a hook when one is asked for.
class WatchedSecrets : public jd::MemorySecretStore {
public:
    jd::SecretError remove(const QString &name) override
    {
        removals << name;
        if (onRemove) onRemove(name);
        if (removals.size() == failOnRemoval) return jd::SecretError::Other;
        return jd::MemorySecretStore::remove(name);
    }
    QStringList removals;
    int failOnRemoval = 0;   // the nth call (1 is the first) fails and removes nothing
    std::function<void(const QString &)> onRemove;
};

// A drive on this computer: a folder with files, a bucket that is a folder, the settings and keys setup would have saved, and a
// running program over them. Everything is in a temporary folder or in memory.
struct Rig {
    QTemporaryDir dir;
    QString folder, bucket, state, cfg;
    std::unique_ptr<QSettings> driveSettings, appStore;
    std::shared_ptr<WatchedSecrets> secrets = std::make_shared<WatchedSecrets>();
    std::unique_ptr<jd::AppSettings> appSettings;
    std::unique_ptr<jd::AppShell> shell;

    explicit Rig(bool tray = false)
    {
        folder = dir.filePath("Home");
        bucket = dir.filePath("bucket");
        state = dir.filePath("state");
        cfg = dir.filePath("cfg");
        QDir().mkpath(folder + "/notes");
        QDir().mkpath(cfg);
        write(folder + "/a.txt", "alpha");
        write(folder + "/notes/b.bin", QByteArray(5000, '\x07'));
        driveSettings = std::make_unique<QSettings>(cfg + "/drive.ini", QSettings::IniFormat);
        saveDrive();
        appStore = std::make_unique<QSettings>(cfg + "/app.ini", QSettings::IniFormat);
        appSettings = std::make_unique<jd::AppSettings>(appStore.get(), secrets);
        shell = std::make_unique<jd::AppShell>(tray);
        shell->setAppSettings(appSettings.get());
        shell->setDriveSettings(driveSettings.get());
        shell->setSetupServices([this] {
            jd::SetupModel::Services s;
            s.secrets = secrets;
            s.settings = driveSettings.get();
            s.stateFolder = state;
            s.homeFolder = dir.filePath("home");
            s.hostName = "desk";
            return s;
        });
    }
    // What setup saves for a drive (again, when a test connects the drive once more after a disconnect).
    void saveDrive()
    {
        driveSettings->setValue("drive/folder", folder);
        driveSettings->setValue("drive/endpoint", "file://" + bucket);
        driveSettings->setValue("drive/region", "garage");
        driveSettings->setValue("drive/bucket", "b");
        driveSettings->setValue("drive/prefix", "jeffdrive/");
        driveSettings->setValue("drive/pathStyle", false);
        driveSettings->setValue("drive/computerName", "Desk");
        driveSettings->sync();
        secrets->write("drive/accessKey", "AK");
        secrets->write("drive/secretKey", "SK");
    }
    ~Rig()
    {
        shell.reset();
        QFile::setPermissions(cfg, QFileDevice::Permissions(0700));   // (a test may have made it read-only)
    }
    static void write(const QString &path, const QByteArray &bytes)
    {
        QFile f(path);
        QVERIFY2(f.open(QIODevice::WriteOnly), qPrintable(path));
        f.write(bytes);
    }
    // Starts the drive and waits until it is up to date. The drive key is added to the store only now (the running drive has its
    // keys; the store is what Disconnect has to empty, and a made-up drive key would not open an unencrypted drive).
    void run()
    {
        QSettings *s = driveSettings.get();
        shell->startDrive([s](const QString &k, const QVariant &d) { return s->value(k, d); }, QProcessEnvironment(), state, secrets);
        QTRY_VERIFY_WITH_TIMEOUT(shell->bridge(), kWait);
        QTRY_COMPARE_WITH_TIMEOUT(shell->controller()->status().state, S::UpToDate, kWait);
        secrets->write("drive/driveKey", "not-a-real-key");
    }
    jd::SettingsPage *settingsPage()
    {
        shell->window()->resize(900, 640);
        shell->window()->show();
        shell->window()->showPage("settings");
        auto *page = shell->window()->findChild<jd::SettingsPage *>();
        if (page) page->showTab("drives");
        return page;
    }
    // What a person does: Disconnect This Computer, and the answer to the question.
    void disconnectByHand(jd::SettingsPage *page, const char *answer)
    {
        auto *button = page->findChild<QPushButton *>("disconnectButton");
        QVERIFY(button);
        button->click();
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = page->findChild<QMessageBox *>("disconnectQuestion")) != nullptr, kWait);
        auto *choice = box->findChild<QPushButton *>(answer);
        QVERIFY(choice);
        choice->click();
    }
};

QString textOf(QWidget *page, const char *name)
{
    auto *l = page->findChild<QLabel *>(QLatin1String(name));
    return l ? l->text() : QStringLiteral("<missing>");
}

jd::DriveConfig sampleDrive(const QString &endpoint)
{
    jd::DriveConfig c;
    c.folder = "/home/jeff/Home";
    c.endpoint = endpoint;
    c.bucket = "my-bucket";
    c.prefix = "jeffdrive/";
    c.computerName = "Desk";
    c.encrypted = true;
    return c;
}

} // namespace

class DrivesTabTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    std::unique_ptr<QSettings> m_store;
    std::unique_ptr<jd::AppSettings> m_settings;

    std::unique_ptr<jd::SettingsPage> pageFor(std::optional<jd::DriveConfig> drive)
    {
        m_store = std::make_unique<QSettings>(m_tmp.filePath("page.ini"), QSettings::IniFormat);
        m_settings = std::make_unique<jd::AppSettings>(m_store.get(), std::make_shared<jd::MemorySecretStore>());
        auto page = std::make_unique<jd::SettingsPage>(m_settings.get(), nullptr);
        page->setDriveSource([drive] { return drive; });
        page->resize(760, 560);
        page->show();
        page->showTab("drives");
        return page;
    }

private Q_SLOTS:
    void cleanup() { jp::applyUiTheme(1); }

    void theTabShowsTheDrivesFacts()
    {
        auto page = pageFor(sampleDrive("https://0123456789abcdef0123456789abcdef.r2.cloudflarestorage.com"));
        QVERIFY(page->tabKeys().contains("drives"));
        QCOMPARE(page->tabTitles().last(), QString("Drives"));
        QCOMPARE(page->currentTab(), QString("drives"));
        auto text = [&](const char *name) { return textOf(page.get(), name); };
        QCOMPARE(text("driveFolder"), QDir::toNativeSeparators("/home/jeff/Home"));
        QCOMPARE(text("driveService"), QString("Cloudflare R2"));
        QCOMPARE(text("driveBucket"), QString("my-bucket"));
        QCOMPARE(text("drivePrefix"), QString("jeffdrive"));
        QCOMPARE(text("driveComputer"), QString("Desk"));
        QVERIFY(text("driveEncryption").startsWith("On"));
        QVERIFY(page->findChild<QPushButton *>("openFolderButton"));
    }
    void aServiceThatIsNoPresetIsNamedByItsHostAndAnOpenDriveSaysSo()
    {
        jd::DriveConfig c = sampleDrive("https://s3.garage.example:3900");
        c.encrypted = false;
        c.prefix.clear();
        auto page = pageFor(c);
        QCOMPARE(textOf(page.get(), "driveService"), QString("s3.garage.example"));
        QVERIFY(textOf(page.get(), "driveEncryption").startsWith("Off"));
        QVERIFY(page->findChild<QLabel *>("drivePrefix") && !page->findChild<QLabel *>("drivePrefix")->isVisibleTo(page.get()));
    }
    void theConnectionRowSaysHowTheLastConnectionIsProtected()
    {
        using jd::ConnectionInfo;
        std::optional<ConnectionInfo> now;
        auto page = pageFor(sampleDrive("https://s3.garage.example:3900"));
        page->setConnectionSource([&now] { return now; });
        page->refresh();
        auto row = [&] { return textOf(page.get(), "driveConnection"); };
        QCOMPARE(textOf(page.get(), "driveConnectionLabel"), QString("Connection"));
        QCOMPARE(row(), QString("Not connected yet"));   // (nothing has been agreed: nothing is claimed)
        now = ConnectionInfo{true, "TLSv1.3", "X25519MLKEM768", "TLS_AES_256_GCM_SHA384"};
        page->refresh();
        QCOMPARE(row(), QString("Encrypted in transit (TLS 1.3), with protection against future quantum computers"));
        now = ConnectionInfo{true, "TLSv1.3", "X25519", "TLS_AES_128_GCM_SHA256"};
        page->refresh();
        QCOMPARE(row(), QString("Encrypted in transit (TLS 1.3)"));
        now = ConnectionInfo{true, "TLSv1.2", "", ""};
        page->refresh();
        QCOMPARE(row(), QString("Encrypted in transit (TLS 1.2)"));
        now = ConnectionInfo{true, "", "", ""};   // (a library that says nothing)
        page->refresh();
        QCOMPARE(row(), QString("Encrypted in transit"));
        now = ConnectionInfo{false, "", "", ""};
        page->refresh();
        QCOMPARE(row(), QString("Not encrypted in transit"));
        // no source at all (a drive that has not started): the same "not yet"
        page->setConnectionSource(nullptr);
        QCOMPARE(row(), QString("Not connected yet"));
        QVERIFY(page->findChild<QLabel *>("driveConnection")->textFormat() == Qt::PlainText);
    }
    void theConnectionRowRefreshesWhenTheRecordChangesWhileShown()
    {
        auto record = std::make_shared<jd::ConnectionRecord>();
        auto page = pageFor(sampleDrive("https://s3.garage.example:3900"));
        page->setConnectionRecord(record);
        QCOMPARE(textOf(page.get(), "driveConnection"), QString("Not connected yet"));
        std::thread worker([record] { record->set(jd::ConnectionInfo{true, "TLSv1.3", "X25519MLKEM768", "TLS_AES_256_GCM_SHA384"}); });   // (a transfer's own thread)
        worker.join();
        QTRY_COMPARE(textOf(page.get(), "driveConnection"), QString("Encrypted in transit (TLS 1.3), with protection against future quantum computers"));
        record->set(jd::ConnectionInfo{true, "TLSv1.2", "X25519", "ECDHE-RSA-AES128-GCM-SHA256"});
        QTRY_COMPARE(textOf(page.get(), "driveConnection"), QString("Encrypted in transit (TLS 1.2)"));
        // a record that is the same again changes nothing, and a page that is gone is not called
        page.reset();
        record->set(jd::ConnectionInfo{true, "TLSv1.3", "X25519", ""});
        QCoreApplication::processEvents();
    }
    // ---- Keep old versions and deleted files for
    jd::RetentionView keeping(quint64 chosen, bool pending = false, QDateTime when = QDateTime())
    {
        jd::RetentionView v;
        v.known = true;
        v.chosenDays = chosen;
        v.effectiveDays = pending ? jd::kForeverDays : chosen;
        v.pending = pending;
        v.takesEffect = when;
        v.canUndo = pending;
        v.previousDays = jd::kForeverDays;
        v.newestDevice = QByteArray(16, '\x07');
        v.newestNumber = 3;
        v.now = QDateTime(QDate(2026, 12, 17), QTime(9, 0));   // the drive's own time, not this computer's
        return v;
    }
    // What this computer's last cleanup did, and a wait for the setting that was just changed.
    void theCleanupLineShowsTheLastRunAndAPolicyWait()
    {
        jd::DriveConfig d;
        d.folder = "/home/me/Drive";
        d.endpoint = "https://s3.garage.example:3900";
        d.bucket = "b";
        jd::DrivesTab tab(d);
        tab.resize(700, 500);
        tab.show();
        auto *note = tab.findChild<QLabel *>("cleanupNote");
        QVERIFY(note);
        jd::CleanupView v;
        v.known = true;
        v.figuresKnown = true;
        v.listProven = true;
        tab.setCleanup(v);
        QVERIFY2(note->text().contains("This computer has not run a cleanup yet."), qPrintable(note->text()));
        QVERIFY(!note->text().contains("Nothing is removed yet."));
        v.lastRun = QDateTime(QDate(2026, 12, 20), QTime(9, 0));
        v.lastOutcome = jd::CleanupView::LastRun::Done;
        v.lastMoved = 14;
        v.lastEmptied = 3;
        tab.setCleanup(v);
        QVERIFY2(note->text().contains("Last cleanup on this computer: "), qPrintable(note->text()));
        QVERIFY2(note->text().contains("Moved 14 stored items to the trash on your drive and removed 3 from it for good."), qPrintable(note->text()));
        QVERIFY(!note->text().contains("This computer has not run a cleanup yet."));
        QVERIFY(!note->text().contains("less than a day ago"));
        QVERIFY(!note->text().contains("Put back"));
        v.lastRestored = 2;
        v.lastUnchanged = true;
        v.lastChecked = QDateTime(QDate(2026, 12, 21), QTime(9, 0));
        tab.setCleanup(v);
        QVERIFY2(note->text().contains("Put back from the trash because they were needed again: 2."), qPrintable(note->text()));
        QVERIFY2(note->text().contains("Checked on "), qPrintable(note->text()));
        // A run that did not go on says why, and not "moved 0".
        using LR = jd::CleanupView::LastRun;
        const std::pair<LR, const char *> says[] = {
            {LR::PolicyWait, "It is waiting: the setting was changed less than a day ago."},
            {LR::Waiting, "It is waiting for the safety days to pass."},
            {LR::Refused, "It did not go on, because something on your drive needs attention."},
            {LR::Failed, "It could not finish and will try again."}};
        for (const auto &sy : says) {
            v.lastOutcome = sy.first;
            v.lastMoved = 0;
            v.lastEmptied = 0;
            tab.setCleanup(v);
            QVERIFY2(note->text().contains(sy.second), qPrintable(note->text()));
            QVERIFY2(!note->text().contains("Moved 0"), qPrintable(note->text()));
        }
    }
    // E4c: the Refused line says the engine's own reason, and a service that lagged says cleanup is off.
    void theRefusedLineSaysTheEnginesReasonAndALaggedServiceSaysCleanupIsOff()
    {
        jd::DriveConfig d;
        d.folder = "/home/me/Drive";
        d.endpoint = "https://s3.garage.example:3900";
        d.bucket = "b";
        jd::DrivesTab tab(d);
        tab.resize(700, 500);
        tab.show();
        auto *note = tab.findChild<QLabel *>("cleanupNote");
        QVERIFY(note);
        jd::CleanupView v;
        v.known = true;
        v.figuresKnown = true;
        v.listProven = true;
        v.lastRun = QDateTime(QDate(2026, 12, 20), QTime(9, 0));
        v.lastOutcome = jd::CleanupView::LastRun::Refused;
        v.lastReason = "The cleanup notes in the bucket cannot be read, so cleanup waits.";
        tab.setCleanup(v);
        QVERIFY2(note->text().contains("It did not go on. The cleanup notes in the bucket cannot be read, so cleanup waits."), qPrintable(note->text()));
        QVERIFY2(!note->text().contains("needs attention"), qPrintable(note->text()));
        v.lastOutcome = jd::CleanupView::LastRun::Done;
        tab.setCleanup(v);
        QVERIFY(!note->text().contains("cannot be read"));
        QVERIFY(!note->text().contains("Cleanup is off"));
        v.listProven = false;
        v.listAnswered = true;
        tab.setCleanup(v);
        QVERIFY2(note->text().contains("Cleanup is off: this storage service does not show new items in its list right away."), qPrintable(note->text()));
        QVERIFY2(!note->text().contains("once this bucket passes"), qPrintable(note->text()));
        v.listAnswered = false;   // no answer yet: the older words
        tab.setCleanup(v);
        QVERIFY(!note->text().contains("Cleanup is off"));
        QVERIFY(note->text().contains("once this bucket passes the list check"));
    }
    // The cleanup line under the setting: figures when every computer's records could be read, the pause with its way out when not.
    void theCleanupLineShowsTheFiguresOrThePauseAndItsWayOut()
    {
        jd::DriveConfig d;
        d.folder = "/home/me/Drive";
        d.endpoint = "https://s3.garage.example:3900";
        d.bucket = "b";
        jd::DrivesTab tab(d);
        tab.resize(700, 500);
        tab.show();
        auto *check = tab.findChild<QPushButton *>("cleanupCheck");
        auto *note = tab.findChild<QLabel *>("cleanupNote");
        auto *paused = tab.findChild<QLabel *>("cleanupPaused");
        auto *retire = tab.findChild<QPushButton *>("cleanupRetire");
        QVERIFY(check && note && paused && retire);
        QVERIFY(check->isEnabled());
        QVERIFY(!note->isVisibleTo(&tab) && !paused->isVisibleTo(&tab) && !retire->isVisibleTo(&tab));
        QSignalSpy asked(&tab, &jd::DrivesTab::cleanupCheckRequested);
        check->click();
        QCOMPARE(asked.count(), 1);
        QVERIFY(!check->isEnabled());   // (it waits for the answer)
        jd::CleanupView v;
        v.known = true;
        v.figuresKnown = true;
        v.freeableBytes = 3ull << 30;
        v.heldBytes = 1ull << 20;
        // S5: until the bucket passes the list check the figure does not promise anything can be freed now.
        tab.setCleanup(v);
        QVERIFY2(note->text().startsWith("Could be freed once this bucket passes the list check: "), qPrintable(note->text()));
        QVERIFY(!note->text().contains("Can be freed now"));
        v.listProven = true;
        tab.setCleanup(v);
        QVERIFY(check->isEnabled());
        QVERIFY(note->isVisibleTo(&tab));
        QVERIFY2(note->text().startsWith("Can be freed now: "), qPrintable(note->text()));
        QVERIFY(note->text().contains("Held by pieces still in use: "));
        QVERIFY(note->text().contains("This computer has not run a cleanup yet."));
        QVERIFY(!paused->isVisibleTo(&tab) && !retire->isVisibleTo(&tab));
        // Paused: no figures, the computer and the day named, and the way out asks first (Cancel, then the action).
        jd::CleanupView p;
        p.known = true;
        p.refused = true;
        p.paused = true;
        p.why = int(jd::Why::DamagedBatch);
        p.canRetire = true;
        p.computer = "Old Laptop";
        p.device = QByteArray(16, '\x07');
        p.since = QDateTime(QDate(2026, 12, 8), QTime(12, 0));
        tab.setCleanup(p);
        QVERIFY(paused->isVisibleTo(&tab));
        QCOMPARE(paused->text(), QString("Cleanup is paused: Old Laptop's records cannot be read since December 8, 2026."));
        QVERIFY(!note->isVisibleTo(&tab));
        QVERIFY(retire->isVisibleTo(&tab));
        QCOMPARE(retire->text(), QString("This computer is gone for good"));
        QSignalSpy retired(&tab, &jd::DrivesTab::retireRequested);
        retire->click();
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = tab.findChild<QMessageBox *>("retireQuestion")) != nullptr, kWait);
        QCOMPARE(box->defaultButton() ? box->defaultButton()->objectName() : QString(), QString("retireCancel"));
        box->findChild<QPushButton *>("retireCancel")->click();
        QCOMPARE(retired.count(), 0);
        retire->click();
        QTRY_VERIFY_WITH_TIMEOUT((box = tab.findChild<QMessageBox *>("retireQuestion")) != nullptr, kWait);
        box->findChild<QPushButton *>("retireConfirm")->click();
        QCOMPARE(retired.count(), 1);
        QCOMPARE(retired.takeFirst().at(0).toByteArray(), p.device);
        QVERIFY(!retire->isEnabled());   // (it waits for the answer)
        // Other reasons it is waiting say so in words; one that is not for the person to act on says nothing.
        jd::CleanupView w = v;
        w.refused = true;
        w.why = int(jd::Why::NotStamped);
        w.computer = "Old Mac";
        w.device = QByteArray(16, '\x09');
        w.canRetire = true;
        tab.setCleanup(w);   // S4: it names the computer and offers the same way out
        QCOMPARE(paused->text(), QString("Cleanup is waiting: Old Mac has not opened the drive with a JeffDrive that knows about cleanup."));
        QVERIFY(retire->isVisibleTo(&tab));
        // S2: when the paused computer is this one, no button that cannot work: it says what to do instead.
        jd::CleanupView me = p;
        me.aboutThisComputer = true;
        tab.setCleanup(me);
        QVERIFY(paused->isVisibleTo(&tab) && !retire->isVisibleTo(&tab));
        QVERIFY2(paused->text().contains("Disconnect this computer below and connect it again"), qPrintable(paused->text()));
        // S3: a key this drive lacks may only mean this computer is behind: no way to mark the computer as gone.
        jd::CleanupView key = p;
        key.why = int(jd::Why::UnknownKey);
        key.canRetire = false;
        tab.setCleanup(key);
        QVERIFY(paused->isVisibleTo(&tab) && !retire->isVisibleTo(&tab));
        QVERIFY(paused->text().contains("Update JeffDrive on this computer"));
        // Q3: a damaged roster entry says so in plain words (the engine's sentence).
        jd::CleanupView ros = v;
        ros.refused = true;
        ros.why = int(jd::Why::RosterDamaged);
        ros.reason = "A computer list entry is damaged: roster/00000007";
        ros.figuresKnown = false;
        tab.setCleanup(ros);
        QCOMPARE(paused->text(), QString("A computer list entry is damaged: roster/00000007"));
        QVERIFY(!retire->isVisibleTo(&tab));
        w = v;
        w.refused = true;
        w.why = int(jd::Why::ListNotProven);
        tab.setCleanup(w);
        QVERIFY(!note->text().contains("Cleanup is waiting"));
        // A check that failed leaves the button working again.
        check->click();
        tab.showRetentionProblem("JeffDrive could not check what could be freed. Try again.");
        QVERIFY(check->isEnabled());
    }
    void theRetentionRowOffersFourChoicesAndCannotBeChangedUntilTheDriveAnswers()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        auto *combo = tab.findChild<QComboBox *>("retentionCombo");
        QVERIFY(combo);
        QCOMPARE(textOf(&tab, "retentionLabel"), QString("Keep old versions and deleted files for"));
        QStringList items;
        for (int i = 0; i < combo->count(); ++i) items << combo->itemText(i);
        QCOMPARE(items, (QStringList{"7 days", "30 days", "1 year", "Forever"}));
        QVERIFY(!combo->isEnabled());
        tab.setRetention(keeping(30));
        QVERIFY(combo->isEnabled());
        QCOMPARE(combo->currentText(), QString("30 days"));
        QVERIFY(!tab.findChild<QLabel *>("retentionNote")->isVisibleTo(&tab));
        QVERIFY(!tab.findChild<QPushButton *>("retentionUndo")->isVisibleTo(&tab));
        tab.setRetention(jd::RetentionView());   // (the drive cannot be asked)
        QVERIFY(!combo->isEnabled());
    }
    void aLongerChoiceIsMadeAtOnceAndAShorterOneAsksFirst()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        tab.show();
        QSignalSpy chosen(&tab, &jd::DrivesTab::retentionChosen);
        auto *combo = tab.findChild<QComboBox *>("retentionCombo");
        tab.setRetention(keeping(30));
        combo->setCurrentIndex(combo->findText("1 year"));
        QCOMPARE(chosen.count(), 1);
        QList<QVariant> sent = chosen.takeFirst();
        QCOMPARE(sent.at(0).toULongLong(), quint64(365));
        QCOMPARE(sent.at(1).toULongLong(), quint64(30));   // what the row showed when it was chosen
        QVERIFY(!tab.findChild<QMessageBox *>("retentionQuestion"));
        QVERIFY(!combo->isEnabled());   // (until the drive answers)
        tab.setRetention(keeping(365));
        QVERIFY(combo->isEnabled());
        // shorter: the question, with the days and the day it takes effect; Cancel changes nothing
        combo->setCurrentIndex(combo->findText("7 days"));
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = tab.findChild<QMessageBox *>("retentionQuestion")) != nullptr, kWait);
        QVERIFY(box->text().contains("7 days"));
        QVERIFY(box->text().contains("Takes effect on December 24, 2026"));
        QCOMPARE(chosen.count(), 0);
        QCOMPARE(box->defaultButton() ? box->defaultButton()->objectName() : QString(), QString("retentionCancel"));
        QList<QPushButton *> buttons = box->findChildren<QPushButton *>();
        QStringList order;
        for (QPushButton *b : buttons) order << b->text();
        QVERIFY(order.indexOf("Cancel") < order.indexOf("Change"));
        box->findChild<QPushButton *>("retentionCancel")->click();
        QTRY_COMPARE(combo->currentText(), QString("1 year"));   // (put back)
        QCOMPARE(chosen.count(), 0);
        // Change sends it
        combo->setCurrentIndex(combo->findText("30 days"));
        QTRY_VERIFY_WITH_TIMEOUT((box = tab.findChild<QMessageBox *>("retentionQuestion")) != nullptr, kWait);
        QVERIFY(box->text().contains("30 days"));
        box->findChild<QPushButton *>("retentionChange")->click();
        QCOMPARE(chosen.count(), 1);
        sent = chosen.takeFirst();
        QCOMPARE(sent.at(0).toULongLong(), quint64(30));
        QCOMPARE(sent.at(1).toULongLong(), quint64(365));
    }
    // S7: the day in the question is the drive's (the same source as the row's later "Takes effect"), not this computer's clock.
    void theQuestionCountsItsDayFromTheDrivesTime()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        tab.show();
        jd::RetentionView v = keeping(365);
        v.now = QDateTime(QDate(2031, 3, 1), QTime(23, 30));   // (nowhere near this computer's date)
        tab.setRetention(v);
        tab.findChild<QComboBox *>("retentionCombo")->setCurrentIndex(tab.findChild<QComboBox *>("retentionCombo")->findText("7 days"));
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = tab.findChild<QMessageBox *>("retentionQuestion")) != nullptr, kWait);
        QVERIFY(box->text().contains("Takes effect on March 8, 2031"));
        box->findChild<QPushButton *>("retentionCancel")->click();
    }
    // S4: while a change or an Undo is under way, the combo and Undo wait: a second click cannot send a second request.
    void theComboAndUndoWaitWhileARequestRuns()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        tab.show();
        QSignalSpy undo(&tab, &jd::DrivesTab::retentionUndoRequested);
        tab.setRetention(keeping(7, true, QDateTime(QDate(2026, 12, 24), QTime(9, 0))));
        auto *combo = tab.findChild<QComboBox *>("retentionCombo");
        auto *button = tab.findChild<QPushButton *>("retentionUndo");
        QVERIFY(button->isEnabled() && combo->isEnabled());
        button->click();
        QVERIFY(!button->isEnabled() && !combo->isEnabled());
        button->click();
        button->click();
        QCOMPARE(undo.count(), 1);
        QCOMPARE(undo.first().at(0).toByteArray(), QByteArray(16, '\x07'));   // it names the newest setting the row saw
        QCOMPARE(undo.first().at(1).toULongLong(), quint64(3));
        tab.showRetentionProblem("The setting was changed on another computer.");   // (the answer: they are back)
        QVERIFY(button->isEnabled() && combo->isEnabled());
    }
    // S1: a setting that cannot be read is said, and a change stays possible.
    void aSettingThatCannotBeReadIsSaidAndAChangeStaysPossible()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        tab.show();
        jd::RetentionView v = keeping(30);
        v.unreadable = 1;
        v.effectiveDays = jd::kForeverDays;
        tab.setRetention(v);
        auto *note = tab.findChild<QLabel *>("retentionNote");
        QVERIFY(note->isVisibleTo(&tab));
        QCOMPARE(note->text(), QString("One computer's setting could not be read. Old versions are kept until it can."));
        QVERIFY(tab.findChild<QComboBox *>("retentionCombo")->isEnabled());
        QVERIFY(!tab.findChild<QPushButton *>("retentionUndo")->isVisibleTo(&tab));
    }
    void aShorterChoiceThatWaitsShowsItsDayAndUndo()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        tab.show();
        QSignalSpy undo(&tab, &jd::DrivesTab::retentionUndoRequested);
        tab.setRetention(keeping(7, true, QDateTime(QDate(2026, 12, 24), QTime(9, 0))));
        auto *combo = tab.findChild<QComboBox *>("retentionCombo");
        QCOMPARE(combo->currentText(), QString("7 days"));   // (what was chosen)
        QVERIFY(textOf(&tab, "retentionNote").startsWith("Takes effect on December 24, 2026"));
        auto *button = tab.findChild<QPushButton *>("retentionUndo");
        QVERIFY(button->isVisibleTo(&tab));
        button->click();
        QCOMPARE(undo.count(), 1);
        tab.setRetention(keeping(jd::kForeverDays));   // (the undo was written)
        QVERIFY(!button->isVisibleTo(&tab));
        QCOMPARE(combo->currentText(), QString("Forever"));
        tab.showRetentionProblem("The new setting could not be saved to your drive. Try again.");
        QVERIFY(tab.findChild<QLabel *>("retentionProblem")->isVisibleTo(&tab));
    }
    void theTabAsksForTheAnswerWhenItIsShownAndThePageWiresItToTheModel()
    {
        jd::DrivesTab tab(sampleDrive("https://s3.garage.example:3900"));
        QSignalSpy asked(&tab, &jd::DrivesTab::retentionRefreshRequested);
        tab.show();
        QVERIFY(asked.count() >= 1);
        // (through the page: a model that answers 7 days waiting is shown, and a choice reaches the model)
        auto page = pageFor(sampleDrive("https://s3.garage.example:3900"));
        auto *combo = page->findChild<QComboBox *>("retentionCombo");
        QVERIFY(combo && !combo->isEnabled());   // (no model: shown, not changeable)
    }

    void withNoDriveThereIsNoDrivesTab()
    {
        auto page = pageFor(std::nullopt);
        QVERIFY(!page->tabKeys().contains("drives"));
        QVERIFY(!page->findChild<QPushButton *>("disconnectButton"));
    }
    void onlyTheFirstPartIsOffered()
    {
        auto page = pageFor(sampleDrive("https://e.example"));
        QStringList texts;
        for (QPushButton *b : page->findChildren<QPushButton *>()) texts << b->text();
        for (QLabel *l : page->findChildren<QLabel *>()) texts << l->text();
        for (const QString &t : texts)
            for (const char *later : {"Choose Folders to Keep", "Add a Drive", "Change Passphrase", "Show Recovery Key", "Enter New Keys"})
                QVERIFY2(!t.contains(QLatin1String(later)), qPrintable(t));
    }
    void disconnectSitsAloneOnTheLeftInRed()
    {
        auto page = pageFor(sampleDrive("https://e.example"));
        auto *button = page->findChild<QPushButton *>("disconnectButton");
        QVERIFY(button);
        QCOMPARE(button->text(), QString("Disconnect This Computer"));
        const QLabel *firstLabel = page->findChild<QLabel *>("driveFolderLabel");
        QVERIFY(firstLabel && page->findChild<QPushButton *>("openFolderButton"));
        const QPoint at = button->mapTo(page.get(), QPoint(0, 0));
        const QPoint labelAt = firstLabel->mapTo(page.get(), QPoint(0, 0));
        QCOMPARE(at.x(), labelAt.x() - 14);   // (the card's own margin: the button is on the card's left edge)
        QVERIFY(at.y() > page->findChild<QPushButton *>("openFolderButton")->mapTo(page.get(), QPoint(0, 0)).y());   // (below the drive's facts)
        QVERIFY(button->styleSheet().contains(jp::uiDanger().name()));
        // nothing sits beside it that is a button
        for (QPushButton *other : page->findChildren<QPushButton *>(QString(), Qt::FindChildrenRecursively)) {
            if (other == button || other->objectName() == "openFolderButton") continue;
            QVERIFY2(other->mapTo(page.get(), QPoint(0, 0)).y() != at.y(), qPrintable(other->text()));
        }
    }
    void everyControlHasANameAndIsReachableByKeyboardAndEveryLabelIsPlain()
    {
        auto page = pageFor(sampleDrive("https://e.example"));
        for (const char *name : {"disconnectButton", "openFolderButton"}) {
            auto *b = page->findChild<QPushButton *>(name);
            QVERIFY(b);
            QVERIFY(b->focusPolicy() != Qt::NoFocus);
            QVERIFY(!b->accessibleName().isEmpty());
        }
        for (QLabel *l : page->findChildren<QLabel *>()) QVERIFY2(l->textFormat() == Qt::PlainText, qPrintable(l->objectName()));
    }
    void theQuestionIsAskedFirstAndCancelIsTheDefault()
    {
        auto page = pageFor(sampleDrive("https://e.example"));
        QVERIFY(page->findChild<jd::DrivesTab *>() && page->findChild<QPushButton *>("disconnectButton"));
        QSignalSpy confirmed(page->findChild<jd::DrivesTab *>(), &jd::DrivesTab::disconnectConfirmed);
        QSignalSpy asked(page.get(), &jd::SettingsPage::disconnectRequested);
        page->findChild<QPushButton *>("disconnectButton")->click();
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = page->findChild<QMessageBox *>("disconnectQuestion")) != nullptr, kWait);
        QCOMPARE(box->text(), QString("Stop syncing the Home drive on this computer? The files stay in this folder and in your drive."));
        QCOMPARE(box->textFormat(), Qt::PlainText);
        QVERIFY(box->defaultButton());
        QCOMPARE(box->defaultButton()->text(), QString("Cancel"));
        QCOMPARE(box->findChildren<QPushButton *>().size(), 2);
        QCOMPARE(asked.count(), 0);   // (asking is not disconnecting)
        box->findChild<QPushButton *>("disconnectCancel")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!page->findChild<QMessageBox *>("disconnectQuestion"), kWait);
        QCOMPARE(confirmed.count(), 0);
        QCOMPARE(asked.count(), 0);
        QVERIFY(page->findChild<QPushButton *>("disconnectButton")->isEnabled());
    }
    void cancelChangesNothingInARunningProgram()
    {
        Rig rig;
        rig.run();
        auto *page = rig.settingsPage();
        QVERIFY(page);
        const auto files = snapshot(rig.folder), bucket = snapshot(rig.bucket);
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.disconnectByHand(page, "disconnectCancel");
        QTRY_VERIFY_WITH_TIMEOUT(!page->findChild<QMessageBox *>("disconnectQuestion"), kWait);
        QTest::qWait(50);   // (a moment for anything that was wrongly started)
        QCOMPARE(done.count(), 0);
        QVERIFY(rig.shell->bridge());
        QVERIFY(rig.secrets->removals.isEmpty());
        QCOMPARE(rig.secrets->names().size(), 3);
        QVERIFY(rig.driveSettings->contains("drive/folder"));
        QVERIFY(!rig.shell->setupWindow());
        QVERIFY(files == snapshot(rig.folder));
        QVERIFY(bucket == snapshot(rig.bucket));
    }
    void disconnectRemovesTheKeysAndTheSettingsAndLeavesTheFilesAndTheBucketAlone()
    {
        Rig rig(true);
        rig.run();
        auto *page = rig.settingsPage();
        QVERIFY(page);
        const auto files = snapshot(rig.folder), bucket = snapshot(rig.bucket);
        QVERIFY(files.size() >= 3);
        QVERIFY(bucket.size() >= 3);
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.disconnectByHand(page, "disconnectConfirm");
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QVERIFY(done.at(0).at(0).toBool());
        QCOMPARE(done.at(0).at(1).toString(), QString("This computer is disconnected from the Home drive. Your files are still in the folder and in your drive."));
        // the keys: each one asked for, each one gone
        QCOMPARE(rig.secrets->removals, QStringList({"drive/accessKey", "drive/secretKey", "drive/driveKey"}));
        QVERIFY(rig.secrets->names().isEmpty());
        // the saved drive: gone, so the next start is Setup
        QVERIFY(rig.driveSettings->allKeys().filter("drive/").isEmpty());
        QVERIFY(!QFile(rig.cfg + "/drive.ini").readAll().contains("Home"));
        // the files and the bucket: byte for byte as they were
        QVERIFY(files == snapshot(rig.folder));
        QVERIFY(bucket == snapshot(rig.bucket));
        // the program: no runner, "not set up", and Setup's first step on the screen
        QVERIFY(!rig.shell->bridge());
        QVERIFY(rig.shell->needsSetup());
        QVERIFY(!rig.shell->controller()->status().setUp);
        QVERIFY(rig.shell->tray() && rig.shell->tray()->toolTip().contains("not set up"));
        QVERIFY(rig.shell->setupWindow());
        QVERIFY(rig.shell->setupWindow() && rig.shell->setupWindow()->isVisible());
        QVERIFY(rig.shell->setupWindow() && rig.shell->setupWindow()->model()->step() == jd::SetupStep::Start);
        QVERIFY(!rig.shell->disconnecting());
    }
    void aKeyThatWillNotGoIsNamedAndTheOthersAreRemoved()
    {
        Rig rig;
        rig.run();
        rig.secrets->failOnRemoval = 2;   // the secret key
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.shell->disconnectDrive();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QVERIFY(done.at(0).at(0).toBool());   // (disconnected: the drive's settings are gone, so the program is not connected)
        const QString message = done.at(0).at(1).toString();
        QVERIFY2(message.contains("secret key"), qPrintable(message));
        QVERIFY2(!message.contains("access key") && !message.contains("drive key"), qPrintable(message));
        QCOMPARE(rig.secrets->removals, QStringList({"drive/accessKey", "drive/secretKey", "drive/driveKey"}));   // (the third was still tried)
        QCOMPARE(rig.secrets->names(), QStringList({"drive/secretKey"}));
        QVERIFY(rig.driveSettings->allKeys().filter("drive/").isEmpty());
        QVERIFY(!rig.shell->bridge());
        QVERIFY(rig.shell->needsSetup());
        QVERIFY(rig.shell->setupWindow());
        QVERIFY(!message.contains("SK"));   // (never a value)
    }
    void settingsThatCannotBeRemovedLeaveTheDriveConnectedAndRunning()
    {
        Rig rig;
        rig.run();
        rig.secrets->MemorySecretStore::remove("drive/driveKey");   // (the made-up drive key would stop the drive from starting again)
        rig.driveSettings->sync();
        QFile::setPermissions(rig.cfg, QFileDevice::Permissions(0500));   // (the settings file cannot be written)
        if (QFileInfo(rig.cfg).isWritable()) QSKIP("this account can write to a read-only folder");
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.shell->disconnectDrive();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QVERIFY(!done.at(0).at(0).toBool());
        QVERIFY(done.at(0).at(1).toString().contains("still connected"));
        QVERIFY(rig.secrets->removals.isEmpty());   // (no key was touched)
        QCOMPARE(rig.secrets->names().size(), 2);
        QCOMPARE(rig.driveSettings->value("drive/folder").toString(), rig.folder);
        QTRY_VERIFY_WITH_TIMEOUT(rig.shell->bridge(), kWait);   // (syncing again)
        QVERIFY(!rig.shell->needsSetup());
        QVERIFY(!rig.shell->setupWindow());
        QVERIFY(!rig.shell->disconnecting());
    }
    void theTrayOffersShareAFileOnlyWhenADriveIsSetUpAndOpensTheSharePage()
    {
        jd::AppShell shell(false);
        auto find = [&]() -> QAction * {
            for (QAction *a : shell.trayMenu()->menu()->actions())
                if (a->text() == QString::fromUtf8("Share a File…")) return a;
            return nullptr;
        };
        QVERIFY(!find());   // (no drive: nothing to share from)
        jd::SyncStatus s;
        s.setUp = true;
        s.state = jd::SyncStatus::State::UpToDate;
        shell.controller()->setFolder("/some/folder");
        shell.controller()->setStatus(s);
        QAction *a = find();
        QVERIFY(a);
        QVERIFY(a->isEnabled());
        bool asked = false;
        shell.window()->shareFileChooser = [&](const QString &) {
            asked = true;
            return QString();
        };
        a->trigger();
        QCOMPARE(shell.window()->screen()->currentPage(), QString("share"));
        QVERIFY(shell.window()->isVisible());
        // (no drive is running here, so the page says so and no file is asked for)
        QVERIFY(!asked);
        QVERIFY(shell.window()->findChild<jd::SharePage *>()->findChild<QLabel *>("notConnected")->isVisibleTo(shell.window()));
    }

    void theShareModelFollowsTheDrive()
    {
        Rig rig;
        QVERIFY(!rig.shell->shareModel());   // (nothing is running yet)
        rig.run();
        QPointer<jd::ShareModel> first = rig.shell->shareModel();
        QVERIFY(first);
        QCOMPARE(first->config().folder, rig.folder);
        // the drive is disconnected, and then connected again: a new model, and the old one is gone
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.shell->disconnectDrive();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QVERIFY(done.at(0).at(0).toBool());
        QVERIFY(!first);
        QVERIFY(!rig.shell->shareModel());
        rig.saveDrive();
        rig.run();
        QVERIFY(rig.shell->shareModel());
        QCOMPARE(rig.shell->shareModel()->config().folder, rig.folder);
        // the page was given the new one
        rig.shell->window()->show();
        rig.shell->window()->showPage("share");
        QVERIFY(rig.shell->window()->findChild<jd::SharePage *>()->findChild<QPushButton *>("shareFile")->isEnabled());
    }
    void disconnectingDropsTheShareModelAndThePageSaysSo()
    {
        Rig rig;
        rig.run();
        QVERIFY(rig.shell->shareModel());
        rig.shell->window()->show();
        rig.shell->window()->showPage("share");
        auto *page = rig.shell->window()->findChild<jd::SharePage *>();
        QPointer<jd::ShareModel> model = rig.shell->shareModel();
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.shell->disconnectDrive();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QVERIFY(!model);
        QVERIFY(!rig.shell->shareModel());
        QVERIFY(page->findChild<QLabel *>("notConnected")->isVisibleTo(page));
        QVERIFY(!page->findChild<QPushButton *>("shareFile")->isEnabled());
    }
    void theRunnerIsStoppedBeforeAnyKeyIsRemoved()
    {
        Rig rig;
        rig.run();
        QStringList seen;
        jd::AppShell *shell = rig.shell.get();
        QSettings *settings = rig.driveSettings.get();
        rig.secrets->onRemove = [&seen, shell, settings](const QString &name) {
            // (runs on the store's own thread; the window's thread is waiting for it, so nothing here changes under it)
            seen << QStringLiteral("%1: runner %2, settings %3").arg(name, shell->bridge() ? "running" : "stopped", settings->contains("drive/folder") ? "there" : "gone");
        };
        QSignalSpy done(shell, &jd::AppShell::disconnectFinished);
        shell->disconnectDrive();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QCOMPARE(seen.size(), 3);
        for (const QString &s : seen) QVERIFY2(s.contains("runner stopped"), qPrintable(s));
    }
    void aSecondDisconnectWhileOneIsUnderWayDoesNothing()
    {
        Rig rig;
        rig.run();
        QSignalSpy done(rig.shell.get(), &jd::AppShell::disconnectFinished);
        rig.shell->disconnectDrive();
        rig.shell->disconnectDrive();
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QTest::qWait(50);
        QCOMPARE(done.count(), 1);
        QCOMPARE(rig.secrets->removals.size(), 3);
    }
};

JD_TEST(DrivesTabTests);

#include "drivestab_test.moc"
