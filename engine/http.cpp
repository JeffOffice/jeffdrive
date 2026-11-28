#include "http.h"
#include <curl/curl.h>
#include <algorithm>
#include <cctype>
#include <mutex>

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
};

size_t onBody(char *data, size_t size, size_t n, void *user) {
    auto *t = static_cast<Transfer *>(user);
    size_t got = size * n;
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
    size_t room = size * n;
    size_t left = t->upload->size() - t->uploaded;
    size_t take = std::min(room, left);
    if (take) std::copy(t->upload->begin() + std::ptrdiff_t(t->uploaded), t->upload->begin() + std::ptrdiff_t(t->uploaded + take), dest);
    t->uploaded += take;
    return take;
}

class CurlClient : public HttpClient {
public:
    CurlClient() {
        static std::once_flag once;
        std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
    }

    HttpResult perform(const HttpRequest &req) override {
        HttpResult out;
        CURL *c = curl_easy_init();
        if (!c) { out.error = HttpError::Other; out.message = "cannot start the network library"; return out; }
        Transfer t{&out.response, req.maxBody, &req.body};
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
        curl_easy_setopt(c, CURLOPT_PROXY, "");             // never from the environment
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
        } else if (req.method == "PUT") {
            curl_easy_setopt(c, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(c, CURLOPT_INFILESIZE_LARGE, curl_off_t(req.body.size()));
            curl_easy_setopt(c, CURLOPT_READFUNCTION, onRead);
            curl_easy_setopt(c, CURLOPT_READDATA, &t);
        } else if (req.method != "GET") {
            curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, req.method.c_str());
            curl_easy_setopt(c, CURLOPT_NOBODY, 1L);
        }
        CURLcode rc = curl_easy_perform(c);
        long status = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
        curl_slist_free_all(hs);
        curl_easy_cleanup(c);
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
                out.message = "the service's certificate or secure connection failed the check";
                break;
            default:
                out.error = HttpError::Other;
                out.message = "the connection failed";
            }
        }
        return out;
    }
};

}  // namespace

std::unique_ptr<HttpClient> makeCurlClient() { return std::make_unique<CurlClient>(); }

}  // namespace jd
