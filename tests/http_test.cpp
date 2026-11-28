// The real HTTP client (libcurl) against a throwaway server on this computer's
// loopback address: what the fake layers cannot show. No outside network.
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <thread>
#include "check.h"
#include "http.h"

using namespace jd;

namespace {

class LoopServer {
public:
    using Handler = std::function<void(int fd, const std::string &request)>;
    explicit LoopServer(Handler h) : handler_(std::move(h)) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = 0;
        int one = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof a);
        listen(fd_, 8);
        socklen_t n = sizeof a;
        getsockname(fd_, reinterpret_cast<sockaddr *>(&a), &n);
        port = ntohs(a.sin_port);
        thread_ = std::thread([this] { run(); });
    }
    ~LoopServer() {
        stop_ = true;
        thread_.join();
        ::close(fd_);
    }
    int port = 0;
    std::atomic<int> accepted{0};
    std::string url(const std::string &path = "/") const { return "http://127.0.0.1:" + std::to_string(port) + path; }

private:
    void run() {
        while (!stop_) {
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, 50) <= 0) continue;
            int c = ::accept(fd_, nullptr, nullptr);
            if (c < 0) continue;
            ++accepted;
            std::string req;
            char buf[4096];
            size_t need = std::string::npos;
            while (need == std::string::npos || req.size() < need) {
                pollfd q{c, POLLIN, 0};
                if (poll(&q, 1, 2000) <= 0) break;
                ssize_t r = ::read(c, buf, sizeof buf);
                if (r <= 0) break;
                req.append(buf, size_t(r));
                size_t end = req.find("\r\n\r\n");
                if (end != std::string::npos && need == std::string::npos) {
                    size_t cl = req.find("Content-Length: ");
                    size_t len = cl == std::string::npos ? 0 : size_t(std::atoll(req.c_str() + cl + 16));
                    need = end + 4 + len;
                }
            }
            handler_(c, req);
            ::close(c);
        }
    }
    Handler handler_;
    int fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

bool sendAll(int fd, const std::string &s) {
    size_t at = 0;
    while (at < s.size()) {
        ssize_t r = ::send(fd, s.data() + at, s.size() - at, MSG_NOSIGNAL);
        if (r <= 0) return false;
        at += size_t(r);
    }
    return true;
}

HttpRequest get(const std::string &url) {
    HttpRequest r;
    r.method = "GET";
    r.url = url;
    return r;
}

}  // namespace

TEST(http_client_basic_get_head_and_put) {
    std::string seen;
    LoopServer srv([&](int fd, const std::string &req) {
        seen = req;
        if (req.compare(0, 4, "HEAD") == 0) sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nETag: \"e\"\r\n\r\n");
        else sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Thing: Yes  \r\nConnection: close\r\n\r\nhello");
    });
    auto c = makeCurlClient();
    HttpResult g = c->perform(get(srv.url("/a/b")));
    CHECK(g.error == HttpError::None);
    CHECK_EQ(g.response.status, 200);
    CHECK_EQ(std::string(g.response.body.begin(), g.response.body.end()), std::string("hello"));
    CHECK_EQ(g.response.header("x-thing"), std::string("Yes  "));
    CHECK(!g.response.truncated);
    CHECK(seen.compare(0, 14, "GET /a/b HTTP/") == 0);
    HttpRequest h = get(srv.url("/h"));
    h.method = "HEAD";
    HttpResult hr = c->perform(h);
    CHECK(hr.error == HttpError::None && hr.response.body.empty() && hr.response.header("etag") == "\"e\"");
    // PUT sends the body with a Content-Length, no 100-continue, and our headers
    HttpRequest p;
    p.method = "PUT";
    p.url = srv.url("/up");
    p.headers = {{"x-test", "1"}, {"if-none-match", "*"}};
    p.body = Bytes(100000, 'z');
    HttpResult pr = c->perform(p);
    CHECK(pr.error == HttpError::None && pr.response.status == 200);
    CHECK(seen.find("Content-Length: 100000") != std::string::npos);
    CHECK(seen.find("Expect") == std::string::npos);
    CHECK(seen.find("x-test: 1") != std::string::npos);
    CHECK(seen.find("if-none-match: *") != std::string::npos);
    CHECK_EQ(seen.size(), seen.find("\r\n\r\n") + 4 + 100000);
}

