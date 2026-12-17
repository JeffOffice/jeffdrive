// Fake network layers for S3Store tests: one plays scripted replies, one is a
// small honest S3 in memory. Neither opens a socket.
#pragma once
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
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
        bool downloadLimited() const override { return t.downloadLimited(); }
        bool uploadLimited() const override { return t.uploadLimited(); }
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
    // A service that refuses a request carrying If-None-Match (Backblaze B2: 501 NotImplemented).
    bool refusesIfNoneMatch = false;
    int refuseStatus = 501;
    std::string refuseCode = "NotImplemented";
    std::string refuseMessage = "A header you provided implies functionality that is not implemented";
    int conditionalRequests = 0;  // requests that carried If-None-Match
    size_t serverPageSize = 1000;
    std::map<std::string, jd::Bytes> objects;  // full keys
    std::vector<std::string> problems;         // what the fake found wrong with a request
    int requests = 0;
    // What a service that does more or less than the honest one does. Tests set these.
    bool multipart = true;                    // false: the upload calls answer 501 NotImplemented
    bool presign = true;                      // false: a link's query is ignored and the request is refused
    bool suffixRange = true;                  // false: a "bytes=-N" range is refused
    int64_t nowSeconds = 1369353600;          // the fake's clock, for a link's expiry
    // LastModified: a key's own stamp (seconds) if a test set one in `modified`, else the fake's clock at the write.
    std::map<std::string, int64_t> modified;
    bool listLastModified = true;             // false: a list reply carries no LastModified (a service that leaves it out)
    bool copySupported = true;                // false: CopyObject answers 501 NotImplemented
    std::string versioningReply;              // body of GetBucketVersioning ("": an empty configuration)
    int versioningStatus = 200;               // anything else: that status with an error body naming versioningCode
    std::string versioningCode = "NotImplemented";
    std::string lifecycleReply;               // body of GetBucketLifecycleConfiguration; "": 404 NoSuchLifecycleConfiguration
    int lifecycleStatus = 200;
    std::string lifecycleCode = "NotImplemented";
    std::string dateHeader;                   // when set, every answer carries it as its Date
    std::function<std::optional<jd::HttpResult>(const jd::HttpRequest &)> intercept;  // answers instead of the fake
    std::vector<int> partsReceived;           // the part number of every part upload, in order
    std::vector<std::string> methodsSeen;     // "METHOD url" of every request
    struct Upload { std::string key; std::map<int, jd::Bytes> parts; };
    std::map<std::string, Upload> uploads;
    bool listUploadsByWholeNameOnly = false;  // as MinIO: a listing finds an unfinished upload only if the prefix is its whole key
    int nextUpload = 1;

    std::unique_ptr<jd::HttpClient> ref() { return refTo(*this); }
    // The fake's own state is kept under a lock (two threads of a model may ask at once); an intercept runs outside it, so one
    // that waits does not hold the other thread back. Tests read the fields once the requests they care about are done.
    std::mutex mu;
    int requestCount() { std::lock_guard<std::mutex> lock(mu); return requests; }
    // What a test reads or changes from outside while a model's worker threads may be inside the fake: each takes the lock, none
    // calls back into test code. (A field read directly is safe only before any worker exists, or after the requests it shows are done.)
    void putObject(const std::string &key, jd::Bytes bytes) { std::lock_guard<std::mutex> lock(mu); objects[key] = std::move(bytes); }
    void eraseObject(const std::string &key) { std::lock_guard<std::mutex> lock(mu); objects.erase(key); }
    void clearObjects() { std::lock_guard<std::mutex> lock(mu); objects.clear(); }
    bool hasObject(const std::string &key) { std::lock_guard<std::mutex> lock(mu); return objects.count(key) != 0; }
    size_t objectCount() { std::lock_guard<std::mutex> lock(mu); return objects.size(); }
    std::map<std::string, jd::Bytes> objectsSnapshot() { std::lock_guard<std::mutex> lock(mu); return objects; }
    std::vector<std::string> objectKeys()
    {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<std::string> out;
        for (const auto &o : objects) out.push_back(o.first);
        return out;
    }
    size_t uploadCount() { std::lock_guard<std::mutex> lock(mu); return uploads.size(); }
    std::vector<std::string> methodsSnapshot() { std::lock_guard<std::mutex> lock(mu); return methodsSeen; }
    void setIntercept(std::function<std::optional<jd::HttpResult>(const jd::HttpRequest &)> f) { std::lock_guard<std::mutex> lock(mu); intercept = std::move(f); }
    void setDateHeader(const std::string &d) { std::lock_guard<std::mutex> lock(mu); dateHeader = d; }
    jd::HttpResult perform(const jd::HttpRequest &req) override {
        {
            std::lock_guard<std::mutex> lock(mu);
            ++requests;
            methodsSeen.push_back(req.method + " " + req.url);
        }
        jd::HttpResult r;
        std::optional<jd::HttpResult> o;
        std::function<std::optional<jd::HttpResult>(const jd::HttpRequest &)> hook;
        {
            std::lock_guard<std::mutex> lock(mu);
            hook = intercept;
        }
        if (hook) o = hook(req);
        if (o) r = *o;
        else {
            std::lock_guard<std::mutex> lock(mu);
            r = handle(req);
        }
        std::lock_guard<std::mutex> lock(mu);
        if (!dateHeader.empty()) r.response.headers.emplace_back("date", dateHeader);
        jd::capBody(r.response, req.maxBody);
        return r;
    }

    // "2013-05-24T00:00:00.000Z", as a list reply writes a time.
    static std::string isoTime(int64_t t) {
        std::time_t tt = std::time_t(t);
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &tt);
#else
        gmtime_r(&tt, &tm);
