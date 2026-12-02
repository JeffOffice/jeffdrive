#include "partupload.h"
#include "platform.h"
#include <algorithm>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>

namespace jd {

namespace {

constexpr uint64_t kMaxObject = uint64_t(5) << 40;  // 5 TiB: the most a service takes
constexpr size_t kMaxRecordText = size_t(4) << 20;

bool tokenOk(const std::string &s, size_t max) {
    if (s.empty() || s.size() > max) return false;
    for (unsigned char c : s) if (c <= 0x20 || c >= 0x7f) return false;
    return true;
}
bool tagOk(const std::string &s) { return tokenOk(s, 256) && s.find('"') == std::string::npos; }

uint64_t partCountFor(uint64_t total, uint64_t partSize) { return std::max<uint64_t>(1, (total + partSize - 1) / partSize); }

Status fail(Status::Code c, const char *m) { return Status::error(c, m); }

}  // namespace

PartSource fileSource(const std::string &path) {
    PartSource s;
    auto in = std::make_shared<IFile>(path, std::ios::binary);
    if (in->is_open()) {
        in->seekg(0, std::ios::end);
        const std::streamoff n = in->tellg();
        s.size = n > 0 ? uint64_t(n) : 0;
    }
    s.read = [in](uint64_t offset, size_t length, Bytes &out) {
        if (!in->is_open()) return fail(Status::LocalIo, "the file cannot be opened");
        out.assign(length, 0);
        in->clear();
        in->seekg(std::streamoff(offset));
        in->read(reinterpret_cast<char *>(out.data()), std::streamsize(length));
        if (!*in || size_t(in->gcount()) != length) return fail(Status::LocalIo, "the file cannot be read");
        return Status::good();
    };
    return s;
}

uint64_t choosePartSize(uint64_t totalSize) {
    if (totalSize > kMaxObject) return 0;
    const uint64_t mib = uint64_t(1) << 20;
    uint64_t size = (totalSize + kMaxParts - 1) / kMaxParts;
    size = (size + mib - 1) / mib * mib;
    size = std::max(size, kMinPartSize);
    return size > kMaxPartSize ? 0 : size;
}

std::string resumeToText(const ResumeRecord &r) {
    std::string t = "jdresume 1\nkey " + r.key + "\nupload " + r.uploadId + "\ntotal " + std::to_string(r.totalSize) +
                    "\npartsize " + std::to_string(r.partSize) + "\n";
    for (const UploadPart &p : r.parts)
        t += "part " + std::to_string(p.number) + " " + std::to_string(p.size) + " " + p.etag + "\n";
    return t;
}

bool resumeFromText(const std::string &text, ResumeRecord &out) {
    out = ResumeRecord();
    if (text.size() > kMaxRecordText) return false;
    std::istringstream in(text);
    std::string line;
    auto number = [](const std::string &s, uint64_t &v) {
        if (s.empty() || s.size() > 19) return false;
        v = 0;
        for (char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + uint64_t(c - '0'); }
        return true;
    };
    if (!std::getline(in, line) || line != "jdresume 1") return false;
    bool haveKey = false, haveId = false, haveTotal = false, haveSize = false;
    while (std::getline(in, line)) {
        if (line.compare(0, 4, "key ") == 0 && !haveKey) {
            out.key = line.substr(4);
            haveKey = !out.key.empty() && out.key.size() <= 1024;
            if (!haveKey) return false;
        } else if (line.compare(0, 7, "upload ") == 0 && !haveId) {
            out.uploadId = line.substr(7);
            haveId = tokenOk(out.uploadId, 1024);
            if (!haveId) return false;
        } else if (line.compare(0, 6, "total ") == 0 && !haveTotal) {
            haveTotal = number(line.substr(6), out.totalSize);
            if (!haveTotal) return false;
        } else if (line.compare(0, 9, "partsize ") == 0 && !haveSize) {
            haveSize = number(line.substr(9), out.partSize);
            if (!haveSize) return false;
        } else if (line.compare(0, 5, "part ") == 0) {
            const size_t a = line.find(' ', 5), b = a == std::string::npos ? a : line.find(' ', a + 1);
            uint64_t n, sz;
            if (b == std::string::npos || !number(line.substr(5, a - 5), n) || !number(line.substr(a + 1, b - a - 1), sz)) return false;
            UploadPart p;
            p.number = uint32_t(n);
            p.size = sz;
            p.etag = line.substr(b + 1);
            if (n < 1 || n > kMaxParts || sz > kMaxPartSize || !tagOk(p.etag)) return false;
            if (!out.parts.empty() && out.parts.back().number >= p.number) return false;
            if (out.parts.size() >= kMaxParts) return false;
            out.parts.push_back(p);
        } else return false;
    }
    return haveKey && haveId && haveTotal && haveSize;
}

Result<UploadEnd> uploadInParts(S3Store &store, const std::string &key, const PartSource &source, ResumeRecord &record,
                                const UploadHooks &hooks, UploadStats *stats, uint64_t partSizeAsked) {
    Result<UploadEnd> out;
    UploadStats local;
    UploadStats &st = stats ? *stats : local;
    st = UploadStats();
    if (!source.read || source.size == 0) { out.status = fail(Status::BadArgument, "there is nothing to send in parts"); return out; }
    uint64_t partSize = partSizeAsked ? partSizeAsked : choosePartSize(source.size);
    if (source.size > kMaxObject || partSize < kMinPartSize || partSize > kMaxPartSize || partCountFor(source.size, partSize) > kMaxParts) {
        out.status = fail(Status::BadArgument, "this file cannot be sent in parts of that size");
        return out;
    }

    // What of the record can be believed. It is only ever a hint: the service says what it holds.
    std::vector<UploadPart> kept;
    std::string uploadId;
    if (!record.uploadId.empty()) {
        bool sane = record.key == key && record.totalSize == source.size && record.partSize >= kMinPartSize &&
                    record.partSize <= kMaxPartSize && (partSizeAsked == 0 || partSizeAsked == record.partSize) &&
                    partCountFor(source.size, record.partSize) <= kMaxParts && tokenOk(record.uploadId, 1024);
        const uint64_t count = sane ? partCountFor(source.size, record.partSize) : 0;
        std::set<uint32_t> seen;
        for (const UploadPart &p : record.parts)
            if (!sane || p.number < 1 || p.number > count || !seen.insert(p.number).second) sane = false;
        if (sane) {
            auto held = store.listParts(key, record.uploadId);
            if (held.status.code == Status::NotFound) sane = false;
            else if (!held.ok()) { out.status = held.status; return out; }
            else {
                for (const UploadPart &p : record.parts) {
                    const uint64_t expected = p.number < count ? record.partSize : source.size - (count - 1) * record.partSize;
                    bool match = false;
                    for (const UploadPart &h : held.value)
                        if (h.number == p.number && h.size == p.size && h.etag == p.etag && p.size == expected) match = true;
                    if (match) { kept.push_back(p); ++st.partsKept; }
                    else ++st.recordsDropped;
                }
                std::sort(kept.begin(), kept.end(), [](const UploadPart &a, const UploadPart &b) { return a.number < b.number; });
                partSize = record.partSize;
                uploadId = record.uploadId;
            }
        }
        if (!sane) { st = UploadStats(); st.restarted = true; kept.clear(); }
    }
    if (uploadId.empty()) {
        auto id = store.startUpload(key);
        if (!id.ok()) { out.status = id.status; return out; }
        uploadId = id.value;
    }
    record.key = key;
    record.uploadId = uploadId;
    record.totalSize = source.size;
    record.partSize = partSize;
    record.parts = kept;

    const uint64_t count = partCountFor(source.size, partSize);
    std::set<uint32_t> done;
    for (const UploadPart &p : record.parts) done.insert(p.number);
    for (uint32_t n = 1; n <= count; ++n) {
        if (done.count(n)) continue;
        if (hooks.stop && hooks.stop()) { out.value = UploadEnd::Stopped; return out; }
        const uint64_t offset = uint64_t(n - 1) * partSize;
        const size_t length = size_t(std::min<uint64_t>(partSize, source.size - offset));
        Bytes data;
        Status rs = source.read(offset, length, data);
        if (!rs.ok()) { out.status = rs; return out; }
        if (data.size() != length) { out.status = fail(Status::IoError, "the source gave a part of the wrong size"); return out; }
        auto tag = store.uploadPart(key, uploadId, n, data);
        Bytes().swap(data);  // the part is let go before the next is read
        if (!tag.ok()) { out.status = tag.status; return out; }
        UploadPart p;
        p.number = n;
        p.size = length;
        p.etag = tag.value;
        record.parts.insert(std::upper_bound(record.parts.begin(), record.parts.end(), p,
                                             [](const UploadPart &a, const UploadPart &b) { return a.number < b.number; }), p);
        ++st.partsSent;
        if (hooks.progress) hooks.progress(record);
    }
    Status done2 = store.completeUpload(key, uploadId, record.parts);
    if (!done2.ok()) { out.status = done2; return out; }
    out.value = UploadEnd::Finished;
    return out;
}

}  // namespace jd
