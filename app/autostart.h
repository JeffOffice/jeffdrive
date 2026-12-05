#pragma once
// "Start JeffDrive when I sign in", behind one small interface. Linux writes and removes an autostart entry of the desktop's standard
// kind; the other systems have no code here yet and say so (available() is false, and the page hides the choice).

#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <memory>

#if defined(Q_OS_UNIX) && !defined(Q_OS_DARWIN)
#define JD_AUTOSTART_DESKTOP_ENTRY 1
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

// For tests, on every system: where the entry is a file (Linux), the desktop-entry one over `folder`; elsewhere a small in-memory one that
// is available and holds its state in the object (`folder` and `program` are unused there).
std::unique_ptr<Autostart> makeTestAutostart(const QString &folder, const QString &program = QStringLiteral("/opt/jd/jeffdrive"));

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
