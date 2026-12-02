// Uploads in parts and time-limited links, with no network: an honest in-memory S3 for the round trips, scripted
// replies for the hostile ones, and the resume record that must never be believed without asking the service.
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include "check.h"
#include "fakehttp.h"
#include "partupload.h"
#include "s3store.h"

using namespace jd;
using namespace jdtest;

namespace {

const char *kKeyId = "AKIAIOSFODNN7EXAMPLE";
const char *kSecretText = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
constexpr size_t kMiB = size_t(1) << 20;

S3Settings partSettings(const std::string &endpoint = "https://s3.example.com") {
    S3Settings s;
    s.endpoint = endpoint;
    s.region = "us-east-1";
    s.bucket = "bkt";
    s.accessKeyId = SecretText(kKeyId);
    s.secretKey = SecretText(kSecretText);
    return s;
}

S3Options partOptions() {
    S3Options o;
    o.sleep = [](int) {};
    o.now = [] { return int64_t(1369353600); };
    return o;
}

std::unique_ptr<S3Store> openOn(HttpClient &h, S3Settings s = partSettings()) {
    auto r = S3Store::open(std::move(s), refTo(h), partOptions());
    CHECK(r.ok());
    return std::move(r.value);
}

Bytes patternBytes(uint64_t seed, size_t n) {
    Bytes b(n);
    uint64_t x = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    for (size_t i = 0; i < n; ++i) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        b[i] = uint8_t(x >> 56);
    }
    return b;
}

PartSource memorySource(const Bytes &data, size_t *biggestRead = nullptr, std::vector<uint64_t> *offsets = nullptr) {
    PartSource s;
    s.size = data.size();
    s.read = [&data, biggestRead, offsets](uint64_t offset, size_t length, Bytes &out) {
        if (biggestRead) *biggestRead = std::max(*biggestRead, length);
        if (offsets) offsets->push_back(offset);
        if (offset + length > data.size()) return Status::error(Status::IoError, "past the end");
        out.assign(data.begin() + std::ptrdiff_t(offset), data.begin() + std::ptrdiff_t(offset + length));
        return Status::good();
    };
    return s;
}

std::string initXml(const std::string &idElement) {
    return "<?xml version=\"1.0\"?><InitiateMultipartUploadResult><Bucket>bkt</Bucket><Key>k</Key>" + idElement +
           "</InitiateMultipartUploadResult>";
}

std::string partsXml(const std::vector<std::string> &partElements, bool truncated = false, const std::string &marker = "") {
    std::string x = "<?xml version=\"1.0\"?><ListPartsResult><Bucket>bkt</Bucket><Key>k</Key>";
    for (const auto &p : partElements) x += "<Part>" + p + "</Part>";
    x += std::string("<IsTruncated>") + (truncated ? "true" : "false") + "</IsTruncated>";
    if (!marker.empty()) x += "<NextPartNumberMarker>" + marker + "</NextPartNumberMarker>";
    return x + "</ListPartsResult>";
}
std::string partEl(const std::string &n, const std::string &size, const std::string &etag) {
    return "<PartNumber>" + n + "</PartNumber><Size>" + size + "</Size><ETag>" + etag + "</ETag>";
}

}  // namespace

// ---- the calls ---------------------------------------------------------------------------------------

