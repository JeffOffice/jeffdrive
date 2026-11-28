#include "s3store.h"
#include <sodium/core.h>
#include <sodium/randombytes.h>
#include <sodium/utils.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <set>
#include <atomic>
#include <thread>
#include "sigv4.h"

namespace jd {

void SecretText::wipe() {
    if (!s_.empty()) sodium_memzero(&s_[0], s_.size());
    s_.clear();
}

namespace {

constexpr size_t kMaxKeyBytes = 1024;      // S3's own limit
constexpr size_t kMaxToken = 4096;
constexpr size_t kMaxPagesFloor = 64;      // pages a list may take, however small the limit
constexpr uint64_t kSmallBody = 16 * 1024; // room kept for error replies

Status fail(Status::Code c, const std::string &m) { return Status::error(c, m); }

void ensureSodium() {
    static const int ok = sodium_init();
    if (ok < 0) std::abort();
}

// ---- a small, strict XML reader ------------------------------------------
// Takes what S3 services send (elements, text, character references, an
// optional declaration) and nothing else: no DOCTYPE, comments, CDATA,
// processing instructions after the start, prefixed names, or entities of its
// own. Depth, element count, name length, and text length are bounded.
struct XmlLimits {
    size_t maxDepth = 8, maxElements = 60000, maxText = 8192, maxName = 64, maxAttr = 1024;
};

bool nameStart(char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; }
bool nameChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.'; }
bool xmlSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

void putUtf8(std::string &o, uint32_t cp) {
    if (cp < 0x80) o += char(cp);
    else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
    else { o += char(0xF0 | (cp >> 18)); o += char(0x80 | ((cp >> 12) & 63)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
}

// Appends the text between `b` and `e` with its references decoded. False on a bad one.
bool decodeText(const char *b, const char *e, std::string &out, size_t maxText) {
    while (b < e) {
        char c = *b;
        if (c != '&') {
            unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 && c != '\t' && c != '\n' && c != '\r') return false;
            out += c;
            ++b;
        } else {
            const char *semi = std::find(b, std::min(e, b + 12), ';');
            if (semi == e || semi == b + 12) return false;
            std::string ref(b + 1, semi);
            if (ref == "amp") out += '&';
            else if (ref == "lt") out += '<';
            else if (ref == "gt") out += '>';
            else if (ref == "quot") out += '"';
            else if (ref == "apos") out += '\'';
            else if (ref.size() >= 2 && ref[0] == '#') {
                bool hex = ref[1] == 'x';
                size_t from = hex ? 2 : 1;
                if (ref.size() == from) return false;
                uint32_t cp = 0;
                for (size_t i = from; i < ref.size(); ++i) {
                    int d = std::isdigit(static_cast<unsigned char>(ref[i])) ? ref[i] - '0'
                            : (hex && std::isxdigit(static_cast<unsigned char>(ref[i]))) ? (std::tolower(ref[i]) - 'a' + 10) : -1;
                    if (d < 0) return false;
                    cp = cp * (hex ? 16 : 10) + uint32_t(d);
                    if (cp > 0x10FFFF) return false;
                }
                if (cp == 0 || (cp >= 0xD800 && cp < 0xE000) || (cp < 0x20 && cp != 9 && cp != 10 && cp != 13)) return false;
                putUtf8(out, cp);
            } else return false;
            b = semi + 1;
        }
        if (out.size() > maxText) return false;
    }
    return true;
}

// Calls leaf(path, text) for every element with no children, as it closes.
// Returns "" or a short reason. leaf returning false stops with "refused".
std::string parseXml(const Bytes &body, const XmlLimits &lim,
                     const std::function<bool(const std::string &, std::string &&)> &leaf) {
    const char *p = reinterpret_cast<const char *>(body.data());
    const char *end = p + body.size();
    struct Open { std::string name; std::string text; bool hasChild = false; };
    std::vector<Open> stack;
    std::string path;
    size_t elements = 0;
    bool rootDone = false;
    auto skipSpace = [&] { while (p < end && xmlSpace(*p)) ++p; };
    skipSpace();
    if (end - p >= 5 && std::string(p, 5) == "<?xml") {
        const char *q = p + 5;
        while (q + 1 < end && !(q[0] == '?' && q[1] == '>')) ++q;
        if (q + 1 >= end) return "unterminated declaration";
        p = q + 2;
    }
    for (;;) {
        if (stack.empty()) {
            skipSpace();
            if (p == end) return rootDone ? "" : "no document";
            if (rootDone) return "text after the document";
        }
        if (p == end) return "document ends early";
        if (*p != '<') {
            const char *q = std::find(p, end, '<');
            if (stack.empty()) return "text outside the document";
            if (!decodeText(p, q, stack.back().text, lim.maxText)) return "bad text";
            p = q;
            continue;
        }
        ++p;
        if (p == end) return "document ends early";
        if (*p == '/') {
            ++p;
            const char *q = p;
            while (q < end && nameChar(*q)) ++q;
            if (stack.empty() || std::string(p, q) != stack.back().name) return "mismatched tag";
            p = q;
            while (p < end && xmlSpace(*p)) ++p;
            if (p == end || *p != '>') return "bad closing tag";
            ++p;
            Open o = std::move(stack.back());
            stack.pop_back();
            if (o.hasChild) {
                for (char c : o.text) if (!xmlSpace(c)) return "text mixed with elements";
            } else if (!leaf(path, std::move(o.text))) return "refused";
            path.resize(path.size() - o.name.size() - (stack.empty() ? 0 : 1));
            if (stack.empty()) rootDone = true;
            continue;
        }
        if (!nameStart(*p)) return "unsupported markup";  // "<!", "<?", prefixed names
        const char *q = p;
        while (q < end && nameChar(*q)) ++q;
        if (size_t(q - p) > lim.maxName) return "name too long";
        if (q < end && *q == ':') return "prefixed names are not accepted";
        std::string name(p, q);
        p = q;
        // attributes: name="value" or name='value', kept out of the way
        size_t attrBytes = 0;
        for (;;) {
            const char *s = p;
            while (p < end && xmlSpace(*p)) ++p;
            if (p == end) return "document ends early";
            if (*p == '>' || *p == '/') break;
            if (p == s || !nameStart(*p)) return "bad attribute";
            while (p < end && (nameChar(*p) || *p == ':')) ++p;
            if (p == end || *p != '=') return "bad attribute";
            ++p;
            if (p == end || (*p != '"' && *p != '\'')) return "bad attribute";
            char quote = *p++;
            const char *v = std::find(p, end, quote);
            if (v == end) return "bad attribute";
            attrBytes += size_t(v - p);
            if (attrBytes > lim.maxAttr || std::find(p, v, '<') != v) return "bad attribute";
            p = v + 1;
        }
        bool selfClose = false;
        if (*p == '/') {
            ++p;
            if (p == end || *p != '>') return "bad tag";
            selfClose = true;
        }
        ++p;
        if (++elements > lim.maxElements) return "too many elements";
        if (stack.size() >= lim.maxDepth) return "nested too deep";
        if (!stack.empty()) stack.back().hasChild = true;
        if (stack.empty() && rootDone) return "more than one root";
        path += (stack.empty() ? "" : "/") + name;
        if (selfClose) {
            if (!leaf(path, std::string())) return "refused";
            path.resize(path.size() - name.size() - (stack.empty() ? 0 : 1));
            if (stack.empty()) rootDone = true;
        } else {
            stack.push_back({name, std::string(), false});
        }
    }
}

// Decodes %XX and "+" (a space) as a list reply with encoding-type=url writes keys.
bool urlDecode(const std::string &s, std::string &out) {
    out.clear();
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%') {
            if (i + 2 >= s.size()) return false;
            auto hv = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                                   : std::isxdigit(static_cast<unsigned char>(c)) ? std::tolower(c) - 'a' + 10 : -1; };
            int a = hv(s[i + 1]), b = hv(s[i + 2]);
            if (a < 0 || b < 0) return false;
            out += char(a * 16 + b);
            i += 2;
        } else if (s[i] == '+') out += ' ';
        else out += s[i];
    }
    return true;
}

