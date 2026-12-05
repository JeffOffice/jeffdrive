#include "testmain.h"

#include "fakegithub.h"
#include "aboutpage.h"
#include "updatecheck.h"

#include "app/settings.h"
#include "app/updater.h"
#include "core/appinfo.h"
#include "core/version.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QTest>
#include <QTimer>
#include <QWidget>

#include <memory>

namespace {

const QString kRepo = QStringLiteral("JeffOffice/jeffdrive");

// One release as the GitHub list gives it. `digest` empty: the asset carries none.
QJsonObject release(const QString &tag, bool prerelease = false, bool draft = false, const QString &digest = QStringLiteral("sha256:") + QString(64, QLatin1Char('a')))
{
    QJsonObject asset{{"name", QStringLiteral("JeffDrive-Setup.exe")},
                      {"browser_download_url", QStringLiteral("https://github.com/%1/releases/download/%2/JeffDrive-Setup.exe").arg(kRepo, tag)}};
    if (!digest.isEmpty()) asset.insert(QStringLiteral("digest"), digest);
    return {{"tag_name", tag},
            {"html_url", QStringLiteral("https://github.com/%1/releases/tag/%2").arg(kRepo, tag)},
            {"prerelease", prerelease},
            {"draft", draft},
            {"body", QStringLiteral("### New in %1\n- Something new.").arg(tag)},
            {"assets", QJsonArray{asset}}};
}
QByteArray list(const QList<QJsonObject> &rel)
{
    QJsonArray a;
    for (const QJsonObject &r : rel) a << r;
    return QJsonDocument(a).toJson(QJsonDocument::Compact);
}

// Closes every dialog the program shows (each is a message or an offer), and remembers what it said.
class Dialogs : public QObject {
public:
    struct Seen {
        QString title, text;
    };
    Dialogs()
    {
        m_timer.setInterval(20);
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] {
            for (QWidget *w : QApplication::topLevelWidgets()) {
                auto *d = qobject_cast<QDialog *>(w);
                if (!d || !d->isVisible()) continue;
                Seen s{d->windowTitle(), QString()};
                for (QLabel *l : d->findChildren<QLabel *>()) s.text += l->text() + QLatin1Char('\n');
                m_seen << s;
                d->done(0);
            }
        });
        m_timer.start();
    }
    QList<Seen> seen() const { return m_seen; }
    bool anyContains(const QString &part) const
    {
        for (const Seen &s : m_seen)
            if (s.text.contains(part)) return true;
        return false;
    }

private:
    QTimer m_timer;
    QList<Seen> m_seen;
};

} // namespace

class UpdaterTests : public QObject {
    Q_OBJECT
    std::unique_ptr<QWidget> m_window;

    static QString current() { return jp::versionText(); }
    static bool checked() { return jp::Settings::get().value(QStringLiteral("updates/lastCheck")).isValid(); }

private Q_SLOTS:
    void init()
    {
        for (const char *k : {"updates/lastCheck", "updates/skip", "updates/offered", "updates/offeredOn", "updates/offeredBy", "updates/auto", "updates/channel"})
            jp::Settings::get().remove(QLatin1String(k));
        qunsetenv("SNAP");
        qunsetenv("APPIMAGE");
        m_window = std::make_unique<QWidget>();
    }

    // ---- what the check compares against, and what it accepts (no network)

