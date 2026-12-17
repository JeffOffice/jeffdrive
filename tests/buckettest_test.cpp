// "Test This Bucket" with no network: an honest in-memory S3 where every check passes, then the same service made
// to fail in each named way, and the setup mistakes people make, each of which must come out as its own sentence.
#include <algorithm>
#include <set>
#include "buckettest.h"
#include "check.h"
#include "fakehttp.h"

using namespace jd;
using namespace jdtest;

namespace {

const char *kBtKeyId = "AKIABUCKETTESTKEYID";
const char *kBtSecret = "bucket-test-secret-must-never-show-0123456789";

const char *kAllIds[] = {"connect", "store", "fetch", "part", "list", "delete", "suffix_range", "record_write", "parts_upload", "link", "read_after_write",
                         "list_after_write", "conditional_put", "clock", "missing_key", "last_modified", "copy_object", "versioning", "lifecycle", "cleanup"};

BucketTestOptions optionsFor(FakeS3 &fake, const std::string &keyPrefix = "") {
    BucketTestOptions o;
    o.settings.endpoint = "https://s3.example.com";
    o.settings.region = "us-east-1";
    o.settings.bucket = "bkt";
    o.settings.keyPrefix = keyPrefix;
    o.settings.accessKeyId = SecretText(kBtKeyId);
    o.settings.secretKey = SecretText(kBtSecret);
    o.s3.sleep = [](int) {};
    o.s3.now = [] { return int64_t(1369353600); };
    o.makeHttp = [&fake] { return fake.ref(); };
    return o;
}

std::string pathOf(const HttpRequest &r) { return r.url.substr(0, r.url.find('?')); }
bool endsWith(const std::string &s, const std::string &t) { return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0; }
bool has(const HttpRequest &r, const std::string &part) { return r.url.find(part) != std::string::npos; }

const CheckResult &get(const BucketReport &r, const std::string &id) {
    static const CheckResult none;
    const CheckResult *c = r.find(id);
    if (!c) { ::jdtest::fail(__FILE__, __LINE__, "no check " + id); return none; }
    return *c;
}

std::string allText(const BucketReport &r) {
    std::string t = r.summary;
    for (const auto &c : r.checks) t += "\n" + c.id + "\n" + c.sentence;
    for (const auto &l : reportLines(r)) t += "\n" + l;
    return t;
}

// no key, no secret, no link, no address in anything a user is shown
void noLeaks(const BucketReport &r) {
    const std::string t = allText(r);
    for (const char *bad : {kBtKeyId, kBtSecret, "X-Amz", "Signature", "https://", "http://", "s3.example.com"})
        if (t.find(bad) != std::string::npos) ::jdtest::fail(__FILE__, __LINE__, std::string("the report holds ") + bad);
}

void leftovers(FakeS3 &fake) {
    CHECK(fake.objects.empty());
    CHECK(fake.uploads.empty());
}

size_t countState(const BucketReport &r, CheckState s) {
    return size_t(std::count_if(r.checks.begin(), r.checks.end(), [&](const CheckResult &c) { return c.state == s; }));
}

// The setup mistakes: the whole run stops at "connect" with one sentence of its own.
BucketReport setupProblem(FakeS3 &fake, std::function<void(FakeS3 &, BucketTestOptions &)> arrange, std::string &sentence,
                          CheckState expected = CheckState::Failed) {
    BucketTestOptions o = optionsFor(fake);
    arrange(fake, o);
    BucketReport r = testBucket(std::move(o));
    CHECK(!r.usable);
    CHECK(get(r, "connect").state == expected);
    CHECK(get(r, "connect").required);
    for (const auto &c : r.checks)
        if (c.id != "connect") CHECK(c.state == CheckState::Skipped);
    CHECK_EQ(r.checks.size(), size_t(sizeof kAllIds / sizeof kAllIds[0]));
    sentence = get(r, "connect").sentence;
    CHECK(!sentence.empty());
    noLeaks(r);
    leftovers(fake);
    return r;
}

}  // namespace

TEST(bucketTestEverythingWorks) {
    FakeS3 fake;
    fake.dateHeader = "Fri, 24 May 2013 00:00:03 GMT";
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(r.usable);
    CHECK_EQ(r.checks.size(), size_t(sizeof kAllIds / sizeof kAllIds[0]));
    for (size_t i = 0; i < r.checks.size() && i < sizeof kAllIds / sizeof kAllIds[0]; ++i) {
        CHECK_EQ(r.checks[i].id, std::string(kAllIds[i]));
        if (r.checks[i].state != CheckState::Passed) ::jdtest::fail(__FILE__, __LINE__, r.checks[i].id + " did not pass: " + r.checks[i].sentence);
        CHECK(!r.checks[i].sentence.empty());
        CHECK(r.checks[i].ms >= 0);
    }
    for (const char *id : {"connect", "store", "fetch", "part", "list", "delete", "suffix_range", "record_write"}) CHECK(get(r, id).required);
    for (const char *id : {"parts_upload", "link", "read_after_write", "list_after_write", "conditional_put", "clock", "missing_key", "last_modified", "copy_object", "versioning", "lifecycle", "cleanup"})
        CHECK(!get(r, id).required);
    CHECK(r.canShareLinks && r.canUploadInParts && r.honorsConditionalPut);
    CHECK_EQ(r.missingKeyAnswer, std::string("404"));
    CHECK(r.clockKnown);
    CHECK_EQ(r.clockOffsetSeconds, int64_t(3));
    CHECK(!r.summary.empty());
    CHECK(r.totalMs >= 0);
    CHECK(fake.problems.empty());
    leftovers(fake);
    noLeaks(r);
    // the lines: the summary, then one per check
    CHECK_EQ(reportLines(r).size(), r.checks.size() + 1);
    // the 10 MiB object went up as two parts
    CHECK_EQ(std::count(fake.partsReceived.begin(), fake.partsReceived.end(), 1), 1);
    CHECK_EQ(fake.partsReceived.size(), size_t(2));
}

