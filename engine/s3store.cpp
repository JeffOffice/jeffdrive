#include "s3store.h"
#include <sodium/core.h>
#include <sodium/randombytes.h>
#include <sodium/utils.h>
#include <algorithm>
#include <cstddef>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <atomic>
#include <thread>
#include "sigv4.h"

namespace jd {

Status::Why classifyFailure(int httpStatus, const std::string &s3Code) {
    if (httpStatus == 507) return Status::Why::StorageFull;
    if (s3Code == "QuotaExceeded" || s3Code == "StorageQuotaExceeded" || s3Code == "StorageLimitExceeded" || s3Code == "storagecapexceeded")
        return Status::Why::StorageFull;
    if (httpStatus == 404 && s3Code == "NoSuchBucket") return Status::Why::BucketGone;
    return Status::Why::None;
}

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

// (507, Insufficient Storage, is the service saying the account is full: trying again changes nothing.)
bool retryableStatus(int s) { return (s >= 500 && s != 507) || s == 408 || s == 429; }

bool uploadIdOk(const std::string &s) {
    if (s.empty() || s.size() > 1024) return false;
    for (unsigned char c : s) if (c <= 0x20 || c >= 0x7f) return false;
    return true;
}

bool etagOk(const std::string &s) {
    if (s.empty() || s.size() > 256) return false;
    for (unsigned char c : s) if (c <= 0x20 || c >= 0x7f || c == '"') return false;
    return true;
}

// The tag without its quotes ("abc" or abc both come out as abc).
std::string stripEtag(std::string s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    s = s.substr(b, e - b);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
    return s;
}

std::string xmlText(const std::string &s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else if (c == '"') o += "&quot;";
        else o += c;
    }
    return o;
}

