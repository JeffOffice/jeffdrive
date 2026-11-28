// AWS Signature Version 4, header form, as every S3-compatible service wants
// it. The hash and the HMAC are libsodium's; what is written here is the
// request text that gets signed ("canonical request"), the "string to sign",
// and the key chain. Every request is signed with the hash of its payload;
// there is no "unsigned payload" mode.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "store.h"

namespace jd {

std::string hexOf(const uint8_t *data, size_t n);
std::string sha256Hex(const uint8_t *data, size_t n);
inline std::string sha256Hex(const Bytes &b) { return sha256Hex(b.data(), b.size()); }

// Percent-encodes every byte except A-Z a-z 0-9 - _ . ~ (upper-case hex).
// With keepSlash, "/" is left as it is (for the path).
std::string uriEncode(const std::string &s, bool keepSlash);

using QueryParams = std::vector<std::pair<std::string, std::string>>;
// "name=value" pairs, names and values encoded, sorted by encoded name and
// then encoded value, joined by "&". An empty value gives "name=".
std::string canonicalQuery(const QueryParams &params);

// "20130524T000000Z" for seconds since 1970 (UTC), without the system's time functions.
std::string amzDate(int64_t unixSeconds);

struct SigV4Request {
    std::string method;
    std::string path;           // the object path as it is, not encoded, starting with "/"
    QueryParams query;          // as they are, not encoded
    // Every header that is signed: at least host, x-amz-content-sha256, and
    // x-amz-date. Names in any case, values with any spacing; both are
    // normalized here.
    std::vector<std::pair<std::string, std::string>> headers;
    std::string payloadHash;    // hex SHA-256 of the body
    std::string accessKeyId;
    const uint8_t *secret = nullptr;  // not copied; the caller keeps it alive and wipes it
    size_t secretSize = 0;
    std::string region;
    std::string service = "s3";
    std::string date;           // as amzDate() gives it
};

struct SigV4Signature {
    std::string canonicalRequest;
    std::string stringToSign;
    std::string signature;      // hex
    std::string signedHeaders;  // "host;x-amz-content-sha256;x-amz-date"
    std::string authorization;  // the value of the Authorization header
};

SigV4Signature signV4(const SigV4Request &r);

// A time-limited link: the same signing with everything in the query string, for a GET that anyone
// holding the link can make until it runs out. The secret signs the link and is never in it.
struct PresignRequest {
    std::string host;           // as in the URL, with the port if it is not the scheme's own
    std::string path;           // the object path as it is, not encoded, starting with "/"
    std::string accessKeyId;
    const uint8_t *secret = nullptr;
    size_t secretSize = 0;
    std::string region;
    std::string service = "s3";
    std::string date;           // as amzDate() gives it
    int64_t expiresSeconds = 0;
};
constexpr int64_t kMaxPresignSeconds = 7 * 24 * 3600;

// The query string for the link ("X-Amz-Algorithm=...&X-Amz-Signature=..."), names in sorted order,
// or "" when the expiry is outside 1 second to 7 days.
std::string presignGetQuery(const PresignRequest &r);

}  // namespace jd
