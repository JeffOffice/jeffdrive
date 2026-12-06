#pragma once
// "Start JeffDrive when I sign in", behind one small interface. Linux writes and removes an autostart entry of the desktop's standard
// kind, and Windows a value in the sign-in list of the person's registry; macOS asks the system's own login-item service (System Settings > General
// > Login Items), which keeps the record itself.

#include <QByteArray>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

#if defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)
#define JD_AUTOSTART_DESKTOP_ENTRY 1
#endif
#if defined(Q_OS_WIN)
#define JD_AUTOSTART_REGISTRY 1
#endif
#if defined(Q_OS_DARWIN)
#define JD_AUTOSTART_LOGIN_ITEM 1
#endif

namespace jd {

class Autostart {
public:
    virtual ~Autostart() = default;
    // Can this system start the program at sign-in from here?
    virtual bool available() const = 0;
    // Whether the entry is really there now (asked of the disk each time, never remembered).
    virtual bool enabled() const = 0;
    // Writes or removes the entry. False, with the reason in `error`, when it could not be done.
    virtual bool setEnabled(bool on, QString *error = nullptr) = 0;
    // When the entry is there but is not what this build would write (an older build's, or the program or the AppImage was moved or
    // renamed), writes it again; does nothing when there is no entry. Called at start-up.
    virtual void refresh() {}
};

// This system's own: the entry in the sign-in folder of the person's configuration (Linux), or one that says it is not available.
std::unique_ptr<Autostart> makeSystemAutostart();

// The one the program uses for this run: the system's, or, when the run keeps its settings apart (jp::settingsKeptApart(): the package checks, the
// tests, a developer's copy), one that lives in memory and never reads or writes the person's real entry (so no start can repoint it).
std::unique_ptr<Autostart> makeAutostartForRun(bool settingsKeptApart);
// The same, with the maker of the system's one given (the tests count whether it is asked for; it is not called for a run kept apart).
std::unique_ptr<Autostart> makeAutostartForRun(bool settingsKeptApart, const std::function<std::unique_ptr<Autostart>()> &makeSystem);

// For tests, on every system: where the entry is a file (Linux), the desktop-entry one over `folder`; elsewhere a small in-memory one that
// is available and holds its state in the object (`folder` and `program` are unused there).
std::unique_ptr<Autostart> makeTestAutostart(const QString &folder, const QString &program = QStringLiteral("/opt/jd/jeffdrive"));

// What Windows keeps for the sign-in start (the code is plain text and bytes, so it is here on every system and the tests run everywhere).
// The command of the Run value: the program's whole path, in quotes with backslashes, and "--background" after it.
QString runCommand(const QString &program);
// The words of a command line, with the quotes taken off; empty if it is not well formed (a quote is left open).
QStringList runCommandWords(const QString &command);
// The command with only a stale program put right: the first word is `program` (the other words stay); an empty or unreadable command
// becomes runCommand(program).
QString mendedRunCommand(const QString &command, const QString &program);
// Whether the 12 bytes Windows keeps for a startup item (Task Manager > Startup apps; Settings > Apps > Startup) say the person turned
// it off: the first byte is 2 or 6 when it is on and 3 or 1 when it is off (its lowest bit is the "off" mark), and the 8 bytes after the
// first four are the time it was turned off. A value too short to say is not off.
bool startupApprovedOff(const QByteArray &value);
// What Task Manager writes when the person turns an item on again: 2, then zeros.
QByteArray startupApprovedOn();

// What the Mac's login-item service says about this program (the system's own words: SMAppService.Status), and the three calls the
// Mac one makes of it. The logic over them is plain code, here on every system, and the tests give it a service of their own; the real
// service is in autostart_mac.mm and exists only on Apple systems.
enum class LoginItemStatus {
    NotRegistered,      // not in the list
    Enabled,            // in the list and on
    RequiresApproval,   // in the list, but the person has it off in System Settings (or has not yet allowed it there)
    NotFound            // the system cannot find this program to start (not an application bundle, or moved away)
};
class LoginItemService {
public:
    virtual ~LoginItemService() = default;
    // Whether this run can use the service at all (false: not a bundle, or a system too old).
    virtual bool available() const = 0;
    virtual LoginItemStatus status() const = 0;
    // False, with the system's own words in `why` (for the log; never shown), when the system refused.
    virtual bool registerItem(QString *why) = 0;
    virtual bool unregisterItem(QString *why) = 0;
};
// The Mac's rules over a service: on only when the status is Enabled (the person's own off switch reads as off, and so does a
// request still waiting to be allowed); turning on registers and then looks again; turning off unregisters; refresh() does nothing,
// because the system tracks the program itself.
std::unique_ptr<Autostart> makeLoginItemAutostart(std::unique_ptr<LoginItemService> service);

#ifdef JD_AUTOSTART_LOGIN_ITEM
// The real one: SMAppService.mainApp (macOS 13 and newer).
std::unique_ptr<LoginItemService> makeSystemLoginItemService();
// Whether the system started this run as a login item, known only once the program has finished launching: calls `then` once, at
// that moment (with false when it cannot tell, or when no word has come within two seconds).
void whenLaunchedAtLogin(const std::function<void(bool)> &then);
#endif

#ifdef JD_AUTOSTART_REGISTRY
// The Windows one: `valueName` under HKCU\Software\Microsoft\Windows\CurrentVersion\Run, and the person's own off switch under
// ...\Explorer\StartupApproved\Run. `program` is the path of the program to start. (The system one is named "JeffDrive"; tests give a name of their own.)
std::unique_ptr<Autostart> makeRegistryAutostart(const QString &valueName, const QString &program);
#endif

#ifdef JD_AUTOSTART_DESKTOP_ENTRY
// The Linux one over a folder of the caller's choosing (tests give theirs): `program` is the path of the program to start, and the
// entry starts it with "--background", so that it waits in the tray with no window.
std::unique_ptr<Autostart> makeDesktopEntryAutostart(const QString &autostartFolder, const QString &program);
// The program the entry should start, given where this program says it is and the environment it runs in: the AppImage file itself when
// APPIMAGE names one that exists (the path Qt reports is inside a mount that vanishes), else the program's real path (a link such as
// /usr/bin/jeffdrive is followed, so the .deb records /opt/jeffdrive/bin/jeffdrive, which a package upgrade does not move). Empty when
// the program runs as a snap (SNAP is set): a snap declares its own start at sign-in, and an entry in the home folder would point into it.
QString autostartProgram(const QString &applicationFilePath, const QProcessEnvironment &env);
// The text of the entry file, and a path or word as the Exec line must write it (quoted, with its backslashes and percent signs doubled).
QString desktopEntryText(const QString &program);
QString desktopExecWord(const QString &word);
// The words an Exec value holds, with the quoting taken off (what the desktop does with it); empty if it is not well formed.
QStringList desktopExecWords(const QString &value);
// Where the entry goes: $XDG_CONFIG_HOME/autostart, or ~/.config/autostart.
QString defaultAutostartFolder();
#endif

} // namespace jd
