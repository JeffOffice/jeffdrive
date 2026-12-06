#include "share.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include "crypto.h"
#include "partupload.h"
#include "platform.h"

namespace jd {

namespace {

const std::string kSharedPrefix = "shared/";
constexpr size_t kExpiryDigits = 10, kIdChars = 32;
constexpr size_t kPage = 1000;
Status fail(Status::Code c, const char *m) { return Status::error(c, m); }
constexpr int64_t kLastKeySecond = 9999999999LL;  // 10 digits
bool inRange(int64_t t) { return t >= 0 && t <= kLastClockSecond; }

Status clockProblem(const ShareClock &c) {
    if (!inRange(c.local) || !inRange(c.service())) return fail(Status::BadArgument, "the time is out of range");
    if (c.offset > kMaxClockDisagreeSeconds || c.offset < -kMaxClockDisagreeSeconds)
        return fail(Status::BadArgument, "this computer's clock and the storage service's clock disagree");
    return Status::good();
}


// UTF-8 that is well formed, and free of the code points a name must not carry.
bool nameCodePointsOk(const std::string &s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t n = 0;
        uint32_t cp = 0, least = 0;
        if (c < 0x80) { ++i; continue; }
        else if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1F; least = 0x80; }
        else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0F; least = 0x800; }
        else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07; least = 0x10000; }
        else return false;
        if (i + n >= s.size()) return false;
        for (size_t k = 1; k <= n; ++k) {
            const unsigned char d = static_cast<unsigned char>(s[i + k]);
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if (cp < least || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        if ((cp >= 0x80 && cp <= 0x9F) || cp == 0x200E || cp == 0x200F || (cp >= 0x202A && cp <= 0x202E) ||
            (cp >= 0x2066 && cp <= 0x2069))
            return false;
        i += n + 1;
    }
    return true;
}

std::string expiryText(int64_t expiry) {
    char b[32];
    std::snprintf(b, sizeof b, "%010lld", static_cast<long long>(expiry));
    return b;
}

std::string randomHex() {
    uint8_t r[kIdChars / 2];
    randomBytes(r, sizeof r);
    static const char *hex = "0123456789abcdef";
    std::string s;
    for (uint8_t x : r) { s += hex[x >> 4]; s += hex[x & 15]; }
    return s;
}

// Best effort: take away whatever a failed or doubtful upload may have left under `key`.
void cleanUp(S3Store &store, const std::string &key, const std::string &uploadId) noexcept {
    try {
        if (!uploadId.empty()) store.abortUpload(key, uploadId);
        auto open = store.listUnfinished(key, 20);
        if (open.ok())
            for (const UnfinishedUpload &u : open.value)
                if (u.key == key) store.abortUpload(u.key, u.uploadId);
        store.remove(key);
    } catch (...) {
    }
}

bool sameFile(const FileFacts &a, const FileFacts &b) {
    if (a.identityKnown() && !sameIdentity(a, b)) return false;
    return a.kind == b.kind && a.size == b.size && a.mtimeMs == b.mtimeMs && a.changeNs == b.changeNs;
}

}  // namespace

bool shareNameOk(const std::string &name) {
    if (name.empty() || name.size() > kMaxShareNameBytes || name == "." || name == "..") return false;
    for (unsigned char c : name)
        if (c < 0x20 || c == 0x7f || c == '/') return false;
    return nameCodePointsOk(name);
}

bool parseShareKey(const std::string &key, Share &out) {
    if (key.compare(0, kSharedPrefix.size(), kSharedPrefix) != 0) return false;
    const size_t digits = kSharedPrefix.size(), dash = digits + kExpiryDigits, idStart = dash + 1, slash = idStart + kIdChars;
    if (key.size() <= slash + 1 || key[dash] != '-' || key[slash] != '/') return false;
    int64_t expiry = 0;
    for (size_t i = digits; i < dash; ++i) {
        if (key[i] < '0' || key[i] > '9') return false;
        expiry = expiry * 10 + (key[i] - '0');
    }
    for (size_t i = idStart; i < slash; ++i)
        if (!((key[i] >= '0' && key[i] <= '9') || (key[i] >= 'a' && key[i] <= 'f'))) return false;
    const std::string name = key.substr(slash + 1);
    if (!shareNameOk(name)) return false;
    out.key = key;
    out.name = name;
    out.expiry = expiry;
    out.id = key.substr(idStart, kIdChars);
    return true;
}

ShareClock measureClock(S3Store &store, int64_t localNow) {
    ShareClock c;
    c.local = localNow;
    const Diagnosis d = store.diagnose();
    if (d.haveServiceTime) c.offset = d.serviceMinusLocal;
    return c;
}

