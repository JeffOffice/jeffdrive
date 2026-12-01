#include "testmain.h"

#include "appsettings.h"
#include "autostart.h"
#include "mainwindow.h"
#include "settingspage.h"

#include "app/theme.h"

#include <QDir>
#include <functional>
#include <QLineEdit>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QPointer>
#include <QListWidget>
#include <QPushButton>
#include "app/icons.h"
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

using jd::AppSettings;

// Pictures of the Settings page for people to look at: runs only when JD_SETTINGS_SHOT_DIR names a folder (applyUiTheme changes the
// whole program's style). Each is taken in the light and the dark theme, in the main window. Nothing here touches the person's own
// settings, password store, or sign-in folder: the settings file, the secrets, and the entry folder are temporary.
class SettingsShotTests : public QObject {
    Q_OBJECT
    QString m_dir;
    int m_n = 0;
    QTemporaryDir m_tmp;
    QPointer<QWidget> m_overlay;

    bool grab(jd::MainWindow &w, const QString &name, int theme)
    {
        w.resize(960, 680);
        w.show();
        if (!QTest::qWaitForWindowExposed(&w)) return false;
        QCoreApplication::processEvents();
        QPixmap shot = w.grab();
        if (m_overlay) {   // (a question is a window of its own: it is drawn over the page, dimmed, where it would be)
            QPainter p(&shot);
            p.fillRect(shot.rect(), QColor(0, 0, 0, 90));
            const QPixmap box = m_overlay->grab();
            p.drawPixmap((shot.width() - box.width()) / 2, (shot.height() - box.height()) / 2, box);
        }
        return shot.save(QStringLiteral("%1/%2-%3-%4.png").arg(m_dir).arg(m_n, 2, 10, QLatin1Char('0')).arg(name, theme == 1 ? "light" : "dark"));
    }
    // One picture in each theme of the page on `tab`, after `arrange` has put the settings and fields as the picture shows them.
    template <class F> void eachTheme(const QString &name, const char *tab, F &&arrange)
    {
        ++m_n;
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            QSettings store(m_tmp.filePath(QStringLiteral("shots-%1-%2.ini").arg(m_n).arg(theme)), QSettings::IniFormat);
            AppSettings settings(&store, std::make_shared<jd::MemorySecretStore>());
            auto autostart = jd::makeTestAutostart(m_tmp.filePath(QStringLiteral("autostart-%1-%2").arg(m_n).arg(theme)), QStringLiteral("/opt/JeffDrive/jeffdrive"));
            jd::SyncController controller;
            jd::MainWindow w(&controller, true);
            w.setSettings(&settings, autostart.get());
            w.setDriveSource([] {
                jd::DriveConfig c;
                c.folder = QStringLiteral("/home/alex/Home");
                c.endpoint = QStringLiteral("https://0123456789abcdef0123456789abcdef.r2.cloudflarestorage.com");
                c.bucket = QStringLiteral("alex-files");
                c.prefix = QStringLiteral("jeffdrive/");
                c.computerName = QStringLiteral("Desk");
                c.encrypted = true;
                return std::optional<jd::DriveConfig>(c);
            });
            w.setConnectionSource([] { return std::optional<jd::ConnectionInfo>(jd::ConnectionInfo{true, "TLSv1.3", "X25519MLKEM768", "TLS_AES_256_GCM_SHA384"}); });
            w.showPage("settings");
            auto *page = w.findChild<jd::SettingsPage *>();
            QVERIFY(page);
            arrange(settings, *autostart);
            w.resize(960, 680);
            w.show();   // (the page reads the settings when it is shown: what is typed comes after)
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            page->refresh();
            page->showTab(QLatin1String(tab));
            arrange2(*page);
            QVERIFY(grab(w, name, theme));
        }
    }
    std::function<void(jd::SettingsPage &)> arrange2 = [](jd::SettingsPage &) {};

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_SETTINGS_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_SETTINGS_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }

    void generalTab()
    {
        arrange2 = [](jd::SettingsPage &) {};
        eachTheme("general", "general", [](AppSettings &s, jd::Autostart &a) {
            a.setEnabled(true);
            s.setConflictNotice(true);
        });
    }
    void drivesTabWithItsConnection()
    {
        arrange2 = [](jd::SettingsPage &) {};
        eachTheme("drives", "drives", [](AppSettings &, jd::Autostart &) {});
    }
    void syncingTabWithLimitsAndAManualProxy()
    {
        arrange2 = [](jd::SettingsPage &p) {
            // (typed but not finished: what a password looks like while it is being typed)
            p.findChild<QLineEdit *>("proxyPassword")->setText("fake-password-123");
        };
        eachTheme("syncing", "syncing", [](AppSettings &s, jd::Autostart &) {
            s.setUploadLimit(512 * 1024);
            s.setDownloadLimit(2 * 1024 * 1024);
            AppSettings::Proxy p;
            p.mode = AppSettings::ProxyMode::Manual;
            p.host = "proxy.example.com";
            p.port = 3128;
            p.user = "alex";
            s.setProxy(p);
        });
    }
    void syncingTabWithAnInvalidPort()
    {
        arrange2 = [](jd::SettingsPage &p) {
            QLineEdit *port = p.findChild<QLineEdit *>("proxyPort");
            port->setText("70000");
            Q_EMIT port->editingFinished();
        };
        eachTheme("invalid-port", "syncing", [](AppSettings &s, jd::Autostart &) {
            AppSettings::Proxy p;
            p.mode = AppSettings::ProxyMode::Manual;
            p.host = "proxy.example.com";
            p.port = 3128;
            s.setProxy(p);
        });
    }
    // (numbers 06 and 07 are fixed, Leave Out takes 08 and 09: the folder holds the other pages' pictures under the earlier numbers)
    void drivesTab()
    {
        m_n = 5;
        arrange2 = [](jd::SettingsPage &) {};
        eachTheme("drives", "drives", [](AppSettings &, jd::Autostart &) {});
    }
    void disconnectQuestion()
    {
        m_n = 6;
        arrange2 = [this](jd::SettingsPage &p) {
            auto *button = p.findChild<QPushButton *>("disconnectButton");
            QVERIFY(button);
            button->click();
            QMessageBox *box = nullptr;
            QTRY_VERIFY_WITH_TIMEOUT((box = p.findChild<QMessageBox *>("disconnectQuestion")) != nullptr, 10000);
            box->show();
            QVERIFY(QTest::qWaitForWindowExposed(box));
            m_overlay = box;
        };
        eachTheme("disconnect-confirm", "drives", [](AppSettings &, jd::Autostart &) {});
        m_overlay = nullptr;
    }
    void leaveOutTabWithAnAddedName()
    {
        m_n = 7;
        arrange2 = [](jd::SettingsPage &p) { p.findChild<QListWidget *>("leaveOutList")->setCurrentRow(1); };
        eachTheme("leave-out", "leaveout", [](AppSettings &s, jd::Autostart &) { s.addLeaveOut("*.bak"); });
    }
    void leaveOutTabWithARefusedName()
    {
        m_n = 8;
        arrange2 = [](jd::SettingsPage &p) {
            p.findChild<QLineEdit *>("leaveOutField")->setText("Documents/Old");
            p.findChild<QPushButton *>("leaveOutAdd")->click();
        };
        eachTheme("leave-out-invalid", "leaveout", [](AppSettings &, jd::Autostart &) {});
    }
};

JD_TEST(SettingsShotTests);

#include "settingsshots_test.moc"
