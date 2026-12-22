#include "testmain.h"

#include "bucketcheck.h"
#include "bucketcheck_hooks.h"
#include "fakehttp.h"
#include "s3store.h"

#include <QElapsedTimer>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QTest>
#include <QThread>

#include <atomic>
#include <set>

using jd::BucketCheck;
using jd::BucketOutcome;
using jd::BucketRow;
using jd::BucketRequest;
using Kind = jd::BucketRow::Kind;
using jdtest::errorXml;
using jdtest::FakeS3;
using jdtest::netError;
using jdtest::reply;

namespace {

const char *kKeyId = "AKIABUCKETCHECKKEYID";
const char *kSecret = "bucket-check-secret-must-never-show-0123456789";

jd::BucketHooks hooksFor(FakeS3 &fake)
{
    jd::BucketHooks h;
    h.makeHttp = [&fake] { return fake.ref(); };
    h.s3.sleep = [](int) {};
    h.s3.now = [] { return int64_t(1369353600); };
    return h;
}

BucketRequest requestFor(const QString &company = "Cloudflare")
{
    BucketRequest r;
    r.settings.endpoint = "https://s3.example.com";
    r.settings.region = "us-east-1";
    r.settings.bucket = "bkt";
    r.settings.accessKey = kKeyId;
    r.settings.secretKey = kSecret;
    r.company = company;
    return r;
}

BucketOutcome runIt(FakeS3 &fake, const std::function<void(int, int)> &progress = {}, const std::atomic<bool> *cancelled = nullptr)
{
    std::atomic<bool> never{false};
    return BucketCheck::run(requestFor(), hooksFor(fake), progress, cancelled ? *cancelled : never);
}

QString allText(const BucketOutcome &o)
{
    QString t = o.headline + "\n" + o.whatToDo;
    for (const auto &r : o.groups) t += "\n" + r.text + "\n" + r.whatToDo;
    for (const auto &r : o.all) t += "\n" + r.id + "\n" + r.text + "\n" + r.whatToDo + "\n" + r.detail;
    return t;
}

void noLeaks(const BucketOutcome &o)
{
    const QString t = allText(o);
    for (const char *bad : {kKeyId, kSecret, "X-Amz", "Signature", "https://", "s3.example.com"})
        QVERIFY2(!t.contains(QLatin1String(bad)), bad);
}

bool hasKind(const QList<BucketRow> &rows, Kind k)
{
    for (const auto &r : rows)
        if (r.kind == k) return true;
    return false;
}

void leavesNothing(FakeS3 &fake)
{
    QVERIFY2(fake.objectCount() == 0, qPrintable(QString::number(fake.objectCount()) + " objects left"));
    QVERIFY2(fake.uploadCount() == 0, "an unfinished upload is left");
}

} // namespace

class BucketCheckTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theEnginesAnswerForCleanupReachesTheOutcome()
    {
        FakeS3 fake;
        fake.dateHeader = "Fri, 24 May 2013 00:00:03 GMT";   // the fake's clock plus 3 seconds: LastModified is in step
        const BucketOutcome o = runIt(fake);
        QVERIFY(o.usable);
        QVERIFY(o.cleanupAvailable);
    }
    void aWorkingBucketPassesAndIsLeftEmpty()
    {
        FakeS3 fake;
        const BucketOutcome o = runIt(fake);
        QVERIFY(o.usable);
        QVERIFY(!o.cancelled);
        QVERIFY(!o.warning);
        QCOMPARE(o.headline, QString("This bucket works with JeffDrive"));
        QVERIFY(!o.cleanupAvailable);   // (no service time to compare with: cleanup is not offered)
        QCOMPARE(o.groups.size(), 3);
        QCOMPARE(o.groups[0].text, QString("The keys are accepted"));
        QCOMPARE(o.groups[1].text, QString("Files can be written, read back, and deleted"));
        QCOMPARE(o.groups[2].text, QString("Large uploads can be done in parts and resumed"));
        for (const auto &r : o.groups) QCOMPARE(r.kind, Kind::Ok);
        QCOMPARE(o.all.size(), 20);
        for (const auto &r : o.all) QVERIFY2(r.kind == Kind::Ok || r.id == "clock" || r.id == "last_modified", qPrintable(r.id));   // (the pretend service sends no date, so the clocks are not compared)
        QVERIFY(o.conditionalWritesHonored);
        QVERIFY(!o.leftBehind);
        leavesNothing(fake);
        noLeaks(o);
    }
    void progressGoesForwardAndEndsAtTheTotal()
    {
        FakeS3 fake;
        std::vector<std::pair<int, int>> seen;
        runIt(fake, [&seen](int done, int total) { seen.emplace_back(done, total); });
        QVERIFY(seen.size() >= 3);
        for (size_t i = 1; i < seen.size(); ++i) QVERIFY(seen[i].first > seen[i - 1].first);
        QCOMPARE(seen.back().first, seen.back().second);
        for (const auto &s : seen) QCOMPARE(s.second, 20);
    }
    void aServiceThatDoesNotDoWriteOnlyIfNewIsAWarningNotAFailure()
    {
        const QString note =
            "One thing works differently here: this service does not offer \"write only if new,\" so JeffDrive checks first and then writes. Nothing stops working.";
        {   // ignores the header
            FakeS3 fake;
            fake.honorsIfNoneMatch = false;
            const BucketOutcome o = runIt(fake);
            QVERIFY(o.usable);
            QVERIFY(o.warning);
            QVERIFY(!o.conditionalWritesHonored);
            QCOMPARE(o.groups.size(), 4);
            QCOMPARE(o.groups[3].kind, Kind::Note);
            QCOMPARE(o.groups[3].text, note);
            QCOMPARE(o.headline, QString("This bucket works with JeffDrive"));
            leavesNothing(fake);
        }
        {   // refuses the header (Backblaze B2 answers 501)
            FakeS3 fake;
            fake.refusesIfNoneMatch = true;
            const BucketOutcome o = runIt(fake);
            QVERIFY(o.usable);
            QVERIFY(o.warning);
            QCOMPARE(o.groups.back().text, note);
            leavesNothing(fake);
        }
    }
    void aServiceWithNoUploadsInPartsIsAWarningToo()
    {
        FakeS3 fake;
        fake.multipart = false;
        const BucketOutcome o = runIt(fake);
        QVERIFY(o.usable);
        QVERIFY(o.warning);
        QCOMPARE(o.groups[2].kind, Kind::Note);
        QVERIFY(!o.groups[2].whatToDo.isEmpty());
        leavesNothing(fake);
    }

    // ---- each way it can go wrong, with the sentence and what to do about it, and nothing left in the bucket
    void aWrongAccessKeyIsNamedAndSaysWhatToDo()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(reply(403, errorXml("InvalidAccessKeyId"))); };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].kind, Kind::Problem);
        QCOMPARE(o.groups[0].text, QString("Your storage service turned down JeffDrive's access keys."));
        QCOMPARE(o.whatToDo, QString("Check the access key and the secret key, or make a new pair at Cloudflare and enter them again."));
        QCOMPARE(o.groups[0].whatToDo, o.whatToDo);
        QCOMPARE(o.headline, QString("This bucket cannot be used yet"));
        leavesNothing(fake);
        noLeaks(o);
    }
    void aWrongSecretKeyIsNamedToo()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(reply(403, errorXml("SignatureDoesNotMatch"))); };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("Your storage service turned down JeffDrive's access keys."));
        QCOMPARE(o.whatToDo, QString("Check that the secret key was copied exactly, with no extra spaces, or make a new pair at Cloudflare."));
        leavesNothing(fake);
    }
    void aBucketThatIsNotThereIsNamed()
    {
        FakeS3 fake;
        fake.bucket = "another";
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("The bucket was not found."));
        QCOMPARE(o.whatToDo, QString("Check the bucket name, and that the address and region are the ones the service shows for that bucket."));
        leavesNothing(fake);
    }
    void aKeyThatMayNotListSaysSo()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(reply(403, errorXml("AccessDenied"))); };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("These keys are not allowed to list the files in this bucket."));
        QVERIFY(o.whatToDo.contains("Cloudflare"));
        leavesNothing(fake);
    }
    void aReadOnlyKeyIsToldApartFromAWrongKey()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.method == "PUT" || r.method == "DELETE" || r.method == "POST") return reply(403, errorXml("AccessDenied"));
            return std::nullopt;
        };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].kind, Kind::Ok);   // the keys are accepted: they can look
        QCOMPARE(o.groups[1].kind, Kind::Problem);
        QCOMPARE(o.groups[1].text, QString("These keys can look at the bucket, but not change it."));
        QCOMPARE(o.whatToDo, QString("At Cloudflare, give the keys permission to write and delete files, not only to read them."));
        leavesNothing(fake);
    }
    void aServiceThatCannotBeReachedSaysSo()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(netError(jd::HttpError::Connect)); };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("JeffDrive could not reach the service."));
        QCOMPARE(o.whatToDo, QString("Check the address, and that this computer is online."));
        leavesNothing(fake);
    }
    void aServiceThatTooksTooLongIsNotAFailureOfTheKeys()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(netError(jd::HttpError::Timeout)); };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("The service took too long to answer."));
        QCOMPARE(o.whatToDo, QString("Try again. If it keeps happening, check this computer's internet connection."));
    }
    void aWrongRegionNamesTheRightOne()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &) {
            return std::optional<jd::HttpResult>(reply(400, "<?xml version=\"1.0\"?><Error><Code>AuthorizationHeaderMalformed</Code>"
                                                            "<Message>the region is wrong</Message><Region>eu-west-1</Region></Error>"));
        };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("The region does not match this bucket."));
        QCOMPARE(o.whatToDo, QString("Change the region to \"eu-west-1\"."));
    }
    void everyProblemHasItsOwnSentenceAndAWhatToDoLine()
    {
        QSet<QString> sentences;
        auto add = [&](std::function<void(FakeS3 &)> arrange) {
            FakeS3 fake;
            arrange(fake);
            const BucketOutcome o = runIt(fake);
            QVERIFY(!o.usable);
            QVERIFY(!o.groups.isEmpty());
            QVERIFY(!o.groups[0].text.isEmpty() || !o.groups[1].text.isEmpty());
            QVERIFY(!o.whatToDo.isEmpty());
            sentences.insert(o.headline + "|" + o.whatToDo);
            noLeaks(o);
        };
        auto answer = [](FakeS3 &f, int status, const std::string &body, jd::HttpHeaders h = {}) {
            f.intercept = [=](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(reply(status, body, h)); };
        };
        add([&](FakeS3 &f) { answer(f, 200, "<html><body>Sign in to the hotel wifi</body></html>"); });
        add([&](FakeS3 &f) { f.intercept = [](const jd::HttpRequest &) { return std::optional<jd::HttpResult>(netError(jd::HttpError::TlsFailed)); }; });
        add([&](FakeS3 &f) {
            f.dateHeader = "Fri, 24 May 2013 00:30:00 GMT";
            answer(f, 403, errorXml("RequestTimeTooSkewed"));
        });
        add([&](FakeS3 &f) { answer(f, 503, ""); });
        add([&](FakeS3 &f) { answer(f, 301, errorXml("PermanentRedirect"), {{"x-amz-bucket-region", "us-west-2"}}); });
        QVERIFY(sentences.size() >= 4);
    }

    // ---- cancel
    void aCheckCancelledBeforeItStartsTouchesNothing()
    {
        FakeS3 fake;
        std::atomic<bool> cancelled{true};
        const BucketOutcome o = runIt(fake, {}, &cancelled);
        QVERIFY(o.cancelled);
        QVERIFY(!o.usable);
        QCOMPARE(fake.requests, 0);
        leavesNothing(fake);
    }
    void aCheckCancelledInTheMiddleCleansUpAfterItself()
    {
        for (int stopAt : {2, 4, 6, 9, 11, 13}) {
            FakeS3 fake;
            std::atomic<bool> cancelled{false};
            const BucketOutcome o = runIt(fake, [&](int done, int) { if (done >= stopAt) cancelled = true; }, &cancelled);
            QVERIFY2(o.cancelled, qPrintable(QString::number(stopAt)));
            QVERIFY(!o.usable);
            QVERIFY2(fake.objectCount() == 0, qPrintable(QString("stop at %1: %2 objects left").arg(stopAt).arg(fake.objectCount())));
            QVERIFY2(fake.uploadCount() == 0, qPrintable(QString("stop at %1: an unfinished upload").arg(stopAt)));
        }
    }
    void aCheckCancelledInTheMiddleOfALargeUploadLeavesNoPartsBehind()
    {
        FakeS3 fake;
        std::atomic<bool> cancelled{false};
        fake.intercept = [&](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.method == "PUT" && r.url.find("partNumber=1") != std::string::npos) cancelled = true;   // the first part is on its way
            return std::nullopt;
        };
        const BucketOutcome o = runIt(fake, {}, &cancelled);
        QVERIFY(o.cancelled);
        QVERIFY(!fake.partsReceived.empty());   // the upload was really under way
        leavesNothing(fake);
    }

    // ---- B7: the sweep goes behind every run that may have left something
    void aCleanUpThatFailedIsFinishedBySweepingTheRunsName()
    {
        FakeS3 fake;
        int refused = 0;
        fake.intercept = [&refused](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.method == "DELETE" && r.url.find("/raw") != std::string::npos && refused < 2) {   // (the engine's clean-up meets this)
                ++refused;
                return reply(403, errorXml("AccessDenied"));
            }
            return std::nullopt;
        };
        const BucketOutcome o = runIt(fake);
        QVERIFY2(refused >= 1, "the engine's clean-up did not meet a refused delete");
        leavesNothing(fake);
        QVERIFY(!o.leftBehind);   // the sweep removed what the clean-up could not
        QVERIFY(o.leftover.isEmpty());
    }
    void aRunThatEndedInAnErrorIsSweptToo()
    {
        FakeS3 fake;
        int refused = 0;
        fake.intercept = [&refused](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.method == "PUT" && r.url.find("/record") != std::string::npos) return reply(403, errorXml("AccessDenied"));   // a required check fails
            if (r.method == "DELETE" && r.url.find("/store") != std::string::npos && refused < 2) {
                ++refused;
                return reply(403, errorXml("AccessDenied"));
            }
            return std::nullopt;
        };
        const BucketOutcome o = runIt(fake);
        QVERIFY(!o.usable);
        QVERIFY(!o.cancelled);
        QVERIFY(refused >= 1);
        leavesNothing(fake);
        QVERIFY(!o.leftBehind);
    }
    void aSweepThatFailsSaysWhatMayBeLeftAndTheFoldersName()
    {
        FakeS3 fake;
        fake.intercept = [](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.method == "DELETE" && r.url.find("/raw") != std::string::npos) return reply(403, errorXml("AccessDenied"));   // always
            return std::nullopt;
        };
        const BucketOutcome o = runIt(fake);
        QVERIFY(o.leftBehind);
        QVERIFY(fake.objectCount() > 0);
        const std::string key = fake.objectKeys().front();
        const QString folder = QString::fromStdString(key.substr(0, key.find('/')));
        QVERIFY2(folder.startsWith("jeffdrive-test-"), qPrintable(folder));
        QVERIFY2(o.leftover.contains(folder), qPrintable(o.leftover));
        QVERIFY(o.leftover.contains("may still be in your bucket"));
        bool shown = false;
        for (const auto &r : o.groups) shown = shown || r.text == o.leftover;
        QVERIFY(shown);   // (the Test screen shows it)
        noLeaks(o);
        // a cancelled run says the same
        FakeS3 other;
        std::atomic<bool> cancelled{false};
        other.intercept = [&cancelled](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.url.find("/suffix") != std::string::npos) cancelled = true;
            if (r.method == "DELETE" && r.url.find("/raw") != std::string::npos) return reply(403, errorXml("AccessDenied"));
            if (r.method == "DELETE" && r.url.find("/store") != std::string::npos) return reply(403, errorXml("AccessDenied"));
            return std::nullopt;
        };
        const BucketOutcome c = runIt(other, {}, &cancelled);
        QVERIFY(c.cancelled);
        QVERIFY(c.leftBehind);
        QVERIFY(c.leftover.contains("jeffdrive-test-"));
    }
    void theSweepsPausesBetweenTriesAreCutShortByACancel()
    {
        FakeS3 fake;
        std::atomic<bool> cancelled{false};
        std::atomic<qint64> cancelledAt{-1};   // the clock, in ms, at the request that cancels
        QElapsedTimer timer;
        timer.start();
        fake.intercept = [&cancelled, &cancelledAt, &timer](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.url.find("/suffix") != std::string::npos) {
                qint64 none = -1;
                cancelledAt.compare_exchange_strong(none, timer.elapsed());
                cancelled = true;
            }
            if (r.method == "DELETE" && r.url.find("/store") != std::string::npos) return reply(503, errorXml("SlowDown"));   // retried, with pauses
            return std::nullopt;
        };
        jd::BucketHooks hooks = hooksFor(fake);
        hooks.s3.sleep = nullptr;          // the real pauses ...
        // ... and so long that a pause that is not cut short is minutes, whatever the machine: the run's own pauses are held to
        // 100 to 500 ms by the engine, so only the sweep's (which a cancel shortens to 200 ms at most) can be this long
        hooks.s3.baseDelayMs = 600000;
        hooks.s3.maxDelayMs = 600000;
        const BucketOutcome o = BucketCheck::run(requestFor(), hooks, {}, cancelled);
        const qint64 total = timer.elapsed();
        QVERIFY(o.cancelled);
        QVERIFY(cancelledAt.load() >= 0);
        // The pauses cut short add up to about a second (6 of 200 ms); one left whole is 150 s or more. The bound sits between,
        // far from both, so a slow or busy machine does not decide it.
        const qint64 afterCancel = total - cancelledAt.load();
        QVERIFY2(afterCancel < 60000, qPrintable(QString::number(afterCancel)));
    }
    void theEnginesNamesThatTheProgressAndTheSweepReadAreStillWhatTheyExpect()
    {
        // the run's name: "jeffdrive-test-<yyyymmddThhmmssZ>-<16 hex>/" first in every key, and the progress steps seen in the
        // order of the engine's checks. An engine change that moves either makes this fail, instead of silently turning off
        // the progress bar or the sweep.
        FakeS3 fake;
        std::vector<int> steps;
        std::set<std::string> runs;
        fake.intercept = [&runs](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            static const QRegularExpression re(QStringLiteral("jeffdrive-test-[0-9]{8}T[0-9]{6}Z-[0-9a-f]{16}/"));
            const QRegularExpressionMatch m = re.match(QString::fromStdString(r.url));
            if (m.hasMatch()) runs.insert(m.captured(0).toStdString());
            return std::nullopt;
        };
        const BucketOutcome o = runIt(fake, [&steps](int done, int) { steps.push_back(done); });
        QVERIFY(o.usable);
        QCOMPARE(runs.size(), size_t(1));   // one name for the whole run
        // every check that has a marker was told apart (1 to 12, 14, 15, 16, and 19: the clean-up), the clock (13), versioning (17), and lifecycle (18) have none, 20 is the end
        const std::vector<int> want = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 19, 20};
        QCOMPARE(steps, want);
        // and the sweep finds a run by that same name: a file the run left is removed
        FakeS3 left;
        std::atomic<bool> cancelled{false};
        left.intercept = [&cancelled](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.url.find("/suffix") != std::string::npos) cancelled = true;
            return std::nullopt;
        };
        const BucketOutcome c = runIt(left, {}, &cancelled);
        QVERIFY(c.cancelled);
        leavesNothing(left);
    }

    // ---- off the window's thread
    void itRunsOffTheWindowsThreadAndReportsOnIt()
    {
        FakeS3 fake;
        BucketCheck check(hooksFor(fake));
        qRegisterMetaType<jd::BucketOutcome>();
        QSignalSpy finished(&check, &BucketCheck::finished);
        QSignalSpy progress(&check, &BucketCheck::progress);
        QThread *worker = nullptr;
        fake.intercept = [&worker](const jd::HttpRequest &) -> std::optional<jd::HttpResult> {
            if (!worker) worker = QThread::currentThread();
            return std::nullopt;
        };
        check.start(requestFor().settings, QString(), "Cloudflare");
        QVERIFY(check.running());
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 30000);
        QVERIFY(worker);
        QVERIFY(worker != QThread::currentThread());
        const auto o = finished.at(0).at(0).value<jd::BucketOutcome>();
        QVERIFY(o.usable);
        QVERIFY(progress.count() >= 3);
        QTRY_VERIFY(!check.running());
        leavesNothing(fake);
    }
    void cancelFromAnotherThreadStopsItAndCleansUp()
    {
        FakeS3 fake;
        BucketCheck check(hooksFor(fake));
        qRegisterMetaType<jd::BucketOutcome>();
        QSignalSpy finished(&check, &BucketCheck::finished);
        fake.intercept = [&check](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.url.find("/suffix") != std::string::npos) check.cancel();   // (cancel() may be called from any thread)
            return std::nullopt;
        };
        check.start(requestFor().settings, QString(), QString());
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 30000);
        QVERIFY(finished.at(0).at(0).value<jd::BucketOutcome>().cancelled);
        leavesNothing(fake);
    }
    void deletingACheckInProgressCancelsAndCleansUp()
    {
        FakeS3 fake;
        {
            BucketCheck check(hooksFor(fake));
            std::atomic<bool> started{false};
            fake.intercept = [&started](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
                if (r.url.find("/fetch") != std::string::npos) started = true;
                return std::nullopt;
            };
            check.start(requestFor().settings, QString(), QString());
            QTRY_VERIFY_WITH_TIMEOUT(started.load(), 30000);
        }   // the destructor stops it and waits for the clean-up
        leavesNothing(fake);
    }
    void theCheckWorksInsideAKeyPrefixAndLeavesTheRestOfTheBucketAlone()
    {
        FakeS3 fake;
        fake.putObject("keep/me", jdtest::toBytes("mine"));
        BucketRequest r = requestFor();
        r.prefix = "keep/";
        std::atomic<bool> never{false};
        const BucketOutcome o = BucketCheck::run(r, hooksFor(fake), {}, never);
        QVERIFY(o.usable);
        QCOMPARE(fake.objectCount(), size_t(1));
        QVERIFY(fake.hasObject("keep/me"));
        QVERIFY(fake.uploadCount() == 0);
    }
};