// ---- endpoint -------------------------------------------------------------
struct Endpoint {
    bool https = true;
    std::string host;      // as in a URL: "[::1]" keeps its brackets
    std::string bareHost;  // without brackets
    int port = 0;          // 0: the scheme's own
    std::string basePath;  // "" or "/something" (no trailing slash)
};

bool hostChars(const std::string &h) {
    if (h.empty() || h.size() > 253) return false;
    for (char c : h)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-')) return false;
    return h.front() != '.' && h.front() != '-';
}

bool parseEndpoint(const std::string &url, Endpoint &e) {
    size_t i;
    if (url.compare(0, 8, "https://") == 0) { e.https = true; i = 8; }
    else if (url.compare(0, 7, "http://") == 0) { e.https = false; i = 7; }
    else return false;
    size_t slash = url.find('/', i);
    std::string auth = url.substr(i, slash == std::string::npos ? std::string::npos : slash - i);
    std::string path = slash == std::string::npos ? "" : url.substr(slash);
    if (auth.empty() || auth.find('@') != std::string::npos) return false;
    if (path.find_first_of("?#\\") != std::string::npos) return false;
    std::string portText;
    if (auth[0] == '[') {
        size_t rb = auth.find(']');
        if (rb == std::string::npos) return false;
        e.host = auth.substr(0, rb + 1);
        e.bareHost = auth.substr(1, rb - 1);
        if (rb + 1 < auth.size()) { if (auth[rb + 1] != ':') return false; portText = auth.substr(rb + 2); }
        for (char c : e.bareHost) if (!(std::isxdigit(static_cast<unsigned char>(c)) || c == ':' || c == '.')) return false;
    } else {
        size_t colon = auth.find(':');
        e.host = e.bareHost = auth.substr(0, colon);
        if (colon != std::string::npos) portText = auth.substr(colon + 1);
        if (!hostChars(e.host)) return false;
    }
    if (!portText.empty()) {
        if (portText.size() > 5) return false;
        for (char c : portText) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        int v = std::atoi(portText.c_str());
        if (v < 1 || v > 65535) return false;
        if (v != (e.https ? 443 : 80)) e.port = v;
    }
    while (!path.empty() && path.back() == '/') path.pop_back();
    for (char c : path) if (static_cast<unsigned char>(c) < 0x21 || c == '%') return false;
    e.basePath = path;
    return true;
}