// "Fri, 24 May 2013 00:20:00 GMT" as seconds since 1970.
bool parseHttpDate(const std::string &s, int64_t &out) {
    if (s.size() < 25 || s.size() > 40 || s.find(", ") != 3 || s.find("GMT") == std::string::npos) return false;
    int d = 0, y = 0, hh = 0, mm = 0, ss = 0;
    char mon[4] = {0, 0, 0, 0};
    if (std::sscanf(s.c_str() + 5, "%d %3s %d %d:%d:%d", &d, mon, &y, &hh, &mm, &ss) != 6) return false;
    static const char *names[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int m = 0;
    for (int i = 0; i < 12; ++i) if (std::string(mon) == names[i]) m = i + 1;
    if (m == 0 || d < 1 || d > 31 || y < 1970 || y > 9999 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) return false;
    int64_t yy = y - (m <= 2 ? 1 : 0);
    int64_t era = yy / 400, yoe = yy - era * 400;
    int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    out = (era * 146097 + doe - 719468) * 86400 + hh * 3600 + mm * 60 + ss;
    return true;
}

// "2026-12-17T10:11:12.000Z" (S3's LastModified: UTC, with or without a fraction of a second) as whole seconds since
// 1970, the fraction cut off. Anything else, a zone other than Z included, is not accepted.
bool parseIsoTime(const std::string &s, int64_t &out) {
    if (s.size() < 20 || s.size() > 40 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':' || s.back() != 'Z') return false;
    auto num = [&](size_t at, size_t n, int &v) {
        v = 0;
        for (size_t i = at; i < at + n; ++i) {
            if (s[i] < '0' || s[i] > '9') return false;
            v = v * 10 + (s[i] - '0');
        }
        return true;
    };
    int y, m, d, hh, mm, ss;
    if (!num(0, 4, y) || !num(5, 2, m) || !num(8, 2, d) || !num(11, 2, hh) || !num(14, 2, mm) || !num(17, 2, ss)) return false;
    if (s.size() > 20) {
        if (s[19] != '.' || s.size() < 22) return false;
        for (size_t i = 20; i + 1 < s.size(); ++i) if (s[i] < '0' || s[i] > '9') return false;
    } else if (s[19] != 'Z') {
        return false;
    }
    static const int days[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > days[m - 1] || hh > 23 || mm > 59 || ss > 59) return false;
    if (m == 2 && d == 29 && !((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return false;
    int64_t yy = y - (m <= 2 ? 1 : 0);
    int64_t era = yy / 400, yoe = yy - era * 400;
    int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    out = (era * 146097 + doe - 719468) * 86400 + hh * 3600 + mm * 60 + ss;
    return true;
}

// A region name from a reply: lower-case letters, digits, and "-", short; "" for anything else.
std::string cleanRegion(const std::string &r) {
    if (r.empty() || r.size() > 32) return std::string();
    for (char c : r) if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '-')) return std::string();
    return r;
}

// An HTML page sent where an S3 answer should be, even with no content type.
bool bodyLooksHtml(const HttpResponse &r) {
    std::string head(r.body.begin(), r.body.begin() + std::ptrdiff_t(std::min<size_t>(r.body.size(), 512)));
    for (char &c : head) c = char(std::tolower(static_cast<unsigned char>(c)));
    return head.find("<html") != std::string::npos || head.find("<!doctype html") != std::string::npos;
}

}  // namespace

// ---- the store --------------------------------------------------------------
struct S3Store::Impl {
    S3Settings s;
    Endpoint ep;
    std::unique_ptr<HttpClient> http;
    S3Options opt;
    std::atomic<uint64_t> sent{0};
    std::unique_ptr<StragglerWatch> watch;  // null: nothing is ever abandoned
    std::atomic<uint64_t> rescueCount{0};
    std::atomic<bool> refusedCondition{false};  // the service rejected If-None-Match: remembered for the store's lifetime

    enum class Rescue { None, Get, Put };
    struct Req {
        std::string method;
        std::string key;  // the caller's key; "" for the bucket itself (list)
        QueryParams query;
        HttpHeaders extra;  // signed with the rest
        const Bytes *body = nullptr;
        Bytes *movable = nullptr;  // the same bytes as `body`, lent to the network layer and given back (one copy in memory)
        uint64_t maxBody = 0;
        bool conditional = false;  // carries If-None-Match: a refusal of that header is an answer, not an outage
        // May be abandoned for crawling and asked again (straggler.h): the reads and writes of pack data only.
        Rescue rescue = Rescue::None;
        uint64_t expect = 0;       // GET: body bytes expected (0: the reply says)
        bool resumable = false;    // GET: a plain byte range [from, ...), so the rest can be asked for alone
        uint64_t from = 0;
    };
    struct Sent {
        Status status;  // not Ok: nothing usable came back (Unavailable, or a fatal transport error)
        HttpResponse r;
        int attempts = 0;
        bool refused = false;  // the service rejected the conditional header (r holds its reply)
    };

    std::string fullKey(const std::string &key) const { return s.keyPrefix + key; }

    Sent send(const Req &q) {
        Sent out;
        static const Bytes empty;
        const Bytes &body = q.body ? *q.body : empty;
        const std::string payloadHash = sha256Hex(body);
        std::string lastWhy = "no answer";
        // A rescue (straggler.h) is not a try: it uses none of the attempts and waits for nothing.
        int rescued = 0;
        bool skipBackoff = false;
        // A GET asked again for the rest: the bytes already received (the one buffer the reply is built in), and the
        // first reply's status and headers, which describe the whole range asked for.
        Bytes prefix;
        HttpHeaders firstHeaders;
        int firstStatus = 0;
        std::string firstEtag;
        uint64_t resumeFrom = 0, firstEnd = 0, firstTotal = 0;
        bool firstHasEnd = false, firstHasLast = false, resuming = false;
        // Whether a reply to the asking again is exactly the rest of what the first one described.
        auto continues = [&](const HttpResponse &rp) {
            uint64_t a = 0, b = 0, total = 0;
            return rp.status == 206 && parseContentRange(rp.header("content-range"), a, b, total) && a == resumeFrom &&
                   (!firstHasLast || (b == firstEnd && total == firstTotal)) && rp.header("etag") == firstEtag;
        };
        for (int attempt = 1; attempt <= std::max(1, opt.maxAttempts); ++attempt) {
            out.attempts = attempt;
            if (attempt > 1 && !skipBackoff) {
                int delay = int(std::min<int64_t>(opt.maxDelayMs, int64_t(opt.baseDelayMs) << std::min(attempt - 2, 20)));
                int ms = delay / 2 + int(randombytes_uniform(uint32_t(delay / 2 + 1)));
                if (opt.sleep) opt.sleep(ms);
                else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
            skipBackoff = false;
            Req q2 = q;
            uint64_t overlap = 0;
            if (resuming) {
                overlap = std::min<uint64_t>(prefix.size(), opt.resumeOverlap);
                resumeFrom = q.from + prefix.size() - overlap;
                const std::string range = "bytes=" + std::to_string(resumeFrom) + "-" + (firstHasEnd ? std::to_string(firstEnd) : "");
                bool had = false;
                for (auto &h : q2.extra)
                    if (h.first == "range") { h.second = range; had = true; }
                if (!had) q2.extra.emplace_back("range", range);
                q2.extra.emplace_back("if-match", firstEtag);
            }
            HttpRequest h = build(q2, payloadHash, q.movable ? empty : body);
            if (q.movable) { h.body = std::move(*q.movable); h.bodyRef = nullptr; }
            if (resuming) { h.prefix = &prefix; h.overlap = overlap; }
            std::unique_ptr<StragglerWatch::Flight> flight;
            if (watch && q.rescue != Rescue::None && rescued < watch->rule().maxRescues && !limitedNow()) {
                const bool put = q.rescue == Rescue::Put;
                // The bytes this try will bring: for a rest, what is left of the first reply's range (0: the reply says).
                const uint64_t expect = resuming ? (firstHasLast ? firstEnd + 1 - resumeFrom : 0) : q.expect;
                flight = watch->begin(put ? FlightKind::Put : FlightKind::Get, put ? body.size() : expect, rescued, [this] { return limitedNow(); });
                h.flight = flight.get();
            }
            ++sent;
            const size_t held = prefix.size();  // the transport takes the prefix into the reply's body
            HttpResult res = http->perform(h);
            flight.reset();
            if (q.movable) *q.movable = std::move(h.body);
            if (res.error == HttpError::Rescued) {
                ++rescued;
                ++rescueCount;
                --attempt;
                skipBackoff = true;
                uint64_t a = 0, b = 0, total = 0;
                if (resuming) {
                    // The reply was the rest of the range, in the same buffer after the first part: keep it if it says so.
                    // Abandoned before its status line came, it appended nothing: the first part is still all there.
                    const bool untouched = res.response.status == 0 && res.response.body.size() == held;
                    if (untouched || continues(res.response)) prefix = std::move(res.response.body);
                    else { prefix = Bytes(); resuming = false; }
                } else if (q.method == "GET" && q.resumable && (res.response.status == 200 || res.response.status == 206) && !res.response.body.empty()) {
                    // The first part of a plain byte range, with a tag to hold the object to: the rest is asked for alone.
                    const std::string etag = res.response.header("etag");
                    bool good = !etag.empty() && etag.size() < 200;
                    bool hasEnd = false, hasLast = false;
                    if (res.response.status == 206) {
                        good = good && parseContentRange(res.response.header("content-range"), a, b, total) && a == q.from;
                        hasEnd = hasLast = true;
                    } else {
                        good = good && q.from == 0;
                        uint64_t len = 0;
                        if (numeric(res.response.header("content-length"), len) && len > 0) { hasLast = true; b = len - 1; total = len; }
                    }
                    if (good) {
                        prefix = std::move(res.response.body);
                        firstHeaders = std::move(res.response.headers);
                        firstStatus = res.response.status;
                        firstEtag = etag;
                        firstHasEnd = hasEnd;
                        firstHasLast = hasLast;
                        firstEnd = b;
                        firstTotal = total;
                        resuming = true;
                    }
                }
                continue;
            }
            if (resuming) {
                // A reply that is not exactly the rest of the range (the object changed, a service that ignores the
                // header or the range): what is held is let go and the range is asked for whole.
                const bool rest = res.error == HttpError::None && !res.response.truncated && continues(res.response);
                if (rest) {
                    res.response.status = firstStatus;
                    res.response.headers = firstHeaders;  // kept: a reply cut short asks again with the state still set
                } else {
                    prefix = Bytes();
                    resuming = false;
                    if (res.error == HttpError::None && !retryableStatus(res.response.status)) {
                        --attempt;
                        skipBackoff = true;
                        continue;
                    }
                }
            }
            if (res.error == HttpError::TlsFailed) {
                out.status = fail(Status::IoError, "the secure connection to the service failed its check (certificate or protocol)");
                return out;
            }
            if (res.resumeMismatch) {
                prefix = Bytes();
                resuming = false;
                --attempt;
                skipBackoff = true;
                continue;
            }
            if (res.error != HttpError::None) {
                lastWhy = res.error == HttpError::Timeout ? "timed out" : res.error == HttpError::Connect ? "cannot connect" : "connection failed";
                continue;
            }
            if (q.conditional && refusesCondition(res.response)) {
                out.refused = true;
                out.r = std::move(res.response);
                return out;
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

    bool limitedNow() const { return http->downloadLimited() || http->uploadLimited(); }

    // The host (with its port) and the object's path (not encoded) for a key; "" is the bucket itself.
    void locate(const std::string &key, std::string &host, std::string &path) const {
        host = s.pathStyle ? ep.host : s.bucket + "." + ep.host;
        if (ep.port) host += ":" + std::to_string(ep.port);
        path = ep.basePath;
        if (s.pathStyle) path += "/" + s.bucket;
        if (!key.empty()) path += "/" + fullKey(key);
        if (path.empty()) path = "/";
    }

    HttpRequest build(const Req &q, const std::string &payloadHash, const Bytes &body) {
        std::string host, path;
        locate(q.key, host, path);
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
        h.bodyRef = &body;  // sent from the caller's own bytes: no second copy of a pack in memory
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

    // Whether a reply to a request carrying If-None-Match says the service will not take that header: any 501,
    // or a 400 whose error is NotImplemented or InvalidArgument and whose text names the header. Nothing else
    // counts (a 400 about something else, a 403, a 5xx other than 501).
    static bool refusesCondition(const HttpResponse &r) {
        if (r.status == 501) return true;
        if (r.status != 400) return false;
        std::string code = errorCode(r);
        if (code != "NotImplemented" && code != "InvalidArgument") return false;
        std::string body(r.body.begin(), r.body.begin() + std::ptrdiff_t(std::min<size_t>(r.body.size(), kSmallBody)));
        for (char &c : body) c = char(std::tolower(static_cast<unsigned char>(c)));
        return body.find("if-none-match") != std::string::npos;
    }

    // What a reply that is not a success means.
    Status failure(const HttpResponse &r) {
        int st = r.status;
        if (looksLikeWebPage(r)) return fail(Status::IoError, "the reply is a web page, not an S3 service's answer (wrong endpoint, a sign-in page, or a proxy)");
        if (st >= 300 && st < 400) return fail(Status::IoError, "the service redirected the request, which is not followed (check the endpoint and region)");
        std::string code = errorCode(r);
        std::string tail = " (HTTP " + std::to_string(st) + (code.empty() ? "" : ", " + code) + ")";
        const Status::Why why = classifyFailure(st, code);
        auto with = [why](Status s) {
            s.why = why;
            return s;
        };
        if (why == Status::Why::StorageFull) return with(fail(Status::IoError, "the storage is full" + tail));
        if (st == 401 || st == 403) return fail(Status::AccessRefused, "the service refused access" + tail);
        if (st == 404) {
            if (why == Status::Why::BucketGone) return with(fail(Status::IoError, "the bucket does not exist" + tail));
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

    // onlyIfAbsent with the header sent: probing (no fallback; `refusedOut` says the header was refused) or
    // the store trusting the service. Otherwise, and after a refusal, the look-first path below.
    Status putWith(const std::string &key, const Bytes &data, bool onlyIfAbsent, bool probing = false, bool *refusedOut = nullptr) {
        Status k = keyCheck(key);
        if (!k.ok()) return k;
        const bool header = onlyIfAbsent && (probing || (opt.trustConditionalPut && !refusedCondition.load()));
        if (header) {
            Req q;
            q.method = "PUT";
            q.key = key;
            q.body = &data;
            q.conditional = true;
            q.extra.emplace_back("if-none-match", "*");
            Sent r = send(q);
            if (!r.status.ok()) return r.status;
            if (r.refused) {
                refusedCondition = true;
                if (refusedOut) *refusedOut = true;
                if (probing) return fail(Status::IoError, "the service refuses \"If-None-Match\" (HTTP " + std::to_string(r.r.status) + ")");
                // fall through to the look-first path
            } else {
                int st = r.r.status;
                if (st == 412 || st == 409) {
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
        }
        if (onlyIfAbsent) {
            // The service ignores or refuses the condition: look first, then write. Two
            // writers can still both pass the look; that gap is the price.
            auto there = hasObject(key);
            if (!there.ok()) return there.status;
            if (there.value) return fail(Status::Exists, "object exists");
        }
        Req q;
        q.method = "PUT";
        q.key = key;
        q.body = &data;
        // A pack is named by its content, so a second put of it is the same object: it may be asked again.
        if (!onlyIfAbsent && packKey(key)) q.rescue = Rescue::Put;
        Sent r = send(q);
        if (!r.status.ok()) return r.status;
        int st = r.r.status;
        if (st == 200 || st == 201 || st == 204) {
            if (looksLikeWebPage(r.r)) return failure(r.r);
            return Status::good();
        }
        return failure(r.r);
    }

    static bool packKey(const std::string &key) { return key.compare(0, 6, "packs/") == 0; }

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
        if (packKey(key)) {
            q.rescue = Rescue::Get;
            q.resumable = true;
            q.from = ranged ? offset : 0;
            q.expect = ranged && cap == length ? length : 0;
        }
        Sent r = send(q);
        if (!r.status.ok()) { out.status = r.status; return out; }
        HttpResponse &h = r.r;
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
        out.value = std::move(h.body);  // the reply is not copied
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
    if (impl->opt.rescueStragglers) impl->watch = std::make_unique<StragglerWatch>(impl->opt.rescueRule, impl->opt.rescueClock);
    r.value.reset(new S3Store(std::move(impl)));
    return r;
}

S3Store::S3Store(std::unique_ptr<Impl> impl) : d_(std::move(impl)) {}
S3Store::~S3Store() = default;
uint64_t S3Store::requestsSent() const { return d_->sent; }
uint64_t S3Store::rescues() const { return d_->rescueCount; }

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
    HttpResponse &h = r.r;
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
    out.value.bytes = std::move(h.body);
    return out;
}

Result<bool> S3Store::exists(const std::string &key) {
    Result<bool> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    return d_->hasObject(key);
}

bool S3Store::downloadLimited() const { return d_->http && d_->http->downloadLimited(); }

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

namespace {
Result<std::vector<std::string>> keysOf(Result<std::vector<ListedObject>> &&t) {
    Result<std::vector<std::string>> r;
    r.status = t.status;
    r.value.reserve(t.value.size());
    for (ListedObject &o : t.value) r.value.push_back(std::move(o.key));
    return r;
}
}  // namespace

Result<std::vector<std::string>> S3Store::list(const std::string &prefix, const std::string &startAfter, size_t limit) {
    return keysOf(listWith(prefix, startAfter, limit, false));
}

Result<std::vector<ListedObject>> S3Store::listTimed(const std::string &prefix, const std::string &startAfter, size_t limit) {
    return listWith(prefix, startAfter, limit, false);
}

Status S3Store::copy(const std::string &from, const std::string &to) {
    Status k = d_->keyCheck(from);
    if (!k.ok()) return k;
    k = d_->keyCheck(to);
    if (!k.ok()) return k;
    Impl::Req q;
    q.method = "PUT";
    q.key = to;
    q.maxBody = kSmallBody;
    // The source as the service reads it: "/bucket/key", the key's bytes percent-encoded.
    q.extra.emplace_back("x-amz-copy-source", "/" + d_->s.bucket + "/" + uriEncode(d_->fullKey(from), true));
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) return r.status;
    const HttpResponse &h = r.r;
    if (h.status != 200) return d_->failure(h);
    if (looksLikeWebPage(h)) return d_->failure(h);
    // A copy can fail after the service has said 200: the body is then an Error, and a good one holds the new object's tag.
    bool result = false, error = false;
    std::string code;
    std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
        if (path.compare(0, 17, "CopyObjectResult/") == 0) result = true;
        else if (path == "Error/Code") { error = true; for (char c : text) if (std::isalnum(static_cast<unsigned char>(c)) && code.size() < 40) code += c; }
        else if (path.compare(0, 6, "Error/") == 0) error = true;
        return true;
    });
    if (error) return code == "NoSuchKey" ? fail(Status::NotFound, "no such object") : fail(Status::IoError, "the service did not copy the object (" + code + ")");
    if (!why.empty() || !result) return fail(Status::IoError, "the reply to a copy is not a valid answer");
    return Status::good();
}

Result<std::vector<std::string>> S3Store::listFolders(const std::string &prefix, size_t limit) {
    return keysOf(listWith(prefix, "", limit, true));
}

Result<std::vector<ListedObject>> S3Store::listWith(const std::string &prefix, const std::string &startAfter, size_t limit,
                                                    bool folders) {
    Result<std::vector<ListedObject>> out;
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
        std::vector<int64_t> times;     // the LastModified of each key (kNoTime: none, or not understood)
        std::vector<char> timeSeen;     // this key's LastModified element came
        bool timesOrder = true;         // each LastModified came after its own Key
        std::string nextToken, encoding;
        bool truncated = false, sawTruncated = false, bad = false;
        const size_t pageMax = std::min(perPage, limit - out.value.size());
        std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
            if (path == (folders ? "ListBucketResult/CommonPrefixes/Prefix" : "ListBucketResult/Contents/Key")) {
                if (keys.size() >= pageMax) { bad = true; return false; }  // more than max-keys
                keys.push_back(std::move(text));
                times.push_back(kNoTime);
                timeSeen.push_back(0);
            } else if (!folders && path == "ListBucketResult/Contents/LastModified") {
                // Key comes first in every answer seen; a LastModified before any Key, or a second one for the same key,
                // makes every time of this page unknown rather than possibly another object's.
                if (keys.empty() || timeSeen.back()) { timesOrder = false; return true; }
                timeSeen.back() = 1;
                int64_t t;
                if (parseIsoTime(text, t)) times.back() = t;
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
        if (!timesOrder) std::fill(times.begin(), times.end(), kNoTime);
        for (size_t at = 0; at < keys.size(); ++at) {
            std::string &raw = keys[at];
            std::string key;
            if (encoding == "url") { if (!urlDecode(raw, key)) key.clear(); } else key = std::move(raw);
            if (key.empty() || key.size() > kMaxKeyBytes || key.find('\0') != std::string::npos ||
                key.compare(0, wanted.size(), wanted) != 0 || key.size() == area.size() ||
                (!last.empty() && key <= last && !(key.size() < last.size() && last.compare(0, key.size(), key) == 0)) ||
                (folders && key.back() != '/')) {
                // outside what was asked for, or out of order: not our bucket's honest answer
                out.value.clear();
                out.status = fail(Status::IoError, "the list reply holds a key that was not asked for");
                return out;
            }
            last = key;
            out.value.push_back({key.substr(area.size()), folders ? kNoTime : times[at]});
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
    // Cloudflare R2 lists a key after the keys that begin with it ("k1" after "k14"): the caller gets byte order.
    auto byKey = [](const ListedObject &a, const ListedObject &b) { return a.key < b.key; };
    if (!std::is_sorted(out.value.begin(), out.value.end(), byKey)) std::sort(out.value.begin(), out.value.end(), byKey);
    if (std::adjacent_find(out.value.begin(), out.value.end(), [](const ListedObject &a, const ListedObject &b) { return a.key == b.key; }) != out.value.end()) {
        out.value.clear();
        out.status = fail(Status::IoError, "the list reply holds a key twice");
    }
    return out;
}

bool S3Store::conditionalRefused() const { return d_->refusedCondition.load(); }

Result<ConditionalPut> S3Store::probeConditionalPut() {
    Result<ConditionalPut> out;
    uint8_t rnd[8];
    randombytes_buf(rnd, sizeof rnd);
    const std::string key = "jd-probe/" + hexOf(rnd, sizeof rnd);
    const Bytes a{'a'}, b{'b'};
    bool refused = false;
    Status first = d_->putWith(key, a, true, true, &refused);
    if (refused) { out.value = ConditionalPut::Refused; return out; }  // nothing was written
    if (!first.ok()) { out.status = first; remove(key); return out; }
    Status second = d_->putWith(key, b, true, true, &refused);
    if (second.code == Status::Exists) out.value = ConditionalPut::Honored;
    else if (second.ok()) out.value = ConditionalPut::Ignored;  // it replaced the first
    else if (refused) out.value = ConditionalPut::Refused;
    else out.status = second;
    Status gone = remove(key);
    if (out.ok() && !gone.ok()) out.status = gone;
    return out;
}

bool isTimeout(const Status &s) { return s.message.find("timed out") != std::string::npos; }

namespace {

// A 2xx whose body is an error document (Complete does this) or a web page.
bool errorDocument(const HttpResponse &r) {
    if (r.body.empty() || r.body.size() > kSmallBody) return false;
    bool found = false;
    parseXml(r.body, XmlLimits(), [&](const std::string &path, std::string &&) {
        if (path.compare(0, 6, "Error/") == 0) found = true;
        return true;
    });
    return found;
}

bool allDigits(const std::string &s, uint64_t &v) { return numeric(s, v); }

}  // namespace

Result<std::string> S3Store::startUpload(const std::string &key) {
    Result<std::string> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    Impl::Req q;
    q.method = "POST";
    q.key = key;
    q.query.emplace_back("uploads", "");
    q.maxBody = kSmallBody;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) { out.status = r.status; return out; }
    const HttpResponse &h = r.r;
    if (h.status != 200 || looksLikeWebPage(h)) { out.status = d_->failure(h); return out; }
    std::string id;
    bool bad = false;
    std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
        if (path == "InitiateMultipartUploadResult/UploadId") {
            if (!id.empty() || !uploadIdOk(text)) { bad = true; return false; }
            id = std::move(text);
        } else if (path.compare(0, 6, "Error/") == 0) { bad = true; return false; }
        return true;
    });
    if (!why.empty() || bad || id.empty()) { out.status = fail(Status::IoError, "the reply to starting an upload in parts is not a valid answer"); return out; }
    out.value = id;
    return out;
}

Result<std::string> S3Store::uploadPart(const std::string &key, const std::string &uploadId, uint32_t number, Bytes &data) {
    Result<std::string> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    if (number < 1 || number > kMaxParts || !uploadIdOk(uploadId) || data.size() > kMaxPartSize) {
        out.status = fail(Status::BadArgument, "the part number or the upload is not usable");
        return out;
    }
    Impl::Req q;
    q.method = "PUT";
    q.key = key;
    q.query.emplace_back("partNumber", std::to_string(number));
    q.query.emplace_back("uploadId", uploadId);
    q.body = &data;
    q.movable = &data;
    q.maxBody = kSmallBody;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) { out.status = r.status; return out; }
    const HttpResponse &h = r.r;
    if (h.status != 200 || looksLikeWebPage(h)) { out.status = d_->failure(h); return out; }
    std::string tag = stripEtag(h.header("etag"));
    if (!etagOk(tag)) { out.status = fail(Status::IoError, "the service did not give a usable tag for the part"); return out; }
    out.value = tag;
    return out;
}

Status S3Store::completeUpload(const std::string &key, const std::string &uploadId, const std::vector<UploadPart> &parts) {
    Status k = d_->keyCheck(key);
    if (!k.ok()) return k;
    bool ok = uploadIdOk(uploadId) && !parts.empty() && parts.size() <= kMaxParts;
    uint32_t last = 0;
    for (const UploadPart &p : parts) {
        if (p.number <= last || p.number > kMaxParts || !etagOk(p.etag)) ok = false;
        last = p.number;
    }
    if (!ok) return fail(Status::BadArgument, "the parts to join are not in order, or are missing a tag");
    std::string xml = "<CompleteMultipartUpload>";
    for (const UploadPart &p : parts)
        xml += "<Part><PartNumber>" + std::to_string(p.number) + "</PartNumber><ETag>&quot;" + xmlText(p.etag) + "&quot;</ETag></Part>";
    xml += "</CompleteMultipartUpload>";
    Bytes body(xml.begin(), xml.end());
    Impl::Req q;
    q.method = "POST";
    q.key = key;
    q.query.emplace_back("uploadId", uploadId);
    q.body = &body;
    q.maxBody = kSmallBody;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) return r.status;
    const HttpResponse &h = r.r;
    if (h.status != 200) return d_->failure(h);
    if (looksLikeWebPage(h)) return d_->failure(h);
    if (errorDocument(h)) return fail(Status::IoError, "the service could not join the parts");
    return Status::good();
}

Status S3Store::abortUpload(const std::string &key, const std::string &uploadId) {
    Status k = d_->keyCheck(key);
    if (!k.ok()) return k;
    if (!uploadIdOk(uploadId)) return fail(Status::BadArgument, "the upload is not usable");
    Impl::Req q;
    q.method = "DELETE";
    q.key = key;
    q.query.emplace_back("uploadId", uploadId);
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) return r.status;
    int st = r.r.status;
    if (st == 200 || st == 204 || st == 404) return looksLikeWebPage(r.r) && st != 404 ? d_->failure(r.r) : Status::good();
    return d_->failure(r.r);
}

Result<std::vector<UploadPart>> S3Store::listParts(const std::string &key, const std::string &uploadId) {
    Result<std::vector<UploadPart>> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    if (!uploadIdOk(uploadId)) { out.status = fail(Status::BadArgument, "the upload is not usable"); return out; }
    auto bad = [&](const char *why) {
        out.value.clear();
        out.status = fail(Status::IoError, why);
        return out;
    };
    constexpr size_t kPerPage = 1000, kMaxListPages = 12;
    uint64_t marker = 0;
    for (size_t page = 0;; ++page) {
        if (page >= kMaxListPages) return bad("the service keeps sending more parts than an upload can have");
        Impl::Req q;
        q.method = "GET";
        q.key = key;
        q.maxBody = d_->opt.maxListBytes;
        q.query.emplace_back("uploadId", uploadId);
        q.query.emplace_back("max-parts", std::to_string(kPerPage));
        if (marker) q.query.emplace_back("part-number-marker", std::to_string(marker));
        Impl::Sent r = d_->send(q);
        if (!r.status.ok()) { out.status = r.status; out.value.clear(); return out; }
        const HttpResponse &h = r.r;
        if (h.status != 200 || looksLikeWebPage(h)) { out.status = d_->failure(h); out.value.clear(); return out; }
        if (h.truncated) return bad("the list of parts is larger than the allowed size");
        // The fields of a part come in any order (Garage sends the tag first): a field seen twice starts the next part.
        struct Entry { uint64_t number = 0, size = 0; std::string etag; bool haveNumber = false, haveSize = false, haveTag = false; };
        std::vector<Entry> entries;
        Entry cur;
        auto flush = [&] {
            if (cur.haveNumber || cur.haveSize || cur.haveTag) entries.push_back(cur);
            cur = Entry();
        };
        bool truncated = false, sawTruncated = false, broken = false;
        std::string markerText;
        std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
            if (path == "ListPartsResult/Part/PartNumber") {
                uint64_t n;
                if (cur.haveNumber) flush();
                if (entries.size() >= kPerPage || !allDigits(text, n) || n < 1 || n > kMaxParts) { broken = true; return false; }
                cur.number = n;
                cur.haveNumber = true;
            } else if (path == "ListPartsResult/Part/Size") {
                uint64_t n;
                if (cur.haveSize) flush();
                if (!allDigits(text, n) || n > kMaxPartSize) { broken = true; return false; }
                cur.size = n;
                cur.haveSize = true;
            } else if (path == "ListPartsResult/Part/ETag") {
                std::string t = stripEtag(text);
                if (cur.haveTag) flush();
                if (!etagOk(t)) { broken = true; return false; }
                cur.etag = t;
                cur.haveTag = true;
            } else if (path == "ListPartsResult/IsTruncated") {
                if (text != "true" && text != "false") { broken = true; return false; }
                truncated = text == "true";
                sawTruncated = true;
            } else if (path == "ListPartsResult/NextPartNumberMarker") {
                markerText = std::move(text);
            }
            return true;
        });
        flush();
        if (entries.size() > kPerPage) broken = true;
        if (!why.empty() || broken || !sawTruncated) return bad("the reply is not a valid list of parts");
        for (const Entry &e : entries) {
            if (!e.haveNumber || !e.haveSize || !e.haveTag || e.number <= marker || (!out.value.empty() && e.number <= out.value.back().number))
                return bad("the list of parts is out of order or incomplete");
            if (out.value.size() >= kMaxParts) return bad("the service lists more parts than an upload can have");
            UploadPart p;
            p.number = uint32_t(e.number);
            p.size = e.size;
            p.etag = e.etag;
            out.value.push_back(p);
        }
        if (!truncated) return out;
        uint64_t next;
        if (!allDigits(markerText, next) || next <= marker || next > kMaxParts || entries.empty() ||
            (!out.value.empty() && next < out.value.back().number))
            return bad("the list of parts has no usable next page");
        marker = next;
    }
}

