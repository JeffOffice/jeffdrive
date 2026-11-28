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
#include "store.h"

namespace jd {

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

struct HttpRequest {
    std::string method;  // GET, HEAD, PUT, DELETE
    std::string url;     // absolute, already percent-encoded
    HttpHeaders headers;
    Bytes body;
    uint64_t maxBody = 1 << 20;  // the most response body bytes to keep
    int connectTimeoutSec = 15;
    int stallTimeoutSec = 30;  // no progress for this long ends the transfer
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

struct HttpResult {
    HttpError error = HttpError::None;
    std::string message;  // short, fixed wording; never carries a header, a URL, or a key
    HttpResponse response;
};

class HttpClient {
public:
    virtual ~HttpClient() = default;
    virtual HttpResult perform(const HttpRequest &request) = 0;
};

// Keeps at most `cap` bytes of the response body, setting `truncated` if more
// was there. Implementations and the test fake share this one rule.
void capBody(HttpResponse &r, uint64_t cap);

// True when plain http to this host is allowed without an explicit opt-in:
// only this computer (127.0.0.1, ::1, localhost).
bool isLoopbackHost(const std::string &host);

// The real client (libcurl). Always safe to create; the library starts up once.
std::unique_ptr<HttpClient> makeCurlClient();

}  // namespace jd
