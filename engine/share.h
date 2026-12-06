// Share links: a whole, readable (not encrypted) copy of one file in the "shared/" area of the bucket, and a
// link that stops working after a chosen time. The key is `shared/<expiry>-<random>/<file name>`: the expiry is
// 10 decimal digits (the Unix second after which the link no longer works, by the service's clock), the random
// part is 32 lowercase hex characters. Nothing else is stored anywhere: listing `shared/` IS the list of shares,
// from any computer, and no link is ever stored (linkFor makes a fresh one). The file's place on the drive is
// never put in the bucket. Every key read back is hostile input and parsed strictly (see parseShareKey).
//
// Every call takes "now" (seconds since 1970): a test passes its own, the program passes serviceNow().
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "s3store.h"

namespace jd {

constexpr int64_t kMaxShareSeconds = 7 * 24 * 3600;  // the longest a link may last
constexpr int64_t kSweepGraceSeconds = 3600;          // a share is removed this long after it expired (covers clock error)
constexpr size_t kMaxShareNameBytes = 255;

struct Share {
    std::string key;     // shared/<expiry>-<random>/<name>
    std::string name;    // the file's own name
    int64_t expiry = 0;  // Unix second after which the link stops working
    std::string id;      // the 32 random hex characters
};

// True only for a key of exactly the layout above with a name shareNameOk accepts.
bool parseShareKey(const std::string &key, Share &out);
// The names a share may carry: 1 to 255 bytes of UTF-8, no "/", no NUL or other control byte, not "." or "..".
bool shareNameOk(const std::string &name);

// The service's clock: this computer's `localNow` plus the measured difference when the service answers (one
// list request), else `localNow` as it is.
int64_t serviceNow(S3Store &store, int64_t localNow);

struct ShareMade {
    std::string key, link;
    int64_t expiry = 0;
};
struct ShareHooks {
    std::function<bool()> stop;  // asked before each part of a large file: true stops (the call ends Paused, nothing is left)
};
// Uploads the file's bytes as they are on disk and returns the key and a link valid for `lifetimeSeconds` (1 to
// 604800). Up to one part's worth goes in one put; more is streamed from disk in parts, never read whole. If the
// file's size or modification time differs before and after, or it cannot be read, what was uploaded is removed
// (an unfinished upload aborted) and the status says so. Any failure leaves no object and no unfinished upload.
Result<ShareMade> createShare(S3Store &store, const std::string &path, int64_t lifetimeSeconds, int64_t now,
                              const ShareHooks &hooks = {});

struct ShareList {
    std::vector<Share> shares;  // in key order (soonest to expire first)
    size_t skipped = 0;         // keys under shared/ that do not match the layout exactly (left alone)
    bool truncated = false;     // more than `maxShares` were there
};
Result<ShareList> listShares(S3Store &store, size_t maxShares = 5000);

// A fresh link for the time that remains (BadArgument when none does, NotFound when the object is gone).
Result<std::string> shareLink(S3Store &store, const std::string &key, int64_t now);

// Removes one share. BadArgument for any key that does not parse as a share key (so never `journal/...`).
Status stopShare(S3Store &store, const std::string &key);

struct SweepCounts {
    size_t removed = 0;          // shares removed
    size_t abortedUploads = 0;   // unfinished uploads aborted
    bool more = false;           // the per-call limit was reached; call again
};
// Removes shares that expired more than an hour before `now`, and aborts unfinished uploads under shared/ whose key's
// expiry is that old. At most `maxWork` objects or uploads per call.
Result<SweepCounts> sweepShares(S3Store &store, int64_t now, size_t maxWork = 500);

}  // namespace jd