bool isIpLiteral(const Endpoint &e) {
    if (e.host[0] == '[') return true;
    for (char c : e.host) if (!(std::isdigit(static_cast<unsigned char>(c)) || c == '.')) return false;
    return true;
}

bool bucketOk(const std::string &b) {
    if (b.empty() || b.size() > 255) return false;
    for (char c : b)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) return false;
    return true;
}

bool hasControl(const std::string &s) {
    for (unsigned char c : s) if (c < 0x20 || c == 0x7f) return true;
    return false;
}

bool numeric(const std::string &s, uint64_t &v) {
    if (s.empty() || s.size() > 19) return false;
    v = 0;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        v = v * 10 + uint64_t(c - '0');
    }
    return true;
}

// "bytes 10-19/100" -> first 10, last 19, total 100
bool parseContentRange(const std::string &h, uint64_t &first, uint64_t &last, uint64_t &total) {
    if (h.compare(0, 6, "bytes ") != 0) return false;
    size_t dash = h.find('-', 6), slash = h.find('/', 6);
    if (dash == std::string::npos || slash == std::string::npos || dash > slash) return false;
    return numeric(h.substr(6, dash - 6), first) && numeric(h.substr(dash + 1, slash - dash - 1), last) &&
           numeric(h.substr(slash + 1), total) && first <= last && last < total;
}

bool looksLikeWebPage(const HttpResponse &r) {
    std::string ct = r.header("content-type");
    for (char &c : ct) c = char(std::tolower(static_cast<unsigned char>(c)));
    return ct.find("html") != std::string::npos;
}

bool retryableStatus(int s) { return s >= 500 || s == 408 || s == 429; }

}  // namespace

// ---- the store --------------------------------------------------------------
struct S3Store::Impl {
    S3Settings s;
    Endpoint ep;
    std::unique_ptr<HttpClient> http;
    S3Options opt;
    std::atomic<uint64_t> sent{0};

    struct Req {
        std::string method;
        std::string key;  // the caller's key; "" for the bucket itself (list)
        QueryParams query;
        HttpHeaders extra;  // signed with the rest
        const Bytes *body = nullptr;
        uint64_t maxBody = 0;
    };
    struct Sent {
        Status status;  // not Ok: nothing usable came back (Unavailable, or a fatal transport error)
        HttpResponse r;
        int attempts = 0;
    };

    std::string fullKey(const std::string &key) const { return s.keyPrefix + key; }

