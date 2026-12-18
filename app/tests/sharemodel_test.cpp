// The Share Link model over a pretend S3 service (no network, no real clock, no keyring, no windows).
#include "testmain.h"

#include "fakehttp.h"
#include "partupload.h"
#include "s3store.h"
#include "share.h"
#include "sharemodel.h"
#include "sigv4.h"
#include "synccontroller.h"
#include "syncstatus.h"

#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QMutex>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QTest>

#include <atomic>
#include <new>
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
        fake.putObject(keyAt(expiry, name, id).toStdString(), jd::Bytes{'x'});
    }
    size_t sharedObjects()
    {
        size_t n = 0;
        for (const auto &key : fake.objectKeys())
            if (key.compare(0, 7, "shared/") == 0) ++n;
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
        const auto stored = r.fake.objectsSnapshot();
        const std::string key = stored.begin()->first;
        QVERIFY(key.find("shared/") == 0);
        QVERIFY2(stored.begin()->second == jd::Bytes({'h', 'e', 'l', 'l', 'o', ' ', 's', 'h', 'a', 'r', 'e'}), "the copy is not the file");
        QTRY_VERIFY(!m.sharing());
    }

    void aListReadAfterTheUploadAndBeforeTheNewRowJoinsShowsTheShareOnce()
    {
        Rig r;
        const QString path = r.put("sub/report.txt", "hello share");
        ShareModel::Options o = r.opts();
        std::atomic<bool> armed{false}, held{false}, release{false}, claimed{false};
        const auto clock = o.now;
        // The engine reads the clock on the sending thread only after the file is up: hold that thread there.
        o.now = [&, clock]() -> int64_t {
            if (armed && QThread::currentThread() != qApp->thread() && r.sharedObjects() > 0 && !claimed.exchange(true)) {
                held = true;
                while (!release) std::this_thread::yield();
            }
            return clock();
        };
        ShareModel m(std::move(o));
        Rig::load(m);
        QSignalSpy done(&m, &ShareModel::shareFinished), failed(&m, &ShareModel::shareFailed);
        armed = true;
        QVERIFY(m.share(path).ok());
        QTRY_VERIFY_WITH_TIMEOUT(held.load(), kWait);
        QCOMPARE(r.sharedObjects(), size_t(1));
        Rig::load(m);   // a list that already holds the new share, answered before the sender posts its row
        QCOMPARE(m.rowCount(), 1);
        release = true;
        QTRY_VERIFY_WITH_TIMEOUT(done.count() + failed.count() == 1, kWait);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(m.rowCount(), 1);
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
        r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.url.find("partNumber=") != std::string::npos && !atPart.exchange(true)) {
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return std::nullopt;
        });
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
        QVERIFY2(r.fake.uploadCount() == 0, "an unfinished upload was left");
    }

    void aSecondShareWhileOneIsSendingIsRefused()
    {
        Rig r;
        const QString a = r.put("a.txt", "x"), b = r.put("b.txt", "y");
        std::atomic<bool> release{false}, entered{false};
        r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT" && !entered.exchange(true))
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return std::nullopt;
        });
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
        QCOMPARE(r.fake.requestCount(), 0);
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
        QCOMPARE(r.fake.requestCount(), 0);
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
        QCOMPARE(r.fake.requestCount(), 0);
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
        r.fake.setIntercept([](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { return jdtest::reply(500); });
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
        r.fake.setDateHeader("Fri, 24 May 2013 00:16:40 GMT");   // 1000 seconds ahead of this computer
        ShareModel m(r.opts());
        Rig::load(m);   // listing needs no trust in the service's clock
        QCOMPARE(m.rowCount(), 2);
        QSignalSpy failed(&m, &ShareModel::shareFailed), linkFailed(&m, &ShareModel::linkFailed), swept(&m, &ShareModel::swept);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::ClockDisagrees);
        QVERIFY(!problemAt(failed).sentence.isEmpty());
        QCOMPARE(r.sharedObjects(), size_t(2));   // nothing was added
        QVERIFY(m.copyLink(m.rows()[1].key).ok());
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
        r.fake.putObject("shared/not-a-share", jd::Bytes{'x'});
        r.fake.putObject("shared/1/2/3/4", jd::Bytes{'x'});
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
        r.fake.eraseObject(keyAt(kNow + 3600, "soon.txt", "33333333333333333333333333333333").toStdString());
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
        QVERIFY(m.copyLink(m.rows()[0].key).ok());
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
        const QString oldKey = m.rows()[0].key, goneKey = m.rows()[1].key;
        QVERIFY(m.copyLink(oldKey).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::Expired);
        r.fake.eraseObject(keyAt(kNow + 5000, "gone.txt", "22222222222222222222222222222222").toStdString());
        QVERIFY(m.copyLink(goneKey).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 2, kWait);
        QCOMPARE(problemAt(failed, 1).kind, Kind::Gone);
        QTRY_COMPARE(m.rowCount(), 1);
        QCOMPARE(m.copyLink(goneKey).kind, Kind::NoSuchRow);
        QCOMPARE(m.copyLink(QString()).kind, Kind::NoSuchRow);
    }

    void stopSharingRemovesTheObjectAndTheRow()
    {
        Rig r;
        r.putShare(kNow + 1000, "a.txt", "11111111111111111111111111111111");
        r.putShare(kNow + 2000, "b.txt", "22222222222222222222222222222222");
        ShareModel m(r.opts());
        Rig::load(m);
        QSignalSpy stopped(&m, &ShareModel::stopped);
        QVERIFY(m.stop(m.rows()[0].key).ok());
        QCOMPARE(m.rowCount(), 2);   // the row goes away when the service confirms, not before
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QCOMPARE(stopped.at(0).at(0).toString(), QString("a.txt"));
        QCOMPARE(m.rowCount(), 1);
        QCOMPARE(m.rows()[0].name, QString("b.txt"));
        QCOMPARE(r.sharedObjects(), size_t(1));
        QCOMPARE(m.stop(keyAt(kNow + 99, "nope.txt")).kind, Kind::NoSuchRow);
    }

    void aStopThatFailsKeepsTheRow()
    {
        Rig r;
        r.putShare(kNow + 1000);
        ShareModel m(r.opts());
        Rig::load(m);
        r.fake.setIntercept([](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { return jdtest::reply(500); });
        QSignalSpy failed(&m, &ShareModel::stopFailed);
        QVERIFY(m.stop(m.rows()[0].key).ok());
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
        QVERIFY2(m.sweepTimerRemainingMs() < 0 && !m.sweepIsWaiting(), "a sweep was scheduled before the first UpToDate");
        QCOMPARE(swept.count(), 0);
        QCOMPARE(r.fake.requestCount(), 0);
        QCOMPARE(r.sharedObjects(), size_t(1));
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(swept.count(), 1, kWait);
        QCOMPARE(qvariant_cast<ShareSweep>(swept.at(0).at(0)).removed, 1);
        QCOMPARE(r.sharedObjects(), size_t(0));
    }

    // A due sweep is held while the CURRENT status is anything but UpToDate, and runs at the next UpToDate.
    void aDueSweepWaitsWhileSyncingOfflinePausedOrNeedingYou_data()
    {
        QTest::addColumn<int>("state");
        QTest::newRow("syncing") << int(jd::SyncStatus::State::Syncing);
        QTest::newRow("offline") << int(jd::SyncStatus::State::NotConnected);
        QTest::newRow("needs you") << int(jd::SyncStatus::State::NeedsYou);
        QTest::newRow("paused") << int(jd::SyncStatus::State::Paused);
    }
    void aDueSweepWaitsWhileSyncingOfflinePausedOrNeedingYou()
    {
        QFETCH(int, state);
        Rig r;
        r.putShare(kNow - 100000);
        ShareModel m(r.opts());
        QSignalSpy swept(&m, &ShareModel::swept);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));   // (the sweep is due: its timer is set)
        m.noteStatus(status(jd::SyncStatus::State(state)));      // (no event runs between the two: the timer has not fired)
        QTRY_VERIFY_WITH_TIMEOUT(m.sweepIsWaiting(), kWait);     // the timer fired and the model said not now
        QCOMPARE(m.sweepTimerRemainingMs(), -1);
        QCOMPARE(swept.count(), 0);
        QCOMPARE(r.fake.requestCount(), 0);
        QCOMPARE(r.sharedObjects(), size_t(1));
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
        // settled: a sweep that was already started has ended, and the next one came due and was held
        QTRY_VERIFY_WITH_TIMEOUT(m.sweepIsWaiting() && !m.sweeping() && m.sweepTimerRemainingMs() < 0, kWait);
        const int n = swept.count(), requests = r.fake.requestCount();
        QCoreApplication::processEvents();
        QCOMPARE(swept.count(), n);
        QCOMPARE(r.fake.requestCount(), requests);
        m.noteStatus(status(jd::SyncStatus::State::Syncing));
        QVERIFY(!m.sweeping() && m.sweepTimerRemainingMs() < 0);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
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
        // settled: the third came due and the cap refused it (the timer now has the best part of an hour left)
        QTRY_VERIFY_WITH_TIMEOUT(m.sweepTimerRemainingMs() > 1000 && !m.sweeping(), kWait);
        const int requests = r.fake.requestCount();
        QCoreApplication::processEvents();
        QCOMPARE(swept.count(), 2);
        QCOMPARE(r.fake.requestCount(), requests);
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
                QVERIFY(m.copyLink(m.rows()[0].key).ok());
                QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
                const QString link = qvariant_cast<ShareReady>(ready.at(0).at(0)).link;
                QVERIFY(link.contains("X-Amz-Signature"));
                // a failure that has the link nearby
                r.fake.setDateHeader("Fri, 24 May 2013 00:16:40 GMT");
                QVERIFY(m.share(path).ok());
                QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
                const QString sentence = problemAt(failed).sentence;
                QVERIFY(!sentence.contains("X-Amz") && !sentence.contains("shared/"));
                QVERIFY(!m.rows().isEmpty());
                QVERIFY(m.stop(m.rows()[0].key).ok());
                QTRY_COMPARE(m.rowCount(), 1);
            }
            qInstallMessageHandler(old);
        }
        QMutexLocker lock(&g_logMutex);
        for (const QString &line : g_log) QVERIFY2(!line.contains("X-Amz") && !line.contains("shared/") && !line.contains("https://"), "a link or key was printed");
        QCOMPARE(r.files(), before);   // nothing was written anywhere under the test's folder
    }
    // ---- quit
    void quittingWhileARequestIsStuckReturnsSoonAndPostsNothing()
    {
        std::atomic<bool> stuck{false}, release{false};
        Rig r;
        r.putShare(kNow + 1000);
        r.fake.setIntercept([&](const jd::HttpRequest &) -> std::optional<jd::HttpResult> {
            if (!stuck.exchange(true))
                for (int i = 0; i < 1500 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return std::nullopt;
        });
        QElapsedTimer clock;
        {
            ShareModel::Options o = r.opts();
            o.quitWaitMs = 300;
            auto m = std::make_unique<ShareModel>(o);
            m->refresh();
            QTRY_VERIFY_WITH_TIMEOUT(stuck.load(), kWait);
            clock.start();
            m.reset();   // the worker is inside a request that will not end for 15 seconds
        }
        const qint64 took = clock.elapsed();
        release = true;
        QVERIFY2(took < 5000, qPrintable(QString("the destructor took %1 ms").arg(took)));
        // the let-go thread finishes its job (two more requests: the clock, then the list) and posts nothing
        QTRY_VERIFY_WITH_TIMEOUT(r.fake.requestCount() >= 2, kWait);
        QTest::qWait(50);
        QCoreApplication::processEvents();
    }

    // ---- a job that throws still answers
    void aThrowingStoreStillAnswersAndFreesEveryFlag()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.putShare(kNow + 1000);
        ShareModel m(r.opts());
        Rig::load(m);
        const QString key = m.rows()[0].key;
        r.fake.setIntercept([](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { throw std::bad_alloc(); });
        QSignalSpy shareFailed(&m, &ShareModel::shareFailed), listFailed(&m, &ShareModel::listFailed), linkFailed(&m, &ShareModel::linkFailed),
            stopFailed(&m, &ShareModel::stopFailed), swept(&m, &ShareModel::swept);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(shareFailed.count(), 1, kWait);
        QCOMPARE(problemAt(shareFailed).kind, Kind::Failed);
        QVERIFY(!m.sharing());
        m.refresh();
        QTRY_COMPARE_WITH_TIMEOUT(listFailed.count(), 1, kWait);
        QCOMPARE(problemAt(listFailed).kind, Kind::Failed);
        QVERIFY(!m.loading());
        QVERIFY(m.copyLink(key).ok());
        QTRY_COMPARE_WITH_TIMEOUT(linkFailed.count(), 1, kWait);
        QCOMPARE(problemAt(linkFailed).kind, Kind::Failed);
        QVERIFY(m.copyLink(key).ok());   // (the key is free again)
        QTRY_COMPARE_WITH_TIMEOUT(linkFailed.count(), 2, kWait);
        QVERIFY(m.stop(key).ok());
        QTRY_COMPARE_WITH_TIMEOUT(stopFailed.count(), 1, kWait);
        QCOMPARE(problemAt(stopFailed).kind, Kind::Failed);
        QCOMPARE(m.rowCount(), 1);
        m.noteStatus(status(jd::SyncStatus::State::UpToDate));
        QTRY_COMPARE_WITH_TIMEOUT(swept.count(), 1, kWait);
        QCOMPARE(qvariant_cast<ShareSweep>(swept.at(0).at(0)).problem.kind, Kind::Failed);
        QVERIFY(!m.sweeping());
    }

    // ---- rows are named by key
    void aStopNamesTheShareNotTheRowSoAReorderCannotChangeTheTarget()
    {
        Rig r;
        r.putShare(kNow + 2000, "b.txt", "22222222222222222222222222222222");
        r.putShare(kNow + 3000, "c.txt", "33333333333333333333333333333333");
        ShareModel m(r.opts());
        Rig::load(m);
        QCOMPARE(m.rows()[0].name, QString("b.txt"));
        const QString captured = m.rows()[0].key;   // what a confirm dialog holds
        r.putShare(kNow + 1000, "a.txt", "11111111111111111111111111111111");   // a refresh now puts a.txt in front
        Rig::load(m);
        QCOMPARE(m.rows()[0].name, QString("a.txt"));
        QSignalSpy stopped(&m, &ShareModel::stopped);
        QVERIFY(m.stop(captured).ok());
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QCOMPARE(stopped.at(0).at(0).toString(), QString("b.txt"));
        QCOMPARE(r.sharedObjects(), size_t(2));
        QVERIFY(r.fake.hasObject(keyAt(kNow + 1000, "a.txt", "11111111111111111111111111111111").toStdString()));
        QVERIFY(!r.fake.hasObject(keyAt(kNow + 2000, "b.txt", "22222222222222222222222222222222").toStdString()));
        QSignalSpy ready(&m, &ShareModel::linkReady);
        const QString cKey = m.rows()[1].key;
        r.putShare(kNow + 500, "z.txt", "00000000000000000000000000000000");
        Rig::load(m);
        QVERIFY(m.copyLink(cKey).ok());
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
        QCOMPARE(qvariant_cast<ShareReady>(ready.at(0).at(0)).name, QString("c.txt"));
        QCOMPARE(m.copyLink(captured).kind, Kind::NoSuchRow);   // a share that is gone is not found by any row
    }

    // ---- a list read before an upload finished does not undo it
    void aListReadBeforeAnUploadFinishedKeepsTheNewRow()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.putShare(kNow + 100, "zz.txt", "ffffffffffffffffffffffffffffffff");
        ShareModel m(r.opts());
        Rig::load(m);
        std::atomic<int> n{0};
        std::atomic<bool> blocked{false}, release{false};
        r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (!blocked && ++n == 2 && req.method == "GET") {   // the refresh's own list (its first request is the clock)
                blocked = true;
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                for (const auto &key : r.fake.objectKeys())   // the list it answers is from before the upload
                    if (key.find("a.txt") != std::string::npos) r.fake.eraseObject(key);
            }
            return std::nullopt;
        });
        QSignalSpy done(&m, &ShareModel::shareFinished);
        m.refresh();
        QTRY_VERIFY_WITH_TIMEOUT(blocked.load(), kWait);
        QVERIFY(m.share(path, jd::ShareLifetime::OneHour).ok());
        QTRY_COMPARE_WITH_TIMEOUT(done.count(), 1, kWait);
        QCOMPARE(m.rowCount(), 2);
        release = true;
        QTRY_VERIFY_WITH_TIMEOUT(!m.loading(), kWait);
        QStringList names;
        for (const ShareRow &row : m.rows()) names << row.name;
        QCOMPARE(names, QStringList({"zz.txt", "a.txt"}));
    }

    // ---- a cancel that comes after the only request was sent
    void cancelOfASmallFileTakesTheCopyBackAndSaysCancelled()
    {
        Rig r;
        const QString path = r.put("a.txt", "small");
        std::atomic<bool> inPut{false}, release{false};
        r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT" && !inPut.exchange(true))
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return std::nullopt;
        });
        ShareModel m(r.opts());
        QSignalSpy cancelled(&m, &ShareModel::shareCancelled), done(&m, &ShareModel::shareFinished), failed(&m, &ShareModel::shareFailed);
        Rig::load(m);
        QVERIFY(m.share(path).ok());
        QTRY_VERIFY_WITH_TIMEOUT(inPut.load(), kWait);
        m.cancelShare();
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
        QCOMPARE(done.count() + failed.count(), 0);
        QCOMPARE(r.sharedObjects(), size_t(0));
        QCOMPARE(m.rowCount(), 0);
        QTRY_VERIFY(!m.sharing());
    }

    void ifTheCopyCannotBeTakenBackTheFailureIsSaidAndTheRowStaysToBeStopped()
    {
        Rig r;
        const QString path = r.put("a.txt", "small");
        std::atomic<bool> inPut{false}, release{false}, cancelAsked{false};
        r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT" && !inPut.exchange(true))
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (req.method == "DELETE" && cancelAsked) return jdtest::reply(500);
            return std::nullopt;
        });
        ShareModel m(r.opts());
        QSignalSpy cancelled(&m, &ShareModel::shareCancelled), done(&m, &ShareModel::shareFinished), failed(&m, &ShareModel::shareFailed);
        Rig::load(m);
        QVERIFY(m.share(path).ok());
        QTRY_VERIFY_WITH_TIMEOUT(inPut.load(), kWait);
        m.cancelShare();
        cancelAsked = true;
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::Unreachable);
        QCOMPARE(done.count() + cancelled.count(), 0);
        QCOMPARE(r.sharedObjects(), size_t(1));
        QCOMPARE(m.rowCount(), 1);   // the copy is still there, so it can be stopped
        r.fake.setIntercept(nullptr);
        QSignalSpy stopped(&m, &ShareModel::stopped);
        QVERIFY(m.stop(m.rows()[0].key).ok());
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QCOMPARE(r.sharedObjects(), size_t(0));
    }

    // ---- one question per share at a time
    void aSecondStopOrCopyLinkForTheSameShareWhileOneRunsDoesNothing()
    {
        Rig r;
        r.putShare(kNow + 1000);
        ShareModel m(r.opts());
        Rig::load(m);
        const QString key = m.rows()[0].key;
        std::atomic<bool> blocked{false}, release{false};
        std::atomic<int> deletes{0};
        r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "DELETE") {
                ++deletes;
                if (!blocked.exchange(true))
                    for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return std::nullopt;
        });
        QSignalSpy stopped(&m, &ShareModel::stopped), failed(&m, &ShareModel::stopFailed), ready(&m, &ShareModel::linkReady), linkFailed(&m, &ShareModel::linkFailed);
        QVERIFY(m.stop(key).ok());
        QTRY_VERIFY_WITH_TIMEOUT(blocked.load(), kWait);
        QVERIFY(m.stop(key).ok());       // nothing happens
        QVERIFY(m.copyLink(key).ok());   // nothing happens
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        Rig::load(m);   // (a job queued behind them: when it has answered, anything they would have sent has been)
        QCOMPARE(stopped.count(), 1);
        QCOMPARE(failed.count() + ready.count() + linkFailed.count(), 0);
        QCOMPARE(deletes.load(), 1);
        QCOMPARE(m.rowCount(), 0);
    }

    void aSecondCopyLinkForTheSameShareWhileOneRunsDoesNothing()
    {
        Rig r;
        r.putShare(kNow + 5000);
        ShareModel m(r.opts());
        Rig::load(m);
        const QString key = m.rows()[0].key;
        std::atomic<bool> blocked{false}, release{false};
        r.fake.setIntercept([&](const jd::HttpRequest &) -> std::optional<jd::HttpResult> {
            if (!blocked.exchange(true))
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return std::nullopt;
        });
        QSignalSpy ready(&m, &ShareModel::linkReady);
        QVERIFY(m.copyLink(key).ok());
        QTRY_VERIFY_WITH_TIMEOUT(blocked.load(), kWait);
        QVERIFY(m.copyLink(key).ok());
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
        Rig::load(m);
        QCOMPARE(ready.count(), 1);
    }

    // ---- the file is looked at again on the worker
    void aFileThatVanishesAfterTheFirstLookIsRefusedBeforeTheUpload()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.fake.setIntercept([&](const jd::HttpRequest &) -> std::optional<jd::HttpResult> {
            QFile::remove(path);   // between the first look and the upload (the clock is read in between)
            return std::nullopt;
        });
        ShareModel m(r.opts());
        QSignalSpy failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::Missing);
        for (const std::string &line : r.fake.methodsSnapshot()) QVERIFY2(line.compare(0, 4, "PUT ") != 0, "the file was uploaded");
    }

    // ---- the secrets
    void theModelKeepsNeitherThePassphraseNorTheDriveKey()
    {
        Rig r;
        ShareModel::Options o = r.opts();
        o.config.secretKey = "secret";
        o.config.passphrase = "passphrase";
        o.config.driveKey = QByteArray("drivekey");
        ShareModel m(o);
        QVERIFY(m.config().passphrase.isEmpty());
        QVERIFY(m.config().driveKey.isEmpty());
        QCOMPARE(m.config().secretKey, QString("secret"));   // (a share signs with it)
        QCOMPARE(m.config().folder, r.folder);
    }

    void anEncryptedDriveIsStillOpenedAfterTheKeysWereLetGo()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        ShareModel::Options o;   // the model opens the store the way the runner does
        o.config.folder = r.folder;
        o.config.endpoint = "file://" + r.dir.filePath("store");
        o.config.bucket = "b";
        o.config.accessKey = "a";
        o.config.secretKey = "s";
        o.config.encrypted = true;
        o.config.driveKey = QByteArray("drivekey");
        ShareModel m(o);
        QSignalSpy failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::NotSupported);   // (not NotConnected: the drive was not locked)
    }

    // ---- the link running out
    void aServiceWordInAnErrorIsNotTakenForTheLinkRunningOut()
    {
        Rig r;
        const QString path = r.put("a.txt", "x");
        r.fake.setIntercept([](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT") return jdtest::reply(503);
            return std::nullopt;
        });
        ShareModel m(r.opts());
        QSignalSpy failed(&m, &ShareModel::shareFailed);
        QVERIFY(m.share(path).ok());
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWait);
        QCOMPARE(problemAt(failed).kind, Kind::Unreachable);
    }

    // ---- the timers and the controller
    void everyProblemKindHasItsApprovedSentence()
    {
        const std::pair<Kind, const char *> table[] = {
            {Kind::NotConnected, "JeffDrive is not set up yet. Set up JeffDrive, then share the file."},
            {Kind::NotSupported, "This drive's storage cannot make links. Links need an S3-compatible storage service."},
            {Kind::FolderMissing, "Your JeffDrive folder could not be found. If it is on another disk, connect that disk and try again."},
            {Kind::OutsideFolder, "Only a file inside your JeffDrive folder can be shared. Move or copy the file there first."},
            {Kind::IsLink, "This file is a shortcut (a symbolic link). Share the file it points to instead."},
            {Kind::NotAFile, "Only a single file can be shared, not a folder. To share several files, put them in one zip file and share that."},
            {Kind::Missing, "That file could not be found. It may have been moved, renamed, or deleted. Choose the file again."},
            {Kind::NameNotAllowed, "This file's name is too long or has characters that cannot be used in a link. Rename the file and try again."},
            {Kind::Busy, "JeffDrive is still generating another link. Wait for it to finish, or cancel it first."},
            {Kind::ClockDisagrees, "This computer's clock is off by more than 15 minutes. Set the clock to the right time, then try again."},
            {Kind::AccessDenied, "Your storage service turned down JeffDrive's access keys. Open the Status page and choose Enter the Keys Again."},
            {Kind::Unreachable, "JeffDrive could not reach the storage service. Check the connection and try again."},
            {Kind::FileChanged, "The file changed or could not be read while JeffDrive was sending it. Close the file in other programs, then try again."},
            {Kind::TookTooLong, "The file took longer to send than the link would last. Choose a longer time, or try again."},
            {Kind::Expired, "This link has expired. To share the file again, generate a new link."},
            {Kind::Gone, "This file is no longer shared. To share it again, generate a new link."},
            {Kind::NoSuchRow, "This file is no longer shared. To share it again, generate a new link."},
            {Kind::Failed, "JeffDrive ran into a problem and could not finish. Try again."},
        };
        for (const auto &row : table) QCOMPARE(ShareModel::problemSentence(row.first), QString(row.second));
        QVERIFY(ShareModel::problemSentence(Kind::None).isEmpty());
    }

    void theTickRunsOnlyWhileThereAreRows()
    {
        Rig r;
        r.putShare(kNow + 1000);
        ShareModel m(r.opts());
        QVERIFY(!m.tickRunning());
        Rig::load(m);
        QVERIFY(m.tickRunning());
        QSignalSpy stopped(&m, &ShareModel::stopped);
        QVERIFY(m.stop(m.rows()[0].key).ok());
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QVERIFY(!m.tickRunning());
    }

    void aSecondControllerReplacesTheFirstAndNullLetsGo()
    {
        Rig r;
        jd::SyncController a, b;
        a.setStatus(status(jd::SyncStatus::State::Syncing));
        b.setStatus(status(jd::SyncStatus::State::Syncing));
        ShareModel m(r.opts());
        m.setController(&a);
        m.setController(&b);
        a.setStatus(status(jd::SyncStatus::State::UpToDate));
        QCOMPARE(m.sweepTimerRemainingMs(), -1);   // the old one is not listened to
        b.setStatus(status(jd::SyncStatus::State::UpToDate));
        QVERIFY(m.sweepTimerRemainingMs() >= 0);
        a.setStatus(status(jd::SyncStatus::State::Syncing));
        ShareModel m2(r.opts());
        m2.setController(&a);
        m2.setController(nullptr);
        a.setStatus(status(jd::SyncStatus::State::Syncing));
        a.setStatus(status(jd::SyncStatus::State::UpToDate));
        QCOMPARE(m2.sweepTimerRemainingMs(), -1);
    }
};

JD_TEST(ShareModelTests);
#include "sharemodel_test.moc"
