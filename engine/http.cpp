#include "http.h"
#include "putprobe.h"
#include <curl/curl.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

namespace jd {

std::string HttpResponse::header(const std::string &name) const {
    for (const auto &h : headers)
        if (h.first == name) return h.second;
    return std::string();
}

void capBody(HttpResponse &r, uint64_t cap) {
    if (r.body.size() > cap) {
        r.body.resize(size_t(cap));
        r.truncated = true;
    }
}

bool isLoopbackHost(const std::string &host) {
    std::string h;
    for (char c : host) h += char(std::tolower(static_cast<unsigned char>(c)));
    return h == "127.0.0.1" || h == "::1" || h == "[::1]" || h == "localhost";
}

namespace {

struct Transfer {
    HttpResponse *response;
    uint64_t cap;
    const Bytes *upload;
    size_t uploaded = 0;
    RateLimiter *up = nullptr, *down = nullptr;  // null: no limit
    double firstReadS = -1;  // steadySeconds() at the first read of the body
    double startS = 0;       // steadySeconds() just before the request
    double bodyCallbackS = 0;  // seconds inside onBody
    uint64_t bodyBytes = 0, bodyBytesFirst2S = 0;
};

// Bytes are let through a few KB at a time, so a limit is kept to within a fraction of a second.
constexpr size_t kLimitedChunk = 16 * 1024;

// A body that says how long it is gets one buffer of that size, so it is not grown by doubling (a reply of
// 16 MB would hold 32 MB, and 48 at the moment it moves). The size is a claim of the server: never more than
// the most the request keeps.
void reserveFor(HttpResponse &r, uint64_t cap) {
    const std::string len = r.header("content-length");
    uint64_t n = 0;
    if (len.empty() || len.size() > 18) return;
    for (char c : len) {
        if (c < '0' || c > '9') return;
        n = n * 10 + uint64_t(c - '0');
    }
    n = std::min<uint64_t>(n, cap);
    if (n > 0) r.body.reserve(size_t(n));
}

size_t onBody(char *data, size_t size, size_t n, void *user) {
    auto *t = static_cast<Transfer *>(user);
    size_t got = size * n;
    const double enterS = steadySeconds();
    struct Stamp {
        Transfer *t;
        double enterS;
        size_t got;
        ~Stamp() {
            const double now = steadySeconds();
            t->bodyCallbackS += now - enterS;
            t->bodyBytes += got;
            if (enterS - t->startS <= 2.0) t->bodyBytesFirst2S += got;
        }
    } stamp{t, enterS, got};
    if (t->down && got) t->down->take(got);  // waiting here lets the connection back up: the server slows down
    gBodyBytesArrived.fetch_add(got, std::memory_order_relaxed);
    if (t->response->body.capacity() == 0 && got) reserveFor(*t->response, t->cap);
    uint64_t room = t->cap - std::min<uint64_t>(t->cap, t->response->body.size());
    if (got > room) {
        // One byte past the cap is enough to know; returning less than we were
        // given makes curl stop the transfer.
        t->response->body.insert(t->response->body.end(), data, data + size_t(room));
        t->response->truncated = true;
        return 0;
    }
    t->response->body.insert(t->response->body.end(), data, data + got);
    return got;
}

size_t onHeader(char *data, size_t size, size_t n, void *user) {
    auto *r = static_cast<HttpResponse *>(user);
    size_t got = size * n;
    if (r->headers.size() >= 200 || got > 16384) return got;  // ignored, not stored
    std::string line(data, got);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.compare(0, 5, "HTTP/") == 0) {  // a new response (after 100-continue): start over
        r->headers.clear();
        return got;
    }
    size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) return got;
    std::string name = line.substr(0, colon);
    for (char &c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    size_t v = colon + 1;
    while (v < line.size() && (line[v] == ' ' || line[v] == '\t')) ++v;
    r->headers.emplace_back(std::move(name), line.substr(v));
    return got;
}

size_t onRead(char *dest, size_t size, size_t n, void *user) {
    auto *t = static_cast<Transfer *>(user);
    if (t->firstReadS < 0) t->firstReadS = steadySeconds();
    size_t room = size * n;
    size_t left = t->upload->size() - t->uploaded;
    size_t take = std::min(room, left);
    if (t->up && take) t->up->take(take);
    if (take) std::copy(t->upload->begin() + std::ptrdiff_t(t->uploaded), t->upload->begin() + std::ptrdiff_t(t->uploaded + take), dest);
    t->uploaded += take;
    return take;
}

// Lets libcurl start the body again (a connection it reused turned out to be closed).
int onSeek(void *user, curl_off_t offset, int origin) {
    auto *t = static_cast<Transfer *>(user);
    if (origin != SEEK_SET || offset < 0 || uint64_t(offset) > t->upload->size()) return CURL_SEEKFUNC_CANTSEEK;
    t->uploaded = size_t(offset);
    return CURL_SEEKFUNC_OK;
}

class CurlClient : public HttpClient {
public:
    explicit CurlClient(std::shared_ptr<TransferLimits> limits) : limits_(std::move(limits)) {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    }
    ~CurlClient() override {
        for (CURL *c : idle_) curl_easy_cleanup(c);
    }