    void theCheckComparesAgainstJeffDrivesVersion()
    {
        QCOMPARE(current(), QStringLiteral(JD_VERSION));
        QCOMPARE(current(), QStringLiteral("0.0.1"));
        QCOMPARE(jp::appInfo().repository, kRepo);
        QVERIFY(jp::Updater::isNewer(QStringLiteral("v0.0.2"), current()));
        QVERIFY(jp::Updater::isNewer(QStringLiteral("0.1.0"), current()));
        QVERIFY(!jp::Updater::isNewer(QStringLiteral("v0.0.1"), current()));
        QVERIFY(!jp::Updater::isNewer(QStringLiteral("v0.0.0"), current()));
        // (a JeffOffice release number is not JeffDrive's: 0.44 is far ahead of 0.0.1, and a tag below it is still newer than 0.0.1 here)
        QVERIFY(jp::Updater::isNewer(QStringLiteral("v0.0.3"), current()));
    }
    void aNewerReleaseIsFoundAndOlderOrEqualOnesAreNot()
    {
        const QJsonArray all{release("v0.0.2"), release("v0.0.1"), release("v0.0.0"), release("v0.0.5")};
        const auto newer = jp::Updater::newerReleases(all, current(), false);
        QCOMPARE(newer.size(), 2);
        QCOMPARE(newer.at(0).value("tag_name").toString(), QStringLiteral("v0.0.5"));   // newest first
        QCOMPARE(newer.at(1).value("tag_name").toString(), QStringLiteral("v0.0.2"));
        QVERIFY(jp::Updater::newerReleases(QJsonArray{release("v0.0.1"), release("v0.0.0")}, current(), true).isEmpty());
    }
    void theBetaChannelAddsPreReleasesAndADraftIsNeverOffered()
    {
        const QJsonArray all{release("v0.0.2", true), release("v0.0.3", false, true), release("v0.0.4", true, true)};
        QVERIFY(jp::Updater::newerReleases(all, current(), false).isEmpty());   // Stable
        const auto beta = jp::Updater::newerReleases(all, current(), true);     // Beta
        QCOMPARE(beta.size(), 1);
        QCOMPARE(beta.at(0).value("tag_name").toString(), QStringLiteral("v0.0.2"));
        QVERIFY(!jp::Updater::betaChannel());   // (Stable is the default)
        jp::Updater::setBetaChannel(true);
        QVERIFY(jp::Updater::betaChannel());
        jp::Updater::setBetaChannel(false);
        QVERIFY(!jp::Updater::betaChannel());
    }
    void onlyAnInstallerWithADigestFromJeffDrivesReleasesIsTrusted()
    {
        const QString url = QStringLiteral("https://github.com/%1/releases/download/v0.0.2/JeffDrive-Setup.exe").arg(kRepo);
        const QString digest = QStringLiteral("sha256:") + QString(64, QLatin1Char('b'));
        QVERIFY(jp::Updater::trustedInstaller(url, QStringLiteral("v0.0.2"), digest));
        QVERIFY(!jp::Updater::trustedInstaller(url, QStringLiteral("v0.0.2"), QString()));                         // no digest
        QVERIFY(!jp::Updater::trustedInstaller(url, QStringLiteral("v0.0.2"), QStringLiteral("sha256:abc")));    // not a SHA-256
        QVERIFY(!jp::Updater::trustedInstaller(QStringLiteral("https://github.com/JeffOffice/jeffoffice/releases/download/v0.0.2/JeffDrive-Setup.exe"),
                                               QStringLiteral("v0.0.2"), digest));   // another project's release
        QVERIFY(!jp::Updater::trustedInstaller(QStringLiteral("https://example.com/JeffDrive-Setup.exe"), QStringLiteral("v0.0.2"), digest));
    }

    // ---- who updates this copy

    void theDebsFolderIsJeffDrivesOwnToDecide()
    {
        QVERIFY(jd::installedByPackage(QStringLiteral("/opt/jeffdrive/bin/jeffdrive")));
        QVERIFY(jd::installedByPackage(QStringLiteral("/opt/jeffdrive/lib/x")));
        QVERIFY(!jd::installedByPackage(QStringLiteral("/opt/jeffdrive-old/bin/jeffdrive")));
        QVERIFY(!jd::installedByPackage(QStringLiteral("/home/me/opt/jeffdrive/bin/jeffdrive")));
        QVERIFY(!jd::installedByPackage(QStringLiteral("/opt/jeffoffice/bin/jeffpub")));
        QVERIFY(!jd::installedByPackage(QStringLiteral("/usr/local/bin/jeffdrive")));   // (the JeffOffice check decides /usr/)
        QVERIFY(!jd::installedByPackage(QStringLiteral("C:/Program Files/JeffDrive/jeffdrive.exe")));
        QVERIFY(!jd::installedByPackage(QString()));
    }
    void theJeffOfficeCheckAloneDoesNotRecognizeTheDeb()
    {
        // The reason for jd::installedByPackage. When the JeffOffice check names /opt/jeffdrive/ this test is the one to remove.
        QVERIFY(jp::Updater::updatedBySystem(QByteArray(), QByteArray(), QStringLiteral("/opt/jeffdrive/bin/jeffdrive")).isEmpty());
        QCOMPARE(jp::Updater::updatedBySystem(QByteArray(), QByteArray(), QStringLiteral("/opt/jeffoffice/bin/jeffpub")), QStringLiteral("apt"));
        QCOMPARE(jp::Updater::updatedBySystem(QByteArray(), QByteArray(), QStringLiteral("/usr/bin/jeffdrive")), QStringLiteral("apt"));
        QCOMPARE(jp::Updater::updatedBySystem(QByteArray(), QByteArray(), QStringLiteral("/usr/local/bin/jeffdrive")), QString());
    }
    void aSnapIsUpdatedBySystemAndAnAppImageIsNot()
    {
        QCOMPARE(jp::Updater::updatedBySystem("/snap/jeffdrive/1", QByteArray(), QStringLiteral("/snap/jeffdrive/1/bin/jeffdrive")), QStringLiteral("snap"));
        // (the JeffOffice check does not silence an AppImage: it is not installed by a package system, and it is offered the release page)
        QVERIFY(jp::Updater::updatedBySystem(QByteArray(), "/home/me/JeffDrive.AppImage", QStringLiteral("/usr/bin/jeffdrive")).isEmpty());
    }

