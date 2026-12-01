#include "testmain.h"

#include "appshell.h"
#include "driveconfig.h"
#include "secretstore.h"

#include <QAction>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>

using jd::AppShell;
using S = jd::SyncStatus::State;

namespace {
QProcessEnvironment envWith(const QString &secret, const QString &passphrase = QString())
{
    QProcessEnvironment e;
    if (!secret.isEmpty()) e.insert("JD_SECRET_KEY", secret);
    if (!passphrase.isEmpty()) e.insert("JD_PASSPHRASE", passphrase);
    return e;
}
jd::SettingsReader reader(const QSettings &s) { return [&s](const QString &k, const QVariant &d) { return s.value(k, d); }; }
void fill(QSettings &s, const QString &folder, const QString &endpoint)
{
    s.setValue("drive/folder", folder);
    s.setValue("drive/endpoint", endpoint);
    s.setValue("drive/region", "garage");
    s.setValue("drive/bucket", "b");
    s.setValue("drive/prefix", "p/");
    s.setValue("drive/pathStyle", false);
    s.setValue("drive/accessKey", "AK");
    s.setValue("drive/computerName", "Desk");
}
}

class DriveConfigTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void readsEveryKeyAndTheSecretsFromTheEnvironment()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        const auto c = jd::loadDriveConfig(s, envWith("SK", "pass"));
        QVERIFY(c);
        QCOMPARE(c->folder, QString("/f"));
        QCOMPARE(c->endpoint, QString("https://e.example"));
        QCOMPARE(c->region, QString("garage"));
        QCOMPARE(c->bucket, QString("b"));
        QCOMPARE(c->prefix, QString("p/"));
        QVERIFY(!c->pathStyle);
        QCOMPARE(c->accessKey, QString("AK"));
        QCOMPARE(c->computerName, QString("Desk"));
        QCOMPARE(c->secretKey, QString("SK"));
        QCOMPARE(c->passphrase, QString("pass"));
    }
    void aSecretInTheSettingsFileIsNotUsed()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        s.setValue("drive/secretKey", "SK");
        QVERIFY(!jd::loadDriveConfig(s, envWith(QString())));
    }
    void missingPartsMeanNoDrive()
    {
        QTemporaryDir dir;
        QSettings empty(dir.filePath("none.ini"), QSettings::IniFormat);
        QVERIFY(!jd::loadDriveConfig(empty, envWith("SK")));
        for (const char *key : {"folder", "endpoint", "bucket", "accessKey"}) {
            QSettings s(dir.filePath(QString("%1.ini").arg(key)), QSettings::IniFormat);
            fill(s, "/f", "https://e.example");
            s.remove(QString("drive/%1").arg(key));
            QVERIFY2(!jd::loadDriveConfig(s, envWith("SK")), key);
        }
    }
};

class DriveSecretsTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void secretsComeFromThePasswordStoreAndTheEnvironmentOverridesThem()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        s.remove("drive/accessKey");
        jd::MemorySecretStore store;
        store.write("drive/accessKey", "AK-from-store");
        store.write("drive/secretKey", "SK-from-store");
        auto c = jd::loadDriveConfig(reader(s), envWith(QString()), &store);
        QVERIFY(c);
        QCOMPARE(c->accessKey, QString("AK-from-store"));
        QCOMPARE(c->secretKey, QString("SK-from-store"));
        QVERIFY(!c->encrypted);
        QVERIFY(c->driveKey.isEmpty());
        // the developer override wins over the store, and a key in the settings file wins for the access key
        s.setValue("drive/accessKey", "AK-from-settings");
        c = jd::loadDriveConfig(reader(s), envWith("SK-from-env", "pass"), &store);
        QCOMPARE(c->secretKey, QString("SK-from-env"));
        QCOMPARE(c->accessKey, QString("AK-from-settings"));
        QCOMPARE(c->passphrase, QString("pass"));
        QVERIFY(c->encrypted);
    }
    void theDriveKeyOfAnEncryptedDriveRoundTripsThroughTheStore()
    {
        jd::DriveKey k = jd::DriveKey::generate();
        k.number = 1;
        const QByteArray packed = jd::packDriveKey(k, 7);
        jd::DriveKey back;
        uint64_t seq = 0;
        QVERIFY(jd::unpackDriveKey(packed, back, seq));
        QCOMPARE(seq, uint64_t(7));
        QVERIFY(back.key == k.key);
        QCOMPARE(back.number, k.number);
        QVERIFY(back.driveId == k.driveId);
        QVERIFY(!jd::unpackDriveKey(packed.left(packed.size() - 1), back, seq));
        QVERIFY(!jd::unpackDriveKey(QByteArray(), back, seq));
        QVERIFY(!jd::unpackDriveKey(packed + "x", back, seq));
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        s.setValue("drive/encrypted", true);
        jd::MemorySecretStore store;
        store.write("drive/secretKey", "SK");
        store.write("drive/driveKey", QString::fromLatin1(packed.toBase64()));
        auto c = jd::loadDriveConfig(reader(s), envWith(QString()), &store);
        QVERIFY(c);
        QVERIFY(c->encrypted);
        QCOMPARE(c->driveKey, packed);
        QVERIFY(!c->locked());
    }
    void anEncryptedDriveWhoseKeyIsGoneIsLockedNotSetUpAgain()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        s.setValue("drive/encrypted", true);
        jd::MemorySecretStore store;
        store.write("drive/secretKey", "SK");
        auto c = jd::loadDriveConfig(reader(s), envWith(QString()), &store);
        QVERIFY(c);
        QVERIFY(c->locked());
    }
    void aStoreThatCannotBeAskedLeavesTheConfigLockedWithTheReason()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        s.setValue("drive/encrypted", true);
        jd::MemorySecretStore store;
        store.failWith(jd::SecretError::NoStoreAvailable);
        auto c = jd::loadDriveConfig(reader(s), envWith(QString()), &store);
        QVERIFY(c);
        QCOMPARE(c->secretError, jd::SecretError::NoStoreAvailable);
        QVERIFY(c->locked());
        // an empty, working store means no drive was ever set up
        store.failWith(jd::SecretError::None);
        QVERIFY(!jd::loadDriveConfig(reader(s), envWith(QString()), &store));
    }
    void aLockedDriveStartsNoRunnerAndNeedsYou()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("f")));
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        s.setValue("drive/encrypted", true);
        auto store = std::make_shared<jd::MemorySecretStore>();
        store->write("drive/secretKey", "SK");
        AppShell shell(false);
        shell.startDrive(reader(s), envWith(QString()), dir.filePath("state"), store);
        QTRY_VERIFY_WITH_TIMEOUT(shell.startFinished(), 30000);
        QVERIFY(!shell.bridge());
        QVERIFY(shell.controller()->status().setUp);
        QCOMPARE(shell.controller()->status().state, S::NeedsYou);
    }
};

class StartDriveTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void aFinishedSetupStartsTheRunnerFromTheSettingsAndTheStore()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        QVERIFY(QDir().mkpath(dir.filePath("f")));
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        s.remove("drive/accessKey");   // (setup keeps it in the store)
        auto store = std::make_shared<jd::MemorySecretStore>();
        store->write("drive/accessKey", "AK");
        store->write("drive/secretKey", "SK");
        AppShell shell(false);
        shell.startDrive(reader(s), envWith(QString()), dir.filePath("state"), store);   // what the program does after "finished": no secret in the call
        QTRY_VERIFY_WITH_TIMEOUT(shell.bridge(), 30000);
        QCOMPARE(shell.controller()->folder(), dir.filePath("f"));
        QTRY_COMPARE_WITH_TIMEOUT(shell.controller()->status().state, S::UpToDate, 30000);
        shell.bridge()->quit();
    }
    void noConfigMeansNotSetUpAndNoRunner()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        AppShell shell(false);
        shell.startDrive(reader(s), envWith("SK"));
        QVERIFY(shell.startFinished());   // (nothing to start: settled at once)
        QVERIFY(!shell.bridge());
        QVERIFY(!shell.controller()->status().setUp);
        QCOMPARE(shell.controller()->status().sentence(QLocale(QLocale::English)), QString("JeffDrive is not set up yet"));
        // a config with no secret key is the same
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        shell.startDrive(reader(s), envWith(QString()), jd::DriveConfig::defaultStateFolder(), std::make_shared<jd::MemorySecretStore>());
        QTRY_VERIFY_WITH_TIMEOUT(shell.startFinished(), 30000);
        QVERIFY(!shell.bridge());
        // (the settings name a drive and its keys are gone: not "not set up", but a drive that cannot start, with a way to type them again)
        QVERIFY(shell.controller()->status().setUp);
        QVERIFY(shell.controller()->status().keysMissing);
        QVERIFY(shell.controller()->status().canRetry());
    }
    void aConfigStartsTheRunnerAndOpensItsFolder()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("f")));
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        AppShell shell(false);
        shell.startDrive(reader(s), envWith("SK"), dir.filePath("state"));
        QTRY_VERIFY_WITH_TIMEOUT(shell.bridge(), 30000);
        QVERIFY(shell.controller()->status().setUp);
        QCOMPARE(shell.controller()->folder(), dir.filePath("f"));
        QTRY_COMPARE_WITH_TIMEOUT(shell.controller()->status().state, S::UpToDate, 30000);
        shell.bridge()->quit();
    }
};


