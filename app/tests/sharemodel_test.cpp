// The Share Link model over a pretend S3 service (no network, no real clock, no keyring, no windows).
#include "testmain.h"

#include "fakehttp.h"
#include "partupload.h"
#include "s3store.h"
#include "share.h"
#include "sharemodel.h"
#include "sigv4.h"
#include "syncstatus.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QMutex>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <thread>

using jdtest::FakeS3;
using jd::ShareModel;
using jd::ShareProblem;
using jd::ShareProblemKind;
using jd::ShareReady;
using jd::ShareRow;
using jd::ShareSweep;
using Kind = jd::ShareProblemKind;

namespace {

constexpr int kWait = 30000;
constexpr int64_t kNow = 1369353600;   // what the fake service's clock says
const char kId[] = "0123456789abcdef0123456789abcdef";

QString keyAt(int64_t expiry, const QString &name = "a.txt", const QString &id = QString::fromLatin1(kId))
{
    return QString("shared/%1-%2/%3").arg(expiry, 10, 10, QLatin1Char('0')).arg(id, name);
}

// Messages the program printed while a test ran.
QMutex g_logMutex;
QStringList g_log;
void capture(QtMsgType, const QMessageLogContext &, const QString &msg)
{
    QMutexLocker lock(&g_logMutex);
    g_log << msg;
}

struct Rig {
    QTemporaryDir dir;
    QString folder, outside;
    FakeS3 fake;
    std::atomic<int64_t> t{kNow};

    Rig()
    {
        folder = dir.filePath("JeffDrive");
        outside = dir.filePath("elsewhere");
        QDir().mkpath(folder + "/sub");
        QDir().mkpath(outside);
    }
    QString put(const QString &rel, const QByteArray &bytes)
    {
        const QString p = folder + "/" + rel;
        QDir().mkpath(QFileInfo(p).absolutePath());
        QFile f(p);
        if (!f.open(QIODevice::WriteOnly)) return QString();
        f.write(bytes);
        return p;
    }
    QString putOutside(const QString &name, const QByteArray &bytes)
    {
        const QString p = outside + "/" + name;
        QFile f(p);
        if (!f.open(QIODevice::WriteOnly)) return QString();
        f.write(bytes);
        return p;
    }
    ShareModel::Options opts()
    {
        ShareModel::Options o;
        o.config.folder = folder;
        o.openStore = [this](QString *) -> std::unique_ptr<jd::S3Store> {
            jd::S3Settings s;
            s.endpoint = "https://s3.example.com";
            s.region = "us-east-1";
            s.bucket = "bkt";
            s.accessKeyId = jd::SecretText("AKIAIOSFODNN7EXAMPLE");
            s.secretKey = jd::SecretText("wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY");
            jd::S3Options so;
            so.sleep = [](int) {};
            so.now = [] { return kNow; };
            auto opened = jd::S3Store::open(std::move(s), fake.ref(), so);
            return opened.ok() ? std::move(opened.value) : nullptr;
        };
        o.now = [this] { return t.load(); };
        o.progressGapMs = 0;
        o.firstSweepMs = 10;
        o.sweepEveryMs = 3600 * 1000;
        o.sweepAgainMs = 10;
        o.tickMs = 3600 * 1000;
        o.locale = QLocale::c();
        return o;
    }
    void putShare(int64_t expiry, const QString &name = "a.txt", const QString &id = QString::fromLatin1(kId))
    {
        fake.objects[keyAt(expiry, name, id).toStdString()] = jd::Bytes{'x'};
    }
    size_t sharedObjects() const
    {
        size_t n = 0;
        for (const auto &o : fake.objects)
            if (o.first.compare(0, 7, "shared/") == 0) ++n;
        return n;
    }
    // Reads the list into the model (waits for it).
    static void load(ShareModel &m)
    {
        QSignalSpy spy(&m, &ShareModel::rowsChanged);
        m.refresh();
        QTRY_VERIFY_WITH_TIMEOUT(m.loaded() && !m.loading(), kWait);
    }
    QStringList files() const
    {
        QStringList out;
        QDirIterator it(dir.path(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) out << it.next();
        out.sort();
        return out;
    }
};

jd::SyncStatus status(jd::SyncStatus::State s)
{
    jd::SyncStatus st;
    st.setUp = true;
    st.state = s;
    return st;
}

ShareProblem problemAt(const QSignalSpy &spy, int i = 0) { return qvariant_cast<ShareProblem>(spy.at(i).at(0)); }

}   // namespace

class ShareModelTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void init() { qRegisterMetaType<jd::ShareReady>(); qRegisterMetaType<jd::ShareProblem>(); qRegisterMetaType<jd::ShareProgress>(); }

