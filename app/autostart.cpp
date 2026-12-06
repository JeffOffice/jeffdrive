#include "autostart.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#ifdef JD_AUTOSTART_REGISTRY
#include <windows.h>

#include <string>
#endif

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::Autostart", text); }

// The system has nothing here (no code written for it yet): the choice is hidden and a call says why.
class Unavailable : public Autostart {
public:
    bool available() const override { return false; }
    bool enabled() const override { return false; }
    bool setEnabled(bool, QString *error) override
    {
        if (error) *error = say("Starting JeffDrive at sign-in is not available on this computer.");
        return false;
    }
};

} // namespace

namespace {

// A program's path as Windows writes it: backslashes.
QString windowsPath(const QString &path)
{
    QString p = path;
    p.replace(QLatin1Char('/'), QLatin1Char('\\'));
    return p;
}

// The same program, whatever the case of its letters or the direction of its slashes.
bool sameProgram(const QString &a, const QString &b) { return windowsPath(a).compare(windowsPath(b), Qt::CaseInsensitive) == 0; }

// A word of a command line as it is written: in quotes (the path has no quote in it, nothing else is escaped).
QString quoted(const QString &word) { return QLatin1Char('"') + word + QLatin1Char('"'); }

} // namespace

// The words of a Windows command line, split the way the system splits one: a quoted part is one piece, with its quotes taken off.
QStringList runCommandWords(const QString &command)
{
    QStringList words;
    QString cur;
    bool inWord = false, inQuotes = false;
    for (const QChar c : command) {
        if (c == QLatin1Char('"')) {
            inQuotes = !inQuotes;
            inWord = true;
        } else if (!inQuotes && (c == QLatin1Char(' ') || c == QLatin1Char('\t'))) {
            if (inWord) words << cur;
            cur.clear();
            inWord = false;
        } else {
            cur += c;
            inWord = true;
        }
    }
    if (inQuotes) return {};
    if (inWord) words << cur;
    return words;
}

QString runCommand(const QString &program) { return quoted(windowsPath(program)) + QLatin1String(" --background"); }

QString mendedRunCommand(const QString &command, const QString &program)
{
    const QStringList words = runCommandWords(command);
    if (words.isEmpty()) return runCommand(program);
    if (sameProgram(words.first(), program)) return command;
    // (the other words stay as they are; they are written with quotes when they need them)
    QString out = quoted(windowsPath(program));
    for (int i = 1; i < words.size(); ++i) {
        const bool plain = !words[i].isEmpty() && !words[i].contains(QLatin1Char(' ')) && !words[i].contains(QLatin1Char('\t'));
        out += QLatin1Char(' ') + (plain ? words[i] : quoted(words[i]));
    }
    return out;
}

bool startupApprovedOff(const QByteArray &value) { return value.size() >= 4 && (static_cast<unsigned char>(value[0]) & 1) != 0; }

QByteArray startupApprovedOn()
{
    QByteArray v(12, '\0');
    v[0] = 2;
    return v;
}

#ifdef JD_AUTOSTART_DESKTOP_ENTRY