TEST(bucketTestWorksInsideAKeyPrefixAndWithBucketNameAddressing) {
    FakeS3 fake;
    fake.pathStyle = false;
    fake.dateHeader = "Fri, 24 May 2013 00:00:00 GMT";
    BucketTestOptions o = optionsFor(fake, "my/area");
    o.settings.pathStyle = false;
    BucketReport r = testBucket(std::move(o));
    CHECK(r.usable);
    CHECK_EQ(countState(r, CheckState::Passed), r.checks.size());
    CHECK(fake.problems.empty());
    leftovers(fake);
}

TEST(bucketTestOptionalFeaturesSwitchOff) {
    {   // no uploads in parts
        FakeS3 fake;
        fake.multipart = false;
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "parts_upload").state == CheckState::Failed);
        CHECK(!r.canUploadInParts);
        CHECK(get(r, "parts_upload").sentence.find("large") != std::string::npos);
        CHECK(get(r, "parts_upload").sentence.find("Everything else will work.") != std::string::npos);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
        leftovers(fake);
        noLeaks(r);
    }
    {   // no time-limited links
        FakeS3 fake;
        fake.presign = false;
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "link").state == CheckState::Failed);
        CHECK_EQ(get(r, "link").sentence,
                 std::string("This service cannot make time-limited links, so Share Link will not be available. Everything else will work."));
        CHECK(!r.canShareLinks);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
        leftovers(fake);
    }
    {   // a link that serves other bytes than were stored
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (has(q, "X-Amz-Signature")) return okReply(200, "something else");
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(get(r, "link").state == CheckState::Failed);
        CHECK(r.usable);
        CHECK(r.summary.find("some things will not work") != std::string::npos);
    }
    {   // a conditional put that is ignored
        FakeS3 fake;
        fake.honorsIfNoneMatch = false;
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "conditional_put").state == CheckState::Note);
        CHECK(!r.honorsConditionalPut);
        CHECK_EQ(get(r, "conditional_put").sentence,
                 std::string("This service ignores \"only if absent\" writes, so JeffDrive does not rely on them. Nothing is lost and sync works."));
        CHECK(!get(r, "conditional_put").required);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(0));
        CHECK_EQ(r.summary, std::string("This bucket works with JeffDrive. One thing works differently here; the line marked [note] says what."));
        bool tagged = false;
        for (const auto &l : reportLines(r)) tagged = tagged || l.rfind("[note] conditional_put", 0) == 0;
        CHECK(tagged);
        leftovers(fake);
    }
    {   // a service that refuses the header (B2: 501): sync still works, so the bucket is usable and the test says so
        FakeS3 fake;
        fake.refusesIfNoneMatch = true;
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "record_write").state == CheckState::Passed);
        CHECK(get(r, "conditional_put").state == CheckState::Note);
        CHECK(!r.honorsConditionalPut);
        CHECK(r.conditionalPut == ConditionalPut::Refused);
        const std::string &said = get(r, "conditional_put").sentence;
        CHECK(said.find("refuses") != std::string::npos);
        CHECK(said.find("Nothing stops working") == std::string::npos);
        CHECK(said.find("Nothing is lost") != std::string::npos);
        CHECK(said.size() < 200);
        CHECK(r.summary.rfind("This bucket works with JeffDrive. One thing works differently", 0) == 0);
        CHECK_EQ(fake.conditionalRequests, 1);  // one refusal is enough, nothing is retried as an outage
        leftovers(fake);
    }
    {   // honored and ignored are told apart in the report too
        FakeS3 a, b;
        b.honorsIfNoneMatch = false;
        CHECK(testBucket(optionsFor(a)).conditionalPut == ConditionalPut::Honored);
        CHECK(testBucket(optionsFor(b)).conditionalPut == ConditionalPut::Ignored);
    }
    {   // a service that fails the write sync really uses cannot get "works with JeffDrive"
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "PUT" && pathOf(q).find("/record") != std::string::npos) return okReply(500, errorXml("InternalError"));
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(!r.usable);
        CHECK(get(r, "record_write").state == CheckState::Failed);
        CHECK(get(r, "record_write").required);
        CHECK(r.summary.find("works with JeffDrive") == std::string::npos);
        leftovers(fake);
    }
    {   // a read right after a write that shows the old bytes
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "GET" && endsWith(pathOf(q), "/raw")) return okReply(200, "old");
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "read_after_write").state == CheckState::Failed);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
    }
    {   // a list right after a write that does not show it
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "GET" && has(q, "list-type=2") && has(q, "late%2F"))
                return okReply(200, "<?xml version=\"1.0\"?><ListBucketResult><EncodingType>url</EncodingType><IsTruncated>false</IsTruncated></ListBucketResult>");
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "list_after_write").state == CheckState::Failed);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
    }
    {   // a missing key that answers 403 is reported, not failed
        FakeS3 fake;
        fake.dateHeader = "Fri, 24 May 2013 00:00:00 GMT";
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "GET" && endsWith(pathOf(q), "/missing")) return reply(403, errorXml("AccessDenied"));
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "missing_key").state == CheckState::Passed);
        CHECK_EQ(r.missingKeyAnswer, std::string("403"));
        CHECK(get(r, "missing_key").sentence.find("403") == std::string::npos);  // plain words, no codes
        CHECK(get(r, "missing_key").sentence.find("not found") != std::string::npos);
        CHECK_EQ(countState(r, CheckState::Passed), r.checks.size());
    }
    {   // a missing key that answers something else
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "GET" && endsWith(pathOf(q), "/missing")) return okReply(200, "here it is");
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(get(r, "missing_key").state == CheckState::Failed);
        CHECK(r.usable);
    }
}

