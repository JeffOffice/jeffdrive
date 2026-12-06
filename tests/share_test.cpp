// Share links, with no network: an honest in-memory S3 holds the objects, and every "now" is passed in. Keys in the
// bucket are hostile input, so the parsing is tried with a table of keys that are almost right.
#include <filesystem>
#include <fstream>
#include "check.h"
#include "fakehttp.h"
#include "platform.h"
#include <new>
#include "share.h"

using namespace jd;
using namespace jdtest;
namespace fs = std::filesystem;

namespace {

constexpr size_t kMiB = size_t(1) << 20;
constexpr int64_t kNow = 2000000000;
const std::string kId = "0123456789abcdef0123456789abcdef";

S3Store &shareStore(FakeS3 &fake, std::unique_ptr<S3Store> &holder) {
    S3Settings s;
    s.endpoint = "https://s3.example.com";
    s.region = "us-east-1";
    s.bucket = "bkt";
    s.accessKeyId = SecretText("AKIAIOSFODNN7EXAMPLE");
    s.secretKey = SecretText("wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY");
    S3Options o;
    o.sleep = [](int) {};
    o.now = [] { return int64_t(1369353600); };
    auto r = S3Store::open(std::move(s), refTo(fake), o);
    CHECK(r.ok());
    holder = std::move(r.value);
    return *holder;
}

fs::path shareDir(const std::string &name) {
    static int counter = 0;
    const fs::path d = fs::path(JD_TEST_TMP) / (name + "_" + std::to_string(++counter));
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}
void writeFile(const fs::path &p, const std::string &text) {
    OFile o(p, std::ios::binary | std::ios::trunc);
    o << text;
}
std::string keyAt(int64_t expiry, const std::string &name = "a.txt", const std::string &id = kId) {
    char b[16];
    std::snprintf(b, sizeof b, "%010lld", static_cast<long long>(expiry));
    return std::string("shared/") + b + "-" + id + "/" + name;
}
size_t countSharedObjects(FakeS3 &f) {
    size_t n = 0;
    for (auto &o : f.objects) if (o.first.compare(0, 7, "shared/") == 0) ++n;
    return n;
}

ShareClock clk(int64_t t, int64_t offset = 0) {
    ShareClock c;
    c.local = t;
    c.offset = offset;
    return c;
}
// The calls with the clock the tests control: the time they pass in, and the same time again after an upload.
Result<ShareMade> make(S3Store &st, const std::string &path, int64_t life, int64_t now, ShareHooks h = {}) {
    if (!h.localNow) h.localNow = [now] { return now; };
    return createShare(st, path, life, clk(now), h);
}
Result<std::string> link(S3Store &st, const std::string &key, int64_t now) { return shareLink(st, key, clk(now)); }
Result<SweepCounts> sweep(S3Store &st, int64_t now, size_t maxWork = 500) { return sweepShares(st, clk(now), maxWork); }

}  // namespace

TEST(shareRoundTrip) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_round");
    writeFile(d / "report.txt", "hello share");
    auto made = make(st, (d / "report.txt").u8string(), 3600, kNow);
    CHECK(made.ok());
    CHECK_EQ(made.value.expiry, kNow + 3600);
    Share parsed;
    CHECK(parseShareKey(made.value.key, parsed));
    CHECK_EQ(parsed.name, std::string("report.txt"));
    CHECK_EQ(parsed.expiry, kNow + 3600);
    CHECK_EQ(parsed.id.size(), size_t(32));
    CHECK(made.value.key.find(d.u8string()) == std::string::npos);  // the drive path is never put in the bucket
    CHECK(made.value.link.find("report.txt") != std::string::npos);
    CHECK(made.value.link.find("X-Amz-Expires=3600") != std::string::npos);
    CHECK(fake.objects[made.value.key] == toBytes("hello share"));
    CHECK_EQ(fake.objects.size(), size_t(1));  // no other record anywhere

    auto list = listShares(st);
    CHECK(list.ok() && list.value.shares.size() == 1 && list.value.skipped == 0);
    if (list.value.shares.size() == 1) CHECK_EQ(list.value.shares[0].key, made.value.key);

    auto lk = link(st, made.value.key, kNow + 3000);
    CHECK(lk.ok());
    CHECK(lk.value.find("X-Amz-Expires=600") != std::string::npos);
    CHECK_EQ(link(st, made.value.key, kNow + 3600).status.code, Status::BadArgument);  // none remains

    CHECK(stopShare(st, made.value.key).ok());
    CHECK_EQ(countSharedObjects(fake), size_t(0));
    CHECK_EQ(link(st, made.value.key, kNow).status.code, Status::NotFound);
    CHECK(fake.problems.empty());
}