TEST(partsRoundTrip) {
    FakeS3 fake;
    auto s = openOn(fake);
    auto id = s->startUpload("big/file");
    CHECK(id.ok());
    Bytes a = patternBytes(1, 5 * kMiB), b = patternBytes(2, 100);
    const Bytes wholeA = a, wholeB = b;
    auto ta = s->uploadPart("big/file", id.value, 1, a);
    auto tb = s->uploadPart("big/file", id.value, 2, b);
    CHECK(ta.ok() && tb.ok());
    CHECK(a == wholeA && b == wholeB);  // handed back, not consumed
    auto listed = s->listParts("big/file", id.value);
    CHECK(listed.ok());
    CHECK_EQ(listed.value.size(), size_t(2));
    if (listed.value.size() == 2) {
        CHECK_EQ(listed.value[0].number, 1u);
        CHECK_EQ(listed.value[0].size, uint64_t(5 * kMiB));
        CHECK_EQ(listed.value[0].etag, ta.value);
        CHECK_EQ(listed.value[1].size, uint64_t(100));
        CHECK_EQ(listed.value[1].etag, tb.value);
    }
    auto open = s->listUnfinished("big/", 10);
    CHECK(open.ok());
    CHECK_EQ(open.value.size(), size_t(1));
    CHECK(s->completeUpload("big/file", id.value, listed.value).ok());
    Bytes both = wholeA;
    both.insert(both.end(), wholeB.begin(), wholeB.end());
    CHECK(fake.objects["big/file"] == both);
    CHECK(s->listUnfinished("", 10).value.empty());
    CHECK(fake.problems.empty());
}

TEST(partsAbortAndPrefix) {
    FakeS3 fake;
    S3Settings st = partSettings();
    st.keyPrefix = "area";
    auto s = openOn(fake, std::move(st));
    auto one = s->startUpload("x/one");
    auto two = s->startUpload("y/two");
    CHECK(one.ok() && two.ok());
    auto xs = s->listUnfinished("x/", 10);
    CHECK_EQ(xs.value.size(), size_t(1));
    if (xs.value.size() == 1) {
        CHECK_EQ(xs.value[0].key, std::string("x/one"));  // the store's prefix is not part of what comes back
        CHECK_EQ(xs.value[0].uploadId, one.value);
    }
    CHECK_EQ(s->listUnfinished("", 10).value.size(), size_t(2));
    CHECK_EQ(s->listUnfinished("", 1).value.size(), size_t(1));
    CHECK(s->abortUpload("x/one", one.value).ok());
    CHECK(s->abortUpload("x/one", one.value).ok());  // already gone: fine
    CHECK_EQ(s->listUnfinished("", 10).value.size(), size_t(1));
    CHECK(fake.problems.empty());
}

TEST(partsNumbersAndOrderRefusedBeforeSending) {
    FakeHttp http;
    auto s = openOn(http);
    Bytes d(10, 1);
    CHECK_EQ(s->uploadPart("k", "id", 0, d).status.code, Status::BadArgument);
    CHECK_EQ(s->uploadPart("k", "id", 10001, d).status.code, Status::BadArgument);
    CHECK_EQ(s->uploadPart("k", "", 1, d).status.code, Status::BadArgument);
    CHECK_EQ(s->completeUpload("k", "id", {}).code, Status::BadArgument);
    CHECK_EQ(s->completeUpload("k", "id", {{2, 5, "a"}, {1, 5, "b"}}).code, Status::BadArgument);
    CHECK_EQ(s->completeUpload("k", "id", {{1, 5, "a"}, {1, 5, "b"}}).code, Status::BadArgument);
    CHECK_EQ(s->completeUpload("k", "id", {{10001, 5, "a"}}).code, Status::BadArgument);
    CHECK_EQ(s->completeUpload("k", "id", {{1, 5, ""}}).code, Status::BadArgument);
    CHECK_EQ(s->completeUpload("k", "id", {{1, 5, std::string(257, 'a')}}).code, Status::BadArgument);
    CHECK_EQ(s->startUpload("../bad").status.code, Status::InvalidKey);
    CHECK_EQ(http.seen.size(), size_t(0));
}