namespace {

constexpr char kEntryName[] = "jeffdrive.desktop";

// The characters an Exec argument must be quoted for (the Desktop Entry specification's list, with the space and the control ones).
bool needsQuotes(QChar c)
{
    static const QString reserved = QStringLiteral(" \t\n\"'\\><~|&;$*?#()`");
    return reserved.contains(c);
}

// The file's own escapes of a string value: a backslash, and the control characters.
QString fileEscape(const QString &s)
{
    QString out;
    for (const QChar c : s) {
        if (c == QLatin1Char('\\')) out += QLatin1String("\\\\");
        else if (c == QLatin1Char('\t')) out += QLatin1String("\\t");
        else if (c == QLatin1Char('\n')) out += QLatin1String("\\n");
        else if (c == QLatin1Char('\r')) out += QLatin1String("\\r");
        else out += c;
    }
    return out;
}

QString fileUnescape(const QString &s)
{
    QString out;
    for (int i = 0; i < s.size(); ++i) {
        if (s[i] != QLatin1Char('\\') || i + 1 >= s.size()) {
            out += s[i];
            continue;
        }
        const QChar n = s[++i];
        out += n == QLatin1Char('t') ? QLatin1Char('\t') : n == QLatin1Char('n') ? QLatin1Char('\n') : n == QLatin1Char('r') ? QLatin1Char('\r')
               : n == QLatin1Char('s') ? QLatin1Char(' ') : n;
    }
    return out;
}

// The key of a "key=value" line (trimmed), empty for anything else.
QString keyOf(const QString &line)
{
    const int eq = line.indexOf(QLatin1Char('='));
    return eq > 0 && !line.startsWith(QLatin1Char('#')) ? line.left(eq).trimmed() : QString();
}
QString valueOfLine(const QString &line) { return line.mid(line.indexOf(QLatin1Char('=')) + 1).trimmed(); }

// The entry's lines, with the range of the "[Desktop Entry]" group's lines; false when the text has no such group.
bool entryGroup(const QStringList &lines, int *first, int *end)
{
    int i = 0;
    while (i < lines.size() && lines[i].trimmed() != QLatin1String("[Desktop Entry]")) ++i;
    if (i == lines.size()) return false;
    *first = ++i;
    while (i < lines.size() && !lines[i].trimmed().startsWith(QLatin1Char('['))) ++i;
    *end = i;
    return true;
}

int findKey(const QStringList &lines, int first, int end, const char *key)
{
    for (int i = first; i < end; ++i)
        if (keyOf(lines[i]) == QLatin1String(key)) return i;
    return -1;
}

// Whether the desktop's own startup tool has switched the entry off (it sets Hidden=true, or GNOME's own key to false, in the file).
bool switchedOff(const QStringList &lines, int first, int end)
{
    const int h = findKey(lines, first, end, "Hidden"), g = findKey(lines, first, end, "X-GNOME-Autostart-enabled");
    return (h >= 0 && valueOfLine(lines[h]).toLower() == QLatin1String("true")) || (g >= 0 && valueOfLine(lines[g]).toLower() == QLatin1String("false"));
}

// The entry's text with only what is stale put right: the program in Exec (its other words stay) and TryExec (added when missing), and,
// when `turnOn`, the two marks that switch it off cleared. Every other line stays as found. A null string when the text is no desktop entry.
QString mendedEntry(const QString &text, const QString &program, bool turnOn)
{
    QStringList lines = text.split(QLatin1Char('\n'));
    int first = 0, end = 0;
    if (!entryGroup(lines, &first, &end)) return QString();
    const auto endOfGroup = [&] {
        int f = 0, e2 = 0;
        entryGroup(lines, &f, &e2);
        while (e2 > f && lines[e2 - 1].trimmed().isEmpty()) --e2;   // (before the blank lines that part it from the next group)
        return e2;
    };
    const QString execWord = desktopExecWord(program);
    int e = findKey(lines, first, end, "Exec");
    if (e < 0) {
        lines.insert(endOfGroup(), QLatin1String("Exec=") + execWord + QLatin1String(" --background"));
    } else {
        QStringList words = desktopExecWords(valueOfLine(lines[e]));
        if (words.isEmpty() || words.first() != program) {   // (the other words stay)
            QString exec = execWord;
            if (words.isEmpty()) exec += QLatin1String(" --background");
            for (int i = 1; i < words.size(); ++i) exec += QLatin1Char(' ') + desktopExecWord(words[i]);
            lines[e] = QLatin1String("Exec=") + exec;
        }
    }
    entryGroup(lines, &first, &end);
    const int t = findKey(lines, first, end, "TryExec");
    const QString tryLine = QLatin1String("TryExec=") + fileEscape(program);
    if (t < 0) lines.insert(findKey(lines, first, end, "Exec"), tryLine);
    else if (fileUnescape(valueOfLine(lines[t])) != program) lines[t] = tryLine;
    if (turnOn) {
        entryGroup(lines, &first, &end);
        const int h = findKey(lines, first, end, "Hidden");
        if (h >= 0 && valueOfLine(lines[h]).toLower() == QLatin1String("true")) lines.removeAt(h);
        entryGroup(lines, &first, &end);
        const int g = findKey(lines, first, end, "X-GNOME-Autostart-enabled");
        if (g >= 0 && valueOfLine(lines[g]).toLower() == QLatin1String("false")) lines[g] = QLatin1String("X-GNOME-Autostart-enabled=true");
    }
    return lines.join(QLatin1Char('\n'));
}

class DesktopEntryAutostart : public Autostart {
public:
    DesktopEntryAutostart(QString folder, QString program) : m_folder(std::move(folder)), m_program(std::move(program)) {}
    bool available() const override { return true; }
    bool enabled() const override
    {
        if (!QFileInfo(file()).isFile()) return false;
        const QStringList lines = QString::fromUtf8(readFile()).split(QLatin1Char('\n'));
        int first = 0, end = 0;
        return !entryGroup(lines, &first, &end) || !switchedOff(lines, first, end);   // (switched off by the desktop's tool: not on)
    }
    bool setEnabled(bool on, QString *error) override
    {
        if (!on) {
            if (QFileInfo::exists(file()) && !QFile::remove(file())) {
                if (error) *error = say("The sign-in entry could not be removed.");
                return false;
            }
            return true;
        }
        const QString old = QString::fromUtf8(readFile());
        const QString mended = QFileInfo(file()).isFile() ? mendedEntry(old, m_program, true) : QString();
        if (!mended.isNull() && mended == old) return true;
        return write(mended.isNull() ? desktopEntryText(m_program) : mended, error);
    }
    void refresh() override
    {
        if (!QFileInfo(file()).isFile()) return;
        const QString old = QString::fromUtf8(readFile());
        const QString mended = mendedEntry(old, m_program, false);   // (the program moved, or an older build wrote it; the person's choices stay)
        if (!mended.isNull() && mended != old) write(mended, nullptr);
    }

private:
    QByteArray readFile() const
    {
        QFile f(file());
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }
    bool write(const QString &text, QString *error)
    {
        if (!QDir().mkpath(m_folder)) {
            if (error) *error = say("The folder for sign-in entries could not be made.");
            return false;
        }
        QSaveFile f(file());
        if (!f.open(QIODevice::WriteOnly) || f.write(text.toUtf8()) < 0 || !f.commit()) {
            if (error) *error = say("The sign-in entry could not be saved.");
            return false;
        }
        return true;
    }
    QString file() const { return m_folder + QLatin1Char('/') + QLatin1String(kEntryName); }
    QString m_folder, m_program;
};

} // namespace

