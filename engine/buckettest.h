// "Test This Bucket": checks, in under a minute, what a storage service can do, and tells the user in plain
// words what will not work. The report is data (an id, a state, a time, and a sentence per check); nothing in
// it, or in the lines made from it, holds a key, a secret, or a signed link.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "s3store.h"

namespace jd {

// Note: the service behaves differently, JeffDrive adapts, nothing is lost (an optional check only).
enum class CheckState { Passed, Failed, Skipped, TooSlow, Note };

struct CheckResult {
    std::string id;        // "connect", "store", "fetch", "part", "list", "delete" (required), "parts_upload", "link",
                           // "record_write" (required), "read_after_write", "list_after_write", "suffix_range", "conditional_put", "clock",
                           // "missing_key", "last_modified", "copy_object", "versioning", "lifecycle", "cleanup"
    CheckState state = CheckState::Skipped;
    bool required = false; // a required check that does not pass makes the bucket unusable
    int ms = 0;
    std::string sentence;  // for the user: what this means (what will not work, if it failed)
};

struct BucketReport {
    std::vector<CheckResult> checks;
    bool usable = false;       // every required check passed
    int totalMs = 0;
    std::string summary;       // one sentence for the whole result
    // What the rest of the program switches on or off:
    // JeffDrive's cleanup of old versions may run on this bucket: LastModified present and in step with the service's
    // clock, list-after-write held in every round, and CopyObject worked. Nothing consumes this yet.
    bool cleanupAvailable = false;
    bool keepsDeletedFiles = false;  // versioning is on (or paused with versions kept): deleting here frees no space
    bool deletesByAge = false;       // the bucket has a lifecycle rule that deletes files by age by itself
    bool canShareLinks = false, canUploadInParts = false, honorsConditionalPut = false;
    ConditionalPut conditionalPut = ConditionalPut::Honored;  // what was seen; meaningful when conditional_put ran
    std::string missingKeyAnswer;  // "404", "403", or "" when not found out
    bool clockKnown = false;
    int64_t clockOffsetSeconds = 0;  // the service's clock minus this computer's
    const CheckResult *find(const std::string &id) const;
};

struct BucketTestOptions {
    S3Settings settings;   // keyPrefix, if set, is the area the test works in
    S3Options s3;          // sleep, now, and the like; timeouts and tries are shortened by the test
    std::function<std::unique_ptr<HttpClient>()> makeHttp;  // default: the libcurl client; each call makes a new one
    std::function<int64_t()> steadyMs;                      // milliseconds on a clock that never goes back; default: the system's
    int totalSeconds = 60;
};

BucketReport testBucket(BucketTestOptions options);

// Only the list-after-write part of the test, on the drive's own store (keys under its own area): the same ten rounds, the same test names, and the
// same removal. Proven and NotProven are answers; Unknown is a request that failed (a network error: never an answer), so it is tried again later.
enum class ListProbe { Proven, NotProven, Unknown };
ListProbe probeListAfterWrite(ObjectStore &store, int64_t nowSeconds);

// The report as plain lines, one for the summary and one per check.
std::vector<std::string> reportLines(const BucketReport &report);

}  // namespace jd