TEST(bucketTestNeedsTheEndOfAFile) {
    FakeS3 fake;
    fake.suffixRange = false;
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(!r.usable);
    CHECK(get(r, "suffix_range").state == CheckState::Failed);
    CHECK(get(r, "suffix_range").required);
    CHECK_EQ(get(r, "suffix_range").sentence, std::string("This service cannot fetch the end of a file, so it cannot be used for JeffDrive."));
    CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
    leftovers(fake);
}

TEST(bucketTestLeftoversOnlyOfOldRunsAndOnlyExactNames) {
    FakeS3 fake;
    fake.dateHeader = "Fri, 24 May 2013 00:00:00 GMT";  // the service's clock
    const std::string fresh = "jeffdrive-test-20130523T230000Z-0123456789abcdef/x";  // one hour old
    const std::string old = "jeffdrive-test-20130522T230000Z-0123456789abcdef/x";    // 25 hours old
    const std::string notes = "jeffdrive-test-notes.txt";
    const std::string badHex = "jeffdrive-test-20261128T000000Z-zzzz/x";
    const std::string upperHex = "jeffdrive-test-20130101T000000Z-0123456789ABCDEF/x";
    const std::string mine = "jeffdrive-test-20130101T000000Z/x";
    for (const std::string &k : {fresh, old, notes, badHex, upperHex, mine}) fake.objects[k] = Bytes{'q'};
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(r.usable);
    CHECK(fake.objects.count(fresh) == 1);
    CHECK(fake.objects.count(old) == 0);
    for (const std::string &k : {notes, badHex, upperHex, mine}) CHECK(fake.objects.count(k) == 1);
    CHECK_EQ(fake.objects.size(), size_t(5));
    CHECK(fake.uploads.empty());
    CHECK(get(r, "cleanup").state == CheckState::Passed);
}

TEST(bucketTestRunPrefixHasTheTimestampAndRandomName) {
    FakeS3 fake;
    std::set<std::string> seen;
    fake.intercept = [&](const HttpRequest &q) -> std::optional<HttpResult> {
        if (q.method == "PUT" && endsWith(pathOf(q), "/store")) {
            std::string p = pathOf(q);
            size_t at = p.find("jeffdrive-test-");
            seen.insert(p.substr(at, p.size() - at - 6));
        }
        return std::nullopt;
    };
    BucketReport r = testBucket(optionsFor(fake));  // local clock is 2013-05-24T00:00:00Z
    CHECK(r.usable);
    CHECK_EQ(seen.size(), size_t(1));
    for (const std::string &p : seen) {
        CHECK_EQ(p.size(), std::string("jeffdrive-test-20130524T000000Z-0123456789abcdef").size());
        CHECK_EQ(p.substr(0, 31), std::string("jeffdrive-test-20130524T000000Z"));
        CHECK_EQ(p[31], '-');
    }
}

TEST(bucketTestClockDifference) {
    FakeS3 fake;
    fake.dateHeader = "Fri, 24 May 2013 00:20:00 GMT";  // twenty minutes ahead of this computer
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(r.usable);
    CHECK(get(r, "clock").state == CheckState::Failed);
    CHECK_EQ(r.clockOffsetSeconds, int64_t(1200));
    CHECK(get(r, "clock").sentence.find("20 minutes") != std::string::npos);
    CHECK(get(r, "clock").sentence.find("ahead") != std::string::npos);
    FakeS3 fake2;
    fake2.dateHeader = "Thu, 23 May 2013 23:40:00 GMT";  // twenty minutes behind
    BucketReport r2 = testBucket(optionsFor(fake2));
    CHECK(get(r2, "clock").sentence.find("behind") != std::string::npos);
    FakeS3 fake3;
    fake3.dateHeader = "not a date at all";
    BucketReport r3 = testBucket(optionsFor(fake3));
    CHECK(r3.usable);
    CHECK(get(r3, "clock").state == CheckState::Skipped);
    CHECK(!r3.clockKnown);
    noLeaks(r);
}

