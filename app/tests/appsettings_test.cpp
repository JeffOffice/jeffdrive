#include "testmain.h"

#include "appsettings.h"
#include "transferpool.h"

#include "app/icons.h"
#include "app/theme.h"

#include <QDirIterator>
#include <QFile>
#include <QApplication>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

using jd::AppSettings;
using Mode = jd::AppSettings::ProxyMode;

namespace {

QByteArray fileText(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// Every byte of every file under `folder`, to look for a word that must not be in any of them.
bool anyFileHolds(const QString &folder, const QByteArray &word)
{
    QDirIterator it(folder, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext())
        if (fileText(it.next()).contains(word)) return true;
    return false;
}

} // namespace

class AppSettingsTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_tmp;
    QString m_path;
    std::shared_ptr<jd::MemorySecretStore> m_secrets;
    std::unique_ptr<QSettings> m_store;
    std::unique_ptr<AppSettings> m_settings;

    void open()
    {
        m_settings.reset();
        m_store = std::make_unique<QSettings>(m_path, QSettings::IniFormat);
        m_settings = std::make_unique<AppSettings>(m_store.get(), m_secrets);
    }

private Q_SLOTS:
    void init()
    {
        m_path = m_tmp.filePath(QStringLiteral("settings-%1.ini").arg(QTest::currentTestFunction()));
        QFile::remove(m_path);
        m_secrets = std::make_shared<jd::MemorySecretStore>();
        open();
    }
    void cleanup()
    {
        m_settings.reset();
        jp::applyUiTheme(1);   // (the next test class finds the light theme, as it did)
    }