namespace {

struct Upload {
    std::string key, uploadId;
};

Result<ShareMade> createInner(S3Store &store, const std::string &path, int64_t lifetimeSeconds, const ShareClock &clock,
                              const ShareHooks &hooks, Upload &up) {
    Result<ShareMade> out;
    if (lifetimeSeconds < 1 || lifetimeSeconds > kMaxShareSeconds) {
        out.status = fail(Status::BadArgument, "a share link can last from 1 second to 7 days");
        return out;
    }
    out.status = clockProblem(clock);
    if (!out.status.ok()) return out;
    const int64_t now = clock.service();
    if (now + lifetimeSeconds > kLastKeySecond) {
        out.status = fail(Status::BadArgument, "the time is out of range");
        return out;
    }
    const std::filesystem::path p = std::filesystem::u8path(path);
    const std::string name = p.filename().u8string();
    if (!shareNameOk(name)) {
        out.status = fail(Status::BadArgument, "this file's name cannot be shared");
        return out;
    }
    const FileFacts before = fileFacts(p);
    if (before.kind == FileFacts::Missing) { out.status = fail(Status::LocalIo, "the file was not found"); return out; }
    if (before.kind != FileFacts::File) {
        out.status = fail(before.kind == FileFacts::Unknown ? Status::LocalIo : Status::BadArgument,
                          before.kind == FileFacts::Unknown ? "the file cannot be read" : "only a regular file can be shared");
        return out;
    }
    const int64_t expiry = now + lifetimeSeconds;
    const std::string key = kSharedPrefix + expiryText(expiry) + "-" + randomHex() + "/" + name;
    const char *changed = "the file changed while it was being shared";
    const char *cannotOpen = "the file cannot be opened";

    if (hooks.stop && hooks.stop()) { out.status = fail(Status::Paused, "sharing was stopped"); return out; }
    up.key = key;  // from here on a failure may have left something behind
    if (before.size <= kMinPartSize) {
        Bytes data(static_cast<size_t>(before.size));
        {
            IFile in(p, std::ios::binary);
            if (!in.is_open()) { out.status = fail(Status::LocalIo, cannotOpen); return out; }
            if (!data.empty()) in.read(reinterpret_cast<char *>(data.data()), std::streamsize(data.size()));
            if (data.size() && (!in || size_t(in.gcount()) != data.size())) {
                out.status = fail(Status::LocalIo, changed);
                return out;
            }
            char extra;
            if (in.read(&extra, 1) && in.gcount() == 1) { out.status = fail(Status::LocalIo, changed); return out; }
        }
        const Status st = store.put(key, data);
        if (!st.ok()) { out.status = st; return out; }
    } else {
        PartSource src = fileSource(p.u8string());
        if (src.size == 0) { out.status = fail(Status::LocalIo, cannotOpen); return out; }
        if (src.size != before.size) { out.status = fail(Status::LocalIo, changed); return out; }
        ResumeRecord rec;
        UploadHooks h;
        h.stop = hooks.stop;
        // The record names the upload as soon as the service has given its id, so a throw can still abort it.
        h.progress = [&](const ResumeRecord &r) { up.uploadId = r.uploadId; };
        auto sent = uploadInParts(store, key, src, rec, h);
        up.uploadId = rec.uploadId;
        if (!sent.ok()) { out.status = sent.status; return out; }
        if (sent.value == UploadEnd::Stopped) { out.status = fail(Status::Paused, "sharing was stopped"); return out; }
    }
    if (!sameFile(before, fileFacts(p))) { out.status = fail(Status::LocalIo, changed); return out; }
    const int64_t localAfter = hooks.localNow ? hooks.localNow() : int64_t(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
    if (localAfter + clock.offset >= expiry) {
        out.status = fail(Status::Unavailable, "the link ran out while the file was being sent");
        return out;
    }
    auto link = store.presignGet(key, lifetimeSeconds, now);
    if (!link.ok()) { out.status = link.status; return out; }
    out.value.key = key;
    out.value.link = link.value;
    out.value.expiry = expiry;
    return out;
}

}  // namespace

Result<ShareMade> createShare(S3Store &store, const std::string &path, int64_t lifetimeSeconds, const ShareClock &clock,
                              const ShareHooks &hooks) {
    Upload up;
    Result<ShareMade> out;
    try {
        out = createInner(store, path, lifetimeSeconds, clock, hooks, up);
    } catch (const std::exception &) {
        out = Result<ShareMade>();
        out.status = fail(Status::IoError, "sharing failed unexpectedly");
    } catch (...) {
        out = Result<ShareMade>();
        out.status = fail(Status::IoError, "sharing failed unexpectedly");
    }
    if (!out.ok()) {
        if (!up.key.empty()) cleanUp(store, up.key, up.uploadId);
        out.value = ShareMade();
    }
    return out;
}

Result<ShareList> listShares(S3Store &store, size_t maxShares, size_t maxScanned) {
    Result<ShareList> out;
    std::string after;
    size_t scanned = 0;
    for (;;) {
        auto page = store.list(kSharedPrefix, after, kPage);
        if (!page.ok()) { out.status = page.status; out.value = {}; return out; }
        for (const std::string &k : page.value) {
            if (k <= after || k.compare(0, kSharedPrefix.size(), kSharedPrefix) != 0) continue;  // a store that does not honor the paging
            if (scanned >= maxScanned) { out.value.truncated = true; return out; }
            ++scanned;
            after = k;
            Share s;
            if (!parseShareKey(k, s)) { ++out.value.skipped; continue; }
            if (out.value.shares.size() >= maxShares) { out.value.truncated = true; return out; }
            out.value.shares.push_back(std::move(s));
        }
        if (page.value.size() < kPage || after.empty()) return out;
    }
}

Result<std::string> shareLink(S3Store &store, const std::string &key, const ShareClock &clock) {
    Result<std::string> out;
    Share s;
    if (!parseShareKey(key, s)) { out.status = fail(Status::BadArgument, "that is not a share"); return out; }
    out.status = clockProblem(clock);
    if (!out.status.ok()) return out;
    const int64_t now = clock.service();
    const int64_t left = s.expiry - now;
    if (left < 1) { out.status = fail(Status::BadArgument, "this share has expired"); return out; }
    auto here = store.exists(key);
    if (!here.ok()) { out.status = here.status; return out; }
    if (!here.value) { out.status = fail(Status::NotFound, "this share is gone"); return out; }
    return store.presignGet(key, std::min(left, kMaxShareSeconds), now);
}

Status stopShare(S3Store &store, const std::string &key) {
    Share s;
    if (!parseShareKey(key, s)) return fail(Status::BadArgument, "that is not a share");
    return store.remove(key);
}

Result<SweepCounts> sweepShares(S3Store &store, const ShareClock &clock, SweepCursor &cursor, size_t maxWork) {
    Result<SweepCounts> out;
    out.status = clockProblem(clock);
    if (!out.status.ok()) {
        if (out.status.message.find("disagree") == std::string::npos) return out;
        out.status = Status::good();
        out.value.clockRefused = true;
        cursor = SweepCursor();
        return out;
    }
    // Only a share that both clocks call expired by more than the grace goes.
    const int64_t cutoff = std::min(clock.local, clock.service()) - kSweepGraceSeconds;
    auto old = [&](const Share &s) { return s.expiry < cutoff; };
    const size_t scanCap = maxWork * 4 + kPage;
    size_t work = 0, scanned = 0;
    SweepCounts &c = out.value;

    if (cursor.phase == 0) {
        bool done = false;
        while (!done) {
            auto page = store.list(kSharedPrefix, cursor.after, kPage);
            if (!page.ok()) { out.status = page.status; return out; }
            for (const std::string &k : page.value) {
                if (k <= cursor.after || k.compare(0, kSharedPrefix.size(), kSharedPrefix) != 0) { done = true; break; }
                if (scanned >= scanCap) { c.more = true; return out; }
                Share s;
                const bool share = parseShareKey(k, s);
                if (share && !old(s)) { done = true; break; }  // keys sort by expiry: nothing after this one is due
                if (share && work >= maxWork) { c.more = true; return out; }
                ++scanned;
                cursor.after = k;
                if (!share) continue;
                ++work;
                if (store.remove(k).ok()) ++c.removed;
                else ++c.failed;
            }
            if (page.value.size() < kPage) done = true;
        }
        cursor.phase = 1;
        cursor.after.clear();
        cursor.uploadSkip = 0;
    }

    const size_t limit = cursor.uploadSkip + scanCap;
    auto open = store.listUnfinished(kSharedPrefix, limit);
    if (!open.ok()) { out.status = open.status; return out; }
    const bool full = open.value.size() >= limit;
    size_t i = cursor.uploadSkip;
    for (; i < open.value.size(); ++i) {
        const UnfinishedUpload &u = open.value[i];
        Share s;
        const bool share = parseShareKey(u.key, s);
        if (share && !old(s)) { cursor = SweepCursor(); return out; }
        if (!share) { ++cursor.uploadSkip; continue; }
        if (work >= maxWork) { c.more = true; return out; }
        ++work;
        if (store.abortUpload(u.key, u.uploadId).ok()) {
            ++c.abortedUploads;
            // gone from the next listing, so the places after it move up by one
            open.value.erase(open.value.begin() + std::ptrdiff_t(i));
            --i;
        } else {
            ++c.failed;
            ++cursor.uploadSkip;
        }
    }
    if (full) { c.more = true; return out; }  // more beyond what this call looked at
    cursor = SweepCursor();
    return out;
}

}  // namespace jd