TEST(bucketTestRequiredChecksMakeItUnusable) {
    struct Case { const char *id; std::function<std::optional<HttpResult>(const HttpRequest &)> hook; const char *words; };
    const std::vector<Case> cases = {
        {"store", [](const HttpRequest &q) -> std::optional<HttpResult> {
             if (q.method == "PUT" && endsWith(pathOf(q), "/store")) return reply(403, errorXml("AccessDenied"));
             return std::nullopt; }, "store"},
        {"fetch", [](const HttpRequest &q) -> std::optional<HttpResult> {
             if (q.method == "GET" && endsWith(pathOf(q), "/fetch")) return okReply(200, "other bytes");
             return std::nullopt; }, "fetch"},
        {"part", [](const HttpRequest &q) -> std::optional<HttpResult> {
             std::string range;
             for (auto &h : q.headers) if (h.first == "range") range = h.second;
             if (q.method == "GET" && endsWith(pathOf(q), "/part") && !range.empty()) return okReply(200, "the whole object, range ignored");
             return std::nullopt; }, "part of a file"},
        {"list", [](const HttpRequest &q) -> std::optional<HttpResult> {
             if (q.method == "GET" && has(q, "list-type=2") && has(q, "%2Flist%2F"))
                 return okReply(200, "<?xml version=\"1.0\"?><ListBucketResult><IsTruncated>false</IsTruncated></ListBucketResult>");
             return std::nullopt; }, "list"},
        {"delete", [](const HttpRequest &q) -> std::optional<HttpResult> {
             if (q.method == "DELETE" && endsWith(pathOf(q), "/delete")) return okReply(204, "");  // says yes, keeps it
             return std::nullopt; }, "delete"},
    };
    for (const Case &c : cases) {
        FakeS3 fake;
        fake.intercept = c.hook;
        BucketReport r = testBucket(optionsFor(fake));
        if (r.usable) ::jdtest::fail(__FILE__, __LINE__, std::string(c.id) + ": the bucket was called usable");
        const CheckResult &chk = get(r, c.id);
        if (chk.state != CheckState::Failed && chk.state != CheckState::Skipped)
            ::jdtest::fail(__FILE__, __LINE__, std::string(c.id) + " did not fail");
        CHECK(chk.sentence.find(c.words) != std::string::npos);
        CHECK(chk.sentence.find("cannot be used") != std::string::npos || chk.sentence.find("Not checked") == 0);
        CHECK(r.summary.find("cannot be used") != std::string::npos);
        noLeaks(r);
    }
}

TEST(bucketTestSlowIsNotFailed) {
    {   // the parts upload times out: too slow, the upload is cleared away, the bucket stays usable
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (has(q, "partNumber=")) return netError(HttpError::Timeout);
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(r.usable);
        CHECK(get(r, "parts_upload").state == CheckState::TooSlow);
        CHECK(get(r, "parts_upload").sentence.find("too slow") != std::string::npos);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(0));
        CHECK(!r.canUploadInParts);
        leftovers(fake);
    }
    {   // a required check times out: not usable, and still not "failed"
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "GET" && endsWith(pathOf(q), "/fetch")) return netError(HttpError::Timeout);
            return std::nullopt;
        };
        BucketReport r = testBucket(optionsFor(fake));
        CHECK(!r.usable);
        CHECK(get(r, "fetch").state == CheckState::TooSlow);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(0));
        leftovers(fake);
    }
    {   // the whole test runs out of time: what is left is "too slow", never "failed"; what was written is still removed
        FakeS3 fake;
        BucketTestOptions o = optionsFor(fake);
        int64_t t = 0;
        o.steadyMs = [&t] { return t += 7000; };
        BucketReport r = testBucket(std::move(o));
        CHECK(countState(r, CheckState::Passed) >= 1);
        CHECK(countState(r, CheckState::TooSlow) >= 1);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(0));
        CHECK(!r.usable);
        leftovers(fake);
        noLeaks(r);
    }
}

TEST(bucketTestCleansUpAfterAFailureInTheMiddle) {
    FakeS3 fake;
    fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
        if (has(q, "partNumber=2")) return reply(403, errorXml("AccessDenied"));
        return std::nullopt;
    };
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(get(r, "parts_upload").state == CheckState::Failed);
    CHECK(r.usable);
    CHECK(get(r, "cleanup").state == CheckState::Passed);
    leftovers(fake);
    CHECK(fake.partsReceived.size() >= 1);
}

TEST(bucketTestRemovesAnAbortedRunsLeftoversAndOnlyThose) {
    FakeS3 fake;
    fake.dateHeader = "Fri, 24 May 2013 00:00:00 GMT";
    const std::string run = "jeffdrive-test-20130101T000000Z-0123456789abcdef/";  // long ago
    fake.objects[run + "part"] = Bytes(10, 1);
    fake.objects[run + "dir/more"] = Bytes(10, 1);
    fake.uploads["up-old"].key = run + "big";
    fake.uploads["up-old"].parts[1] = Bytes(10, 1);
    fake.objects["other/keep"] = Bytes(10, 1);
    fake.objects["jeffdrive-testing/keep"] = Bytes(10, 1);  // not under the prefix of a test
    fake.objects["jeffdrive-test-0123456789ab/part"] = Bytes(10, 1);  // the old naming: not an exact name, so never touched
    fake.uploads["up-keep"].key = "other/big";
    fake.uploads["up-fresh"].key = "jeffdrive-test-20130523T230000Z-0123456789abcdef/big";
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(r.usable);
    CHECK_EQ(fake.objects.size(), size_t(3));
    CHECK(fake.objects.count("other/keep") == 1 && fake.objects.count("jeffdrive-testing/keep") == 1);
    CHECK(fake.objects.count("jeffdrive-test-0123456789ab/part") == 1);
    CHECK_EQ(fake.uploads.size(), size_t(2));
    CHECK(fake.uploads.count("up-keep") == 1 && fake.uploads.count("up-fresh") == 1);
}