Result<std::vector<UnfinishedUpload>> S3Store::listUnfinished(const std::string &prefix, size_t limit) {
    Result<std::vector<UnfinishedUpload>> out;
    if (limit == 0) return out;
    if (hasControl(prefix) || prefix.size() + d_->s.keyPrefix.size() > kMaxKeyBytes) {
        out.status = fail(Status::InvalidKey, "invalid key");
        return out;
    }
    const std::string &area = d_->s.keyPrefix;
    const std::string wanted = area + prefix;
    const size_t maxPages = limit / 1000 * 2 + 12;
    std::string keyMarker, idMarker;
    std::set<std::string> seen;
    for (size_t page = 0;; ++page) {
        auto bad = [&](const char *why) {
            out.value.clear();
            out.status = fail(Status::IoError, why);
            return out;
        };
        if (page >= maxPages) return bad("the service keeps sending more unfinished uploads than there are");
        const size_t pageMax = std::min<size_t>(1000, limit - out.value.size());
        Impl::Req q;
        q.method = "GET";
        q.maxBody = d_->opt.maxListBytes;
        q.query.emplace_back("uploads", "");
        q.query.emplace_back("encoding-type", "url");
        q.query.emplace_back("max-uploads", std::to_string(pageMax));
        if (!wanted.empty()) q.query.emplace_back("prefix", wanted);
        if (!keyMarker.empty()) q.query.emplace_back("key-marker", keyMarker);
        if (!idMarker.empty()) q.query.emplace_back("upload-id-marker", idMarker);
        Impl::Sent r = d_->send(q);
        if (!r.status.ok()) { out.status = r.status; out.value.clear(); return out; }
        const HttpResponse &h = r.r;
        if (h.status != 200 || looksLikeWebPage(h)) { out.status = d_->failure(h); out.value.clear(); return out; }
        if (h.truncated) return bad("the list of unfinished uploads is larger than the allowed size");
        struct Entry { std::string key, id; bool haveKey = false, haveId = false; };
        std::vector<Entry> entries;
        Entry cur;
        auto flush = [&] {
            if (cur.haveKey || cur.haveId) entries.push_back(cur);
            cur = Entry();
        };
        bool truncated = false, sawTruncated = false, broken = false;
        std::string nextKey, nextId, encoding;
        std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
            if (path == "ListMultipartUploadsResult/Upload/Key") {
                if (cur.haveKey) flush();
                if (entries.size() >= pageMax) { broken = true; return false; }
                cur.key = std::move(text);
                cur.haveKey = true;
            } else if (path == "ListMultipartUploadsResult/Upload/UploadId") {
                if (cur.haveId) flush();
                if (!uploadIdOk(text)) { broken = true; return false; }
                cur.id = std::move(text);
                cur.haveId = true;
            } else if (path == "ListMultipartUploadsResult/IsTruncated") {
                if (text != "true" && text != "false") { broken = true; return false; }
                truncated = text == "true";
                sawTruncated = true;
            } else if (path == "ListMultipartUploadsResult/NextKeyMarker") nextKey = std::move(text);
            else if (path == "ListMultipartUploadsResult/NextUploadIdMarker") nextId = std::move(text);
            else if (path == "ListMultipartUploadsResult/EncodingType") encoding = std::move(text);
            return true;
        });
        flush();
        if (entries.size() > pageMax) broken = true;
        if (!why.empty() || broken || !sawTruncated) return bad("the reply is not a valid list of unfinished uploads");
        if (encoding != "" && encoding != "url") return bad("the list reply uses an encoding that is not understood");
        for (Entry &e : entries) {
            std::string key;
            if (!e.haveKey || !e.haveId) return bad("the list of unfinished uploads has an entry that is not usable");
            if (encoding == "url") { if (!urlDecode(e.key, key)) return bad("the list of unfinished uploads has an entry that is not usable"); }
            else key = e.key;
            if (key.empty() || key.size() > kMaxKeyBytes || key.compare(0, wanted.size(), wanted) != 0 || key.size() == area.size())
                return bad("the list of unfinished uploads holds a key that was not asked for");
            UnfinishedUpload u;
            u.key = key.substr(area.size());
            u.uploadId = e.id;
            out.value.push_back(u);
        }
        if (!truncated || out.value.size() >= limit) break;
        std::string dKey;
        if (encoding == "url") { if (!urlDecode(nextKey, dKey)) return bad("the list of unfinished uploads has no usable next page"); }
        else dKey = nextKey;
        if (dKey.empty() || dKey.size() > kMaxKeyBytes || hasControl(dKey) || nextId.size() > 1024 || hasControl(nextId) ||
            !seen.insert(dKey + "\n" + nextId).second || entries.empty())
            return bad("the list of unfinished uploads has no usable next page");
        keyMarker = dKey;
        idMarker = nextId;
    }
    return out;
}