TEST(partsHostileStartAndPartReplies) {
    {
        FakeHttp http;  // no upload id, an id with a control character, a huge id, a web page
        http.then(okReply(200, initXml("")));
        http.then(okReply(200, initXml("<UploadId>a&#1;b</UploadId>")));
        http.then(okReply(200, initXml("<UploadId>" + std::string(5000, 'a') + "</UploadId>")));
        http.then(okReply(200, "<html><body>sign in</body></html>", {{"content-type", "text/html"}}));
        http.then(okReply(200, initXml("<UploadId>a</UploadId>") + "<x/>"));
        auto s = openOn(http);
        for (int i = 0; i < 5; ++i) CHECK(!s->startUpload("k").ok());
        CHECK(http.biggestBodyHanded < 64 * 1024);
    }
    {
        FakeHttp http;  // a part reply with no tag, a huge tag, a tag with a control character, a refusal
        auto withTag = [](const std::string &tag) {
            return [tag](const HttpRequest &) {
                HttpResult r;
                r.response.status = 200;
                if (!tag.empty()) r.response.headers.emplace_back("etag", tag);
                return r;
            };
        };
        http.script.push_back(withTag(""));
        http.script.push_back(withTag(std::string(300, 'e')));
        http.script.push_back(withTag(std::string("\"a\x01") + "b\""));
        http.script.push_back([](const HttpRequest &) { return reply(403, errorXml("AccessDenied")); });
        auto s = openOn(http);
        Bytes d(10, 1);
        for (int i = 0; i < 4; ++i) CHECK(!s->uploadPart("k", "id", 1, d).ok());
        CHECK(d == Bytes(10, 1));  // the data is back even when the answer was refused
    }
}

TEST(partsHostileListReplies) {
    // each of these must end in an error, with no part kept
    const std::vector<std::string> bad = {
        partsXml({partEl("0", "5", "&quot;a&quot;")}),
        partsXml({partEl("10001", "5", "&quot;a&quot;")}),
        partsXml({partEl("x", "5", "&quot;a&quot;")}),
        partsXml({partEl("2", "5", "&quot;a&quot;"), partEl("1", "5", "&quot;b&quot;")}),
        partsXml({partEl("1", "5", "&quot;a&quot;"), partEl("1", "5", "&quot;b&quot;")}),
        partsXml({partEl("1", "-5", "&quot;a&quot;")}),
        partsXml({partEl("1", "5", "&quot;" + std::string(300, 'a') + "&quot;")}),
        partsXml({partEl("1", "5", "")}),
        partsXml({partEl("1", "5", "&quot;a&#2;&quot;")}),
        "<html>not xml</html>",
        "<?xml version=\"1.0\"?><ListPartsResult><Part><PartNumber>1</PartNumber></Part><IsTruncated>true</IsTruncated></ListPartsResult>",
    };
    for (size_t i = 0; i < bad.size(); ++i) {
        FakeHttp http;
        http.then(okReply(200, bad[i], {{"content-type", "application/xml"}}));
        auto s = openOn(http);
        auto r = s->listParts("k", "id");
        if (r.ok()) ::jdtest::fail(__FILE__, __LINE__, "list reply " + std::to_string(i) + " was believed");
        CHECK(r.value.empty());
    }
    {   // more parts in one page than were asked for
        std::vector<std::string> many;
        for (int i = 1; i <= 1001; ++i) many.push_back(partEl(std::to_string(i), "5", "&quot;a&quot;"));
        FakeHttp http;
        http.then(okReply(200, partsXml(many)));
        CHECK(!openOn(http)->listParts("k", "id").ok());
    }
    {   // a service that always has another page (the marker moves, so it is not a repeat) stops at 10,000 parts
        FakeHttp http;
        int n = 0;
        http.fallback = [&n](const HttpRequest &) {
            std::vector<std::string> page;
            for (int i = 0; i < 1000; ++i) page.push_back(partEl(std::to_string(++n % 10000 + 1), "5", "&quot;a&quot;"));
            return okReply(200, partsXml(page, true, std::to_string(n % 10000 + 1)));
        };
        auto r = openOn(http)->listParts("k", "id");
        CHECK(!r.ok());
        CHECK(http.seen.size() <= 12);
    }
    {   // a missing upload is NotFound
        FakeHttp http;
        http.then(okReply(404, errorXml("NoSuchUpload")));
        CHECK_EQ(openOn(http)->listParts("k", "id").status.code, Status::NotFound);
    }
}