    bool downloadLimited() const override { return limits_ && limits_->download.rate() != 0; }
    HttpResult perform(const HttpRequest &req) override {
        HttpResult out;
        CURL *c = take();
        if (!c) { out.error = HttpError::Other; out.message = "cannot start the network library"; return out; }
        Transfer t{&out.response, req.maxBody, &req.payload()};
        if (limits_) {
            t.up = &limits_->upload;
            t.down = &limits_->download;
        }
        curl_slist *hs = nullptr;
        for (const auto &h : req.headers) hs = curl_slist_append(hs, (h.first + ": " + h.second).c_str());
        hs = curl_slist_append(hs, "Expect:");  // no 100-continue round trip
        char err[CURL_ERROR_SIZE] = {0};
        curl_easy_setopt(c, CURLOPT_URL, req.url.c_str());
        curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
        curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "");
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(c, CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_1_1));
        curl_easy_setopt(c, CURLOPT_PATH_AS_IS, 1L);        // keep the path exactly as signed
        curl_easy_setopt(c, CURLOPT_PROXY, req.proxyUrl.c_str());  // "" unless asked for: never from the environment
        if (!req.proxyUrl.empty()) {
            curl_easy_setopt(c, CURLOPT_PROXYUSERNAME, req.proxyUser ? req.proxyUser->view().c_str() : "");
            curl_easy_setopt(c, CURLOPT_PROXYPASSWORD, req.proxyPassword ? req.proxyPassword->view().c_str() : "");
        }
        if (limits_) {
            curl_easy_setopt(c, CURLOPT_BUFFERSIZE, long(kLimitedChunk));
            curl_easy_setopt(c, CURLOPT_UPLOAD_BUFFERSIZE, long(kLimitedChunk));
        }
        if (const long rb = gRecvBufferBytes.load()) curl_easy_setopt(c, CURLOPT_BUFFERSIZE, rb);  // speed tool experiment
        curl_easy_setopt(c, CURLOPT_NETRC, long(CURL_NETRC_IGNORED));
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, long(req.connectTimeoutSec));
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, long(req.stallTimeoutSec));
        curl_easy_setopt(c, CURLOPT_MAXREDIRS, 0L);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hs);
        curl_easy_setopt(c, CURLOPT_ERRORBUFFER, err);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onBody);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader);
        curl_easy_setopt(c, CURLOPT_HEADERDATA, &out.response);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "JeffDrive");
        if (req.method == "HEAD") {
            curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
        } else if (req.method == "PUT" || req.method == "POST") {
            if (req.method == "POST") curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "POST");
            curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, curl_off_t(req.payload().size()));
            curl_easy_setopt(c, CURLOPT_READFUNCTION, onRead);
            curl_easy_setopt(c, CURLOPT_READDATA, &t);
            curl_easy_setopt(c, CURLOPT_SEEKFUNCTION, onSeek);
            curl_easy_setopt(c, CURLOPT_SEEKDATA, &t);
        } else if (req.method != "GET") {
            curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, req.method.c_str());
            curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
        }
        double startS = steadySeconds();
        t.startS = startS;
        CURLcode rc = curl_easy_perform(c);
        // A kept connection the server has since closed fails at once, before any answer: that is not
        // the request's fault, so it is made again, once, on a new connection (a body from memory
        // can be sent again from its start).
        long fresh = 1;
        curl_easy_getinfo(c, CURLINFO_NUM_CONNECTS, &fresh);
        if (fresh == 0 && (rc == CURLE_SEND_ERROR || rc == CURLE_RECV_ERROR || rc == CURLE_GOT_NOTHING)) {
            out = HttpResult();
            t.uploaded = 0;
            t.firstReadS = -1;
            t.bodyCallbackS = 0;
            t.bodyBytes = t.bodyBytesFirst2S = 0;
            curl_easy_setopt(c, CURLOPT_FRESH_CONNECT, 1L);
            startS = steadySeconds();
            t.startS = startS;
            rc = curl_easy_perform(c);
        }
        out.timing = timingOf(c, t, startS);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        long opened = 0;
        curl_easy_getinfo(c, CURLINFO_NUM_CONNECTS, &opened);
        out.connections = uint32_t(opened);
        curl_slist_free_all(hs);
        // A handle that failed is not kept (its connection may be half dead); one that got an answer is,
        // with its open connection, for the next request of whoever asks next.
        if (rc == CURLE_OK) give(c);
        else curl_easy_cleanup(c);
        out.response.status = int(status);
        if (rc == CURLE_WRITE_ERROR && out.response.truncated) rc = CURLE_OK;  // our own cap stopped it
        if (rc != CURLE_OK) {
            out.response = HttpResponse();
            switch (rc) {
            case CURLE_OPERATION_TIMEDOUT:
                out.error = HttpError::Timeout;
                out.message = "the connection timed out";
                break;
            case CURLE_COULDNT_RESOLVE_HOST:
            case CURLE_COULDNT_CONNECT:
                out.error = HttpError::Connect;
                out.message = "cannot connect to the service";
                break;
            case CURLE_PEER_FAILED_VERIFICATION:
            case CURLE_SSL_CONNECT_ERROR:
            case CURLE_SSL_CERTPROBLEM:
            case CURLE_SSL_CACERT_BADFILE:
                out.error = HttpError::TlsFailed;
                out.tlsHandshake = rc == CURLE_SSL_CONNECT_ERROR;  // a refused handshake (R2 does this for an account it does not have)
                out.message = "the service's certificate or secure connection failed the check";
                break;
            default:
                out.error = HttpError::Other;
                out.message = "the connection failed";
            }
        }
        return out;
    }

