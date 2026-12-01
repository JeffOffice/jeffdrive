#include "testmain.h"

#include "autostart.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#ifdef JD_AUTOSTART_DESKTOP_ENTRY

namespace {

QByteArray readAll(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// The value of `key` in the entry file's one group (empty when it is missing).
QString valueOf(const QByteArray &file, const QString &key)
{
    for (const QString &line : QString::fromUtf8(file).split(QLatin1Char('\n')))
        if (line.startsWith(key + QLatin1Char('='))) return line.mid(key.size() + 1);
    return QString();
}

// Sets an environment variable for one test and puts it back.
struct EnvGuard {
    QByteArray name, old;
    bool had;
    EnvGuard(const char *n, const QByteArray &value) : name(n), old(qgetenv(n)), had(qEnvironmentVariableIsSet(n)) { qputenv(n, value); }
    ~EnvGuard()
    {
        if (had) qputenv(name, old);
        else qunsetenv(name);
    }
};

} // namespace

class AutostartTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theEntryIsWrittenValidAndRemoved()
    {
        QTemporaryDir tmp;
        const QString folder = tmp.filePath("config home/autostart");   // (it does not exist yet)
        const QString program = tmp.filePath("My Programs/Jeff Drive/jeffdrive");
        auto a = jd::makeDesktopEntryAutostart(folder, program);
        QVERIFY(a->available());
        QVERIFY(!a->enabled());
        QString error;
        QVERIFY2(a->setEnabled(true, &error), qPrintable(error));
        QVERIFY(a->enabled());
        const QString file = folder + "/jeffdrive.desktop";
        QVERIFY(QFileInfo(file).isFile());
        const QByteArray text = readAll(file);
        QVERIFY(text.startsWith("[Desktop Entry]\n"));
        QCOMPARE(valueOf(text, "Type"), QString("Application"));
        QCOMPARE(valueOf(text, "Name"), QString("JeffDrive"));
        QCOMPARE(valueOf(text, "Terminal"), QString("false"));
        QVERIFY(!text.contains('\r'));
        // the program is started by its whole path, as one word, with the argument that keeps the window shut
        QCOMPARE(jd::desktopExecWords(valueOf(text, "Exec")), QStringList({program, "--background"}));
        const QString validator = QStandardPaths::findExecutable("desktop-file-validate");
        if (!validator.isEmpty()) {
            QProcess p;
            p.start(validator, {file});
            QVERIFY(p.waitForFinished(20000));
            QVERIFY2(p.exitCode() == 0, p.readAllStandardOutput() + p.readAllStandardError());
        }
        QVERIFY(a->setEnabled(false, &error));
        QVERIFY(!a->enabled());
        QVERIFY(!QFileInfo::exists(file));
        QVERIFY(a->setEnabled(false, &error));   // (already gone is not an error)
    }
    void aHardPathSurvivesTheExecLine()
    {
        const QStringList paths = {"/opt/Jeff Drive/jeffdrive", "/home/o'brien/\"quoted\"/jd", "/tmp/$HOME/`x`/jd", "/tmp/back\\slash/jd", "/tmp/100%/jd",
                                   "/tmp/tab\there/jd", "/tmp/plain/jd", "/tmp/a;b&c|d/jd"};
        for (const QString &p : paths) {
            const QString entry = jd::desktopEntryText(p);
            QCOMPARE(jd::desktopExecWords(valueOf(entry.toUtf8(), "Exec")), QStringList({p, "--background"}));
        }
        QCOMPARE(jd::desktopExecWord("/plain/path"), QString("/plain/path"));   // (nothing to quote: nothing quoted)
        QVERIFY(jd::desktopExecWords("\"unclosed").isEmpty());
    }
    void theCheckFollowsTheFileOnDisk()
    {
        QTemporaryDir tmp;
        const QString folder = tmp.filePath("autostart");
        auto a = jd::makeDesktopEntryAutostart(folder, "/opt/jd/jeffdrive");
        QVERIFY(!a->enabled());
        QVERIFY(QDir().mkpath(folder));
        QFile f(folder + "/jeffdrive.desktop");   // put there by something else
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[Desktop Entry]\nType=Application\nName=JeffDrive\nExec=/elsewhere\n");
        f.close();
        QVERIFY(a->enabled());
        QVERIFY(QFile::remove(f.fileName()));   // removed by something else
        QVERIFY(!a->enabled());
    }
    void aFolderThatCannotBeMadeGivesAReason()
    {
        QTemporaryDir tmp;
        QFile blocker(tmp.filePath("not-a-folder"));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        auto a = jd::makeDesktopEntryAutostart(tmp.filePath("not-a-folder/autostart"), "/opt/jd/jeffdrive");
        QString error;
        QVERIFY(!a->setEnabled(true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!a->enabled());
    }
    void theSystemOneWritesUnderTheConfigurationFolder()
    {
        QTemporaryDir tmp;
        EnvGuard config("XDG_CONFIG_HOME", tmp.filePath("xdg").toUtf8());
        EnvGuard home("HOME", tmp.filePath("home").toUtf8());
        QCOMPARE(jd::defaultAutostartFolder(), tmp.filePath("xdg/autostart"));
        auto a = jd::makeSystemAutostart();
        QVERIFY(a->available());
        QVERIFY(a->setEnabled(true));
        QVERIFY(QFileInfo(tmp.filePath("xdg/autostart/jeffdrive.desktop")).isFile());
        QVERIFY(a->setEnabled(false));
        EnvGuard none("XDG_CONFIG_HOME", QByteArray());   // (empty counts as not set)
        QCOMPARE(jd::defaultAutostartFolder(), tmp.filePath("home/.config/autostart"));
    }
};

JD_TEST(AutostartTests);

#else

class AutostartTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void thisSystemSaysNotAvailable()
    {
        auto a = jd::makeSystemAutostart();
        QVERIFY(!a->available());
        QVERIFY(!a->enabled());
        QString error;
        QVERIFY(!a->setEnabled(true, &error));
        QVERIFY(!error.isEmpty());
    }
};

JD_TEST(AutostartTests);

#endif

#include "autostart_test.moc"