    Sent send(const Req &q) {
        Sent out;
        static const Bytes empty;
        const Bytes &body = q.body ? *q.body : empty;
        const std::string payloadHash = sha256Hex(body);
        std::string lastWhy = "no answer";
        for (int attempt = 1; attempt <= std::max(1, opt.maxAttempts); ++attempt) {
            out.attempts = attempt;
            if (attempt > 1) {
                int delay = int(std::min<int64_t>(opt.maxDelayMs, int64_t(opt.baseDelayMs) << std::min(attempt - 2, 20)));
                int ms = delay / 2 + int(randombytes_uniform(uint32_t(delay / 2 + 1)));
                if (opt.sleep) opt.sleep(ms);
                else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
            HttpRequest h = build(q, payloadHash, body);
            ++sent;
            HttpResult res = http->perform(h);
            if (res.error == HttpError::TlsFailed) {
                out.status = fail(Status::IoError, "the secure connection to the service failed its check (certificate or protocol)");
                return out;
            }
            if (res.error != HttpError::None) {
                lastWhy = res.error == HttpError::Timeout ? "timed out" : res.error == HttpError::Connect ? "cannot connect" : "connection failed";
                continue;
            }
            if (retryableStatus(res.response.status)) {
                lastWhy = "HTTP " + std::to_string(res.response.status);
                continue;
            }
            // A body shorter than the service said it would be is a broken transfer, not an answer.
            uint64_t cl;
            if (q.method != "HEAD" && res.response.status / 100 == 2 && !res.response.truncated &&
                numeric(res.response.header("content-length"), cl) && cl != res.response.body.size()) {
                lastWhy = "reply cut short";
                continue;
            }
            out.r = std::move(res.response);
            return out;
        }
        out.status = fail(Status::Unavailable, "the service is not answering (" + lastWhy + ") after " +
                                                   std::to_string(out.attempts) + " tries");
        return out;
    }

    HttpRequest build(const Req &q, const std::string &payloadHash, const Bytes &body) {
        std::string host = s.pathStyle ? ep.host : s.bucket + "." + ep.host;
        if (ep.port) host += ":" + std::to_string(ep.port);
        std::string path = ep.basePath;
        if (s.pathStyle) path += "/" + s.bucket;
        if (!q.key.empty()) path += "/" + fullKey(q.key);
        if (path.empty()) path = "/";
        SigV4Request sr;
        sr.method = q.method;
        sr.path = path;
        sr.query = q.query;
        sr.date = amzDate(opt.now ? opt.now() : int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())));
        sr.headers = q.extra;
        sr.headers.emplace_back("host", host);
        sr.headers.emplace_back("x-amz-content-sha256", payloadHash);
        sr.headers.emplace_back("x-amz-date", sr.date);
        sr.payloadHash = payloadHash;
        sr.accessKeyId = s.accessKeyId.view();
        sr.secret = reinterpret_cast<const uint8_t *>(s.secretKey.view().data());
        sr.secretSize = s.secretKey.view().size();
        sr.region = s.region;
        SigV4Signature sig = signV4(sr);
        HttpRequest h;
        h.method = q.method;
        h.url = std::string(ep.https ? "https://" : "http://") + host + uriEncode(path, true);
        if (!q.query.empty()) h.url += "?" + canonicalQuery(q.query);
        h.headers = sr.headers;
        h.headers.emplace_back("authorization", sig.authorization);
        h.body = body;
        h.maxBody = std::max<uint64_t>(q.maxBody, kSmallBody);
        h.connectTimeoutSec = opt.connectTimeoutSec;
        h.stallTimeoutSec = opt.stallTimeoutSec;
        h.proxyUrl = opt.proxyUrl;
        if (!opt.proxyUrl.empty()) {
            if (opt.proxyUser && !opt.proxyUser->empty()) h.proxyUser = opt.proxyUser.get();
            if (opt.proxyPassword && !opt.proxyPassword->empty()) h.proxyPassword = opt.proxyPassword.get();
        }
        return h;
    }

    // The code of an S3 error reply, if the body is one: letters and digits only, short.
    static std::string errorCode(const HttpResponse &r) {
        std::string code;
        if (r.body.empty() || r.body.size() > kSmallBody) return code;
        parseXml(r.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
            if (path == "Error/Code" && code.empty()) {
                for (char c : text)
                    if (std::isalnum(static_cast<unsigned char>(c)) && code.size() < 40) code += c;
            }
            return true;
        });
        return code;
    }

    // What a reply that is not a success means.
    Status failure(const HttpResponse &r) {
        int st = r.status;
        if (looksLikeWebPage(r)) return fail(Status::IoError, "the reply is a web page, not an S3 service's answer (wrong endpoint, a sign-in page, or a proxy)");
        if (st >= 300 && st < 400) return fail(Status::IoError, "the service redirected the request, which is not followed (check the endpoint and region)");
        std::string code = errorCode(r);
        std::string tail = " (HTTP " + std::to_string(st) + (code.empty() ? "" : ", " + code) + ")";
        if (st == 401 || st == 403) return fail(Status::AccessRefused, "the service refused access" + tail);
        if (st == 404) {
            if (code == "NoSuchBucket") return fail(Status::IoError, "the bucket does not exist" + tail);
            return fail(Status::NotFound, "no such object");
        }
        return fail(Status::IoError, "the service answered with an error" + tail);
    }

    Status keyCheck(const std::string &key) const {
        if (key.empty() || key.size() + s.keyPrefix.size() > kMaxKeyBytes || hasControl(key))
            return fail(Status::InvalidKey, "invalid key");
        size_t start = 0;
        while (start <= key.size()) {
            size_t e = key.find('/', start);
            if (e == std::string::npos) e = key.size();
            std::string seg = key.substr(start, e - start);
            if (seg.empty() || seg == "." || seg == "..") return fail(Status::InvalidKey, "invalid key");
            start = e + 1;
        }
        return Status::good();
    }

    Status putWith(const std::string &key, const Bytes &data, bool onlyIfAbsent) {
        Status k = keyCheck(key);
        if (!k.ok()) return k;
        if (onlyIfAbsent && !opt.trustConditionalPut) {
            // The service ignores the condition: look first, then write. Two
            // writers can still both pass the look; that gap is the price.
            auto there = hasObject(key);
            if (!there.ok()) return there.status;
            if (there.value) return fail(Status::Exists, "object exists");
            onlyIfAbsent = false;
        }
        Req q;
        q.method = "PUT";
        q.key = key;
        q.body = &data;
        if (onlyIfAbsent) q.extra.emplace_back("if-none-match", "*");
        Sent r = send(q);
        if (!r.status.ok()) return r.status;
        int st = r.r.status;
        if (onlyIfAbsent && (st == 412 || st == 409)) {
            // If our own earlier try went through and only its answer was lost,
            // the object is ours: it holds exactly these bytes.
            if (r.attempts > 1) {
                auto mine = getWith(key, 0, 0, false, data.size() + 1);
                if (mine.ok() && mine.value == data) return Status::good();
            }
            return fail(Status::Exists, "object exists");
        }
        if (st == 200 || st == 201 || st == 204) {
            if (looksLikeWebPage(r.r)) return failure(r.r);
            return Status::good();
        }
        return failure(r.r);
    }

    // ranged: a read of bytes [offset, offset+length) (a 206 with Content-Range).
    // Otherwise the whole object, at most wholeCap bytes (0: the store's limit).
    Result<Bytes> getWith(const std::string &key, uint64_t offset, uint64_t length, bool ranged, uint64_t wholeCap = 0) {
        Result<Bytes> out;
        out.status = keyCheck(key);
        if (!out.status.ok()) return out;
        Req q;
        q.method = "GET";
        q.key = key;
        uint64_t cap;
        if (!ranged) {
            cap = wholeCap ? std::min(wholeCap, opt.maxGetBytes) : opt.maxGetBytes;
        } else {
            bool open = length > opt.maxGetBytes || offset > UINT64_MAX - length;
            cap = open ? opt.maxGetBytes : length;
            q.extra.emplace_back("range", "bytes=" + std::to_string(offset) + "-" + (open ? "" : std::to_string(offset + length - 1)));
        }
        q.maxBody = cap;
        Sent r = send(q);
        if (!r.status.ok()) { out.status = r.status; return out; }
        const HttpResponse &h = r.r;
        if (h.status == 416 && ranged) return out;  // starts at or past the end
        if (h.status != 200 && h.status != 206) { out.status = failure(h); return out; }
        if (looksLikeWebPage(h)) { out.status = failure(h); return out; }
        if (h.truncated || h.body.size() > cap) {
            out.status = fail(Status::IoError, ranged && cap == length ? "the service sent more than the range asked for" : "the object is larger than the allowed size");
            return out;
        }
        if (!ranged) {
            if (h.status != 200) { out.status = fail(Status::IoError, "unexpected reply to a whole-object read"); return out; }
        } else if (h.status == 206) {
            uint64_t a, b, total;
            if (!parseContentRange(h.header("content-range"), a, b, total) || a != offset || b - a + 1 != h.body.size()) {
                out.status = fail(Status::IoError, "the reply's byte range does not match the request");
                return out;
            }
        } else if (offset != 0) {
            out.status = fail(Status::IoError, "the service ignored the byte range");
            return out;
        }
        out.value = h.body;
        return out;
    }

    Result<bool> hasObject(const std::string &key) {
        Result<bool> out;
        Req q;
        q.method = "HEAD";
        q.key = key;
        Sent r = send(q);
        if (!r.status.ok()) { out.status = r.status; return out; }
        if (r.r.status == 404) return out;
        if (r.r.status != 200 || looksLikeWebPage(r.r)) { out.status = failure(r.r); return out; }
        out.value = true;
        return out;
    }

    Result<uint64_t> headSize(const std::string &key) {
        Result<uint64_t> out;
        Req q;
        q.method = "HEAD";
        q.key = key;
        Sent r = send(q);
        if (!r.status.ok()) { out.status = r.status; return out; }
        if (r.r.status != 200) { out.status = failure(r.r); return out; }
        uint64_t n;
        if (looksLikeWebPage(r.r) || !numeric(r.r.header("content-length"), n)) {
            out.status = fail(Status::IoError, "the reply does not look like an S3 service's answer");
            return out;
        }
        out.value = n;
        return out;
    }
};