TEST(shareLifetimeBounds) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_bounds");
    writeFile(d / "f", "x");
    const std::string f = (d / "f").u8string();
    CHECK_EQ(make(st, f, 0, kNow).status.code, Status::BadArgument);
    CHECK_EQ(make(st, f, -5, kNow).status.code, Status::BadArgument);
    CHECK_EQ(make(st, f, 604801, kNow).status.code, Status::BadArgument);
    CHECK_EQ(fake.requests, 0);
    auto one = make(st, f, 1, kNow);
    auto max = make(st, f, 604800, kNow);
    CHECK(one.ok() && max.ok());
    CHECK_EQ(one.value.expiry, kNow + 1);
    CHECK_EQ(max.value.expiry, kNow + 604800);
    CHECK(max.value.link.find("X-Amz-Expires=604800") != std::string::npos);
    // A link made later never outlasts the share, nor the 7 days.
    auto l = link(st, max.value.key, kNow - 100000);
    CHECK(l.ok());
    CHECK(l.value.find("X-Amz-Expires=604800") != std::string::npos);
}

TEST(shareKeyParsingIsStrict) {
    Share s;
    CHECK(parseShareKey(keyAt(1700000000), s));
    CHECK_EQ(s.expiry, int64_t(1700000000));
    CHECK(parseShareKey(keyAt(5, "a b.tar.gz"), s));  // leading zeros are digits too
    CHECK_EQ(s.expiry, int64_t(5));
    CHECK(parseShareKey(keyAt(1700000000, std::string(255, 'n')), s));
    const std::string good = keyAt(1700000000);
    const std::vector<std::string> bad = {
        "",
        "shared/",
        "journal/0000000001/x",
        "Shared/" + good.substr(7),
        "shared/170000000-" + kId + "/a",                  // 9 digits
        "shared/17000000000-" + kId + "/a",                // 11 digits
        "shared/17000000x0-" + kId + "/a",
        "shared/1700000000_" + kId + "/a",
        "shared/1700000000-" + kId.substr(1) + "/a",        // 31 hex
        "shared/1700000000-" + kId + "0/a",                 // 33 hex
        "shared/1700000000-0123456789ABCDEF0123456789abcdef/a",  // uppercase
        "shared/1700000000-0123456789abcdeg0123456789abcdef/a",
        "shared/1700000000-" + kId + "/",                   // empty name
        "shared/1700000000-" + kId,                         // no name part
        "shared/1700000000-" + kId + "/a/b",                // extra path part
        "shared/1700000000-" + kId + "/a/",
        "shared/1700000000-" + kId + "//a",
        "shared/1700000000-" + kId + "/.",
        "shared/1700000000-" + kId + "/..",
        "shared/x/1700000000-" + kId + "/a",
        "shared/1700000000-" + kId + "/" + std::string(256, 'n'),  // 256 bytes
        "shared/1700000000-" + kId + "/" + std::string(300, 'n'),
        "shared/1700000000-" + kId + "/a" + std::string(1, '\0') + "b",
        "shared/1700000000-" + kId + "/a\nb",
        "shared/1700000000-" + kId + "/a\x7f",
        "shared/1700000000-" + kId + "/\xff\xfe",           // not UTF-8
        "shared/1700000000-" + kId + "/\xc0\xaf",           // overlong
        "shared/1700000000-" + kId + "/\xe2\x82",           // cut short
        "shared/ 1700000000-" + kId + "/a",
        "shared/-1700000000-" + kId + "/a",
    };
    for (const std::string &k : bad) {
        if (parseShareKey(k, s)) fail(__FILE__, __LINE__, "a hostile key was accepted: " + k.substr(0, 80));
    }
    CHECK(shareNameOk("ünïcode ✓.txt"));
    CHECK(!shareNameOk(""));
    CHECK(!shareNameOk("a/b"));
}

