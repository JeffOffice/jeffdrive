// The real HTTP client (libcurl) against a throwaway server on this computer's
// loopback address: what the fake layers cannot show. No outside network.
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <functional>
#include <memory>
#include <thread>
#include <vector>
#include "check.h"
#include "http.h"
#include "putprobe.h"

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

TEST(http_client_posts_a_body_and_an_empty_post) {
    std::string seen;
    LoopServer srv([&](int fd, const std::string &req) {
        seen = req;
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
    });
    auto c = makeCurlClient();
    HttpRequest p;
    p.method = "POST";
    p.url = srv.url("/key?uploadId=u");
    p.body = Bytes(3000, 'q');
    HttpResult r = c->perform(p);
    CHECK(r.error == HttpError::None && r.response.status == 200);
    CHECK(seen.compare(0, 24, "POST /key?uploadId=u HTT") == 0);
    CHECK(seen.find("Content-Length: 3000") != std::string::npos);
    CHECK_EQ(seen.size(), seen.find("\r\n\r\n") + 4 + 3000);
    p.body.clear();
    p.url = srv.url("/key?uploads");
    HttpResult e = c->perform(p);
    CHECK(e.error == HttpError::None && e.response.status == 200);
    CHECK(seen.compare(0, 4, "POST") == 0);
    CHECK(seen.find("Content-Length: 0") != std::string::npos);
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

TEST(http_client_reads_a_reply_into_one_buffer_of_the_length_it_announced) {
    const size_t n = 3000000;  // not a power of two: growing by doubling would end at 4194304
    LoopServer srv([n](int fd, const std::string &) {
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(n) + "\r\n\r\n");
        sendAll(fd, std::string(n, 'x'));
    });
    auto c = makeCurlClient();
    const uint64_t before = gBodyBytesArrived.load();
    HttpRequest r = get(srv.url());
    r.maxBody = 50u << 20;
    HttpResult res = c->perform(r);
    CHECK(res.error == HttpError::None);
    CHECK_EQ(res.response.body.size(), n);
    CHECK_EQ(res.response.body.capacity(), n);
    CHECK_EQ(gBodyBytesArrived.load() - before, uint64_t(n));  // the bytes that arrived are counted as they come
}

