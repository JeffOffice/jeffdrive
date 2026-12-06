#include "testmain.h"

#include "autostart.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QSettings>
#include <QTest>
#include <QUuid>

#ifdef JD_AUTOSTART_REGISTRY
#include <windows.h>

#include <string>
#endif


// The text and bytes Windows keeps for the sign-in start, tested on every system (the registry code that uses them is Windows only).
class AutostartRunValueTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theCommandQuotesTheWholePathWithBackslashes()
    {
        QCOMPARE(jd::runCommand("C:/Program Files/Jeff Drive/JeffDrive.exe"), QString("\"C:\\Program Files\\Jeff Drive\\JeffDrive.exe\" --background"));
        QCOMPARE(jd::runCommand("C:\\plain\\JeffDrive.exe"), QString("\"C:\\plain\\JeffDrive.exe\" --background"));   // (quoted even when it need not be)
        for (const QString &p : QStringList({"C:/Users/o'brien/AppData/Local/Programs/JeffDrive/JeffDrive.exe", "D:/100% real/a;b&c/JeffDrive.exe"}))
            QCOMPARE(jd::runCommandWords(jd::runCommand(p)), QStringList({QString(p).replace('/', '\\'), "--background"}));
    }
    void wordsAreSplitTheWayTheSystemSplitsThem()
    {
        QCOMPARE(jd::runCommandWords("\"C:\\a b\\x.exe\" --background --extra"), QStringList({"C:\\a b\\x.exe", "--background", "--extra"}));
        QCOMPARE(jd::runCommandWords("C:\\x.exe   --background"), QStringList({"C:\\x.exe", "--background"}));
        QCOMPARE(jd::runCommandWords("\"\"  x"), QStringList({"", "x"}));
        QVERIFY(jd::runCommandWords("\"C:\\unclosed.exe --background").isEmpty());
        QVERIFY(jd::runCommandWords(QString()).isEmpty());
        QVERIFY(jd::runCommandWords("   ").isEmpty());
    }
    void aMendedCommandChangesOnlyTheProgram()
    {
        const QString program = "C:/Apps/Jeff Drive/JeffDrive.exe";
        const QString right = jd::runCommand(program);
        QCOMPARE(jd::mendedRunCommand(right, program), right);
        QCOMPARE(jd::mendedRunCommand("\"C:\\gone\\JeffDrive.exe\" --background --extra", program), QString("\"C:\\Apps\\Jeff Drive\\JeffDrive.exe\" --background --extra"));
        QCOMPARE(jd::mendedRunCommand("C:\\gone\\JeffDrive.exe", program), QString("\"C:\\Apps\\Jeff Drive\\JeffDrive.exe\""));   // (no argument was there: none is added)
        // the same file written another way is the same program: left as found
        const QString other = "\"c:\\APPS\\jeff drive\\jeffdrive.EXE\" --background";
        QCOMPARE(jd::mendedRunCommand(other, program), other);
        const QString forward = "\"C:/Apps/Jeff Drive/JeffDrive.exe\" --background";
        QCOMPARE(jd::mendedRunCommand(forward, program), forward);
        // nothing to keep: a whole command
        QCOMPARE(jd::mendedRunCommand(QString(), program), right);
        QCOMPARE(jd::mendedRunCommand("\"unclosed", program), right);
    }
    void theStartupAppsMarkIsReadFromTheFirstByte()
    {
        const auto value = [](int first) {
            QByteArray v(12, '\0');
            v[0] = char(first);
            return v;
        };
        for (const int on : {2, 6, 10}) QVERIFY2(!jd::startupApprovedOff(value(on)), qPrintable(QString::number(on)));
        for (const int off : {1, 3, 7}) QVERIFY2(jd::startupApprovedOff(value(off)), qPrintable(QString::number(off)));
        QByteArray stamped = QByteArray::fromHex("03000000f0a7f4b8b053d701");   // (as Task Manager wrote it: 3, then the time it was turned off)
        QVERIFY(jd::startupApprovedOff(stamped));
        QVERIFY(!jd::startupApprovedOff(QByteArray()));   // (too short to say: not off)
        QVERIFY(!jd::startupApprovedOff(QByteArray(3, '\x03')));
        QCOMPARE(jd::startupApprovedOn(), QByteArray::fromHex("020000000000000000000000"));
        QVERIFY(!jd::startupApprovedOff(jd::startupApprovedOn()));
    }
};