    // ---- the real check, against a stand-in for GitHub

    void theRequestIsThePlainReleasesListAndNothingElse()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.1")}), false});
        Dialogs dialogs;
        jp::Updater u(m_window.get());
        const int calls = jp::Updater::checkCalls();
        u.check(false);
        QTRY_VERIFY(checked());
        QCOMPARE(jp::Updater::checkCalls(), calls + 1);
        QCOMPARE(gh.connects(), QStringList{QStringLiteral("api.github.com:443")});
        QCOMPARE(gh.requests().size(), 1);
        const QList<QByteArray> lines = gh.requests().first().split('\n');
        QCOMPARE(lines.first().trimmed(), QByteArray("GET /repos/JeffOffice/jeffdrive/releases?per_page=30 HTTP/1.1"));
        QMap<QByteArray, QByteArray> headers;
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            headers.insert(line.left(line.indexOf(':')).toLower(), line.mid(line.indexOf(':') + 1).trimmed());
        }
        QCOMPARE(headers.value("user-agent"), QByteArray("JeffDrive/0.0.1"));
        QCOMPARE(headers.value("accept"), QByteArray("application/vnd.github+json"));
        QCOMPARE(headers.value("host"), QByteArray("api.github.com"));
        // Only the headers Qt's own HTTP needs; nothing that names the person, the computer, or a drive.
        const QSet<QByteArray> allowed{"host", "user-agent", "accept", "connection", "accept-encoding", "accept-language", "content-length"};
        for (auto it = headers.cbegin(); it != headers.cend(); ++it) QVERIFY2(allowed.contains(it.key()), it.key().constData());
        QVERIFY(!headers.contains("cookie"));
        QVERIFY(!headers.contains("authorization"));
        QVERIFY(!headers.contains("referer"));
        QVERIFY(dialogs.seen().isEmpty());
    }
    void aNewerReleaseIsOfferedWithItsNotesAndTheVersionYouHave()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.2"), release("v0.0.1")}), false});
        Dialogs dialogs;
        jp::Updater u(m_window.get());
        u.check(false);
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QCOMPARE(dialogs.seen().size(), 1);
        QCOMPARE(dialogs.seen().first().title, QStringLiteral("Update Available"));
        QVERIFY2(dialogs.anyContains(QStringLiteral("JeffDrive 0.0.2 is available")), qPrintable(dialogs.seen().first().text));
        QVERIFY2(dialogs.anyContains(QStringLiteral("You have version 0.0.1.")), qPrintable(dialogs.seen().first().text));
    }
    void aNewerReleaseWithoutADigestIsNeverOfferedForDownload()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.2", false, false, QString())}), false});
        Dialogs dialogs;
        jp::Updater u(m_window.get());
        u.check(false);
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        // The offer is the release page only: "Update Now" (download and run) is not there without a digest, nor on Linux at all.
        QVERIFY2(dialogs.anyContains(QStringLiteral("can be downloaded from its release page")), qPrintable(dialogs.seen().first().text));
        QVERIFY(!dialogs.anyContains(QStringLiteral("Update Now")));
    }
    void anOlderOrEqualReleaseShowsNothingAtStartAndSaysSoOnTheButton()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.1"), release("v0.0.0")}), false});
        Dialogs dialogs;
        jp::Updater u(m_window.get());
        u.check(false);
        QTRY_VERIFY(checked());
        QVERIFY(dialogs.seen().isEmpty());
        u.check(true);
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QVERIFY2(dialogs.anyContains(QStringLiteral("You have the latest version of JeffDrive (0.0.1).")), qPrintable(dialogs.seen().first().text));
    }
    void aPreReleaseIsOfferedOnTheBetaChannelOnly()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.2", true)}), false});
        Dialogs dialogs;
        jp::Updater u(m_window.get());
        u.check(false);
        QTRY_VERIFY(checked());
        QVERIFY(dialogs.seen().isEmpty());   // Stable
        jp::Updater::setBetaChannel(true);
        u.check(false);
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QVERIFY(dialogs.anyContains(QStringLiteral("JeffDrive 0.0.2 is available")));
        jp::Updater::setBetaChannel(false);
    }
    void aReplyThatIsNotAReleaseListShowsNothing()
    {
        for (const QByteArray &body : {QByteArray("<html>not json</html>"), QByteArray("{\"message\":\"Not Found\"}"), QByteArray(), QByteArray("[1, \"x\", null, {\"tag_name\": 5}]")}) {
            jdtest::FakeGitHub gh;
            if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
            gh.setReply({200, body, false});
            jp::Settings::get().remove(QStringLiteral("updates/lastCheck"));
            Dialogs dialogs;
            jp::Updater u(m_window.get());
            u.check(false);
            QTRY_VERIFY2(checked(), body.constData());
            QVERIFY2(dialogs.seen().isEmpty(), body.constData());
        }
    }
    void aFailedReplyShowsNothingAtStart()
    {
        for (const jdtest::FakeGitHub::Reply &reply : {jdtest::FakeGitHub::Reply{500, "oops", false}, jdtest::FakeGitHub::Reply{403, "{\"message\":\"rate limit\"}", false},
                                                       jdtest::FakeGitHub::Reply{200, QByteArray(), true}}) {
            jdtest::FakeGitHub gh;
            if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
            gh.setReply(reply);
            Dialogs dialogs;
            jp::Updater u(m_window.get());
            u.check(false);
            QTRY_VERIFY(!gh.requests().isEmpty());
            // The first check is over when another is accepted (a check is refused while one is running). The request count says nothing
            // about that: a hang-up is asked again by the network layer (4 requests for the one check). Accepting starts a check, and a
            // QTRY condition is evaluated more than once, so the answer is kept (a second look would be refused by the check just begun).
            bool over = false;
            auto firstCheckOver = [&u, &over] {
                if (!over) {
                    const int calls = jp::Updater::checkCalls();
                    u.check(false);
                    over = jp::Updater::checkCalls() > calls;
                }
                return over;
            };
            QTRY_VERIFY_WITH_TIMEOUT(firstCheckOver(), 8000);
            QVERIFY(!checked());
            QVERIFY(dialogs.seen().isEmpty());
            // (The check that ended the wait is still running; the updater, declared after the server, is destroyed first and stops it.)
        }
    }
    void aFailedReplyOnTheButtonIsAPoliteMessage()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({500, "oops", false});
        Dialogs dialogs;
        jp::Updater u(m_window.get());
        u.check(true);
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QCOMPARE(dialogs.seen().size(), 1);
        QVERIFY2(dialogs.anyContains(QStringLiteral("JeffDrive couldn't reach the update server. Check your internet connection and try again.")), qPrintable(dialogs.seen().first().text));
    }

    // ---- JeffDrive's own wiring

    void theStartCheckAsksGitHubOnceTheWindowIsUp()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.1")}), false});
        Dialogs dialogs;
        QVERIFY(jd::startUpdateChecks(m_window.get(), QStringLiteral("/home/me/jeffdrive/jeffdrive")));
        QTRY_COMPARE_WITH_TIMEOUT(gh.requests().size(), 1, 10000);
        QTRY_VERIFY(checked());
        QVERIFY(dialogs.seen().isEmpty());
    }
    void theStartCheckIsOffWhenThePersonTurnedItOff()
    {
        jp::Settings::get().setValue(QStringLiteral("updates/auto"), false);
        const int calls = jp::Updater::checkCalls();
        QVERIFY(!jd::startUpdateChecks(m_window.get(), QStringLiteral("/home/me/jeffdrive/jeffdrive")));
        QCOMPARE(jp::Updater::checkCalls(), calls);
    }
    void aDebCopyAsksNothingAtStart()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        const int calls = jp::Updater::checkCalls();
        QVERIFY(!jd::startUpdateChecks(m_window.get(), QStringLiteral("/opt/jeffdrive/bin/jeffdrive")));
        QCOMPARE(jp::Updater::checkCalls(), calls);
        QVERIFY(gh.connects().isEmpty());
    }
    void aDebCopyTellsTheButtonWhoUpdatesItAndAsksNothing()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        Dialogs dialogs;
        const int calls = jp::Updater::checkCalls();
        jd::checkForUpdatesNow(m_window.get(), QStringLiteral("/opt/jeffdrive/bin/jeffdrive"));
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QCOMPARE(dialogs.seen().first().title, QStringLiteral("Check for Updates"));
        QVERIFY2(dialogs.anyContains(QStringLiteral("This copy of JeffDrive was installed with apt. It is updated with your system's software updates, so there is nothing to download here.")),
                 qPrintable(dialogs.seen().first().text));
        QCOMPARE(jp::Updater::checkCalls(), calls);
        QVERIFY(gh.connects().isEmpty());
    }
    void aSnapCopyAsksNothing()
    {
#ifndef Q_OS_LINUX
        QSKIP("the JeffOffice check looks for a snap (the SNAP variable) on Linux only, so there is no snap message on this system");
#endif
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        Dialogs dialogs;
        qputenv("SNAP", "/snap/jeffdrive/1");
        const int calls = jp::Updater::checkCalls();
        jd::checkForUpdatesNow(m_window.get(), QStringLiteral("/snap/jeffdrive/1/bin/jeffdrive"));
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QVERIFY2(dialogs.anyContains(QStringLiteral("This copy of JeffDrive is a snap.")), qPrintable(dialogs.seen().first().text));
        QCOMPARE(jp::Updater::checkCalls(), calls);
        QVERIFY(gh.connects().isEmpty());
    }
    void theAboutPageButtonChecksAndItsBoxesAreTheSettings()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.1")}), false});
        Dialogs dialogs;
        jd::AboutPage page;
        page.show();
        auto *autoBox = page.findChild<QCheckBox *>(QStringLiteral("aboutAutoUpdates"));
        auto *betaBox = page.findChild<QCheckBox *>(QStringLiteral("aboutBetaUpdates"));
        auto *button = page.findChild<QAbstractButton *>(QStringLiteral("aboutCheckUpdates"));
        QVERIFY(autoBox && betaBox && button);
        QCOMPARE(button->text(), QStringLiteral("Check for Updates"));
        QCOMPARE(autoBox->text(), QStringLiteral("Check for updates automatically"));
        QCOMPARE(betaBox->text(), QStringLiteral("Get beta versions (early builds for testing)"));
        QVERIFY(autoBox->isChecked());   // (on until turned off)
        QVERIFY(!betaBox->isChecked());
        autoBox->click();
        QVERIFY(!jp::Updater::checksOnStartup());
        betaBox->click();
        QVERIFY(jp::Updater::betaChannel());
        jp::Updater::setBetaChannel(false);
        QTest::mouseClick(button, Qt::LeftButton);
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QVERIFY(dialogs.anyContains(QStringLiteral("You have the latest version of JeffDrive (0.0.1).")));
        QCOMPARE(gh.requests().size(), 1);
    }
    void theButtonOnAnOrdinaryCopyChecksNow()
    {
        jdtest::FakeGitHub gh;
        if (!gh.usable() || !gh.enter()) QSKIP("this system's TLS cannot serve the stand-in");
        gh.setReply({200, list({release("v0.0.1")}), false});
        Dialogs dialogs;
        jd::checkForUpdatesNow(m_window.get(), QStringLiteral("/home/me/jeffdrive/jeffdrive"));
        QTRY_VERIFY(!dialogs.seen().isEmpty());
        QVERIFY(dialogs.anyContains(QStringLiteral("You have the latest version of JeffDrive (0.0.1).")));
        QCOMPARE(gh.requests().size(), 1);
    }
};

JD_TEST(UpdaterTests);

#include "updater_test.moc"
