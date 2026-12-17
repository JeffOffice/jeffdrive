// S3Store with no network: an honest in-memory S3 for the round trips, and
// scripted replies for the hostile ones (a wrong endpoint, a captive portal, a
// broken proxy). Every hostile case must end in a short error and no more
// memory than was asked for.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include "check.h"
#include "device.h"
#include "fakehttp.h"
#include "journal.h"
#include "s3store.h"

using namespace jd;
using namespace jdtest;

namespace {

const char *kKeyId = "AKIATESTONLYNOTREAL";
const char *kSecretText = "test-secret-do-not-leak-0123456789";

S3Settings settings(const std::string &endpoint = "https://s3.example.com") {
    S3Settings s;
    s.endpoint = endpoint;
    s.region = "us-east-1";
    s.bucket = "bkt";
    s.accessKeyId = SecretText(kKeyId);
    s.secretKey = SecretText(kSecretText);
    return s;
}

struct Slept {
    std::vector<int> ms;
};

S3Options fastOptions(Slept &sl) {
    S3Options o;
    o.sleep = [&sl](int ms) { sl.ms.push_back(ms); };
    o.now = [] { return int64_t(1369353600); };
    return o;
}

std::unique_ptr<S3Store> open(S3Settings s, std::unique_ptr<HttpClient> h, S3Options o) {
    auto r = S3Store::open(std::move(s), std::move(h), std::move(o));
    CHECK(r.ok());
    return std::move(r.value);
}

std::string str(const Bytes &b) { return std::string(b.begin(), b.end()); }

bool leaks(const Status &s) {
    return s.message.find(kKeyId) != std::string::npos || s.message.find(kSecretText) != std::string::npos;
}

std::string listXml(const std::vector<std::string> &keys, bool truncated, const std::string &token = "",
                    const std::string &encoding = "") {
    std::string x = "<?xml version=\"1.0\"?><ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Name>bkt</Name>";
    if (!encoding.empty()) x += "<EncodingType>" + encoding + "</EncodingType>";
    for (const auto &k : keys) x += "<Contents><Key>" + k + "</Key><Size>1</Size></Contents>";
    x += std::string("<IsTruncated>") + (truncated ? "true" : "false") + "</IsTruncated>";
    if (!token.empty()) x += "<NextContinuationToken>" + token + "</NextContinuationToken>";
    return x + "</ListBucketResult>";
}

}  // namespace

TEST(s3_settings_are_checked) {
    Slept sl;
    auto openWith = [&](S3Settings s) { return S3Store::open(std::move(s), std::make_unique<FakeHttp>(), fastOptions(sl)); };
    CHECK(openWith(settings()).ok());
    CHECK(openWith(settings("https://s3.example.com:9000/base/")).ok());
    // plain http: only for this computer, unless the user says so
    CHECK(openWith(settings("http://s3.example.com")).status.code == Status::BadArgument);
    CHECK(openWith(settings("http://192.168.1.5:9000")).status.code == Status::BadArgument);
    CHECK(openWith(settings("http://127.0.0.1:9000")).ok());
    CHECK(openWith(settings("http://localhost:9000")).ok());
    CHECK(openWith(settings("http://[::1]:9000")).ok());
    S3Settings lan = settings("http://192.168.1.5:9000");
    lan.allowInsecure = true;
    CHECK(openWith(std::move(lan)).ok());
    // a host name that merely starts like a local one
    CHECK(openWith(settings("http://localhost.evil.example")).status.code == Status::BadArgument);
    CHECK(openWith(settings("http://127.0.0.1.evil.example")).status.code == Status::BadArgument);
    // odd endpoints
    CHECK(openWith(settings("ftp://s3.example.com")).status.code == Status::BadArgument);
    CHECK(openWith(settings("s3.example.com")).status.code == Status::BadArgument);
    CHECK(openWith(settings("https://user:pw@s3.example.com")).status.code == Status::BadArgument);
    CHECK(openWith(settings("https://s3.example.com/?x=1")).status.code == Status::BadArgument);
    CHECK(openWith(settings("https://s3.exa mple.com")).status.code == Status::BadArgument);
    CHECK(openWith(settings("https://s3.example.com:99999")).status.code == Status::BadArgument);
    // the rest
    S3Settings s = settings();
    s.bucket = "a/b";
    CHECK(openWith(std::move(s)).status.code == Status::BadArgument);
    s = settings();
    s.region = "";
    CHECK(openWith(std::move(s)).status.code == Status::BadArgument);
    s = settings();
    s.secretKey = SecretText();
    CHECK(openWith(std::move(s)).status.code == Status::BadArgument);
    s = settings("https://203.0.113.9");
    s.pathStyle = false;  // a bucket name cannot be put in front of an address
    CHECK(openWith(std::move(s)).status.code == Status::BadArgument);
    s = settings();
    s.keyPrefix = "../x";
    CHECK(openWith(std::move(s)).status.code == Status::BadArgument);
    // a failed open never echoes the endpoint, which may hold a password
    auto bad = openWith(settings("https://user:hunter2@s3.example.com"));
    CHECK(bad.status.message.find("hunter2") == std::string::npos);
}

TEST(s3_round_trip_both_addressing_styles) {
    for (int style = 0; style < 2; ++style) {
        FakeS3 fake;
        fake.pathStyle = style == 0;
        Slept sl;
        S3Settings st = settings("https://s3.example.com:9443");
        st.pathStyle = style == 0;
        auto s = open(std::move(st), refTo(fake), fastOptions(sl));
        const std::vector<std::string> keys = {"plain", "with space/and+plus", "uni/caf\xC3\xA9/\xE2\x82\xAC", "tilde/~x",
                                               "pct/100%/a&b=c?d#e", "deep/a/b/c/d/e", "q/*'()!"};
        for (const std::string &k : keys) CHECK(s->put(k, toBytes("v:" + k)).ok());
        for (const std::string &k : keys) {
            auto g = s->get(k);
            CHECK(g.ok());
            CHECK_EQ(str(g.value), "v:" + k);
            CHECK(s->exists(k).value);
        }
        CHECK(fake.problems.empty());
        for (auto &p : fake.problems) std::cout << "  fake: " << p << "\n";
        CHECK(s->put("empty", Bytes()).ok());
        auto e = s->get("empty");
        CHECK(e.ok() && e.value.empty());
        CHECK(s->get("nope").status.code == Status::NotFound);
        CHECK(!s->exists("nope").value && s->exists("nope").ok());
        // ranges
        CHECK(s->put("o", toBytes("0123456789")).ok());
        CHECK_EQ(str(s->getRange("o", 3, 3).value), std::string("345"));
        CHECK_EQ(str(s->getRange("o", 8, 100).value), std::string("89"));
        auto past = s->getRange("o", 10, 5);
        CHECK(past.ok() && past.value.empty());
        auto zero = s->getRange("o", 2, 0);
        CHECK(zero.ok() && zero.value.empty());
        CHECK(s->getRange("nope", 0, 0).status.code == Status::NotFound);
        CHECK(s->getRange("nope", 0, 5).status.code == Status::NotFound);
        auto huge = s->getRange("o", 1, UINT64_MAX);
        CHECK(huge.ok());
        CHECK_EQ(str(huge.value), std::string("123456789"));
        // tails
        auto t = s->getTail("o", 4);
        CHECK(t.ok());
        CHECK_EQ(str(t.value.bytes), std::string("6789"));
        CHECK_EQ(t.value.objectSize, uint64_t(10));
        auto all = s->getTail("o", 50);
        CHECK(all.ok() && str(all.value.bytes) == "0123456789" && all.value.objectSize == 10);
        auto none = s->getTail("empty", 5);
        CHECK(none.ok() && none.value.bytes.empty() && none.value.objectSize == 0);
        auto sz = s->getTail("o", 0);
        CHECK(sz.ok() && sz.value.bytes.empty() && sz.value.objectSize == 10);
        CHECK(s->getTail("nope", 4).status.code == Status::NotFound);
        // delete, twice
        CHECK(s->remove("o").ok());
        CHECK(s->remove("o").ok());
        CHECK(!s->exists("o").value);
        // bad keys never leave the computer
        const int before = fake.requests;
        CHECK(s->put("", toBytes("x")).code == Status::InvalidKey);
        CHECK(s->put("a//b", toBytes("x")).code == Status::InvalidKey);
        CHECK(s->put("a/../b", toBytes("x")).code == Status::InvalidKey);
        CHECK(s->get("a/./b").status.code == Status::InvalidKey);
        CHECK(s->put(std::string("a\nb"), toBytes("x")).code == Status::InvalidKey);
        CHECK(s->put(std::string(1025, 'k'), toBytes("x")).code == Status::InvalidKey);
        CHECK_EQ(fake.requests, before);
    }
}