namespace {
// A store that counts how it is asked, and can hold a batch until released.
class CountingStore : public jd::SecretStore {
public:
    std::atomic<int> reads{0}, batches{0}, waiting{0};
    std::atomic<bool> hold{false};
    std::shared_ptr<jd::MemorySecretStore> in = std::make_shared<jd::MemorySecretStore>();
    jd::SecretRead read(const QString &n) override { ++reads; return in->read(n); }
    jd::SecretError write(const QString &n, const QString &v) override { return in->write(n, v); }
    jd::SecretError remove(const QString &n) override { return in->remove(n); }
    std::vector<jd::SecretRead> readMany(const QStringList &names) override
    {
        ++batches;
        ++waiting;
        while (hold.load()) QThread::msleep(1);
        --waiting;
        return in->readMany(names);
    }
};
} // namespace

class StartupTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theThreeKeysAreReadInOneConversation()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, "/f", "https://e.example");
        s.remove("drive/accessKey");
        CountingStore store;
        store.in->write("drive/accessKey", "AK");
        store.in->write("drive/secretKey", "SK");
        const auto c = jd::loadDriveConfig(reader(s), envWith(QString()), &store);
        QVERIFY(c);
        QCOMPARE(c->accessKey, QString("AK"));
        QCOMPARE(c->secretKey, QString("SK"));
        QCOMPARE(store.batches.load(), 1);
        QCOMPARE(store.reads.load(), 0);   // no name was asked on its own
        // a refusal is one answer for the whole batch
        store.in->failWith(jd::SecretError::Denied);
        const auto d = jd::loadDriveConfig(reader(s), envWith(QString()), &store);
        QVERIFY(d);
        QCOMPARE(d->secretError, jd::SecretError::Denied);
        QCOMPARE(store.batches.load(), 2);
    }
    void theWindowIsNotHeldWhileTheStoreIsAsked()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("f")));
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        auto store = std::make_shared<CountingStore>();
        store->in->write("drive/secretKey", "SK");
        store->hold = true;   // a prompt nobody has answered yet
        QElapsedTimer t;
        t.start();
        auto shell = std::make_unique<AppShell>(false);
        shell->startDrive(reader(s), envWith(QString()), dir.filePath("state"), store);
        QVERIFY(t.elapsed() < 5000);   // (returned: the window and tray are up and show "starting")
        QCOMPARE(shell->controller()->status().state, S::Starting);
        QVERIFY(shell->controller()->status().setUp);
        QVERIFY(!shell->startFinished());
        QCOMPARE(shell->controller()->status().sentence(QLocale(QLocale::English)), QString("Starting JeffDrive"));
        QTRY_COMPARE_WITH_TIMEOUT(store->waiting.load(), 1, 30000);
        store->hold = false;   // the person answered
        QTRY_VERIFY_WITH_TIMEOUT(shell->bridge(), 30000);
        QTRY_COMPARE_WITH_TIMEOUT(shell->controller()->status().state, S::UpToDate, 30000);
        shell->bridge()->quit();
    }
    void aStoreThatRefusesGivesAProblemAndAWayToTryAgain()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("f")));
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        for (jd::SecretError e : {jd::SecretError::Denied, jd::SecretError::NoStoreAvailable}) {
            auto store = std::make_shared<CountingStore>();
            store->in->write("drive/secretKey", "SK");
            store->in->failWith(e);
            AppShell shell(false);
            shell.startDrive(reader(s), envWith(QString()), dir.filePath("state"), store);
            QTRY_VERIFY_WITH_TIMEOUT(shell.startFinished(), 30000);
            QCOMPARE(shell.controller()->status().state, S::CannotStart);
            QVERIFY(shell.controller()->status().canRetry());
            QVERIFY(!shell.controller()->status().reason.isEmpty());
            QVERIFY(!shell.bridge());
            QCOMPARE(store->batches.load(), 1);
            // the tray menu offers it, and choosing it asks again
            QAction *retry = shell.trayMenu()->menu()->findChild<QAction *>("retry");
            QVERIFY(retry);
            store->in->failWith(jd::SecretError::None);   // the person unlocked it
            retry->trigger();
            QTRY_VERIFY_WITH_TIMEOUT(shell.bridge(), 30000);
            QCOMPARE(store->batches.load(), 2);
            QTRY_COMPARE_WITH_TIMEOUT(shell.controller()->status().state, S::UpToDate, 30000);
            shell.bridge()->quit();
        }
    }
    void closingTheProgramDoesNotWaitForAPromptNobodyAnswers()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        auto store = std::make_shared<CountingStore>();
        store->hold = true;
        {
            AppShell shell(false);
            shell.startDrive(reader(s), envWith(QString()), dir.filePath("state"), store);
            QTRY_COMPARE_WITH_TIMEOUT(store->waiting.load(), 1, 30000);
        }   // (the shell is gone while the call is still stuck)
        QCOMPARE(store->waiting.load(), 1);
        store->hold = false;
        QTRY_COMPARE_WITH_TIMEOUT(store->waiting.load(), 0, 30000);   // it ends on its own and finds nobody
    }
};

JD_TEST(DriveConfigTests);
JD_TEST(StartupTests);
JD_TEST(DriveSecretsTests);
JD_TEST(StartDriveTests);
#include "driveconfig_test.moc"
