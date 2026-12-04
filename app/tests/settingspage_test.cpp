#include "testmain.h"

#include "appsettings.h"
#include "autostart.h"
#include "mainwindow.h"
#include "settingspage.h"
#include "leaveout.h"
#include "driveconfig.h"
#include "runnerbridge.h"
#include "synccontroller.h"

#include "app/filescreen.h"
#include "app/icons.h"
#include "app/theme.h"

#include <QAbstractButton>
#include <QCheckBox>
#include <QComboBox>
#include <QDirIterator>
#include <QFileInfo>
#include <QPushButton>
#include <QApplication>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QSettings>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTabWidget>
#include <QDir>
#include <QTemporaryDir>
#include <QTest>

using jd::AppSettings;
using Mode = jd::AppSettings::ProxyMode;

namespace {

template <class T> T *find(QWidget &w, const char *name) { return w.findChild<T *>(QLatin1String(name)); }
QCheckBox *check(QWidget &w, const char *name) { return find<QCheckBox>(w, name); }
QComboBox *combo(QWidget &w, const char *name) { return find<QComboBox>(w, name); }
QLineEdit *edit(QWidget &w, const char *name) { return find<QLineEdit>(w, name); }
QSpinBox *spin(QWidget &w, const char *name) { return find<QSpinBox>(w, name); }
QLabel *label(QWidget &w, const char *name) { return find<QLabel>(w, name); }
void choose(QComboBox *c, const QString &text)
{
    const int i = c->findText(text);
    QVERIFY2(i >= 0, qPrintable(text));
    c->setCurrentIndex(i);
}
bool shown(QWidget &page, QWidget *w) { return w && w->isVisibleTo(&page); }
// What a person does in a field: types, then leaves it (Enter).
void typeIn(QLineEdit *e, const QString &text)
{
    e->clear();
    QTest::keyClicks(e, text);
    QTest::keyClick(e, Qt::Key_Return);
}

// An autostart that cannot be had, and one that fails.
class NoAutostart : public jd::Autostart {
public:
    bool available() const override { return false; }
    bool enabled() const override { return false; }
    bool setEnabled(bool, QString *) override { return false; }
};

} // namespace

class SettingsPageTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    QString m_ini;
    std::shared_ptr<jd::MemorySecretStore> m_secrets;
    std::unique_ptr<QSettings> m_store;
    std::unique_ptr<AppSettings> m_settings;
    std::unique_ptr<jd::Autostart> m_autostart;
    std::unique_ptr<jd::SettingsPage> m_page;

    QString autostartFile() const { return m_tmp.filePath(QStringLiteral("%1-autostart/jeffdrive.desktop").arg(QTest::currentTestFunction())); }
    // Whether the entry is there: its file on Linux, the object's own say elsewhere.
    bool entryThere() const
    {
#ifdef JD_AUTOSTART_DESKTOP_ENTRY
        return QFileInfo(autostartFile()).isFile();
#else
        return m_autostart->enabled();
#endif
    }
    void build(jd::Autostart *own = nullptr)
    {
        m_page.reset();
        m_settings.reset();
        m_store = std::make_unique<QSettings>(m_ini, QSettings::IniFormat);
        m_settings = std::make_unique<AppSettings>(m_store.get(), m_secrets);
        if (own) {
            m_page = std::make_unique<jd::SettingsPage>(m_settings.get(), own);
        } else {
            m_autostart = jd::makeTestAutostart(QFileInfo(autostartFile()).absolutePath(), QStringLiteral("/opt/Jeff Drive/jeffdrive"));
            m_page = std::make_unique<jd::SettingsPage>(m_settings.get(), m_autostart.get());
        }
        m_page->resize(720, 520);
        m_page->show();
    }

