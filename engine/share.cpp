#include "share.h"
#include <algorithm>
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

bool validUtf8(const std::string &s) {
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
void cleanUp(S3Store &store, const std::string &key, const std::string &uploadId) {
    if (!uploadId.empty()) store.abortUpload(key, uploadId);
    auto open = store.listUnfinished(key, 20);
    if (open.ok())
        for (const UnfinishedUpload &u : open.value)
            if (u.key == key) store.abortUpload(u.key, u.uploadId);
    store.remove(key);
}

bool sameFile(const FileFacts &a, const FileFacts &b) {
    return a.kind == b.kind && a.size == b.size && a.mtimeMs == b.mtimeMs && a.changeNs == b.changeNs;
}

}  // namespace

bool shareNameOk(const std::string &name) {
    if (name.empty() || name.size() > kMaxShareNameBytes || name == "." || name == "..") return false;
    for (unsigned char c : name)
        if (c < 0x20 || c == 0x7f || c == '/') return false;
    return validUtf8(name);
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

int64_t serviceNow(S3Store &store, int64_t localNow) {
    const Diagnosis d = store.diagnose();
    return d.haveServiceTime ? localNow + d.serviceMinusLocal : localNow;
}

Result<ShareMade> createShare(S3Store &store, const std::string &path, int64_t lifetimeSeconds, int64_t now,
                              const ShareHooks &hooks) {
    Result<ShareMade> out;
    if (lifetimeSeconds < 1 || lifetimeSeconds > kMaxShareSeconds) {
        out.status = fail(Status::BadArgument, "a share link can last from 1 second to 7 days");
        return out;
    }
    if (now < 0 || now + lifetimeSeconds > 9999999999LL) {
        out.status = fail(Status::BadArgument, "the clock is out of range");
        return out;
    }
    const std::filesystem::path p = std::filesystem::u8path(path);
    const std::string name = p.filename().u8string();
    if (!shareNameOk(name)) {
        out.status = fail(Status::BadArgument, "this file's name cannot be shared");
        return out;
    }
    const FileFacts before = fileFacts(p);
    if (before.kind != FileFacts::File) {
        out.status = fail(Status::LocalIo, "the file cannot be read");
        return out;
    }
    const int64_t expiry = now + lifetimeSeconds;
    const std::string key = kSharedPrefix + expiryText(expiry) + "-" + randomHex() + "/" + name;
    const char *changed = "the file changed while it was being shared";

    if (before.size <= kMinPartSize) {
        Bytes data(static_cast<size_t>(before.size));
        {
            IFile in(p, std::ios::binary);
            if (!in.is_open()) { out.status = fail(Status::LocalIo, "the file cannot be read"); return out; }
            if (!data.empty()) in.read(reinterpret_cast<char *>(data.data()), std::streamsize(data.size()));
            if (data.size() && (!in || size_t(in.gcount()) != data.size())) {
                out.status = fail(Status::LocalIo, changed);
                return out;
            }
            char extra;
            if (in.read(&extra, 1) && in.gcount() == 1) { out.status = fail(Status::LocalIo, changed); return out; }
        }
        if (hooks.stop && hooks.stop()) { out.status = fail(Status::Paused, "sharing was stopped"); return out; }
        const Status st = store.put(key, data);
        if (!st.ok()) {
            cleanUp(store, key, "");
            out.status = st;
            return out;
        }
    } else {
        PartSource src = fileSource(p.u8string());
        if (src.size != before.size) { out.status = fail(Status::LocalIo, changed); return out; }
        ResumeRecord rec;
        UploadHooks h;
        h.stop = hooks.stop;
        auto up = uploadInParts(store, key, src, rec, h);
        if (!up.ok()) {
            cleanUp(store, key, rec.uploadId);
            out.status = up.status;
            return out;
        }
        if (up.value == UploadEnd::Stopped) {
            cleanUp(store, key, rec.uploadId);
            out.status = fail(Status::Paused, "sharing was stopped");
            return out;
        }
    }
    if (!sameFile(before, fileFacts(p))) {
        cleanUp(store, key, "");
        out.status = fail(Status::LocalIo, changed);
        return out;
    }
    auto link = store.presignGet(key, lifetimeSeconds);
    if (!link.ok()) {
        cleanUp(store, key, "");
        out.status = link.status;
        return out;
    }
    out.value.key = key;
    out.value.link = link.value;
    out.value.expiry = expiry;
    return out;
}

Result<ShareList> listShares(S3Store &store, size_t maxShares) {
    Result<ShareList> out;
    std::string after;
    for (;;) {
        auto page = store.list(kSharedPrefix, after, kPage);
        if (!page.ok()) { out.status = page.status; out.value = {}; return out; }
        for (const std::string &k : page.value) {
            if (k <= after || k.compare(0, kSharedPrefix.size(), kSharedPrefix) != 0) continue;  // a store that does not honor the paging
            after = k;
            Share s;
            if (!parseShareKey(k, s)) { ++out.value.skipped; continue; }
            if (out.value.shares.size() >= maxShares) { out.value.truncated = true; return out; }
            out.value.shares.push_back(std::move(s));
        }
        if (page.value.size() < kPage) return out;
        if (after.empty()) return out;
    }
}

Result<std::string> shareLink(S3Store &store, const std::string &key, int64_t now) {
    Result<std::string> out;
    Share s;
    if (!parseShareKey(key, s)) { out.status = fail(Status::BadArgument, "that is not a share"); return out; }
    const int64_t left = s.expiry - now;
    if (left < 1) { out.status = fail(Status::BadArgument, "this share has expired"); return out; }
    auto here = store.exists(key);
    if (!here.ok()) { out.status = here.status; return out; }
    if (!here.value) { out.status = fail(Status::NotFound, "this share is gone"); return out; }
    return store.presignGet(key, std::min(left, kMaxShareSeconds));
}

Status stopShare(S3Store &store, const std::string &key) {
    Share s;
    if (!parseShareKey(key, s)) return fail(Status::BadArgument, "that is not a share");
    return store.remove(key);
}

Result<SweepCounts> sweepShares(S3Store &store, int64_t now, size_t maxWork) {
    Result<SweepCounts> out;
    const int64_t cutoff = now - kSweepGraceSeconds;  // expired before this second: removable
    auto old = [&](const Share &s) { return s.expiry < cutoff; };
    size_t work = 0, scanned = 0;
    const size_t scanCap = maxWork * 4 + kPage;
    // Keys sort by expiry, so the walk ends at the first share that must stay.
    std::string after;
    bool done = false;
    while (!done) {
        auto page = store.list(kSharedPrefix, after, kPage);
        if (!page.ok()) { out.status = page.status; return out; }
        for (const std::string &k : page.value) {
            if (k <= after || k.compare(0, kSharedPrefix.size(), kSharedPrefix) != 0) { done = true; break; }
            after = k;
            Share s;
            if (!parseShareKey(k, s)) {
                if (++scanned > scanCap) { out.value.more = true; done = true; break; }
                continue;
            }
            if (!old(s)) { done = true; break; }
            if (work >= maxWork) { out.value.more = true; done = true; break; }
            const Status st = store.remove(k);
            if (!st.ok()) { out.status = st; return out; }
            ++out.value.removed;
            ++work;
        }
        if (page.value.size() < kPage) done = true;
    }
    if (work >= maxWork) { out.value.more = true; return out; }
    // Unfinished uploads whose share would be removable.
    auto open = store.listUnfinished(kSharedPrefix, maxWork + kPage);
    if (!open.ok()) { out.status = open.status; return out; }
    for (const UnfinishedUpload &u : open.value) {
        Share s;
        if (!parseShareKey(u.key, s) || !old(s)) continue;
        if (work >= maxWork) { out.value.more = true; break; }
        const Status st = store.abortUpload(u.key, u.uploadId);
        if (!st.ok()) { out.status = st; return out; }
        ++out.value.abortedUploads;
        ++work;
    }
    return out;
}

}  // namespace jd
