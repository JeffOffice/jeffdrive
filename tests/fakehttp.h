// Fake network layers for S3Store tests: one plays scripted replies, one is a
// small honest S3 in memory. Neither opens a socket.
#pragma once
#include <deque>
#include <functional>
#include <map>
#include <set>
#include "http.h"
#include "sigv4.h"

namespace jdtest {

inline jd::Bytes toBytes(const std::string &s) { return jd::Bytes(s.begin(), s.end()); }

inline jd::HttpResult reply(int status, const std::string &body = "", jd::HttpHeaders headers = {}) {
    jd::HttpResult r;
    r.response.status = status;
    r.response.body = toBytes(body);
    r.response.headers = std::move(headers);
    r.response.headers.emplace_back("etag", "\"fake\"");
    return r;
}
// A reply whose Content-Length matches its body, as a real server's does.
inline jd::HttpResult okReply(int status, const std::string &body, jd::HttpHeaders headers = {}) {
    headers.emplace_back("content-length", std::to_string(body.size()));
    return reply(status, body, std::move(headers));
}
inline jd::HttpResult netError(jd::HttpError e) {
    jd::HttpResult r;
    r.error = e;
    r.message = "fake network error";
    return r;
}
inline std::string errorXml(const std::string &code) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>" + code + "</Code><Message>m</Message></Error>";
}

// A client that forwards to another one that the test keeps, for S3Store::open to own.
inline std::unique_ptr<jd::HttpClient> refTo(jd::HttpClient &target) {
    struct Ref : jd::HttpClient {
        jd::HttpClient &t;
        explicit Ref(jd::HttpClient &x) : t(x) {}
        jd::HttpResult perform(const jd::HttpRequest &r) override { return t.perform(r); }
    };
    return std::make_unique<Ref>(target);
}

// Plays replies in order; once they run out, `fallback` (or a 500) answers.
// Applies the body cap as a real client does and remembers the biggest body it
// handed back, so a test can show memory stayed bounded.
class FakeHttp : public jd::HttpClient {
public:
    using Handler = std::function<jd::HttpResult(const jd::HttpRequest &)>;
    std::deque<Handler> script;
    Handler fallback;
    std::vector<jd::HttpRequest> seen;
    size_t biggestBodyHanded = 0;

    void then(jd::HttpResult r) { script.push_back([r](const jd::HttpRequest &) { return r; }); }
    jd::HttpResult perform(const jd::HttpRequest &req) override {
        seen.push_back(req);
        jd::HttpResult r;
        if (!script.empty()) { Handler h = script.front(); script.pop_front(); r = h(req); }
        else if (fallback) r = fallback(req);
        else r = reply(500);
        jd::capBody(r.response, req.maxBody);
        biggestBodyHanded = std::max(biggestBodyHanded, r.response.body.size());
        return r;
    }
    std::unique_ptr<jd::HttpClient> ref() { return refTo(*this); }
};

inline std::string pctDecode(const std::string &s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            o += char(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else o += s[i];
    }
    return o;
}
inline std::string xmlEscape(const std::string &s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else o += c;
    }
    return o;
}
inline std::string urlEncodeKey(const std::string &s) {  // as a list reply with encoding-type=url writes keys
    std::string o = jd::uriEncode(s, true);
    std::string r;
    for (size_t i = 0; i < o.size(); ++i) {
        if (o.compare(i, 3, "%20") == 0) { r += '+'; i += 2; }
        else r += o[i];
    }
    return r;
}

// An honest bucket: path-style or virtual-host URLs, put, get with ranges,
// head, delete, conditional put, and list v2 with paging. It checks that the
// payload hash header matches the body and that the request is signed.
class FakeS3 : public jd::HttpClient {
public:
    std::string bucket = "bkt";
    bool pathStyle = true;
    bool honorsIfNoneMatch = true;
    size_t serverPageSize = 1000;
    std::map<std::string, jd::Bytes> objects;  // full keys
    std::vector<std::string> problems;         // what the fake found wrong with a request
    int requests = 0;