Result<std::string> S3Store::presignGet(const std::string &key, int64_t expiresSeconds, int64_t signAtSeconds) {
    Result<std::string> out;
    out.status = d_->keyCheck(key);
    if (!out.status.ok()) return out;
    if (expiresSeconds < 1 || expiresSeconds > kMaxPresignSeconds) {
        out.status = fail(Status::BadArgument, "a link can last from 1 second to 7 days");
        return out;
    }
    PresignRequest pr;
    d_->locate(key, pr.host, pr.path);
    pr.accessKeyId = d_->s.accessKeyId.view();
    pr.secret = reinterpret_cast<const uint8_t *>(d_->s.secretKey.view().data());
    pr.secretSize = d_->s.secretKey.view().size();
    pr.region = d_->s.region;
    pr.date = amzDate(signAtSeconds > 0 ? signAtSeconds : d_->opt.now ? d_->opt.now() : int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())));
    pr.expiresSeconds = expiresSeconds;
    const std::string query = presignGetQuery(pr);
    if (query.empty()) { out.status = fail(Status::BadArgument, "the link could not be made"); return out; }
    out.value = std::string(d_->ep.https ? "https://" : "http://") + pr.host + uriEncode(pr.path, true) + "?" + query;
    return out;
}

Result<Versioning> S3Store::getVersioning() {
    Result<Versioning> out;
    Impl::Req q;
    q.method = "GET";
    q.query.emplace_back("versioning", "");
    q.maxBody = kSmallBody;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) { out.status = r.status; return out; }
    const HttpResponse &h = r.r;
    if (h.status != 200 || looksLikeWebPage(h)) { out.status = d_->failure(h); return out; }
    if (h.body.empty()) return out;   // never turned on
    bool root = false, bad = false;
    std::string state;
    std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
        if (path.compare(0, 23, "VersioningConfiguration") == 0) root = true;
        if (path == "VersioningConfiguration/Status") state = std::move(text);
        else if (path.compare(0, 6, "Error/") == 0) bad = true;
        return true;
    });
    // A configuration with no Status is a bucket that never turned versioning on (S3 answers so).
    if (!why.empty() || bad || !root) { out.status = fail(Status::IoError, "the reply to a versioning question is not a valid answer"); return out; }
    if (state == "Enabled") out.value = Versioning::Enabled;
    else if (state == "Suspended") out.value = Versioning::Suspended;
    else if (state.empty()) out.value = Versioning::Off;
    else out.status = fail(Status::IoError, "the service named a versioning state this store does not know");
    return out;
}