QString desktopExecWord(const QString &word)
{
    QString w = word;
    w.replace(QLatin1Char('%'), QLatin1String("%%"));
    bool quote = w.isEmpty();
    for (const QChar c : w) quote = quote || needsQuotes(c);
    if (quote) {
        QString q;
        for (const QChar c : w) {
            if (c == QLatin1Char('"') || c == QLatin1Char('`') || c == QLatin1Char('$') || c == QLatin1Char('\\')) q += QLatin1Char('\\');
            q += c;
        }
        w = QLatin1Char('"') + q + QLatin1Char('"');
    }
    return fileEscape(w);
}

QStringList desktopExecWords(const QString &value)
{
    const QString s = fileUnescape(value);
    QStringList words;
    QString cur;
    bool inWord = false, quoted = false;
    for (int i = 0; i < s.size(); ++i) {
        const QChar c = s[i];
        if (quoted) {
            if (c == QLatin1Char('"')) quoted = false;
            else if (c == QLatin1Char('\\') && i + 1 < s.size()) cur += s[++i];
            else if (c == QLatin1Char('%') && i + 1 < s.size() && s[i + 1] == QLatin1Char('%')) cur += s[i++];
            else cur += c;
        } else if (c == QLatin1Char('"')) {
            quoted = true;
            inWord = true;
        } else if (c == QLatin1Char(' ') || c == QLatin1Char('\t')) {
            if (inWord) words << cur;
            cur.clear();
            inWord = false;
        } else if (c == QLatin1Char('%') && i + 1 < s.size() && s[i + 1] == QLatin1Char('%')) {
            cur += c;
            ++i;
            inWord = true;
        } else {
            cur += c;
            inWord = true;
        }
    }
    if (quoted) return {};
    if (inWord) words << cur;
    return words;
}

QString autostartProgram(const QString &applicationFilePath, const QProcessEnvironment &env)
{
    if (!env.value(QStringLiteral("SNAP")).isEmpty()) return QString();
    const QString image = env.value(QStringLiteral("APPIMAGE"));
    if (!image.isEmpty() && QFileInfo(image).isFile()) return QFileInfo(image).absoluteFilePath();
    const QString real = QFileInfo(applicationFilePath).canonicalFilePath();
    return real.isEmpty() ? applicationFilePath : real;
}

QString desktopEntryText(const QString &program)
{
    return QStringLiteral("[Desktop Entry]\nType=Application\nVersion=1.0\nName=JeffDrive\nTryExec=%2\nExec=%1 --background\nTerminal=false\nX-GNOME-Autostart-enabled=true\n")
        .arg(desktopExecWord(program), fileEscape(program));
}

QString defaultAutostartFolder()
{
    const QString xdg = qEnvironmentVariable("XDG_CONFIG_HOME");
    const QString base = !xdg.isEmpty() && QDir::isAbsolutePath(xdg) ? xdg : QDir::homePath() + QStringLiteral("/.config");
    return base + QStringLiteral("/autostart");
}