    void theDefaultsAreTheDocumentedOnes()
    {
        const AppSettings &s = *m_settings;
        QCOMPARE(s.theme(), 0);
        QVERIFY(s.conflictNotice());
        QCOMPARE(s.uploadLimit(), quint64(0));
        QCOMPARE(s.downloadLimit(), quint64(0));
        QVERIFY(s.halfProcessor());
        QVERIFY(s.proxy().mode == Mode::System);
        QVERIFY(!s.proxyPasswordSet());
        QCOMPARE(s.limits()->upload.rate(), uint64_t(0));
        QCOMPARE(m_store->allKeys().size(), 0);   // (nothing is written until something changes)
    }
    void aThemeChangeAppliesAtOnceAndPersists()
    {
        QSignalSpy spy(m_settings.get(), &AppSettings::themeChanged);
        QVERIFY(m_settings->setTheme(2));
        QVERIFY(jp::uiDark());
        QVERIFY(QApplication::palette().color(QPalette::Window).lightness() < 128);   // (every open window takes the application's colors)
        QCOMPARE(m_settings->theme(), 2);
        QCOMPARE(spy.count(), 1);
        QVERIFY(fileText(m_path).contains("theme=2"));
        QVERIFY(m_settings->setTheme(1));
        QVERIFY(!jp::uiDark());
        QVERIFY(QApplication::palette().color(QPalette::Window).lightness() > 128);
        QVERIFY(m_settings->setTheme(0));   // (the system decides: nothing is pinned)
        QCOMPARE(m_settings->theme(), 0);
        QVERIFY(m_settings->setTheme(2));
        open();   // a new run reads it back
        QCOMPARE(m_settings->theme(), 2);
        QVERIFY(!m_settings->setTheme(7));
        QCOMPARE(m_settings->theme(), 2);
    }
    void theThemeKeyIsTheOneTheLookReads()
    {
        // (main() hands this key to jp::applyUiTheme)
        m_settings->setTheme(2);
        QCOMPARE(m_store->value("ui/theme").toInt(), 2);
    }
    void aLimitReachesTheLiveLimiterAndPersists()
    {
        const std::shared_ptr<jd::TransferLimits> live = m_settings->limits();   // (what a running sync holds)
        QSignalSpy spy(m_settings.get(), &AppSettings::limitChanged);
        QVERIFY(m_settings->setUploadLimit(512 * 1024));
        QCOMPARE(live->upload.rate(), uint64_t(512 * 1024));
        QCOMPARE(live->download.rate(), uint64_t(0));
        QVERIFY(m_settings->setDownloadLimit(3 * 1024 * 1024));
        QCOMPARE(live->download.rate(), uint64_t(3 * 1024 * 1024));
        QCOMPARE(spy.count(), 2);
        QCOMPARE(m_settings->uploadLimit(), quint64(512 * 1024));
        QVERIFY(fileText(m_path).contains("uploadBytesPerSecond=524288"));
        QCOMPARE(m_settings->tuningPlan().limits.get(), live.get());   // (a drive that starts later is given the same object)
        open();
        QCOMPARE(m_settings->limits()->upload.rate(), uint64_t(512 * 1024));
        QCOMPARE(m_settings->limits()->download.rate(), uint64_t(3 * 1024 * 1024));
    }
    void noLimitIsZeroRate()
    {
        QVERIFY(m_settings->setUploadLimit(1024 * 1024));
        QCOMPARE(m_settings->limits()->upload.rate(), uint64_t(1024 * 1024));
        QVERIFY(m_settings->setUploadLimit(0));
        QCOMPARE(m_settings->limits()->upload.rate(), uint64_t(0));
        QCOMPARE(m_settings->uploadLimit(), quint64(0));
        open();
        QCOMPARE(m_settings->limits()->upload.rate(), uint64_t(0));
    }
    void aLimitOutOfBoundsIsRefusedWithAReason()
    {
        QVERIFY(m_settings->setUploadLimit(100 * 1024));
        QSignalSpy spy(m_settings.get(), &AppSettings::limitChanged);
        for (const quint64 bad : {quint64(1), quint64(16 * 1024 - 1), AppSettings::kMaxLimit + 1}) {
            QString reason;
            QVERIFY(!m_settings->setUploadLimit(bad, &reason));
            QVERIFY(!reason.isEmpty());
            QCOMPARE(m_settings->limits()->upload.rate(), uint64_t(100 * 1024));
        }
        QCOMPARE(spy.count(), 0);
        QVERIFY(m_settings->setUploadLimit(16 * 1024));   // (the bounds themselves are allowed)
        QVERIFY(m_settings->setUploadLimit(AppSettings::kMaxLimit));
    }
    void aManualProxyIsCheckedAndABadOneRefused()
    {
        AppSettings::Proxy good;
        good.mode = Mode::Manual;
        good.host = "proxy.example.com";
        good.port = 3128;
        QVERIFY(AppSettings::validateProxy(good).isEmpty());
        for (const char *h : {"10.0.0.5", "::1", "[2001:db8::1]", "a", "my-proxy_1.corp.example", "PROXY.Example.COM"}) {
            AppSettings::Proxy p = good;
            p.host = h;
            QVERIFY2(AppSettings::validateProxy(p).isEmpty(), h);
        }
        for (const char *h : {"", "   ", "http://proxy.example.com", "proxy.example.com/path", "proxy host", "-bad.example", "bad-.example", "a..b",
                              "999.1.1.1", "proxy:8080", "user@proxy", "pröxy.example", ".example.com"}) {
            AppSettings::Proxy p = good;
            p.host = h;
            QVERIFY2(!AppSettings::validateProxy(p).isEmpty(), h);
            QString reason;
            QVERIFY(!m_settings->setProxy(p, &reason));
            QVERIFY(!reason.isEmpty());
        }
        for (const int port : {0, -1, 65536, 70000, 1000000}) {
            AppSettings::Proxy p = good;
            p.port = port;
            QVERIFY2(!AppSettings::validateProxy(p).isEmpty(), qPrintable(QString::number(port)));
            QVERIFY(!m_settings->setProxy(p));
        }
        QVERIFY(m_settings->proxy().mode == Mode::System);   // (nothing was kept)
        QVERIFY(!m_store->contains("net/proxyHost"));
        QSignalSpy spy(m_settings.get(), &AppSettings::proxyChanged);
        QVERIFY(m_settings->setProxy(good));
        QCOMPARE(spy.count(), 1);
        open();
        QVERIFY(m_settings->proxy() == good);
    }
    void otherProxyModesSaveTheModeAndKeepWhatWasTyped()
    {
        AppSettings::Proxy p;
        p.mode = Mode::Manual;
        p.host = "proxy.example.com";
        p.port = 8080;
        p.user = "jeff";
        QVERIFY(m_settings->setProxy(p));
        AppSettings::Proxy none;
        none.mode = Mode::None;   // (no host here: not looked at)
        QVERIFY(m_settings->setProxy(none));
        QVERIFY(m_settings->proxy().mode == Mode::None);
        QCOMPARE(m_settings->proxy().host, QString("proxy.example.com"));
        QCOMPARE(m_settings->proxy().port, 8080);
        QCOMPARE(m_settings->proxy().user, QString("jeff"));
    }
    void theProxyPasswordIsInTheSecretStoreAndNotInTheSettingsFile()
    {
        const QString fake = QStringLiteral("fake-pw-7d41c9e2");
        AppSettings::Proxy p;
        p.mode = Mode::Manual;
        p.host = "proxy.example.com";
        p.port = 3128;
        p.user = "jeff";
        QVERIFY(m_settings->setProxy(p));
        QSignalSpy saved(m_settings.get(), &AppSettings::proxyPasswordSaved);
        m_settings->setProxyPassword(fake);
        QTRY_COMPARE(saved.count(), 1);
        QVERIFY(saved.first().at(0).toBool());
        QCOMPARE(m_secrets->value(AppSettings::kProxyPasswordName), fake);
        QVERIFY(m_settings->proxyPasswordSet());
        m_store->sync();
        QVERIFY(!fileText(m_path).isEmpty());
        QVERIFY(!fileText(m_path).contains(fake.toUtf8()));
        QVERIFY(!anyFileHolds(m_tmp.path(), fake.toUtf8()));
        open();
        QVERIFY(m_settings->proxyPasswordSet());   // (the flag, not the password, is what the file keeps)
        saved.clear();
        QSignalSpy again(m_settings.get(), &AppSettings::proxyPasswordSaved);
        m_settings->setProxyPassword(QString());
        QTRY_COMPARE(again.count(), 1);
        QVERIFY(!m_secrets->names().contains(AppSettings::kProxyPasswordName));
        QVERIFY(!m_settings->proxyPasswordSet());
    }
    void aPasswordThatCannotBeKeptSaysSo()
    {
        m_secrets->failWith(jd::SecretError::NoStoreAvailable);
        QSignalSpy saved(m_settings.get(), &AppSettings::proxyPasswordSaved);
        m_settings->setProxyPassword("fake-pw-7d41c9e2");
        QTRY_COMPARE(saved.count(), 1);
        QVERIFY(!saved.first().at(0).toBool());
        QVERIFY(!saved.first().at(1).toString().isEmpty());
        QVERIFY(!m_settings->proxyPasswordSet());
        QVERIFY(!anyFileHolds(m_tmp.path(), "fake-pw-7d41c9e2"));
    }
    void theDriveIsToldTheProxyAndTheWorkers()
    {
        AppSettings::Proxy p;
        p.mode = Mode::Manual;
        p.host = "proxy.example.com";
        p.port = 3128;
        p.user = "jeff";
        QVERIFY(m_settings->setProxy(p));
        QSignalSpy saved(m_settings.get(), &AppSettings::proxyPasswordSaved);
        m_settings->setProxyPassword("fake-pw-7d41c9e2");
        QTRY_COMPARE(saved.count(), 1);
        jd::StoreTuning t = AppSettings::resolveTuning(m_settings->tuningPlan(), "https://s3.example.com", m_secrets.get());
        QCOMPARE(t.proxyUrl, std::string("http://proxy.example.com:3128"));
        QCOMPARE(t.proxyUser, std::string("jeff"));
        QCOMPARE(t.proxyPassword, std::string("fake-pw-7d41c9e2"));
        QCOMPARE(t.transfers, 0);   // (the engine's own rule: half the processor)
        QCOMPARE(t.limits.get(), m_settings->limits().get());
        m_settings->setHalfProcessor(false);
        QCOMPARE(AppSettings::resolveTuning(m_settings->tuningPlan(), "https://s3.example.com", m_secrets.get()).transfers, jd::kMaxTransfers);
        // an address with colons is written in brackets; no user name, no password
        p.host = "2001:db8::1";
        p.user.clear();
        QVERIFY(m_settings->setProxy(p));
        t = AppSettings::resolveTuning(m_settings->tuningPlan(), "https://s3.example.com", m_secrets.get());
        QCOMPARE(t.proxyUrl, std::string("http://[2001:db8::1]:3128"));
        QVERIFY(t.proxyUser.empty() && t.proxyPassword.empty());
    }
    void noProxyAndTheSystemProxy()
    {
        QUrl asked;
        const AppSettings::SystemProxyLookup lookup = [&asked](const QNetworkProxyQuery &q) {
            asked = q.url();
            return QList<QNetworkProxy>{QNetworkProxy(QNetworkProxy::HttpProxy, "sys.example.com", 8888)};
        };
        const QString endpoint = "https://s3.example.com:9000";
        // system setting: the answer for the drive's own address
        QCOMPARE(AppSettings::resolveTuning(m_settings->tuningPlan(), endpoint, m_secrets.get(), lookup).proxyUrl, std::string("http://sys.example.com:8888"));
        QCOMPARE(asked.host(), QString("s3.example.com"));
        // nothing from the system: no proxy
        const AppSettings::SystemProxyLookup nothing = [](const QNetworkProxyQuery &) { return QList<QNetworkProxy>{QNetworkProxy(QNetworkProxy::NoProxy)}; };
        QVERIFY(AppSettings::resolveTuning(m_settings->tuningPlan(), endpoint, m_secrets.get(), nothing).proxyUrl.empty());
        const AppSettings::SystemProxyLookup empty = [](const QNetworkProxyQuery &) { return QList<QNetworkProxy>(); };
        QVERIFY(AppSettings::resolveTuning(m_settings->tuningPlan(), endpoint, m_secrets.get(), empty).proxyUrl.empty());
        // a proxy kind the engine cannot use is no proxy
        const AppSettings::SystemProxyLookup socks = [](const QNetworkProxyQuery &) { return QList<QNetworkProxy>{QNetworkProxy(QNetworkProxy::Socks5Proxy, "s.example.com", 1080)}; };
        QVERIFY(AppSettings::resolveTuning(m_settings->tuningPlan(), endpoint, m_secrets.get(), socks).proxyUrl.empty());
        // "No proxy" asks nobody
        AppSettings::Proxy none;
        none.mode = Mode::None;
        QVERIFY(m_settings->setProxy(none));
        asked.clear();
        QVERIFY(AppSettings::resolveTuning(m_settings->tuningPlan(), endpoint, m_secrets.get(), lookup).proxyUrl.empty());
        QVERIFY(asked.isEmpty());
    }
    void theNoticeAndTheProcessorSettingsPersist()
    {
        QSignalSpy notice(m_settings.get(), &AppSettings::conflictNoticeChanged);
        m_settings->setConflictNotice(false);
        QCOMPARE(notice.count(), 1);
        m_settings->setConflictNotice(false);   // (no change, no signal)
        QCOMPARE(notice.count(), 1);
        QSignalSpy cpu(m_settings.get(), &AppSettings::processorChanged);
        m_settings->setHalfProcessor(false);
        QCOMPARE(cpu.count(), 1);
        open();
        QVERIFY(!m_settings->conflictNotice());
        QVERIFY(!m_settings->halfProcessor());
    }
    void onlyTheDocumentedKeysAreEverWritten()
    {
        AppSettings::Proxy p;
        p.mode = Mode::Manual;
        p.host = "proxy.example.com";
        p.port = 3128;
        p.user = "jeff";
        m_settings->setTheme(2);
        m_settings->setConflictNotice(false);
        m_settings->setUploadLimit(1 << 20);
        m_settings->setDownloadLimit(1 << 20);
        m_settings->setHalfProcessor(false);
        m_settings->setProxy(p);
        QSignalSpy saved(m_settings.get(), &AppSettings::proxyPasswordSaved);
        m_settings->setProxyPassword("fake-pw-7d41c9e2");
        QTRY_COMPARE(saved.count(), 1);
        QStringList keys = m_store->allKeys();
        keys.sort();
        QCOMPARE(keys, QStringList({"net/proxyHasPassword", "net/proxyHost", "net/proxyMode", "net/proxyPort", "net/proxyUser", "notices/conflictKept",
                                    "sync/downloadBytesPerSecond", "sync/halfProcessor", "sync/uploadBytesPerSecond", "ui/theme"}));
    }
};

JD_TEST(AppSettingsTests);

#include "appsettings_test.moc"