TEST(partsListAcceptsAnyOrderOfFields) {  // Garage sends the tag first, then the time, the number, and the size
    auto part = [](int n) {
        return "<ETag>&quot;t" + std::to_string(n) + "&quot;</ETag><LastModified>2026-11-28T13:06:38.971Z</LastModified><PartNumber>" +
               std::to_string(n) + "</PartNumber><Size>5242880</Size>";
    };
    FakeHttp http;
    http.then(okReply(200, partsXml({part(1), part(2), part(3)})));
    auto r = openOn(http)->listParts("k", "id");
    CHECK(r.ok());
    CHECK_EQ(r.value.size(), size_t(3));
    if (r.value.size() == 3) CHECK(r.value[2].number == 3 && r.value[2].etag == "t3" && r.value[2].size == 5242880);
    // a part with a field missing is not believed
    FakeHttp http2;
    http2.then(okReply(200, partsXml({"<ETag>&quot;t1&quot;</ETag><PartNumber>1</PartNumber>"})));
    CHECK(!openOn(http2)->listParts("k", "id").ok());
}

TEST(partsCompleteSeesErrorInsideA200) {
    FakeHttp http;
    http.then(okReply(200, errorXml("InternalError")));
    http.then(okReply(200, "<html></html>", {{"content-type", "text/html"}}));
    http.then(okReply(400, errorXml("EntityTooSmall")));
    auto s = openOn(http);
    for (int i = 0; i < 3; ++i) CHECK(!s->completeUpload("k", "id", {{1, 5, "a"}}).ok());
}

TEST(partsListUnfinishedHostile) {
    const std::string head = "<?xml version=\"1.0\"?><ListMultipartUploadsResult><EncodingType>url</EncodingType>";
    const std::string tail = "<IsTruncated>false</IsTruncated></ListMultipartUploadsResult>";
    const std::vector<std::string> bad = {
        head + "<Upload><Key>other/x</Key><UploadId>u</UploadId></Upload>" + tail,   // outside the prefix
        head + "<Upload><Key>p/x</Key></Upload>" + tail,                              // no id
        head + "<Upload><UploadId>u</UploadId></Upload>" + tail,                      // no key
        head + "<Upload><Key>p/x</Key><UploadId>" + std::string(3000, 'u') + "</UploadId></Upload>" + tail,
        head + "<Upload><Key>p/%</Key><UploadId>u</UploadId></Upload>" + tail,        // bad escape
        head + "<Upload><Key>p/x</Key><UploadId>u</UploadId></Upload><Upload><Key>p/y</Key><UploadId>v</UploadId></Upload>" + tail,  // more than asked (limit 1)
    };
    for (size_t i = 0; i < bad.size(); ++i) {
        FakeHttp http;
        http.then(okReply(200, bad[i], {{"content-type", "application/xml"}}));
        auto r = openOn(http)->listUnfinished("p/", 1);
        if (r.ok()) ::jdtest::fail(__FILE__, __LINE__, "unfinished reply " + std::to_string(i) + " was believed");
    }
}

// ---- time-limited links -------------------------------------------------------------------------------