std::unique_ptr<Autostart> makeDesktopEntryAutostart(const QString &autostartFolder, const QString &program)
{
    return std::make_unique<DesktopEntryAutostart>(autostartFolder, program);
}

std::unique_ptr<Autostart> makeSystemAutostart()
{
    const QString program = autostartProgram(QCoreApplication::applicationFilePath(), QProcessEnvironment::systemEnvironment());
    if (program.isEmpty()) return std::make_unique<Unavailable>();   // (a snap: it declares its own start at sign-in)
    return makeDesktopEntryAutostart(defaultAutostartFolder(), program);
}

std::unique_ptr<Autostart> makeTestAutostart(const QString &folder, const QString &program) { return makeDesktopEntryAutostart(folder, program); }

#else

#ifdef JD_AUTOSTART_REGISTRY

namespace {

const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t kApprovedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

// One value of the person's own part of the registry (HKCU). A missing key or value is "not there", never an error.
class Value {
public:
    Value(const wchar_t *key, const QString &name) : m_key(key), m_name(name.toStdWString()) {}
    bool readString(QString *out) const
    {
        QByteArray raw;
        DWORD type = 0;
        if (!read(&raw, &type) || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;
        *out = QString::fromWCharArray(reinterpret_cast<const wchar_t *>(raw.constData()), int(raw.size() / sizeof(wchar_t)));
        while (out->endsWith(QChar(0))) out->chop(1);
        return true;
    }
    bool readBinary(QByteArray *out) const
    {
        DWORD type = 0;
        return read(out, &type) && type == REG_BINARY;
    }
    bool writeString(const QString &text) const
    {
        const std::wstring w = text.toStdWString();
        return write(REG_SZ, reinterpret_cast<const BYTE *>(w.c_str()), DWORD((w.size() + 1) * sizeof(wchar_t)));
    }
    bool writeBinary(const QByteArray &bytes) const { return write(REG_BINARY, reinterpret_cast<const BYTE *>(bytes.constData()), DWORD(bytes.size())); }
    // True when the value is gone afterwards (it was never there, or it was removed); false when that is not known (the key could not be opened).
    bool remove() const
    {
        HKEY k = nullptr;
        const LONG opened = RegOpenKeyExW(HKEY_CURRENT_USER, m_key, 0, KEY_SET_VALUE, &k);
        if (opened == ERROR_FILE_NOT_FOUND || opened == ERROR_PATH_NOT_FOUND) return true;   // (no key: no value)
        if (opened != ERROR_SUCCESS) return false;   // (access denied and the like: the value may well be there)
        const LONG r = RegDeleteValueW(k, m_name.c_str());
        RegCloseKey(k);
        return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
    }

private:
    bool read(QByteArray *out, DWORD *type) const
    {
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, m_key, 0, KEY_QUERY_VALUE, &k) != ERROR_SUCCESS) return false;
        DWORD size = 0;
        bool ok = RegQueryValueExW(k, m_name.c_str(), nullptr, type, nullptr, &size) == ERROR_SUCCESS;
        if (ok) {
            out->resize(qsizetype(size) + 2);   // (room for a terminator a string value may lack)
            out->fill('\0');
            ok = RegQueryValueExW(k, m_name.c_str(), nullptr, type, reinterpret_cast<BYTE *>(out->data()), &size) == ERROR_SUCCESS;
            if (ok) out->resize(qsizetype(size));
        }
        RegCloseKey(k);
        return ok;
    }
    bool write(DWORD type, const BYTE *data, DWORD size) const
    {
        HKEY k = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, m_key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
        const bool ok = RegSetValueExW(k, m_name.c_str(), 0, type, data, size) == ERROR_SUCCESS;
        RegCloseKey(k);
        return ok;
    }
    const wchar_t *m_key;
    std::wstring m_name;
};