TEST(bucketTestFindsUnfinishedUploadsOnAServiceThatListsThemOnlyByWholeName) {
    FakeS3 fake;
    fake.listUploadsByWholeNameOnly = true;
    fake.dateHeader = "Fri, 24 May 2013 00:00:00 GMT";
    const std::string run = "jeffdrive-test-20130101T000000Z-0123456789abcdef/";  // long ago
    fake.objects[run + "part"] = Bytes(10, 1);
    fake.uploads["up-old"].key = run + "big";
    fake.uploads["up-keep"].key = "other/big";
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(r.usable);
    CHECK(get(r, "cleanup").state == CheckState::Passed);
    CHECK_EQ(fake.uploads.size(), size_t(1));
    CHECK(fake.uploads.count("up-keep") == 1);
    CHECK_EQ(fake.objects.size(), size_t(0));
}

TEST(bucketTestRemovesItsOwnUploadOnAServiceThatListsThemOnlyByWholeName) {
    FakeS3 fake;
    fake.listUploadsByWholeNameOnly = true;
    fake.intercept = [&fake](const HttpRequest &q) -> std::optional<HttpResult> {
        // the completing call is lost on the wire after the service has the parts: the upload stays open
        if (q.method == "POST" && has(q, "uploadId=") && !has(q, "uploads")) return netError(HttpError::Connect);
        return std::nullopt;
    };
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(fake.uploads.empty());
    noLeaks(r);
}

TEST(bucketTestSaysWhenMoreLeftoversRemain) {
    FakeS3 fake;
    for (int i = 0; i < 1001; ++i) fake.objects["jeffdrive-test-notes-" + std::to_string(i)] = Bytes{'q'};
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(r.usable);
    CHECK(get(r, "cleanup").sentence.find("1,000") != std::string::npos);
    CHECK_EQ(fake.objects.size(), size_t(1001));
}

TEST(bucketTestCleanupThatCannotFinishSaysSo) {
    FakeS3 fake;
    fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
        if (q.method == "DELETE" && !has(q, "uploadId")) return okReply(204, "");  // never really deletes
        return std::nullopt;
    };
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(get(r, "cleanup").state == CheckState::Failed);
    CHECK(get(r, "cleanup").sentence.find("jeffdrive-test-") != std::string::npos);
    CHECK(!get(r, "cleanup").required);
    noLeaks(r);
}

TEST(bucketTestSetupMistakesEachHaveTheirOwnSentence) {
    std::vector<std::pair<std::string, std::string>> found;  // name, sentence
    auto run = [&](const std::string &name, const std::string &words, std::function<void(FakeS3 &, BucketTestOptions &)> arrange,
                   CheckState expected = CheckState::Failed) {
        FakeS3 fake;
        std::string sentence;
        setupProblem(fake, arrange, sentence, expected);
        if (sentence.find(words) == std::string::npos)
            ::jdtest::fail(__FILE__, __LINE__, name + ": the sentence lacks \"" + words + "\": " + sentence);
        found.emplace_back(name, sentence);
    };
    auto answer = [](FakeS3 &f, std::function<std::optional<HttpResult>(const HttpRequest &)> h) { f.intercept = std::move(h); };
    run("wrong access key", "access key", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(reply(403, errorXml("InvalidAccessKeyId"))); }); });
    run("wrong secret", "secret", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(reply(403, errorXml("SignatureDoesNotMatch"))); }); });
    run("no such bucket", "bucket was not found", [](FakeS3 &f, BucketTestOptions &) { f.bucket = "another"; });
    run("no permission to list", "not allowed to list", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(reply(403, errorXml("AccessDenied"))); }); });
    run("wrong region", "eu-west-1", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) {
            return std::optional<HttpResult>(reply(400, "<?xml version=\"1.0\"?><Error><Code>AuthorizationHeaderMalformed</Code>"
                                                        "<Message>the region is wrong</Message><Region>eu-west-1</Region></Error>"));
        }); });
    run("wrong region by redirect", "us-west-2", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) {
            return std::optional<HttpResult>(reply(301, errorXml("PermanentRedirect"), {{"x-amz-bucket-region", "us-west-2"}}));
        }); });
    run("not S3 (a web page)", "web page", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) {
            return std::optional<HttpResult>(okReply(200, "<html><body>Sign in to the hotel wifi</body></html>", {{"content-type", "text/html"}}));
        }); });
    run("not S3 (HTML with no content type)", "web page", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(okReply(200, "  <!DOCTYPE html><html></html>")); }); });
    run("certificate", "certificate", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(netError(HttpError::TlsFailed)); }); });
    run("cannot reach", "Cannot reach", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(netError(HttpError::Connect)); }); });
    run("no answer in time", "too long", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(netError(HttpError::Timeout)); }); }, CheckState::TooSlow);
    run("clock refused", "clock", [&](FakeS3 &f, BucketTestOptions &) {
        f.dateHeader = "Fri, 24 May 2013 00:30:00 GMT";
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(reply(403, errorXml("RequestTimeTooSkewed"))); }); });
    run("an error the test does not know", "refused", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(reply(403, "")); }); });
    run("a server error", "error", [&](FakeS3 &f, BucketTestOptions &) {
        answer(f, [](const HttpRequest &) { return std::optional<HttpResult>(reply(503, "")); }); });
    std::set<std::string> distinct;
    for (auto &f : found) distinct.insert(f.second);
    CHECK_EQ(distinct.size() + 1, found.size());  // only the two "web page" cases may share a sentence
    // the clock sentence says how far off
    FakeS3 fake;
    std::string s;
    setupProblem(fake, [&](FakeS3 &f, BucketTestOptions &) {
        f.dateHeader = "Fri, 24 May 2013 00:30:00 GMT";
        f.intercept = [](const HttpRequest &) { return std::optional<HttpResult>(reply(403, errorXml("RequestTimeTooSkewed"))); };
    }, s);
    CHECK(s.find("30 minutes") != std::string::npos);
}

