// Tests added by the review of the setup window: rules that belong in the model (what shows, what is refused, what is cleared).
#include "testmain.h"

#include "setupwindow_rig.h"

#include "clipboardguard.h"

#include <QClipboard>
#include <QGuiApplication>
#include <QMap>
#include <QPrinter>
#include <QTest>

using namespace jdtest;
using namespace jdwin;

namespace {

void seedSettings(QSettings &s, const QString &folder, bool encrypted)
{
    s.setValue("drive/folder", folder);
    s.setValue("drive/endpoint", "https://" + kId32 + ".r2.cloudflarestorage.com");
    s.setValue("drive/region", "auto");
    s.setValue("drive/bucket", "jeff-drive");
    s.setValue("drive/prefix", "");
    s.setValue("drive/pathStyle", true);
    s.setValue("drive/computerName", "Desktop");
    s.setValue("drive/encrypted", encrypted);
    s.sync();
}
QMap<QString, QVariant> settingsOf(QSettings &s)
{
    QMap<QString, QVariant> m;
    for (const QString &k : s.allKeys()) m[k] = s.value(k);
    return m;
}
QMap<QString, QByteArray> filesUnder(const QString &root)
{
    QMap<QString, QByteArray> m;
    QDirIterator it(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        QFile f(p);
        if (f.open(QIODevice::ReadOnly)) m[p] = f.readAll();
    }
    return m;
}
// A new encrypted drive, through the model, to the recovery key page.
void toRecoveryKey(jd::SetupModel &m, WinRig &)
{
    m.setIntent(jd::SetupIntent::NewDrive);
    QVERIFY(waitFor([&] { return m.canContinue(); }));
    m.next();
    jd::StorageInput in;
    in.accountId = kId32;
    in.bucket = "jeff-drive";
    in.accessKey = kAccess32;
    in.secretKey = kSecret64;
    m.setInput(in);
    m.next();
    QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
    m.next();
    m.setPassphrase(kPassphrase);
    m.setPassphraseAgain(kPassphrase);
    m.next();
    QVERIFY(waitFor([&] { return m.step() == Step::RecoveryKey; }));
}
// The model asks the password store on a thread of its own, which reports through the rig: the rig must outlive it.
void probeDone(jd::SetupModel &m)
{
    QVERIFY(waitFor([&] { return m.passwordStore() != jd::PasswordStore::Checking; }));
}
jd::SetupModel::Services reenterServices(WinRig &r)
{
    jd::SetupModel::Services s = r.services();
    s.reenterKeys = true;
    return s;
}
void typeKeys(jd::SetupModel &m)
{
    jd::StorageInput in = m.input();
    in.accessKey = kAccess32;
    in.secretKey = kSecret64;
    m.setInput(in);
}

} // namespace

class SetupModelFixTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void aSuccessfulPrintCopyOrSaveClearsTheCouldNotSaveSentence()
    {
        for (int how = 0; how < 3; ++how) {
            WinRig r;
            jd::SetupModel m(r.services());
            STEP(toRecoveryKey(m, r));
            QCOMPARE(m.saveRecoveryKeyTo(r.dir.filePath("no/such/folder/key.txt")), jd::SaveResult::Failed);
            QVERIFY(!m.problem().isEmpty());
            if (how == 0) m.recoveryKeyPrinted();
            else if (how == 1) m.recoveryKeyCopied();
            else QCOMPARE(m.saveRecoveryKeyTo(r.dir.filePath("key.txt")), jd::SaveResult::Saved);
            QVERIFY2(m.problem().isEmpty(), qPrintable(QString::number(how) + ": " + m.problem()));
            // and again once the key was already marked: the sentence of a later failure goes with a later success
            QCOMPARE(m.saveRecoveryKeyTo(r.dir.filePath("no/such/folder/key.txt")), jd::SaveResult::Failed);
            m.recoveryKeyCopied();
            QVERIFY(m.problem().isEmpty());
        }
    }
    void aRetryClearsTheOldSentenceWhileItWorks()
    {
        QTemporaryDir shared;
        QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
        WinRig r;
        r.sharedBucket = shared.path();
        jd::SetupModel m(r.services());
        m.setIntent(jd::SetupIntent::ExistingDrive);
        QVERIFY(waitFor([&] { return m.canContinue(); }));
        m.next();
        jd::StorageInput in;
        in.accountId = kId32;
        in.bucket = "jeff-drive";
        in.accessKey = kAccess32;
        in.secretKey = kSecret64;
        m.setInput(in);
        m.next();
        QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
        m.next();
        m.setPassphrase("not the passphrase");
        m.next();
        QVERIFY(waitFor([&] { return !m.problem().isEmpty(); }));
        m.next();   // the same wrong try again
        QVERIFY(m.busy());
        QVERIFY2(m.problem().isEmpty(), qPrintable(m.problem()));
        QVERIFY(waitFor([&] { return !m.problem().isEmpty(); }));
    }
    void storageSentencesShowOnlyForBoxesThatHoldSomething()
    {
        WinRig r;
        jd::SetupModel m(r.services());
        STEP(probeDone(m));
        QVERIFY(m.storageCheck().problems.size() > 1);
        QVERIFY(m.storageProblemLines().isEmpty());   // nothing typed: Continue is off and nothing is said
        jd::StorageInput in;
        in.bucket = "A";
        m.setInput(in);
        QCOMPARE(m.storageProblemLines().size(), 1);
        QCOMPARE(m.storageProblemLines().value(0), m.storageCheck().problems.value(1).message);   // (the account box is empty, so its line is skipped)
        in.bucket = "jeff-drive";
        in.accountId = "zz";
        m.setInput(in);
        QCOMPARE(m.storageProblemLines().size(), 1);
    }
    void theTestPageRulesAreTheModels()
    {
        WinRig r;
        bool good = false;
        r.check = [&](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) {
            if (good) return WinRig::usable();
            jd::BucketOutcome o;
            o.usable = false;
            o.headline = "This bucket cannot be used";
            jd::BucketRow row;
            row.kind = jd::BucketRow::Kind::Problem;
            row.text = "Files cannot be written to this bucket";
            row.whatToDo = "In your storage account, give the keys permission to write.";
            o.groups << row;
            return o;
        };
        jd::SetupModel m(r.services());
        m.setIntent(jd::SetupIntent::NewDrive);
        QVERIFY(waitFor([&] { return m.canContinue(); }));
        m.next();
        m.setService(jd::Service::BackblazeB2);
        jd::StorageInput in;
        in.region = "us-west-004";
        in.bucket = "jeff-drive";
        in.accessKey = "004aaaaaaaaaaaaaaaaaaaaaa";
        in.secretKey = "K004aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        m.setInput(in);
        QVERIFY2(m.canContinue(), qPrintable(QString::number(m.storageCheck().problems.size())));
        QVERIFY(!m.canRetryTest() && m.testAdvice().isEmpty());
        m.next();
        QVERIFY(waitFor([&] { return m.testDone(); }));
        QVERIFY(m.canRetryTest());
        QVERIFY(m.testAdvice().isEmpty());                  // (a bucket that cannot be used gets no advice)
        QVERIFY2(m.problem().isEmpty(), qPrintable(m.problem()));   // the row says it; the bottom line does not say it again
        good = true;
        m.retryTest();
        QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
        QVERIFY(!m.canRetryTest());
        QVERIFY(!m.testAdvice().isEmpty());
        QVERIFY(m.problem().isEmpty());
    }
    void aProblemWithNoRowStillShowsAtTheBottom()
    {
        WinRig r;
        r.wrapStore = [](std::unique_ptr<jd::ObjectStore>) -> std::unique_ptr<jd::ObjectStore> { return nullptr; };
        jd::SetupModel m(r.services());
        m.setIntent(jd::SetupIntent::NewDrive);
        QVERIFY(waitFor([&] { return m.canContinue(); }));
        m.next();
        jd::StorageInput in;
        in.accountId = kId32;
        in.bucket = "jeff-drive";
        in.accessKey = kAccess32;
        in.secretKey = kSecret64;
        m.setInput(in);
        m.next();
        QVERIFY(waitFor([&] { return m.testDone(); }));
        QVERIFY(!m.problem().isEmpty());
        QVERIFY(m.canRetryTest());
    }
    void theClosingSentencePointsToTheTrayOnlyWhenThereIsOne()
    {
        WinRig r;
        jd::SetupModel::Services s = r.services();
        s.trayAvailable = true;
        jd::SetupModel withTray(s);
        s.trayAvailable = false;
        jd::SetupModel noTray(s);
        STEP(probeDone(withTray));
        STEP(probeDone(noTray));
        QVERIFY(withTray.closingSentence().contains("tray"));
        QVERIFY(!noTray.closingSentence().isEmpty());
        QVERIFY2(!noTray.closingSentence().contains("tray"), qPrintable(noTray.closingSentence()));
    }
    void keysGoneFromThePasswordStoreCanBeEnteredAgainForTheSameDriveOnly()
    {
        QTemporaryDir shared;
        QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
        WinRig r;
        r.sharedBucket = shared.path();
        const QString folder = r.dir.filePath("home/alex/JeffDrive");
        QVERIFY(QDir().mkpath(folder));
        {
            QFile f(folder + "/hello.txt");
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("my file");
        }
        seedSettings(*r.settings, folder, true);
        const auto settingsBefore = settingsOf(*r.settings);
        const auto bucketBefore = filesUnder(shared.path());
        const auto folderBefore = filesUnder(folder);
        QVERIFY(!bucketBefore.isEmpty());

        jd::SetupModel m(reenterServices(r));
        QVERIFY(m.reenteringKeys());
        QCOMPARE(m.step(), Step::Storage);
        QVERIFY(!m.computerHasDrive());
        QCOMPARE(m.existingDrive().bucket, QString("jeff-drive"));
        QCOMPARE(m.existingDrive().folder, folder);
        QVERIFY(!m.stepApplies(Step::Start) && !m.stepApplies(Step::Folder) && !m.stepApplies(Step::RecoveryKey));
        QVERIFY(!m.canGoBack());
        QVERIFY(!m.canContinue());
        typeKeys(m);
        QVERIFY(waitFor([&] { return m.canContinue(); }));
        m.next();
        QCOMPARE(m.step(), Step::Test);
        QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
        QVERIFY(m.joiningExisting());
        QVERIFY(!m.continueFinishes());
        m.next();
        QCOMPARE(m.step(), Step::Encryption);
        QVERIFY(!m.canContinue());
        m.setPassphrase("wrong wrong wrong");
        m.next();
        QVERIFY(waitFor([&] { return !m.problem().isEmpty(); }));
        QCOMPARE(m.step(), Step::Encryption);
        QVERIFY(r.secrets->names().isEmpty());
        m.setPassphrase(kPassphrase);
        QVERIFY(m.continueFinishes());
        m.next();
        QVERIFY(waitFor([&] { return m.step() == Step::Done; }));
        QCOMPARE(r.secrets->value("drive/accessKey"), kAccess32);
        QCOMPARE(r.secrets->value("drive/secretKey"), kSecret64);
        QVERIFY(!r.secrets->value("drive/driveKey").isEmpty());
        QCOMPARE(settingsOf(*r.settings), settingsBefore);
        QCOMPARE(filesUnder(shared.path()), bucketBefore);
        QCOMPARE(filesUnder(folder), folderBefore);
        QCOMPARE(m.result().folder, folder);
        QCOMPARE(int(r.started), 1);
    }
    void aPlainDriveNeedsNoPassphraseWhenItsKeysAreEnteredAgain()
    {
        QTemporaryDir shared;
        {   // another computer makes a drive without encryption
            WinRig other;
            other.sharedBucket = shared.path();
            jd::SetupModel m(other.services());
            m.setIntent(jd::SetupIntent::NewDrive);
            QVERIFY(waitFor([&] { return m.canContinue(); }));
            m.next();
            jd::StorageInput in;
            in.accountId = kId32;
            in.bucket = "jeff-drive";
            in.accessKey = kAccess32;
            in.secretKey = kSecret64;
            m.setInput(in);
            m.next();
            QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
            m.next();
            m.setEncryptionOn(false);
            m.next();
            QCOMPARE(m.step(), Step::Folder);
            m.setFolder(other.homeDir() + "/Other");
            m.next();
            QVERIFY(waitFor([&] { return m.step() == Step::Done; }));
        }
        WinRig r;
        r.sharedBucket = shared.path();
        const QString folder = r.dir.filePath("home/alex/JeffDrive");
        QVERIFY(QDir().mkpath(folder));
        seedSettings(*r.settings, folder, false);
        const auto bucketBefore = filesUnder(shared.path());
        jd::SetupModel m(reenterServices(r));
        typeKeys(m);
        QVERIFY(waitFor([&] { return m.canContinue(); }));
        m.next();
        QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
        QVERIFY(m.joiningExisting());
        QVERIFY(m.continueFinishes());
        QCOMPARE(m.testHeading(), QString("This bucket works with JeffDrive"));
        m.next();   // nothing more is asked: the keys are kept
        QVERIFY(waitFor([&] { return m.step() == Step::Done; }));
        QCOMPARE(r.secrets->value("drive/accessKey"), kAccess32);
        QVERIFY(!r.secrets->names().contains("drive/driveKey"));
        QCOMPARE(filesUnder(shared.path()), bucketBefore);
        QVERIFY(QDir(folder).isEmpty());
    }
    void aBucketWithNoDriveIsRefusedAndNothingIsCreated()
    {
        WinRig r;
        const QString folder = r.dir.filePath("home/alex/JeffDrive");
        QVERIFY(QDir().mkpath(folder));
        seedSettings(*r.settings, folder, true);
        const auto settingsBefore = settingsOf(*r.settings);
        jd::SetupModel m(reenterServices(r));
        typeKeys(m);
        QVERIFY(waitFor([&] { return m.canContinue(); }));
        m.next();
        QVERIFY(waitFor([&] { return m.testDone(); }));
        QVERIFY(!m.canContinue());
        QVERIFY(!m.problem().isEmpty());
        QVERIFY(!m.joiningExisting());
        QCOMPARE(m.testHeading(), QString("This bucket cannot be used for this drive"));
        m.next();   // refused
        QCOMPARE(m.step(), Step::Test);
        QVERIFY(r.bucketFiles().isEmpty());
        QVERIFY(r.secrets->names().isEmpty());
        QCOMPARE(settingsOf(*r.settings), settingsBefore);
        QVERIFY(QDir(folder).isEmpty());
        m.cancel();
        QVERIFY(r.bucketFiles().isEmpty() && r.secrets->names().isEmpty());
    }
    void aDriveOfAnotherKindOrAnotherIdIsRefused()
    {
        QTemporaryDir shared;
        QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
        {   // the settings say a plain drive; the bucket holds an encrypted one
            WinRig r;
            r.sharedBucket = shared.path();
            seedSettings(*r.settings, r.dir.filePath("home/alex/JeffDrive"), false);
            jd::SetupModel m(reenterServices(r));
            typeKeys(m);
            QVERIFY(waitFor([&] { return m.canContinue(); }));
            m.next();
            QVERIFY(waitFor([&] { return m.testDone(); }));
            QVERIFY(!m.canContinue());
            QVERIFY(!m.problem().isEmpty());
            QVERIFY(r.secrets->names().isEmpty());
            QCOMPARE(m.testHeading(), QString("This bucket cannot be used for this drive"));
        }
        {   // this computer's record names another encrypted drive: unlocking works, finishing is refused
            WinRig r;
            r.sharedBucket = shared.path();
            seedSettings(*r.settings, r.dir.filePath("home/alex/JeffDrive"), true);
            QVERIFY(QDir().mkpath(r.dir.filePath("state")));
            QFile pin(r.dir.filePath("state/pin"));
            QVERIFY(pin.open(QIODevice::WriteOnly));
            pin.write("JDPIN 1\nencrypted 00000000000000000000000000000000\nsequence 1\n");
            pin.close();
            jd::SetupModel m(reenterServices(r));
            typeKeys(m);
            QVERIFY(waitFor([&] { return m.canContinue(); }));
            m.next();
            QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
            m.next();
            m.setPassphrase(kPassphrase);
            m.next();
            QVERIFY(waitFor([&] { return !m.problem().isEmpty() && !m.busy(); }));
            QCOMPARE(m.step(), Step::Encryption);
            QVERIFY(r.secrets->names().isEmpty());
            QCOMPARE(int(r.started), 0);
        }
    }
    void thisComputersRecordIsReadAtVersionOneAndTwoOnly()
    {
        QTemporaryDir shared;
        QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
        const QList<QPair<QByteArray, bool>> cases = {{"JDPIN 1", true}, {"JDPIN 2", true}, {"JDPIN 3", false},
                                                      {"JDPIN 02", false}, {"JDPIN 0", false}, {"JDPIN  2", false}};
        for (const auto &c : cases) {
            WinRig r;
            r.sharedBucket = shared.path();
            seedSettings(*r.settings, r.dir.filePath("home/alex/JeffDrive"), true);
            QVERIFY(QDir().mkpath(r.dir.filePath("state")));
            QFile pin(r.dir.filePath("state/pin"));
            QVERIFY(pin.open(QIODevice::WriteOnly));
            pin.write(c.first + "\nencrypted 00000000000000000000000000000000\nsequence 1\n");
            pin.close();
            jd::SetupModel m(reenterServices(r));
            typeKeys(m);
            QVERIFY(waitFor([&] { return m.canContinue(); }));
            m.next();
            QVERIFY(waitFor([&] { return m.testDone() && m.canContinue(); }));
            m.next();
            m.setPassphrase(kPassphrase);
            m.next();
            if (c.second) {   // read: it names another drive, so the setup refuses
                QVERIFY2(waitFor([&] { return !m.problem().isEmpty() && !m.busy(); }), c.first.constData());
                QCOMPARE(m.step(), Step::Encryption);
                QCOMPARE(int(r.started), 0);
            } else {   // not read: treated like no record at all, so the setup does not refuse here
                QVERIFY2(waitFor([&] { return !m.busy(); }), c.first.constData());
                QVERIFY2(m.step() != Step::Encryption || m.problem().isEmpty(), c.first.constData());
            }
        }
    }
    void aWindowThatNeverHadKeysToEnterIsTheOrdinarySetup()
    {
        WinRig r;   // no settings: reenterKeys has nothing to re-enter
        jd::SetupModel m(reenterServices(r));
        STEP(probeDone(m));
        QVERIFY(!m.reenteringKeys());
        QCOMPARE(m.step(), Step::Start);
    }
};

class ClipboardGuardTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theKeyLeavesTheClipboardAfterTheLifetimeIfItIsStillThere()
    {
        QClipboard *c = QGuiApplication::clipboard();
        jd::ClipboardGuard g;
        g.setLifetimeMs(20);
        c->setText("ABCD-EFGH");
        g.copied("ABCD-EFGH");
        QVERIFY(g.watching());
        QTRY_VERIFY_WITH_TIMEOUT(c->text().isEmpty(), kWait);
        QVERIFY(!g.watching());
    }
    void somethingElseTheUserCopiedIsLeftAlone()
    {
        QClipboard *c = QGuiApplication::clipboard();
        jd::ClipboardGuard g;
        g.setLifetimeMs(20);
        c->setText("ABCD-EFGH");
        g.copied("ABCD-EFGH");
        c->setText("my shopping list");
        QTRY_VERIFY_WITH_TIMEOUT(!g.watching(), kWait);
        QCOMPARE(c->text(), QString("my shopping list"));
        QVERIFY(!g.clearIfHolds());
        c->clear();
    }
    void clearIfHoldsClearsAtOnceAndOnlyAnExactMatch()
    {
        QClipboard *c = QGuiApplication::clipboard();
        jd::ClipboardGuard g;
        c->setText("ABCD-EFGH");
        g.copied("ABCD-EFGH");
        QVERIFY(g.clearIfHolds());
        QVERIFY(c->text().isEmpty());
        c->setText("ABCD-EFGH and more");
        g.copied("ABCD-EFGH");
        QVERIFY(!g.clearIfHolds());
        QCOMPARE(c->text(), QString("ABCD-EFGH and more"));
        c->clear();
    }
};

JD_TEST(SetupModelFixTests);
JD_TEST(ClipboardGuardTests);

#include "setupmodel_fix_test.moc"