JD_TEST(BucketCheckTests);

// The same checks against a real server on this computer (Garage or MinIO in docker): tools/bucket-test.sh <garage|minio> --app-test
// starts one and sets JD_S3_ENDPOINT, JD_S3_REGION, JD_S3_BUCKET, JD_S3_ACCESS_KEY, and JD_S3_SECRET_KEY. Without them these are skipped.
class BucketCheckLiveTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void init()
    {
        if (qEnvironmentVariableIsEmpty("JD_S3_ENDPOINT")) QSKIP("no local server (run tools/bucket-test.sh garage --app-test)");
    }
    void aRealServerPassesAndIsLeftEmpty()
    {
        const jd::BucketOutcome o = runLive(access(), secret(), bucket());
        QVERIFY2(o.usable, qPrintable(o.reportLines.join("\n")));
        QVERIFY(!o.leftBehind);
        for (const auto &r : o.groups) QVERIFY2(r.kind == Kind::Ok || r.kind == Kind::Note, qPrintable(r.text));
        // (a server that does not do "write only if new" has the note; one that does has none)
        QCOMPARE(o.conditionalWritesHonored, o.groups.size() == 3);
        QVERIFY(bucketHolds().isEmpty());
    }
    void aWrongSecretIsToldAsAProblemWithTheKeys()
    {
        const jd::BucketOutcome o = runLive(access(), "not-the-secret-key-0123456789abcdef", bucket());
        QVERIFY(!o.usable);
        // (Garage answers a wrong secret as "not allowed", MinIO as a bad signature: each has its sentence)
        QVERIFY2(o.groups[0].text == "Your storage service turned down JeffDrive's access keys." ||
                     o.groups[0].text == "These keys are not allowed to list the files in this bucket.",
                 qPrintable(o.groups[0].text));
        QVERIFY(o.whatToDo.contains("key"));
        QVERIFY(bucketHolds().isEmpty());
    }
    void aBucketThatIsNotThereIsToldSo()
    {
        const jd::BucketOutcome o = runLive(access(), secret(), "no-such-bucket-here");
        QVERIFY(!o.usable);
        QVERIFY2(o.groups[0].kind == Kind::Problem, qPrintable(o.groups[0].text));
        QVERIFY(!o.whatToDo.isEmpty());
    }
    void aServerThatIsNotThereIsToldSo()
    {
        BucketRequest r = request(access(), secret(), bucket());
        r.settings.endpoint = "http://127.0.0.1:1";   // (nothing listens on port 1)
        std::atomic<bool> never{false};
        const jd::BucketOutcome o = BucketCheck::run(r, jd::BucketHooks(), {}, never);
        QVERIFY(!o.usable);
        QCOMPARE(o.groups[0].text, QString("JeffDrive could not reach the service."));
    }
    void cancelledPartWayItLeavesTheBucketAndItsUploadsClean()
    {
        for (int stopAt : {3, 8, 9, 12}) {
            std::atomic<bool> cancelled{false};
            const jd::BucketOutcome o = BucketCheck::run(request(access(), secret(), bucket()), jd::BucketHooks(),
                                                         [&](int done, int) { if (done >= stopAt) cancelled = true; }, cancelled);
            QVERIFY2(o.cancelled, qPrintable(QString::number(stopAt)));
            QVERIFY2(bucketHolds().isEmpty(), qPrintable(QString("stop at %1: %2").arg(stopAt).arg(bucketHolds())));
        }
    }