JD_TEST(AutostartRunValueTests);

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
    void aRunKeptApartLeavesAnEntryWithAnotherPathAlone()
    {
        QTemporaryDir tmp;
        EnvGuard config("XDG_CONFIG_HOME", tmp.filePath("xdg").toUtf8());
        EnvGuard snap("SNAP", QByteArray());
        EnvGuard app("APPIMAGE", QByteArray());
        QVERIFY(QDir().mkpath(tmp.filePath("xdg/autostart")));
        const QString file = tmp.filePath("xdg/autostart/jeffdrive.desktop");
        const QByteArray other = jd::desktopEntryText("/elsewhere/jeffdrive").toUtf8();
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(other);
        f.close();
        auto a = jd::makeAutostartForRun(true);
        a->refresh();
        QVERIFY(a->available());
        QVERIFY(!a->enabled());   // (the entry on disk is not read)
        QVERIFY(a->setEnabled(true));
        QVERIFY(a->enabled());
        QVERIFY(a->setEnabled(false));
        QCOMPARE(readAll(file), other);
        // and a run that is not kept apart is the system's one, which does repair the path
        auto real = jd::makeAutostartForRun(false);
        real->refresh();
        QVERIFY(readAll(file) != other);
    }
};

JD_TEST(AutostartTests);

#elif defined(JD_AUTOSTART_REGISTRY)

namespace {

const QString kRunKey = "HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t kApprovedSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

// The off switch's value is binary, which QSettings cannot write as the bytes it is given: these go to the registry by the system's own calls.
bool setApprovedBytes(const QString &name, const QByteArray &bytes)
{
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kApprovedSubKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    const bool ok = RegSetValueExW(k, name.toStdWString().c_str(), 0, REG_BINARY, reinterpret_cast<const BYTE *>(bytes.constData()), DWORD(bytes.size())) == ERROR_SUCCESS;
    RegCloseKey(k);
    return ok;
}
// The bytes of the value and whether it is a binary one; false when it is not there.
bool getApprovedBytes(const QString &name, QByteArray *bytes)
{
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedSubKey, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &k) != ERROR_SUCCESS) return false;
    DWORD type = 0, size = 0;
    const std::wstring n = name.toStdWString();
    bool ok = RegQueryValueExW(k, n.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS && type == REG_BINARY;
    if (ok) {
        bytes->resize(qsizetype(size));
        ok = RegQueryValueExW(k, n.c_str(), nullptr, &type, reinterpret_cast<BYTE *>(bytes->data()), &size) == ERROR_SUCCESS;
    }
    RegCloseKey(k);
    return ok;
}
void removeApproved(const QString &name)
{
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedSubKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    RegDeleteValueW(k, name.toStdWString().c_str());
    RegCloseKey(k);
}

// A value name of this test's own, never "JeffDrive": the person's real sign-in entry and off switch are never read or written. Whatever
// the test leaves behind (even when it fails half way) is removed when the object goes.
struct TestName {
    QString name = "JeffDrive-test-" + QUuid::createUuid().toString(QUuid::Id128);
    ~TestName()
    {
        QSettings(kRunKey, QSettings::NativeFormat).remove(name);
        removeApproved(name);
    }
    QVariant run() const { return QSettings(kRunKey, QSettings::NativeFormat).value(name); }
    void setRun(const QString &text) const { QSettings(kRunKey, QSettings::NativeFormat).setValue(name, text); }
    bool hasApproved() const
    {
        QByteArray b;
        return getApprovedBytes(name, &b);
    }
    QByteArray approved() const
    {
        QByteArray b;
        getApprovedBytes(name, &b);
        return b;
    }
    void setApproved(const QByteArray &bytes) const { QVERIFY(setApprovedBytes(name, bytes)); }
};

} // namespace

class AutostartTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theValueIsWrittenAndRemoved()
    {
        TestName t;
        const QString program = "C:/Program Files/Jeff Drive/JeffDrive.exe";
        auto a = jd::makeRegistryAutostart(t.name, program);
        QVERIFY(a->available());
        QVERIFY(!a->enabled());
        QVERIFY(!t.run().isValid());
        QString error;
        QVERIFY2(a->setEnabled(true, &error), qPrintable(error));
        QVERIFY(a->enabled());
        // one string value: the whole path in quotes, and the argument that keeps the window shut
        QCOMPARE(t.run().metaType().id(), int(QMetaType::QString));
        QCOMPARE(t.run().toString(), QString("\"C:\\Program Files\\Jeff Drive\\JeffDrive.exe\" --background"));
        QVERIFY(!t.hasApproved());   // (nothing is written in the person's startup list when the person never switched it)
        QVERIFY(a->setEnabled(true, &error));   // (again: no change)
        QCOMPARE(t.run().toString(), jd::runCommand(program));
        QVERIFY(a->setEnabled(false, &error));
        QVERIFY(!a->enabled());
        QVERIFY(!t.run().isValid());
        QVERIFY(a->setEnabled(false, &error));   // (already gone is not an error)
    }
    void theCheckFollowsTheRegistryAsItIsNow()
    {
        TestName t;
        auto a = jd::makeRegistryAutostart(t.name, "C:/jd/JeffDrive.exe");
        QVERIFY(!a->enabled());
        t.setRun("\"C:\\elsewhere\\JeffDrive.exe\"");   // put there by something else
        QVERIFY(a->enabled());
        QSettings(kRunKey, QSettings::NativeFormat).remove(t.name);   // removed by something else
        QVERIFY(!a->enabled());
    }
    void anItemTheUserSwitchedOffReadsAsOffAndTurningItOnTurnsItOnThere()
    {
        TestName t;
        const QString program = "C:/jd/JeffDrive.exe";
        auto a = jd::makeRegistryAutostart(t.name, program);
        const QList<QPair<QByteArray, bool>> cases = {{QByteArray::fromHex("03000000f0a7f4b8b053d701"), false},
                                                      {QByteArray::fromHex("010000000000000000000000"), false},
                                                      {QByteArray::fromHex("020000000000000000000000"), true},
                                                      {QByteArray::fromHex("060000000000000000000000"), true}};
        for (const auto &c : cases) {
            t.setRun("\"C:\\gone\\JeffDrive.exe\" --background");
            t.setApproved(c.first);
            QCOMPARE(a->enabled(), c.second);
            QVERIFY(a->setEnabled(true));
            QVERIFY(a->enabled());
            QCOMPARE(t.run().toString(), jd::runCommand(program));
            QVERIFY(!jd::startupApprovedOff(t.approved()));
            if (c.second) QCOMPARE(t.approved(), c.first);   // (a mark that says on is left as found)
            else QCOMPARE(t.approved(), jd::startupApprovedOn());
        }
        // the list gone entirely (or its value): on, as Windows reads a missing value
        removeApproved(t.name);
        QVERIFY(a->enabled());
    }
    void anOffSwitchWithNoRunValueIsNotAnEntry()
    {
        TestName t;
        auto a = jd::makeRegistryAutostart(t.name, "C:/jd/JeffDrive.exe");
        t.setApproved(QByteArray::fromHex("03000000f0a7f4b8b053d701"));
        QVERIFY(!a->enabled());
        QVERIFY(a->setEnabled(true));   // (turning it on there too: the value comes back and the mark is cleared)
        QVERIFY(a->enabled());
        QVERIFY(!jd::startupApprovedOff(t.approved()));
    }
    void refreshRepairsOnlyTheProgramAndKeepsTheUsersChoices()
    {
        TestName t;
        const QString program = "C:/Apps/Jeff Drive/JeffDrive.exe";
        auto a = jd::makeRegistryAutostart(t.name, program);
        const QByteArray off = QByteArray::fromHex("03000000f0a7f4b8b053d701");
        t.setRun("\"C:\\gone\\JeffDrive.exe\" --background --extra");
        t.setApproved(off);
        a->refresh();
        QCOMPARE(t.run().toString(), QString("\"C:\\Apps\\Jeff Drive\\JeffDrive.exe\" --background --extra"));
        QCOMPARE(t.approved(), off);   // (the person's off switch is not overridden)
        QVERIFY(!a->enabled());
        // already right (the same file, written another way): not rewritten
        const QString other = "\"c:\\apps\\JEFF DRIVE\\jeffdrive.exe\" --background";
        t.setRun(other);
        a->refresh();
        QCOMPARE(t.run().toString(), other);
        // an unreadable one is made whole
        t.setRun("\"C:\\gone\\JeffDrive.exe --background");
        a->refresh();
        QCOMPARE(t.run().toString(), jd::runCommand(program));
        // no value: refresh makes none (the person has it off)
        QVERIFY(a->setEnabled(false));
        a->refresh();
        QVERIFY(!t.run().isValid());
        QVERIFY(!t.hasApproved());
    }
    void turningItOffRemovesTheValueWhateverPathItHoldsAndTheOffSwitchWithIt()
    {
        TestName t;
        auto a = jd::makeRegistryAutostart(t.name, "C:/jd/JeffDrive.exe");
        t.setRun("\"C:\\gone\\Old Place\\JeffDrive.exe\" --background");
        t.setApproved(QByteArray::fromHex("03000000f0a7f4b8b053d701"));
        QVERIFY(a->setEnabled(false));
        QVERIFY(!t.run().isValid());
        QVERIFY(!t.hasApproved());
    }
    void aValueOfAnotherNameIsNeverTouched()
    {
        TestName mine, theirs;
        mine.setRun("\"C:\\x\\a.exe\"");
        theirs.setRun("\"C:\\x\\b.exe\"");
        theirs.setApproved(QByteArray::fromHex("03000000f0a7f4b8b053d701"));
        auto a = jd::makeRegistryAutostart(mine.name, "C:/jd/JeffDrive.exe");
        a->refresh();
        QVERIFY(a->setEnabled(false));
        QCOMPARE(theirs.run().toString(), QString("\"C:\\x\\b.exe\""));
        QVERIFY(theirs.hasApproved());
    }
    void aRunKeptApartTouchesNothingInTheSignInList()
    {
        const auto snapshot = [] {
            QSettings s(kRunKey, QSettings::NativeFormat);   // (read only: the keys and values as they are, whatever they are)
            QMap<QString, QVariant> all;
            for (const QString &k : s.allKeys()) all.insert(k, s.value(k));
            return all;
        };
        const auto before = snapshot();
        auto a = jd::makeAutostartForRun(true);
        a->refresh();
        QVERIFY(a->available());
        QVERIFY(a->setEnabled(true));
        QVERIFY(a->enabled());
        QVERIFY(a->setEnabled(false));
        QVERIFY(!a->enabled());
        QCOMPARE(snapshot(), before);
    }
    void theSystemOneIsAvailableAndNamedForTheProgram()
    {
        auto a = jd::makeSystemAutostart();
        QVERIFY(a->available());   // (nothing else is asked of it: its value belongs to the person)
    }
};

