#include "autostart.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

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

std::unique_ptr<Autostart> makeSystemAutostart() { return std::make_unique<Unavailable>(); }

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

} // namespace jd