Result<std::unique_ptr<S3Store>> S3Store::open(S3Settings settings, std::unique_ptr<HttpClient> http, S3Options options) {
    ensureSodium();
    Result<std::unique_ptr<S3Store>> r;
    auto bad = [&](const char *m) { r.status = fail(Status::BadArgument, m); };
    auto impl = std::make_unique<Impl>();
    if (!http) { bad("no network layer"); return r; }
    if (!parseEndpoint(settings.endpoint, impl->ep)) { bad("the endpoint must look like https://host or https://host:port (no user name, query, or fragment)"); return r; }
    if (!impl->ep.https && !settings.allowInsecure && !isLoopbackHost(impl->ep.bareHost))
        { bad("plain http is only allowed for this computer unless insecure connections are turned on"); return r; }
    if (!bucketOk(settings.bucket)) { bad("the bucket name has characters a bucket cannot have"); return r; }
    if (settings.region.empty() || settings.region.size() > 64 || hasControl(settings.region) ||
        settings.region.find_first_of("/ ") != std::string::npos)
        { bad("the region is missing or has odd characters"); return r; }
    if (settings.accessKeyId.empty() || settings.secretKey.empty()) { bad("the access key and its secret are needed"); return r; }
    if (!settings.pathStyle && isIpLiteral(impl->ep)) { bad("bucket-name addressing needs a host name, not an address"); return r; }
    if (!settings.keyPrefix.empty()) {
        if (hasControl(settings.keyPrefix) || settings.keyPrefix.size() > 512 || settings.keyPrefix[0] == '/' ||
            settings.keyPrefix.find("//") != std::string::npos || settings.keyPrefix.find("/../") != std::string::npos ||
            settings.keyPrefix.compare(0, 3, "../") == 0 || settings.keyPrefix.compare(0, 2, "./") == 0 ||
            settings.keyPrefix.find("/./") != std::string::npos)
            { bad("the key prefix is not usable"); return r; }
        if (settings.keyPrefix.back() != '/') settings.keyPrefix += '/';
    }
    impl->s = std::move(settings);
    impl->http = std::move(http);
    impl->opt = std::move(options);
    if (impl->opt.keysPerPage == 0 || impl->opt.keysPerPage > 1000) impl->opt.keysPerPage = 1000;
    r.value.reset(new S3Store(std::move(impl)));
    return r;
}

