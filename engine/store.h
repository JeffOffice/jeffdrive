// What a bucket offers, and nothing more. Everything above this interface
// (packs, journals) works against any implementation: the folder-backed one
// used in tests, and later the S3 one. Errors are returned, never thrown
// past this interface.
#pragma once
#include <cstdint>
#include <string>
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
    enum Code { Ok, NotFound, InvalidKey, IoError, Corrupt, BadArgument, LocalIo, DriveMismatch, Exists, AccessRefused, Unavailable };
    Code code = Ok;
    std::string message;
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
    // Removing a key that is not there is not an error (as in S3).
    virtual Status remove(const std::string &key) = 0;
};

}  // namespace jd
