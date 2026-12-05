#include "testmain.h"

#include "autostart.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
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
        // a program that is gone is skipped by the session: TryExec names the same path (a plain string value, so nothing is quoted)
        QCOMPARE(valueOf(text, "TryExec"), program);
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
    void tryExecNamesTheSameProgramEscapedAsAFileValue()
    {
        for (const QString &p : QStringList({"/opt/Jeff Drive/jeffdrive", "/tmp/back\\slash/jd", "/opt/jeffdrive/bin/jeffdrive"})) {
            const QByteArray entry = jd::desktopEntryText(p).toUtf8();
            const QString exec = valueOf(entry, "Exec");
            QCOMPARE(jd::desktopExecWords(exec).first(), p);
            QString expect = p;
            expect.replace("\\", "\\\\");
            QCOMPARE(valueOf(entry, "TryExec"), expect);
        }
    }
    void anAppImageIsRecordedByItsOwnFile()
    {
        QTemporaryDir tmp;
        const QString image = tmp.filePath("My Apps/JeffDrive-1.0-x86_64.AppImage");
        QVERIFY(QDir().mkpath(QFileInfo(image).path()));
        QFile f(image);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        const QString inside = "/tmp/.mount_JeffDrXYZ/usr/bin/jeffdrive";   // (what Qt reports from inside the mount)
        QProcessEnvironment env;
        env.insert("APPIMAGE", image);
        QCOMPARE(jd::autostartProgram(inside, env), image);
        env.insert("APPIMAGE", tmp.filePath("gone.AppImage"));   // named but not there: not trusted
        QCOMPARE(jd::autostartProgram(inside, env), inside);
        env.insert("APPIMAGE", QString());
        QCOMPARE(jd::autostartProgram(inside, env), inside);
        QCOMPARE(jd::autostartProgram(inside, QProcessEnvironment()), inside);
    }
    void aPackageLinkIsFollowedToTheInstalledProgram()
    {
        QTemporaryDir tmp;
        const QString real = tmp.filePath("opt/jeffdrive/bin/jeffdrive");
        QVERIFY(QDir().mkpath(QFileInfo(real).path()));
        QFile f(real);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        QVERIFY(QDir().mkpath(tmp.filePath("usr/bin")));
        QVERIFY(QFile::link(real, tmp.filePath("usr/bin/jeffdrive")));
        const QString want = QFileInfo(real).canonicalFilePath();   // (the temporary folder may itself be reached through a link)
        QCOMPARE(jd::autostartProgram(tmp.filePath("usr/bin/jeffdrive"), QProcessEnvironment()), want);
        QCOMPARE(jd::autostartProgram(real, QProcessEnvironment()), want);
        QCOMPARE(jd::autostartProgram("/not/there/jeffdrive", QProcessEnvironment()), QString("/not/there/jeffdrive"));   // (nothing to follow)
    }
    void aSnapGetsNoEntryOfTheHome()
    {
        QProcessEnvironment env;
        env.insert("SNAP", "/snap/jeffdrive/12");
        QVERIFY(jd::autostartProgram("/snap/jeffdrive/12/bin/jeffdrive", env).isEmpty());
        env.insert("APPIMAGE", "/bin/sh");   // (a snap is a snap whatever else is set)
        QVERIFY(jd::autostartProgram("/snap/jeffdrive/12/bin/jeffdrive", env).isEmpty());
        env.insert("SNAP", QString());   // (empty counts as not set)
        QVERIFY(!jd::autostartProgram("/opt/jd/jeffdrive", env).isEmpty());
        QTemporaryDir tmp;
        EnvGuard config("XDG_CONFIG_HOME", tmp.filePath("xdg").toUtf8());
        EnvGuard snap("SNAP", "/snap/jeffdrive/12");
        auto a = jd::makeSystemAutostart();
        QVERIFY(!a->available());   // (the page then hides the choice, as it does where there is no code for the system)
        QVERIFY(!a->enabled());
        QString error;
        QVERIFY(!a->setEnabled(true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!QFileInfo::exists(tmp.filePath("xdg/autostart")));
    }
    void theSystemOneRecordsTheAppImage()
    {
        QTemporaryDir tmp;
        const QString image = tmp.filePath("JeffDrive.AppImage");
        QFile f(image);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        EnvGuard config("XDG_CONFIG_HOME", tmp.filePath("xdg").toUtf8());
        EnvGuard snap("SNAP", QByteArray());
        EnvGuard app("APPIMAGE", image.toUtf8());
        auto a = jd::makeSystemAutostart();
        QVERIFY(a->setEnabled(true));
        const QByteArray text = readAll(tmp.filePath("xdg/autostart/jeffdrive.desktop"));
        QCOMPARE(jd::desktopExecWords(valueOf(text, "Exec")), QStringList({image, "--background"}));
        QCOMPARE(valueOf(text, "TryExec"), image);
    }
    void anOlderEntryWithAStalePathIsCorrectedAtStart()
    {
        QTemporaryDir tmp;
        const QString folder = tmp.filePath("autostart");
        QVERIFY(QDir().mkpath(folder));
        const QString file = folder + "/jeffdrive.desktop";
        QFile f(file);   // as the first build wrote it: no TryExec, a path that is gone
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[Desktop Entry]\nType=Application\nVersion=1.0\nName=JeffDrive\nExec=/tmp/.mount_Old/usr/bin/jeffdrive --background\nTerminal=false\nX-GNOME-Autostart-enabled=true\n");
        f.close();
        auto a = jd::makeDesktopEntryAutostart(folder, "/opt/jeffdrive/bin/jeffdrive");
        a->refresh();
        QCOMPARE(readAll(file), jd::desktopEntryText("/opt/jeffdrive/bin/jeffdrive").toUtf8());
        QVERIFY(a->enabled());
        // already right: left alone (not rewritten)
        QVERIFY(QFile::setPermissions(file, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup));   // (a mark a rewrite would remove)
        a->refresh();
        QVERIFY(QFileInfo(file).permissions().testFlag(QFile::ReadGroup));
        // no entry: refresh makes none (the person has it off)
        QVERIFY(a->setEnabled(false));
        a->refresh();
        QVERIFY(!a->enabled());
    }
    void refreshRepairsOnlyThePathsAndKeepsEverythingElse()
    {
        QTemporaryDir tmp;
        const QString folder = tmp.filePath("autostart");
        QVERIFY(QDir().mkpath(folder));
        const QString file = folder + "/jeffdrive.desktop";
        const QByteArray before =
            "# the person's own file\n[Desktop Entry]\nType=Application\nName=JeffDrive\nName[de]=Meins\nExec=/gone/jeffdrive --background --extra\n"
            "Hidden=true\nX-GNOME-Autostart-enabled=false\nX-Custom-Key=kept\nX-GNOME-Autostart-Delay=30\n\n[Desktop Action more]\nName=More\nExec=/gone/other\n";
        const auto put = [&](const QByteArray &text) {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(text);
        };
        put(before);
        auto a = jd::makeDesktopEntryAutostart(folder, "/opt/Jeff Drive/jeffdrive");
        a->refresh();
        const QByteArray after = readAll(file);
        QCOMPARE(jd::desktopExecWords(valueOf(after, "Exec")), QStringList({"/opt/Jeff Drive/jeffdrive", "--background", "--extra"}));
        QCOMPARE(valueOf(after, "TryExec"), QString("/opt/Jeff Drive/jeffdrive"));
        // every other line is as found, in the same order (the other group's Exec too)
        const auto others = [](const QByteArray &t) {
            QStringList out;
            for (const QString &l : QString::fromUtf8(t).split('\n'))
                if (!l.startsWith("TryExec=") && !(l.startsWith("Exec=") && !l.contains("/gone/other"))) out << l;
            return out;
        };
        QCOMPARE(others(after), others(before));
        QVERIFY(after.contains("Hidden=true\n"));
        QVERIFY(after.contains("X-GNOME-Autostart-enabled=false\n"));
        const QByteArray again = readAll(file);
        a->refresh();
        QCOMPARE(readAll(file), again);   // (settled)
        // not a desktop entry, or empty: left alone
        for (const QByteArray &odd : {QByteArray("just some text\nExec=/x\n"), QByteArray()}) {
            put(odd);
            a->refresh();
            QCOMPARE(readAll(file), odd);
        }
    }
    void anEntryTheDesktopSwitchedOffReadsAsOffAndTurningItOnClearsTheMarks()
    {
        QTemporaryDir tmp;
        const QString folder = tmp.filePath("autostart");
        QVERIFY(QDir().mkpath(folder));
        const QString file = folder + "/jeffdrive.desktop";
        const QString program = "/opt/jeffdrive/bin/jeffdrive";
        auto a = jd::makeDesktopEntryAutostart(folder, program);
        const QList<QPair<QByteArray, bool>> cases = {{"Hidden=true\n", false},
                                                      {"X-GNOME-Autostart-enabled=false\n", false},
                                                      {"Hidden=false\nX-GNOME-Autostart-enabled=true\n", true},
                                                      {"X-Custom=1\n", true}};
        for (const auto &c : cases) {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[Desktop Entry]\nType=Application\nName=JeffDrive\nExec=/gone/jd --background\n" + c.first);
            f.close();
            QCOMPARE(a->enabled(), c.second);
            QVERIFY(a->setEnabled(true));
            QVERIFY(a->enabled());
            const QByteArray text = readAll(file);
            QVERIFY(!text.contains("Hidden=true"));
            QVERIFY(!text.contains("X-GNOME-Autostart-enabled=false"));
            QCOMPARE(jd::desktopExecWords(valueOf(text, "Exec")), QStringList({program, "--background"}));
            QCOMPARE(valueOf(text, "TryExec"), program);
            if (c.first == "X-Custom=1\n") QVERIFY(text.contains("X-Custom=1\n"));
        }
    }
    void turningItOffRemovesAnEntryWhateverPathItHolds()
    {
        QTemporaryDir tmp;
        const QString folder = tmp.filePath("autostart");
        QVERIFY(QDir().mkpath(folder));
        QFile f(folder + "/jeffdrive.desktop");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[Desktop Entry]\nType=Application\nName=JeffDrive\nExec=\"/gone/Old Place/jeffdrive\" --background\nTryExec=/gone/Old Place/jeffdrive\n");
        f.close();
        auto a = jd::makeDesktopEntryAutostart(folder, "/opt/jeffdrive/bin/jeffdrive");
        QVERIFY(a->enabled());
        QVERIFY(a->setEnabled(false));
        QVERIFY(!QFileInfo::exists(f.fileName()));
    }
    void theSystemOneWritesUnderTheConfigurationFolder()
    {
        QTemporaryDir tmp;
        EnvGuard config("XDG_CONFIG_HOME", tmp.filePath("xdg").toUtf8());
        EnvGuard home("HOME", tmp.filePath("home").toUtf8());
        EnvGuard snap("SNAP", QByteArray());
        EnvGuard app("APPIMAGE", QByteArray());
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