TEST(shareListSkipsHostileKeysAndPages) {
    FakeS3 fake;
    fake.serverPageSize = 3;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    for (int i = 0; i < 10; ++i) fake.objects[keyAt(kNow + i, "f" + std::to_string(i))] = toBytes("x");
    fake.objects["shared/junk"] = toBytes("x");
    fake.objects["shared/1700000000-" + kId + "/a/b"] = toBytes("x");
    fake.objects["shared/1700000000-" + kId + "/.."] = toBytes("x");
    fake.objects["journal/aa/1"] = toBytes("x");
    auto list = listShares(st);
    CHECK(list.ok());
    CHECK_EQ(list.value.shares.size(), size_t(10));
    CHECK_EQ(list.value.skipped, size_t(3));
    CHECK(!list.value.truncated);
    auto few = listShares(st, 4);
    CHECK(few.ok());
    CHECK_EQ(few.value.shares.size(), size_t(4));
    CHECK(few.value.truncated);
}

TEST(shareStopRefusesOtherKeys) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    fake.objects["journal/aa/00000001"] = toBytes("j");
    fake.objects["shared/junk"] = toBytes("j");
    const size_t before = fake.methodsSeen.size();
    CHECK_EQ(stopShare(st, "journal/aa/00000001").code, Status::BadArgument);
    CHECK_EQ(stopShare(st, "shared/junk").code, Status::BadArgument);
    CHECK_EQ(stopShare(st, "shared/../journal/aa/00000001").code, Status::BadArgument);
    CHECK_EQ(stopShare(st, "").code, Status::BadArgument);
    CHECK_EQ(fake.methodsSeen.size(), before);  // refused before any request
    CHECK_EQ(fake.objects.size(), size_t(2));
    
}

TEST(shareSweepKeepsWhatCouldStillWork) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    fake.objects[keyAt(kNow + 1000, "future")] = toBytes("x");
    fake.objects[keyAt(kNow - 59 * 60, "recent")] = toBytes("x");
    fake.objects[keyAt(kNow - 3600, "edge")] = toBytes("x");          // exactly an hour: kept
    fake.objects[keyAt(kNow - 61 * 60, "old")] = toBytes("x");
    fake.objects[keyAt(kNow - 100000, "older", "ffffffffffffffffffffffffffffffff")] = toBytes("x");
    fake.objects["shared/junk"] = toBytes("x");
    fake.objects["journal/aa/1"] = toBytes("x");
    auto r = sweep(st, kNow);
    CHECK(r.ok());
    CHECK_EQ(r.value.removed, size_t(2));
    CHECK(!r.value.more);
    CHECK(fake.objects.count(keyAt(kNow + 1000, "future")));
    CHECK(fake.objects.count(keyAt(kNow - 59 * 60, "recent")));
    CHECK(fake.objects.count(keyAt(kNow - 3600, "edge")));
    CHECK(!fake.objects.count(keyAt(kNow - 61 * 60, "old")));
    CHECK(fake.objects.count("shared/junk") && fake.objects.count("journal/aa/1"));
}

TEST(shareSweepAbortsOldUnfinishedUploadsOnly) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const std::string live = keyAt(kNow + 500, "live"), recent = keyAt(kNow - 59 * 60, "recent"), old = keyAt(kNow - 61 * 60, "old");
    for (const std::string &k : {live, recent, old, std::string("shared/junk"), std::string("journal/aa/big")})
        CHECK(st.startUpload(k).ok());
    auto r = sweep(st, kNow);
    CHECK(r.ok());
    CHECK_EQ(r.value.abortedUploads, size_t(1));
    CHECK_EQ(r.value.removed, size_t(0));
    auto open = st.listUnfinished("", 50);
    CHECK(open.ok());
    CHECK_EQ(open.value.size(), size_t(4));
    for (const auto &u : open.value) CHECK(u.key != old);
}

TEST(shareSweepWorkIsBounded) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    for (int i = 0; i < 5; ++i) fake.objects[keyAt(kNow - 100000 + i, "f" + std::to_string(i))] = toBytes("x");
    auto r = sweep(st, kNow, 2);
    CHECK(r.ok());
    CHECK_EQ(r.value.removed, size_t(2));
    CHECK(r.value.more);
    CHECK_EQ(countSharedObjects(fake), size_t(3));
    auto r2 = sweep(st, kNow, 10);
    CHECK_EQ(r2.value.removed, size_t(3));
    CHECK(!r2.value.more);
}