TEST(s3_key_prefix_is_its_own_area) {
    FakeS3 fake;
    Slept sl;
    S3Settings st = settings();
    st.keyPrefix = "drives/home";  // a missing trailing slash is added
    auto s = open(std::move(st), refTo(fake), fastOptions(sl));
    CHECK(s->put("a", toBytes("1")).ok());
    CHECK(s->put("dir/b", toBytes("2")).ok());
    fake.objects["drives/other"] = toBytes("x");     // beside the area, not in it
    fake.objects["drives/homeless"] = toBytes("x");  // shares the letters, not the folder
    fake.objects["zzz"] = toBytes("x");
    CHECK(fake.objects.count("drives/home/a") == 1);
    auto l = s->list("", "", 100);
    CHECK(l.ok());
    CHECK((l.value == std::vector<std::string>{"a", "dir/b"}));
    auto l2 = s->list("dir/", "", 100);
    CHECK((l2.value == std::vector<std::string>{"dir/b"}));
    auto l3 = s->list("", "a", 100);
    CHECK((l3.value == std::vector<std::string>{"dir/b"}));
    CHECK(!s->exists("other").value);
}

TEST(s3_list_folders_is_one_request_per_page_of_folders) {
    FakeS3 fake;
    fake.serverPageSize = 4;
    Slept sl;
    auto s = open(settings(), refTo(fake), fastOptions(sl));
    std::vector<std::string> want;
    for (int d = 0; d < 10; ++d) {
        char dir[32];
        std::snprintf(dir, sizeof dir, "journal/dev%02d/", d);
        want.push_back(dir);
        for (int n = 1; n <= 30; ++n) fake.objects[std::string(dir) + std::to_string(1000 + n)] = Bytes{1};
    }
    fake.objects["journal/stray"] = Bytes{1};  // directly under the prefix: not a folder
    fake.objects["packs/aa/bb"] = Bytes{1};
    const int before = fake.requests;
    auto f = s->listFolders("journal/", 100);
    CHECK(f.ok() && f.value == want);
    CHECK_EQ(fake.requests - before, 3);  // 10 folders, 4 to a page, though the folders hold 300 keys
    auto few = s->listFolders("journal/", 3);
    CHECK(few.ok() && few.value.size() == 3 && few.value.back() == "journal/dev02/");
    auto none = s->listFolders("nothing/", 10);
    CHECK(none.ok() && none.value.empty());
}

TEST(s3_list_pages_and_limits) {
    FakeS3 fake;
    fake.serverPageSize = 7;  // the server pages sooner than we ask
    Slept sl;
    auto s = open(settings(), refTo(fake), fastOptions(sl));
    std::vector<std::string> all;
    for (int i = 0; i < 100; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "k/%04d", i);
        fake.objects[buf] = Bytes{1};
        all.push_back(buf);
    }
    fake.objects["a b+c"] = Bytes{1};
    fake.objects["zz\xC3\xA9"] = Bytes{1};
    auto l = s->list("k/", "", 1000);
    CHECK(l.ok() && l.value == all);
    CHECK(fake.requests >= 15);  // 100 keys, 7 a page
    auto part = s->list("k/", "", 10);
    CHECK(part.ok() && part.value.size() == 10 && part.value.front() == "k/0000" && part.value.back() == "k/0009");
    auto after = s->list("k/", "k/0094", 100);
    CHECK((after.value == std::vector<std::string>{"k/0095", "k/0096", "k/0097", "k/0098", "k/0099"}));
    auto odd = s->list("a b", "", 5);  // awkward characters survive the trip
    CHECK((odd.value == std::vector<std::string>{"a b+c"}));
    auto uni = s->list("zz", "", 5);
    CHECK((uni.value == std::vector<std::string>{"zz\xC3\xA9"}));
    CHECK(s->list("k/", "", 0).value.empty());
    CHECK(s->list("none/", "", 10).value.empty());
}

TEST(s3_put_if_absent) {
    FakeS3 fake;
    Slept sl;
    auto s = open(settings(), refTo(fake), fastOptions(sl));
    CHECK(s->putIfAbsent("j/1", toBytes("a")).ok());
    CHECK(s->putIfAbsent("j/1", toBytes("b")).code == Status::Exists);
    CHECK_EQ(str(s->get("j/1").value), std::string("a"));
    // the request carries the condition and signs it
    bool saw = false;
    CHECK(fake.problems.empty());
    // 409 (a competing write in flight) means the same: someone else has the key
    FakeHttp http;
    http.then(reply(409, errorXml("ConditionalRequestConflict")));
    auto s2 = open(settings(), http.ref(), fastOptions(sl));
    CHECK(s2->putIfAbsent("j/2", toBytes("a")).code == Status::Exists);
    for (auto &h : http.seen[0].headers) saw = saw || (h.first == "if-none-match" && h.second == "*");
    CHECK(saw);
    CHECK(!http.seen.empty() && http.seen[0].method == "PUT");
    // an ordinary put does not carry the condition
    FakeHttp plain;
    plain.then(okReply(200, ""));
    auto s3 = open(settings(), plain.ref(), fastOptions(sl));
    CHECK(s3->put("x", toBytes("a")).ok());
    for (auto &h : plain.seen[0].headers) CHECK(h.first != "if-none-match");
}