S3Store::S3Store(std::unique_ptr<Impl> impl) : d_(std::move(impl)) {}
S3Store::~S3Store() = default;
uint64_t S3Store::requestsSent() const { return d_->sent; }

Status S3Store::put(const std::string &key, const Bytes &data) { return d_->putWith(key, data, false); }
Status S3Store::putIfAbsent(const std::string &key, const Bytes &data) { return d_->putWith(key, data, true); }

Result<Bytes> S3Store::get(const std::string &key) { return d_->getWith(key, 0, 0, false); }

Result<Bytes> S3Store::getRange(const std::string &key, uint64_t offset, uint64_t length) {
    if (length == 0) {  // nothing to read, but a missing object is still an error
        Result<Bytes> r;
        auto h = d_->headSize(key);
        r.status = h.status;
        return r;
    }
    return d_->getWith(key, offset, length, true);
}

Result<Tail> S3Store::getTail(const std::string &key, uint64_t length) {
    Result<Tail> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    if (length > d_->opt.maxGetBytes) { out.status = fail(Status::BadArgument, "the tail asked for is larger than the allowed size"); return out; }
    auto sizeOnly = [&] {
        auto h = d_->headSize(key);
        out.status = h.status;
        out.value.objectSize = h.value;
        return out;
    };
    if (length == 0) return sizeOnly();
    Impl::Req q;
    q.method = "GET";
    q.key = key;
    q.extra.emplace_back("range", "bytes=-" + std::to_string(length));
    q.maxBody = length;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) { out.status = r.status; return out; }
    const HttpResponse &h = r.r;
    if (h.status == 416) {  // a suffix of an empty object
        auto s = sizeOnly();
        if (s.ok() && s.value.objectSize != 0) { out = Result<Tail>(); out.status = fail(Status::IoError, "the service refused a range it should have served"); }
        return out;
    }
    if (h.status != 200 && h.status != 206) { out.status = d_->failure(h); return out; }
    if (looksLikeWebPage(h)) { out.status = d_->failure(h); return out; }
    if (h.truncated || h.body.size() > length) {
        out.status = fail(Status::IoError, "the service sent more than the tail asked for");
        return out;
    }
    const std::string cr = h.header("content-range");
    if (h.status == 206 && h.body.empty() && cr.compare(0, 6, "bytes ") == 0 && cr.size() >= 8 &&
        cr.compare(cr.size() - 2, 2, "/0") == 0) {
        out.value.objectSize = 0;  // an empty object: Garage answers a suffix range with 206 and a nonsense range
        return out;
    }
    if (h.status == 206) {
        uint64_t a, b, total;
        if (!parseContentRange(cr, a, b, total) || b + 1 != total || b - a + 1 != h.body.size()) {
            out.status = fail(Status::IoError, "the reply's byte range does not match the request");
            return out;
        }
        out.value.objectSize = total;
    } else {
        out.value.objectSize = h.body.size();  // the whole object was shorter than the tail
    }
    out.value.bytes = h.body;
    return out;
}

