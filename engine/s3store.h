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
// Safe to call from several threads at once (a device's workers do). Uploads in parts, time-limited links,
// and a diagnosis of a bucket that does not work are below; what is not here yet is a request budget (see
// docs/services.md). engine/partupload.h drives the parts, with a resume record.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include <string>
#include "http.h"
#include "secret.h"
#include "store.h"
#include "straggler.h"

namespace jd {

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
    // writers can still race through. A service that refuses the header (B2
    // answers 501) is found out by the store itself, on the first write.
    bool trustConditionalPut = true;
    int connectTimeoutSec = 15;
    int stallTimeoutSec = 30;
    // A read or write of pack data that crawls while the others of its kind run at full speed is abandoned and asked
    // again on a new connection (straggler.h; never with a speed limit in force). Not a retry: it uses no attempt
    // and does not wait. The clock is the steady clock unless a test gives its own (seconds).
    bool rescueStragglers = true;
    RescueRule rescueRule;
    std::function<double()> rescueClock;
    uint64_t resumeOverlap = 16 * 1024;  // a read asked for again starts this far back and must match the bytes it already holds
    // An explicit proxy for every request ("http://host:port"); empty for none. The environment's own
    // proxy variables are never read. The user and password, if the proxy asks, are wiped when the last
    // owner (the store, or the caller's own copy) lets go; shared so that the options stay copyable.
    std::string proxyUrl;
    std::shared_ptr<const SecretText> proxyUser, proxyPassword;
};

// Uploads in parts (not part of the ObjectStore interface): a service takes a large object as numbered
// parts of 5 MiB or more (only the last may be smaller), at most 10,000 of them, then joins them.
constexpr uint64_t kMinPartSize = uint64_t(5) << 20;
constexpr uint64_t kMaxPartSize = uint64_t(5) << 30;
constexpr uint32_t kMaxParts = 10000;

struct UploadPart {
    uint32_t number = 0;   // 1 to 10,000
    uint64_t size = 0;
    std::string etag;      // the service's tag for the part, without quotes; at most 256 characters
};
struct UnfinishedUpload {
    std::string key;       // without the store's key prefix
    std::string uploadId;
};

// What a reply that is not a success says about the bucket or the account, from the HTTP status and the S3 error code (the
// text of Error/Code, letters and digits only; "" when there is none). One place decides: BucketGone for NoSuchBucket on a 404;
// StorageFull for 507 or one of the quota codes the services answer with (QuotaExceeded, StorageQuotaExceeded,
// StorageLimitExceeded, and Backblaze's storage_cap_exceeded), whatever the status; None for everything else.
Status::Why classifyFailure(int httpStatus, const std::string &s3Code);

// What went wrong with a bucket that could not be listed, told apart for the "Test This Bucket" sentences.
// How a service answers "If-None-Match: *" on a write.
enum class ConditionalPut { Honored, Ignored, Refused };

enum class Problem {
    None, CannotReach, TooSlow, Certificate, NotS3, BadAccessKey, BadSecret, NoBucket, NoListPermission,
    WrongRegion, ClockOff, SecureFailed, UseHttps, Other
};
struct Diagnosis {
    Problem problem = Problem::None;
    int httpStatus = 0;
    std::string code;           // the service's error code, letters and digits only
    std::string regionHint;     // the region the service names, if it names one (a-z, 0-9, "-")
    bool haveServiceTime = false;
    int64_t serviceMinusLocal = 0;  // seconds the service's clock is ahead of this computer's (from its Date header)
};

// What the bucket itself says about keeping old objects (read-only questions; nothing here changes a setting).
enum class Versioning { Off, Enabled, Suspended };
struct LifecycleInfo {
    bool hasRules = false;   // the bucket has a lifecycle configuration with at least one rule
    bool expires = false;    // an enabled rule deletes objects by age (expiration or non-current expiration)
};