// What Cloudflare R2 really answered on Nov 28 2026 to each set-up mistake (the account id and the
// request ids are left out of these copies).
TEST(bucketTestSetupMistakesAsCloudflareR2AnswersThem) {
    auto sentenceFor = [&](std::function<void(FakeS3 &, BucketTestOptions &)> arrange) {
        FakeS3 fake;
        std::string s;
        setupProblem(fake, arrange, s);
        return s;
    };
    const std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
    // a wrong access key id: 401, and a code of its own
    const std::string badId = sentenceFor([&](FakeS3 &f, BucketTestOptions &) {
        f.intercept = [xml](const HttpRequest &) {
            return std::optional<HttpResult>(reply(401, xml + "<Error><Code>Unauthorized</Code><Message>Unauthorized</Message></Error>", {{"content-type", "application/xml"}}));
        }; });
    CHECK(badId.find("does not know this access key") != std::string::npos);
    // a wrong secret
    const std::string badSecret = sentenceFor([&](FakeS3 &f, BucketTestOptions &) {
        f.intercept = [xml](const HttpRequest &) {
            return std::optional<HttpResult>(reply(403, xml + "<Error><Code>SignatureDoesNotMatch</Code><Message>The request signature we calculated does not match the signature you provided. Check your secret access key and signing method.</Message></Error>"));
        }; });
    CHECK(badSecret.find("secret key") != std::string::npos);
    // a bucket that does not exist, to a key that is limited to one bucket: the same 403 as a key that may not list
    const std::string noBucket = sentenceFor([&](FakeS3 &f, BucketTestOptions &) {
        f.intercept = [xml](const HttpRequest &) {
            return std::optional<HttpResult>(reply(403, xml + "<Error><Code>AccessDenied</Code><Message>Access Denied</Message></Error>"));
        }; });
    CHECK(noBucket.find("not allowed to list") != std::string::npos);
    CHECK(noBucket.find("bucket name") != std::string::npos);
    // a region name R2 does not have
    const std::string badRegion = sentenceFor([&](FakeS3 &f, BucketTestOptions &) {
        f.intercept = [xml](const HttpRequest &) {
            return std::optional<HttpResult>(reply(400, xml + "<Error><Code>InvalidRegionName</Code><Message>The region name 'eu-west-1' is not valid. Must be one of: wnam, enam, weur, eeur, apac, oc, auto</Message></Error>"));
        }; });
    CHECK(badRegion.find("region looks wrong") != std::string::npos);
    // another account's address: the secure handshake fails (an alert, not a bad certificate)
    const std::string otherAccount = sentenceFor([&](FakeS3 &f, BucketTestOptions &) {
        f.intercept = [](const HttpRequest &) {
            HttpResult r = netError(HttpError::TlsFailed);
            r.tlsHandshake = true;
            return std::optional<HttpResult>(r);
        }; });
    CHECK(otherAccount.find("secure connection") != std::string::npos);
    CHECK(otherAccount.find("address") != std::string::npos);
    CHECK(otherAccount.find("certificate") == std::string::npos);
    // http:// with plain connections allowed: a 301 to the same address with https://, and a page
    const std::string plain = sentenceFor([&](FakeS3 &f, BucketTestOptions &o) {
        o.settings.endpoint = "http://account.r2.example.com";
        o.settings.allowInsecure = true;
        f.intercept = [](const HttpRequest &) {
            return std::optional<HttpResult>(reply(301, "<html>\r\n<head><title>301 Moved Permanently</title></head>\r\n<body>\r\n</body>\r\n</html>\r\n",
                                                   {{"content-type", "text/html; charset=UTF-8"}, {"location", "https://account.r2.example.com/bkt?list-type=2"}}));
        }; });
    CHECK(plain.find("begins with \"https\"") != std::string::npos);
    std::set<std::string> distinct{badId, badSecret, noBucket, badRegion, otherAccount, plain};
    CHECK_EQ(distinct.size(), size_t(6));
}

TEST(bucketTestRegionHintIsCleaned) {
    FakeS3 fake;
    std::string s;
    setupProblem(fake, [&](FakeS3 &f, BucketTestOptions &) {
        f.intercept = [](const HttpRequest &) {
            return std::optional<HttpResult>(reply(400, "<?xml version=\"1.0\"?><Error><Code>AuthorizationHeaderMalformed</Code>"
                                                        "<Region>eu&lt;script&gt;west</Region></Error>"));
        };
    }, s);
    CHECK(s.find("script") == std::string::npos);
    CHECK(s.find('<') == std::string::npos);
    CHECK(s.find("region") != std::string::npos);
}

