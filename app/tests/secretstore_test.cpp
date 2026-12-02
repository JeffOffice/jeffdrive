#include "testmain.h"

#include "secretstore.h"
#ifdef JD_HAVE_DBUS
#include "secretstore_dbus.h"
#endif

#include <QCoreApplication>
#ifdef JD_HAVE_DBUS
#include <QDBusObjectPath>
#endif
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

#ifdef Q_OS_LINUX
#include <signal.h>
#include <sys/types.h>
#endif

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


#ifdef Q_OS_LINUX
// A private session bus (and, when asked, a private keyring) in a folder of its own. Every process it started, and every one
// the bus started for it (the keyring service is started by the bus on the first call), is ended when it stops, and a scan of
// the running processes proves none is left: a process counts as the fixture's if its environment or command line holds the
// fixture's own temporary folder. Nothing of the person's session is used or touched.
class KeyringFixture {
public:
    QTemporaryDir home;
    QString address, problem;
    QProcess daemon, ring;

    bool canRun() const { return !QStandardPaths::findExecutable("dbus-daemon").isEmpty() && !QStandardPaths::findExecutable("gnome-keyring-daemon").isEmpty(); }
    bool start(bool withKeyring)
    {
        QProcessEnvironment env;
        env.insert("PATH", qEnvironmentVariable("PATH"));
        env.insert("HOME", home.path());
        env.insert("XDG_DATA_HOME", home.filePath("data"));
        env.insert("XDG_CONFIG_HOME", home.filePath("config"));
        env.insert("XDG_CACHE_HOME", home.filePath("cache"));
        env.insert("XDG_RUNTIME_DIR", home.path());
        daemon.setProcessEnvironment(env);
        daemon.start(QStandardPaths::findExecutable("dbus-daemon"), {"--session", "--nofork", "--print-address"});
        if (!daemon.waitForStarted() || !daemon.waitForReadyRead(10000)) return fail("the bus did not start");
        address = QString::fromUtf8(daemon.readLine()).trimmed();
        if (address.isEmpty()) return fail("the bus gave no address");
        if (!withKeyring) return true;
        env.insert("DBUS_SESSION_BUS_ADDRESS", address);
        ring.setProcessEnvironment(env);
        ring.start(QStandardPaths::findExecutable("gnome-keyring-daemon"), {"--foreground", "--login", "--components=secrets"});
        if (!ring.waitForStarted()) return fail("the keyring did not start");
        ring.write("a password for this test only");   // (this keyring is new, in a folder of this test's own)
        ring.waitForBytesWritten(5000);   // (no event loop runs here, so the bytes are pushed out by hand)
        ring.closeWriteChannel();
        ring.waitForBytesWritten(1000);
        // The service started by the first call finds the keyring above through its control socket, so the call waits for it.
        const QString control = home.filePath("keyring/control");
        for (int i = 0; i < 400 && !QFileInfo::exists(control); ++i) QThread::msleep(25);
        if (!QFileInfo::exists(control)) return fail("the keyring has no control socket: " + QString::fromUtf8(ring.readAllStandardError()));
        return true;
    }
    bool keyringFilesExist() const
    {
        QDirIterator it(home.filePath("data"), {"*.keyring"}, QDir::Files, QDirIterator::Subdirectories);
        return it.hasNext();
    }
    // Ends everything the fixture started; what could not be ended (its description) comes back.
    QStringList stopAndFindLeftovers()
    {
        for (QProcess *p : {&ring, &daemon}) {
            if (p->state() == QProcess::NotRunning) continue;
            p->terminate();
            if (!p->waitForFinished(5000)) {
                p->kill();
                p->waitForFinished(5000);
            }
        }
        // what the bus started (its children outlive it): found by the folder only this fixture knows, ended one pid at a time
        for (int signal : {SIGTERM, SIGKILL}) {
            QList<qint64> left = ours();
            for (qint64 pid : left) ::kill(pid_t(pid), signal);
            for (int i = 0; i < 100 && !ours().isEmpty(); ++i) QThread::msleep(25);
            if (ours().isEmpty()) break;
        }
        QStringList out;
        for (qint64 pid : ours()) out << QString::number(pid);
        return out;
    }
    ~KeyringFixture() { stopAndFindLeftovers(); }

private:
    bool fail(const QString &why)
    {
        problem = why;
        return false;
    }
    QList<qint64> ours() const
    {
        QList<qint64> out;
        const QByteArray mark = home.path().toUtf8();
        const qint64 me = QCoreApplication::applicationPid();
        for (const QString &d : QDir(QStringLiteral("/proc")).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            bool ok = false;
            const qint64 pid = d.toLongLong(&ok);
            if (!ok || pid == me) continue;
            bool mine = false;
            for (const char *f : {"environ", "cmdline"}) {
                QFile file(QStringLiteral("/proc/%1/%2").arg(d, QLatin1String(f)));
                if (file.open(QIODevice::ReadOnly) && file.readAll().contains(mark)) mine = true;
            }
            QFile stat(QStringLiteral("/proc/%1/stat").arg(d));
            if (mine && stat.open(QIODevice::ReadOnly) && QString::fromLatin1(stat.readAll()).section(QLatin1Char(')'), 1).trimmed().startsWith(QLatin1Char('Z'))) mine = false;   // (a zombie is over)
            if (mine) out << pid;
        }
        return out;
    }
};
#endif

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
#ifndef Q_OS_LINUX
        QSKIP("a bus address that nothing listens on says nothing about this computer's own password store");