    // ---- the lifetimes
    void thereAreFourLifetimesAndSevenDaysIsTheDefault()
    {
        const QList<jd::ShareLifetime> all = ShareModel::lifetimes();
        QCOMPARE(all.size(), 4);
        QCOMPARE(ShareModel::defaultLifetime(), jd::ShareLifetime::SevenDays);
        QCOMPARE(ShareModel::lifetimeSeconds(all[0]), 3600);
        QCOMPARE(ShareModel::lifetimeSeconds(all[1]), 86400);
        QCOMPARE(ShareModel::lifetimeSeconds(all[2]), 3 * 86400);
        QCOMPARE(ShareModel::lifetimeSeconds(all[3]), 7 * 86400);
        QCOMPARE(ShareModel::lifetimeLabel(all[0]), QString("1 hour"));
        QCOMPARE(ShareModel::lifetimeLabel(all[1]), QString("1 day"));
        QCOMPARE(ShareModel::lifetimeLabel(all[2]), QString("3 days"));
        QCOMPARE(ShareModel::lifetimeLabel(all[3]), QString("7 days"));
    }

    // ---- sharing
    void aSmallFileIsSharedWithTheDefaultLifetime()
    {
        Rig r;
        const QString path = r.put("sub/report.txt", "hello share");
        ShareModel m(r.opts());
        QSignalSpy done(&m, &ShareModel::shareFinished), failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QVERIFY(m.sharing());
        QTRY_VERIFY_WITH_TIMEOUT(done.count() + failed.count() == 1, kWait);
        QCOMPARE(failed.count(), 0);
        const ShareReady made = qvariant_cast<ShareReady>(done.at(0).at(0));
        QCOMPARE(made.name, QString("report.txt"));
        QCOMPARE(made.expiry.toSecsSinceEpoch(), qint64(kNow + 7 * 86400));
        QVERIFY2(made.link.contains("X-Amz-Expires=604800"), "the link does not last 7 days");
        QCOMPARE(r.sharedObjects(), size_t(1));
        const std::string key = r.fake.objects.begin()->first;
        QVERIFY(key.find("shared/") == 0);
        QVERIFY2(r.fake.objects.begin()->second == jd::Bytes({'h', 'e', 'l', 'l', 'o', ' ', 's', 'h', 'a', 'r', 'e'}), "the copy is not the file");
        QTRY_VERIFY(!m.sharing());
    }

    void eachLifetimeSetsTheExpiry()
    {
        for (jd::ShareLifetime l : ShareModel::lifetimes()) {
            Rig r;
            const QString path = r.put("a.txt", "x");
            ShareModel m(r.opts());
            QSignalSpy done(&m, &ShareModel::shareFinished);
            QVERIFY(m.share(path, l).ok());
            QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
            QCOMPARE(qvariant_cast<ShareReady>(done.at(0).at(0)).expiry.toSecsSinceEpoch(), qint64(kNow + ShareModel::lifetimeSeconds(l)));
        }
    }