TEST(shareFileChangedWhileSharingLeavesNothing) {
    for (int big = 0; big < 2; ++big) {
        for (int how = 0; how < 2; ++how) {  // 0: bytes appended, 1: only the modification time moved
            FakeS3 fake;
            std::unique_ptr<S3Store> h;
            S3Store &st = shareStore(fake, h);
            const fs::path d = shareDir("share_changed");
            const fs::path f = d / "doc.bin";
            writeFile(f, std::string(big ? 6 * kMiB : 100, 'a'));
            bool touched = false;
            fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
                if (req.method == "PUT" && !touched) {
                    touched = true;
                    if (how == 0) {
                        OFile o(f, std::ios::binary | std::ios::app);
                        o << "more";
                    } else {
                        fs::last_write_time(f, fs::last_write_time(f) + std::chrono::seconds(10));
                    }
                }
                return std::nullopt;
            };
            auto made = make(st, f.u8string(), 600, kNow);
            CHECK(touched);
            CHECK(!made.ok());
            CHECK(made.status.message.find("changed while it was being shared") != std::string::npos);
            CHECK_EQ(countSharedObjects(fake), size_t(0));
            CHECK(fake.uploads.empty());
        }
    }
}

TEST(shareBigFileGoesUpInParts) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_big");
    const fs::path f = d / "big.bin";
    std::string text(11 * kMiB, 'q');
    text[5 * kMiB + 7] = 'Z';
    writeFile(f, text);
    size_t biggest = 0;
    fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
        biggest = std::max(biggest, req.payload().size());
        return std::nullopt;
    };
    auto made = make(st, f.u8string(), 600, kNow);
    CHECK(made.ok());
    CHECK_EQ(fake.partsReceived.size(), size_t(3));
    CHECK(biggest <= 5 * kMiB);  // one part at a time, never the whole file
    CHECK(fake.objects[made.value.key] == toBytes(text));
    CHECK(fake.uploads.empty());
    // A file at the single-put limit goes up in one request.
    FakeS3 fake2;
    std::unique_ptr<S3Store> h2;
    S3Store &st2 = shareStore(fake2, h2);
    writeFile(f, std::string(5 * kMiB, 'r'));
    CHECK(make(st2, f.u8string(), 600, kNow).ok());
    CHECK(fake2.partsReceived.empty());
}

TEST(shareFailedUploadLeavesNothing) {
    const fs::path d = shareDir("share_fail");
    const fs::path f = d / "big.bin";
    writeFile(f, std::string(11 * kMiB, 'q'));
    {  // a part refused
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT" && req.url.find("partNumber=2") != std::string::npos)
                return okReply(403, errorXml("AccessDenied"));
            return std::nullopt;
        };
        auto made = make(st, f.u8string(), 600, kNow);
        CHECK(!made.ok());
        CHECK(fake.uploads.empty());
        CHECK_EQ(countSharedObjects(fake), size_t(0));
    }
    {  // stopped by the caller after the first part
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        int asked = 0;
        ShareHooks hooks;
        hooks.stop = [&] { return ++asked == 2; };
        auto made = make(st, f.u8string(), 600, kNow, hooks);
        CHECK_EQ(made.status.code, Status::Paused);
        CHECK(fake.uploads.empty());
        CHECK_EQ(countSharedObjects(fake), size_t(0));
    }
    {  // a small file refused
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        writeFile(d / "small", "x");
        fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT") return okReply(403, errorXml("AccessDenied"));
            return std::nullopt;
        };
        CHECK_EQ(make(st, (d / "small").u8string(), 600, kNow).status.code, Status::AccessRefused);
        CHECK_EQ(countSharedObjects(fake), size_t(0));
    }
    {  // a file that is not there, and names that cannot be shared
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        CHECK(!make(st, (d / "missing").u8string(), 600, kNow).ok());
        CHECK(!make(st, d.u8string(), 600, kNow).ok());
        CHECK_EQ(fake.requests, 0);
    }
}

// ---- the clock -----------------------------------------------------------------------------------------