private:
    static QString access() { return qEnvironmentVariable("JD_S3_ACCESS_KEY"); }
    static QString secret() { return qEnvironmentVariable("JD_S3_SECRET_KEY"); }
    static QString bucket() { return qEnvironmentVariable("JD_S3_BUCKET"); }
    static BucketRequest request(const QString &key, const QString &secretKey, const QString &bucketName)
    {
        BucketRequest r;
        r.settings.endpoint = qEnvironmentVariable("JD_S3_ENDPOINT");
        r.settings.region = qEnvironmentVariable("JD_S3_REGION");
        r.settings.bucket = bucketName;
        r.settings.pathStyle = true;
        r.settings.accessKey = key;
        r.settings.secretKey = secretKey;
        return r;
    }
    static jd::BucketOutcome runLive(const QString &key, const QString &secretKey, const QString &bucketName)
    {
        std::atomic<bool> never{false};
        return BucketCheck::run(request(key, secretKey, bucketName), jd::BucketHooks(), {}, never);
    }
    // every object and every unfinished upload the bucket holds, as one string ("" for none)
    static QString bucketHolds()
    {
        jd::S3Settings s;
        s.endpoint = qEnvironmentVariable("JD_S3_ENDPOINT").toStdString();
        s.region = qEnvironmentVariable("JD_S3_REGION").toStdString();
        s.bucket = bucket().toStdString();
        s.accessKeyId = jd::SecretText(access().toStdString());
        s.secretKey = jd::SecretText(secret().toStdString());
        auto opened = jd::S3Store::open(std::move(s), jd::makeCurlClient());
        if (!opened.ok()) return "cannot open: " + QString::fromStdString(opened.status.message);
        QStringList out;
        auto keys = opened.value->list("", "", 1000);
        if (!keys.ok()) return "cannot list";
        for (const auto &k : keys.value) out << QString::fromStdString(k);
        auto open = opened.value->listUnfinished("", 1000);
        if (open.ok())
            for (const auto &u : open.value) out << "upload " + QString::fromStdString(u.key);
        return out.join(",");
    }
};

JD_TEST(BucketCheckLiveTests);
#include "bucketcheck_test.moc"