class RegistryAutostart : public Autostart {
public:
    RegistryAutostart(const QString &name, QString program) : m_run(kRunKey, name), m_approved(kApprovedKey, name), m_program(std::move(program)) {}
    bool available() const override { return true; }
    bool enabled() const override
    {
        QString command;
        if (!m_run.readString(&command)) return false;
        QByteArray mark;
        return !(m_approved.readBinary(&mark) && startupApprovedOff(mark));   // (switched off by the person in Task Manager or Settings: not on)
    }
    bool setEnabled(bool on, QString *error) override
    {
        if (!on) {
            if (!m_run.remove() || !m_approved.remove()) {
                if (error) *error = say("The sign-in entry could not be removed.");
                return false;
            }
            return true;
        }
        QString old;
        const bool had = m_run.readString(&old);
        const QString mended = mendedRunCommand(had ? old : QString(), m_program);
        if ((!had || mended != old) && !m_run.writeString(mended)) {
            if (error) *error = say("The sign-in entry could not be saved.");
            return false;
        }
        QByteArray mark;
        if (m_approved.readBinary(&mark) && startupApprovedOff(mark) && !m_approved.writeBinary(startupApprovedOn())) {   // (turned on there too)
            if (error) *error = say("The sign-in entry could not be saved.");
            return false;
        }
        return true;
    }
    void refresh() override
    {
        QString old;
        if (!m_run.readString(&old)) return;
        const QString mended = mendedRunCommand(old, m_program);   // (only the program: the person's off switch is not looked at)
        if (mended != old) m_run.writeString(mended);
    }

private:
    Value m_run, m_approved;
    QString m_program;
};

} // namespace

std::unique_ptr<Autostart> makeRegistryAutostart(const QString &valueName, const QString &program)
{
    return std::make_unique<RegistryAutostart>(valueName, program);
}

std::unique_ptr<Autostart> makeSystemAutostart() { return makeRegistryAutostart(QStringLiteral("JeffDrive"), QCoreApplication::applicationFilePath()); }
#elif defined(JD_AUTOSTART_LOGIN_ITEM)
std::unique_ptr<Autostart> makeSystemAutostart() { return makeLoginItemAutostart(makeSystemLoginItemService()); }
#else
std::unique_ptr<Autostart> makeSystemAutostart() { return std::make_unique<Unavailable>(); }
#endif

namespace {
class MemoryAutostart : public Autostart {
public:
    bool available() const override { return true; }
    bool enabled() const override { return m_on; }
    bool setEnabled(bool on, QString *) override { m_on = on; return true; }

private:
    bool m_on = false;
};
} // namespace

std::unique_ptr<Autostart> makeTestAutostart(const QString &, const QString &) { return std::make_unique<MemoryAutostart>(); }

#endif

namespace {
class LoginItemAutostart : public Autostart {
public:
    explicit LoginItemAutostart(std::unique_ptr<LoginItemService> service) : m_service(std::move(service)) {}
    // (asked each time: the system cannot find a program that is not an application bundle or is not where it can be known; moving it or signing it later changes that)
    bool available() const override { return m_service->available() && m_service->status() != LoginItemStatus::NotFound; }
    bool enabled() const override { return m_service->status() == LoginItemStatus::Enabled; }
    bool setEnabled(bool on, QString *error) override
    {
        if (!on) {
            const LoginItemStatus now = m_service->status();
            if (now == LoginItemStatus::NotRegistered || now == LoginItemStatus::NotFound) return true;   // (nothing is there to take away)
            QString why;
            if (!m_service->unregisterItem(&why)) {
                qWarning("login item: %s", qPrintable(why));
                if (error) *error = say("The sign-in entry could not be removed.");
                return false;
            }
            return true;
        }
        if (m_service->status() == LoginItemStatus::Enabled) return true;
        // (a refusal, and also a request the system holds until the person allows it in System Settings, are both "not saved": the
        // box then shows what is really there, which is off)
        QString why;
        if (!m_service->registerItem(&why) || m_service->status() != LoginItemStatus::Enabled) {
            if (!why.isEmpty()) qWarning("login item: %s", qPrintable(why));
            if (error) *error = say("The sign-in entry could not be saved.");
            return false;
        }
        return true;
    }

private:
    std::unique_ptr<LoginItemService> m_service;
};
} // namespace

std::unique_ptr<Autostart> makeLoginItemAutostart(std::unique_ptr<LoginItemService> service)
{
    return std::make_unique<LoginItemAutostart>(std::move(service));
}

namespace {
// What a run with its settings kept apart gets: it holds its state in the object and reads and writes nothing of the system's.
class ApartAutostart : public Autostart {
public:
    bool available() const override { return true; }
    bool enabled() const override { return m_on; }
    bool setEnabled(bool on, QString *) override { m_on = on; return true; }

private:
    bool m_on = false;
};
} // namespace

std::unique_ptr<Autostart> makeAutostartForRun(bool settingsKeptApart, const std::function<std::unique_ptr<Autostart>()> &makeSystem)
{
    if (settingsKeptApart) return std::make_unique<ApartAutostart>();
    return makeSystem();
}

std::unique_ptr<Autostart> makeAutostartForRun(bool settingsKeptApart) { return makeAutostartForRun(settingsKeptApart, makeSystemAutostart); }

} // namespace jd
