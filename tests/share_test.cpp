// Share links, with no network: an honest in-memory S3 holds the objects, and every "now" is passed in. Keys in the
// bucket are hostile input, so the parsing is tried with a table of keys that are almost right.
#include <filesystem>
#include <fstream>
#include "check.h"
#include "fakehttp.h"
#include "platform.h"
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

fs::path shareDir(const char *name) {
    const fs::path d = fs::path(JD_TEST_TMP) / name;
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

}  // namespace

TEST(shareRoundTrip) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_round");
    writeFile(d / "report.txt", "hello share");
    auto made = createShare(st, (d / "report.txt").u8string(), 3600, kNow);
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

    auto link = shareLink(st, made.value.key, kNow + 3000);
    CHECK(link.ok());
    CHECK(link.value.find("X-Amz-Expires=600") != std::string::npos);
    CHECK_EQ(shareLink(st, made.value.key, kNow + 3600).status.code, Status::BadArgument);  // none remains

    CHECK(stopShare(st, made.value.key).ok());
    CHECK_EQ(countSharedObjects(fake), size_t(0));
    CHECK_EQ(shareLink(st, made.value.key, kNow).status.code, Status::NotFound);
    CHECK(fake.problems.empty());
}

TEST(shareLifetimeBounds) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    const fs::path d = shareDir("share_bounds");
    writeFile(d / "f", "x");
    const std::string f = (d / "f").u8string();
    CHECK_EQ(createShare(st, f, 0, kNow).status.code, Status::BadArgument);
    CHECK_EQ(createShare(st, f, -5, kNow).status.code, Status::BadArgument);
    CHECK_EQ(createShare(st, f, 604801, kNow).status.code, Status::BadArgument);
    CHECK_EQ(fake.requests, 0);
    auto one = createShare(st, f, 1, kNow);
    auto max = createShare(st, f, 604800, kNow);
    CHECK(one.ok() && max.ok());
    CHECK_EQ(one.value.expiry, kNow + 1);
    CHECK_EQ(max.value.expiry, kNow + 604800);
    CHECK(max.value.link.find("X-Amz-Expires=604800") != std::string::npos);
    // A link made later never outlasts the share, nor the 7 days.
    auto l = shareLink(st, max.value.key, kNow - 100000);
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
    auto r = sweepShares(st, kNow);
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
    auto r = sweepShares(st, kNow);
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
    auto r = sweepShares(st, kNow, 2);
    CHECK(r.ok());
    CHECK_EQ(r.value.removed, size_t(2));
    CHECK(r.value.more);
    CHECK_EQ(countSharedObjects(fake), size_t(3));
    auto r2 = sweepShares(st, kNow, 10);
    CHECK_EQ(r2.value.removed, size_t(3));
    CHECK(!r2.value.more);
}

TEST(shareServiceClockIsUsedWhenItAnswers) {
    FakeS3 fake;
    std::unique_ptr<S3Store> h;
    S3Store &st = shareStore(fake, h);
    CHECK_EQ(serviceNow(st, 1369353600 - 100), int64_t(1369353600 - 100));  // no Date header: local
    fake.dateHeader = "Fri, 24 May 2013 00:01:40 GMT";  // 100 seconds ahead of the store's clock
    CHECK_EQ(serviceNow(st, 5000), int64_t(5100));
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
            auto made = createShare(st, f.u8string(), 600, kNow);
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
    auto made = createShare(st, f.u8string(), 600, kNow);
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
    CHECK(createShare(st2, f.u8string(), 600, kNow).ok());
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
        auto made = createShare(st, f.u8string(), 600, kNow);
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
        auto made = createShare(st, f.u8string(), 600, kNow, hooks);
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
        CHECK_EQ(createShare(st, (d / "small").u8string(), 600, kNow).status.code, Status::AccessRefused);
        CHECK_EQ(countSharedObjects(fake), size_t(0));
    }
    {  // a file that is not there, and names that cannot be shared
        FakeS3 fake;
        std::unique_ptr<S3Store> h;
        S3Store &st = shareStore(fake, h);
        CHECK(!createShare(st, (d / "missing").u8string(), 600, kNow).ok());
        CHECK(!createShare(st, d.u8string(), 600, kNow).ok());
        CHECK_EQ(fake.requests, 0);
    }
}