Result<bool> S3Store::exists(const std::string &key) {
    Result<bool> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    return d_->hasObject(key);
}

Status S3Store::remove(const std::string &key) {
    Status k = d_->keyCheck(key);
    if (!k.ok()) return k;
    Impl::Req q;
    q.method = "DELETE";
    q.key = key;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) return r.status;
    int st = r.r.status;
    if (st == 200 || st == 204 || st == 404) return looksLikeWebPage(r.r) && st != 404 ? d_->failure(r.r) : Status::good();
    return d_->failure(r.r);
}

Result<std::vector<std::string>> S3Store::list(const std::string &prefix, const std::string &startAfter, size_t limit) {
    return listWith(prefix, startAfter, limit, false);
}

Result<std::vector<std::string>> S3Store::listFolders(const std::string &prefix, size_t limit) {
    return listWith(prefix, "", limit, true);
}

Result<std::vector<std::string>> S3Store::listWith(const std::string &prefix, const std::string &startAfter, size_t limit,
                                                   bool folders) {
    Result<std::vector<std::string>> out;
    if (limit == 0) return out;
    if (hasControl(prefix) || hasControl(startAfter) || prefix.size() + d_->s.keyPrefix.size() > kMaxKeyBytes) {
        out.status = fail(Status::InvalidKey, "invalid key");
        return out;
    }
    const std::string &area = d_->s.keyPrefix;
    const std::string wanted = area + prefix;
    const size_t perPage = std::min(d_->opt.keysPerPage, limit);
    const size_t maxPages = limit / std::max<size_t>(1, d_->opt.keysPerPage) * 2 + kMaxPagesFloor;
    std::string last = startAfter.empty() ? std::string() : area + startAfter;
    std::string token;
    std::set<std::string> seenTokens;
    size_t pages = 0, emptyPages = 0;
    for (;;) {
        if (++pages > maxPages) { out.status = fail(Status::IoError, "the service keeps sending more list pages than there are keys"); out.value.clear(); return out; }
        Impl::Req q;
        q.method = "GET";
        q.maxBody = d_->opt.maxListBytes;
        q.query.emplace_back("list-type", "2");
        q.query.emplace_back("encoding-type", "url");
        q.query.emplace_back("max-keys", std::to_string(std::min(perPage, limit - out.value.size())));
        if (folders) q.query.emplace_back("delimiter", "/");
        if (!wanted.empty()) q.query.emplace_back("prefix", wanted);
        if (!token.empty()) q.query.emplace_back("continuation-token", token);
        else if (!startAfter.empty()) q.query.emplace_back("start-after", area + startAfter);
        Impl::Sent r = d_->send(q);
        if (!r.status.ok()) { out.status = r.status; out.value.clear(); return out; }
        const HttpResponse &h = r.r;
        if (h.status != 200) { out.status = d_->failure(h); out.value.clear(); return out; }
        if (looksLikeWebPage(h)) { out.status = d_->failure(h); out.value.clear(); return out; }
        if (h.truncated) { out.status = fail(Status::IoError, "the list reply is larger than the allowed size"); out.value.clear(); return out; }
        std::vector<std::string> keys;
        std::string nextToken, encoding;
        bool truncated = false, sawTruncated = false, bad = false;
        const size_t pageMax = std::min(perPage, limit - out.value.size());
        std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
            if (path == (folders ? "ListBucketResult/CommonPrefixes/Prefix" : "ListBucketResult/Contents/Key")) {
                if (keys.size() >= pageMax) { bad = true; return false; }  // more than max-keys
                keys.push_back(std::move(text));
            } else if (path == "ListBucketResult/IsTruncated") {
                if (text != "true" && text != "false") { bad = true; return false; }
                truncated = text == "true";
                sawTruncated = true;
            } else if (path == "ListBucketResult/NextContinuationToken") {
                nextToken = std::move(text);
            } else if (path == "ListBucketResult/EncodingType") {
                encoding = std::move(text);
            }
            return true;
        });
        if (!why.empty() || bad || !sawTruncated) {
            out.value.clear();
            out.status = fail(Status::IoError, "the reply is not a valid S3 list answer");
            return out;
        }
        if (encoding != "" && encoding != "url") { out.value.clear(); out.status = fail(Status::IoError, "the list reply uses an encoding that is not understood"); return out; }
        for (std::string &raw : keys) {
            std::string key;
            if (encoding == "url") { if (!urlDecode(raw, key)) key.clear(); } else key = std::move(raw);
            if (key.empty() || key.size() > kMaxKeyBytes || key.find('\0') != std::string::npos ||
                key.compare(0, wanted.size(), wanted) != 0 || key.size() == area.size() ||
                (!last.empty() && key <= last) || (folders && key.back() != '/')) {
                // outside what was asked for, or out of order: not our bucket's honest answer
                out.value.clear();
                out.status = fail(Status::IoError, "the list reply holds a key that was not asked for");
                return out;
            }
            last = key;
            out.value.push_back(key.substr(area.size()));
        }
        if (!truncated || out.value.size() >= limit) break;
        if (nextToken.empty() || nextToken.size() > kMaxToken || hasControl(nextToken) || !seenTokens.insert(nextToken).second) {
            out.value.clear();
            out.status = fail(Status::IoError, "the list reply's page token is missing or repeats");
            return out;
        }
        if (keys.empty() && ++emptyPages > 3) {
            out.value.clear();
            out.status = fail(Status::IoError, "the service keeps sending empty list pages");
            return out;
        }
        token = nextToken;
    }
    return out;
}

Result<bool> S3Store::probeConditionalPut() {
    Result<bool> out;
    uint8_t rnd[8];
    randombytes_buf(rnd, sizeof rnd);
    const std::string key = "jd-probe/" + hexOf(rnd, sizeof rnd);
    const Bytes a{'a'}, b{'b'};
    Status first = putIfAbsent(key, a);
    if (!first.ok()) { out.status = first; remove(key); return out; }
    Status second = putIfAbsent(key, b);
    if (second.code == Status::Exists) out.value = true;
    else if (second.ok()) out.value = false;  // it replaced the first
    else out.status = second;
    Status gone = remove(key);
    if (out.ok() && !gone.ok()) out.status = gone;
    return out;
}

}  // namespace jd
