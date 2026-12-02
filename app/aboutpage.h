#pragma once
// The About page of the main window: the version (with a Copy button for support requests), the license text, and the list of the
// open-source parts the program is built from, each with its own license text. The list is resources/licenses/manifest.json, the one
// source for the page; the texts it names are in the same folder, embedded in the program. Every text here is shown as plain text.

#include <QList>
#include <QString>
#include <QStringList>
#include <QWidget>

class QPlainTextEdit;
class QTreeWidget;

namespace jd {

struct Component {
    QString id, name, version, license;
    QString textFile;        // in the resource folder ":/licenses/"
    QString fetch;           // the name its FetchContent_Declare gives it, when the build fetches it
    QString versionVar;      // the CMake variable that holds its version, when the build sets one
    QStringList platforms;   // "linux", "windows", "macos"; empty: all of them
    QStringList modules;     // the Qt modules the program links (Qt only)
    bool shipsHere() const;  // in the program built for this system
};

// Every component of the manifest, or none (and `problem` says why) when it cannot be read.
QList<Component> aboutComponents(QString *problem = nullptr);
QString componentText(const Component &c);   // its bundled license text; empty when none is bundled
QString repositoryLicenseText();             // the program's own LICENSE

class AboutPage : public QWidget {
    Q_OBJECT
public:
    explicit AboutPage(QWidget *parent = nullptr);
    static QString versionLine();    // "JeffDrive 0.0.1"
    static QString systemLine();     // "Qt 6.8.3 on Linux x86_64"
    void selectComponent(const QString &id);

protected:
    void showEvent(QShowEvent *e) override;
    void changeEvent(QEvent *e) override;

private:
    void recolor();
    QList<QWidget *> m_muted;
    bool m_recoloring = false;
};

} // namespace jd