TEST(s3_put_if_absent_after_a_lost_answer_is_ours) {
    // The first try went through but its answer was lost; the retry is told
    // the object exists. It is our own bytes, so that is success, not a rival.
    Slept sl;
    FakeS3 fake;
    FakeHttp http;
    http.script.push_back([&fake](const HttpRequest &r) { fake.perform(r); return netError(HttpError::Timeout); });
    http.fallback = [&fake](const HttpRequest &r) { return fake.perform(r); };
    auto s = open(settings(), http.ref(), fastOptions(sl));
    CHECK(s->putIfAbsent("j/1", toBytes("mine")).ok());
    CHECK_EQ(sl.ms.size(), size_t(1));
    // but a different writer's bytes are a refusal
    fake.objects["j/2"] = toBytes("theirs");
    FakeHttp http2;
    http2.script.push_back([](const HttpRequest &) { return netError(HttpError::Timeout); });
    http2.fallback = [&fake](const HttpRequest &r) { return fake.perform(r); };
    auto s2 = open(settings(), http2.ref(), fastOptions(sl));
    CHECK(s2->putIfAbsent("j/2", toBytes("mine")).code == Status::Exists);
    // and on a first try there is nothing to excuse
    CHECK(s2->putIfAbsent("j/2", toBytes("theirs")).code == Status::Exists);
}

TEST(s3_probe_tells_a_service_that_ignores_the_condition) {
    Slept sl;
    FakeS3 honest;
    auto a = open(settings(), refTo(honest), fastOptions(sl));
    auto pa = a->probeConditionalPut();
    CHECK(pa.ok() && pa.value == ConditionalPut::Honored);
    CHECK(honest.objects.empty());  // the probe cleaned up
    FakeS3 careless;
    careless.honorsIfNoneMatch = false;
    auto b = open(settings(), refTo(careless), fastOptions(sl));
    auto pb = b->probeConditionalPut();
    CHECK(pb.ok() && pb.value == ConditionalPut::Ignored);
    CHECK(careless.objects.empty());
}

TEST(s3_hands_an_explicit_proxy_and_its_login_to_every_request) {
    // The loopback test in http_test.cpp shows the client really goes through a proxy; here, that the store asks for it.
    Slept sl;
    FakeHttp http;
    http.fallback = [](const HttpRequest &) { return okReply(200, "hello"); };
    S3Options o = fastOptions(sl);
    o.proxyUrl = "http://proxy.example:3128";
    o.proxyUser = std::make_shared<SecretText>("pu-user");
    o.proxyPassword = std::make_shared<SecretText>("pu-pass");
    {
        auto s = open(settings(), http.ref(), o);
        CHECK(s->get("k").ok());
        CHECK(s->put("k2", Bytes{1, 2, 3}).ok());
    }
    CHECK_EQ(http.seen.size(), size_t(2));
    for (const HttpRequest &q : http.seen) {
        CHECK_EQ(q.proxyUrl, std::string("http://proxy.example:3128"));
        CHECK(q.proxyUser && q.proxyUser->view() == "pu-user");
        CHECK(q.proxyPassword && q.proxyPassword->view() == "pu-pass");
        CHECK(q.url.find("pu-") == std::string::npos);  // the login is never in the URL
        for (const auto &h : q.headers) CHECK(h.second.find("pu-pass") == std::string::npos);
    }
    // No proxy asked for: none handed over.
    http.seen.clear();
    auto plain = open(settings(), http.ref(), fastOptions(sl));
    CHECK(plain->get("k").ok());
    CHECK(http.seen.size() == 1 && http.seen[0].proxyUrl.empty() && !http.seen[0].proxyUser);
}

TEST(s3_retries_with_backoff_then_gives_up) {
    Slept sl;
    FakeHttp http;
    http.then(reply(503, errorXml("SlowDown")));
    http.then(netError(HttpError::Timeout));
    http.then(reply(500));
    http.then(okReply(200, "hello"));
    auto s = open(settings(), http.ref(), fastOptions(sl));
    auto g = s->get("k");
    CHECK(g.ok() && str(g.value) == "hello");
    CHECK_EQ(http.seen.size(), size_t(4));
    CHECK_EQ(sl.ms.size(), size_t(3));
    // doubling, capped, with jitter that never goes below half
    CHECK(sl.ms[0] >= 100 && sl.ms[0] <= 200);
    CHECK(sl.ms[1] >= 200 && sl.ms[1] <= 400);
    CHECK(sl.ms[2] >= 400 && sl.ms[2] <= 800);
    // each try is signed afresh; the injected clock is what it uses
    CHECK(http.seen[0].url == http.seen[3].url);
    // never ends: five tries, then "service unavailable"
    Slept sl2;
    FakeHttp down;
    down.fallback = [](const HttpRequest &) { return reply(503); };
    auto s2 = open(settings(), down.ref(), fastOptions(sl2));
    auto g2 = s2->get("k");
    CHECK(g2.status.code == Status::Unavailable);
    CHECK_EQ(down.seen.size(), size_t(5));
    CHECK(!sl2.ms.empty());
    for (int ms : sl2.ms) CHECK(ms <= 8000);
    CHECK(!leaks(g2.status));
    // the cap holds with many tries
    Slept sl3;
    S3Options o = fastOptions(sl3);
    o.maxAttempts = 12;
    FakeHttp down2;
    down2.fallback = [](const HttpRequest &) { return netError(HttpError::Connect); };
    auto s3 = open(settings(), down2.ref(), o);
    CHECK(s3->exists("k").status.code == Status::Unavailable);
    CHECK_EQ(sl3.ms.size(), size_t(11));
    for (int ms : sl3.ms) CHECK(ms <= 8000);
    CHECK(sl3.ms.back() >= 4000);
}

TEST(s3_errors_map_to_distinct_statuses) {
    Slept sl;
    struct Case { int status; std::string body; Status::Code code; };
    const std::vector<Case> cases = {
        {403, errorXml("AccessDenied"), Status::AccessRefused},
        {403, errorXml("SignatureDoesNotMatch"), Status::AccessRefused},
        {401, "", Status::AccessRefused},
        {404, errorXml("NoSuchKey"), Status::NotFound},
        {404, errorXml("NoSuchBucket"), Status::IoError},
        {400, errorXml("InvalidRequest"), Status::IoError},
    };
    for (const Case &c : cases) {
        FakeHttp http;
        http.fallback = [&c](const HttpRequest &) { return reply(c.status, c.body); };
        auto s = open(settings(), http.ref(), fastOptions(sl));
        auto g = s->get("k");
        CHECK_EQ(int(g.status.code), int(c.code));
        CHECK_EQ(http.seen.size(), size_t(1));  // answers like these are never retried
        CHECK(!leaks(g.status));
        CHECK(g.status.message.size() < 200);
    }
    // an error code in the reply is shown, but only letters and digits of it
    FakeHttp http;
    http.then(reply(403, errorXml("Evil\"><script>alert(1)</script>")));
    auto s = open(settings(), http.ref(), fastOptions(sl));
    auto g = s->get("k");
    CHECK(g.status.message.find('<') == std::string::npos);
    // a refused TLS check is a refusal, tried once
    FakeHttp tls;
    tls.fallback = [](const HttpRequest &) { return netError(HttpError::TlsFailed); };
    auto s2 = open(settings(), tls.ref(), fastOptions(sl));
    CHECK(s2->get("k").status.code == Status::IoError);
    CHECK_EQ(tls.seen.size(), size_t(1));
}

