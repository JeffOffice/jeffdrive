#include "testmain.h"

#include "aboutpage.h"

#include "app/theme.h"

#include <QAbstractButton>
#include <QApplication>
#include <QClipboard>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QLabel>
#include <QMap>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>
#include <QTextDocument>
#include <QTest>
#include <QFontMetrics>
#include <QHeaderView>
#include <QTableView>
#include <QTabBar>
#include <QFontDatabase>

using jd::AboutPage;
using jd::Component;

namespace {

// Components whose license text is not bundled yet (each is reported to the lead; remove it from here when the text is added).
const QStringList kNoTextYet = {};

QString sourcePath(const char *rel) { return QStringLiteral(JD_SOURCE_DIR "/") + QLatin1String(rel); }
QByteArray fileBytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
QString fileText(const QString &path) { return QString::fromUtf8(fileBytes(path)); }

// Sets the application version for one test, and puts the old one back.
struct Version {
    QString old = QCoreApplication::applicationVersion();
    explicit Version(const QString &v) { QCoreApplication::setApplicationVersion(v); }
    ~Version() { QCoreApplication::setApplicationVersion(old); }
};

} // namespace

class AboutPageTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void cleanup() { jp::applyUiTheme(1); }

    void theVersionLineMatchesTheApplicationVersion()
    {
        Version v(QStringLiteral("9.8.7"));
        AboutPage page;
        auto *ver = page.findChild<QLabel *>(QStringLiteral("aboutVersion"));
        auto *sys = page.findChild<QLabel *>(QStringLiteral("aboutSystem"));
        QVERIFY(ver && sys);
        QCOMPARE(ver->text(), QStringLiteral("JeffDrive 9.8.7"));
        QCOMPARE(ver->textFormat(), Qt::PlainText);
        QVERIFY2(sys->text().startsWith(QStringLiteral("Qt ") + QLatin1String(QT_VERSION_STR) + QStringLiteral(" on ")), qPrintable(sys->text()));
        QVERIFY2(sys->text().endsWith(QSysInfo::buildCpuArchitecture()), qPrintable(sys->text()));
    }
    void copyPutsTheVersionLinesOnTheClipboardAsPlainText()
    {
        Version v(QStringLiteral("9.8.7"));
        AboutPage page;
        page.show();
        QApplication::clipboard()->setText(QStringLiteral("before"));
        auto *copy = page.findChild<QAbstractButton *>(QStringLiteral("aboutCopy"));
        QVERIFY(copy);
        QTest::mouseClick(copy, Qt::LeftButton);
        const QString expected = QStringLiteral("JeffDrive 9.8.7\n") + page.findChild<QLabel *>(QStringLiteral("aboutSystem"))->text();
        QCOMPARE(QApplication::clipboard()->text(), expected);
        QVERIFY(expected.contains(QStringLiteral("Qt %1 on ").arg(QLatin1String(QT_VERSION_STR))));
        QVERIFY(!QApplication::clipboard()->mimeData()->hasHtml());
    }
    void theLicenseShownIsTheRepositoryFileByteForByte()
    {
        const QByteArray file = fileBytes(sourcePath("LICENSE"));
        QVERIFY(file.size() > 30000);
        AboutPage page;
        auto *view = page.findChild<QPlainTextEdit *>(QStringLiteral("aboutLicenseText"));
        QVERIFY(view);
        QVERIFY(view->isReadOnly());
        QCOMPARE(view->toPlainText().toUtf8(), file);
        QCOMPARE(jd::repositoryLicenseText().toUtf8(), file);
        auto *sentence = page.findChild<QLabel *>(QStringLiteral("aboutLicenseSentence"));
        QVERIFY(sentence);
        QVERIFY2(sentence->text().contains(QStringLiteral("GNU General Public License, version 3")), qPrintable(sentence->text()));
    }
    void theRepositoryAdditionalTermsNameJeffDriveInBothLists()
    {
        const QString terms = fileText(sourcePath("ADDITIONAL-TERMS.md"));
        QCOMPARE(terms.count(QStringLiteral("JeffCrunch, JeffDrive, and any later app")), 1);
        QCOMPARE(terms.count(QStringLiteral("JeffCrunch, JeffDrive, JeffMail, and JeffBase")), 1);
    }
    void theEmbeddedAdditionalTermsAreTheRepositoryFileByteForByte()
    {
        const QByteArray file = fileBytes(sourcePath("ADDITIONAL-TERMS.md"));
        QVERIFY(file.size() > 3000);
        QCOMPARE(jd::additionalTermsText().toUtf8(), file);
    }
    void theSentenceNamesTheLicenseAndTheAdditionalTerms()
    {
        AboutPage page;
        auto *sentence = page.findChild<QLabel *>(QStringLiteral("aboutLicenseSentence"));
        QVERIFY(sentence);
        QCOMPARE(sentence->text(), QStringLiteral("JeffDrive is free software under the GNU General Public License, version 3, with the Additional Terms that section 7 of the license allows. It comes with ABSOLUTELY NO WARRANTY; see the license for details."));
        QCOMPARE(sentence->textFormat(), Qt::PlainText);
    }
    void theCopyrightAndIndependenceLinesAreOnThePage()
    {
        AboutPage page;
        auto *copyright = page.findChild<QLabel *>(QStringLiteral("aboutCopyright"));
        auto *independent = page.findChild<QLabel *>(QStringLiteral("aboutIndependence"));
        QVERIFY(copyright && independent);
        QCOMPARE(copyright->text(), QStringLiteral("Copyright \u00A9 2026 JeffOffice LLC."));
        QCOMPARE(independent->text(), QStringLiteral("JeffDrive is an independent open-source project. It is not affiliated with, endorsed by, or supported by any other software company. Product names are trademarks of their owners."));
        QCOMPARE(copyright->textFormat(), Qt::PlainText);
        QCOMPARE(independent->textFormat(), Qt::PlainText);
    }
    void choosingAdditionalTermsShowsThatFileAsPlainText()
    {
        AboutPage page;
        page.resize(720, 800);
        page.show();
        auto *choice = page.findChild<QTabBar *>(QStringLiteral("aboutLicenseChoice"));
        auto *view = page.findChild<QPlainTextEdit *>(QStringLiteral("aboutLicenseText"));
        QVERIFY(choice && view);
        QCOMPARE(choice->count(), 2);
        QCOMPARE(choice->tabText(0), QStringLiteral("License"));
        QCOMPARE(choice->tabText(1), QStringLiteral("Additional Terms"));
        QVERIFY(!choice->accessibleName().isEmpty());
        QCOMPARE(view->toPlainText().toUtf8(), fileBytes(sourcePath("LICENSE")));
        choice->setCurrentIndex(1);
        QCOMPARE(view->toPlainText().toUtf8(), fileBytes(sourcePath("ADDITIONAL-TERMS.md")));
        QVERIFY(view->isReadOnly());
        QVERIFY(view->toPlainText().contains(QStringLiteral("## ")) || view->toPlainText().contains(QStringLiteral("# ")));   // the raw markup, not rendered
        QCOMPARE(view->font().family(), QFontDatabase::systemFont(QFontDatabase::FixedFont).family());
        choice->setCurrentIndex(0);
        QCOMPARE(view->toPlainText().toUtf8(), fileBytes(sourcePath("LICENSE")));
    }
    void theJeffOfficeComponentIsTheLicenseThenTheAdditionalTerms()
    {
        Component jo;
        for (const Component &c : jd::aboutComponents())
            if (c.id == QLatin1String("jeffoffice")) jo = c;
        QCOMPARE(jo.license, QStringLiteral("GPL-3.0 with Additional Terms"));
        const QString text = jd::componentText(jo);
        QVERIFY(text.startsWith(jd::repositoryLicenseText()));
        QVERIFY(text.endsWith(jd::additionalTermsText()));
        QCOMPARE(text.size(), jd::repositoryLicenseText().size() + jd::licenseSeparator().size() + jd::additionalTermsText().size());
    }
    void theReadmeLinksTheLicenseAndTheAdditionalTerms()
    {
        const QString readme = fileText(sourcePath("README.md"));
        QVERIFY(readme.contains(QStringLiteral("[GNU General Public License v3.0](LICENSE)")));
        QVERIFY(readme.contains(QStringLiteral("[Additional Terms](ADDITIONAL-TERMS.md)")));
    }
    void everyComponentHasABundledTextOrIsOnTheAllowlist()
    {
        QString problem;
        const QList<Component> all = jd::aboutComponents(&problem);
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
        QVERIFY(all.size() >= 4);
        QStringList ids;
        for (const Component &c : all) {
            ids << c.id;
            QVERIFY2(!c.name.isEmpty() && !c.license.isEmpty(), qPrintable(c.id));   // (a part whose upstream entry gives no version has an empty one)
            if (kNoTextYet.contains(c.id)) continue;
            QVERIFY2(!jd::componentText(c).trimmed().isEmpty(), qPrintable(QStringLiteral("no bundled license text for ") + c.id));
        }
        for (const QString &a : kNoTextYet) QVERIFY2(ids.contains(a), qPrintable(QStringLiteral("allowlist names no component: ") + a));
        QCOMPARE(QSet<QString>(ids.begin(), ids.end()).size(), ids.size());   // (an id is used once)
    }
    void theLicenseFolderAndTheManifestNameTheSameFiles()
    {
        // (a text named "A+B" is two files; LICENSE and ADDITIONAL-TERMS.md are kept at the top of the repository)
        QSet<QString> named;
        for (const Component &c : jd::aboutComponents())
            for (const QString &f : c.textFile.split(QLatin1Char('+')))
                if (f != QLatin1String("LICENSE") && f != QLatin1String("ADDITIONAL-TERMS.md")) named.insert(f);
        QSet<QString> held;
        for (const QString &f : QDir(sourcePath("resources/licenses")).entryList(QDir::Files))
            if (f != QLatin1String("manifest.json") && f != QLatin1String("SOURCES.json")) held.insert(f);
        for (const QString &f : named)
            QVERIFY2(held.contains(f), qPrintable(QStringLiteral("the manifest names %1, which resources/licenses does not hold").arg(f)));
        for (const QString &f : held)
            QVERIFY2(named.contains(f), qPrintable(QStringLiteral("resources/licenses/%1 is not named by the manifest").arg(f)));
        // and each is compiled into the program, which is where the About page reads it
        for (const QString &f : named) QVERIFY2(QFile::exists(QStringLiteral(":/licenses/") + f), qPrintable(f + QStringLiteral(" is not in app.qrc")));
    }
    void selectingAComponentShowsItsTextAsPlainText()
    {
        AboutPage page;
        page.resize(720, 800);
        page.show();
        auto *tree = page.findChild<QTableView *>(QStringLiteral("aboutParts"));
        auto *text = page.findChild<QPlainTextEdit *>(QStringLiteral("aboutPartText"));
        QVERIFY(tree && text);
        QVERIFY(text->isReadOnly());
        QVERIFY(text->toPlainText().isEmpty());
        int shown = 0;
        for (const Component &c : jd::aboutComponents())
            if (c.shipsHere()) ++shown;
        QVERIFY(shown >= 3);
        QCOMPARE(tree->model()->rowCount(), shown);
        // a person walks down the list with the keyboard
        tree->setFocus();
        for (int i = 0; i < tree->model()->rowCount(); ++i) {
            QTest::keyClick(tree, i == 0 ? Qt::Key_Home : Qt::Key_Down);
            QVERIFY(tree->currentIndex().isValid());
            const QString name = tree->model()->index(tree->currentIndex().row(), 0).data().toString();
            Component found;
            for (const Component &c : jd::aboutComponents())
                if (c.name == name) found = c;
            QVERIFY2(!found.id.isEmpty(), qPrintable(name));
            QCOMPARE(text->toPlainText(), QString(jd::componentText(found)).remove(QLatin1Char('\r')));   // (two Windows texts keep their toolchain's CR LF line ends)
            QVERIFY(!text->toPlainText().isEmpty());
        }
        // and a text that looks like markup stays what it is
        page.selectComponent(jd::aboutComponents().first().id);
        QCOMPARE(text->toPlainText(), jd::componentText(jd::aboutComponents().first()));
    }
    void thePartsTableIsDrawnLikeTheHistoryTablesAndCutsNothingOff()
    {
        AboutPage page;
        page.resize(720, 800);
        page.show();
        auto *t = page.findChild<QTableView *>(QStringLiteral("aboutParts"));
        QVERIFY(t);
        QVERIFY(!t->showGrid());
        QCOMPARE(t->verticalHeader()->defaultSectionSize(), 36);
        QVERIFY(!t->verticalHeader()->isVisible());
        QCOMPARE(t->selectionBehavior(), QAbstractItemView::SelectRows);
        QVERIFY(t->styleSheet().contains(QStringLiteral("border-radius: 8px")));
        QVERIFY(t->styleSheet().contains(QStringLiteral("QHeaderView::section")));
        QCOMPARE(t->horizontalHeader()->sectionResizeMode(0), QHeaderView::Stretch);
        QCOMPARE(t->horizontalHeader()->sectionResizeMode(1), QHeaderView::Interactive);
        QCOMPARE(t->horizontalHeader()->sectionResizeMode(2), QHeaderView::Interactive);
        QVERIFY(t->columnWidth(1) <= 200 && t->columnWidth(2) <= 200);
        QTRY_VERIFY(t->isVisible() && t->width() > 400);
        const QFontMetrics fm(t->font());
        const int pad = 20;   // (10 pixels each side, from the style sheet)
        QVERIFY(t->model()->rowCount() >= 3);
        QSet<QString> qtParts;   // (the third-party parts of Qt, and ICU, carry the names and versions Qt's own records give, some of them long: cut, with the whole text in the tip)
        for (const Component &comp : jd::aboutComponents())
            if (!comp.partOf.isEmpty() || comp.id == QLatin1String("icu")) qtParts.insert(comp.id);
        QVERIFY(!qtParts.isEmpty());
        for (int r = 0; r < t->model()->rowCount(); ++r) {
            if (qtParts.contains(t->model()->index(r, 0).data(Qt::UserRole).toString())) {
                for (int c = 0; c < t->model()->columnCount(); ++c)
                    QCOMPARE(t->model()->index(r, c).data(Qt::ToolTipRole).toString(), t->model()->index(r, c).data().toString());
                continue;
            }
            for (int c = 0; c < t->model()->columnCount(); ++c) {
                const QString cell = t->model()->index(r, c).data().toString();
                if (c > 0 && fm.horizontalAdvance(cell) + pad > t->columnWidth(c)) {   // (a version or license wider than its capped column is cut, with the whole text in the tip)
                    QCOMPARE(t->model()->index(r, c).data(Qt::ToolTipRole).toString(), cell);
                    continue;
                }
                QVERIFY2(fm.horizontalAdvance(cell) + pad <= t->columnWidth(c),
                         qPrintable(QStringLiteral("cell cut off: \"%1\" needs %2, column %3 is %4").arg(cell).arg(fm.horizontalAdvance(cell) + pad).arg(c).arg(t->columnWidth(c))));
            }
        }
        // and the three columns fill the card, with no sideways scroll
        QCOMPARE(t->columnWidth(0) + t->columnWidth(1) + t->columnWidth(2), t->viewport()->width());
    }
    void everyPartsThreeCellsFitTheirColumnsOrAreCutWithTheirTipOnEverySystem()
    {
        AboutPage page;
        page.resize(720, 800);
        page.show();
        auto *t = page.findChild<QTableView *>(QStringLiteral("aboutParts"));
        QVERIFY(t);
        QTRY_VERIFY(t->isVisible() && t->width() > 400);
        const QFontMetrics fm(t->font());
        const int pad = 20;   // (10 pixels each side, from the style sheet)
        const int cap = 200;   // (the version and license columns, as the page caps them)
        const int nameColumn = t->viewport()->width() - cap - cap;   // (the narrowest the name column gets)
        for (const Component &c : jd::aboutComponents()) {
            if (!c.partOf.isEmpty() || c.id == QLatin1String("icu")) continue;   // (Qt's own long names are cut, with the whole name in the tip)
            QVERIFY2(fm.horizontalAdvance(c.name) + pad <= nameColumn,
                     qPrintable(QStringLiteral("name too wide: \"%1\" needs %2, the name column is %3").arg(c.name).arg(fm.horizontalAdvance(c.name) + pad).arg(nameColumn)));
        }
        // version and license text wider than the cap is cut, on every row, with the whole text in the tip (the page gives each cell its tip)
        for (int r = 0; r < t->model()->rowCount(); ++r)
            for (int col : {1, 2}) {
                const QModelIndex ix = t->model()->index(r, col);
                const QString cell = ix.data().toString();
                if (fm.horizontalAdvance(cell) + pad > cap) {
                    QCOMPARE(ix.data(Qt::ToolTipRole).toString(), cell);
                    QVERIFY(t->columnWidth(col) <= cap);
                }
            }
    }
    void theQtEntryHasItsThirdPartyNoticesBundled()
    {
        QStringList ids;
        for (const Component &c : jd::aboutComponents()) {
            ids << c.id;
            if (c.id == QLatin1String("qt")) QVERIFY(c.notices.isEmpty());
        }
        QVERIFY(jd::pendingNotices(jd::aboutComponents()).isEmpty());
        // (the parts Qt's own records say are inside the shipped libraries, and ICU, which ships beside them)
        for (const char *id : {"icu", "qt-qtbase-harfbuzz-ng", "qt-qtbase-libpng", "qt-qtbase-libjpeg", "qt-qtbase-pcre2", "qt-qtbase-doubleconversion"})
            QVERIFY2(ids.contains(QLatin1String(id)), id);
        AboutPage page;
        QVERIFY(!page.findChild<QLabel *>(QStringLiteral("aboutNotices")));
    }
    void eachSystemListsThePartsItsPackageShips()
    {
        const QList<Component> all = jd::aboutComponents();
        const QStringList systems{QStringLiteral("linux"), QStringLiteral("windows"), QStringLiteral("macos")};
        QMap<QString, QSet<QString>> ships;
        for (const Component &c : all) {
            for (const QString &p : c.platforms) QVERIFY2(systems.contains(p), qPrintable(c.id + QStringLiteral(" names the system ") + p));
            for (const QString &sys : systems) {
                if (!c.shipsOn(sys)) continue;
                ships[sys].insert(c.id);
                // a part that ships on a system has its text
                QVERIFY2(!jd::componentText(c).trimmed().isEmpty(), qPrintable(c.id));
            }
        }
        for (const QString &sys : systems) QVERIFY2(ships[sys].size() >= 10, qPrintable(sys));
        auto has = [&](const char *sys, const char *id) { return ships[QLatin1String(sys)].contains(QLatin1String(id)); };
        // what every package ships: the program's own code and the libraries inside its one file, and Qt's own entry
        for (const char *id : {"qt", "libsodium", "libcurl", "jeffoffice", "lucide", "qt-qtbase-harfbuzz-ng", "qt-qtbase-libpng", "qt-qtbase-pcre2", "qt-qtsvg-xsvg"})
            for (const char *sys : {"linux", "windows", "macos"}) QVERIFY2(has(sys, id), id);
        // Windows: the parts only its Qt has, and its compiler's runtime DLLs ...
        for (const char *id : {"qt-qtbase-freetype", "qt-qtbase-freetype-zlib", "qt-qtbase-freetype-bdf", "qt-qtbase-freetype-pcf", "qt-qtbase-zlib",
                               "qt-qtbase-d3d12memoryallocator", "gcc-runtime", "mingw-winpthreads"})
            QVERIFY2(has("windows", id), id);
        // ... and none of what its files do not hold: no Wayland, no XCB, no D-Bus, no ICU, no OpenSSL, no JPEG (the qjpeg plugin is not shipped)
        for (const char *id : {"icu", "openssl", "qt-qtbase-libjpeg", "qt-qtbase-xcb-xinput", "qt-qtbase-libdbus-1-headers", "qt-qtbase-pixman", "qt-qtbase-forkfd",
                               "qt-qtbase-qeventdispatcher-cf", "qt-qtbase-cocoa-platform-plugin"})
            QVERIFY2(!has("windows", id), id);
        for (const Component &c : all)
            if (c.id.startsWith(QLatin1String("qt-qtwayland-"))) QVERIFY2(!c.shipsOn(QStringLiteral("windows")) && !c.shipsOn(QStringLiteral("macos")) && c.shipsOn(QStringLiteral("linux")), qPrintable(c.id));
        // Linux does not show or ship what only Windows has
        for (const char *id : {"qt-qtbase-zlib", "qt-qtbase-d3d12memoryallocator", "gcc-runtime", "mingw-winpthreads"})
            QVERIFY2(!has("linux", id) && !has("macos", id), id);
        for (const char *id : {"qt-qtbase-freetype", "qt-qtbase-freetype-zlib", "qt-qtbase-freetype-bdf", "qt-qtbase-freetype-pcf"}) QVERIFY2(!has("linux", id), id);
        for (const char *id : {"icu", "openssl", "qt-qtbase-libjpeg", "qt-qtbase-xcb-xinput", "qt-qtwayland-wayland-protocol"}) QVERIFY2(has("linux", id), id);
        // macOS (Qt 6.8.3's own SBOM for the seven frameworks and six plugins it ships): OpenSSL linked into the program, forkfd and the D-Bus headers (QtCore
        // and QtDBus), FreeType (QtGui) with its three notices, and the two Apple-made parts; no ICU, JPEG, Pixman, XCB, Wayland, zlib (the system's is used),
        // Vulkan registry, D3D12, or MinGW parts, and the two macOS-only parts are in no other package
        for (const char *id : {"openssl", "qt-qtbase-forkfd", "qt-qtbase-libdbus-1-headers", "qt-qtbase-freetype", "qt-qtbase-freetype-zlib", "qt-qtbase-freetype-bdf",
                               "qt-qtbase-freetype-pcf", "qt-qtbase-qeventdispatcher-cf", "qt-qtbase-cocoa-platform-plugin"})
            QVERIFY2(has("macos", id), id);
        for (const char *id : {"icu", "qt-qtbase-libjpeg", "qt-qtbase-pixman", "qt-qtbase-xcb-xinput", "qt-qtbase-zlib", "qt-qtbase-vulkan-xml-spec",
                               "qt-qtbase-d3d12memoryallocator", "gcc-runtime", "mingw-winpthreads"})
            QVERIFY2(!has("macos", id), id);
        for (const char *id : {"qt-qtbase-qeventdispatcher-cf", "qt-qtbase-cocoa-platform-plugin"}) QVERIFY2(!has("linux", id) && !has("windows", id), id);
        for (const char *id : {"qt-qtbase-vulkan-xml-spec"}) QVERIFY2(has("linux", id) && has("windows", id), id);
        // the page lists exactly this system's parts
        AboutPage page;
        auto *t = page.findChild<QTableView *>(QStringLiteral("aboutParts"));
        QVERIFY(t);
        int here = 0;
        for (const Component &c : all) here += c.shipsHere() ? 1 : 0;
        QCOMPARE(t->model()->rowCount(), here);
    }
    void everyMachOFileOfTheMacPackageHasAPartThatShipsOnMacos()
    {
        // packaging/macos/macho-owners.txt is read by tools/check_dmg.sh too (on a Mac): every file of allowed-libs.txt matches a line, and each part a line names
        // ships on macOS with its text
        auto lines = [](const QString &file) {
            QStringList out;
            for (const QString &l : fileText(sourcePath("packaging/macos/") + file).split(QLatin1Char('\n'))) {
                const QString t = l.trimmed();
                if (!t.isEmpty() && !t.startsWith(QLatin1Char('#'))) out << t;
            }
            return out;
        };
        const QStringList allowed = lines(QStringLiteral("allowed-libs.txt")), owners = lines(QStringLiteral("macho-owners.txt"));
        QVERIFY(allowed.size() == 14 && owners.size() >= 3);
        const QList<Component> all = jd::aboutComponents();
        QMap<QString, Component> byId;
        for (const Component &c : all) byId.insert(c.id, c);
        QSet<QString> used;
        for (const QString &file : allowed) {
            bool matched = false;
            for (const QString &o : owners) {
                const int bar = o.indexOf(QLatin1Char('|'));
                QVERIFY2(bar > 0, qPrintable(o));
                if (!QRegularExpression(QRegularExpression::anchoredPattern(QRegularExpression::wildcardToRegularExpression(o.left(bar), QRegularExpression::NonPathWildcardConversion))).match(file).hasMatch()) continue;
                matched = true;
                const QString owner = o.mid(bar + 1);
                used.insert(owner);
                QVERIFY2(byId.contains(owner), qPrintable(owner + QStringLiteral(" (macho-owners.txt) is not a part of the manifest")));
                QVERIFY2(byId.value(owner).shipsOn(QStringLiteral("macos")), qPrintable(file + QStringLiteral(" is covered by ") + owner + QStringLiteral(", which does not ship on macOS")));
                QVERIFY2(!jd::componentText(byId.value(owner)).trimmed().isEmpty(), qPrintable(owner));
            }
            QVERIFY2(matched, qPrintable(file + QStringLiteral(" matches no line of macho-owners.txt")));
        }
        for (const QString &o : owners) QVERIFY2(used.contains(o.mid(o.indexOf(QLatin1Char('|')) + 1)), qPrintable(o));
        // every part that ships on macOS is either named there or a piece of another part (Qt's)
        for (const Component &c : all)
            if (c.shipsOn(QStringLiteral("macos")) && c.partOf.isEmpty()) QVERIFY2(used.contains(c.id), qPrintable(c.id + QStringLiteral(" ships on macOS but covers no file of macho-owners.txt")));
    }
    void everyDllOfTheWindowsPackageHasAPartThatShipsOnWindows()
    {
        // packaging/windows/dll-owners.txt is read by the Windows installer check too: every file of allowed-dlls.txt matches a line, and the part it names ships
        // on Windows with its text
        auto lines = [](const QString &file) {
            QStringList out;
            for (const QString &l : fileText(sourcePath("packaging/windows/") + file).split(QLatin1Char('\n'))) {
                const QString t = l.trimmed();
                if (!t.isEmpty() && !t.startsWith(QLatin1Char('#'))) out << t;
            }
            return out;
        };
        const QStringList allowed = lines(QStringLiteral("allowed-dlls.txt")), owners = lines(QStringLiteral("dll-owners.txt"));
        QVERIFY(allowed.size() >= 15 && owners.size() >= 3);
        const QList<Component> all = jd::aboutComponents();
        QSet<QString> used;
        for (const QString &dll : allowed) {
            QString owner;
            for (const QString &o : owners) {
                const int bar = o.indexOf(QLatin1Char('|'));
                QVERIFY2(bar > 0, qPrintable(o));
                const QRegularExpression re(QRegularExpression::wildcardToRegularExpression(QString(o.left(bar)).replace(QLatin1Char('\\'), QLatin1Char('/'))),
                                            QRegularExpression::CaseInsensitiveOption);
                if (re.match(QString(dll).replace(QLatin1Char('\\'), QLatin1Char('/'))).hasMatch()) { owner = o.mid(bar + 1); break; }
            }
            QVERIFY2(!owner.isEmpty(), qPrintable(dll + QStringLiteral(" matches no line of dll-owners.txt")));
            used.insert(owner);
            bool found = false;
            for (const Component &c : all)
                if (c.id == owner) {
                    found = true;
                    QVERIFY2(c.shipsOn(QStringLiteral("windows")), qPrintable(dll + QStringLiteral(" is covered by ") + owner + QStringLiteral(", which does not ship on Windows")));
                    QVERIFY2(!jd::componentText(c).trimmed().isEmpty(), qPrintable(owner));
                }
            QVERIFY2(found, qPrintable(owner + QStringLiteral(" (dll-owners.txt) is not a part of the manifest")));
        }
        // each part named there is used (no line is left over)
        for (const QString &o : owners) QVERIFY2(used.contains(o.mid(o.indexOf(QLatin1Char('|')) + 1)), qPrintable(o));
    }
    void aTextWithWindowsLineEndsIsShownAsLines()
    {
        QPlainTextEdit e;
        e.setPlainText(QStringLiteral("one\r\ntwo\r\n\r\nthree\r\n"));
        QCOMPARE(e.toPlainText(), QStringLiteral("one\ntwo\n\nthree\n"));
        QCOMPARE(e.document()->blockCount(), 5);
    }
    void theQtNoticeIsTheApprovedTextAndIsShownBeforeQtsLicense()
    {
        // (the owner approved this exact file; it has no upstream package, so SOURCES.json does not record it: its hash is pinned here)
        const QByteArray bytes = fileBytes(sourcePath("resources/licenses/QT-NOTICE.txt"));
        QVERIFY(!bytes.isEmpty());
        QCOMPARE(QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex()),
                 QStringLiteral("649181886ace8dad211acb839f243f60fe9e89d60378d39bc6ffd8ad1667b54b"));
        QFile embedded(QStringLiteral(":/licenses/QT-NOTICE.txt"));
        QVERIFY(embedded.open(QIODevice::ReadOnly));
        QCOMPARE(embedded.readAll(), bytes);
        Component qt;
        for (const Component &c : jd::aboutComponents())
            if (c.id == QLatin1String("qt")) qt = c;
        QCOMPARE(qt.textFile, QStringLiteral("QT-NOTICE.txt+qt-lgpl-3.0.txt"));
        const QString text = jd::componentText(qt);
        const QString notice = QString::fromUtf8(bytes);
        QVERIFY(text.startsWith(notice + jd::licenseSeparator()));
        QVERIFY(text.endsWith(fileText(sourcePath("resources/licenses/qt-lgpl-3.0.txt"))));
        // and the page shows both when the Qt row is selected
        AboutPage page;
        page.selectComponent(QStringLiteral("qt"));
        auto *shown = page.findChild<QPlainTextEdit *>(QStringLiteral("aboutPartText"));
        QVERIFY(shown);
        QCOMPARE(shown->toPlainText(), text);
    }
    void aPartWithNoVersionShowsAnEmptyCellAndNothingSaysUnknown()
    {
        QVERIFY(!fileText(sourcePath("resources/licenses/manifest.json")).contains(QLatin1String("unknown"), Qt::CaseInsensitive));
        AboutPage page;
        auto *t = page.findChild<QTableView *>(QStringLiteral("aboutParts"));
        QVERIFY(t);
        int empty = 0;
        for (int r = 0; r < t->model()->rowCount(); ++r) {
            const QString id = t->model()->index(r, 0).data(Qt::UserRole).toString();
            bool none = false;
            for (const Component &c : jd::aboutComponents())
                if (c.id == id) none = c.version.isEmpty();
            for (int c = 0; c < t->model()->columnCount(); ++c)
                QVERIFY2(!t->model()->index(r, c).data().toString().contains(QLatin1String("unknown"), Qt::CaseInsensitive), qPrintable(id));
            if (!none) continue;
            ++empty;
            QVERIFY2(t->model()->index(r, 1).data().toString().isEmpty(), qPrintable(id));
            QVERIFY2(t->model()->index(r, 1).data(Qt::ToolTipRole).toString().isEmpty(), qPrintable(id));
        }
        QVERIFY(empty >= 10);
    }
    void everyThirdPartyTextIsRecordedWithItsUpstreamFileAndHash()
    {
        const QJsonArray rec = QJsonDocument::fromJson(fileBytes(sourcePath("resources/licenses/SOURCES.json"))).array();
        QVERIFY(!rec.isEmpty());
        QSet<QString> recorded;
        for (const QJsonValue &v : rec) {
            const QJsonObject o = v.toObject();
            const QString text = o.value(QLatin1String("text")).toString();
            QVERIFY(!o.value(QLatin1String("package")).toString().isEmpty());
            QVERIFY(!o.value(QLatin1String("path")).toString().isEmpty());
            recorded.insert(text);
            const QByteArray bytes = fileBytes(sourcePath("resources/licenses/") + text);
            QVERIFY2(!bytes.isEmpty(), qPrintable(text));
            QVERIFY2(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() == o.value(QLatin1String("sha256")).toString().toLatin1(),
                     qPrintable(text + QStringLiteral(" no longer matches the hash recorded in SOURCES.json")));
        }
        // every text of a Qt part, and ICU's, has a record
        const QJsonArray comps = QJsonDocument::fromJson(fileBytes(sourcePath("resources/licenses/manifest.json"))).object().value(QLatin1String("components")).toArray();
        int n = 0;
        for (const QJsonValue &v : comps) {
            const QJsonObject c = v.toObject();
            if (c.value(QLatin1String("partOf")).toString() != QLatin1String("qt") && c.value(QLatin1String("id")).toString() != QLatin1String("icu")) continue;
            for (const QString &t : c.value(QLatin1String("text")).toString().split(QLatin1Char('+'))) {
                ++n;
                QVERIFY2(recorded.contains(t), qPrintable(t + QStringLiteral(" has no record in SOURCES.json")));
            }
        }
        QVERIFY(n >= 50);
    }
    void theRecordedTextsAreByteForByteTheUpstreamFiles()
    {
#ifndef Q_OS_LINUX
        // (reading .tar.xz and .tar.gz needs the system's tar: only Linux has a dependable one. On Windows CI the call ran past QtTest's five-minute limit and
        // crashed the class. Every system still checks each text against the sha256 SOURCES.json records, which needs no tool.)
        QSKIP("the byte-for-byte comparison with the upstream packages runs on Linux only; the recorded hashes are checked on every system");
#endif
        // The upstream packages are not in the repository: JD_UPSTREAM_DIR (and the dependency cache, JD_DEPS_CACHE) hold them when they are around.
        QStringList dirs;
        for (const char *e : {"JD_UPSTREAM_DIR", "JD_DEPS_CACHE"})
            if (!qEnvironmentVariableIsEmpty(e)) dirs << QString::fromLocal8Bit(qgetenv(e));
        QMap<QString, QJsonArray> byPackage;
        for (const QJsonValue &v : QJsonDocument::fromJson(fileBytes(sourcePath("resources/licenses/SOURCES.json"))).array()) {
            QJsonArray &a = byPackage[v.toObject().value(QLatin1String("package")).toString()];
            a.append(v);
        }
        int checked = 0;
        for (auto it = byPackage.cbegin(); it != byPackage.cend(); ++it) {
            QString pkg;
            for (const QString &d : dirs)
                if (QFile::exists(d + QLatin1Char('/') + it.key())) pkg = d + QLatin1Char('/') + it.key();
            if (pkg.isEmpty()) continue;
            QTemporaryDir tmp;
            QVERIFY(tmp.isValid());
            QStringList args{QStringLiteral("-xf"), pkg, QStringLiteral("-C"), tmp.path()};
            for (const QJsonValue &v : it.value()) args << v.toObject().value(QLatin1String("path")).toString();
            QProcess tar;
            tar.start(QStringLiteral("tar"), args);
            if (!tar.waitForFinished(120000)) {
                tar.kill();
                tar.waitForFinished(5000);
                QFAIL(qPrintable(QStringLiteral("tar did not finish in 120 seconds on ") + it.key()));
            }
            if (tar.exitStatus() != QProcess::NormalExit || tar.exitCode() != 0) QFAIL(qPrintable(QStringLiteral("tar failed on %1 (exit %2): %3").arg(it.key()).arg(tar.exitCode()).arg(QString::fromLocal8Bit(tar.readAllStandardError().left(300)))));
            for (const QJsonValue &v : it.value()) {
                const QJsonObject o = v.toObject();
                QVERIFY2(fileBytes(tmp.path() + QLatin1Char('/') + o.value(QLatin1String("path")).toString()) == fileBytes(sourcePath("resources/licenses/") + o.value(QLatin1String("text")).toString()),
                         qPrintable(o.value(QLatin1String("text")).toString() + QStringLiteral(" differs from ") + o.value(QLatin1String("path")).toString() + QStringLiteral(" in ") + it.key()));
                ++checked;
            }
        }
        if (checked == 0) QSKIP("none of the upstream packages is at hand (set JD_UPSTREAM_DIR to the folder that holds them)");
    }
    void aPendingNoticeIsFoundByTheReleaseCheck()
    {
        Component a, b;
        a.id = QStringLiteral("a");
        a.notices = QStringLiteral("pending");
        b.id = QStringLiteral("b");
        QCOMPARE(jd::pendingNotices({a, b}), QStringList{QStringLiteral("a")});
        QVERIFY(jd::pendingNotices({b}).isEmpty());
    }
    void aReleaseBuildHasNoNoticesPending()
    {
#ifdef JD_RELEASE_BUILD
        const QStringList open = jd::pendingNotices(jd::aboutComponents());
        QVERIFY2(open.isEmpty(), qPrintable(QStringLiteral("JD_RELEASE_BUILD is ON but notices are pending for: ") + open.join(QLatin1Char(','))));
#else
        QSKIP("not a release build (JD_RELEASE_BUILD is OFF)");
#endif
    }
    void theOpenSslTextIsOpenSslsOwnLicenseFile()
    {
        for (const Component &c : jd::aboutComponents()) {
            if (c.id != QLatin1String("openssl")) continue;
            const QString t = jd::componentText(c);
            QVERIFY(t.trimmed().startsWith(QStringLiteral("Apache License")));
            QVERIFY(!t.contains(QStringLiteral("Format: https://www.debian.org")));
            QVERIFY(!c.textSource.isEmpty());
        }
    }
    void everyControlHasAnAccessibleNameAndTheKeyboardReachesIt()
    {
        AboutPage page;
        for (const char *n : {"aboutCopy", "aboutLicenseText", "aboutParts", "aboutPartText"}) {
            auto *w = page.findChild<QWidget *>(QLatin1String(n));
            QVERIFY2(w, n);
            QVERIFY2(!w->accessibleName().isEmpty(), n);
            QVERIFY2(w->focusPolicy() != Qt::NoFocus, n);
        }
    }
    void theAboutListAndTheBuildStayInStep()
    {
        const QList<Component> all = jd::aboutComponents();
        QVERIFY(!all.isEmpty());
        QString cmake = fileText(sourcePath("CMakeLists.txt"));
        const QStringList files = QDir(sourcePath("cmake")).entryList({QStringLiteral("*.cmake")}, QDir::Files);
        QVERIFY(!files.isEmpty());
        for (const QString &f : files) cmake += QLatin1Char('\n') + fileText(sourcePath("cmake/") + f);
        // (comment lines name things too)
        cmake.remove(QRegularExpression(QStringLiteral("(?m)#.*$")));

        // every FetchContent_Declare is a component of the manifest
        QStringList declared;
        auto fetches = QRegularExpression(QStringLiteral("FetchContent_Declare\\(\\s*(\\w+)")).globalMatch(cmake);
        while (fetches.hasNext()) declared << fetches.next().captured(1);
        QVERIFY2(declared.size() >= 3, "found no FetchContent_Declare in the build files");
        for (const QString &d : declared) {
            bool named = false;
            for (const Component &c : all) named = named || c.fetch == d;
            QVERIFY2(named, qPrintable(QStringLiteral("the build fetches %1, which resources/licenses/manifest.json does not name").arg(d)));
        }
        // and what the manifest says is fetched is, and at the version the build sets
        for (const Component &c : all) {
            if (!c.fetch.isEmpty()) QVERIFY2(declared.contains(c.fetch), qPrintable(c.id + " is not fetched by the build"));
            if (c.versionVar.isEmpty()) continue;
            QRegularExpression set(QStringLiteral("set\\(\\s*%1\\s+([^\\s)]+)").arg(QRegularExpression::escape(c.versionVar)));
            const auto m = set.match(cmake);
            QVERIFY2(m.hasMatch(), qPrintable(c.versionVar + " is not set in the build files"));
            QVERIFY2(m.captured(1).startsWith(c.version), qPrintable(QStringLiteral("%1: the manifest says %2, the build says %3").arg(c.id, c.version, m.captured(1))));
        }
        // every Qt module the program links is named by Qt's entry
        QStringList modules;
        const auto fp = QRegularExpression(QStringLiteral("find_package\\(Qt6\\s+REQUIRED\\s+COMPONENTS\\s+([^)]*)\\)")).match(cmake);
        QVERIFY(fp.hasMatch());
        for (const QString &w : fp.captured(1).split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts)) {
            if (w == QLatin1String("Test")) continue;   // (the tests only)
            modules << w;
        }
        modules.removeAll(QStringLiteral("OPTIONAL_COMPONENTS"));
        QVERIFY(modules.contains(QStringLiteral("Widgets")));
        QStringList qtModules;
        for (const Component &c : all)
            if (c.id == QLatin1String("qt")) qtModules = c.modules;
        QVERIFY(!qtModules.isEmpty());
        for (const QString &m : modules) QVERIFY2(qtModules.contains(m), qPrintable(QStringLiteral("Qt module %1 is linked but not in the manifest").arg(m)));
    }
};

JD_TEST(AboutPageTests);

#include "aboutpage_test.moc"
