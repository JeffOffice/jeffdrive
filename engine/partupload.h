// A large object sent in parts, from a source read one part at a time, with a small record the caller can
// save to carry on after a stop. The record is never trusted: before using it the service is asked which
// parts it holds, and only parts that match the record and the service are kept.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include "s3store.h"

namespace jd {

// Where the bytes come from: read(offset, length, out) fills `out` with exactly those bytes. A part is read
// when it is about to be sent and let go of after, so one part is in memory at a time.
struct PartSource {
    uint64_t size = 0;
    std::function<Status(uint64_t offset, size_t length, Bytes &out)> read;
};
PartSource fileSource(const std::string &path);  // size 0 and a read that fails if the file cannot be opened

// The part size for an object of this size: 5 MiB or more, a whole number of MiB, and big enough that the
// object fits in 10,000 parts. 0 when it is over 5 TiB (more than the service can take).
uint64_t choosePartSize(uint64_t totalSize);

struct ResumeRecord {
    std::string key, uploadId;
    uint64_t totalSize = 0, partSize = 0;
    std::vector<UploadPart> parts;  // the parts that finished: number, size, tag
};
std::string resumeToText(const ResumeRecord &r);
bool resumeFromText(const std::string &text, ResumeRecord &out);  // false for anything over the bounds or malformed

struct UploadHooks {
    std::function<void(const ResumeRecord &)> progress;  // after each finished part: the caller may save the record
    std::function<bool()> stop;                          // asked before each part: true stops there
};
enum class UploadEnd { Finished, Stopped };

struct UploadStats {
    uint32_t partsSent = 0;     // sent by this call
    uint32_t partsKept = 0;     // taken from the record because the service holds them
    uint32_t recordsDropped = 0;  // record parts the service did not confirm (sent again)
    bool restarted = false;     // the record was refused or the service lost the upload: started over
};

// Sends the object. `record` goes in empty to start, or as saved to resume (a record for another key or size, or
// with part numbers or sizes out of range, is refused and the upload starts over); it comes out holding what
// has finished. Finished: the object is complete. Stopped: nothing is aborted, the record is ready to save.
// An error leaves the upload open for a retry too; the caller aborts when it gives up.
Result<UploadEnd> uploadInParts(S3Store &store, const std::string &key, const PartSource &source, ResumeRecord &record,
                                const UploadHooks &hooks = {}, UploadStats *stats = nullptr, uint64_t partSize = 0);

}  // namespace jd