Result<LifecycleInfo> S3Store::getLifecycle() {
    Result<LifecycleInfo> out;
    Impl::Req q;
    q.method = "GET";
    q.query.emplace_back("lifecycle", "");
    q.maxBody = kSmallBody * 16;
    Impl::Sent r = d_->send(q);
    if (!r.status.ok()) { out.status = r.status; return out; }
    const HttpResponse &h = r.r;
    if (h.status == 404 && Impl::errorCode(h) == "NoSuchLifecycleConfiguration") return out;
    if (h.status != 200 || looksLikeWebPage(h) || h.truncated) { out.status = d_->failure(h); return out; }
    bool root = false, bad = false, enabled = false, expiring = false;
    std::string why = parseXml(h.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
        if (path.compare(0, 22, "LifecycleConfiguration") == 0) root = true;
        if (path == "LifecycleConfiguration/Rule/Status") { out.value.hasRules = true; enabled = enabled || text == "Enabled"; }
        else if (path == "LifecycleConfiguration/Rule/Expiration/Days" || path == "LifecycleConfiguration/Rule/Expiration/Date" ||
                 path == "LifecycleConfiguration/Rule/NoncurrentVersionExpiration/NoncurrentDays")
            expiring = true;
        else if (path.compare(0, 6, "Error/") == 0) bad = true;
        return true;
    });
    if (!why.empty() || bad || !root) { out.status = fail(Status::IoError, "the reply to a lifecycle question is not a valid answer"); out.value = LifecycleInfo(); return out; }
    // (The rules' boundaries are not seen: an expiring rule counts when some rule is enabled.)
    out.value.expires = expiring && enabled;
    return out;
}

