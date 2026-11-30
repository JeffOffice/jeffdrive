#include "testmain.h"

#include "secretstore.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QEventLoop>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <thread>

using jd::SecretError;

namespace {

// The contract every backend keeps (the system ones are run through it too, where they can be run).
void contract(jd::SecretStore &s)
{
    QVERIFY(!s.read("a/one").found);
    QCOMPARE(s.read("a/one").error, SecretError::None);
    QCOMPARE(s.write("a/one", "first"), SecretError::None);
    QCOMPARE(s.write("a/two", "second"), SecretError::None);
    jd::SecretRead r = s.read("a/one");
    QVERIFY(r.found);
    QCOMPARE(r.value, QString("first"));
    // writing again replaces, and the other name is untouched
    QCOMPARE(s.write("a/one", "changed \xC3\xA9 and a long one " + QString(3000, QLatin1Char('x'))), SecretError::None);
    QCOMPARE(s.read("a/one").value, "changed \xC3\xA9 and a long one " + QString(3000, QLatin1Char('x')));
    QCOMPARE(s.read("a/two").value, QString("second"));
    QCOMPARE(s.remove("a/one"), SecretError::None);
    QVERIFY(!s.read("a/one").found);
    QVERIFY(s.read("a/two").found);
    // removing what is not there is not an error
    QCOMPARE(s.remove("a/one"), SecretError::None);
    QCOMPARE(s.remove("a/two"), SecretError::None);
}

} // namespace

class SecretStoreTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theMemoryStoreKeepsTheContract()
    {
        jd::MemorySecretStore s;
        contract(s);
        QVERIFY(s.names().isEmpty());
    }
    void aMemoryStoreCanBeMadeToFailInEachWay()
    {
        jd::MemorySecretStore s;
        QCOMPARE(s.write("k", "v"), SecretError::None);
        for (SecretError e : {SecretError::NoStoreAvailable, SecretError::Denied, SecretError::Other}) {
            s.failWith(e);
            QCOMPARE(s.read("k").error, e);
            QCOMPARE(s.write("k", "w"), e);
            QCOMPARE(s.remove("k"), e);
        }
        s.failWith(SecretError::None);
        QCOMPARE(s.read("k").value, QString("v"));   // nothing was written while it failed
    }
    void aMemoryStoreCanBeUsedFromManyThreads()
    {
        jd::MemorySecretStore s;
        std::vector<std::thread> t;
        for (int i = 0; i < 4; ++i)
            t.emplace_back([&s, i] {
                for (int n = 0; n < 50; ++n) s.write(QString("t%1/%2").arg(i).arg(n), "v");
            });
        for (auto &x : t) x.join();
        QCOMPARE(s.names().size(), 200);
    }
    void theSystemStoreWithNoPasswordServiceSaysSoAndWritesNothingElsewhere()
    {
        // a bus address nothing listens on: the same thing a Linux session with no Secret Service shows
        QTemporaryDir home;
        qputenv("HOME", home.path().toUtf8());
        qputenv("XDG_DATA_HOME", home.filePath("data").toUtf8());
        qputenv("XDG_CONFIG_HOME", home.filePath("config").toUtf8());
        std::unique_ptr<jd::SecretStore> s = jd::makeSystemSecretStore(QStringLiteral("unix:path=%1/nothing-here").arg(home.path()));
        QVERIFY(s);
        QCOMPARE(s->read("k").error, SecretError::NoStoreAvailable);
        QCOMPARE(s->write("k", "TopSecretValue"), SecretError::NoStoreAvailable);
        QCOMPARE(s->remove("k"), SecretError::NoStoreAvailable);
        // no file anywhere under the person's folders holds the value (nothing falls back to a file)
        QDir d(home.path());
        QDirIterator it(home.path(), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile f(it.next());
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVERIFY2(!f.readAll().contains("TopSecretValue"), qPrintable(f.fileName()));
        }
    }
    void theSystemStoreKeepsTheContractOnARealSecretService()
    {
#ifndef Q_OS_LINUX
        QSKIP("the system store of this computer is not run by the tests");
#else
        const QString bus = QStandardPaths::findExecutable("dbus-daemon");
        const QString keyring = QStandardPaths::findExecutable("gnome-keyring-daemon");
        if (bus.isEmpty() || keyring.isEmpty()) QSKIP("dbus-daemon and gnome-keyring-daemon are needed for this test");
        QTemporaryDir home;
        // everything the services make goes into this test's own folder, never the person's
        // (and nothing of the person's session: its keyring's control socket and bus address are left out)
        QProcessEnvironment env;
        env.insert("PATH", qEnvironmentVariable("PATH"));
        env.insert("HOME", home.path());
        env.insert("XDG_DATA_HOME", home.filePath("data"));
        env.insert("XDG_CONFIG_HOME", home.filePath("config"));
        env.insert("XDG_CACHE_HOME", home.filePath("cache"));
        env.insert("XDG_RUNTIME_DIR", home.path());
        QProcess daemon, ring;
        struct Stop {
            QProcess &a, &b;
            ~Stop()
            {
                for (QProcess *p : {&b, &a}) {
                    p->terminate();
                    if (!p->waitForFinished(5000)) p->kill();
                }
            }
        } stop{daemon, ring};
        daemon.setProcessEnvironment(env);
        daemon.start(bus, {"--session", "--nofork", "--print-address"});
        QVERIFY(daemon.waitForStarted());
        QVERIFY(daemon.waitForReadyRead(10000));
        const QString address = QString::fromUtf8(daemon.readLine()).trimmed();
        QVERIFY(!address.isEmpty());
        env.insert("DBUS_SESSION_BUS_ADDRESS", address);
        ring.setProcessEnvironment(env);
        ring.start(keyring, {"--foreground", "--login", "--components=secrets"});
        QVERIFY(ring.waitForStarted());
        ring.write("a password for this test only");   // (this keyring is new, in a folder of this test's own)
        QVERIFY(ring.waitForBytesWritten(5000));   // (no event loop runs here, so the bytes are pushed out by hand)
        ring.closeWriteChannel();
        ring.waitForBytesWritten(1000);
        // The service started by the first call finds the keyring above through its control socket, so the call waits for it.
        const QString control = home.filePath("keyring/control");
        for (int i = 0; i < 400 && !QFileInfo::exists(control); ++i) QThread::msleep(25);
        QVERIFY2(QFileInfo::exists(control), qPrintable(QDir(home.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).join(",") + " / " + QDir(home.filePath("keyring")).entryList().join(",") + " " + QString::fromUtf8(ring.readAllStandardError())));
        std::unique_ptr<jd::SecretStore> s = jd::makeSystemSecretStore(address);
        contract(*s);
        // a second store object on the same service sees what the first wrote
        QCOMPARE(s->write("x/shared", "from one"), SecretError::None);
        std::unique_ptr<jd::SecretStore> t = jd::makeSystemSecretStore(address);
        QCOMPARE(t->read("x/shared").value, QString("from one"));
        QCOMPARE(t->remove("x/shared"), SecretError::None);
#endif
    }
};

JD_TEST(SecretStoreTests);
#include "secretstore_test.moc"