JD_TEST(AutostartTests);

#elif defined(JD_AUTOSTART_LOGIN_ITEM)

class AutostartTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theSystemOneIsMadeAndOnlyAsked()
    {
        auto a = jd::makeSystemAutostart();   // (only the status is read: the person's list is never changed by a test)
        a->refresh();
        const bool on = a->enabled();
        QVERIFY(on || !on);
    }
    void aRunKeptApartNeverReachesTheService()
    {
        auto a = jd::makeAutostartForRun(true);
        QVERIFY(a->available());
        QVERIFY(!a->enabled());
        QVERIFY(a->setEnabled(true));
        QVERIFY(a->enabled());
        QVERIFY(a->setEnabled(false));
        QVERIFY(!a->enabled());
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

// The Mac's rules over the system's login-item service, tested on every system with a service of the test's own.
namespace {
class FakeLoginItems : public jd::LoginItemService {
public:
    bool available() const override { return usable; }
    jd::LoginItemStatus status() const override { return state; }
    bool registerItem(QString *why) override
    {
        ++registers;
        if (refuse) {
            if (why) *why = QStringLiteral("Operation not permitted");
            return false;
        }
        if (state == jd::LoginItemStatus::NotRegistered || state == jd::LoginItemStatus::NotFound) state = afterRegister;
        return true;
    }
    bool unregisterItem(QString *why) override
    {
        ++unregisters;
        if (refuse) {
            if (why) *why = QStringLiteral("Operation not permitted");
            return false;
        }
        state = jd::LoginItemStatus::NotRegistered;
        return true;
    }
    bool usable = true, refuse = false;
    jd::LoginItemStatus state = jd::LoginItemStatus::NotRegistered, afterRegister = jd::LoginItemStatus::Enabled;
    int registers = 0, unregisters = 0;
};
// A service the test keeps hold of (the one the program's object owns is a pointer into it).
class ForwardingItems : public jd::LoginItemService {
public:
    explicit ForwardingItems(FakeLoginItems *f) : m_f(f) {}
    bool available() const override { return m_f->available(); }
    jd::LoginItemStatus status() const override { return m_f->status(); }
    bool registerItem(QString *w) override { return m_f->registerItem(w); }
    bool unregisterItem(QString *w) override { return m_f->unregisterItem(w); }

private:
    FakeLoginItems *m_f;
};
} // namespace

class LoginItemAutostartTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void onlyEnabledReadsAsOn()
    {
        FakeLoginItems f;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        for (const auto s : {jd::LoginItemStatus::NotRegistered, jd::LoginItemStatus::RequiresApproval, jd::LoginItemStatus::NotFound}) {
            f.state = s;
            QVERIFY(!a->enabled());   // (the person's own off switch is RequiresApproval: off)
        }
        f.state = jd::LoginItemStatus::Enabled;
        QVERIFY(a->enabled());
    }
    void availabilityFollowsTheServiceAndItsStatusEachTime()
    {
        FakeLoginItems f;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        for (const auto s : {jd::LoginItemStatus::NotRegistered, jd::LoginItemStatus::Enabled, jd::LoginItemStatus::RequiresApproval}) {
            f.state = s;
            QVERIFY(a->available());
        }
        f.state = jd::LoginItemStatus::NotFound;   // (the system cannot find this program: the choice would not work)
        QVERIFY(!a->available());
        f.state = jd::LoginItemStatus::NotRegistered;   // (moved to Applications or signed later: asked again, not remembered)
        QVERIFY(a->available());
        f.usable = false;
        QVERIFY(!a->available());
    }
    void turningOnRegistersAndTurningOffUnregisters()
    {
        FakeLoginItems f;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        QString error;
        QVERIFY(a->setEnabled(true, &error));
        QVERIFY(error.isEmpty());
        QCOMPARE(f.registers, 1);
        QVERIFY(a->enabled());
        QVERIFY(a->setEnabled(true));   // (already on: nothing is asked of the system again)
        QCOMPARE(f.registers, 1);
        QVERIFY(a->setEnabled(false, &error));
        QCOMPARE(f.unregisters, 1);
        QVERIFY(!a->enabled());
        QVERIFY(a->setEnabled(false));   // (nothing there: nothing to take away)
        QCOMPARE(f.unregisters, 1);
    }
    void aRefusalIsTheSavedOrRemovedFailure()
    {
        FakeLoginItems f;
        f.refuse = true;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        QString error;
        QVERIFY(!a->setEnabled(true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!a->enabled());
        f.state = jd::LoginItemStatus::Enabled;
        error.clear();
        QVERIFY(!a->setEnabled(false, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(a->enabled());   // (still what the system says)
    }
    void aRequestWaitingForTheSystemsApprovalIsAFailureAndNotOn()
    {
        FakeLoginItems f;
        f.afterRegister = jd::LoginItemStatus::RequiresApproval;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        QString error;
        QVERIFY(!a->setEnabled(true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!a->enabled());
        // (the person switched it off in Login Items: turning it on here asks the system, which still holds it off)
        f.state = jd::LoginItemStatus::RequiresApproval;
        const int before = f.registers;
        error.clear();
        QVERIFY(!a->setEnabled(true, &error));
        QCOMPARE(f.registers, before + 1);
        QVERIFY(!error.isEmpty());
        QVERIFY(!a->enabled());
        QVERIFY(a->setEnabled(false));   // (and it can be taken out of the list)
        QCOMPARE(f.state, jd::LoginItemStatus::NotRegistered);
    }
    void aProgramTheSystemCannotFindStaysOff()
    {
        FakeLoginItems f;
        f.state = jd::LoginItemStatus::NotFound;
        f.afterRegister = jd::LoginItemStatus::NotFound;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        QVERIFY(!a->enabled());
        QString error;
        QVERIFY(!a->setEnabled(true, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(a->setEnabled(false));
        QCOMPARE(f.unregisters, 0);
    }
    void refreshAsksTheSystemNothing()
    {
        FakeLoginItems f;
        f.state = jd::LoginItemStatus::Enabled;
        auto a = jd::makeLoginItemAutostart(std::make_unique<ForwardingItems>(&f));
        a->refresh();
        QCOMPARE(f.registers, 0);
        QCOMPARE(f.unregisters, 0);
        QVERIFY(a->enabled());
    }
    void aRunKeptApartNeverAsksForTheSystemsOne()
    {
        int made = 0;
        const auto maker = [&made]() -> std::unique_ptr<jd::Autostart> {
            ++made;
            return jd::makeAutostartForRun(true);
        };
        auto a = jd::makeAutostartForRun(true, maker);
        a->refresh();
        QVERIFY(a->setEnabled(true));
        QVERIFY(a->enabled());
        QVERIFY(a->setEnabled(false));
        QCOMPARE(made, 0);
        auto b = jd::makeAutostartForRun(false, maker);
        QCOMPARE(made, 1);
    }
};

JD_TEST(LoginItemAutostartTests);

#include "autostart_test.moc"