Result<int64_t> S3Store::serviceTime() {
    Result<int64_t> r;
    const Diagnosis d = diagnose();
    if (!d.haveServiceTime) {
        r.status = Status::error(Status::Unavailable, "the service gave no time");
        return r;
    }
    r.value = (d_->opt.now ? d_->opt.now() : int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()))) + d.serviceMinusLocal;
    return r;
}

Diagnosis S3Store::diagnose() {
    Diagnosis d;
    Impl::Req q;
    q.method = "GET";
    q.maxBody = kSmallBody * 4;
    q.query.emplace_back("list-type", "2");
    q.query.emplace_back("max-keys", "1");
    if (!d_->s.keyPrefix.empty()) q.query.emplace_back("prefix", d_->s.keyPrefix);
    static const Bytes none;
    HttpRequest h = d_->build(q, sha256Hex(none), none);
    ++d_->sent;
    HttpResult res = d_->http->perform(h);
    if (res.error != HttpError::None) {
        d.problem = res.error == HttpError::TlsFailed ? (res.tlsHandshake ? Problem::SecureFailed : Problem::Certificate)
                    : res.error == HttpError::Timeout ? Problem::TooSlow : Problem::CannotReach;
        return d;
    }
    const HttpResponse &r = res.response;
    d.httpStatus = r.status;
    int64_t service;
    if (parseHttpDate(r.header("date"), service)) {
        d.haveServiceTime = true;
        d.serviceMinusLocal = service - (d_->opt.now ? d_->opt.now() : int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())));
    }
    // Plain http to a service that only takes https answers with a redirect to the same place (R2 does: 301).
    if (!d_->ep.https && (r.status == 301 || r.status == 302 || r.status == 307 || r.status == 308) && r.header("location").compare(0, 8, "https://") == 0) {
        d.problem = Problem::UseHttps;
        return d;
    }
    if (looksLikeWebPage(r) || bodyLooksHtml(r)) { d.problem = Problem::NotS3; return d; }
    std::string code, region;
    if (!r.body.empty() && r.body.size() <= kSmallBody * 4 && !r.truncated) {
        parseXml(r.body, XmlLimits(), [&](const std::string &path, std::string &&text) {
            if (path == "Error/Code" && code.empty()) {
                for (char c : text) if (std::isalnum(static_cast<unsigned char>(c)) && code.size() < 40) code += c;
            } else if (path == "Error/Region" && region.empty()) region = text;
            return true;
        });
    }
    d.code = code;
    d.regionHint = cleanRegion(r.header("x-amz-bucket-region"));
    if (d.regionHint.empty()) d.regionHint = cleanRegion(region);
    if (r.status == 200) {
        bool root = false, sawTruncated = false;
        std::string why = parseXml(r.body, XmlLimits(), [&](const std::string &path, std::string &&) {
            if (path.compare(0, 16, "ListBucketResult") == 0) root = true;
            if (path == "ListBucketResult/IsTruncated") sawTruncated = true;
            return true;
        });
        d.problem = (why.empty() && root && sawTruncated) ? Problem::None : Problem::NotS3;
        return d;
    }
    if (code == "InvalidAccessKeyId" || (code == "Unauthorized" && r.status == 401)) d.problem = Problem::BadAccessKey;  // R2 says Unauthorized
    else if (code == "SignatureDoesNotMatch") d.problem = Problem::BadSecret;
    else if (code == "NoSuchBucket") d.problem = Problem::NoBucket;
    else if (code == "RequestTimeTooSkewed") d.problem = Problem::ClockOff;
    else if (code == "AuthorizationHeaderMalformed" || code == "PermanentRedirect" || code == "IllegalLocationConstraintException" || code == "InvalidRegionName" ||
             (r.status >= 300 && r.status < 400 && !d.regionHint.empty()))
        d.problem = Problem::WrongRegion;
    else if (code == "AccessDenied" && r.status == 403) d.problem = Problem::NoListPermission;
    else d.problem = Problem::Other;
    return d;
}

}  // namespace jd