    void aLargeFileReportsProgressUpToItsSize()
    {
        Rig r;
        const qint64 size = qint64(12) << 20;
        const QString path = r.put("big.bin", QByteArray(int(size), 'z'));
        ShareModel m(r.opts());
        QSignalSpy prog(&m, &ShareModel::shareProgress), done(&m, &ShareModel::shareFinished);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QTRY_VERIFY(prog.count() >= 3);
        const qint64 part = qint64(jd::choosePartSize(uint64_t(size)));
        qint64 last = -1;
        bool monotonic = true, sawMiddle = false, allTotal = true;
        for (int i = 0; i < prog.count(); ++i) {
            const jd::ShareProgress p = qvariant_cast<jd::ShareProgress>(prog.at(i).at(0));
            if (p.sent < last) monotonic = false;
            last = p.sent;
            if (p.total != size) allTotal = false;
            if (p.sent == part) sawMiddle = true;
        }
        QVERIFY(monotonic);
        QVERIFY(allTotal);
        QVERIFY2(sawMiddle, "no progress signal after the first part");
        QCOMPARE(last, size);
        QCOMPARE(r.sharedObjects(), size_t(1));
    }

    void cancelLeavesNothingInTheBucket()
    {
        Rig r;
        const QString path = r.put("big.bin", QByteArray(12 << 20, 'z'));
        std::atomic<bool> atPart{false}, release{false};
        r.fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.url.find("partNumber=") != std::string::npos && !atPart.exchange(true)) {
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return std::nullopt;
        };
        ShareModel m(r.opts());
        QSignalSpy cancelled(&m, &ShareModel::shareCancelled), done(&m, &ShareModel::shareFinished), failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QTRY_VERIFY_WITH_TIMEOUT(atPart.load(), kWait);
        m.cancelShare();
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
        QCOMPARE(done.count() + failed.count(), 0);
        QTRY_VERIFY(!m.sharing());
        QCOMPARE(r.sharedObjects(), size_t(0));
        QVERIFY2(r.fake.uploads.empty(), "an unfinished upload was left");
    }

    void aSecondShareWhileOneIsSendingIsRefused()
    {
        Rig r;
        const QString a = r.put("a.txt", "x"), b = r.put("b.txt", "y");
        std::atomic<bool> release{false}, entered{false};
        r.fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT" && !entered.exchange(true))
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return std::nullopt;
        };
        ShareModel m(r.opts());
        QSignalSpy done(&m, &ShareModel::shareFinished);
        QVERIFY(m.share(a).ok());
        QCOMPARE(m.share(b).kind, Kind::Busy);
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
    }

    void aPathThatIsNotAFileInTheFolderIsRefusedBeforeAnyRequest()
    {
        Rig r;
        const QString inside = r.put("sub/ok.txt", "x");
        const QString outsideFile = r.putOutside("secret.txt", "s");
        ShareModel m(r.opts());
        QCOMPARE(m.share(outsideFile).kind, Kind::OutsideFolder);
        // ".." out of the folder, written so that the words look inside it
        QCOMPARE(m.share(r.folder + "/sub/../../elsewhere/secret.txt").kind, Kind::OutsideFolder);
        QCOMPARE(m.share(r.folder).kind, Kind::OutsideFolder);   // the folder itself
        QCOMPARE(m.share(r.folder + "/sub").kind, Kind::NotAFile);
        QCOMPARE(m.share(r.folder + "/nothing.txt").kind, Kind::Missing);
        QCOMPARE(m.share(QString()).kind, Kind::Missing);
        for (Kind k : {Kind::OutsideFolder, Kind::NotAFile, Kind::Missing}) QVERIFY(!ShareModel::problemSentence(k).isEmpty());
        QCOMPARE(m.share(outsideFile).sentence, ShareModel::problemSentence(Kind::OutsideFolder));
        QVERIFY2(!m.sharing(), "a refused path started a send");
        QCOMPARE(r.fake.requests, 0);
        // ".." that stays inside is fine
        QSignalSpy done(&m, &ShareModel::shareFinished);
        QVERIFY(m.share(r.folder + "/sub/../sub/ok.txt").ok());
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QVERIFY(!inside.isEmpty());
    }

    void aSymlinkIsRefused()
    {
        Rig r;
        const QString target = r.put("real.txt", "x");
        const QString outsideFile = r.putOutside("secret.txt", "s");
        QString why;
        if (!jdtest::makeLink(target, r.folder + "/link.txt", &why)) QSKIP(qPrintable("this system will not make a link here: " + why));
        QVERIFY(jdtest::makeLink(outsideFile, r.folder + "/out.txt"));
        QVERIFY(jdtest::makeLink(r.outside, r.folder + "/dirlink"));
        ShareModel m(r.opts());
        QCOMPARE(m.share(r.folder + "/link.txt").kind, Kind::IsLink);
        QCOMPARE(m.share(r.folder + "/out.txt").kind, Kind::IsLink);
        // a real file reached through a folder link that leaves the JeffDrive folder
        QCOMPARE(m.share(r.folder + "/dirlink/secret.txt").kind, Kind::OutsideFolder);
        QCOMPARE(r.fake.requests, 0);
    }

    void aFileInAFolderLinkedInsideTheFolderIsFine()
    {
        Rig r;
        r.put("real/inner.txt", "x");
        QString why;
        if (!jdtest::makeLink(r.folder + "/real", r.folder + "/alias", &why)) QSKIP(qPrintable("this system will not make a link here: " + why));
        QVERIFY(ShareModel::checkFile(r.folder, r.folder + "/alias/inner.txt").ok());
    }

    void aNameTheEngineRefusesIsRefusedFirst()
    {
        Rig r;
        const QString name = QString("bad") + QChar(0x202E) + "name.txt";
        const QString p = r.put(name, "x");
        if (p.isEmpty() || !QFileInfo::exists(p)) QSKIP("this system will not make a file with that name");
        ShareModel m(r.opts());
        QCOMPARE(m.share(p).kind, Kind::NameNotAllowed);
        QCOMPARE(r.fake.requests, 0);
    }

    void withNoDriveEverythingEndsNotConnected()
    {
        Rig r;
        ShareModel::Options o = r.opts();
        o.config.folder.clear();
        ShareModel m(o);
        QCOMPARE(m.share(r.putOutside("a.txt", "x")).kind, Kind::NotConnected);
    }

    void aStoreThatIsNotS3EndsNotSupportedThroughTheDriveStore()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        ShareModel::Options o;   // the model opens the store the way the runner does
        o.config.folder = r.folder;
        o.config.endpoint = "file://" + r.dir.filePath("store");
        o.config.bucket = "b";
        o.config.accessKey = "a";
        o.config.secretKey = "s";
        ShareModel m(o);
        QSignalSpy failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::NotSupported);
        QVERIFY(!problemAt(failed).sentence.isEmpty());
    }

    void aServiceThatDoesNotAnswerIsSaidPlainly()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.fake.intercept = [](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { return jdtest::reply(500); };
        ShareModel m(r.opts());
        QSignalSpy failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::Unreachable);
        QTRY_VERIFY(!m.sharing());
    }

    void aLinkThatWouldRunOutDuringTheSendIsNotGiven()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        ShareModel::Options o = r.opts();
        std::atomic<int> reads{0};
        o.now = [&reads] { return kNow + (reads++ == 0 ? 0 : 7200); };   // two hours pass while the file is sent
        ShareModel m(o);
        QSignalSpy failed(&m, &ShareModel::shareFailed), done(&m, &ShareModel::shareFinished);
        QVERIFY(m.share(path, jd::ShareLifetime::OneHour).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::TookTooLong);
        QCOMPARE(done.count(), 0);
        QCOMPARE(r.sharedObjects(), size_t(0));
    }

    // ---- the clocks
    void clocksThatDisagreeAreTheirOwnKindEverywhere()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.putShare(kNow + 5000);
        r.putShare(kNow - 100000, "old.txt", "ffffffffffffffffffffffffffffffff");
        r.fake.dateHeader = "Fri, 24 May 2013 00:16:40 GMT";   // 1000 seconds ahead of this computer
        ShareModel m(r.opts());
        Rig::load(m);   // listing needs no trust in the service's clock
        QCOMPARE(m.rowCount(), 2);
        QSignalSpy failed(&m, &ShareModel::shareFailed), linkFailed(&m, &ShareModel::linkFailed), swept(&m, &ShareModel::swept);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::ClockDisagrees);
        QVERIFY(!problemAt(failed).sentence.isEmpty());
        QCOMPARE(r.sharedObjects(), size_t(2));   // nothing was added
        QVERIFY(m.copyLink(1).ok());
        QTRY_COMPARE_WITH_TIMEOUT(linkFailed.count(), 1, kWait);
        QCOMPARE(problemAt(linkFailed).kind, Kind::ClockDisagrees);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(swept.count(), 1, kWait);
        const ShareSweep s = qvariant_cast<ShareSweep>(swept.at(0).at(0));
        QVERIFY(s.clockRefused);
        QCOMPARE(s.problem.kind, Kind::ClockDisagrees);
        QCOMPARE(s.removed, 0);
        QCOMPARE(r.sharedObjects(), size_t(2));   // nothing was removed
    }

    // ---- the list
    void theListShowsLiveAndExpiredSharesAndCountsJunk()
    {
        Rig r;
        r.putShare(kNow + 3 * 86400 + 100, "three.txt", "11111111111111111111111111111111");
        r.putShare(kNow - 100, "late.txt", "22222222222222222222222222222222");   // expired, inside the grace hour
        r.putShare(kNow + 3600, "soon.txt", "33333333333333333333333333333333");
        r.fake.objects["shared/not-a-share"] = jd::Bytes{'x'};
        r.fake.objects["shared/1/2/3/4"] = jd::Bytes{'x'};
        ShareModel m(r.opts());
        QVERIFY(!m.loaded());
        Rig::load(m);
        QCOMPARE(m.rowCount(), 3);
        QCOMPARE(m.skipped(), 2);
        QVERIFY(!m.truncated());
        QCOMPARE(m.rows()[0].name, QString("late.txt"));
        QCOMPARE(int(m.rows()[0].state), int(ShareRow::State::Expired));
        QCOMPARE(m.rows()[0].expiresText, QString("expired"));
        QCOMPARE(m.rows()[1].name, QString("soon.txt"));
        QCOMPARE(int(m.rows()[1].state), int(ShareRow::State::Live));
        QCOMPARE(m.rows()[1].expiresText, QString("expires in 1 hour"));
        QCOMPARE(m.rows()[2].expiresText, QString("expires in 3 days"));
        QCOMPARE(m.rows()[2].expiry.toSecsSinceEpoch(), qint64(kNow + 3 * 86400 + 100));
        QVERIFY(!m.rows()[2].expiryText.isEmpty());
        // refresh reads the bucket again
        r.fake.objects.erase(keyAt(kNow + 3600, "soon.txt", "33333333333333333333333333333333").toStdString());
        r.putShare(kNow + 7200, "new.txt", "44444444444444444444444444444444");
        Rig::load(m);
        QStringList names;
        for (const ShareRow &row : m.rows()) names << row.name;
        QCOMPARE(names, QStringList({"late.txt", "new.txt", "three.txt"}));
    }

    void theListSaysWhenItWasCutShort()
    {
        Rig r;
        for (int i = 0; i < 5; ++i) r.putShare(kNow + 1000 + i, "f.txt", QString("%1").arg(i, 32, 10, QLatin1Char('0')));
        ShareModel::Options o = r.opts();
        o.maxShares = 3;
        ShareModel m(o);
        Rig::load(m);
        QCOMPARE(m.rowCount(), 3);
        QVERIFY(m.truncated());
    }

    void theWordsMoveOnWithTheClock()
    {
        Rig r;
        r.putShare(kNow + 7200);
        ShareModel m(r.opts());
        Rig::load(m);
        QCOMPARE(m.rows()[0].expiresText, QString("expires in 2 hours"));
        QSignalSpy changed(&m, &ShareModel::rowsChanged);
        r.t = kNow + 7200 - 30;
        m.updateWords();
        QCOMPARE(m.rows()[0].expiresText, QString("expires in less than a minute"));
        QCOMPARE(int(m.rows()[0].state), int(ShareRow::State::Live));
        r.t = kNow + 7300;
        m.updateWords();
        QCOMPARE(int(m.rows()[0].state), int(ShareRow::State::Expired));
        QVERIFY(changed.count() >= 2);
        QCOMPARE(ShareModel::expiresText(QDateTime::fromSecsSinceEpoch(1000 + 90), QDateTime::fromSecsSinceEpoch(1000)), QString("expires in 1 minute"));
        QCOMPARE(ShareModel::expiresText(QDateTime::fromSecsSinceEpoch(1000 + 600), QDateTime::fromSecsSinceEpoch(1000)), QString("expires in 10 minutes"));
        QCOMPARE(ShareModel::expiresText(QDateTime::fromSecsSinceEpoch(1000 + 86400), QDateTime::fromSecsSinceEpoch(1000)), QString("expires in 1 day"));
    }

    void aNewShareJoinsTheListWithoutAReload()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.putShare(kNow + 100, "zz.txt", "ffffffffffffffffffffffffffffffff");
        ShareModel m(r.opts());
        Rig::load(m);
        QSignalSpy done(&m, &ShareModel::shareFinished);
        QVERIFY(m.share(path, jd::ShareLifetime::OneHour).ok());
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QTRY_COMPARE(m.rowCount(), 2);
        QCOMPARE(m.rows()[0].name, QString("zz.txt"));
        QCOMPARE(m.rows()[1].name, QString("a.txt"));
    }

    // ---- a fresh link, and Stop Sharing
    void copyLinkMakesALinkForTheTimeThatRemains()
    {
        Rig r;
        const int64_t expiry = kNow + 5000;
        r.putShare(expiry);
        ShareModel m(r.opts());
        Rig::load(m);
        r.t = kNow + 1000;
        QSignalSpy ready(&m, &ShareModel::linkReady), failed(&m, &ShareModel::linkFailed);
        QVERIFY(m.copyLink(0).ok());
        QTRY_VERIFY_WITH_TIMEOUT(ready.count() + failed.count() == 1, kWait);
        QCOMPARE(failed.count(), 0);
        const ShareReady made = qvariant_cast<ShareReady>(ready.at(0).at(0));
        QCOMPARE(made.name, QString("a.txt"));
        QCOMPARE(made.expiry.toSecsSinceEpoch(), qint64(expiry));
        QVERIFY2(made.link.contains("X-Amz-Expires=4000"), "the link does not end at the share's expiry");
        QVERIFY2(made.link.contains(QString::fromStdString("X-Amz-Date=" + jd::amzDate(kNow + 1000))), "the link is not signed at the service's time");
    }

    void copyLinkOnAnExpiredOrMissingShareSaysSo()
    {
        Rig r;
        r.putShare(kNow - 50, "old.txt", "11111111111111111111111111111111");
        r.putShare(kNow + 5000, "gone.txt", "22222222222222222222222222222222");
        ShareModel m(r.opts());
        Rig::load(m);
        QSignalSpy failed(&m, &ShareModel::linkFailed);
        QVERIFY(m.copyLink(0).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::Expired);
        r.fake.objects.erase(keyAt(kNow + 5000, "gone.txt", "22222222222222222222222222222222").toStdString());
        QVERIFY(m.copyLink(1).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 2, kWait);
        QCOMPARE(problemAt(failed, 1).kind, Kind::Gone);
        QTRY_COMPARE(m.rowCount(), 1);
        QCOMPARE(m.copyLink(7).kind, Kind::NoSuchRow);
        QCOMPARE(m.copyLink(-1).kind, Kind::NoSuchRow);
    }

    void stopSharingRemovesTheObjectAndTheRow()
    {
        Rig r;
        r.putShare(kNow + 1000, "a.txt", "11111111111111111111111111111111");
        r.putShare(kNow + 2000, "b.txt", "22222222222222222222222222222222");
        ShareModel m(r.opts());
        Rig::load(m);
        QSignalSpy stopped(&m, &ShareModel::stopped);
        QVERIFY(m.stop(0).ok());
        QCOMPARE(m.rowCount(), 2);   // the row goes away when the service confirms, not before
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QCOMPARE(stopped.at(0).at(0).toString(), QString("a.txt"));
        QCOMPARE(m.rowCount(), 1);
        QCOMPARE(m.rows()[0].name, QString("b.txt"));
        QCOMPARE(r.sharedObjects(), size_t(1));
        QCOMPARE(m.stop(5).kind, Kind::NoSuchRow);
    }

    void aStopThatFailsKeepsTheRow()
    {
        Rig r;
        r.putShare(kNow + 1000);
        ShareModel m(r.opts());
        Rig::load(m);
        r.fake.intercept = [](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { return jdtest::reply(500); };
        QSignalSpy failed(&m, &ShareModel::stopFailed);
        QVERIFY(m.stop(0).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(m.rowCount(), 1);
        QCOMPARE(r.sharedObjects(), size_t(1));
    }

    // ---- the cleanup
    void theSweepWaitsForTheFirstUpToDate()
    {
        Rig r;
        r.putShare(kNow - 100000);
        ShareModel m(r.opts());
        QSignalSpy swept(&m, &ShareModel::swept);
        m.noteStatus(status(jd::SyncStatus::State::Starting));
        m.noteStatus(status(jd::SyncStatus::State::Syncing));
        QTest::qWait(150);
        QCOMPARE(swept.count(), 0);
        QCOMPARE(r.sharedObjects(), size_t(1));
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(swept.count(), 1, kWait);
        QCOMPARE(qvariant_cast<ShareSweep>(swept.at(0).at(0)).removed, 1);
        QCOMPARE(r.sharedObjects(), size_t(0));
    }

    void theSweepNeverRunsWhilePausedAndRunsWhenSyncingMay()
    {
        Rig r;
        r.putShare(kNow - 100000);
        ShareModel m(r.opts());
        QSignalSpy swept(&m, &ShareModel::swept);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        m.noteStatus(status(jd::SyncStatus::State::Paused));   // (by the person, or held back by the program: both look like this)
        QTest::qWait(150);
        QCOMPARE(swept.count(), 0);
        QCOMPARE(r.sharedObjects(), size_t(1));
        QCOMPARE(r.fake.requests, 0);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(swept.count(), 1, kWait);
        QCOMPARE(r.sharedObjects(), size_t(0));
    }

    void theSweepRepeatsEveryHourAndStaysPausedWhenPaused()
    {
        Rig r;
        ShareModel::Options o = r.opts();
        o.sweepEveryMs = 50;
        ShareModel m(o);
        QSignalSpy swept(&m, &ShareModel::swept);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_VERIFY_WITH_TIMEOUT(swept.count() >= 3, kWait);
        m.noteStatus(status(jd::SyncStatus::State::Paused));
        QTest::qWait(120);   // (let one that was already started end)
        const int n = swept.count();
        QTest::qWait(250);
        QCOMPARE(swept.count(), n);
        m.noteStatus(status(jd::SyncStatus::State::Syncing));
        QTRY_VERIFY_WITH_TIMEOUT(swept.count() > n, kWait);
    }

    void aSweepThatSaysMoreIsRepeatedAtOnce()
    {
        Rig r;
        for (int i = 0; i < 5; ++i) r.putShare(kNow - 100000 - i, "f.txt", QString("%1").arg(i, 32, 10, QLatin1Char('0')));
        ShareModel::Options o = r.opts();
        o.sweepWork = 2;
        ShareModel m(o);
        QSignalSpy swept(&m, &ShareModel::swept);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_VERIFY_WITH_TIMEOUT(r.sharedObjects() == 0, kWait);
        QTRY_VERIFY(swept.count() >= 3);
        int removed = 0;
        for (int i = 0; i < swept.count(); ++i) removed += qvariant_cast<ShareSweep>(swept.at(i).at(0)).removed;
        QCOMPARE(removed, 5);
        QVERIFY(qvariant_cast<ShareSweep>(swept.at(0).at(0)).more);
    }

    void theSweepsInAnHourAreCapped()
    {
        Rig r;
        for (int i = 0; i < 6; ++i) r.putShare(kNow - 100000 - i, "f.txt", QString("%1").arg(i, 32, 10, QLatin1Char('0')));
        ShareModel::Options o = r.opts();
        o.sweepWork = 1;
        o.maxSweepsPerHour = 2;
        ShareModel m(o);
        QSignalSpy swept(&m, &ShareModel::swept);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(swept.count(), 2, kWait);
        QTest::qWait(250);
        QCOMPARE(swept.count(), 2);
        QCOMPARE(m.sweepsInLastHour(), 2);
        QCOMPARE(r.sharedObjects(), size_t(4));
    }

    void aSweepThatRemovedSharesRefreshesAShowingList()
    {
        Rig r;
        r.putShare(kNow - 100000, "old.txt", "11111111111111111111111111111111");
        r.putShare(kNow + 1000, "new.txt", "22222222222222222222222222222222");
        ShareModel m(r.opts());
        Rig::load(m);
        QCOMPARE(m.rowCount(), 2);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(m.rowCount(), 1, kWait);
        QCOMPARE(m.rows()[0].name, QString("new.txt"));
    }

    // ---- no link anywhere
    void noLinkIsLoggedOrKeptOnDisk()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.putShare(kNow + 5000);
        const QStringList before = r.files();
        {
            { QMutexLocker lock(&g_logMutex); g_log.clear(); }
            QtMessageHandler old = qInstallMessageHandler(capture);
            {
                ShareModel m(r.opts());
                QSignalSpy done(&m, &ShareModel::shareFinished), ready(&m, &ShareModel::linkReady), failed(&m, &ShareModel::shareFailed);
                QVERIFY(m.share(path, jd::ShareLifetime::OneHour).ok());
                QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
                Rig::load(m);
                QVERIFY(m.copyLink(0).ok());
                QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
                const QString link = qvariant_cast<ShareReady>(ready.at(0).at(0)).link;
                QVERIFY(link.contains("X-Amz-Signature"));
                // a failure that has the link nearby
                r.fake.dateHeader = "Fri, 24 May 2013 00:16:40 GMT";
                QVERIFY(m.share(path).ok());
                QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
                const QString sentence = problemAt(failed).sentence;
                QVERIFY(!sentence.contains("X-Amz") && !sentence.contains("shared/"));
                QVERIFY(!m.rows().isEmpty());
                QVERIFY(m.stop(0).ok());
                QTRY_COMPARE(m.rowCount(), 1);
            }
            qInstallMessageHandler(old);
        }
        QMutexLocker lock(&g_logMutex);
        for (const QString &line : g_log) QVERIFY2(!line.contains("X-Amz") && !line.contains("shared/") && !line.contains("https://"), "a link or key was printed");
        QCOMPARE(r.files(), before);   // nothing was written anywhere under the test's folder
    }
};

JD_TEST(ShareModelTests);
#include "sharemodel_test.moc"
