#include "sigv4.h"
#include <sodium/core.h>
#include <sodium/crypto_auth_hmacsha256.h>
#include <sodium/crypto_hash_sha256.h>
#include <sodium/randombytes.h>
#include <sodium/utils.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace jd {

namespace {
void ensureSodium() {
    static const int ok = sodium_init();
    if (ok < 0) std::abort();
}
}  // namespace

std::string hexOf(const uint8_t *data, size_t n) {
    static const char *digits = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s += digits[data[i] >> 4];
        s += digits[data[i] & 15];
    }
    return s;
}

std::string sha256Hex(const uint8_t *data, size_t n) {
    ensureSodium();
    uint8_t h[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(h, data, n);
    return hexOf(h, sizeof h);
}

std::string uriEncode(const std::string &s, bool keepSlash) {
    static const char *digits = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) && c < 0x80) o += char(c);
        else if (c == '-' || c == '_' || c == '.' || c == '~') o += char(c);
        else if (c == '/' && keepSlash) o += '/';
        else {
            o += '%';
            o += digits[c >> 4];
            o += digits[c & 15];
        }
    }
    return o;
}

std::string canonicalQuery(const QueryParams &params) {
    std::vector<std::pair<std::string, std::string>> enc;
    for (const auto &p : params) enc.emplace_back(uriEncode(p.first, false), uriEncode(p.second, false));
    std::sort(enc.begin(), enc.end());
    std::string q;
    for (size_t i = 0; i < enc.size(); ++i) {
        if (i) q += '&';
        q += enc[i].first + "=" + enc[i].second;
    }
    return q;
}

std::string amzDate(int64_t t) {
    int64_t days = t / 86400, rem = t % 86400;
    if (rem < 0) { rem += 86400; --days; }
    // civil date from days since 1970-01-01 (proleptic Gregorian)
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) ++y;
    char buf[96];
    std::snprintf(buf, sizeof buf, "%04lld%02lld%02lldT%02lld%02lld%02lldZ", (long long)y, (long long)m, (long long)d,
                  (long long)(rem / 3600), (long long)(rem % 3600 / 60), (long long)(rem % 60));
    return buf;
}

namespace {

using Mac = uint8_t[crypto_auth_hmacsha256_BYTES];

void hmac(const uint8_t *key, size_t keySize, const std::string &msg, Mac out) {
    crypto_auth_hmacsha256_state st;
    crypto_auth_hmacsha256_init(&st, key, keySize);
    crypto_auth_hmacsha256_update(&st, reinterpret_cast<const uint8_t *>(msg.data()), msg.size());
    crypto_auth_hmacsha256_final(&st, out);
    sodium_memzero(&st, sizeof st);
}

std::string trimmed(const std::string &v) {
    size_t b = 0, e = v.size();
    while (b < e && (v[b] == ' ' || v[b] == '\t')) ++b;
    while (e > b && (v[e - 1] == ' ' || v[e - 1] == '\t')) --e;
    std::string o;
    bool space = false;
    for (size_t i = b; i < e; ++i) {  // runs of spaces become one
        if (v[i] == ' ' || v[i] == '\t') { space = true; continue; }
        if (space) o += ' ';
        space = false;
        o += v[i];
    }
    return o;
}

}  // namespace

SigV4Signature signV4(const SigV4Request &r) {
    ensureSodium();
    SigV4Signature out;
    std::vector<std::pair<std::string, std::string>> hs;
    for (const auto &h : r.headers) {
        std::string n = h.first;
        for (char &c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
        hs.emplace_back(n, trimmed(h.second));
    }
    std::sort(hs.begin(), hs.end());
    std::string canonHeaders;
    for (const auto &h : hs) {
        canonHeaders += h.first + ":" + h.second + "\n";
        if (!out.signedHeaders.empty()) out.signedHeaders += ';';
        out.signedHeaders += h.first;
    }
    out.canonicalRequest = r.method + "\n" + uriEncode(r.path, true) + "\n" + canonicalQuery(r.query) + "\n" +
                           canonHeaders + "\n" + out.signedHeaders + "\n" + r.payloadHash;
    const std::string day = r.date.substr(0, 8);
    const std::string scope = day + "/" + r.region + "/" + r.service + "/aws4_request";
    out.stringToSign = "AWS4-HMAC-SHA256\n" + r.date + "\n" + scope + "\n" +
                       sha256Hex(reinterpret_cast<const uint8_t *>(out.canonicalRequest.data()), out.canonicalRequest.size());
    // the key chain: HMAC("AWS4" + secret, day), then region, service, "aws4_request"
    std::string seed = "AWS4";
    seed.append(reinterpret_cast<const char *>(r.secret), r.secretSize);
    Mac k1, k2, k3, k4, sig;
    hmac(reinterpret_cast<const uint8_t *>(seed.data()), seed.size(), day, k1);
    sodium_memzero(&seed[0], seed.size());
    hmac(k1, sizeof k1, r.region, k2);
    hmac(k2, sizeof k2, r.service, k3);
    hmac(k3, sizeof k3, "aws4_request", k4);
    hmac(k4, sizeof k4, out.stringToSign, sig);
    out.signature = hexOf(sig, sizeof sig);
    sodium_memzero(k1, sizeof k1);
    sodium_memzero(k2, sizeof k2);
    sodium_memzero(k3, sizeof k3);
    sodium_memzero(k4, sizeof k4);
    out.authorization = "AWS4-HMAC-SHA256 Credential=" + r.accessKeyId + "/" + scope + ",SignedHeaders=" +
                        out.signedHeaders + ",Signature=" + out.signature;
    return out;
}

std::string presignGetQuery(const PresignRequest &r) {
    if (r.expiresSeconds < 1 || r.expiresSeconds > kMaxPresignSeconds || r.date.size() != 16) return std::string();
    const std::string scope = r.date.substr(0, 8) + "/" + r.region + "/" + r.service + "/aws4_request";
    SigV4Request sr;
    sr.method = "GET";
    sr.path = r.path;
    sr.query = {{"X-Amz-Algorithm", "AWS4-HMAC-SHA256"},
                {"X-Amz-Credential", r.accessKeyId + "/" + scope},
                {"X-Amz-Date", r.date},
                {"X-Amz-Expires", std::to_string(r.expiresSeconds)},
                {"X-Amz-SignedHeaders", "host"}};
    sr.headers = {{"host", r.host}};
    sr.payloadHash = "UNSIGNED-PAYLOAD";
    sr.accessKeyId = r.accessKeyId;
    sr.secret = r.secret;
    sr.secretSize = r.secretSize;
    sr.region = r.region;
    sr.service = r.service;
    sr.date = r.date;
    SigV4Signature sig = signV4(sr);
    sr.query.emplace_back("X-Amz-Signature", sig.signature);
    return canonicalQuery(sr.query);
}

}  // namespace jd