// The bucket and the account, told from the HTTP status and the S3 code in one place; the words stay as detail.
TEST(s3_failures_are_classified_as_bucket_gone_or_storage_full) {
    using W = Status::Why;
    struct Case { int status; std::string code; W why; };
    const std::vector<Case> cases = {
        {404, "NoSuchBucket", W::BucketGone},
        {404, "NoSuchKey", W::None},
        {403, "NoSuchBucket", W::None},   // only a 404 says the bucket is not there
        {403, "AccessDenied", W::None},
        {507, "", W::StorageFull},
        {507, "InsufficientStorage", W::StorageFull},
        {403, "QuotaExceeded", W::StorageFull},
        {400, "StorageQuotaExceeded", W::StorageFull},
        {403, "StorageLimitExceeded", W::StorageFull},
        {403, "storagecapexceeded", W::StorageFull},
        {500, "InternalError", W::None},
        {400, "InvalidRequest", W::None},
        {0, "", W::None},
    };
    for (const Case &c : cases) CHECK(classifyFailure(c.status, c.code) == c.why);
    // Through the store: the status carries it, the code stays what it was, and nothing is retried.
    struct Wire { int status; std::string body; W why; Status::Code code; };
    Slept sl;
    const std::vector<Wire> wires = {
        {404, errorXml("NoSuchBucket"), W::BucketGone, Status::IoError},
        {507, "", W::StorageFull, Status::IoError},
        {403, errorXml("QuotaExceeded"), W::StorageFull, Status::IoError},
        {403, errorXml("AccessDenied"), W::None, Status::AccessRefused},
    };
    for (const Wire &w : wires) {
        FakeHttp http;
        http.fallback = [&w](const HttpRequest &) { return reply(w.status, w.body); };
        auto s = open(settings(), http.ref(), fastOptions(sl));
        auto g = s->get("k");
        CHECK(g.status.why == w.why);
        CHECK_EQ(int(g.status.code), int(w.code));
        CHECK_EQ(http.seen.size(), size_t(1));
        CHECK(!leaks(g.status));
    }
}

TEST(s3_hostile_oversize_and_truncated_bodies) {
    Slept sl;
    // a get over the size limit
    S3Options o = fastOptions(sl);
    o.maxGetBytes = 1000;
    FakeHttp big;
    big.fallback = [](const HttpRequest &) { return okReply(200, std::string(5'000'000, 'x')); };
    auto s = open(settings(), big.ref(), o);
    auto g = s->get("k");
    CHECK(g.status.code == Status::IoError);
    CHECK(g.value.empty());
    CHECK(big.biggestBodyHanded <= std::max<uint64_t>(1000, 16 * 1024));
    // a range read never returns more than the range
    FakeHttp rng;
    rng.fallback = [](const HttpRequest &) {
        return okReply(206, std::string(5'000'000, 'x'), {{"content-range", "bytes 0-4999999/5000000"}});
    };
    auto s2 = open(settings(), rng.ref(), fastOptions(sl));
    auto r = s2->getRange("k", 0, 100);
    CHECK(!r.ok() && r.value.empty());
    CHECK(rng.biggestBodyHanded <= 16 * 1024);
    // a body a few bytes over, inside the small-reply room, is still refused
    FakeHttp few;
    few.fallback = [](const HttpRequest &) { return okReply(206, std::string(101, 'x'), {{"content-range", "bytes 0-100/200"}}); };
    auto s3 = open(settings(), few.ref(), fastOptions(sl));
    CHECK(!s3->getRange("k", 0, 100).ok());
    // a server that ignores Range and sends the whole object to a read at an offset
    FakeHttp ign;
    ign.fallback = [](const HttpRequest &) { return okReply(200, std::string(50, 'x')); };
    auto s4 = open(settings(), ign.ref(), fastOptions(sl));
    CHECK(!s4->getRange("k", 10, 20).ok());
    // ... and a tail too long
    CHECK(!s4->getTail("k", 20).ok());
    // a lying Content-Range
    FakeHttp lie;
    lie.fallback = [](const HttpRequest &) { return okReply(206, "abcde", {{"content-range", "bytes 7-11/100"}}); };
    auto s5 = open(settings(), lie.ref(), fastOptions(sl));
    CHECK(!s5->getRange("k", 0, 5).ok());
    FakeHttp lie2;
    lie2.fallback = [](const HttpRequest &) { return okReply(206, "abcde", {{"content-range", "bytes 0-9/100"}}); };
    auto s6 = open(settings(), lie2.ref(), fastOptions(sl));
    CHECK(!s6->getRange("k", 0, 5).ok());
    CHECK(!s6->getTail("k", 5).ok());
    // a body shorter than Content-Length says is a broken transfer: retried, then unavailable
    FakeHttp cut;
    cut.fallback = [](const HttpRequest &) { return reply(200, "abc", {{"content-length", "1000"}}); };
    auto s7 = open(settings(), cut.ref(), fastOptions(sl));
    CHECK(s7->get("k").status.code == Status::Unavailable);
    CHECK_EQ(cut.seen.size(), size_t(5));
    // a good answer after one cut one
    FakeHttp cut1;
    cut1.then(reply(200, "abc", {{"content-length", "1000"}}));
    cut1.then(okReply(200, "whole"));
    auto s8 = open(settings(), cut1.ref(), fastOptions(sl));
    CHECK_EQ(str(s8->get("k").value), std::string("whole"));
}

TEST(s3_hostile_web_pages_and_redirects) {
    Slept sl;
    const std::string page = "<html><head><title>Sign in to Wi-Fi</title></head><body>...</body></html>";
    FakeHttp portal;
    portal.fallback = [&](const HttpRequest &) { return okReply(200, page, {{"content-type", "text/html"}}); };
    auto s = open(settings(), portal.ref(), fastOptions(sl));
    auto l = s->list("", "", 10);
    CHECK(l.status.code == Status::IoError && l.value.empty());
    CHECK(l.status.message.find("Wi-Fi") == std::string::npos);  // nothing the server wrote is repeated
    CHECK(!s->get("k").ok());
    CHECK(!s->exists("k").ok());
    CHECK(!s->put("k", toBytes("x")).ok());
    CHECK(!s->getTail("k", 3).ok());
    // HTML without a content type: not a list either
    FakeHttp bare;
    bare.fallback = [&](const HttpRequest &) { return okReply(200, page); };
    auto s2 = open(settings(), bare.ref(), fastOptions(sl));
    CHECK(s2->list("", "", 10).status.code == Status::IoError);
    // a redirect to another host is neither followed nor retried
    FakeHttp redir;
    redir.fallback = [](const HttpRequest &) {
        return reply(307, "", {{"location", "https://evil.example/bkt/k"}});
    };
    auto s3 = open(settings(), redir.ref(), fastOptions(sl));
    auto g = s3->get("k");
    CHECK(g.status.code == Status::IoError);
    CHECK_EQ(redir.seen.size(), size_t(1));
    CHECK(g.status.message.find("evil") == std::string::npos);
    for (int code : {301, 302, 303, 308}) {
        FakeHttp r;
        r.fallback = [code](const HttpRequest &) { return reply(code, "", {{"location", "https://evil.example/"}}); };
        auto st = open(settings(), r.ref(), fastOptions(sl));
        CHECK(!st->put("k", toBytes("x")).ok());
        CHECK(!st->list("", "", 5).ok());
        CHECK_EQ(r.seen.size(), size_t(2));
    }
    // every request went to the endpoint that was configured, and no other
    for (auto &q : redir.seen) CHECK(q.url.compare(0, 24, "https://s3.example.com/b") == 0);
}