TEST(http_client_stops_reading_at_the_cap) {
    LoopServer srv([](int fd, const std::string &) {
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 50000000\r\n\r\n");
        std::string chunk(65536, 'x');
        for (int i = 0; i < 600; ++i)
            if (!sendAll(fd, chunk)) break;  // the client hung up: stop
    });
    auto c = makeCurlClient();
    HttpRequest r = get(srv.url());
    r.maxBody = 1000;
    HttpResult res = c->perform(r);
    CHECK(res.error == HttpError::None);
    CHECK_EQ(res.response.status, 200);
    CHECK(res.response.truncated);
    CHECK_EQ(res.response.body.size(), size_t(1000));
}

TEST(http_client_never_follows_a_redirect) {
    LoopServer other([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nevil"); });
    LoopServer srv([&](int fd, const std::string &) {
        sendAll(fd, "HTTP/1.1 307 Temporary Redirect\r\nLocation: " + other.url("/x") + "\r\nContent-Length: 0\r\n\r\n");
    });
    auto c = makeCurlClient();
    HttpResult res = c->perform(get(srv.url()));
    CHECK(res.error == HttpError::None);
    CHECK_EQ(res.response.status, 307);
    CHECK_EQ(other.accepted.load(), 0);
}

TEST(http_client_failures_are_told_apart) {
    auto c = makeCurlClient();
    int closedPort;
    {
        LoopServer gone([](int, const std::string &) {});
        closedPort = gone.port;
    }
    HttpResult refused = c->perform(get("http://127.0.0.1:" + std::to_string(closedPort) + "/"));
    CHECK(refused.error == HttpError::Connect);
    // https to a server that only speaks plain http: the secure check fails, and says so
    LoopServer plain([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi"); });
    HttpResult tls = c->perform(get("https://127.0.0.1:" + std::to_string(plain.port) + "/"));
    CHECK(tls.error == HttpError::TlsFailed || tls.error == HttpError::Other);
    CHECK(tls.response.body.empty());
    // a body cut short of its Content-Length is an error, not a smaller answer
    LoopServer cut([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nshort"); });
    HttpResult res = c->perform(get(cut.url()));
    CHECK(res.error != HttpError::None);
    // only http and https are spoken
    HttpResult file = c->perform(get("file:///etc/passwd"));
    CHECK(file.error != HttpError::None);
    HttpResult ftp = c->perform(get("ftp://127.0.0.1/x"));
    CHECK(ftp.error != HttpError::None);
}

TEST(http_client_ignores_proxy_settings_in_the_environment) {
    LoopServer srv([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"); });
    setenv("http_proxy", "http://127.0.0.1:1", 1);
    setenv("HTTP_PROXY", "http://127.0.0.1:1", 1);
    setenv("all_proxy", "http://127.0.0.1:1", 1);
    auto c = makeCurlClient();
    HttpResult res = c->perform(get(srv.url()));
    unsetenv("http_proxy");
    unsetenv("HTTP_PROXY");
    unsetenv("all_proxy");
    CHECK(res.error == HttpError::None && res.response.status == 200);
}

SLOW_TEST(http_client_gives_up_on_a_stalled_transfer) {
    std::atomic<bool> done{false};
    LoopServer srv([&](int fd, const std::string &) {
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\nabc");
        for (int i = 0; i < 100 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    });
    auto c = makeCurlClient();
    HttpRequest r = get(srv.url());
    r.stallTimeoutSec = 1;
    auto t0 = std::chrono::steady_clock::now();
    HttpResult res = c->perform(r);
    double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    done = true;
    CHECK(res.error == HttpError::Timeout);
    CHECK(secs < 8);
}
#endif
