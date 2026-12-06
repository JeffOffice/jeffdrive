// Share links: a whole, readable (not encrypted) copy of one file in the "shared/" area of the bucket, and a
// link that stops working after a chosen time. The key is `shared/<expiry>-<random>/<file name>`: the expiry is
// 10 decimal digits (the Unix second after which the link no longer works, by the service's clock), the random
// part is 32 lowercase hex characters. Nothing else is stored anywhere: listing `shared/` IS the list of shares,
// from any computer, and no link is ever stored (shareLink makes a fresh one). The file's place on the drive is
// never put in the bucket. Every key read back is hostile input and parsed strictly (see parseShareKey).
//
// Every call takes a ShareClock: this computer's time and the measured difference to the service's. A test makes its
// own; the program makes one with measureClock().
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "s3store.h"

namespace jd {

constexpr int64_t kMaxShareSeconds = 7 * 24 * 3600;  // the longest a link may last
constexpr int64_t kSweepGraceSeconds = 3600;          // a share is removed this long after it expired (covers clock error)
constexpr int64_t kMaxClockDisagreeSeconds = 900;     // beyond this the service's clock is not believed
constexpr int64_t kLastClockSecond = 253402300799;    // 9999-12-31 23:59:59 UTC: no time is accepted beyond it
constexpr size_t kMaxShareNameBytes = 255;

struct ShareClock {
    int64_t local = 0;   // seconds since 1970 by this computer's clock
    int64_t offset = 0;  // seconds the service's clock is ahead of this computer's
    int64_t service() const { return local + offset; }
};
// This computer's `localNow` and the difference the service's Date header shows (one list request; 0 when the
// service does not say). The service's answer is only a measurement: the calls below refuse to rely on it when it
// differs from this computer's clock by more than 15 minutes.
ShareClock measureClock(S3Store &store, int64_t localNow);

struct Share {
    std::string key;     // shared/<expiry>-<random>/<name>
    std::string name;    // the file's own name
    int64_t expiry = 0;  // Unix second after which the link stops working
    std::string id;      // the 32 random hex characters
};

// True only for a key of exactly the layout above with a name shareNameOk accepts.
bool parseShareKey(const std::string &key, Share &out);
// The names a share may carry: 1 to 255 bytes of UTF-8, no "/", no NUL or other control byte (C1 included), none of the
// characters that change the direction of text (U+200E, U+200F, U+202A to U+202E, U+2066 to U+2069), not "." or "..".
bool shareNameOk(const std::string &name);

struct ShareMade {
    std::string key, link;
    int64_t expiry = 0;
};
struct ShareHooks {
    std::function<bool()> stop;           // asked before the upload and before each part: true stops (the call ends Paused)
    std::function<int64_t()> localNow;    // this computer's clock, read again after the upload (default: the system clock)
};
// Uploads the file's bytes as they are on disk and returns the key and a link signed at the service's time with the
// lifetime asked for (1 to 604800 seconds), so it ends exactly at the key's expiry. Up to 5 MiB goes in one put; more
// is streamed from disk in parts, never read whole. If the file's size, modification time, or identity differs before
// and after, or the link's time ran out during the upload, or anything fails (an exception included), what was
// uploaded is removed (an unfinished upload aborted). That cleanup is best effort: a copy that could not be removed
// stays listed, so it can be stopped, and the sweep takes it after its expiry.
Result<ShareMade> createShare(S3Store &store, const std::string &path, int64_t lifetimeSeconds, const ShareClock &clock,
                              const ShareHooks &hooks = {});

struct ShareList {
    std::vector<Share> shares;  // in key order (soonest to expire first)
    size_t skipped = 0;         // keys under shared/ that do not match the layout exactly (left alone)
    bool truncated = false;     // more than `maxShares` were there, or more than `maxScanned` keys had to be looked at
};
Result<ShareList> listShares(S3Store &store, size_t maxShares = 5000, size_t maxScanned = 20000);

// A fresh link, signed at the service's time, for the time that remains (BadArgument when none does or the clocks
// disagree, NotFound when the object is gone).
Result<std::string> shareLink(S3Store &store, const std::string &key, const ShareClock &clock);

// Removes one share. BadArgument for any key that does not parse as a share key (so never `journal/...`).
Status stopShare(S3Store &store, const std::string &key);

// Where a sweep that ran out of its limit goes on (kept by the caller, in memory only; start with a new one).
struct SweepCursor {
    int phase = 0;          // 0: the shares, 1: the unfinished uploads
    std::string after;      // phase 0: the last key looked at
    size_t uploadSkip = 0;  // phase 1: the uploads left in place that earlier calls looked at
};
struct SweepCounts {
    size_t removed = 0;          // shares removed
    size_t abortedUploads = 0;   // unfinished uploads aborted
    size_t failed = 0;           // removals or aborts the service refused (the sweep goes on; a later pass tries again)
    bool clockRefused = false;   // the two clocks disagree by more than 15 minutes: nothing was removed
    bool more = false;           // a limit was reached: call again with the same cursor
};
// Removes shares that expired more than an hour before the earlier of the two clocks, and aborts unfinished uploads
// under shared/ whose key's expiry is that old. At most `maxWork` removals or aborts and a bounded number of keys looked
// at per call; keys that do not parse are passed over, and the cursor carries the next call beyond them.
Result<SweepCounts> sweepShares(S3Store &store, const ShareClock &clock, SweepCursor &cursor, size_t maxWork = 500);
inline Result<SweepCounts> sweepShares(S3Store &store, const ShareClock &clock, size_t maxWork = 500) {
    SweepCursor c;
    return sweepShares(store, clock, c, maxWork);
}

}  // namespace jd