#endif
        char buf[40];
        std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.000Z", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        return buf;
    }
    // "Fri, 24 May 2013 00:00:00 GMT", as a Date header writes a time.
    static std::string httpDate(int64_t t) {
        std::time_t tt = std::time_t(t);
        std::tm tm{};
#ifdef _WIN32
        gmtime_s(&tm, &tt);
#else
        gmtime_r(&tt, &tm);
#endif
        char buf[48];
        std::strftime(buf, sizeof buf, "%a, %d %b %Y %H:%M:%S GMT", &tm);
        return buf;
    }
    static std::string etagOf(const jd::Bytes &b) { return "\"" + jd::sha256Hex(b).substr(0, 32) + "\""; }

private:
    jd::HttpResult handle(const jd::HttpRequest &req) {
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
        const bool link = rawQuery.find("X-Amz-Signature") != std::string::npos;
        if (!link) {
            if (header("x-amz-content-sha256") != jd::sha256Hex(req.payload())) problems.push_back("payload hash mismatch");
            if (header("authorization").compare(0, 16, "AWS4-HMAC-SHA256") != 0) problems.push_back("unsigned");
            if (header("host") != host) problems.push_back("host header differs from the URL");
            if (header("x-amz-date").size() != 16) problems.push_back("no date");
        }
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
        auto has = [&](const std::string &n) {
            for (auto &x : q) if (x.first == n) return true;
            return false;
        };
        if (has("X-Amz-Signature")) {  // a time-limited link: no signing headers, the query says it all
            if (!presign || req.method != "GET") return reply(403, errorXml("AccessDenied"));
            if (!header("authorization").empty()) problems.push_back("a link with a header");
            int64_t expires = std::atoll(qv("X-Amz-Expires").c_str());
            if (qv("X-Amz-Algorithm") != "AWS4-HMAC-SHA256" || qv("X-Amz-Signature").size() != 64 || expires < 1 || expires > 604800)
                return reply(400, errorXml("AuthorizationQueryParametersError"));
            auto it0 = objects.find(key);
            if (it0 == objects.end()) return okReply(404, errorXml("NoSuchKey"));
            return okReply(200, std::string(it0->second.begin(), it0->second.end()));
        }
        if (has("uploads") || has("uploadId") || has("partNumber")) {
            if (!multipart) return reply(501, errorXml("NotImplemented"));
            return multipartCall(req, key, q, qv, has);
        }

        if (key.empty() && req.method == "GET" && has("versioning")) {
            if (versioningStatus != 200) return okReply(versioningStatus, errorXml(versioningCode));
            return okReply(200, versioningReply.empty() ? "<?xml version=\"1.0\"?><VersioningConfiguration xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"/>" : versioningReply);
        }
        if (key.empty() && req.method == "GET" && has("lifecycle")) {
            if (lifecycleStatus != 200) return okReply(lifecycleStatus, errorXml(lifecycleCode));
            if (lifecycleReply.empty()) return okReply(404, errorXml("NoSuchLifecycleConfiguration"));
            return okReply(200, lifecycleReply);
        }
        if (key.empty() && req.method == "GET") return list(q, qv);
        if (req.method == "PUT" && !header("x-amz-copy-source").empty()) {
            if (!copySupported) return reply(501, errorXml("NotImplemented"));
            std::string src = pctDecode(header("x-amz-copy-source"));
            const std::string pre = "/" + bucket + "/";
            if (src.compare(0, pre.size(), pre) != 0) return okReply(404, errorXml("NoSuchBucket"));
            auto from = objects.find(src.substr(pre.size()));
            if (from == objects.end()) return okReply(404, errorXml("NoSuchKey"));
            objects[key] = from->second;
            modified.erase(key);
            return okReply(200, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><CopyObjectResult><LastModified>" + isoTime(nowSeconds) +
                                    "</LastModified><ETag>" + etagOf(from->second) + "</ETag></CopyObjectResult>");
        }
        if (req.method == "PUT") {
            if (!header("if-none-match").empty()) ++conditionalRequests;
            if (!header("if-none-match").empty() && refusesIfNoneMatch)
                return reply(refuseStatus, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><Error><Code>" + refuseCode + "</Code><Message>" + refuseMessage + "</Message></Error>");
            if (!header("if-none-match").empty() && honorsIfNoneMatch && objects.count(key))
                return reply(412, errorXml("PreconditionFailed"));
            objects[key] = req.payload();
            modified.erase(key);
            jd::HttpResult done = okReply(200, "");
            for (auto &h : done.response.headers) if (h.first == "etag") h.second = etagOf(req.payload());
            return done;
        }
        if (req.method == "DELETE") { objects.erase(key); modified.erase(key); return okReply(204, ""); }
        auto it = objects.find(key);
        if (it == objects.end()) return req.method == "HEAD" ? reply(404) : okReply(404, errorXml("NoSuchKey"));
        const jd::Bytes &o = it->second;
        // The object's own tag (a hash of its bytes); a read that carries If-Match is answered only if it still holds.
        const std::string tag = etagOf(o);
        auto tagged = [&](jd::HttpResult r) {
            for (auto &h : r.response.headers) if (h.first == "etag") h.second = tag;
            return r;
        };
        if (!header("if-match").empty() && header("if-match") != tag) return reply(412, errorXml("PreconditionFailed"));
        if (req.method == "HEAD") {
            jd::HttpResult r = reply(200, "", {{"content-length", std::to_string(o.size())}});
            return tagged(r);
        }
        std::string range = header("range");
        if (range.empty()) return tagged(okReply(200, std::string(o.begin(), o.end())));
        uint64_t a, b;
        std::string spec = range.substr(6);
        if (spec[0] == '-') {
            if (!suffixRange) return reply(416, errorXml("InvalidRange"));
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
        return tagged(okReply(206, body, {{"content-range", "bytes " + std::to_string(a) + "-" + std::to_string(b) + "/" + std::to_string(o.size())}}));
    }

private:
    template <class F, class H>
    jd::HttpResult multipartCall(const jd::HttpRequest &req, const std::string &key, const jd::QueryParams &, F qv, H has) {
        const std::string head = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>";
        auto xmlOk = [&](const std::string &x) { return okReply(200, x, {{"content-type", "application/xml"}}); };
        if (req.method == "POST" && has("uploads")) {
            std::string id = "up-" + std::to_string(nextUpload++);
            uploads[id].key = key;
            return xmlOk(head + "<InitiateMultipartUploadResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Bucket>" + bucket +
                         "</Bucket><Key>" + xmlEscape(key) + "</Key><UploadId>" + id + "</UploadId></InitiateMultipartUploadResult>");
        }
        if (req.method == "GET" && key.empty() && has("uploads")) {
            std::string prefix = qv("prefix");
            std::vector<std::pair<std::string, std::string>> all;  // key, id: in key order, then id
            for (auto &u : uploads)
                if (listUploadsByWholeNameOnly ? u.second.key == prefix : u.second.key.compare(0, prefix.size(), prefix) == 0) all.emplace_back(u.second.key, u.first);
            std::sort(all.begin(), all.end());
            const std::string keyMarker = qv("key-marker"), idMarker = qv("upload-id-marker");
            size_t max = qv("max-uploads").empty() ? 1000 : std::stoul(qv("max-uploads")), n = 0;
            std::string x = head + "<ListMultipartUploadsResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Bucket>" + bucket +
                            "</Bucket><EncodingType>url</EncodingType>";
            bool more = false;
            std::pair<std::string, std::string> last;
            for (auto &u : all) {
                if (!keyMarker.empty() && u <= std::make_pair(keyMarker, idMarker)) continue;
                if (n == max) { more = true; break; }
                x += "<Upload><Key>" + urlEncodeKey(u.first) + "</Key><UploadId>" + u.second + "</UploadId></Upload>";
                last = u;
                ++n;
            }
            x += std::string("<IsTruncated>") + (more ? "true" : "false") + "</IsTruncated>";
            if (more) x += "<NextKeyMarker>" + urlEncodeKey(last.first) + "</NextKeyMarker><NextUploadIdMarker>" + last.second + "</NextUploadIdMarker>";
            return xmlOk(x + "</ListMultipartUploadsResult>");
        }
        auto it = uploads.find(qv("uploadId"));
        if (it == uploads.end() || it->second.key != key) return okReply(404, errorXml("NoSuchUpload"));
        if (req.method == "PUT" && has("partNumber")) {
            int n = std::atoi(qv("partNumber").c_str());
            if (n < 1 || n > 10000) return okReply(400, errorXml("InvalidArgument"));
            partsReceived.push_back(n);
            it->second.parts[n] = req.payload();
            return reply(200, "", {{"etag", etagOf(req.payload())}});
        }
        if (req.method == "DELETE") { uploads.erase(it); return okReply(204, ""); }
        if (req.method == "GET") {
            std::string x = head + "<ListPartsResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Bucket>" + bucket + "</Bucket><Key>" +
                            xmlEscape(key) + "</Key>";
            int marker = std::atoi(qv("part-number-marker").c_str());
            size_t max = qv("max-parts").empty() ? 1000 : std::stoul(qv("max-parts")), n = 0;
            bool more = false;
            int last = 0;
            for (auto &p : it->second.parts) {
                if (p.first <= marker) continue;
                if (n == max) { more = true; break; }
                x += "<Part><PartNumber>" + std::to_string(p.first) + "</PartNumber><Size>" + std::to_string(p.second.size()) +
                     "</Size><ETag>&quot;" + etagOf(p.second).substr(1, 32) + "&quot;</ETag></Part>";
                last = p.first;
                ++n;
            }
            x += std::string("<IsTruncated>") + (more ? "true" : "false") + "</IsTruncated>";
            if (more) x += "<NextPartNumberMarker>" + std::to_string(last) + "</NextPartNumberMarker>";
            return xmlOk(x + "</ListPartsResult>");
        }
        if (req.method == "POST") {  // complete: the listed parts, in order, each with the tag it was given
            std::string body(req.payload().begin(), req.payload().end());
            jd::Bytes whole;
            int prev = 0;
            size_t at = 0;
            while ((at = body.find("<PartNumber>", at)) != std::string::npos) {
                int n = std::atoi(body.c_str() + at + 12);
                size_t e1 = body.find("<ETag>", at), e2 = body.find("</ETag>", at);
                std::string tag = pctDecode(body.substr(e1 + 6, e2 - e1 - 6));
                for (size_t k; (k = tag.find("&quot;")) != std::string::npos;) tag.replace(k, 6, "\"");
                auto part = it->second.parts.find(n);
                if (n <= prev || part == it->second.parts.end() || tag != etagOf(part->second))
                    return okReply(400, errorXml("InvalidPart"));
                bool lastPart = body.find("<PartNumber>", e2) == std::string::npos;
                if (!lastPart && part->second.size() < (size_t(5) << 20)) return okReply(400, errorXml("EntityTooSmall"));
                whole.insert(whole.end(), part->second.begin(), part->second.end());
                prev = n;
                at = e2;
            }
            if (prev == 0) return okReply(400, errorXml("MalformedXML"));
            objects[key] = std::move(whole);
            modified.erase(key);
            uploads.erase(it);
            return xmlOk(head + "<CompleteMultipartUploadResult xmlns=\"http://s3.amazonaws.com/doc/2006-03-01/\"><Bucket>" + bucket +
                         "</Bucket><Key>" + xmlEscape(key) + "</Key><ETag>&quot;x-2&quot;</ETag></CompleteMultipartUploadResult>");
        }
        return reply(405, errorXml("MethodNotAllowed"));
    }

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
            auto stamp = modified.find(kv.first);
            x += "<Contents><Key>" + (url ? urlEncodeKey(kv.first) : xmlEscape(kv.first)) + "</Key>" +
                 (listLastModified ? "<LastModified>" + isoTime(stamp == modified.end() ? nowSeconds : stamp->second) + "</LastModified>" : std::string()) + "<Size>" +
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
