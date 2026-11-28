// A bucket on any S3-compatible service, behind the ObjectStore interface.
//
// The server is treated as hostile input: a wrong endpoint, a captive portal
// or a broken proxy must end in a short error, never in unbounded memory, a
// redirect to somewhere else, or a key the caller did not ask for. Every
// response body is capped by what was asked for; list replies are read by a
// small strict parser with bounds; a list entry outside the requested prefix
// is refused. Errors are mapped as: 404 NotFound; 401 and 403 AccessRefused;
// 412 and 409 on putIfAbsent Exists; 5xx, timeouts, and lost connections are
// retried with capped, jittered back-off and then Unavailable.
//
// What is not here yet: multipart upload, resuming, a request budget, speed
// limits (see docs/services.md).
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include "http.h"
#include "store.h"

namespace jd {

// Text that wipes itself when it goes away and is never copied. Used for the
// access key and its secret; nothing in this file prints either.
class SecretText {
public:
    SecretText() = default;
    explicit SecretText(std::string s) : s_(std::move(s)) {}
    SecretText(const SecretText &) = delete;
    SecretText &operator=(const SecretText &) = delete;
    SecretText(SecretText &&o) noexcept : s_(o.s_) { o.wipe(); }
    SecretText &operator=(SecretText &&o) noexcept {
        if (this != &o) { wipe(); s_ = o.s_; o.wipe(); }
        return *this;
    }
    ~SecretText() { wipe(); }
    const std::string &view() const { return s_; }
    bool empty() const { return s_.empty(); }
    void wipe();

private:
    std::string s_;
};

struct S3Settings {
    std::string endpoint;         // https://s3.eu-central-1.amazonaws.com, http://127.0.0.1:9000, ...
    std::string region;           // signed into every request ("us-east-1" for most local servers)
    std::string bucket;
    std::string keyPrefix;        // "its own area of a bucket": every key lives under it ("" for none)
    bool pathStyle = true;        // https://host/bucket/key; false: https://bucket.host/key
    bool allowInsecure = false;   // plain http to a host other than this computer
    SecretText accessKeyId;
    SecretText secretKey;
};

struct S3Options {
    std::function<void(int ms)> sleep;     // default: really sleeps; tests make it instant
    std::function<int64_t()> now;          // seconds since 1970; default: the system clock
    int maxAttempts = 5;                   // tries for one request (the first and the retries)
    int baseDelayMs = 200;                 // first back-off; doubles each time up to maxDelayMs
    int maxDelayMs = 8000;
    uint64_t maxGetBytes = uint64_t(512) << 20;  // the largest object get() will take
    uint64_t maxListBytes = uint64_t(4) << 20;   // the largest list reply (XML) read
    size_t keysPerPage = 1000;
    // False for a service that ignores "If-None-Match: *" (probeConditionalPut
    // found out): putIfAbsent then looks first and writes after, which two
    // writers can still race through.
    bool trustConditionalPut = true;
    int connectTimeoutSec = 15;
    int stallTimeoutSec = 30;
};

class S3Store : public ObjectStore {
public:
    // BadArgument for settings that cannot work (a bad endpoint, plain http to
    // another computer without allowInsecure, a bucket name with odd characters).
    static Result<std::unique_ptr<S3Store>> open(S3Settings settings, std::unique_ptr<HttpClient> http,
                                                 S3Options options = {});
    ~S3Store() override;

    Status put(const std::string &key, const Bytes &data) override;
    Status putIfAbsent(const std::string &key, const Bytes &data) override;
    Result<Bytes> get(const std::string &key) override;
    Result<Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) override;
    Result<Tail> getTail(const std::string &key, uint64_t length) override;
    Result<bool> exists(const std::string &key) override;
    Result<std::vector<std::string>> list(const std::string &prefix, const std::string &startAfter,
                                          size_t limit) override;
    // One request (per 1,000 folders) with the delimiter "/": the folders
    // under `prefix`, however many keys they hold.
    Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) override;
    Status remove(const std::string &key) override;

    // Asks the service whether it really honors "If-None-Match: *": writes a
    // probe object twice and sees whether the second write is refused. True:
    // honored. False: the second write replaced the first (a service that
    // ignores the header). The probe is removed. An error means the answer is unknown.
    Result<bool> probeConditionalPut();

    // Requests sent so far, retries included (for tests and the budget later).
    uint64_t requestsSent() const;

private:
    Result<std::vector<std::string>> listWith(const std::string &prefix, const std::string &startAfter, size_t limit,
                                              bool folders);
    struct Impl;
    explicit S3Store(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> d_;
};

}  // namespace jd