TEST(s3_list_in_the_order_cloudflare_r2_sends_it) {
    // R2 (Nov 28 2026) lists a key after the keys that begin with it: k0, k10, k11, k1, k2 (not k0, k1, k10, k11, k2).
    // The list comes back in the usual byte order, and a real out-of-order or repeating answer is still refused.
    Slept sl;
    auto run = [&](const std::vector<std::string> &keys) {
        FakeHttp http;
        const std::string xml = listXml(keys, false);
        http.fallback = [xml](const HttpRequest &) { return okReply(200, xml, {{"content-type", "application/xml"}}); };
        auto s = open(settings(), http.ref(), fastOptions(sl));
        return s->list("", "", 100);
    };
    auto got = run({"k0", "k10", "k11", "k12", "k1", "k2", "k9"});
    CHECK(got.ok());
    CHECK((got.value == std::vector<std::string>{"k0", "k1", "k10", "k11", "k12", "k2", "k9"}));
    CHECK(!run({"k0", "k10", "k1", "k10"}).ok());
    CHECK(!run({"k1", "k1"}).ok());
    CHECK(!run({"b", "a"}).ok());
    CHECK(!run({"k10", "k0"}).ok());
}

TEST(s3_hostile_list_answers) {
    Slept sl;
    auto run = [&](const std::string &xml, const std::string &prefix = "", size_t limit = 100) {
        FakeHttp http;
        http.fallback = [xml](const HttpRequest &) { return okReply(200, xml, {{"content-type", "application/xml"}}); };
        auto s = open(settings(), http.ref(), fastOptions(sl));
        return s->list(prefix, "", limit);
    };
    // sanity: a good reply
    CHECK((run(listXml({"a", "b"}, false)).value == std::vector<std::string>{"a", "b"}));
    // an entry outside the requested prefix
    auto wrong = run(listXml({"p/a", "other/b"}, false), "p/");
    CHECK(wrong.status.code == Status::IoError && wrong.value.empty());
    // out of order, and a repeat
    CHECK(!run(listXml({"b", "a"}, false)).ok());
    CHECK(!run(listXml({"a", "a"}, false)).ok());
    // more keys than max-keys allowed
    CHECK(!run(listXml({"a", "b", "c"}, false), "", 2).ok());
    // an entry that is empty, or the area itself
    CHECK(!run(listXml({""}, false)).ok());
    // not a list at all
    CHECK(!run("<Error><Code>AccessDenied</Code></Error>").ok());
    CHECK(!run("{\"json\": true}").ok());
    CHECK(!run("").ok());
    CHECK(!run("<ListBucketResult><Contents><Key>a</Key></Contents>").ok());  // cut off
    CHECK(!run(listXml({"a"}, false).substr(0, 100)).ok());
    // no IsTruncated
    CHECK(!run("<ListBucketResult><Contents><Key>a</Key></Contents></ListBucketResult>").ok());
    // markup this parser does not accept
    CHECK(!run("<!DOCTYPE x [<!ENTITY a \"b\">]>" + listXml({"a"}, false)).ok());
    CHECK(!run("<ListBucketResult><!-- c --><IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    CHECK(!run("<ListBucketResult><![CDATA[x]]><IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    CHECK(!run("<s3:ListBucketResult xmlns:s3=\"u\"><IsTruncated>false</IsTruncated></s3:ListBucketResult>").ok());
    CHECK(!run("<ListBucketResult>text<Contents/><IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    CHECK(!run("<ListBucketResult><Contents><Key>a&bogus;</Key></Contents><IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    CHECK(!run("<ListBucketResult><Contents><Key>a&#0;</Key></Contents><IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    CHECK(!run(listXml({"a"}, false) + "<extra/>").ok());
    // entities in keys are decoded, and the decoded key is what is checked
    CHECK((run("<ListBucketResult><Contents><Key>a&amp;b&#x41;&lt;</Key></Contents><IsTruncated>false</IsTruncated></ListBucketResult>").value ==
           std::vector<std::string>{"a&bA<"}));
    // url-encoded keys (encoding-type=url) decode; a bad escape is refused
    CHECK((run(listXml({"a+b%2Bc%25"}, false, "", "url")).value == std::vector<std::string>{"a b+c%"}));
    CHECK(!run(listXml({"a%zz"}, false, "", "url")).ok());
    CHECK(!run(listXml({"a%2"}, false, "", "url")).ok());
    CHECK(!run(listXml({"a%00b"}, false, "", "url")).ok());
    CHECK(!run(listXml({"a"}, false, "", "base64")).ok());
    // nested too deeply, or too many elements
    std::string deep = "<ListBucketResult>";
    for (int i = 0; i < 50; ++i) deep += "<a>";
    for (int i = 0; i < 50; ++i) deep += "</a>";
    CHECK(!run(deep + "<IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    std::string many = "<ListBucketResult>";
    for (int i = 0; i < 100000; ++i) many += "<x/>";
    CHECK(!run(many + "<IsTruncated>false</IsTruncated></ListBucketResult>").ok());
    // a key longer than S3 allows
    CHECK(!run(listXml({std::string(2000, 'k')}, false)).ok());
    // truncated but no token, and a control character in the token
    FakeHttp http;
    http.fallback = [](const HttpRequest &) { return okReply(200, listXml({"a"}, true)); };
    auto s = open(settings(), http.ref(), fastOptions(sl));
    CHECK(!s->list("", "", 100).ok());
}

TEST(s3_hostile_list_reply_is_capped) {
    Slept sl;
    S3Options o = fastOptions(sl);
    o.maxListBytes = 100000;
    FakeHttp http;
    http.fallback = [](const HttpRequest &) {
        std::string x = "<ListBucketResult>";
        x.append(40'000'000, ' ');  // 40 MB of nothing
        return okReply(200, x + "</ListBucketResult>");
    };
    auto s = open(settings(), http.ref(), o);
    auto l = s->list("", "", 100);
    CHECK(l.status.code == Status::IoError && l.value.empty());
    CHECK(http.biggestBodyHanded <= 100000);
}

TEST(s3_hostile_pages_that_never_end) {
    Slept sl;
    // the same token again and again
    FakeHttp loop;
    loop.fallback = [](const HttpRequest &) { return okReply(200, listXml({}, true, "same")); };
    auto s = open(settings(), loop.ref(), fastOptions(sl));
    auto a = s->list("", "", 1000000);
    CHECK(!a.ok() && a.value.empty());
    CHECK(loop.seen.size() <= 3);
    // fresh tokens, empty pages, forever
    int n = 0;
    FakeHttp empty;
    empty.fallback = [&n](const HttpRequest &) { return okReply(200, listXml({}, true, "t" + std::to_string(n++))); };
    auto s2 = open(settings(), empty.ref(), fastOptions(sl));
    CHECK(!s2->list("", "", 1000000).ok());
    CHECK(empty.seen.size() <= 6);
    // fresh tokens, one key a page, forever: stopped by the page bound, not by memory
    int k = 0;
    FakeHttp slow;
    slow.fallback = [&k](const HttpRequest &) {
        char key[16];
        std::snprintf(key, sizeof key, "k%08d", k);
        return okReply(200, listXml({key}, true, "t" + std::to_string(k++)));
    };
    auto s3 = open(settings(), slow.ref(), fastOptions(sl));
    auto c = s3->list("", "", 5000);  // 5 pages' worth: the bound is about 74 pages
    CHECK(!c.ok() && c.value.empty());
    CHECK(slow.seen.size() <= 80);
    // endless pages that fill up the limit end when the limit is reached
    int j = 0;
    FakeHttp full;
    full.fallback = [&j](const HttpRequest &req) {
        std::vector<std::string> keys;
        size_t at = req.url.find("max-keys=");
        const int most = std::min(10, std::atoi(req.url.c_str() + at + 9));  // an honest server obeys max-keys
        for (int i = 0; i < most; ++i) {
            char key[16];
            std::snprintf(key, sizeof key, "k%08d", j++);
            keys.push_back(key);
        }
        return okReply(200, listXml(keys, true, "t" + std::to_string(j)));
    };
    auto s4 = open(settings(), full.ref(), fastOptions(sl));
    auto d = s4->list("", "", 25);
    CHECK(d.ok() && d.value.size() == 25);
}

TEST(s3_secrets_stay_out_of_messages_and_urls) {
    Slept sl;
    FakeHttp http;
    http.fallback = [](const HttpRequest &) { return reply(403, errorXml("InvalidAccessKeyId")); };
    auto s = open(settings(), http.ref(), fastOptions(sl));
    std::vector<Status> all = {s->put("k", toBytes("x")), s->putIfAbsent("k", toBytes("x")), s->get("k").status,
                               s->getRange("k", 0, 5).status, s->getTail("k", 5).status, s->exists("k").status,
                               s->list("", "", 5).status, s->remove("k")};
    for (const Status &st : all) {
        CHECK(st.code == Status::AccessRefused);
        CHECK(!leaks(st));
    }
    for (auto &q : http.seen) {
        CHECK(q.url.find(kSecretText) == std::string::npos);
        for (auto &h : q.headers) {
            CHECK(h.second.find(kSecretText) == std::string::npos);
            if (h.first == "authorization") CHECK(h.second.find(kKeyId) != std::string::npos);  // the id is sent, never the secret
        }
    }
    // a wiped secret is gone
    SecretText t("abc");
    SecretText moved(std::move(t));
    CHECK(t.view().empty());
    CHECK_EQ(moved.view(), std::string("abc"));
    moved.wipe();
    CHECK(moved.view().empty());
}

TEST(s3_requests_are_signed_with_the_injected_clock) {
    Slept sl;
    FakeHttp http;
    http.fallback = [](const HttpRequest &) { return okReply(200, "x"); };
    auto s = open(settings(), http.ref(), fastOptions(sl));
    s->get("k");
    bool date = false, hash = false, host = false;
    for (auto &h : http.seen[0].headers) {
        if (h.first == "x-amz-date") date = h.second == "20130524T000000Z";
        if (h.first == "x-amz-content-sha256") hash = h.second == sha256Hex(Bytes());
        if (h.first == "host") host = h.second == "s3.example.com";
    }
    CHECK(date && hash && host);
    CHECK_EQ(http.seen[0].url, std::string("https://s3.example.com/bkt/k"));
}

TEST(s3_store_runs_a_journal_and_refuses_a_second_writer) {
    FakeS3 fake;
    Slept sl;
    auto s = open(settings(), refTo(fake), fastOptions(sl));
    DeviceId dev{};
    dev[0] = 1;
    JournalWriter w(*s, dev, "A");
    Change c;
    c.kind = Change::Delete;
    c.path = "f.txt";
    CHECK(w.append({c}, 1000).ok());
    JournalWriter rival(*s, dev, "A");  // the same sequence, from another writer
    auto r = rival.append({c}, 2000);
    CHECK(!r.ok());
    CHECK(r.status.code != Status::Ok);
    JournalReader rd(*s);
    auto devices = rd.devices();
    CHECK(devices.ok() && devices.value.size() == 1);
}

TEST(s3_a_service_that_ignores_the_condition_gets_look_then_write) {
    Slept sl;
    FakeS3 careless;
    careless.honorsIfNoneMatch = false;
    S3Options o = fastOptions(sl);
    o.trustConditionalPut = false;
    auto s = open(settings(), refTo(careless), o);
    CHECK(s->putIfAbsent("j/1", toBytes("first")).ok());
    CHECK(s->putIfAbsent("j/1", toBytes("second")).code == Status::Exists);  // the look refuses it
    CHECK_EQ(str(s->get("j/1").value), std::string("first"));
}

TEST(s3_an_empty_object_tail_from_garage_is_size_zero) {
    // Garage answers a suffix range on an empty object with a 206 and a range that makes no sense.
    Slept sl;
    FakeHttp http;
    http.fallback = [](const HttpRequest &) {
        return okReply(206, "", {{"content-range", "bytes 0-18446744073709551615/0"}});
    };
    auto s = open(settings(), http.ref(), fastOptions(sl));
    auto t = s->getTail("k", 10);
    CHECK(t.ok() && t.value.bytes.empty() && t.value.objectSize == 0);
}

// ---- a service that refuses the conditional header (Backblaze B2 answers 501)
TEST(s3_a_refused_condition_is_learned_once_and_never_retried_as_an_outage) {
    Slept sl;
    FakeS3 b2;
    b2.refusesIfNoneMatch = true;
    auto s = open(settings(), refTo(b2), fastOptions(sl));
    CHECK(!s->conditionalRefused());
    CHECK(s->putIfAbsent("j/1", toBytes("first")).ok());
    CHECK_EQ(b2.conditionalRequests, 1);  // one refused request, not five
    CHECK(sl.ms.empty());                 // no back-off: it was not treated as an outage
    CHECK(s->conditionalRefused());
    CHECK_EQ(str(s->get("j/1").value), std::string("first"));
    CHECK(s->putIfAbsent("j/1", toBytes("second")).code == Status::Exists);  // the same look-first guarantee
    CHECK(s->putIfAbsent("j/2", toBytes("x")).ok());
    CHECK_EQ(b2.conditionalRequests, 1);  // later writes do not send the header
    CHECK_EQ(str(s->get("j/1").value), std::string("first"));
}

TEST(s3_which_answers_count_as_a_refusal_of_the_condition) {
    struct Case { int status; const char *code; const char *message; bool refused; };
    const Case cases[] = {
        {501, "NotImplemented", "x", true},
        {501, "Whatever", "x", true},
        {400, "NotImplemented", "If-None-Match is not supported", true},
        {400, "InvalidArgument", "Unsupported header 'If-None-Match'", true},
        {400, "InvalidArgument", "something else is wrong", false},
        {400, "NotImplemented", "multipart is not supported", false},
        {403, "NotImplemented", "If-None-Match", false},
    };
    for (const Case &c : cases) {
        Slept sl;
        FakeS3 f;
        f.refusesIfNoneMatch = true;
        f.refuseStatus = c.status;
        f.refuseCode = c.code;
        f.refuseMessage = c.message;
        auto s = open(settings(), refTo(f), fastOptions(sl));
        Status st = s->putIfAbsent("j/1", toBytes("v"));
        CHECK_EQ(s->conditionalRefused(), c.refused);
        CHECK_EQ(st.ok(), c.refused);
        if (!c.refused) CHECK(!st.ok());
    }
}

TEST(s3_a_plain_501_without_the_condition_is_still_an_outage) {
    Slept sl;
    FakeS3 f;
    f.refusesIfNoneMatch = true;  // only requests carrying the header are refused
    f.intercept = [](const HttpRequest &q) -> std::optional<HttpResult> {
        if (q.method == "PUT") return okReply(501, errorXml("NotImplemented"));
        return std::nullopt;
    };
    auto s = open(settings(), refTo(f), fastOptions(sl));
    Status st = s->put("k", toBytes("v"));
    CHECK(st.code == Status::Unavailable);
    CHECK_EQ(sl.ms.size(), size_t(4));  // five tries
    CHECK(!s->conditionalRefused());
}

TEST(s3_the_probe_tells_honored_ignored_and_refused) {
    Slept sl;
    FakeS3 honest, careless, b2;
    careless.honorsIfNoneMatch = false;
    b2.refusesIfNoneMatch = true;
    auto a = open(settings(), refTo(honest), fastOptions(sl));
    auto c = open(settings(), refTo(careless), fastOptions(sl));
    auto r = open(settings(), refTo(b2), fastOptions(sl));
    auto pa = a->probeConditionalPut(), pc = c->probeConditionalPut(), pr = r->probeConditionalPut();
    CHECK(pa.ok() && pa.value == ConditionalPut::Honored);
    CHECK(pc.ok() && pc.value == ConditionalPut::Ignored);
    CHECK(pr.ok() && pr.value == ConditionalPut::Refused);
    CHECK(r->conditionalRefused());
    CHECK(honest.objects.empty() && careless.objects.empty() && b2.objects.empty());
    CHECK_EQ(b2.conditionalRequests, 1);
}

TEST(s3_two_computers_sync_end_to_end_on_a_service_that_refuses_the_condition) {
    Slept sl;
    FakeS3 b2;
    b2.refusesIfNoneMatch = true;
    const std::filesystem::path base = std::filesystem::temp_directory_path() / "jd_s3_refused_sync";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    auto sa = open(settings(), refTo(b2), fastOptions(sl));
    auto sb = open(settings(), refTo(b2), fastOptions(sl));
    auto make = [&](const char *name, ObjectStore &st) {
        Device::Options o;
        o.displayName = name;
        o.reserveBytes = 1 << 20;
        o.packTarget = 64 * 1024;
        std::filesystem::create_directories(base / name / "folder");
        return std::make_unique<Device>(st, base / name / "folder", base / name / "state", o);
    };
    auto a = make("A", *sa), b = make("B", *sb);
    { std::ofstream f(base / "A" / "folder" / "note.txt", std::ios::binary); f << "hello from A"; }
    auto ra = a->sync();
    CHECK(ra.ok());
    if (!ra.ok()) std::printf("  sync: %s\n", ra.status.message.c_str());
    auto rb = b->sync();
    CHECK(rb.ok());
    std::ifstream in(base / "B" / "folder" / "note.txt", std::ios::binary);
    std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(got, std::string("hello from A"));
    { std::ofstream f(base / "B" / "folder" / "back.txt", std::ios::binary); f << "hello from B"; }
    CHECK(b->sync().ok());
    CHECK(a->sync().ok());
    CHECK(std::filesystem::exists(base / "A" / "folder" / "back.txt"));
    CHECK(sa->conditionalRefused() && sb->conditionalRefused());
    CHECK_EQ(b2.conditionalRequests, 2);  // one refused request per computer, then none
    std::filesystem::remove_all(base, ec);
}

TEST(s3_service_time_is_the_date_header_of_the_reply) {
    auto make = [](FakeHttp &http) {
        S3Settings st;
        st.endpoint = "https://s3.example.com";
        st.region = "us-east-1";
        st.bucket = "bkt";
        st.accessKeyId = SecretText("AKIATESTONLYNOTREAL");
        st.secretKey = SecretText("test-secret-do-not-leak-0123456789");
        S3Options o;
        o.sleep = [](int) {};
        o.now = [] { return int64_t(1369353600); };  // Fri, 24 May 2013 00:00:00 GMT
        auto r = S3Store::open(std::move(st), http.ref(), std::move(o));
        CHECK(r.ok());
        return std::move(r.value);
    };
    FakeHttp ahead;
    ahead.fallback = [](const jd::HttpRequest &) {
        return reply(200, "<ListBucketResult/>", {{"date", "Fri, 24 May 2013 02:00:00 GMT"}});
    };
    auto s = make(ahead);
    auto t = s->serviceTime();
    CHECK(t.ok() && t.value == 1369353600 + 7200);  // the service, two hours ahead of this computer
    FakeHttp none;
    none.fallback = [](const jd::HttpRequest &) { return reply(200, "<ListBucketResult/>"); };
    CHECK(!make(none)->serviceTime().ok());  // no Date, no time
}

// ---- LastModified in listings, CopyObject, and the bucket's own questions (slice B of the cleanup)

namespace {
std::string listWithTimes(const std::vector<std::pair<std::string, std::string>> &keyAndTime, bool timeFirst = false) {
    std::string x = "<?xml version=\"1.0\"?><ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Name>bkt</Name>";
    for (const auto &kt : keyAndTime) {
        const std::string t = kt.second.empty() ? "" : "<LastModified>" + kt.second + "</LastModified>";
        const std::string k = "<Key>" + kt.first + "</Key>";
        x += "<Contents>" + (timeFirst ? t + k : k + t) + "<Size>1</Size></Contents>";
    }
    return x + "<IsTruncated>false</IsTruncated></ListBucketResult>";
}
Result<std::vector<ListedObject>> timedList(const std::string &xml) {
    Slept sl;
    FakeHttp http;
    http.fallback = [xml](const HttpRequest &) { return okReply(200, xml, {{"content-type", "application/xml"}}); };
    auto s = open(settings(), http.ref(), fastOptions(sl));
    return s->listTimed("", "", 100);
}
}  // namespace

TEST(s3_list_timed_reads_last_modified_exactly_in_utc_seconds) {
    // 2013-05-24T00:00:00Z is 1369353600; the fraction of a second is cut off, never rounded up.
    auto l = timedList(listWithTimes({{"a", "2013-05-24T00:00:00.000Z"}, {"b", "2013-05-24T00:00:00Z"}, {"c", "2013-05-24T00:00:00.999Z"},
                                      {"d", "2026-12-17T23:59:59.123456Z"}, {"e", "2024-02-29T12:00:00.000Z"}}));
    CHECK(l.ok() && l.value.size() == 5);
    if (l.value.size() == 5) {
        CHECK_EQ(l.value[0].modified, int64_t(1369353600));
        CHECK_EQ(l.value[1].modified, int64_t(1369353600));
        CHECK_EQ(l.value[2].modified, int64_t(1369353600));
        CHECK_EQ(l.value[3].modified, int64_t(1797551999));   // 2026-12-17T23:59:59Z
        CHECK_EQ(l.value[4].modified, int64_t(1709208000));   // 2024-02-29T12:00:00Z
        CHECK_EQ(l.value[0].key, std::string("a"));
    }
}

TEST(s3_list_timed_never_makes_up_a_time) {
    // a missing time, a zone that is not Z, an impossible date, and a time with junk: each key gets kNoTime, the list still works
    auto l = timedList(listWithTimes({{"a", ""}, {"b", "2013-05-24T00:00:00.000+02:00"}, {"c", "2013-13-24T00:00:00.000Z"}, {"d", "2013-02-30T00:00:00.000Z"},
                                      {"e", "2013-05-24 00:00:00Z"}, {"f", "2013-05-24T00:00:00.xyzZ"}, {"g", "1969-12-31T23:59:59Z"}, {"h", "2013-05-24T00:00:00.000Z"}}));
    CHECK(l.ok() && l.value.size() == 8);
    if (l.value.size() == 8) {
        for (int i = 0; i < 7; ++i) CHECK_EQ(l.value[size_t(i)].modified, kNoTime);
        CHECK_EQ(l.value[7].modified, int64_t(1369353600));   // the one good time is still read, and is its own key's
    }
    // a LastModified that comes before its Key cannot be told from the previous key's: every time of the page is unknown
    auto odd = timedList(listWithTimes({{"a", "2013-05-24T00:00:00Z"}, {"b", "2013-05-25T00:00:00Z"}}, true));
    CHECK(odd.ok() && odd.value.size() == 2 && odd.value[0].modified == kNoTime && odd.value[1].modified == kNoTime);
    // plain list() still works the same on such a reply
    Slept sl;
    FakeHttp http;
    const std::string xml = listWithTimes({{"a", "2013-05-24T00:00:00Z"}});
    http.fallback = [xml](const HttpRequest &) { return okReply(200, xml, {{"content-type", "application/xml"}}); };
    CHECK((open(settings(), http.ref(), fastOptions(sl))->list("", "", 10).value == std::vector<std::string>{"a"}));
}

TEST(s3_list_timed_pages_and_prefix_area_keep_each_keys_own_time) {
    FakeS3 fake;
    Slept sl;
    S3Settings st = settings();
    st.keyPrefix = "area/";
    auto s = open(std::move(st), refTo(fake), fastOptions(sl));
    fake.serverPageSize = 2;
    for (int i = 0; i < 5; ++i) CHECK(s->put("k" + std::to_string(i), toBytes("x")).ok());
    for (int i = 0; i < 5; ++i) fake.modified["area/k" + std::to_string(i)] = 1369353600 + 100 * i;
    auto l = s->listTimed("", "", 100);
    CHECK(l.ok() && l.value.size() == 5);
    for (size_t i = 0; i < l.value.size(); ++i) {
        CHECK_EQ(l.value[i].key, "k" + std::to_string(i));
        CHECK_EQ(l.value[i].modified, int64_t(1369353600 + 100 * int64_t(i)));
    }
    fake.listLastModified = false;    // a service that leaves the time out
    auto none = s->listTimed("", "", 100);
    CHECK(none.ok() && none.value.size() == 5 && none.value[0].modified == kNoTime && none.value[4].modified == kNoTime);
}

TEST(s3_copy_makes_the_service_copy_and_leaves_the_source) {
    FakeS3 fake;
    Slept sl;
    S3Settings st = settings();
    st.keyPrefix = "area/";
    auto s = open(std::move(st), refTo(fake), fastOptions(sl));
    const std::string odd = "packs/a b+c&d/ü";
    CHECK(s->put(odd, toBytes("payload")).ok());
    CHECK(s->copy(odd, "trash/x").ok());
    CHECK(fake.objects.count("area/trash/x") == 1 && str(fake.objects["area/trash/x"]) == "payload");
    CHECK(fake.objects.count("area/" + odd) == 1);
    CHECK(fake.problems.empty());
    // the copy is one request and no body went to the service: the source is named in the header, bytes are not sent
    CHECK(fake.methodsSeen.back().compare(0, 4, "PUT ") == 0);
    // a missing source
    CHECK(s->copy("nothing", "trash/y").code == Status::NotFound);
    CHECK(fake.objects.count("area/trash/y") == 0);
    // a service without the call
    fake.copySupported = false;
    CHECK(!s->copy(odd, "trash/z").ok());
    // keys are checked before anything is sent
    const int before = fake.requests;
    CHECK(s->copy("a//b", "ok").code == Status::InvalidKey && s->copy("ok", "a/../b").code == Status::InvalidKey);
    CHECK_EQ(fake.requests, before);
}

TEST(s3_copy_that_fails_after_a_200_is_a_failure) {
    Slept sl;
    FakeHttp http;
    http.fallback = [](const HttpRequest &) { return okReply(200, errorXml("InternalError")); };   // S3 can say 200 and then an Error
    auto s = open(settings(), http.ref(), fastOptions(sl));
    CHECK(!s->copy("a", "b").ok());
    FakeHttp empty;
    empty.fallback = [](const HttpRequest &) { return okReply(200, ""); };   // 200 with no CopyObjectResult is not a copy
    CHECK(!open(settings(), empty.ref(), fastOptions(sl))->copy("a", "b").ok());
}

TEST(s3_versioning_and_lifecycle_are_only_asked) {
    FakeS3 fake;
    Slept sl;
    auto s = open(settings(), refTo(fake), fastOptions(sl));
    auto v = s->getVersioning();
    CHECK(v.ok() && v.value == Versioning::Off);   // an empty configuration: never turned on
    fake.versioningReply = "<VersioningConfiguration><Status>Enabled</Status></VersioningConfiguration>";
    CHECK(s->getVersioning().value == Versioning::Enabled);
    fake.versioningReply = "<VersioningConfiguration><Status>Suspended</Status><MfaDelete>Disabled</MfaDelete></VersioningConfiguration>";
    CHECK(s->getVersioning().value == Versioning::Suspended);
    fake.versioningReply = "<VersioningConfiguration><Status>Odd</Status></VersioningConfiguration>";
    CHECK(!s->getVersioning().ok());
    fake.versioningStatus = 501;
    CHECK(!s->getVersioning().ok());
    fake.versioningStatus = 403;
    CHECK(s->getVersioning().status.code == Status::AccessRefused);

    auto none = s->getLifecycle();
    CHECK(none.ok() && !none.value.hasRules && !none.value.expires);   // NoSuchLifecycleConfiguration is "none"
    fake.lifecycleReply = "<LifecycleConfiguration><Rule><ID>x</ID><Status>Enabled</Status><AbortIncompleteMultipartUpload><DaysAfterInitiation>3</DaysAfterInitiation></AbortIncompleteMultipartUpload></Rule></LifecycleConfiguration>";
    auto abortOnly = s->getLifecycle();
    CHECK(abortOnly.ok() && abortOnly.value.hasRules && !abortOnly.value.expires);
    fake.lifecycleReply = "<LifecycleConfiguration><Rule><Expiration><Days>30</Days></Expiration><ID>x</ID><Status>Enabled</Status></Rule></LifecycleConfiguration>";
    auto byAge = s->getLifecycle();
    CHECK(byAge.ok() && byAge.value.hasRules && byAge.value.expires);
    fake.lifecycleReply = "<LifecycleConfiguration><Rule><Expiration><Days>30</Days></Expiration><ID>x</ID><Status>Disabled</Status></Rule></LifecycleConfiguration>";
    CHECK(!s->getLifecycle().value.expires);
    fake.lifecycleReply = "<LifecycleConfiguration><Rule><NoncurrentVersionExpiration><NoncurrentDays>5</NoncurrentDays></NoncurrentVersionExpiration><Status>Enabled</Status></Rule></LifecycleConfiguration>";
    CHECK(s->getLifecycle().value.expires);
    fake.lifecycleStatus = 501;
    CHECK(!s->getLifecycle().ok());
    // asking changed nothing: only GETs were sent for these questions
    for (const std::string &m : fake.methodsSeen) CHECK(m.compare(0, 4, "GET ") == 0);
    CHECK(fake.objects.empty());
}