TEST(shareLinkIsSignedAtTheServiceClock) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);  // the store's own clock is 2013
    const fs::path d = shareDir("share_signed");
    writeFile(d / "f.txt", "x");
    ShareHooks hooks;
    hooks.localNow = [] { return kNow - 50 + 10; };  // 10 seconds pass during the upload
    auto made = createShare(st, (d / "f.txt").u8string(), 3600, clk(kNow - 50, 50), hooks);
    CHECK(made.ok());
    CHECK_EQ(made.value.expiry, kNow + 3600);
    CHECK(made.value.link.find("X-Amz-Date=" + jd::amzDate(kNow)) != std::string::npos);
    CHECK(made.value.link.find("X-Amz-Expires=3600") != std::string::npos);
    auto later = shareLink(st, made.value.key, clk(kNow + 1000 - 50, 50));
    CHECK(later.ok());
    CHECK(later.value.find("X-Amz-Date=" + jd::amzDate(kNow + 1000)) != std::string::npos);
    CHECK(later.value.find("X-Amz-Expires=2600") != std::string::npos);  // ends at the key's expiry
}

TEST(shareUploadThatOutlastsTheLinkFails) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_ranout");
    writeFile(d / "f.txt", "x");
    ShareHooks hooks;
    hooks.localNow = [] { return kNow + 20; };  // the upload ended after the expiry
    auto made = createShare(st, (d / "f.txt").u8string(), 20, clk(kNow), hooks);
    CHECK(!made.ok());
    CHECK_EQ(countSharedObjects(fake), size_t(0));
    hooks.localNow = [] { return kNow + 19; };
    CHECK(createShare(st, (d / "f.txt").u8string(), 20, clk(kNow), hooks).ok());
}

TEST(shareRefusesAServiceClockThatDisagrees) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_wild");
    writeFile(d / "f.txt", "x");
    const std::string f = (d / "f.txt").u8string();
    for (int64_t off : {int64_t(899), int64_t(-899)}) CHECK(make(st, f, 600, kNow).ok() && createShare(st, f, 600, clk(kNow, off)).ok());
    for (int64_t off : {int64_t(901), int64_t(-901)}) {
        auto r = createShare(st, f, 600, clk(kNow, off));
        CHECK(!r.ok());
        CHECK(r.status.message.find("clock") != std::string::npos);
        CHECK(!shareLink(st, keyAt(kNow + 2000), clk(kNow, off)).ok());
    }
    fake.objects[keyAt(kNow + 2000)] = toBytes("x");
    CHECK(shareLink(st, keyAt(kNow + 2000), clk(kNow, 899)).ok());
    CHECK_EQ(shareLink(st, keyAt(kNow + 2000), clk(kNow, 901)).status.code, Status::BadArgument);
    // The measured difference: a Date 100 seconds ahead is believed; one in the year 2200, even on an error page, is not.
    fake.dateHeader = "Fri, 24 May 2013 00:01:40 GMT";
    CHECK_EQ(measureClock(st, 5000).offset, int64_t(100));
    fake.dateHeader = "Wed, 01 Jan 2200 00:00:00 GMT";
    fake.intercept = [&](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { return okReply(403, errorXml("AccessDenied")); };
    const ShareClock wild = measureClock(st, 1369353600);
    CHECK(wild.offset > 900);
    fake.intercept = nullptr;
    fake.objects[keyAt(kNow - 100000, "old")] = toBytes("x");
    SweepCursor cur;
    auto r = sweepShares(st, clk(kNow, wild.offset), cur);
    CHECK(r.ok() && r.value.clockRefused && r.value.removed == 0);
    CHECK(fake.objects.count(keyAt(kNow - 100000, "old")));
}

TEST(shareSweepGoesByTheEarlierClock) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    fake.objects[keyAt(kNow - 3550, "a")] = toBytes("x");  // 3550 s by this computer, 4050 by a service 500 ahead
    fake.objects[keyAt(kNow - 3650, "b")] = toBytes("x");  // 3650 here, 3150 by a service 500 behind
    SweepCursor c1;
    auto ahead = sweepShares(st, clk(kNow, 500), c1);
    CHECK(ahead.ok() && ahead.value.removed == 1);
    CHECK(fake.objects.count(keyAt(kNow - 3550, "a")) && !fake.objects.count(keyAt(kNow - 3650, "b")));
    fake.objects[keyAt(kNow - 3650, "b")] = toBytes("x");
    SweepCursor c2;
    auto behind = sweepShares(st, clk(kNow, -500), c2);
    CHECK(behind.ok() && behind.value.removed == 0);
    CHECK_EQ(countSharedObjects(fake), size_t(2));
}