TEST(bucketTestHostileRepliesAreBounded) {
    FakeHttp http;
    http.fallback = [](const HttpRequest &) { return okReply(200, std::string(40 << 20, '<'), {{"content-type", "application/xml"}}); };
    BucketTestOptions o;
    o.settings.endpoint = "https://s3.example.com";
    o.settings.region = "us-east-1";
    o.settings.bucket = "bkt";
    o.settings.accessKeyId = SecretText(kBtKeyId);
    o.settings.secretKey = SecretText(kBtSecret);
    o.s3.sleep = [](int) {};
    o.makeHttp = [&http] { return http.ref(); };
    BucketReport r = testBucket(std::move(o));
    CHECK(!r.usable);
    CHECK(http.biggestBodyHanded <= (size_t(4) << 20));
    noLeaks(r);
}

TEST(bucketTestNeverPutsASecretInTheReport) {
    // every scenario above calls noLeaks; this one makes the service echo the key and the secret back in its errors
    FakeS3 fake;
    fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
        if (q.method == "PUT" && endsWith(pathOf(q), "/store")) {
            return reply(403, "<?xml version=\"1.0\"?><Error><Code>AccessDenied</Code><Message>key " + std::string(kBtKeyId) +
                                   " secret " + kBtSecret + " " + q.url + "</Message></Error>");
        }
        return std::nullopt;
    };
    BucketReport r = testBucket(optionsFor(fake));
    CHECK(!r.usable);
    noLeaks(r);
}

// ---- the checks cleanup needs (R10): LastModified, list-after-write in ten rounds, CopyObject; and the two warnings

namespace {
BucketReport runWith(FakeS3 &fake, bool withDate = true) {
    if (withDate) fake.dateHeader = "Fri, 24 May 2013 00:00:03 GMT";   // the fake's clock (1369353600) plus 3 seconds
    return testBucket(optionsFor(fake));
}
}  // namespace

TEST(bucketTestCleanupIsAvailableWhenAllThreeProofsPass) {
    FakeS3 fake;
    BucketReport r = runWith(fake);
    CHECK(r.usable && r.cleanupAvailable && !r.keepsDeletedFiles && !r.deletesByAge);
    for (const char *id : {"last_modified", "copy_object", "versioning", "lifecycle", "list_after_write"}) {
        CHECK(get(r, id).state == CheckState::Passed);
        CHECK(!get(r, id).required);
    }
    CHECK_EQ(get(r, "list_after_write").sentence, std::string("Lists a new file right after it is stored, 10 times in a row."));
    CHECK_EQ(get(r, "versioning").sentence, std::string("This bucket does not keep old copies of deleted files (versioning is off)."));
    CHECK_EQ(r.summary, std::string("This bucket works with JeffDrive."));
    CHECK(fake.problems.empty());
    leftovers(fake);   // the copy and the lm/ files are removed too
    noLeaks(r);
    // ten rounds of a list after a write, each one request
    int lateLists = 0;
    for (const std::string &m : fake.methodsSeen) lateLists += (m.compare(0, 4, "GET ") == 0 && m.find("late%2F") != std::string::npos) ? 1 : 0;
    CHECK_EQ(lateLists, 10);
}

TEST(bucketTestNoLastModifiedMeansNoCleanup) {
    {   // a service that leaves the time out of its lists
        FakeS3 fake;
        fake.listLastModified = false;
        BucketReport r = runWith(fake);
        CHECK(r.usable && !r.cleanupAvailable);
        CHECK(get(r, "last_modified").state == CheckState::Failed);
        CHECK(get(r, "last_modified").sentence.find("cleanup will not run") != std::string::npos);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
        leftovers(fake);
    }
    {   // a time more than an hour from the service's own Date, either way
        for (int64_t skew : {int64_t(3601), int64_t(-3601)}) {
            FakeS3 fake;
            // the stamps are the fake's clock; the Date is moved instead
            fake.dateHeader = FakeS3::httpDate(fake.nowSeconds + skew);
            BucketReport r = testBucket(optionsFor(fake));
            CHECK(get(r, "last_modified").state == CheckState::Failed);
            CHECK(!r.cleanupAvailable);
            leftovers(fake);
        }
        FakeS3 fine;   // exactly an hour is within it
        fine.dateHeader = FakeS3::httpDate(fine.nowSeconds + 3600);
        BucketReport ok = testBucket(optionsFor(fine));
        CHECK(get(ok, "last_modified").state == CheckState::Passed);
    }
    {   // no Date at all: the times cannot be compared, so cleanup stays off (skipped, not failed)
        FakeS3 fake;
        BucketReport r = runWith(fake, false);
        CHECK(r.usable && !r.cleanupAvailable);
        CHECK(get(r, "last_modified").state == CheckState::Skipped);
    }
}

TEST(bucketTestAListThatMissesAFileInAnyOfTenRoundsMeansNoCleanup) {
    for (int bad : {1, 5, 10}) {
        FakeS3 fake;
        auto lists = std::make_shared<int>(0);
        fake.intercept = [lists, bad](const HttpRequest &q) -> std::optional<HttpResult> {
            if (q.method == "GET" && has(q, "list-type=2") && has(q, "late%2F") && ++*lists == bad)
                return okReply(200, "<?xml version=\"1.0\"?><ListBucketResult><EncodingType>url</EncodingType><IsTruncated>false</IsTruncated></ListBucketResult>");
            return std::nullopt;
        };
        BucketReport r = runWith(fake);
        CHECK(r.usable && !r.cleanupAvailable);
        CHECK(get(r, "list_after_write").state == CheckState::Failed);
        CHECK(get(r, "list_after_write").sentence.find("round " + std::to_string(bad) + " of 10") != std::string::npos);
        CHECK(get(r, "list_after_write").sentence.find("cleanup will not run") != std::string::npos);
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
        leftovers(fake);
    }
}

