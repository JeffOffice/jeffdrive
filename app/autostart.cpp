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

class DesktopEntryAutostart : public Autostart {
public:
    DesktopEntryAutostart(QString folder, QString program) : m_folder(std::move(folder)), m_program(std::move(program)) {}
    bool available() const override { return true; }
    bool enabled() const override { return QFileInfo(file()).isFile(); }
    bool setEnabled(bool on, QString *error) override
    {
        if (!on) {
            if (QFileInfo::exists(file()) && !QFile::remove(file())) {
                if (error) *error = say("The sign-in entry could not be removed.");
                return false;
            }
            return true;
        }
        return write(error);
    }
    void refresh() override
    {
        QFile f(file());
        if (f.open(QIODevice::ReadOnly) && f.readAll() != desktopEntryText(m_program).toUtf8()) {
            f.close();
            write(nullptr);   // (the entry is there but is not what this build writes: the program moved, or an older build wrote it)
        }
    }

private:
    bool write(QString *error)
    {
        if (!QDir().mkpath(m_folder)) {
            if (error) *error = say("The folder for sign-in entries could not be made.");
            return false;
        }
        QSaveFile f(file());
        if (!f.open(QIODevice::WriteOnly) || f.write(desktopEntryText(m_program).toUtf8()) < 0 || !f.commit()) {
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