TEST(linkIsThePublishedExample) {
    FakeHttp http;
    S3Settings st;
    st.endpoint = "https://s3.amazonaws.com";
    st.region = "us-east-1";
    st.bucket = "examplebucket";
    st.pathStyle = false;
    st.accessKeyId = SecretText(kKeyId);
    st.secretKey = SecretText(kSecretText);
    auto s = openOn(http, std::move(st));
    auto url = s->presignGet("test.txt", 86400);
    CHECK(url.ok());
    CHECK_EQ(url.value,
             "https://examplebucket.s3.amazonaws.com/test.txt?X-Amz-Algorithm=AWS4-HMAC-SHA256"
             "&X-Amz-Credential=AKIAIOSFODNN7EXAMPLE%2F20130524%2Fus-east-1%2Fs3%2Faws4_request&X-Amz-Date=20130524T000000Z"
             "&X-Amz-Expires=86400&X-Amz-Signature=aeeed9bbccd4d02ee5c0109b86d86835f995330da4c265957d157751f604d404"
             "&X-Amz-SignedHeaders=host");
    CHECK_EQ(http.seen.size(), size_t(0));  // making a link sends nothing
}

TEST(linkLimitsAndEdgeCases) {
    FakeHttp http;
    S3Settings st = partSettings("https://s3.example.com:9000/base");
    st.keyPrefix = "my area";
    auto s = openOn(http, std::move(st));
    CHECK_EQ(s->presignGet("k", 0).status.code, Status::BadArgument);
    CHECK_EQ(s->presignGet("k", -1).status.code, Status::BadArgument);
    CHECK_EQ(s->presignGet("k", 7 * 24 * 3600 + 1).status.code, Status::BadArgument);
    CHECK_EQ(s->presignGet("", 60).status.code, Status::InvalidKey);
    CHECK_EQ(s->presignGet("a//b", 60).status.code, Status::InvalidKey);
    CHECK(s->presignGet("k", 1).ok());
    CHECK(s->presignGet("k", 7 * 24 * 3600).ok());
    auto url = s->presignGet("dir/a b+c\xC3\xBC~.txt", 60);
    CHECK(url.ok());
    // path-style, the endpoint's base path and port, and the key encoded; the secret nowhere
    CHECK(url.value.compare(0, 51, "https://s3.example.com:9000/base/bkt/my%20area/dir/") == 0);
    CHECK(url.value.find("a%20b%2Bc%C3%BC~.txt?") != std::string::npos);
    CHECK(url.value.find(kSecretText) == std::string::npos);
    CHECK(url.value.find("X-Amz-Signature=") != std::string::npos);
    CHECK(url.value.find(' ') == std::string::npos);
}

// ---- the driver ----------------------------------------------------------------------------------------

TEST(partSizes) {
    CHECK_EQ(choosePartSize(1), uint64_t(5 * kMiB));
    CHECK_EQ(choosePartSize(10 * kMiB), uint64_t(5 * kMiB));
    CHECK_EQ(choosePartSize(uint64_t(40000) * 5 * kMiB), uint64_t(20 * kMiB));
    const uint64_t tib5 = uint64_t(5) << 40;
    const uint64_t big = choosePartSize(tib5);
    CHECK(big >= 5 * kMiB && big <= kMaxPartSize);
    CHECK_EQ(big % kMiB, uint64_t(0));
    CHECK(big > 0 && (tib5 + big - 1) / big <= kMaxParts);
    CHECK(choosePartSize(tib5 - 1) > 0);
    CHECK_EQ(choosePartSize(tib5 + 1), uint64_t(0));
    for (uint64_t n : {uint64_t(1), uint64_t(5 * kMiB), uint64_t(50 * kMiB * 1000), tib5 / 3}) {
        const uint64_t p = std::max<uint64_t>(choosePartSize(n), 1);
        CHECK(p >= 5 * kMiB && (n + p - 1) / p <= kMaxParts);  // (p is never 0 for these)
    }
}