    std::unique_ptr<jd::HttpClient> ref() { return refTo(*this); }
    jd::HttpResult perform(const jd::HttpRequest &req) override {
        ++requests;
        std::string url = req.url;
        size_t p = url.find("://");
        size_t slash = url.find('/', p + 3);
        std::string host = url.substr(p + 3, slash - p - 3);
        std::string rest = url.substr(slash);
        std::string rawPath = rest.substr(0, rest.find('?'));
        std::string rawQuery = rest.find('?') == std::string::npos ? "" : rest.substr(rest.find('?') + 1);
        std::string path = pctDecode(rawPath);
        if (rawPath != jd::uriEncode(path, true)) problems.push_back("path not canonically encoded: " + rawPath);
        std::string key;
        if (pathStyle) {
            std::string pre = "/" + bucket;
            if (path.compare(0, pre.size(), pre) != 0) return reply(404, errorXml("NoSuchBucket"));
            key = path.size() > pre.size() ? path.substr(pre.size() + 1) : "";
        } else {
            if (host.compare(0, bucket.size() + 1, bucket + ".") != 0) return reply(404, errorXml("NoSuchBucket"));
            key = path.substr(1);
        }
        auto header = [&](const std::string &n) {
            for (auto &h : req.headers) if (h.first == n) return h.second;
            return std::string();
        };
        if (header("x-amz-content-sha256") != jd::sha256Hex(req.body)) problems.push_back("payload hash mismatch");
        if (header("authorization").compare(0, 16, "AWS4-HMAC-SHA256") != 0) problems.push_back("unsigned");
        if (header("host") != host) problems.push_back("host header differs from the URL");
        if (header("x-amz-date").size() != 16) problems.push_back("no date");

        jd::QueryParams q;
        for (size_t i = 0; i < rawQuery.size();) {
            size_t e = rawQuery.find('&', i);
            if (e == std::string::npos) e = rawQuery.size();
            std::string kv = rawQuery.substr(i, e - i);
            size_t eq = kv.find('=');
            q.emplace_back(pctDecode(kv.substr(0, eq)), eq == std::string::npos ? "" : pctDecode(kv.substr(eq + 1)));
            i = e + 1;
        }
        auto qv = [&](const std::string &n) {
            for (auto &x : q) if (x.first == n) return x.second;
            return std::string();
        };
        if (!rawQuery.empty() && rawQuery != jd::canonicalQuery(q)) problems.push_back("query not canonical");

        if (key.empty() && req.method == "GET") return list(q, qv);
        if (req.method == "PUT") {
            if (!header("if-none-match").empty() && honorsIfNoneMatch && objects.count(key))
                return reply(412, errorXml("PreconditionFailed"));
            objects[key] = req.body;
            return okReply(200, "");
        }
        if (req.method == "DELETE") { objects.erase(key); return okReply(204, ""); }
        auto it = objects.find(key);
        if (it == objects.end()) return req.method == "HEAD" ? reply(404) : okReply(404, errorXml("NoSuchKey"));
        const jd::Bytes &o = it->second;
        if (req.method == "HEAD") {
            jd::HttpResult r = reply(200, "", {{"content-length", std::to_string(o.size())}});
            return r;
        }
        std::string range = header("range");
        if (range.empty()) return okReply(200, std::string(o.begin(), o.end()));
        uint64_t a, b;
        std::string spec = range.substr(6);
        if (spec[0] == '-') {
            uint64_t n = std::stoull(spec.substr(1));
            if (o.empty()) return reply(416, errorXml("InvalidRange"));
            a = o.size() > n ? o.size() - n : 0;
            b = o.size() - 1;
        } else {
            size_t dash = spec.find('-');
            a = std::stoull(spec.substr(0, dash));
            b = dash + 1 < spec.size() ? std::stoull(spec.substr(dash + 1)) : o.size() - 1;
            if (a >= o.size()) return reply(416, errorXml("InvalidRange"));
            b = std::min<uint64_t>(b, o.size() - 1);
        }
        std::string body(o.begin() + long(a), o.begin() + long(b + 1));
        return okReply(206, body, {{"content-range", "bytes " + std::to_string(a) + "-" + std::to_string(b) + "/" + std::to_string(o.size())}});
    }

private:
    template <class F>
    jd::HttpResult list(const jd::QueryParams &, F qv) {
        std::string prefix = qv("prefix"), after = qv("start-after"), token = qv("continuation-token");
        if (!token.empty()) after = pctDecode(token);  // the token is the last key, opaque to the client
        size_t max = std::min<size_t>(serverPageSize, qv("max-keys").empty() ? 1000 : std::stoul(qv("max-keys")));
        bool url = qv("encoding-type") == "url";
        std::string x = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><ListBucketResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Name>" +
                        bucket + "</Name><Prefix>" + xmlEscape(prefix) + "</Prefix>";
        if (url) x += "<EncodingType>url</EncodingType>";
        size_t n = 0;
        bool more = false;
        std::string lastKey;
        const bool delim = qv("delimiter") == "/";
        for (auto &kv : objects) {
            if (kv.first.compare(0, prefix.size(), prefix) != 0) continue;
            if (!after.empty() && (kv.first <= after || (delim && after.back() == '/' && kv.first.compare(0, after.size(), after) == 0))) continue;
            if (delim) {  // folders only: a key with a "/" after the prefix is shown as its folder, once
                size_t slash = kv.first.find('/', prefix.size());
                if (slash == std::string::npos) continue;
                std::string cp = kv.first.substr(0, slash + 1);
                if (cp == lastKey) continue;
                if (n == max) { more = true; break; }
                x += "<CommonPrefixes><Prefix>" + (url ? urlEncodeKey(cp) : xmlEscape(cp)) + "</Prefix></CommonPrefixes>";
                lastKey = cp;
                ++n;
                continue;
            }
            if (n == max) { more = true; break; }
            x += "<Contents><Key>" + (url ? urlEncodeKey(kv.first) : xmlEscape(kv.first)) + "</Key><Size>" +
                 std::to_string(kv.second.size()) + "</Size><StorageClass>STANDARD</StorageClass></Contents>";
            lastKey = kv.first;
            ++n;
        }
        x += "<KeyCount>" + std::to_string(n) + "</KeyCount><IsTruncated>" + (more ? "true" : "false") + "</IsTruncated>";
        // (for folders the token is the folder; the next page skips keys inside it as well)
        if (more) x += "<NextContinuationToken>" + jd::uriEncode(lastKey, false) + "</NextContinuationToken>";
        x += "</ListBucketResult>";
        return okReply(200, x, {{"content-type", "application/xml"}});
    }
};

}  // namespace jdtest
