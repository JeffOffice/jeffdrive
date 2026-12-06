#include "testmain.h"

#include "realhome.h"
#include "setupmodel.h"
#include "singleinstance.h"
#include "synccontroller.h"

#include <QDir>
#include <QTemporaryDir>
#include <QTest>

namespace {

// Sets an environment variable (or removes it, for a null value) for one test and puts it back.
struct EnvGuard {
    QByteArray name, old;
    bool had;
    EnvGuard(const char *n, const char *value) : name(n), old(qgetenv(n)), had(qEnvironmentVariableIsSet(n))
    {
        if (value) qputenv(n, value);
        else qunsetenv(n);
    }
    ~EnvGuard()
    {
        if (had) qputenv(name, old);
        else qunsetenv(name);
    }
};

} // namespace

class RealHomeTests : public QObject {
    Q_OBJECT
    QTemporaryDir dir;

    QString path(const char *name) const { return dir.filePath(QLatin1String(name)); }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(dir.isValid());
        QVERIFY(QDir().mkpath(path("real")));
        QVERIFY(QDir().mkpath(path("snaphome/snap/jeffdrive/x1")));
    }

    void withoutSnapNothingChanges()
    {
        EnvGuard snap("SNAP", nullptr), real("SNAP_REAL_HOME", path("real").toUtf8());
        QCOMPARE(jd::realHomeFolder(), QDir::homePath());
        QCOMPARE(jd::SingleInstance::defaultKey(), jd::SingleInstance::defaultKey());
    }

    void inASnapTheRealHomeIsUsed()
    {
        EnvGuard snap("SNAP", "/snap/jeffdrive/12"), real("SNAP_REAL_HOME", path("real").toUtf8());
        QCOMPARE(jd::realHomeFolder(), QDir::cleanPath(path("real")));
    }

    void aBadRealHomeFallsBack()
    {
        EnvGuard snap("SNAP", "/snap/jeffdrive/12");
        for (const QByteArray &bad : {QByteArray(), QByteArray("relative/home"), QByteArray(path("nothere").toUtf8())}) {
            EnvGuard real("SNAP_REAL_HOME", bad.constData());
            QCOMPARE(jd::realHomeFolder(), QDir::homePath());
        }
        EnvGuard none("SNAP_REAL_HOME", nullptr);
        QCOMPARE(jd::realHomeFolder(), QDir::homePath());
    }

    void theRealHomeVariableIsIgnoredOutsideASnap()
    {
        EnvGuard snap("SNAP", ""), real("SNAP_REAL_HOME", path("real").toUtf8());   // (empty counts as not set)
        QCOMPARE(jd::realHomeFolder(), QDir::homePath());
    }

    void theSingleInstanceKeyDoesNotChangeWithTheSnapRevision()
    {
        EnvGuard real("SNAP_REAL_HOME", path("real").toUtf8()), snap("SNAP", "/snap/jeffdrive/12");
        const QByteArray home = qgetenv("HOME");
        qputenv("HOME", path("snaphome/snap/jeffdrive/x1").toUtf8());
        const QString first = jd::SingleInstance::defaultKey();
        qputenv("HOME", path("snaphome/snap/jeffdrive/x2").toUtf8());
        const QString second = jd::SingleInstance::defaultKey();
        qputenv("HOME", home);
        QCOMPARE(first, second);
        // and it is the key of a program outside a snap whose home is that folder
        EnvGuard off("SNAP", nullptr);
        qputenv("HOME", path("real").toUtf8());
        const QString plain = jd::SingleInstance::defaultKey();
        qputenv("HOME", home);
        QCOMPARE(first, plain);
    }

    void theDemoFolderIsInTheRealHome()
    {
        EnvGuard snap("SNAP", "/snap/jeffdrive/12"), real("SNAP_REAL_HOME", path("real").toUtf8());
        jd::SyncController c;
        QVERIFY(c.applyDemoState(QStringLiteral("uptodate")));
        QCOMPARE(c.folder(), QDir::cleanPath(path("real")) + "/JeffDrive");
    }

    void setupOffersAFolderInTheRealHomeAndRefusesTheRealHomeItself()
    {
        EnvGuard snap("SNAP", "/snap/jeffdrive/12"), real("SNAP_REAL_HOME", path("real").toUtf8());
        jd::SetupModel::Services s;   // (no homeFolder: the model asks for the person's home itself)
        s.stateFolder = path("state");
        s.hostName = "Desktop";
        jd::SetupModel m(s);
        const QString home = QDir::cleanPath(path("real"));
        QCOMPARE(m.defaultFolder(), home + "/JeffDrive");
        QCOMPARE(m.folder(), home + "/JeffDrive");
        m.setFolder(home);
        const auto c = m.folderCheck();
        QVERIFY(!c.ok);
        QCOMPARE(c.problem, QString("That is your home folder. Choose a folder inside it, or make a new one."));
        m.setFolder(path("snaphome/snap/jeffdrive/x1"));
        QVERIFY(m.folderCheck().problem != QString("That is your home folder. Choose a folder inside it, or make a new one."));
    }

    void setupWithoutASnapUsesTheHomeFolder()
    {
        EnvGuard snap("SNAP", nullptr), real("SNAP_REAL_HOME", path("real").toUtf8());
        jd::SetupModel::Services s;
        s.stateFolder = path("state");
        s.hostName = "Desktop";
        jd::SetupModel m(s);
        QCOMPARE(m.defaultFolder(), QDir::cleanPath(QDir::homePath()) + "/JeffDrive");
    }
};

JD_TEST(RealHomeTests);
#include "realhome_test.moc"