#endif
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
        KeyringFixture fx;
        if (!fx.canRun()) QSKIP("dbus-daemon and gnome-keyring-daemon are needed for this test");
        QVERIFY2(fx.start(true), qPrintable(fx.problem));
        std::unique_ptr<jd::SecretStore> s = jd::makeSystemSecretStore(fx.address);
        contract(*s);
        // a second store object on the same service sees what the first wrote
        QCOMPARE(s->write("x/shared", "from one"), SecretError::None);
        std::unique_ptr<jd::SecretStore> t = jd::makeSystemSecretStore(fx.address);
        QCOMPARE(t->read("x/shared").value, QString("from one"));
        QCOMPARE(t->remove("x/shared"), SecretError::None);
        s.reset();
        t.reset();
        QVERIFY2(fx.stopAndFindLeftovers().isEmpty(), "a process of the fixture is still running");
#endif
    }
    void severalNamesAreReadInOneConversationOnARealSecretService()
    {
#ifndef Q_OS_LINUX
        QSKIP("the system store of this computer is not run by the tests");
#else
        KeyringFixture fx;
        if (!fx.canRun()) QSKIP("dbus-daemon and gnome-keyring-daemon are needed for this test");
        QVERIFY2(fx.start(true), qPrintable(fx.problem));
        std::unique_ptr<jd::SecretStore> s = jd::makeSystemSecretStore(fx.address);
        QCOMPARE(s->write("drive/accessKey", "AK"), SecretError::None);
        QCOMPARE(s->write("drive/secretKey", "SK"), SecretError::None);
        const std::vector<jd::SecretRead> got = s->readMany({"drive/accessKey", "drive/secretKey", "drive/driveKey"});
        QCOMPARE(got.size(), size_t(3));
        QVERIFY(got[0].found && got[1].found && !got[2].found);
        QCOMPARE(got[0].value, QString("AK"));
        QCOMPARE(got[1].value, QString("SK"));
        QCOMPARE(got[2].error, SecretError::None);
        QCOMPARE(s->probe(), jd::StoreProbe::Available);
        s.reset();
        QVERIFY2(fx.stopAndFindLeftovers().isEmpty(), "a process of the fixture is still running");
#endif
    }
    void aProbeWithNoServiceSaysNoneAndMakesNothing()
    {
#ifndef Q_OS_LINUX
        QSKIP("a bus address that nothing listens on says nothing about this computer's own password store");
#endif
        QTemporaryDir home;
        qputenv("HOME", home.path().toUtf8());
        qputenv("XDG_DATA_HOME", home.filePath("data").toUtf8());
        std::unique_ptr<jd::SecretStore> s = jd::makeSystemSecretStore(QStringLiteral("unix:path=%1/nothing-here").arg(home.path()));
        QCOMPARE(s->probe(), jd::StoreProbe::None);
        QCOMPARE(s->readMany({"a", "b"}).at(1).error, SecretError::NoStoreAvailable);
        QVERIFY(QDir(home.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty());
    }
    void aProbeOfAServiceWithNoCollectionNeverMakesOne()
    {
#ifndef Q_OS_LINUX
        QSKIP("the system store of this computer is not run by the tests");
#else
        KeyringFixture fx;
        if (!fx.canRun()) QSKIP("dbus-daemon and gnome-keyring-daemon are needed for this test");
        QVERIFY2(fx.start(false), qPrintable(fx.problem));   // the bus only: the service starts on the first call, with no keyring
        std::unique_ptr<jd::SecretStore> s = jd::makeSystemSecretStore(fx.address);
        const jd::StoreProbe p = s->probe();
        QVERIFY2(p == jd::StoreProbe::Locked || p == jd::StoreProbe::None, "no collection means locked (a use would ask) or none");
        QVERIFY2(!fx.keyringFilesExist(), "the probe made a keyring");
        s.reset();
        QVERIFY2(fx.stopAndFindLeftovers().isEmpty(), "a process of the fixture is still running");
#endif
    }
    void aCollectionMadeAfterAPromptIsFoundInThePromptsAnswer()
    {
#ifndef JD_HAVE_DBUS
        QSKIP("the Secret Service is not part of this build");
#else
        // CreateCollection answers "/" when it needs a prompt; the collection's path is in the prompt's Completed result
        const QDBusVariant made{QVariant::fromValue(QDBusObjectPath(QStringLiteral("/org/freedesktop/secrets/collection/jeffdrive")))};
        QCOMPARE(jd::collectionAfterCreate(QStringLiteral("/"), made), QString("/org/freedesktop/secrets/collection/jeffdrive"));
        QCOMPARE(jd::collectionAfterCreate(QString(), made), QString("/org/freedesktop/secrets/collection/jeffdrive"));
        // with no prompt the call itself names it
        QCOMPARE(jd::collectionAfterCreate(QStringLiteral("/org/freedesktop/secrets/collection/c1"), QDBusVariant(QVariant::fromValue(QDBusObjectPath(QStringLiteral("/"))))),
                 QString("/org/freedesktop/secrets/collection/c1"));
        // neither names one: there is none (a dismissed prompt answers an empty path)
        QCOMPARE(jd::collectionAfterCreate(QStringLiteral("/"), QDBusVariant(QVariant::fromValue(QDBusObjectPath(QStringLiteral("/"))))), QString());
        QCOMPARE(jd::collectionAfterCreate(QStringLiteral("/"), QDBusVariant(QString())), QString());
#endif
    }
    void aBatchReadOfAMemoryStoreAnswersForEveryName()
    {
        jd::MemorySecretStore s;
        s.write("a", "1");
        auto got = s.readMany({"a", "b"});
        QCOMPARE(got.size(), size_t(2));
        QVERIFY(got[0].found);
        QVERIFY(!got[1].found);
        for (SecretError e : {SecretError::NoStoreAvailable, SecretError::Denied}) {   // a refusal is the answer for the whole batch
            s.failWith(e);
            got = s.readMany({"a", "b", "c"});
            QCOMPARE(got.size(), size_t(3));
            for (const jd::SecretRead &r : got) QCOMPARE(r.error, e);
        }
        s.failWith(SecretError::None);
        QCOMPARE(s.probe(), jd::StoreProbe::Available);
        s.failWith(SecretError::Denied);
        QCOMPARE(s.probe(), jd::StoreProbe::Locked);
        s.failWith(SecretError::NoStoreAvailable);
        QCOMPARE(s.probe(), jd::StoreProbe::None);
    }
};

JD_TEST(SecretStoreTests);
#include "secretstore_test.moc"