TEST(shareTimesOutOfRangeAreRefused) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_range");
    writeFile(d / "f", "x");
    const std::string f = (d / "f").u8string();
    for (int64_t t : {int64_t(-1), kLastClockSecond + 1, int64_t(INT64_MAX), int64_t(INT64_MIN)}) {
        CHECK_EQ(createShare(st, f, 600, clk(t)).status.code, Status::BadArgument);
        CHECK_EQ(shareLink(st, keyAt(kNow), clk(t)).status.code, Status::BadArgument);
        SweepCursor c;
        CHECK_EQ(sweepShares(st, clk(t), c).status.code, Status::BadArgument);
    }
    CHECK_EQ(createShare(st, f, 600, clk(9999999999LL)).status.code, Status::BadArgument);  // the key has 10 digits
    CHECK_EQ(fake.requests, 0);
}

// ---- the sweep's limits ------------------------------------------------------------------------------

TEST(shareSweepWalksPastJunkKeys) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    for (int i = 0; i < 2500; ++i) {
        char b[32];
        std::snprintf(b, sizeof b, "shared/!junk%05d", i);
        fake.objects[b] = toBytes("x");
    }
    const std::string old = keyAt(kNow - 100000, "old");
    fake.objects[old] = toBytes("x");
    SweepCursor cur;
    auto first = sweepShares(st, clk(kNow), cur, 2);  // looks at about a thousand keys, no more
    CHECK(first.ok());
    CHECK_EQ(first.value.removed, size_t(0));
    CHECK(first.value.more);
    CHECK(fake.objects.count(old));
    size_t removed = 0;
    for (int call = 0; call < 10 && removed == 0; ++call) {
        auto r = sweepShares(st, clk(kNow), cur, 2);
        CHECK(r.ok());
        removed += r.value.removed;
    }
    CHECK_EQ(removed, size_t(1));
    CHECK(!fake.objects.count(old));
    CHECK_EQ(fake.objects.size(), size_t(2500));  // junk is never touched
}

TEST(shareSweepWalksPastJunkUploads) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    for (int i = 0; i < 1200; ++i) {
        char b[32];
        std::snprintf(b, sizeof b, "shared/!junk%05d", i);
        CHECK(st.startUpload(b).ok());
    }
    CHECK(st.startUpload(keyAt(kNow - 100000, "old")).ok());
    SweepCursor cur;
    auto first = sweepShares(st, clk(kNow), cur, 2);
    CHECK(first.ok() && first.value.abortedUploads == 0 && first.value.more);
    size_t aborted = 0;
    for (int call = 0; call < 10 && aborted == 0; ++call) {
        auto r = sweepShares(st, clk(kNow), cur, 2);
        CHECK(r.ok());
        aborted += r.value.abortedUploads;
    }
    CHECK_EQ(aborted, size_t(1));
    CHECK_EQ(fake.uploads.size(), size_t(1200));
}

TEST(shareSweepGoesOnAfterAFailure) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const std::string stuck = keyAt(kNow - 100001, "stuck");
    for (int i = 0; i < 3; ++i) fake.objects[keyAt(kNow - 100000 + i, "f" + std::to_string(i))] = toBytes("x");
    fake.objects[stuck] = toBytes("x");
    fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
        if (req.method == "DELETE" && req.url.find("stuck") != std::string::npos) return okReply(403, errorXml("AccessDenied"));
        return std::nullopt;
    };
    auto r = sweep(st, kNow);
    CHECK(r.ok());
    CHECK_EQ(r.value.removed, size_t(3));
    CHECK_EQ(r.value.failed, size_t(1));
    CHECK(fake.objects.count(stuck));
}

TEST(shareListBoundsTheKeysItLooksAt) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    for (int i = 0; i < 50; ++i) {
        char b[32];
        std::snprintf(b, sizeof b, "shared/!junk%05d", i);
        fake.objects[b] = toBytes("x");
    }
    fake.objects[keyAt(kNow)] = toBytes("x");
    auto cut = listShares(st, 5000, 20);
    CHECK(cut.ok() && cut.value.truncated && cut.value.shares.empty() && cut.value.skipped == 20);
    auto all = listShares(st, 5000, 51);
    CHECK(all.ok() && !all.value.truncated && all.value.shares.size() == 1);
}

// ---- failures ----------------------------------------------------------------------------------------