TEST(partsFileSource) {
    namespace fs = std::filesystem;
    const fs::path f = fs::path(JD_TEST_TMP) / "partsource.bin";
    fs::create_directories(f.parent_path());
    const Bytes data = patternBytes(9, 1000);
    { std::ofstream o(f, std::ios::binary); o.write(reinterpret_cast<const char *>(data.data()), std::ptrdiff_t(data.size())); }
    {
        PartSource s = fileSource(f.string());
        CHECK_EQ(s.size, uint64_t(1000));
        Bytes out;
        CHECK(s.read(100, 50, out).ok());
        CHECK(out == Bytes(data.begin() + 100, data.begin() + 150));
        CHECK(!s.read(990, 50, out).ok());
        CHECK(!fileSource((f.parent_path() / "no-such-file").string()).read(0, 1, out).ok());
    }  // the source holds the file open: Windows removes a file only once it is closed
    std::error_code rec;
    fs::remove(f, rec);
    CHECK(!rec);
}

TEST(uploadInPartsWholeFile) {
    FakeS3 fake;
    auto s = openOn(fake);
    const Bytes data = patternBytes(3, 12 * kMiB + 7);
    size_t biggest = 0;
    std::vector<uint64_t> offsets;
    ResumeRecord rec;
    UploadStats st;
    auto r = uploadInParts(*s, "big/f", memorySource(data, &biggest, &offsets), rec, {}, &st);
    CHECK(r.ok() && r.value == UploadEnd::Finished);
    CHECK(fake.objects["big/f"] == data);
    CHECK_EQ(st.partsSent, 3u);
    CHECK_EQ(biggest, size_t(5 * kMiB));  // one part is read at a time, never the whole file
    CHECK(offsets == (std::vector<uint64_t>{0, 5 * kMiB, 10 * kMiB}));
    CHECK_EQ(fake.partsReceived.size(), size_t(3));
    CHECK(fake.uploads.empty());
    CHECK(fake.problems.empty());
    // an empty object and one of a single small part
    ResumeRecord r2;
    const Bytes tiny(3, 7);
    CHECK(uploadInParts(*s, "big/tiny", memorySource(tiny), r2).ok());
    CHECK(fake.objects["big/tiny"] == tiny);
}

TEST(uploadInPartsStopAndResume) {
    FakeS3 fake;
    auto s = openOn(fake);
    const Bytes data = patternBytes(4, 12 * kMiB + 7);
    ResumeRecord rec;
    std::string saved;
    int asked = 0;
    UploadHooks hooks;
    hooks.progress = [&](const ResumeRecord &r) { saved = resumeToText(r); };
    hooks.stop = [&] { return ++asked == 2; };  // let part 1 go, stop before part 2
    auto first = uploadInParts(*s, "big/f", memorySource(data), rec, hooks);
    CHECK(first.ok() && first.value == UploadEnd::Stopped);
    CHECK_EQ(rec.parts.size(), size_t(1));
    CHECK(!saved.empty());
    CHECK(saved.find(kSecretText) == std::string::npos);
    CHECK_EQ(fake.partsReceived.size(), size_t(1));
    CHECK(fake.objects.count("big/f") == 0);

    // a new program run: a new store, the record read back from its text
    auto s2 = openOn(fake);
    ResumeRecord back;
    CHECK(resumeFromText(saved, back));
    CHECK(back.uploadId == rec.uploadId && back.partSize == rec.partSize && back.parts.size() == 1);
    UploadStats st;
    auto second = uploadInParts(*s2, "big/f", memorySource(data), back, {}, &st);
    CHECK(second.ok() && second.value == UploadEnd::Finished);
    CHECK(fake.objects["big/f"] == data);
    CHECK_EQ(st.partsKept, 1u);
    CHECK_EQ(st.partsSent, 2u);
    CHECK(!st.restarted);
    CHECK((fake.partsReceived == std::vector<int>{1, 2, 3}));  // part 1 once, never again
    CHECK(fake.uploads.empty());
}

