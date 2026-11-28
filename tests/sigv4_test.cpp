// SigV4 against the published examples in Amazon's documentation ("Signature
// Calculations for the Authorization Header: Transferring Payload in a Single
// Chunk", the examplebucket requests), then the encoding rules our own S3
// requests depend on.
#include <algorithm>
#include <cstring>
#include "check.h"
#include "sigv4.h"

using namespace jd;

namespace {

const char *kAccess = "AKIAIOSFODNN7EXAMPLE";
const char *kSecret = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
const char *kEmptyHash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

SigV4Request base(const std::string &method, const std::string &path) {
    SigV4Request r;
    r.method = method;
    r.path = path;
    r.accessKeyId = kAccess;
    r.secret = reinterpret_cast<const uint8_t *>(kSecret);
    r.secretSize = std::strlen(kSecret);
    r.region = "us-east-1";
    r.date = "20130524T000000Z";
    return r;
}

}  // namespace

TEST(sigv4_documented_get_object) {
    SigV4Request r = base("GET", "/test.txt");
    r.headers = {{"Host", "examplebucket.s3.amazonaws.com"},
                 {"Range", "bytes=0-9"},
                 {"x-amz-content-sha256", kEmptyHash},
                 {"x-amz-date", "20130524T000000Z"}};
    r.payloadHash = kEmptyHash;
    SigV4Signature s = signV4(r);
    CHECK_EQ(s.canonicalRequest,
             std::string("GET\n/test.txt\n\nhost:examplebucket.s3.amazonaws.com\nrange:bytes=0-9\n"
                         "x-amz-content-sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\n"
                         "x-amz-date:20130524T000000Z\n\nhost;range;x-amz-content-sha256;x-amz-date\n"
                         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(s.stringToSign,
             std::string("AWS4-HMAC-SHA256\n20130524T000000Z\n20130524/us-east-1/s3/aws4_request\n"
                         "7344ae5b7ee6c3e7e6b0fe0640412a37625d1fbfff95c48bbb2dc43964946972"));
    CHECK_EQ(s.signature, std::string("f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41"));
    CHECK_EQ(s.authorization,
             std::string("AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request,"
                         "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date,"
                         "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41"));
}

TEST(sigv4_documented_put_object) {
    const std::string body = "Welcome to Amazon S3.";
    const std::string hash = sha256Hex(reinterpret_cast<const uint8_t *>(body.data()), body.size());
    CHECK_EQ(hash, std::string("44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072"));
    SigV4Request r = base("PUT", "/test$file.text");
    r.headers = {{"Date", "Fri, 24 May 2013 00:00:00 GMT"},
                 {"Host", "examplebucket.s3.amazonaws.com"},
                 {"x-amz-date", "20130524T000000Z"},
                 {"x-amz-storage-class", "REDUCED_REDUNDANCY"},
                 {"x-amz-content-sha256", hash}};
    r.payloadHash = hash;
    SigV4Signature s = signV4(r);
    CHECK_EQ(s.canonicalRequest,
             std::string("PUT\n/test%24file.text\n\ndate:Fri, 24 May 2013 00:00:00 GMT\nhost:examplebucket.s3.amazonaws.com\n"
                         "x-amz-content-sha256:44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072\n"
                         "x-amz-date:20130524T000000Z\nx-amz-storage-class:REDUCED_REDUNDANCY\n\n"
                         "date;host;x-amz-content-sha256;x-amz-date;x-amz-storage-class\n"
                         "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072"));
    CHECK_EQ(s.stringToSign,
             std::string("AWS4-HMAC-SHA256\n20130524T000000Z\n20130524/us-east-1/s3/aws4_request\n"
                         "9e0e90d9c76de8fa5b200d8c849cd5b8dc7a3be3951ddb7f6a76b4158342019d"));
    CHECK_EQ(s.signature, std::string("98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd"));
}

TEST(sigv4_documented_query_requests) {
    SigV4Request life = base("GET", "/");
    life.query = {{"lifecycle", ""}};
    life.headers = {{"host", "examplebucket.s3.amazonaws.com"}, {"x-amz-date", "20130524T000000Z"}, {"x-amz-content-sha256", kEmptyHash}};
    life.payloadHash = kEmptyHash;
    SigV4Signature a = signV4(life);
    CHECK_EQ(a.canonicalRequest.substr(0, 17), std::string("GET\n/\nlifecycle=\n"));
    CHECK_EQ(a.stringToSign.substr(a.stringToSign.size() - 64),
             std::string("9766c798316ff2757b517bc739a67f6213b4ab36dd5da2f94eaebf79c77395ca"));
    CHECK_EQ(a.signature, std::string("fea454ca298b7da1c68078a5d1bdbfbbe0d65c699e0f91ac7a200a0136783543"));

    SigV4Request ls = base("GET", "/");
    ls.query = {{"prefix", "J"}, {"max-keys", "2"}};  // given out of order on purpose
    ls.headers = life.headers;
    ls.payloadHash = kEmptyHash;
    SigV4Signature b = signV4(ls);
    CHECK_EQ(b.canonicalRequest.substr(0, 26), std::string("GET\n/\nmax-keys=2&prefix=J\n"));
    CHECK_EQ(b.stringToSign.substr(b.stringToSign.size() - 64),
             std::string("df57d21db20da04d7fa30298dd4488ba3a2b47ca3a489c74750e0f1e7df1b9b7"));
    CHECK_EQ(b.signature, std::string("34b48302e7b5fa45bde8084f4b7868a86f0a534bc59db6670ed5711ef69dc6f7"));
}

TEST(sigv4_key_encoding) {
    CHECK_EQ(uriEncode("a b", true), std::string("a%20b"));
    CHECK_EQ(uriEncode("a+b", true), std::string("a%2Bb"));
    CHECK_EQ(uriEncode("dir/sub dir/f.txt", true), std::string("dir/sub%20dir/f.txt"));
    CHECK_EQ(uriEncode("dir/f", false), std::string("dir%2Ff"));
    CHECK_EQ(uriEncode("caf\xC3\xA9", true), std::string("caf%C3%A9"));  // UTF-8 bytes, upper-case hex
    CHECK_EQ(uriEncode("\xE2\x82\xAC", true), std::string("%E2%82%AC"));
    CHECK_EQ(uriEncode("~tilde-_.", true), std::string("~tilde-_."));    // unreserved: left alone
    CHECK_EQ(uriEncode("100%", true), std::string("100%25"));
    CHECK_EQ(uriEncode("a&b=c?d#e*f'g(h)!", true), std::string("a%26b%3Dc%3Fd%23e%2Af%27g%28h%29%21"));
    CHECK_EQ(uriEncode(std::string("a\0b", 3), true), std::string("a%00b"));
    CHECK_EQ(uriEncode("", true), std::string(""));
    CHECK_EQ(uriEncode("//", true), std::string("//"));  // slashes are the caller's business
}

TEST(sigv4_query_rules) {
    CHECK_EQ(canonicalQuery({}), std::string(""));
    CHECK_EQ(canonicalQuery({{"prefix", ""}}), std::string("prefix="));             // empty value keeps its "="
    CHECK_EQ(canonicalQuery({{"b", "2"}, {"a", "1"}}), std::string("a=1&b=2"));
    CHECK_EQ(canonicalQuery({{"a", "2"}, {"a", "1"}}), std::string("a=1&a=2"));       // same name: by value
    CHECK_EQ(canonicalQuery({{"prefix", "a b+c/d"}}), std::string("prefix=a%20b%2Bc%2Fd"));
    CHECK_EQ(canonicalQuery({{"continuation-token", "1/ab+cd=="}}), std::string("continuation-token=1%2Fab%2Bcd%3D%3D"));
    // sorted after encoding, as bytes: "A" (0x41) < "_" (0x5F) < "a" (0x61)
    CHECK_EQ(canonicalQuery({{"a", "x"}, {"_", "x"}, {"A", "x"}}), std::string("A=x&_=x&a=x"));
    // "a b" encodes to "a%20b", which sorts before "a+b" ("a%2Bb")? '0' < 'B': yes
    CHECK_EQ(canonicalQuery({{"a+b", "1"}, {"a b", "1"}}), std::string("a%20b=1&a%2Bb=1"));
}

TEST(sigv4_header_rules) {
    SigV4Request r = base("GET", "/k");
    r.headers = {{"X-Amz-Date", "20130524T000000Z"}, {"HOST", "  h.example  "}, {"Range", "bytes=0-1"},
                 {"x-amz-content-sha256", kEmptyHash}, {"if-none-match", "a   b \t c"}};
    r.payloadHash = kEmptyHash;
    SigV4Signature s = signV4(r);
    CHECK_EQ(s.signedHeaders, std::string("host;if-none-match;range;x-amz-content-sha256;x-amz-date"));
    CHECK(s.canonicalRequest.find("host:h.example\n") != std::string::npos);        // trimmed, lower-cased name
    CHECK(s.canonicalRequest.find("if-none-match:a b c\n") != std::string::npos);   // runs of spaces folded
    // the order the caller lists them in never matters
    SigV4Request r2 = r;
    std::reverse(r2.headers.begin(), r2.headers.end());
    CHECK_EQ(signV4(r2).signature, s.signature);
    // a different secret, region, date, or path gives a different signature
    SigV4Request other = r;
    other.region = "eu-west-1";
    CHECK(signV4(other).signature != s.signature);
    other = r;
    other.path = "/k2";
    CHECK(signV4(other).signature != s.signature);
    other = r;
    other.date = "20130525T000000Z";
    CHECK(signV4(other).signature != s.signature);
    const char *s2 = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEz";
    other = r;
    other.secret = reinterpret_cast<const uint8_t *>(s2);
    CHECK(signV4(other).signature != s.signature);
    // the secret itself never appears in what is signed or sent
    CHECK(s.authorization.find(kSecret) == std::string::npos);
    CHECK(s.canonicalRequest.find(kSecret) == std::string::npos);
}

TEST(sigv4_date_and_hash) {
    CHECK_EQ(amzDate(0), std::string("19700101T000000Z"));
    CHECK_EQ(amzDate(1369353600), std::string("20130524T000000Z"));
    CHECK_EQ(amzDate(951782400), std::string("20000229T000000Z"));        // a leap day
    CHECK_EQ(amzDate(1709164800 + 86399), std::string("20240229T235959Z"));
    CHECK_EQ(amzDate(1709251200), std::string("20240301T000000Z"));
    CHECK_EQ(amzDate(4102444799), std::string("20991231T235959Z"));
    CHECK_EQ(sha256Hex(Bytes()), std::string(kEmptyHash));
}

// ---- time-limited links ("Authenticating Requests: Using Query Parameters", the examplebucket GET)

namespace {

PresignRequest link(const std::string &path, int64_t seconds) {
    PresignRequest r;
    r.host = "examplebucket.s3.amazonaws.com";
    r.path = path;
    r.accessKeyId = kAccess;
    r.secret = reinterpret_cast<const uint8_t *>(kSecret);
    r.secretSize = std::strlen(kSecret);
    r.region = "us-east-1";
    r.date = "20130524T000000Z";
    r.expiresSeconds = seconds;
    return r;
}

}  // namespace

TEST(presignPublishedExample) {
    const std::string q = presignGetQuery(link("/test.txt", 86400));
    CHECK_EQ(q,
             "X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=AKIAIOSFODNN7EXAMPLE%2F20130524%2Fus-east-1%2Fs3%2Faws4_request"
             "&X-Amz-Date=20130524T000000Z&X-Amz-Expires=86400"
             "&X-Amz-Signature=aeeed9bbccd4d02ee5c0109b86d86835f995330da4c265957d157751f604d404&X-Amz-SignedHeaders=host");
}

TEST(presignExpiryBounds) {
    CHECK(presignGetQuery(link("/a", 0)).empty());
    CHECK(presignGetQuery(link("/a", -5)).empty());
    CHECK(presignGetQuery(link("/a", kMaxPresignSeconds + 1)).empty());
    CHECK(!presignGetQuery(link("/a", 1)).empty());
    CHECK(!presignGetQuery(link("/a", kMaxPresignSeconds)).empty());
    CHECK_EQ(kMaxPresignSeconds, int64_t(604800));
    PresignRequest bad = link("/a", 60);
    bad.date = "2013";
    CHECK(presignGetQuery(bad).empty());
}

TEST(presignEncodingAndSecret) {
    const std::string plain = presignGetQuery(link("/a/b.txt", 60));
    // each part of the request moves the signature
    CHECK(plain != presignGetQuery(link("/a/c.txt", 60)));
    CHECK(plain != presignGetQuery(link("/a/b.txt", 61)));
    PresignRequest port = link("/a/b.txt", 60);
    port.host += ":9000";
    CHECK(plain != presignGetQuery(port));
    // a path with a space, a tilde, a plus, and a non-ASCII letter is signed in its encoded form: the same
    // request as the signer builds by hand gives the same signature
    const std::string odd = "/dir one/\xC3\xBC~+.txt";
    SigV4Request sr;
    sr.method = "GET";
    sr.path = odd;
    sr.query = {{"X-Amz-Algorithm", "AWS4-HMAC-SHA256"},
                {"X-Amz-Credential", std::string(kAccess) + "/20130524/us-east-1/s3/aws4_request"},
                {"X-Amz-Date", "20130524T000000Z"}, {"X-Amz-Expires", "60"}, {"X-Amz-SignedHeaders", "host"}};
    sr.headers = {{"host", "examplebucket.s3.amazonaws.com"}};
    sr.payloadHash = "UNSIGNED-PAYLOAD";
    sr.accessKeyId = kAccess;
    sr.secret = reinterpret_cast<const uint8_t *>(kSecret);
    sr.secretSize = std::strlen(kSecret);
    sr.region = "us-east-1";
    sr.date = "20130524T000000Z";
    const SigV4Signature s = signV4(sr);
    CHECK(s.canonicalRequest.find("GET\n/dir%20one/%C3%BC~%2B.txt\n") == 0);
    const std::string q = presignGetQuery(link(odd, 60));
    CHECK(q.find("X-Amz-Signature=" + s.signature) != std::string::npos);
    // the link holds the key id and a signature, never the secret or any piece of it
    for (const std::string &part : {std::string(kSecret), std::string(kSecret).substr(0, 12), std::string(kSecret).substr(20)})
        CHECK(q.find(part) == std::string::npos);
    CHECK(q.find("%2F") != std::string::npos);  // the slashes in the credential scope are encoded
}