TEST(http_client_never_reserves_more_than_the_request_keeps_for_a_length_it_was_told) {
    LoopServer srv([](int fd, const std::string &) {
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 4000000000\r\n\r\n");
        sendAll(fd, std::string(5000, 'x'));  // then nothing: the length was a lie
    });
    auto c = makeCurlClient();
    HttpRequest r = get(srv.url());
    r.maxBody = 100000;
    r.stallTimeoutSec = 1;
    HttpResult res = c->perform(r);
    CHECK(res.response.body.capacity() <= size_t(100000));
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

TEST(http_client_tells_the_record_about_a_plain_connection_and_not_about_a_failed_one) {
    auto record = std::make_shared<ConnectionRecord>();
    auto c = makeCurlClient(nullptr, record);
    LoopServer srv([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi"); });
    CHECK(!record->last().has_value());
    HttpResult https = c->perform(get("https://127.0.0.1:" + std::to_string(srv.port) + "/"));   // fails: nothing agreed
    CHECK(https.error != HttpError::None);
    CHECK(!record->last().has_value());
    HttpResult ok = c->perform(get(srv.url()));
    CHECK(ok.error == HttpError::None);
    CHECK(record->last().has_value());
    CHECK(!record->last()->secure);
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

TEST(http_client_goes_through_an_explicit_proxy_with_its_login) {
    std::string seen;
    LoopServer proxy([&](int fd, const std::string &req) {
        seen = req;
        sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    });
    auto c = makeCurlClient();
    SecretText user("proxy-user"), pass("proxy-pass");
    HttpRequest r = get("http://objects.invalid:9000/bucket/key");  // a name nobody can reach except through the proxy
    r.proxyUrl = proxy.url();
    r.proxyUser = &user;
    r.proxyPassword = &pass;
    HttpResult res = c->perform(r);
    CHECK(res.error == HttpError::None && res.response.status == 200);
    CHECK(seen.compare(0, 46, "GET http://objects.invalid:9000/bucket/key HTT") == 0);
    CHECK(seen.find("Proxy-Authorization: Basic cHJveHktdXNlcjpwcm94eS1wYXNz") != std::string::npos);  // proxy-user:proxy-pass
    // And with none given, nothing goes to a proxy: this one is not asked.
    seen.clear();
    LoopServer direct([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"); });
    HttpResult res2 = c->perform(get(direct.url("/x")));
    CHECK(res2.error == HttpError::None && seen.empty());
}

TEST(http_client_may_be_used_by_several_threads_at_once) {
    LoopServer srv([](int fd, const std::string &) { sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok"); });
    auto c = makeCurlClient();
    std::atomic<int> good{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&] {
            for (int i = 0; i < 5; ++i) {
                HttpResult res = c->perform(get(srv.url("/t")));
                if (res.error == HttpError::None && res.response.status == 200 && res.response.body.size() == 2) ++good;
            }
        });
    for (auto &t : threads) t.join();
    CHECK_EQ(good.load(), 20);
}

SLOW_TEST(http_client_holds_both_directions_to_the_limit_across_threads) {
    LoopServer srv([](int fd, const std::string &req) {
        if (req.compare(0, 3, "PUT") == 0) sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        else sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 300000\r\n\r\n" + std::string(300000, 'x'));
    });
    auto limits = std::make_shared<TransferLimits>();
    limits->upload.setRate(200000);
    limits->download.setRate(200000);
    auto c = makeCurlClient(limits);
    auto run = [&](bool up) {
        auto t0 = std::chrono::steady_clock::now();
        std::vector<std::thread> threads;
        for (int t = 0; t < 2; ++t)  // two at once: the limit is for both together
            threads.emplace_back([&] {
                HttpRequest r = get(srv.url("/f"));
                r.maxBody = 1 << 20;
                if (up) { r.method = "PUT"; r.body = Bytes(300000, 'y'); }
                HttpResult res = c->perform(r);
                CHECK(res.error == HttpError::None && res.response.status == 200);
            });
        for (auto &t : threads) t.join();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };
    // 600 KB at 200 KB/s: three seconds, less the first bucket (20 KB) and the sockets' own buffering.
    const double down = run(false), up = run(true);
    CHECK(down >= 2.4 && down <= 6);
    CHECK(up >= 2.4 && up <= 6);
    // A new rate takes hold at once.
    limits->download.setRate(0);
    CHECK(run(false) < 1.5);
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

// ---- a request that crawls: the client reports the bytes to the request's flight and stops when told to

namespace {

std::string patterned(size_t n) {
    std::string s(n, 'x');
    for (size_t i = 0; i < n; ++i) s[i] = char((i * 7 + i / 251) & 0xff);
    return s;
}

// The clock the rule reads is the server's: each chunk it sends is one second, so the rule sees a transfer at 60 KB/s
// beside two that move 400 KB/s. Nothing waits for real time, but the server does wait for the client: it does not
// tick the clock past a chunk until the client has looked at the transfer (called the clock through its progress
// check) since the chunk was sent, so however the threads are scheduled the client sees the clock move one second at
// a time, in step with the bytes. Every wait is bounded; a wait that runs out is a failure of the test (`stalled`).
struct Crawl {
    static constexpr size_t kBody = 3000000;
    std::string all = patterned(kBody);
    std::atomic<double> clock{0};
    std::atomic<int> clientLooks{0};  // times the client's own progress check read the clock
    std::atomic<std::thread::id> serverThread{};
    std::atomic<bool> stalled{false};
    StragglerWatch watch{RescueRule{}, [this] {
        if (std::this_thread::get_id() != serverThread.load()) ++clientLooks;
        return clock.load();
    }};
    std::unique_ptr<StragglerWatch::Flight> p1 = watch.begin(FlightKind::Get, kBody, 0), p2 = watch.begin(FlightKind::Get, kBody, 0);
    uint64_t peerDone = 0;
    std::atomic<int> requests{0};
    std::atomic<bool> corruptOverlap{false};
    // Waits (at most `limitS` real seconds) until `ready()`, or the client has hung up. False: it ran out.
    template <class F>
    bool waitFor(int fd, F ready, int limitS = 30) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(limitS);
        while (!ready()) {
            char b;
            if (::recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) == 0) return true;  // the client closed: nothing more to pace
            if (std::chrono::steady_clock::now() > end) {
                stalled = true;
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }
    // One second passes: the clock, and the two neighbours' 400 KB.
    void tick() {
        clock = clock.load() + 1.0;
        peerDone += 400000;
        p1->progress(peerDone);
        p2->progress(peerDone);
    }
    // What the server does with a request: the whole body, or the rest from a Range, 60,000 bytes a "second".
    void serve(int fd, const std::string &req) {
        serverThread = std::this_thread::get_id();
        ++requests;
        size_t from = 0;
        const size_t r = req.find("Range: bytes=");
        const bool ranged = r != std::string::npos;
        if (ranged) from = size_t(std::atoll(req.c_str() + r + 13));
        std::string body = all.substr(from);
        if (ranged && corruptOverlap) body[0] = char(body[0] ^ 1);
        std::string head = ranged ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(from) + "-" + std::to_string(kBody - 1) + "/" + std::to_string(kBody) + "\r\n"
                                  : "HTTP/1.1 200 OK\r\n";
        if (!sendAll(fd, head + "ETag: \"t1\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n")) return;
        for (size_t at = 0; at < body.size(); at += 60000) {
            const int looks = clientLooks.load();
            if (!sendAll(fd, body.substr(at, 60000))) return;
            if (ranged) continue;  // the second try runs at full speed: the clock stands still
            // The client has looked at the transfer since this chunk went out (at the clock it was sent at).
            if (!waitFor(fd, [&] { return clientLooks.load() > looks; })) return;
            tick();
        }
    }
};

}  // namespace

TEST(http_client_stops_a_crawling_download_keeps_what_came_and_builds_the_rest_in_the_same_buffer) {
    Crawl w;
    LoopServer srv([&w](int fd, const std::string &req) { w.serve(fd, req); });
    auto c = makeCurlClient();
    auto mine = w.watch.begin(FlightKind::Get, 0, 0);
    HttpRequest r = get(srv.url());
    r.maxBody = 50u << 20;
    r.flight = mine.get();
    HttpResult first = c->perform(r);
    mine.reset();
    CHECK(!w.stalled);  // the server waited for the client's progress checks and none came in time
    CHECK(first.error == HttpError::Rescued);
    CHECK_EQ(first.response.status, 200);
    CHECK_EQ(first.response.header("etag"), std::string("\"t1\""));
    CHECK(first.rescue.rate < first.rescue.peerRate * 0.2);
    CHECK(first.rescue.ageS >= 5.0);
    const size_t got = first.response.body.size();
    CHECK(got > 0 && got < Crawl::kBody);
    CHECK(std::string(first.response.body.begin(), first.response.body.end()) == w.all.substr(0, got));  // what came is the start
    Bytes prefix = std::move(first.response.body);
    const uint8_t *buffer = prefix.data();
    const size_t overlap = std::min<size_t>(prefix.size(), 16384);
    HttpRequest again = get(srv.url());
    again.maxBody = 50u << 20;
    again.headers.emplace_back("Range", "bytes=" + std::to_string(got - overlap) + "-");
    again.prefix = &prefix;
    again.overlap = overlap;
    HttpResult rest = c->perform(again);
    CHECK(rest.error == HttpError::None);
    CHECK_EQ(rest.response.status, 206);
    CHECK_EQ(rest.response.body.size(), Crawl::kBody);
    CHECK(std::string(rest.response.body.begin(), rest.response.body.end()) == w.all);
    CHECK(rest.response.body.data() == buffer);  // one buffer for the reply, the prefix's own
    CHECK_EQ(w.requests.load(), 2);
    CHECK(rest.connections >= 1);  // the crawling connection was closed, not kept: the second try opened a new one
}

TEST(http_client_counts_what_is_left_from_the_reply_not_from_the_size_asked_for) {
    // A read of 4 MB near the end of an object: the reply says 600,000 bytes. Its headers are in, and the body is late
    // (seven seconds of the pretend clock go by, in which the neighbours run at full speed). Little is left of it, so
    // it is left to finish, though 4 MB were asked for.
    Crawl w;
    const std::string body = w.all.substr(0, 600000);
    auto mine = w.watch.begin(FlightKind::Get, uint64_t(4) << 20, 0);
    LoopServer srv([&](int fd, const std::string &) {
        w.serverThread = std::this_thread::get_id();
        if (!sendAll(fd, "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-599999/600000\r\nETag: \"t1\"\r\nContent-Length: 600000\r\n\r\n")) return;
        // The seven seconds begin once the client has taken the reply's length (600,000, not the 4 MB asked for) from the
        // headers: before that, a look at the clock would see a request of 4 MB that has moved nothing in seven seconds.
        if (!w.waitFor(fd, [&] { return mine->total() == 600000; })) return;
        for (int i = 0; i < 7; ++i) w.tick();
        // The body follows once the client has looked at the clock again (libcurl looks at least once a second).
        const int looks = w.clientLooks.load();
        if (!w.waitFor(fd, [&] { return w.clientLooks.load() > looks; })) return;
        sendAll(fd, body);
    });
    auto c = makeCurlClient();
    HttpRequest r = get(srv.url());
    r.maxBody = 50u << 20;
    r.flight = mine.get();
    HttpResult res = c->perform(r);
    CHECK(!w.stalled);
    CHECK(res.error == HttpError::None);
    CHECK_EQ(res.response.status, 206);
    CHECK(std::string(res.response.body.begin(), res.response.body.end()) == body);
}

TEST(http_client_refuses_a_rest_that_does_not_continue_what_it_holds) {
    Crawl w;
    w.corruptOverlap = true;
    LoopServer srv([&w](int fd, const std::string &req) { w.serve(fd, req); });
    auto c = makeCurlClient();
    Bytes prefix(w.all.begin(), w.all.begin() + 100000);
    HttpRequest again = get(srv.url());
    again.maxBody = 50u << 20;
    again.headers.emplace_back("Range", "bytes=84000-");
    again.prefix = &prefix;
    again.overlap = 16000;
    HttpResult rest = c->perform(again);
    CHECK(rest.error == HttpError::Other);
    CHECK(rest.resumeMismatch);
    CHECK(rest.response.body.empty());
}

TEST(http_client_stops_a_crawling_upload_before_the_body_is_all_sent) {
    // A server that takes the head of the request and then reads no more, so the body backs up in the buffers.
    const size_t n = size_t(48) << 20;
    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(lfd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0);
    listen(lfd, 4);
    socklen_t len = sizeof a;
    getsockname(lfd, reinterpret_cast<sockaddr *>(&a), &len);
    std::atomic<bool> closedByClient{false};
    std::thread server([&] {
        pollfd p{lfd, POLLIN, 0};
        if (poll(&p, 1, 10000) <= 0) return;
        int c = ::accept(lfd, nullptr, nullptr);
        char buf[4096];
        ::read(c, buf, sizeof buf);
        for (int i = 0; i < 200 && !closedByClient; ++i) poll(nullptr, 0, 50);  // reads no more, until the test is over
        ::close(c);
    });
    std::atomic<double> clock{0};
    StragglerWatch watch(RescueRule{}, [&] { return clock.load(); });
    auto p1 = watch.begin(FlightKind::Put, n, 0), p2 = watch.begin(FlightKind::Put, n, 0);
    auto mine = watch.begin(FlightKind::Put, n, 0);
    for (int i = 1; i <= 8; ++i) {  // the others move 20 MB a second
        clock = double(i);
        p1->progress(uint64_t(i) * 20000000);
        p2->progress(uint64_t(i) * 20000000);
    }
    auto c = makeCurlClient();
    HttpRequest r;
    r.method = "PUT";
    r.url = "http://127.0.0.1:" + std::to_string(ntohs(a.sin_port)) + "/packs/x";
    r.body.assign(n, 'p');
    r.flight = mine.get();
    HttpResult res = c->perform(r);
    closedByClient = true;
    server.join();
    ::close(lfd);
    CHECK(res.error == HttpError::Rescued);
    CHECK(res.rescue.kind == FlightKind::Put);
    CHECK(res.rescue.left >= (uint64_t(1) << 20));
}
namespace {

// A program started for one test, always ended and reaped (only this child is ever signalled).
class Child {
public:
    explicit Child(const std::vector<std::string> &argv) {
        pid_ = ::fork();
        if (pid_ == 0) {
            const int nul = ::open("/dev/null", O_RDWR);
            if (nul >= 0) { ::dup2(nul, 0); ::dup2(nul, 1); ::dup2(nul, 2); }
            std::vector<char *> a;
            for (const std::string &s : argv) a.push_back(const_cast<char *>(s.c_str()));
            a.push_back(nullptr);
            ::execvp(a[0], a.data());
            ::_exit(127);
        }
    }
    Child(const Child &) = delete;
    Child &operator=(const Child &) = delete;
    ~Child() {
        if (pid_ <= 0) return;
        if (!done_) {
            ::kill(pid_, SIGTERM);
            for (int i = 0; i < 100 && !reap(WNOHANG); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (!done_) { ::kill(pid_, SIGKILL); reap(0); }
        }
    }
    bool started() const { return pid_ > 0; }
    bool running() { return pid_ > 0 && !reap(WNOHANG); }
    int waitExit() { reap(0); return status_; }

private:
    bool reap(int flags) {
        if (done_) return true;
        int st = 0;
        const pid_t r = ::waitpid(pid_, &st, flags);
        if (r != pid_) return false;
        done_ = true;
        status_ = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
        return true;
    }
    pid_t pid_ = -1;
    bool done_ = false;
    int status_ = -1;
};

int freeLoopbackPort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a);
    socklen_t n = sizeof a;
    getsockname(fd, reinterpret_cast<sockaddr *>(&a), &n);
    const int port = ntohs(a.sin_port);
    ::close(fd);
    return port;
}

bool somethingListensOn(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(uint16_t(port));
    const bool yes = ::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0;
    ::close(fd);
    return yes;
}

// `openssl version` says 3.5 or later (the first with the hybrid group), or "".
std::string opensslProgramVersion() {
    FILE *p = ::popen("openssl version 2>/dev/null", "r");
    if (!p) return std::string();
    char buf[256] = {0};
    const bool got = fgets(buf, sizeof buf, p) != nullptr;
    ::pclose(p);
    return got ? std::string(buf) : std::string();
}

bool atLeast35(const std::string &v) {   // "3.5.9", or a line "OpenSSL 3.5.9 29 Sep ..."
    int ma = 0, mi = 0;
    const size_t at = v.find_first_of("0123456789");
    if (at == std::string::npos || sscanf(v.c_str() + at, "%d.%d", &ma, &mi) != 2) return false;
    return ma > 3 || (ma == 3 && mi >= 5);
}

// What one real handshake agreed with `openssl s_server` on this computer (verification on, against its own throwaway certificate).
struct Handshake { bool ran = false; HttpResult result; std::optional<ConnectionInfo> info; };

Handshake handshakeWith(const std::vector<std::string> &serverArgs, const std::filesystem::path &dir) {
    Handshake h;
    const std::string cert = (dir / "cert.pem").string(), key = (dir / "key.pem").string();
    if (!std::filesystem::exists(cert)) {
        Child gen({"openssl", "req", "-x509", "-newkey", "ed25519", "-nodes", "-days", "1", "-subj", "/CN=127.0.0.1", "-addext", "subjectAltName=IP:127.0.0.1",
                   "-keyout", key, "-out", cert});
        if (gen.waitExit() != 0) return h;
    }
    const int port = freeLoopbackPort();
    std::vector<std::string> argv{"openssl", "s_server", "-accept", "127.0.0.1:" + std::to_string(port), "-www", "-cert", cert, "-key", key};
    argv.insert(argv.end(), serverArgs.begin(), serverArgs.end());
    Child server(argv);
    for (int i = 0; i < 250 && server.running() && !somethingListensOn(port); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (!server.running()) return h;
    overrideCaFile(&cert);
    auto record = std::make_shared<ConnectionRecord>();
    auto c = makeCurlClient(nullptr, record);
    h.result = c->perform(get("https://127.0.0.1:" + std::to_string(port) + "/"));
    overrideCaFile(nullptr);
    h.info = record->last();
    h.ran = true;
    return h;
}

// Real TLS, started as a program of its own: the one place the agreed version, group, and cipher are read from a real connection.
void realHandshake(const char *test, const std::vector<std::string> &serverArgs, const char *version, const char *group, bool protectedAgainstQuantum) {
    if (!atLeast35(opensslProgramVersion())) { jdtest::skip(test, "the openssl program is missing or older than 3.5"); return; }
    if (!atLeast35(linkedOpenSslVersion())) { jdtest::skip(test, "this program is not linked to OpenSSL 3.5 or later"); return; }
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("jd-tls-" + std::to_string(::getpid()) + "-" + test);
    std::filesystem::create_directories(dir);
    const Handshake h = handshakeWith(serverArgs, dir);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    CHECK(h.ran);
    if (!h.ran) return;
    CHECK(h.result.error == HttpError::None);
    CHECK(h.result.response.status == 200);
    CHECK(h.info.has_value());
    if (!h.info) return;
    CHECK(h.info->secure);
    CHECK_EQ(h.info->tlsVersion, std::string(version));
    if (*group) {   // (a library spells a group its own way: "x25519" and "X25519" are one)
        std::string got = h.info->group, want = group;
        for (char &ch : got) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        for (char &ch : want) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        CHECK_EQ(got, want);
    }
    CHECK(!h.info->cipher.empty());
    CHECK_EQ(summarize(*h.info).quantumProtected, protectedAgainstQuantum);
}

}  // namespace

SLOW_TEST(http_client_reads_a_real_tls_1_3_handshake_with_the_hybrid_group) {
    realHandshake("hybrid", {"-tls1_3", "-groups", "X25519MLKEM768"}, "TLSv1.3", "X25519MLKEM768", true);
}

SLOW_TEST(http_client_reads_a_real_tls_1_3_handshake_with_a_classic_group) {
    realHandshake("classic", {"-tls1_3", "-groups", "X25519"}, "TLSv1.3", "X25519", false);
}

SLOW_TEST(http_client_reads_a_real_tls_1_2_handshake_and_claims_nothing_more) {
    realHandshake("tls12", {"-tls1_2"}, "TLSv1.2", "", false);   // (the group a 1.2 connection names varies with the library)
}

// What the system decides: a server whose certificate is signed by no root in the system's trust store (a throwaway self-signed one, made here and
// added to no keychain or store) is refused unless the test seam names it, and a name it does not carry is refused even then.
struct TlsTry { bool ran = false; HttpResult result; };

TlsTry tlsGetWith(const char *test, const std::string &san, bool seamTrustsIt) {
    TlsTry t;
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("jd-trust-" + std::to_string(::getpid()) + "-" + test);
    std::filesystem::create_directories(dir);
    const std::string cert = (dir / "cert.pem").string(), key = (dir / "key.pem").string(), cnf = (dir / "req.cnf").string();
    {
        std::ofstream f(cnf);
        f << "[req]\ndistinguished_name=dn\nprompt=no\nx509_extensions=ext\n[dn]\nCN=jd-test\n[ext]\nsubjectAltName=" << san << "\n";
    }
    Child gen({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-config", cnf, "-keyout", key, "-out", cert});
    if (gen.waitExit() == 0) {
        const int port = freeLoopbackPort();
        // (a LibreSSL s_server, the Mac's own, takes only a port and listens on every address; the loopback address is asked for first)
        std::unique_ptr<Child> server;
        for (const std::string &accept : {"127.0.0.1:" + std::to_string(port), std::to_string(port)}) {
            server = std::make_unique<Child>(std::vector<std::string>{"openssl", "s_server", "-accept", accept, "-www", "-cert", cert, "-key", key});
            for (int i = 0; i < 250 && server->running() && !somethingListensOn(port); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (server->running()) break;
        }
        if (server && server->running()) {
            if (seamTrustsIt) overrideCaFile(&cert);
            auto c = makeCurlClient(nullptr, std::make_shared<ConnectionRecord>());
            t.result = c->perform(get("https://127.0.0.1:" + std::to_string(port) + "/"));
            overrideCaFile(nullptr);
            t.ran = true;
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    return t;
}

TEST(http_client_refuses_a_certificate_the_system_does_not_trust) {
    const TlsTry t = tlsGetWith("untrusted", "IP:127.0.0.1", false);
    if (!t.ran) { jdtest::skip("http_client_refuses_a_certificate_the_system_does_not_trust", "the openssl program cannot make or serve a certificate"); return; }
    CHECK(t.result.error == HttpError::TlsFailed);
    CHECK(t.result.response.body.empty());
}

TEST(http_client_accepts_that_certificate_when_the_test_seam_names_it) {
    const TlsTry t = tlsGetWith("seam", "IP:127.0.0.1", true);
    if (!t.ran) { jdtest::skip("http_client_accepts_that_certificate_when_the_test_seam_names_it", "the openssl program cannot make or serve a certificate"); return; }
    // (the certificate passed: what the Mac's own s_server then sends can end without a close notice, which is a read error and no TlsFailed)
    CHECK(t.result.error != HttpError::TlsFailed);
    if (t.result.error == HttpError::None) CHECK(t.result.response.status == 200);
}

TEST(http_client_refuses_a_certificate_for_another_host_name_even_when_trusted) {
    const TlsTry t = tlsGetWith("wronghost", "IP:127.0.0.2,DNS:other.invalid", true);
    if (!t.ran) { jdtest::skip("http_client_refuses_a_certificate_for_another_host_name_even_when_trusted", "the openssl program cannot make or serve a certificate"); return; }
    CHECK(t.result.error == HttpError::TlsFailed);
    CHECK(t.result.response.body.empty());
}

// One plain anonymous request to a public site, through the system's trust store (needs the network: only when JD_TEST_PUBLIC_TLS names the address).
TEST(http_client_trusts_a_public_site_through_the_system_store) {
    const char *url = std::getenv("JD_TEST_PUBLIC_TLS");
    if (!url || !*url) { jdtest::skip("http_client_trusts_a_public_site_through_the_system_store", "JD_TEST_PUBLIC_TLS is not set (needs the network)"); return; }
    auto c = makeCurlClient(nullptr, std::make_shared<ConnectionRecord>());
    const HttpResult r = c->perform(get(url));
    CHECK(r.error == HttpError::None);
    CHECK(r.response.status >= 200 && r.response.status < 400);
}
#endif
