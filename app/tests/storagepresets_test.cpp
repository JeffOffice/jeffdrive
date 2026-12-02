#include "testmain.h"

#include "storagepresets.h"

#include <QTest>

using jd::FieldId;
using jd::Service;

namespace {

const QString kId32 = "0123456789abcdef0123456789abcdef";
const QString kSecret64 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
const QString kAwsId = "AKIAIOSFODNN7EXAMPLE";
const QString kAwsSecret = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
const QString kB2Id = "0045e1f4a5b6c7d000000000a";
const QString kB2Key = "K004AbCdEfGhIjKlMnOpQrStUvWxYz1";

jd::StorageInput input(const QString &account, const QString &region, const QString &address, const QString &bucket,
                       const QString &key, const QString &secret)
{
    jd::StorageInput in;
    in.accountId = account;
    in.region = region;
    in.address = address;
    in.bucket = bucket;
    in.accessKey = key;
    in.secretKey = secret;
    return in;
}

bool hasProblem(const jd::StorageCheck &c, FieldId f)
{
    for (const auto &p : c.problems)
        if (p.field == f && !p.message.isEmpty()) return true;
    return false;
}

QString messageFor(const jd::StorageCheck &c, FieldId f)
{
    for (const auto &p : c.problems)
        if (p.field == f) return p.message;
    return {};
}

QList<FieldId> fieldIds(Service s)
{
    QList<FieldId> out;
    for (const auto &f : jd::preset(s).fields) out << f.id;
    return out;
}

} // namespace

class StoragePresetTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theSevenServicesAreNamedAsTheDesignNamesThem()
    {
        const auto all = jd::presets();
        QStringList names;
        for (const auto &p : all) names << p.name;
        QCOMPARE(names, (QStringList{"Cloudflare R2", "Amazon S3", "Backblaze B2", "Wasabi", "MinIO (your own server)",
                                     "Garage (your own server)", "Another S3 service"}));
        QCOMPARE(all.size(), 7);
    }
    void eachServiceShowsOnlyTheBoxesItNeeds()
    {
        using F = FieldId;
        QCOMPARE(fieldIds(Service::CloudflareR2), (QList<F>{F::AccountId, F::Bucket, F::AccessKey, F::SecretKey}));
        QCOMPARE(fieldIds(Service::AmazonS3), (QList<F>{F::Region, F::Bucket, F::AccessKey, F::SecretKey}));
        QCOMPARE(fieldIds(Service::BackblazeB2), (QList<F>{F::Region, F::Bucket, F::AccessKey, F::SecretKey}));
        QCOMPARE(fieldIds(Service::Wasabi), (QList<F>{F::Region, F::Bucket, F::AccessKey, F::SecretKey}));
        QCOMPARE(fieldIds(Service::MinIO), (QList<F>{F::Address, F::Region, F::Bucket, F::AccessKey, F::SecretKey}));
        QCOMPARE(fieldIds(Service::Garage), (QList<F>{F::Address, F::Region, F::Bucket, F::AccessKey, F::SecretKey}));
        QCOMPARE(fieldIds(Service::Other), (QList<F>{F::Address, F::Region, F::Bucket, F::AccessKey, F::SecretKey}));
        // the design's own words for the Cloudflare boxes
        const auto r2 = jd::preset(Service::CloudflareR2).fields;
        QCOMPARE(r2[0].label, QString("Account ID"));
        QCOMPARE(r2[0].hint, QString("From your Cloudflare dashboard"));
        QCOMPARE(r2[1].label, QString("Bucket"));
        QCOMPARE(r2[2].label, QString("Access key"));
        QCOMPARE(r2[3].label, QString("Secret key"));
        // the region of an own server may be left empty
        QVERIFY(!jd::preset(Service::MinIO).fields[1].required);
        QVERIFY(jd::preset(Service::AmazonS3).fields[0].required);
        QCOMPARE(jd::preset(Service::CloudflareR2).helpLine, QString("How to make a bucket and keys at Cloudflare"));
        QVERIFY(jd::preset(Service::Garage).helpLine.isEmpty());
    }
    void cloudflareFormsItsEndpointFromTheAccountId()
    {
        const auto c = jd::checkStorage(Service::CloudflareR2, input(kId32, "", "", "jeff-drive", kId32, kSecret64));
        QVERIFY(c.ok());
        QCOMPARE(c.settings.endpoint, QString("https://" + kId32 + ".r2.cloudflarestorage.com"));
        QCOMPARE(c.settings.region, QString("auto"));
        QCOMPARE(c.settings.bucket, QString("jeff-drive"));
        QVERIFY(c.settings.pathStyle);
        QCOMPARE(c.settings.accessKey, kId32);
        QCOMPARE(c.settings.secretKey, kSecret64);
        QVERIFY(!c.settings.allowInsecure);
    }
    void aPastedAddressInPlaceOfTheAccountIdIsTolerated()
    {
        for (const QString &pasted : {"https://" + kId32 + ".r2.cloudflarestorage.com", "https://" + kId32 + ".r2.cloudflarestorage.com/",
                                      " " + kId32 + ".r2.cloudflarestorage.com/ ", kId32.toUpper()}) {
            const auto c = jd::checkStorage(Service::CloudflareR2, input(pasted, "", "", "jeff-drive", kId32, kSecret64));
            QVERIFY2(c.ok(), qPrintable(pasted));
            QCOMPARE(c.settings.endpoint, QString("https://" + kId32 + ".r2.cloudflarestorage.com"));
        }
        const auto bad = jd::checkStorage(Service::CloudflareR2, input("not-an-id", "", "", "jeff-drive", kId32, kSecret64));
        QVERIFY(!bad.ok());
        QCOMPARE(messageFor(bad, FieldId::AccountId), QString("The account ID is 32 letters and numbers. Copy it from your Cloudflare dashboard."));
    }
    void amazonFormsItsEndpointFromTheRegion()
    {
        auto c = jd::checkStorage(Service::AmazonS3, input("", "us-east-1", "", "my-bucket", kAwsId, kAwsSecret));
        QVERIFY(c.ok());
        QCOMPARE(c.settings.endpoint, QString("https://s3.us-east-1.amazonaws.com"));
        QCOMPARE(c.settings.region, QString("us-east-1"));
        QVERIFY(!c.settings.pathStyle);   // the bucket-name form is the current one
        // a bucket name with dots fails the certificate check in that form
        c = jd::checkStorage(Service::AmazonS3, input("", "eu-west-1", "", "my.dotted.bucket", kAwsId, kAwsSecret));
        QVERIFY(c.ok());
        QVERIFY(c.settings.pathStyle);
        c = jd::checkStorage(Service::AmazonS3, input("", "cn-north-1", "", "my-bucket", kAwsId, kAwsSecret));
        QCOMPARE(c.settings.endpoint, QString("https://s3.cn-north-1.amazonaws.com.cn"));
    }
    void backblazeAndWasabiTakeTheirRegionFromTheEndpointForm()
    {
        auto b2 = jd::checkStorage(Service::BackblazeB2, input("", "us-west-004", "", "my-bucket", kB2Id, kB2Key));
        QVERIFY(b2.ok());
        QCOMPARE(b2.settings.endpoint, QString("https://s3.us-west-004.backblazeb2.com"));
        QCOMPARE(b2.settings.region, QString("us-west-004"));
        QVERIFY(b2.settings.pathStyle);
        // the whole address pasted into the region box
        for (const QString &pasted : {"s3.us-west-004.backblazeb2.com", "https://s3.us-west-004.backblazeb2.com/", " US-WEST-004 "}) {
            b2 = jd::checkStorage(Service::BackblazeB2, input("", pasted, "", "my-bucket", kB2Id, kB2Key));
            QVERIFY2(b2.ok(), qPrintable(pasted));
            QCOMPARE(b2.settings.region, QString("us-west-004"));
        }
        const auto w = jd::checkStorage(Service::Wasabi, input("", "eu-central-1", "", "my-bucket", kAwsId, kAwsSecret));
        QVERIFY(w.ok());
        QCOMPARE(w.settings.endpoint, QString("https://s3.eu-central-1.wasabisys.com"));
        QCOMPARE(w.settings.region, QString("eu-central-1"));
        QVERIFY(w.settings.pathStyle);
    }
    void anOwnServerTakesItsAddressWithOrWithoutTheDecoration()
    {
        for (Service s : {Service::MinIO, Service::Garage, Service::Other}) {
            for (const QString &typed : {"https://minio.example.com", "https://minio.example.com/", "minio.example.com", " https://minio.example.com// \n",
                                         "HTTPS://Minio.Example.com/"}) {
                const auto c = jd::checkStorage(s, input("", "", typed, "my-bucket", "key", "secret"));
                QVERIFY2(c.ok(), qPrintable(typed));
                QCOMPARE(c.settings.endpoint, QString("https://minio.example.com"));
                QVERIFY(c.settings.pathStyle);
            }
            const auto port = jd::checkStorage(s, input("", "", "minio.example.com:9000/", "my-bucket", "key", "secret"));
            QCOMPARE(port.settings.endpoint, QString("https://minio.example.com:9000"));
        }
        // the region of an own server has a default
        QCOMPARE(jd::checkStorage(Service::MinIO, input("", "", "m.example.com", "my-bucket", "k", "s")).settings.region, QString("us-east-1"));
        QCOMPARE(jd::checkStorage(Service::Garage, input("", "", "m.example.com", "my-bucket", "k", "s")).settings.region, QString("garage"));
        QCOMPARE(jd::checkStorage(Service::Other, input("", "", "m.example.com", "my-bucket", "k", "s")).settings.region, QString("us-east-1"));
        QCOMPARE(jd::checkStorage(Service::Other, input("", "eu-1", "m.example.com", "my-bucket", "k", "s")).settings.region, QString("eu-1"));
    }
    void plainHttpIsForThisComputerOnly()
    {
        // no scheme on this computer's own address is plain http: nothing else would answer
        for (const QString &typed : {"127.0.0.1:29190", "http://127.0.0.1:29190/", "localhost:9000", "http://[::1]:9000"}) {
            const auto c = jd::checkStorage(Service::Garage, input("", "", typed, "bkt", "k", "s"));
            QVERIFY2(c.ok(), qPrintable(typed));
            QVERIFY(c.settings.endpoint.startsWith("http://"));
            QVERIFY(!c.settings.endpoint.endsWith("/"));
        }
        const auto far = jd::checkStorage(Service::MinIO, input("", "", "http://nas.example.com:9000", "bkt", "k", "s"));
        QVERIFY(!far.ok());
        QCOMPARE(messageFor(far, FieldId::Address),
                 QString("JeffDrive connects to other computers only over a secure connection. Start the address with https://."));
    }
    void anAddressThatOnlyLooksLikeLoopbackIsNotLocal()
    {
        // plain http is for this computer only: a number over 255 is no address of it
        for (const QString &typed : {"http://127.999.1.1:9000", "http://127.0.0.256:9000", "http://127.1.2.300", "http://127.256.0.1:9000"})
            QVERIFY2(!jd::checkStorage(Service::MinIO, input("", "", typed, "bkt", "k", "s")).ok(), qPrintable(typed));
        // with no scheme, a far address gets https, and a real loopback one gets http
        QVERIFY(jd::checkStorage(Service::MinIO, input("", "", "127.999.1.1:9000", "bkt", "k", "s")).settings.endpoint.startsWith("https://"));
        QVERIFY(jd::checkStorage(Service::Garage, input("", "", "127.255.0.1:9000", "bkt", "k", "s")).settings.endpoint.startsWith("http://"));
    }
    void aBadAddressSaysWhatIsWrongWithIt()
    {
        auto c = jd::checkStorage(Service::MinIO, input("", "", "https://minio.example.com/my-bucket", "bkt", "k", "s"));
        QCOMPARE(messageFor(c, FieldId::Address), QString("Enter only the server's address, with nothing after it."));
        c = jd::checkStorage(Service::MinIO, input("", "", "not an address", "bkt", "k", "s"));
        QCOMPARE(messageFor(c, FieldId::Address), QString("That does not look like a server address."));
        c = jd::checkStorage(Service::MinIO, input("", "", "ftp://x.example.com", "bkt", "k", "s"));
        QVERIFY(hasProblem(c, FieldId::Address));
        c = jd::checkStorage(Service::MinIO, input("", "", "", "bkt", "k", "s"));
        QCOMPARE(messageFor(c, FieldId::Address), QString("Enter the address of your server."));
    }
    void emptyBoxesAreEachNamedAndNothingElseIs()
    {
        struct Case { Service s; QList<FieldId> required; };
        using F = FieldId;
        const Case cases[] = {{Service::CloudflareR2, {F::AccountId, F::Bucket, F::AccessKey, F::SecretKey}},
                              {Service::AmazonS3, {F::Region, F::Bucket, F::AccessKey, F::SecretKey}},
                              {Service::BackblazeB2, {F::Region, F::Bucket, F::AccessKey, F::SecretKey}},
                              {Service::Wasabi, {F::Region, F::Bucket, F::AccessKey, F::SecretKey}},
                              {Service::MinIO, {F::Address, F::Bucket, F::AccessKey, F::SecretKey}},
                              {Service::Garage, {F::Address, F::Bucket, F::AccessKey, F::SecretKey}},
                              {Service::Other, {F::Address, F::Bucket, F::AccessKey, F::SecretKey}}};
        for (const Case &c : cases) {
            const auto r = jd::checkStorage(c.s, jd::StorageInput());
            QList<FieldId> got;
            for (const auto &p : r.problems) {
                QVERIFY(!p.message.isEmpty());
                got << p.field;
            }
            QCOMPARE(got, c.required);
        }
        const auto r = jd::checkStorage(Service::AmazonS3, jd::StorageInput());
        QCOMPARE(messageFor(r, FieldId::Region), QString("Enter the region."));
        QCOMPARE(messageFor(r, FieldId::Bucket), QString("Enter the bucket name."));
        QCOMPARE(messageFor(r, FieldId::AccessKey), QString("Enter the access key."));
        QCOMPARE(messageFor(r, FieldId::SecretKey), QString("Enter the secret key."));
        QCOMPARE(messageFor(jd::checkStorage(Service::CloudflareR2, jd::StorageInput()), FieldId::AccountId), QString("Enter the account ID."));
    }
    void spacesAroundWhatWasPastedAreDropped()
    {
        const auto c = jd::checkStorage(Service::AmazonS3, input("", " us-east-1\n", "", "  my-bucket ", " " + kAwsId + "\t", kAwsSecret + " \n"));
        QVERIFY(c.ok());
        QCOMPARE(c.settings.region, QString("us-east-1"));
        QCOMPARE(c.settings.bucket, QString("my-bucket"));
        QCOMPARE(c.settings.accessKey, kAwsId);
        QCOMPARE(c.settings.secretKey, kAwsSecret);
    }
    void regionAndBucketRulesCatchTypingMistakes()
    {
        auto c = jd::checkStorage(Service::AmazonS3, input("", "US East", "", "my-bucket", kAwsId, kAwsSecret));
        QCOMPARE(messageFor(c, FieldId::Region), QString("A region is lowercase letters, numbers, and dashes, like us-east-1."));
        for (const QString &bad : QStringList{"ab", "My-Bucket", "my bucket", "my/bucket", "-bucket", "bucket-", QString(64, QLatin1Char('a')), "s3://my-bucket"}) {
            c = jd::checkStorage(Service::Wasabi, input("", "us-east-1", "", bad, kAwsId, kAwsSecret));
            QCOMPARE(messageFor(c, FieldId::Bucket),
                     QString("A bucket name is 3 to 63 lowercase letters, numbers, and dashes. Copy it exactly as the service shows it."));
        }
    }
    void keysThatLookSwappedAreCaughtWhereTheKeyShapeIsKnown()
    {
        const QString swapped = "The access key and the secret key look swapped. The shorter code is the access key.";
        auto c = jd::checkStorage(Service::CloudflareR2, input(kId32, "", "", "bkt", kSecret64, kId32));
        QCOMPARE(messageFor(c, FieldId::AccessKey), swapped);
        c = jd::checkStorage(Service::AmazonS3, input("", "us-east-1", "", "bkt", kAwsSecret, kAwsId));
        QCOMPARE(messageFor(c, FieldId::AccessKey), swapped);
        c = jd::checkStorage(Service::Wasabi, input("", "us-east-1", "", "bkt", kAwsSecret, kAwsId));
        QCOMPARE(messageFor(c, FieldId::AccessKey), swapped);
        c = jd::checkStorage(Service::BackblazeB2, input("", "us-west-004", "", "bkt", kB2Key, kB2Id));
        QCOMPARE(messageFor(c, FieldId::AccessKey), swapped);
        // the right way round is fine, and an own server's keys have no known shape, so they are never judged
        QVERIFY(jd::checkStorage(Service::BackblazeB2, input("", "us-west-004", "", "bkt", kB2Id, kB2Key)).ok());
        QVERIFY(jd::checkStorage(Service::MinIO, input("", "", "m.example.com", "bkt", kAwsSecret, kAwsId)).ok());
        QVERIFY(jd::checkStorage(Service::Other, input("", "", "m.example.com", "bkt", "short", "a-much-longer-secret-key-value")).ok());
    }
    void aMessageNeverCarriesTheKeysItWasGiven()
    {
        const auto c = jd::checkStorage(Service::CloudflareR2, input("bad", "", "", "B", kSecret64, kId32));
        QVERIFY(!c.ok());
        for (const auto &p : c.problems) {
            QVERIFY(!p.message.contains(kSecret64));
            QVERIFY(!p.message.contains(kId32));
        }
    }
    void eachServiceNamesItsOwnWarningWhereOneIsNeeded()
    {
        QVERIFY(jd::preset(Service::BackblazeB2).advice.contains("Keep only the last version"));
        QVERIFY(jd::preset(Service::Wasabi).advice.contains("90 days"));
        QVERIFY(jd::preset(Service::CloudflareR2).advice.isEmpty());
    }
    void anAddressIsNamedByItsServiceOrItsHost()
    {
        QCOMPARE(jd::serviceNameForEndpoint("https://" + kId32 + ".r2.cloudflarestorage.com"), jd::preset(Service::CloudflareR2).name);
        QCOMPARE(jd::serviceNameForEndpoint("https://" + kId32 + ".eu.r2.cloudflarestorage.com"), jd::preset(Service::CloudflareR2).name);
        QCOMPARE(jd::serviceNameForEndpoint("https://s3.us-east-1.amazonaws.com"), jd::preset(Service::AmazonS3).name);
        QCOMPARE(jd::serviceNameForEndpoint("https://s3.cn-north-1.amazonaws.com.cn"), jd::preset(Service::AmazonS3).name);
        QCOMPARE(jd::serviceNameForEndpoint("https://s3.us-west-004.backblazeb2.com"), jd::preset(Service::BackblazeB2).name);
        QCOMPARE(jd::serviceNameForEndpoint("https://s3.eu-central-1.wasabisys.com"), jd::preset(Service::Wasabi).name);
        QCOMPARE(jd::serviceNameForEndpoint("https://s3.garage.example:3900"), QString("s3.garage.example"));
        QCOMPARE(jd::serviceNameForEndpoint("http://127.0.0.1:9000"), QString("127.0.0.1"));
        QCOMPARE(jd::serviceNameForEndpoint("file:///tmp/bucket"), QString("file:///tmp/bucket"));   // (no host: the whole address)
        QCOMPARE(jd::serviceNameForEndpoint("https://notamazonaws.com.evil.example"), QString("notamazonaws.com.evil.example"));
    }
};

JD_TEST(StoragePresetTests);
#include "storagepresets_test.moc"