TEST(shareAThrowStillCleansUp) {
    const fs::path d = shareDir("share_throw");
    writeFile(d / "big.bin", std::string(11 * kMiB, 'q'));
    writeFile(d / "small", "x");
    {  // the caller's stop hook throws during the parts
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        int asked = 0;
        ShareHooks hooks;
        hooks.stop = [&]() -> bool { if (++asked == 3) throw std::bad_alloc(); return false; };
        auto made = createShare(st, (d / "big.bin").u8string(), 600, clk(kNow), hooks);
        CHECK(!made.ok());
        CHECK(fake.uploads.empty());
        CHECK_EQ(countSharedObjects(fake), size_t(0));
    }
    {  // the network layer throws during the put
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT") throw std::bad_alloc();
            return std::nullopt;
        };
        auto made = createShare(st, (d / "small").u8string(), 600, clk(kNow));
        CHECK(!made.ok());
        CHECK_EQ(countSharedObjects(fake), size_t(0));
    }
}

TEST(sharePutThatStoredButFailedIsRemoved) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_stored");
    writeFile(d / "small", "x");
    fake.intercept = [&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
        if (req.method != "PUT") return std::nullopt;
        const size_t at = req.url.find("/bkt/");
        std::string key = pctDecode(req.url.substr(at + 5, req.url.find('?') == std::string::npos ? std::string::npos : req.url.find('?') - at - 5));
        fake.objects[key] = req.payload();  // the service kept it, and the answer was lost
        return okReply(403, errorXml("AccessDenied"));
    };
    CHECK(!make(st, (d / "small").u8string(), 600, kNow).ok());
    CHECK_EQ(countSharedObjects(fake), size_t(0));
}

TEST(shareSizesAtTheSinglePutLimit) {
    const fs::path d = shareDir("share_sizes");
    struct Case { size_t size; size_t parts; };
    for (Case c : {Case{0, 0}, Case{1, 0}, Case{5 * kMiB, 0}, Case{5 * kMiB + 1, 2}}) {
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        const std::string text(c.size, 'z');
        writeFile(d / "f", text);
        auto made = make(st, (d / "f").u8string(), 600, kNow);
        CHECK(made.ok());
        CHECK_EQ(fake.partsReceived.size(), c.parts);
        CHECK(fake.objects[made.value.key] == toBytes(text));
        CHECK(fake.uploads.empty());
    }
}

TEST(shareStopBeforeASmallFileGoesUp) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_stopsmall");
    writeFile(d / "small", "x");
    ShareHooks hooks;
    hooks.stop = [] { return true; };
    auto made = make(st, (d / "small").u8string(), 600, kNow, hooks);
    CHECK_EQ(made.status.code, Status::Paused);
    CHECK_EQ(fake.requests, 0);
}

TEST(shareMessagesSayWhatHappened) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_messages");
    auto folder = make(st, d.u8string(), 600, kNow);
    CHECK(!folder.ok() && folder.status.message.find("regular file") != std::string::npos);
    auto gone = make(st, (d / "missing").u8string(), 600, kNow);
    CHECK(!gone.ok() && gone.status.message.find("not found") != std::string::npos);
    CHECK(gone.status.message.find("changed") == std::string::npos);
}

TEST(shareNamesRefuseSpoofingCharacters) {
    const std::vector<std::string> bad = {
        "a\xc2\x80" "b", "a\xc2\x9f" "b",                               // C1 controls
        "a\xe2\x80\x8e" "b", "a\xe2\x80\x8f" "b",                       // U+200E, U+200F
        "a\xe2\x80\xaa" "b", "a\xe2\x80\xab", "a\xe2\x80\xac", "a\xe2\x80\xad", "a\xe2\x80\xae" "txt.exe",  // U+202A-U+202E
        "a\xe2\x81\xa6", "a\xe2\x81\xa7", "a\xe2\x81\xa8", "a\xe2\x81\xa9",  // U+2066-U+2069
    };
    for (const std::string &n : bad)
        if (shareNameOk(n)) fail(__FILE__, __LINE__, "a name with a spoofing character was accepted");
    CHECK(shareNameOk("a\xc2\xa0" "b"));          // U+00A0 is an ordinary space
    CHECK(shareNameOk("a\xe2\x80\x8d" "b"));      // U+200D joins letters in some scripts
    CHECK(shareNameOk("a\xe2\x81\xaa" "b"));      // U+206A is not one of the direction characters
}