TEST(bucketTestCopyThatFailsMeansNoCleanup) {
    {
        FakeS3 fake;
        fake.copySupported = false;
        BucketReport r = runWith(fake);
        CHECK(r.usable && !r.cleanupAvailable);
        CHECK(get(r, "copy_object").state == CheckState::Failed);
        CHECK_EQ(get(r, "copy_object").sentence,
                 std::string("This service cannot copy a file inside the bucket, so JeffDrive's cleanup will not run on this bucket. Everything else will work."));
        CHECK_EQ(countState(r, CheckState::Failed), size_t(1));
        leftovers(fake);
    }
    {   // a copy that says 200 but made nothing
        FakeS3 fake;
        fake.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
            for (const auto &h : q.headers)
                if (h.first == "x-amz-copy-source") return okReply(200, "<CopyObjectResult><ETag>x</ETag></CopyObjectResult>");
            return std::nullopt;
        };
        BucketReport r = runWith(fake);
        CHECK(get(r, "copy_object").state == CheckState::Failed);
        CHECK(!r.cleanupAvailable);
        leftovers(fake);
    }
}

TEST(bucketTestVersioningIsWarnedAboutAndNeverChanged) {
    FakeS3 fake;
    fake.versioningReply = "<VersioningConfiguration><Status>Enabled</Status></VersioningConfiguration>";
    BucketReport r = runWith(fake);
    CHECK(r.usable && r.cleanupAvailable && r.keepsDeletedFiles);   // cleanup still runs (O5)
    CHECK(get(r, "versioning").state == CheckState::Note);
    CHECK_EQ(get(r, "versioning").sentence,
             std::string("This bucket keeps every deleted file (versioning is on). JeffDrive's cleanup will not free space here."));
    CHECK_EQ(r.summary, std::string("This bucket works with JeffDrive. One thing works differently here; the line marked [note] says what."));
    // only asked: no request that could change a bucket setting
    for (const std::string &m : fake.methodsSeen)
        if (m.find("versioning") != std::string::npos || m.find("lifecycle") != std::string::npos) CHECK(m.compare(0, 4, "GET ") == 0);
    leftovers(fake);
    noLeaks(r);
    FakeS3 paused;
    paused.versioningReply = "<VersioningConfiguration><Status>Suspended</Status></VersioningConfiguration>";
    BucketReport p = runWith(paused);
    CHECK(get(p, "versioning").state == CheckState::Note && p.keepsDeletedFiles && p.cleanupAvailable);
    CHECK(get(p, "versioning").sentence.find("paused") != std::string::npos);
}

TEST(bucketTestVersioningAndLifecycleThatCannotBeAskedAreCouldNotCheck) {
    FakeS3 fake;
    fake.versioningStatus = 501;
    fake.lifecycleStatus = 403;
    fake.lifecycleCode = "AccessDenied";
    BucketReport r = runWith(fake);
    CHECK(r.usable && r.cleanupAvailable && !r.keepsDeletedFiles && !r.deletesByAge);
    CHECK(get(r, "versioning").state == CheckState::Skipped);
    CHECK(get(r, "lifecycle").state == CheckState::Skipped);
    CHECK(get(r, "versioning").sentence.compare(0, 9, "Could not") == 0);
    CHECK(get(r, "lifecycle").sentence.compare(0, 9, "Could not") == 0);
    CHECK_EQ(r.summary, std::string("This bucket works with JeffDrive."));   // a question that could not be asked is not a warning
    leftovers(fake);
}

TEST(bucketTestLifecycleRulePresent) {
    FakeS3 fake;
    fake.lifecycleReply = "<LifecycleConfiguration><Rule><Expiration><Days>30</Days></Expiration><ID>old</ID><Status>Enabled</Status></Rule></LifecycleConfiguration>";
    BucketReport r = runWith(fake);
    CHECK(r.usable && r.cleanupAvailable && r.deletesByAge);
    CHECK(get(r, "lifecycle").state == CheckState::Note);
    CHECK_EQ(get(r, "lifecycle").sentence, std::string("This bucket deletes files by age by itself. JeffDrive cannot protect them from that rule."));
    leftovers(fake);
    FakeS3 abortOnly;
    abortOnly.lifecycleReply = "<LifecycleConfiguration><Rule><Status>Enabled</Status><AbortIncompleteMultipartUpload><DaysAfterInitiation>2</DaysAfterInitiation></AbortIncompleteMultipartUpload></Rule></LifecycleConfiguration>";
    BucketReport a = runWith(abortOnly);
    CHECK(get(a, "lifecycle").state == CheckState::Passed && !a.deletesByAge);
}

TEST(bucketTestCleanupUnavailableWhenTheConnectionFails) {
    FakeS3 fake;
    fake.intercept = [](const HttpRequest &) -> std::optional<HttpResult> { return reply(403, errorXml("AccessDenied")); };
    BucketReport r = runWith(fake);
    CHECK(!r.usable && !r.cleanupAvailable);
}