// True when a failure was a timeout (the status text says so).
bool isTimeout(const Status &s);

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
    // The same list with each key's LastModified from the reply (whole seconds, UTC; kNoTime for a key whose time the
    // service left out or wrote in a form this store does not accept).
    Result<std::vector<ListedObject>> listTimed(const std::string &prefix, const std::string &startAfter, size_t limit) override;
    // CopyObject: the service copies `from` to `to` inside the bucket (x-amz-copy-source); no bytes pass through here.
    Status copy(const std::string &from, const std::string &to) override;
    // One request (per 1,000 folders) with the delimiter "/": the folders
    // under `prefix`, however many keys they hold.
    Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) override;
    Status remove(const std::string &key) override;
    bool isNetwork() const override { return true; }
    bool downloadLimited() const override;

    // True once a service has refused a request carrying "If-None-Match: *"
    // (HTTP 501, or 400 naming that header). It is remembered for the store's
    // lifetime: putIfAbsent then looks first and writes without the header.
    bool conditionalRefused() const;

    // Asks the service how it answers "If-None-Match: *": Honored (a second
    // write is refused), Ignored (the second write replaced the first), or
    // Refused (the request itself was refused; the store now remembers that).
    // The probe is removed. An error means the answer is unknown.
    Result<ConditionalPut> probeConditionalPut();

    // ---- uploads in parts. Each reply is checked as hostile input: part numbers in range, ETags capped.
    Result<std::string> startUpload(const std::string &key);
    // Sends `data` as part `number` and gives back the service's tag. `data` is handed to the network layer
    // and back, never copied, so a part is in memory once.
    Result<std::string> uploadPart(const std::string &key, const std::string &uploadId, uint32_t number, Bytes &data);
    // Joins the parts (in number order, each with the tag uploadPart gave).
    Status completeUpload(const std::string &key, const std::string &uploadId, const std::vector<UploadPart> &parts);
    Status abortUpload(const std::string &key, const std::string &uploadId);  // an upload the service no longer has counts as aborted
    // The parts the service holds for an upload (NotFound if it holds no such upload).
    Result<std::vector<UploadPart>> listParts(const std::string &key, const std::string &uploadId);
    // Uploads started and not finished whose key begins with `prefix`, at most `limit`.
    Result<std::vector<UnfinishedUpload>> listUnfinished(const std::string &prefix, size_t limit);

    // A link anyone can GET until it expires, 1 second to 7 days (BadArgument outside that). Holds the key
    // id and a signature, never the secret. The link is signed as of `signAtSeconds` (seconds since 1970) and works
    // from then for `expiresSeconds`; 0 means this store's own clock now.
    Result<std::string> presignGet(const std::string &key, int64_t expiresSeconds, int64_t signAtSeconds = 0);

    // GetBucketVersioning. Off: never turned on. An error (NotFound, AccessRefused, or the service not having the call)
    // means it could not be checked. Suspended keeps the versions made while it was on, so it is told apart.
    Result<Versioning> getVersioning();
    // GetBucketLifecycleConfiguration; "no lifecycle configuration" (404 NoSuchLifecycleConfiguration) is an answer, not
    // an error. Any other failure means it could not be checked.
    Result<LifecycleInfo> getLifecycle();

    // One list request, not retried, read for what it says about the setup (see Problem).
    Diagnosis diagnose();

    // The service's clock: its Date header on one request (a list of one key, not retried), so one request each time.
    // Unavailable when the service gave no usable Date.
    Result<int64_t> serviceTime() override;

    // Requests sent so far, retries included (for tests and the budget later).
    uint64_t requestsSent() const;
    // Requests abandoned for crawling and asked again (not counted as retries, though each is in requestsSent()).
    uint64_t rescues() const override;

private:
    Result<std::vector<ListedObject>> listWith(const std::string &prefix, const std::string &startAfter, size_t limit,
                                               bool folders);
    struct Impl;
    explicit S3Store(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> d_;
};

}  // namespace jd