private:
    static HttpTiming timingOf(CURL *c, const Transfer &t, double startS) {
        HttpTiming m;
        m.handle = uint64_t(reinterpret_cast<uintptr_t>(c));
        m.startS = startS;
        m.endS = steadySeconds();
        if (t.firstReadS >= 0) m.firstReadS = t.firstReadS - startS;
        m.bodyCallbackS = t.bodyCallbackS;
        m.bodyBytes = t.bodyBytes;
        m.bodyBytesFirst2S = t.bodyBytesFirst2S;
        curl_off_t v = 0;
#ifdef CURLINFO_CONN_ID
        if (curl_easy_getinfo(c, CURLINFO_CONN_ID, &v) == CURLE_OK) m.connId = int64_t(v);
#endif
        if (curl_easy_getinfo(c, CURLINFO_CONNECT_TIME_T, &v) == CURLE_OK) m.connectS = double(v) / 1e6;
        if (curl_easy_getinfo(c, CURLINFO_PRETRANSFER_TIME_T, &v) == CURLE_OK) m.pretransferS = double(v) / 1e6;
        if (curl_easy_getinfo(c, CURLINFO_STARTTRANSFER_TIME_T, &v) == CURLE_OK) m.startTransferS = double(v) / 1e6;
        if (curl_easy_getinfo(c, CURLINFO_TOTAL_TIME_T, &v) == CURLE_OK) m.totalS = double(v) / 1e6;
        return m;
    }
    // At most this many idle handles are kept: more workers than that open a connection each time.
    static constexpr size_t kKeep = 16;
    CURL *take() {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (!idle_.empty()) {
                CURL *c = idle_.back();
                idle_.pop_back();
                curl_easy_reset(c);  // options are cleared; the connections are kept
                return c;
            }
        }
        return curl_easy_init();
    }
    void give(CURL *c) {
        std::lock_guard<std::mutex> lock(m_);
        if (idle_.size() < kKeep) idle_.push_back(c);
        else curl_easy_cleanup(c);
    }
    std::shared_ptr<TransferLimits> limits_;
    std::mutex m_;
    std::vector<CURL *> idle_;
};

}  // namespace

std::unique_ptr<HttpClient> makeCurlClient(std::shared_ptr<TransferLimits> limits) {
    return std::make_unique<CurlClient>(std::move(limits));
}

}  // namespace jd
