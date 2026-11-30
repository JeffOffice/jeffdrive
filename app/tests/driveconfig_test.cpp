#include "testmain.h"

#include "appshell.h"
#include "driveconfig.h"
#include "secretstore.h"

#include <QDir>
#include <QFile>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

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
        jd::MemorySecretStore store;
        store.write("drive/secretKey", "SK");
        AppShell shell(false);
        shell.startDrive(reader(s), envWith(QString()), dir.filePath("state"), &store);
        QVERIFY(!shell.bridge());
        QVERIFY(shell.controller()->status().setUp);
        QCOMPARE(shell.controller()->status().state, S::NeedsYou);
    }
};

class StartDriveTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void aFinishedSetupStartsTheRunnerFromItsConfig()
    {
        QTemporaryDir dir;
        jd::DriveConfig c;
        c.folder = dir.filePath("f");
        QVERIFY(QDir().mkpath(c.folder));
        c.endpoint = "file://" + dir.filePath("bucket");
        c.bucket = "b";
        c.accessKey = "AK";
        c.secretKey = "SK";
        c.computerName = "Desk";
        AppShell shell(false);
        shell.startDrive(c, dir.filePath("state"));
        QVERIFY(shell.bridge());
        QCOMPARE(shell.controller()->folder(), c.folder);
        QTRY_COMPARE_WITH_TIMEOUT(shell.controller()->status().state, S::UpToDate, 30000);
        shell.bridge()->quit();
    }
    void noConfigMeansNotSetUpAndNoRunner()
    {
        QTemporaryDir dir;
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        AppShell shell(false);
        shell.startDrive(reader(s), envWith("SK"));
        QVERIFY(!shell.bridge());
        QVERIFY(!shell.controller()->status().setUp);
        QCOMPARE(shell.controller()->status().sentence(QLocale(QLocale::English)), QString("JeffDrive is not set up yet"));
        // a config with no secret key is the same
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        shell.startDrive(reader(s), envWith(QString()));
        QVERIFY(!shell.bridge());
        QVERIFY(!shell.controller()->status().setUp);
    }
    void aConfigStartsTheRunnerAndOpensItsFolder()
    {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("f")));
        QSettings s(dir.filePath("a.ini"), QSettings::IniFormat);
        fill(s, dir.filePath("f"), "file://" + dir.filePath("bucket"));
        AppShell shell(false);
        shell.startDrive(reader(s), envWith("SK"), dir.filePath("state"));
        QVERIFY(shell.bridge());
        QVERIFY(shell.controller()->status().setUp);
        QCOMPARE(shell.controller()->folder(), dir.filePath("f"));
        QTRY_COMPARE_WITH_TIMEOUT(shell.controller()->status().state, S::UpToDate, 30000);
        shell.bridge()->quit();
    }
};

JD_TEST(DriveConfigTests);
JD_TEST(DriveSecretsTests);
JD_TEST(StartDriveTests);
#include "driveconfig_test.moc"