private Q_SLOTS:
    void init()
    {
        m_ini = m_tmp.filePath(QStringLiteral("settings-%1.ini").arg(QTest::currentTestFunction()));
        QFile::remove(m_ini);
        m_secrets = std::make_shared<jd::MemorySecretStore>();
        build();
    }
    void cleanup()
    {
        m_page.reset();
        m_settings.reset();
        jp::applyUiTheme(1);
    }

    void onlyTabsWithContentAreShown()
    {
        QCOMPARE(m_page->tabTitles(), QStringList({"General", "Syncing", "Leave Out"}));
        QCOMPARE(m_page->tabKeys(), QStringList({"general", "syncing", "leaveout"}));
        auto *tabs = m_page->findChild<QTabWidget *>();
        QVERIFY(tabs);
        QCOMPARE(tabs->count(), 3);
        for (int i = 0; i < tabs->count(); ++i) {
            tabs->setCurrentIndex(i);
            int controls = 0;
            for (QWidget *c : tabs->widget(i)->findChildren<QWidget *>())
                if (qobject_cast<QCheckBox *>(c) || qobject_cast<QComboBox *>(c) || qobject_cast<QLineEdit *>(c)) ++controls;
            QVERIFY2(controls > 0, "a tab with nothing on it");
        }
        // a later tab joins the bar when it has its content
        auto *later = new QLabel("later", nullptr);
        m_page->addTab("history", "History", later);
        QCOMPARE(m_page->tabTitles(), QStringList({"General", "Syncing", "Leave Out", "History"}));
        for (const char *missing : {"Drives"}) QVERIFY(!m_page->tabTitles().contains(QLatin1String(missing)));
        m_page->showTab("history");
        QCOMPARE(m_page->currentTab(), QString("history"));
    }
    void theSettingsPageIsInTheMainWindow()
    {
        jd::SyncController c;
        jd::MainWindow w(&c, true);
        w.setSettings(m_settings.get(), m_autostart.get());
        w.show();
        w.showPage("settings");
        QCOMPARE(w.screen()->currentPage(), QString("settings"));
        auto *page = w.findChild<jd::SettingsPage *>();
        QVERIFY(page);
        QCOMPARE(page->tabTitles(), QStringList({"General", "Syncing", "Leave Out"}));
    }
    void theAutostartBoxFollowsTheFile()
    {
        QCheckBox *box = check(*m_page, "autostartCheck");
        QVERIFY(shown(*m_page, box));
        QCOMPARE(box->text(), QString("Start JeffDrive when I sign in"));
        QVERIFY(!box->isChecked());
        QVERIFY(!entryThere());
        box->click();
        QVERIFY(box->isChecked());
        QVERIFY(entryThere());
        QVERIFY(m_autostart->enabled());
        // removed behind the page's back: the box says so the next time it is looked at
#ifdef JD_AUTOSTART_DESKTOP_ENTRY
        QVERIFY(QFile::remove(autostartFile()));
#else
        QVERIFY(m_autostart->setEnabled(false));
#endif
        m_page->refresh();
        QVERIFY(!box->isChecked());
        // put there by something else
        QVERIFY(m_autostart->setEnabled(true));
        m_page->hide();
        m_page->show();
        QVERIFY(box->isChecked());
        box->click();
        QVERIFY(!entryThere());
        QVERIFY(!box->isChecked());
        QVERIFY(!shown(*m_page, label(*m_page, "autostartProblem")));
    }
    void aFailedAutostartIsSaidAndTheBoxGoesBack()
    {
#ifndef JD_AUTOSTART_DESKTOP_ENTRY
        QSKIP("A blocked entry folder is how the desktop-entry (Linux) autostart fails; the in-memory one never does.");
#else
        QFile blocker(m_tmp.filePath("blocker"));
        QVERIFY(blocker.open(QIODevice::WriteOnly));
        blocker.close();
        auto bad = jd::makeDesktopEntryAutostart(m_tmp.filePath("blocker/autostart"), "/opt/jd/jeffdrive");
        build(bad.get());
        QCheckBox *box = check(*m_page, "autostartCheck");
        box->click();
        QVERIFY(!box->isChecked());
        QVERIFY(shown(*m_page, label(*m_page, "autostartProblem")));
        QVERIFY(!label(*m_page, "autostartProblem")->text().isEmpty());
        m_page.reset();
#endif
    }
    void theAutostartChoiceIsHiddenWhereItCannotBeHad()
    {
        NoAutostart none;
        build(&none);
        QVERIFY(!shown(*m_page, check(*m_page, "autostartCheck")));
        m_page.reset();
    }
    void theThemeChoiceAppliesAndPersists()
    {
        QComboBox *theme = combo(*m_page, "themeCombo");
        QVERIFY(theme);
        QStringList items;
        for (int i = 0; i < theme->count(); ++i) items << theme->itemText(i);
        QCOMPARE(items, QStringList({"Use system setting", "Light", "Dark"}));
        QCOMPARE(theme->currentIndex(), 0);
        choose(theme, "Dark");
        QCOMPARE(m_settings->theme(), 2);
        QVERIFY(jp::uiDark());
        QVERIFY(QApplication::palette().color(QPalette::Window).lightness() < 128);   // (every open window takes the application's colors)
        QCOMPARE(m_store->value("ui/theme").toInt(), 2);
        choose(theme, "Light");
        QVERIFY(!jp::uiDark());
        QVERIFY(QApplication::palette().color(QPalette::Window).lightness() > 128);
        QCOMPARE(m_store->value("ui/theme").toInt(), 1);
        build();   // a page made later shows what was chosen
        QCOMPARE(combo(*m_page, "themeCombo")->currentText(), QString("Light"));
    }
    void theNoticeChoiceIsSavedAndStartsOn()
    {
        QCheckBox *box = check(*m_page, "conflictNoticeCheck");
        QCOMPARE(box->text(), QString("Show a notice when a file is kept twice"));
        QVERIFY(box->isChecked());
        box->click();
        QVERIFY(!m_settings->conflictNotice());
        build();
        QVERIFY(!check(*m_page, "conflictNoticeCheck")->isChecked());
    }
    void aSpeedLimitReachesTheLiveLimiter()
    {
        m_page->showTab("syncing");
        QComboBox *mode = combo(*m_page, "uploadMode");
        QVERIFY(mode);
        QCOMPARE(mode->currentText(), QString("No limit"));
        QVERIFY(!shown(*m_page, spin(*m_page, "uploadValue")));
        const auto live = m_settings->limits();
        choose(mode, "Limit to");
        QVERIFY(shown(*m_page, spin(*m_page, "uploadValue")));
        QVERIFY(spin(*m_page, "uploadValue")->value() > 0);
        spin(*m_page, "uploadValue")->setValue(512);
        choose(combo(*m_page, "uploadUnit"), "KB/s");
        QCOMPARE(live->upload.rate(), uint64_t(512 * 1024));
        QCOMPARE(live->download.rate(), uint64_t(0));
        choose(combo(*m_page, "uploadUnit"), "MB/s");   // (512 MB/s: the value stays, the unit changes)
        QCOMPARE(live->upload.rate(), uint64_t(512) * 1024 * 1024);
        spin(*m_page, "uploadValue")->setValue(2);
        QCOMPARE(live->upload.rate(), uint64_t(2) * 1024 * 1024);
        QCOMPARE(m_store->value("sync/uploadBytesPerSecond").toULongLong(), quint64(2 * 1024 * 1024));
        // the download limit is its own
        choose(combo(*m_page, "downloadMode"), "Limit to");
        choose(combo(*m_page, "downloadUnit"), "KB/s");
        spin(*m_page, "downloadValue")->setValue(100);
        QCOMPARE(live->download.rate(), uint64_t(100 * 1024));
        QCOMPARE(live->upload.rate(), uint64_t(2) * 1024 * 1024);
        // No limit is zero
        choose(mode, "No limit");
        QCOMPARE(live->upload.rate(), uint64_t(0));
        QVERIFY(!shown(*m_page, spin(*m_page, "uploadValue")));
        QCOMPARE(m_store->value("sync/uploadBytesPerSecond").toULongLong(), quint64(0));
    }
    void aLimitBelowTheSlowestIsRefusedAndZeroIsNoLimit()
    {
        m_page->showTab("syncing");
        choose(combo(*m_page, "uploadMode"), "Limit to");
        choose(combo(*m_page, "uploadUnit"), "KB/s");
        spin(*m_page, "uploadValue")->setValue(200);
        const auto live = m_settings->limits();
        QCOMPARE(live->upload.rate(), uint64_t(200 * 1024));
        spin(*m_page, "uploadValue")->setValue(8);
        QCOMPARE(live->upload.rate(), uint64_t(200 * 1024));   // (kept)
        QLabel *problem = label(*m_page, "speedProblem");
        QVERIFY(shown(*m_page, problem));
        QVERIFY(problem->text().contains("16 KB/s"));
        spin(*m_page, "uploadValue")->setValue(300);
        QVERIFY(!shown(*m_page, problem));
        QCOMPARE(live->upload.rate(), uint64_t(300 * 1024));
        spin(*m_page, "uploadValue")->setValue(0);   // 0 is not a limit of nothing: it is no limit
        QCOMPARE(live->upload.rate(), uint64_t(0));
        QCOMPARE(combo(*m_page, "uploadMode")->currentText(), QString("No limit"));
    }
    void aSavedLimitIsShownInTheUnitThatFitsIt()
    {
        m_settings->setUploadLimit(3 * 1024 * 1024);
        m_settings->setDownloadLimit(1536 * 1024);
        build();
        m_page->showTab("syncing");
        QCOMPARE(combo(*m_page, "uploadMode")->currentText(), QString("Limit to"));
        QCOMPARE(spin(*m_page, "uploadValue")->value(), 3);
        QCOMPARE(combo(*m_page, "uploadUnit")->currentText(), QString("MB/s"));
        QCOMPARE(spin(*m_page, "downloadValue")->value(), 1536);
        QCOMPARE(combo(*m_page, "downloadUnit")->currentText(), QString("KB/s"));
    }
    void theProxyChoicesAndTheManualFields()
    {
        m_page->showTab("syncing");
        QComboBox *mode = combo(*m_page, "proxyMode");
        QStringList items;
        for (int i = 0; i < mode->count(); ++i) items << mode->itemText(i);
        QCOMPARE(items, QStringList({"Use system setting", "No proxy", "Manual"}));
        QVERIFY(!shown(*m_page, edit(*m_page, "proxyHost")));
        choose(mode, "No proxy");
        QVERIFY(m_settings->proxy().mode == Mode::None);
        QVERIFY(!shown(*m_page, edit(*m_page, "proxyHost")));
        choose(mode, "Manual");
        QVERIFY(shown(*m_page, edit(*m_page, "proxyHost")));
        QVERIFY(shown(*m_page, edit(*m_page, "proxyPort")));
        QVERIFY(shown(*m_page, edit(*m_page, "proxyUser")));
        QVERIFY(shown(*m_page, edit(*m_page, "proxyPassword")));
        QCOMPARE(edit(*m_page, "proxyPassword")->echoMode(), QLineEdit::Password);
        typeIn(edit(*m_page, "proxyHost"), "proxy.example.com");
        typeIn(edit(*m_page, "proxyPort"), "3128");
        typeIn(edit(*m_page, "proxyUser"), "jeff");
        const AppSettings::Proxy p = m_settings->proxy();
        QVERIFY(p.mode == Mode::Manual);
        QCOMPARE(p.host, QString("proxy.example.com"));
        QCOMPARE(p.port, 3128);
        QCOMPARE(p.user, QString("jeff"));
        QVERIFY(!shown(*m_page, label(*m_page, "proxyProblem")));
        QVERIFY(shown(*m_page, label(*m_page, "proxyNote")));
        QCOMPARE(label(*m_page, "proxyNote")->text(), QString("Takes effect the next time JeffDrive starts."));
    }
    void anInvalidHostOrPortIsRefusedWithTheReasonShown()
    {
        m_page->showTab("syncing");
        choose(combo(*m_page, "proxyMode"), "Manual");
        QLabel *problem = label(*m_page, "proxyProblem");
        QVERIFY(shown(*m_page, problem));   // (no host yet)
        typeIn(edit(*m_page, "proxyHost"), "proxy.example.com");
        typeIn(edit(*m_page, "proxyPort"), "3128");
        QVERIFY(!shown(*m_page, problem));
        QCOMPARE(m_settings->proxy().port, 3128);
        typeIn(edit(*m_page, "proxyPort"), "70000");
        QVERIFY(shown(*m_page, problem));
        QVERIFY(problem->text().contains("65535"));
        QCOMPARE(m_settings->proxy().port, 3128);   // (the last good one is kept)
        typeIn(edit(*m_page, "proxyPort"), "3128");
        typeIn(edit(*m_page, "proxyHost"), "http://proxy.example.com");
        QVERIFY(shown(*m_page, problem));
        QCOMPARE(m_settings->proxy().host, QString("proxy.example.com"));
        typeIn(edit(*m_page, "proxyHost"), "other.example.com");
        QVERIFY(!shown(*m_page, problem));
        QCOMPARE(m_settings->proxy().host, QString("other.example.com"));
    }
    void theProxyPasswordGoesOnlyToTheSecretStore()
    {
        m_page->showTab("syncing");
        const QString fake = QStringLiteral("fake-pw-93b0aa17");
        choose(combo(*m_page, "proxyMode"), "Manual");
        typeIn(edit(*m_page, "proxyHost"), "proxy.example.com");
        typeIn(edit(*m_page, "proxyPort"), "3128");
        typeIn(edit(*m_page, "proxyUser"), "jeff");
        typeIn(edit(*m_page, "proxyPassword"), fake);
        QTRY_COMPARE(m_secrets->value(AppSettings::kProxyPasswordName), fake);
        QTRY_VERIFY(m_settings->proxyPasswordSet());
        m_store->sync();
        QDirIterator it(m_tmp.path(), QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            QFile f(it.next());
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVERIFY2(!f.readAll().contains(fake.toUtf8()), qPrintable(f.fileName()));
        }
        // a page made later does not show it (it only says one is kept)
        build();
        m_page->showTab("syncing");
        QVERIFY(edit(*m_page, "proxyPassword")->text().isEmpty());
        QVERIFY(!edit(*m_page, "proxyPassword")->placeholderText().isEmpty());
        // and a password the store would not keep is said
        m_secrets->failWith(jd::SecretError::NoStoreAvailable);
        typeIn(edit(*m_page, "proxyPassword"), "another-fake-pw");
        QTRY_VERIFY(shown(*m_page, label(*m_page, "proxyProblem")));
    }
    void theProcessorChoiceIsSavedAndSaysWhenItApplies()
    {
        m_page->showTab("syncing");
        QCheckBox *box = check(*m_page, "processorCheck");
        QCOMPARE(box->text(), QString("Use no more than half the processor while syncing"));
        QVERIFY(box->isChecked());
        box->click();
        QVERIFY(!m_settings->halfProcessor());
        QCOMPARE(label(*m_page, "processorNote")->text(), QString("Takes effect the next time JeffDrive starts."));
        QVERIFY(shown(*m_page, label(*m_page, "processorNote")));
    }
    void noControlThatDoesNothingIsOffered()
    {
        for (QCheckBox *c : m_page->findChildren<QCheckBox *>()) {
            QVERIFY2(!c->text().contains("metered", Qt::CaseInsensitive), "metered");
            QVERIFY2(!c->text().contains("battery", Qt::CaseInsensitive), "battery");
        }
        for (QLabel *l : m_page->findChildren<QLabel *>()) QVERIFY2(!l->text().contains("Language"), "language");
        for (QPushButton *b : m_page->findChildren<QPushButton *>())   // (no Save, no OK: changes apply at once; the Leave Out list has its own three)
            QVERIFY2(QStringList({"leaveOutAdd", "leaveOutRemove", "leaveOutDefaults"}).contains(b->objectName()), qPrintable(b->objectName()));
    }
    void everyControlIsReachableByKeyboardAndHasAName()
    {
        auto *tabs = m_page->findChild<QTabWidget *>();
        for (int i = 0; i < tabs->count(); ++i) {
            tabs->setCurrentIndex(i);
            choose(combo(*m_page, "proxyMode"), "Manual");   // (the most controls showing)
            for (QWidget *c : tabs->widget(i)->findChildren<QWidget *>()) {
                if (!(qobject_cast<QCheckBox *>(c) || qobject_cast<QComboBox *>(c) || qobject_cast<QSpinBox *>(c) || qobject_cast<QLineEdit *>(c))) continue;
                if (c->objectName().startsWith("qt_") || !c->isVisibleTo(m_page.get())) continue;
                QVERIFY2(c->focusPolicy() != Qt::NoFocus, qPrintable(c->objectName()));
                QVERIFY2(!c->accessibleName().isEmpty(), qPrintable(c->objectName()));
            }
        }
    }
    // ---- the Leave Out tab
    QStringList rows()
    {
        QStringList r;
        auto *list = m_page->findChild<QListWidget *>("leaveOutList");
        for (int i = 0; list && i < list->count(); ++i) r << list->item(i)->text();
        return r;
    }
    void addName(const QString &text)
    {
        m_page->showTab("leaveout");
        QLineEdit *field = edit(*m_page, "leaveOutField");
        field->setText(text);
        find<QPushButton>(*m_page, "leaveOutAdd")->click();
    }
    QStringList defaults() const
    {
        QStringList d;
        for (const std::string &x : jd::LeaveOutList::defaults()) d << QString::fromStdString(x);
        return d;
    }

    void theLeaveOutTabShowsTheDefaultsAndTwoQuietSentences()
    {
        m_page->showTab("leaveout");
        QCOMPARE(m_page->currentTab(), QString("leaveout"));
        QCOMPARE(rows(), defaults());
        QCOMPARE(rows(), QStringList({"*.tmp", "~$*", ".~lock.*#", "Thumbs.db", "desktop.ini", ".DS_Store", "node_modules"}));
        QCOMPARE(label(*m_page, "leaveOutNoteSyncs")->text(), QString("JeffDrive does not sync files or folders with these names on this computer."));
        QCOMPARE(label(*m_page, "leaveOutNoteSafe")->text(), QString("Leaving a name out never deletes anything. Files already in your drive stay there."));
        QVERIFY(shown(*m_page, label(*m_page, "leaveOutNoteSyncs")));
        QVERIFY(!shown(*m_page, label(*m_page, "leaveOutProblem")));
        QVERIFY(!find<QPushButton>(*m_page, "leaveOutRemove")->isEnabled());   // (nothing chosen)
    }
    void theLeaveOutEntryHasACaseNoteThatFitsAtTheMinimumWidth()
    {
        m_page->showTab("leaveout");
        QLabel *n = label(*m_page, "leaveOutNoteCase");
        QVERIFY(n);
        QCOMPARE(n->text(), QString::fromUtf8("Capital and small letters must match. For example, \xE2\x80\x9C*.tmp\xE2\x80\x9D does not leave out \xE2\x80\x9CNOTES.TMP\xE2\x80\x9D."));
        QVERIFY(shown(*m_page, n));
        m_page->resize(m_page->minimumSizeHint().width(), 520);
        QTRY_VERIFY(n->width() > 0);
        QTRY_VERIFY(n->height() >= n->heightForWidth(n->width()));
        QVERIFY(n->wordWrap());
        QVERIFY(n->geometry().right() <= m_page->width());
    }
    void aNameAddedJoinsTheListAndIsKept()
    {
        addName("  *.bak ");
        QCOMPARE(rows(), defaults() << "*.bak");
        QVERIFY(edit(*m_page, "leaveOutField")->text().isEmpty());
        QVERIFY(!shown(*m_page, label(*m_page, "leaveOutProblem")));
        QCOMPARE(m_settings->leaveOutNames(), defaults() << "*.bak");
        // persistence: a new settings object on the same file has it
        build();
        m_page->showTab("leaveout");
        QCOMPARE(rows(), defaults() << "*.bak");
        // Enter in the field adds too
        QLineEdit *field = edit(*m_page, "leaveOutField");
        field->setText("Cache");
        QTest::keyClick(field, Qt::Key_Return);
        QCOMPARE(rows(), defaults() << "*.bak" << "Cache");
    }
    void aNameThatBreaksARuleIsRefusedWithItsReasonUnderTheField()
    {
        const QList<QPair<QString, QString>> cases = {
            {"a/b", "A name has no slashes. It matches one file or folder name, not a path."},
            {"a\\b", "A name has no backslashes. It matches one file or folder name, not a path."},
            {"*", "A name needs at least one character besides * and ?. Otherwise it would leave out everything."},
            {"*?*", "A name needs at least one character besides * and ?. Otherwise it would leave out everything."},
            {QString(101, 'a'), "A name can be at most 100 bytes long."},
            {"THUMBS.DB", "That name is already on the list."},
            {"", "Type a name first."},
        };
        for (const auto &c : cases) {
            addName(c.first);
            QCOMPARE(label(*m_page, "leaveOutProblem")->text(), c.second);
            QVERIFY2(shown(*m_page, label(*m_page, "leaveOutProblem")), qPrintable(c.first));
            QCOMPARE(rows(), defaults());
            QCOMPARE(edit(*m_page, "leaveOutField")->text(), c.first);   // (what was typed stays, to be fixed)
        }
        // typing again clears the reason; a good name goes in
        edit(*m_page, "leaveOutField")->clear();
        QTest::keyClicks(edit(*m_page, "leaveOutField"), "ok");
        QVERIFY(!shown(*m_page, label(*m_page, "leaveOutProblem")));
        // 200 names is the most
        for (int i = rows().size(); i < 200; ++i) QVERIFY(m_settings->addLeaveOut(QString("n%1").arg(i)));
        addName("one-too-many");
        QCOMPARE(label(*m_page, "leaveOutProblem")->text(), QString("The list can hold at most 200 names."));
        QCOMPARE(rows().size(), 200);
    }
    void aChosenNameIsRemoved()
    {
        m_page->showTab("leaveout");
        auto *list = m_page->findChild<QListWidget *>("leaveOutList");
        QPushButton *remove = find<QPushButton>(*m_page, "leaveOutRemove");
        list->setCurrentRow(1);
        QVERIFY(remove->isEnabled());
        remove->click();
        QStringList want = defaults();
        want.removeAt(1);
        QCOMPARE(rows(), want);
        QCOMPARE(m_settings->leaveOutNames(), want);
        QVERIFY(!remove->isEnabled());
        // an empty list is a list the person made: it stays empty after a restart
        for (const QString &n : m_settings->leaveOutNames()) m_settings->removeLeaveOut(n);
        build();
        m_page->showTab("leaveout");
        QVERIFY(rows().isEmpty());
        QVERIFY(m_settings->leaveOutNames().isEmpty());
    }
    void restoreDefaultsAsksFirstAndCancelIsTheDefault()
    {
        addName("*.bak");
        QPushButton *restore = find<QPushButton>(*m_page, "leaveOutDefaults");
        QCOMPARE(restore->text(), QString("Restore Defaults"));
        restore->click();
        auto *box = m_page->findChild<QMessageBox *>("confirmLeaveOutDefaults");
        QVERIFY(box);
        QVERIFY(box->isVisible());
        QCOMPARE(box->defaultButton(), box->button(QMessageBox::Cancel));
        QCOMPARE(box->button(QMessageBox::Yes)->text(), QString("Restore Defaults"));
        QCOMPARE(box->button(QMessageBox::Cancel)->text(), QString("Cancel"));
        box->button(QMessageBox::Cancel)->click();
        QCOMPARE(rows(), defaults() << "*.bak");
        restore->click();
        box = m_page->findChild<QMessageBox *>("confirmLeaveOutDefaults");
        QVERIFY(box);
        box->button(QMessageBox::Yes)->click();
        QCOMPARE(rows(), defaults());
        QVERIFY(m_settings->leaveOutIsDefault());
        build();
        QCOMPARE(m_settings->leaveOutNames(), defaults());
    }
    void theEngineReceivesTheListAtStartAndWhileRunning()
    {
        QVERIFY(m_settings->addLeaveOut("*.bak"));
        const AppSettings::TuningPlan plan = m_settings->tuningPlan();
        std::vector<std::string> want;
        const QStringList withBak = defaults() << "*.bak";
        for (const QString &n : withBak) want.push_back(n.toStdString());
        QVERIFY(plan.leaveOut == want);
        const jd::StoreTuning t = AppSettings::resolveTuning(plan, "file:///x", nullptr);
        QVERIFY(t.leaveOut == want);
        // a change tells the program, which gives it to the running sync
        QSignalSpy changed(m_settings.get(), &AppSettings::leaveOutChanged);
        m_settings->removeLeaveOut("*.bak");
        m_settings->restoreLeaveOutDefaults();
        m_settings->addLeaveOut("zzz");
        QCOMPARE(changed.count(), 3);
    }
    void aRunningSyncGetsTheListFromTheSettingsAndLeavesAFileOut()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir().mkpath(dir.filePath("bucket")));
        QVERIFY(QDir().mkpath(dir.filePath("folder")));
        jd::SyncController controller;
        jd::DriveConfig cfg;
        cfg.folder = dir.filePath("folder");
        cfg.endpoint = "file://" + dir.filePath("bucket");
        cfg.accessKey = "TESTACCESSKEY";
        cfg.secretKey = "TESTSECRETKEY";
        cfg.computerName = "Desk";
        const jd::StoreTuning tuning = AppSettings::resolveTuning(m_settings->tuningPlan(), cfg.endpoint, nullptr);
        auto bridge = jd::RunnerBridge::open(&controller, cfg, dir.filePath("state"), tuning);
        QVERIFY(bridge);
        QCOMPARE(int(bridge->runner().device().leaveOut()->patterns().size()), 7);
        QVERIFY(bridge->runner().device().leaveOut()->matches("scratch.TMP"));
        // the settings change reaches the device (the shell does this at once for a running sync)
        QVERIFY(m_settings->addLeaveOut("*.bak"));
        std::vector<std::string> names;
        for (const QString &n : m_settings->leaveOutNames()) names.push_back(n.toStdString());
        bridge->runner().setLeaveOut(names);
        QVERIFY(bridge->runner().device().leaveOut()->matches("a.bak"));
        bridge->quit();
    }
    void everyLabelIsPlainText()
    {
        for (QLabel *l : m_page->findChildren<QLabel *>()) QVERIFY2(l->textFormat() == Qt::PlainText, qPrintable(l->objectName()));
    }
};

JD_TEST(SettingsPageTests);

#include "settingspage_test.moc"