namespace {

// Starts an upload and stops it after part 1; gives the record as it was saved.
ResumeRecord stoppedAfterOne(FakeS3 &fake, const Bytes &data) {
    auto s = openOn(fake);
    ResumeRecord rec;
    int asked = 0;
    UploadHooks hooks;
    hooks.stop = [&] { return ++asked == 2; };
    CHECK(uploadInParts(*s, "big/f", memorySource(data), rec, hooks).ok());
    CHECK_EQ(rec.parts.size(), size_t(1));
    fake.partsReceived.clear();
    return rec;
}

void resumeWith(FakeS3 &fake, const Bytes &data, ResumeRecord rec, UploadStats &st, bool expectOk = true) {
    auto s = openOn(fake);
    auto r = uploadInParts(*s, "big/f", memorySource(data), rec, {}, &st);
    CHECK_EQ(r.ok(), expectOk);
    if (expectOk) {
        CHECK(r.value == UploadEnd::Finished);
        CHECK(fake.objects["big/f"] == data);  // whatever the record said, the object is right
    }
}

}  // namespace

TEST(resumeRecordWithWrongEtagIsNotTrusted) {
    FakeS3 fake;
    const Bytes data = patternBytes(5, 12 * kMiB);
    ResumeRecord rec = stoppedAfterOne(fake, data);
    rec.parts[0].etag = "0123456789abcdef0123456789abcdef";
    UploadStats st;
    resumeWith(fake, data, rec, st);
    CHECK_EQ(st.recordsDropped, 1u);
    CHECK_EQ(st.partsKept, 0u);
    CHECK_EQ(st.partsSent, 3u);
    CHECK(fake.partsReceived.size() == 3 && fake.partsReceived[0] == 1);  // part 1 sent again
}

TEST(resumeRecordWithWrongSizeIsNotTrusted) {
    FakeS3 fake;
    const Bytes data = patternBytes(5, 12 * kMiB);
    ResumeRecord rec = stoppedAfterOne(fake, data);
    rec.parts[0].size += 1;
    UploadStats st;
    resumeWith(fake, data, rec, st);
    CHECK_EQ(st.recordsDropped, 1u);
    CHECK_EQ(st.partsSent, 3u);
}

TEST(resumeRecordWithAPartTheServiceDoesNotHold) {
    FakeS3 fake;
    const Bytes data = patternBytes(5, 12 * kMiB);
    ResumeRecord rec = stoppedAfterOne(fake, data);
    UploadPart ghost;  // the record says part 2 finished; the service never saw it
    ghost.number = 2;
    ghost.size = 5 * kMiB;
    ghost.etag = "ffffffffffffffffffffffffffffffff";
    rec.parts.push_back(ghost);
    UploadStats st;
    resumeWith(fake, data, rec, st);
    CHECK_EQ(st.partsKept, 1u);
    CHECK_EQ(st.recordsDropped, 1u);
    CHECK_EQ(st.partsSent, 2u);
    CHECK((fake.partsReceived == std::vector<int>{2, 3}));
}

TEST(resumeRecordOutOfRangeIsRefused) {
    const Bytes data = patternBytes(5, 12 * kMiB);
    for (int variant = 0; variant < 9; ++variant) {
        FakeS3 fake;
        ResumeRecord rec = stoppedAfterOne(fake, data);
        switch (variant) {
        case 0: rec.parts[0].number = 0; break;
        case 1: rec.parts[0].number = 10001; break;
        case 2: rec.parts[0].number = 4; break;        // past the last part of this object
        case 3: rec.partSize = 1; break;               // below the minimum
        case 4: rec.partSize = kMaxPartSize + 1; break;
        case 5: rec.totalSize += 1; break;             // a record for another file
        case 6: rec.key = "big/other"; break;
        case 7: rec.parts.push_back(rec.parts[0]); break;  // the same part twice
        case 8: rec.uploadId = "up-999"; break;            // an upload the service does not have
        }
        UploadStats st;
        resumeWith(fake, data, rec, st);
        if (!st.restarted) ::jdtest::fail(__FILE__, __LINE__, "variant " + std::to_string(variant) + " was not refused");
        CHECK_EQ(st.partsKept, 0u);
        CHECK_EQ(st.partsSent, 3u);
    }
}

