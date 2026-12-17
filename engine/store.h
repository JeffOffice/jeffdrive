// What a bucket offers, and nothing more. Everything above this interface
// (packs, journals) works against any implementation: the folder-backed one
// used in tests, and later the S3 one. Errors are returned, never thrown
// past this interface.
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace jd {

using Bytes = std::vector<uint8_t>;

struct Status {
    // Corrupt: bytes read back do not match what they must be (damaged or
    // crafted data). BadArgument: the caller asked for something impossible.
    // DriveMismatch: this computer's pin says the drive is not the kind (or the one) it is handed now.
    // LocalIo: this computer's own disk refused one file (a folder it may not write, a full disk); the store is fine.
    // Exists: putIfAbsent found an object under the key and left it alone.
    // AccessRefused: the service understood the request and said no (wrong keys, no permission).
    // Unavailable: the service or the network did not answer usefully after the allowed retries.
    // Paused: the caller asked to stop and the work was left undone (not a failure of anything).
    enum Code { Ok, NotFound, InvalidKey, IoError, Corrupt, BadArgument, LocalIo, DriveMismatch, Exists, AccessRefused, Unavailable, Paused };
    // Why, when the service said so in words the program can tell apart (the code above stays what it was, so nothing that
    // reads it changes): the bucket is not there, the account's storage is full, or the drive was set up by a newer JeffDrive.
    enum class Why { None, BucketGone, StorageFull, DriveTooNew };
    Code code = Ok;
    std::string message;
    Why why = Why::None;
    bool ok() const { return code == Ok; }
    static Status good() { return {}; }
    static Status error(Code c, std::string m) { return {c, std::move(m)}; }
};

template <class T>
struct Result {
    Status status;
    T value{};
    bool ok() const { return status.ok(); }
};

// The last bytes of an object, and the object's whole size, learned in one
// request (S3 answers a suffix range with the total size).
struct Tail {
    Bytes bytes;
    uint64_t objectSize = 0;
};

// One entry of a listing that also says when the object was last written, by the SERVICE's clock: S3's
// LastModified, a folder file's modification time, a memory store's own stamp. Seconds since 1970 (UTC), the
// fraction cut off. kNoTime when the store did not say (a missing or unreadable stamp is never made up).
constexpr int64_t kNoTime = -1;
struct ListedObject {
    std::string key;
    int64_t modified = kNoTime;
};

class ObjectStore {
public:
    virtual ~ObjectStore() = default;
    // Stores the object whole, replacing any object under the key: a reader
    // sees the old bytes or the new bytes, never a mixture.
    virtual Status put(const std::string &key, const Bytes &data) = 0;
    // Stores the object only if nothing is under the key: the check and the
    // store are one step of the service (S3's "If-None-Match: *"), so two
    // writers cannot both succeed. Status::Exists means an object was there
    // and was left as it was.
    virtual Status putIfAbsent(const std::string &key, const Bytes &data) = 0;
    virtual Result<Bytes> get(const std::string &key) = 0;
    // Up to `length` bytes from `offset`. A range that runs past the end is
    // cut at the end; an offset at or past the end gives zero bytes. Only a
    // missing object is an error.
    virtual Result<Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) = 0;
    // The last `length` bytes (fewer if the object is shorter) plus the size
    // of the whole object. Lets a reader find a pack's trailer with one request.
    virtual Result<Tail> getTail(const std::string &key, uint64_t length) = 0;
    virtual Result<bool> exists(const std::string &key) = 0;
    // Keys that begin with `prefix` and sort after `startAfter` (byte order),
    // in key order, at most `limit` of them. An empty startAfter means "from
    // the start". To page: pass the last key returned as the next startAfter.
    virtual Result<std::vector<std::string>> list(const std::string &prefix,
                                                  const std::string &startAfter,
                                                  size_t limit) = 0;
    // The same listing, each key with its LastModified. A store that does not know the times (a wrapper
    // that has not been taught to pass them on) answers through list() with kNoTime, so every existing
    // caller of list() is unchanged; whoever needs the times must treat kNoTime as "unknown", never as zero.
    virtual Result<std::vector<ListedObject>> listTimed(const std::string &prefix, const std::string &startAfter, size_t limit) {
        Result<std::vector<ListedObject>> r;
        auto l = list(prefix, startAfter, limit);
        r.status = l.status;
        for (std::string &k : l.value) r.value.push_back({std::move(k), kNoTime});
        return r;
    }
    // Copies the object under `from` to `to` (replacing what is there) inside this store: on S3 one request the
    // service answers itself (CopyObject), so no bytes pass through this computer. NotFound when `from` is not
    // there. The default reads and writes, for a store that has no copy of its own.
    virtual Status copy(const std::string &from, const std::string &to) {
        auto got = get(from);
        if (!got.ok()) return got.status;
        return put(to, got.value);
    }
    // The folders directly under `prefix` (empty, or ending in "/"): every
    // distinct text up to and including the next "/" in the keys that begin
    // with `prefix`, each returned whole ("journal/ab12/"), in key order, at
    // most `limit` of them. Keys with no "/" after the prefix are not folders.
    // One request on a service that lists with a delimiter (S3's "/"), however
    // many keys the folders hold.
    virtual Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) = 0;
    // Removing a key that is not there is not an error (as in S3).
    virtual Status remove(const std::string &key) = 0;
    // The time by the SERVICE's own clock, in seconds since 1970 (S3: the Date header of its reply). Anything that must
    // agree across computers (the retention policy's time) uses this, never a computer's own clock. A store with no
    // service of its own (a folder, memory) answers with this computer's clock, or the one a test gave it. An error
    // means the time is not known now.
    virtual Result<int64_t> serviceTime() {
        Result<int64_t> r;
        r.value = int64_t(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        return r;
    }
    // True for a store that reaches a service over a network (S3): the pull may then add download
    // connections by what it measures. Folder and memory stores are not.
    virtual bool isNetwork() const { return false; }
    // True while the user has set a download speed limit on this store (asked again during a pull).
    virtual bool downloadLimited() const { return false; }
    // Requests abandoned because they crawled and asked again (straggler.h) since the store was opened; a store
    // with no network never has any.
    virtual uint64_t rescues() const { return 0; }
};

// The folders under `prefix` among `keys` (sorted, all beginning with the
// prefix or not): what a store without a delimiter list works out for itself.
inline std::vector<std::string> foldersIn(const std::string &prefix, const std::vector<std::string> &keys, size_t limit) {
    std::vector<std::string> out;
    for (const std::string &k : keys) {
        if (out.size() >= limit) break;
        if (k.compare(0, prefix.size(), prefix) != 0) continue;
        size_t slash = k.find('/', prefix.size());
        if (slash == std::string::npos) continue;
        std::string f = k.substr(0, slash + 1);
        if (out.empty() || out.back() != f) out.push_back(std::move(f));
    }
    return out;
}

}  // namespace jd
