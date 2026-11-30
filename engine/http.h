// The one doorway to the network. S3Store speaks to an HttpClient and nothing
// else, so the library behind it (libcurl today; the system's own HTTP stack on
// a platform where that is easier) can be replaced, and tests can play scripted
// replies without a socket. Nothing here knows about S3.
//
// What every implementation must do, because the server is not trusted:
//   - never follow a redirect (a 3xx comes back as an answer, for the caller to refuse);
//   - stop reading a body once it passes request.maxBody and say so (truncated),
//     so a hostile server cannot make us hold more than we asked for;
//   - for https, always check the server's certificate and name; there is no switch for it;
//   - give up on a connect that takes too long and on a transfer that stalls.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "ratelimit.h"
#include "secret.h"
#include "store.h"

namespace jd {

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
    std::string method;  // GET, HEAD, PUT, DELETE
    std::string url;     // absolute, already percent-encoded
    HttpHeaders headers;
    Bytes body;
    // When set, these bytes are sent instead of `body`, without a copy: the caller's memory must stay put until
    // perform() returns. Read the payload through payload().
    const Bytes *bodyRef = nullptr;
    const Bytes &payload() const { return bodyRef ? *bodyRef : body; }
    uint64_t maxBody = 1 << 20;  // the most response body bytes to keep
    int connectTimeoutSec = 15;
    int stallTimeoutSec = 30;  // no progress for this long ends the transfer
    // An explicit proxy ("http://host:port"), never one from the environment; empty for none. The user
    // and password (when given) belong to the caller and outlive the call.
    std::string proxyUrl;
    const SecretText *proxyUser = nullptr, *proxyPassword = nullptr;
};

struct HttpResponse {
    int status = 0;
    HttpHeaders headers;  // names in lower case
    Bytes body;
    bool truncated = false;  // the body was longer than request.maxBody; the rest was dropped
    // The value of the first header called `name` (lower case), or "".
    std::string header(const std::string &name) const;
};

// Why no answer came. TlsFailed (a certificate that does not check out, no
// common protocol) is never retried: asking again cannot make it true.
enum class HttpError { None, Connect, Timeout, TlsFailed, Other };

// What libcurl and the clock say about one request, for the speed tool (measurement only; nothing reads it
// to decide anything). Times are seconds on the steady clock (startS, endS) or since the request began.
struct HttpTiming {
    uint64_t handle = 0;      // the libcurl handle that carried it (the same handle keeps its connection)
    int64_t connId = -1;      // the connection's id from libcurl, -1 when the library does not say
    double startS = 0, endS = 0;  // just before and just after curl_easy_perform
    double connectS = 0, pretransferS = 0, startTransferS = 0, totalS = 0;  // libcurl's own clocks
    double firstReadS = -1;   // the first body byte asked for, since startS (-1: none was)
    double bodyCallbackS = 0;     // time spent inside the body callback (not reading the socket)
    uint64_t bodyBytes = 0;       // reply body bytes handed to the callback
    uint64_t bodyBytesFirst2S = 0;  // of them, the ones that arrived within 2 s of startS
};

struct HttpResult {
    HttpError error = HttpError::None;
    std::string message;  // short, fixed wording; never carries a header, a URL, or a key
    bool tlsHandshake = false;  // with TlsFailed: the secure handshake was refused (not a certificate that failed the check)
    uint32_t connections = 0;   // new connections this request had to open (0: a kept one was reused); for counting
    HttpTiming timing;  // of the last try
    HttpResponse response;
};

class HttpClient {
public:
    virtual ~HttpClient() = default;
    virtual HttpResult perform(const HttpRequest &request) = 0;
    // True while a download speed limit is set on this client.
    virtual bool downloadLimited() const { return false; }
};

// Keeps at most `cap` bytes of the response body, setting `truncated` if more
// was there. Implementations and the test fake share this one rule.
void capBody(HttpResponse &r, uint64_t cap);

// True when plain http to this host is allowed without an explicit opt-in:
// only this computer (127.0.0.1, ::1, localhost).
bool isLoopbackHost(const std::string &host);

// The real client (libcurl). Always safe to create; the library starts up once. Safe to call from
// several threads at once: each call uses its own libcurl handle, taken from a small store of idle
// ones, so a worker that asks again finds its connection still open. `limits`, when given, holds the
// speed of every transfer made through the client together (bytes of bodies, both ways), and may be
// changed while transfers run.
std::unique_ptr<HttpClient> makeCurlClient(std::shared_ptr<TransferLimits> limits = nullptr);

}  // namespace jd