TEST(resumeTextIsBounded) {
    ResumeRecord ok;
    ok.key = "a/b";
    ok.uploadId = "id-1";
    ok.totalSize = 12 * kMiB;
    ok.partSize = 5 * kMiB;
    ok.parts = {{1, 5 * kMiB, "abc"}};
    ResumeRecord out;
    CHECK(resumeFromText(resumeToText(ok), out));
    CHECK(out.key == ok.key && out.uploadId == ok.uploadId && out.totalSize == ok.totalSize && out.partSize == ok.partSize);
    CHECK(out.parts.size() == 1 && out.parts[0].etag == "abc" && out.parts[0].size == 5 * kMiB);
    CHECK(!resumeFromText("", out));
    CHECK(!resumeFromText("nonsense", out));
    CHECK(!resumeFromText(std::string(2 * kMiB, 'a'), out));
    ResumeRecord many = ok;
    many.parts.clear();
    for (uint32_t i = 1; i <= 10001; ++i) many.parts.push_back({i, 5 * kMiB, "t"});
    CHECK(!resumeFromText(resumeToText(many), out));
    ResumeRecord longTag = ok;
    longTag.parts[0].etag = std::string(300, 'x');
    CHECK(!resumeFromText(resumeToText(longTag), out));
    ResumeRecord zero = ok;
    zero.parts[0].number = 0;
    CHECK(!resumeFromText(resumeToText(zero), out));
}

TEST(uploadInPartsFailureKeepsWhatFinished) {
    FakeS3 fake;
    auto s = openOn(fake);
    const Bytes data = patternBytes(6, 12 * kMiB);
    fake.intercept = [&](const HttpRequest &req) -> std::optional<HttpResult> {
        if (req.url.find("partNumber=2") != std::string::npos) return reply(403, errorXml("AccessDenied"));
        return std::nullopt;
    };
    ResumeRecord rec;
    int saves = 0;
    UploadHooks hooks;
    hooks.progress = [&](const ResumeRecord &) { ++saves; };
    auto r = uploadInParts(*s, "big/f", memorySource(data), rec, hooks);
    CHECK(!r.ok());
    CHECK_EQ(rec.parts.size(), size_t(1));
    CHECK_EQ(saves, 1);
    CHECK(!rec.uploadId.empty());
    // the upload is still open for a retry; and the caller can abort it
    CHECK_EQ(fake.uploads.size(), size_t(1));
    CHECK(s->abortUpload("big/f", rec.uploadId).ok());
    CHECK(fake.uploads.empty());
    // a source that cannot read
    ResumeRecord rec2;
    PartSource bad;
    bad.size = 6 * kMiB;
    bad.read = [](uint64_t, size_t, Bytes &) { return Status::error(Status::LocalIo, "disk"); };
    fake.intercept = nullptr;
    CHECK_EQ(uploadInParts(*s, "big/g", bad, rec2).status.code, Status::LocalIo);
    // a service with no uploads in parts
    FakeS3 plain;
    plain.multipart = false;
    ResumeRecord rec3;
    CHECK(!uploadInParts(*openOn(plain), "big/h", memorySource(data), rec3).ok());
    // an object over what 10,000 parts can hold, or with a part size too small for it
    PartSource huge;
    huge.size = (uint64_t(5) << 40) + 1;
    huge.read = [](uint64_t, size_t, Bytes &) { return Status::good(); };
    ResumeRecord rec4;
    CHECK_EQ(uploadInParts(*s, "big/i", huge, rec4).status.code, Status::BadArgument);
    CHECK_EQ(uploadInParts(*s, "big/j", memorySource(data), rec4, {}, nullptr, 5 * kMiB - 1).status.code, Status::BadArgument);
    CHECK_EQ(uploadInParts(*s, "big/k", memorySource(data), rec4, {}, nullptr, kMaxPartSize + 1).status.code, Status::BadArgument);
}
