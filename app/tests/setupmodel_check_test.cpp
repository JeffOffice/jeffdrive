// The setup model with the real "Test This Bucket" and the real S3 store, over a pretend S3 service (no network).
#include "testmain.h"

#include <chrono>

#include "bucketcheck.h"
#include "bucketcheck_hooks.h"
#include "fakehttp.h"
#include "s3store.h"
#include "setupmodel.h"

#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>

using jdtest::FakeS3;
using Step = jd::SetupStep;

namespace {

const QString kAccount = "0123456789abcdef0123456789abcdef";

jd::BucketHooks hooksFor(FakeS3 &fake)
{
    jd::BucketHooks h;
    h.makeHttp = [&fake] { return fake.ref(); };
    h.s3.sleep = [](int) {};
    h.s3.now = [] { return int64_t(1369353600); };
    return h;
}

struct Over {
    QTemporaryDir dir;
    std::unique_ptr<QSettings> settings;
    std::shared_ptr<jd::MemorySecretStore> secrets = std::make_shared<jd::MemorySecretStore>();
    FakeS3 fake;

    Over()
    {
        QDir().mkpath(dir.filePath("home"));
        settings = std::make_unique<QSettings>(dir.filePath("settings.ini"), QSettings::IniFormat);
    }
    std::unique_ptr<jd::SetupModel> make()
    {
        jd::SetupModel::Services s;
        s.secrets = secrets;
        s.settings = settings.get();
        s.stateFolder = dir.filePath("state");
        s.homeFolder = dir.filePath("home");
        s.hostName = "Desktop";
        s.passphraseParams = jd::PassphraseParams{1, 8192};
        s.check = [this](const jd::BucketRequest &r, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            return jd::BucketCheck::run(r, hooksFor(fake), progress, cancelled);
        };
        s.makeStore = [this](const jd::DriveConfig &c, QString *) -> std::unique_ptr<jd::ObjectStore> {
            jd::S3Settings st;
            st.endpoint = c.endpoint.toStdString();
            st.region = c.region.toStdString();
            st.bucket = c.bucket.toStdString();
            st.keyPrefix = c.prefix.toStdString();
            st.pathStyle = c.pathStyle;
            st.accessKeyId = jd::SecretText(c.accessKey.toStdString());
            st.secretKey = jd::SecretText(c.secretKey.toStdString());
            jd::S3Options o;
            o.sleep = [](int) {};
            auto opened = jd::S3Store::open(std::move(st), fake.ref(), o);
            return opened.ok() ? std::move(opened.value) : nullptr;
        };
        return std::make_unique<jd::SetupModel>(std::move(s));
    }
    static jd::StorageInput input()
    {
        jd::StorageInput in;
        in.accountId = kAccount;
        in.bucket = "bkt";
        in.accessKey = "89abcdef89abcdef89abcdef89abcdef";
        in.secretKey = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
        return in;
    }
};

} // namespace

class SetupModelCheckTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void aNewDriveWithNoEncryptionThroughTheRealTestAndStore()
    {
        Over o;
        // a service answers with a Date header (the drive's first policy is stamped with it, and the setup fails when it is missing)
        o.fake.setDateHeader(FakeS3::httpDate(int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()))));
        auto m = o.make();
        m->setIntent(jd::SetupIntent::NewDrive);
        QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), 30000);
        m->next();
        m->setService(jd::Service::CloudflareR2);
        m->setInput(Over::input());
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(m->testDone() && m->canContinue(), 30000);
        QVERIFY(m->testOutcome().usable);
        QCOMPARE(m->testRows().last().text, QString("The bucket is empty and ready"));
        QVERIFY2(o.fake.objectCount() == 0, "the test left something in the bucket");
        QVERIFY(o.fake.uploadCount() == 0);
        m->next();
        m->setEncryptionOn(false);
        m->next();
        QCOMPARE(m->step(), Step::Folder);
        m->setFolder(o.dir.filePath("home/JeffDrive"));
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(m->step() == Step::Done || !m->problem().isEmpty(), 30000);
        QVERIFY2(m->step() == Step::Done, qPrintable(m->problem()));
        QCOMPARE(o.fake.objectCount(), size_t(2));   // the key object and the first policy
        QVERIFY(o.fake.objectKeys().front().rfind("keys/", 0) == 0);
        QVERIFY(o.fake.uploadCount() == 0);
    }
    void aBucketThatIsNotUsableStopsAtTheTestWithTheDesignsSentenceAndStaysEmpty()
    {
        Over o;
        o.fake.setIntercept([](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
            if (r.method == "PUT" || r.method == "DELETE") return jdtest::reply(403, jdtest::errorXml("AccessDenied"));
            return std::nullopt;
        });
        auto m = o.make();
        m->setIntent(jd::SetupIntent::NewDrive);
        QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), 30000);
        m->next();
        m->setService(jd::Service::CloudflareR2);
        m->setInput(Over::input());
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(m->testDone(), 30000);
        QVERIFY(!m->canContinue());
        QVERIFY(m->problem().isEmpty());   // the failed row says it
        QStringList said;
        for (const jd::BucketRow &row : m->testRows())
            if (row.kind == jd::BucketRow::Kind::Problem) said << row.text + " " + row.whatToDo;
        QVERIFY2(said.join(" ").contains("These keys can look at the bucket, but not change it."), qPrintable(said.join("|")));
        QVERIFY(o.fake.objectCount() == 0);
        m->cancel();
    }
    void cancelWhileTheRealTestRunsLeavesTheBucketEmpty()
    {
        for (const char *stopAt : {"/store", "/list", "/suffix", "/big", "/cond"}) {
            Over o;
            std::atomic<bool> seen{false};
            const std::string marker = stopAt;
            o.fake.setIntercept([&](const jd::HttpRequest &r) -> std::optional<jd::HttpResult> {
                if (r.url.find(marker) != std::string::npos) seen = true;
                return std::nullopt;
            });
            auto m = o.make();
            m->setIntent(jd::SetupIntent::NewDrive);
            QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), 30000);
            m->next();
            m->setService(jd::Service::CloudflareR2);
            m->setInput(Over::input());
            m->next();
            QTRY_VERIFY_WITH_TIMEOUT(seen.load() || m->testDone(), 30000);
            m->cancel();
            m.reset();   // waits for the clean-up
            QVERIFY2(o.fake.objectCount() == 0, stopAt);
            QVERIFY2(o.fake.uploadCount() == 0, stopAt);
            QVERIFY(o.settings->allKeys().isEmpty());
            QVERIFY(o.secrets->names().isEmpty());
        }
    }
};

JD_TEST(SetupModelCheckTests);
#include "setupmodel_check_test.moc"
