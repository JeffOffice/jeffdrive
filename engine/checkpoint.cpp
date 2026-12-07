#include "checkpoint.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace jd {
namespace {

constexpr uint8_t kMagic[8] = {'J', 'D', 'C', 'K', 'P', 'T', 0x1A, '\n'};
constexpr uint32_t kVersion = 1;
constexpr uint64_t kMaxSequenceValue = 999999999999ULL;
constexpr size_t kDigits = 12;

void put32(Bytes &b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void put64(Bytes &b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i))); }

Status corrupt(const std::string &what) { return Status::error(Status::Corrupt, "damaged checkpoint: " + what); }

class Cursor {
public:
    explicit Cursor(const Bytes &b) : p_(b.data()), n_(b.size()) {}
    size_t left() const { return n_ - pos_; }
    size_t at() const { return pos_; }
    bool take(size_t k, const uint8_t *&out) {
        if (k > left()) return false;
        out = p_ + pos_;
        pos_ += k;
        return true;
    }
    bool u32(uint32_t &v) {
        const uint8_t *q;
        if (!take(4, q)) return false;
        v = 0;
        for (int i = 3; i >= 0; --i) v = (v << 8) | q[i];
        return true;
    }
    bool u64(uint64_t &v) {
        const uint8_t *q;
        if (!take(8, q)) return false;
        v = 0;
        for (int i = 7; i >= 0; --i) v = (v << 8) | q[i];
        return true;
    }

private:
    const uint8_t *p_;
    size_t n_, pos_ = 0;
};

}  // namespace

std::string checkpointKey(uint64_t total, const DeviceId &writer) {
    std::string n = std::to_string(total);
    return std::string(kCheckpointPrefix) + std::string(kDigits - std::min(kDigits, n.size()), '0') + n + "-" + toHex(writer);
}

bool parseCheckpointKey(const std::string &key, uint64_t &total, DeviceId &writer) {
    const size_t p = std::strlen(kCheckpointPrefix);
    if (key.size() != p + kDigits + 1 + 32 || key.compare(0, p, kCheckpointPrefix) != 0 || key[p + kDigits] != '-') return false;
    uint64_t t = 0;
    for (size_t i = 0; i < kDigits; ++i) {
        const char c = key[p + i];
        if (c < '0' || c > '9') return false;
        t = t * 10 + uint64_t(c - '0');
    }
    DeviceId d;
    if (t == 0 || !deviceFromHex(key.substr(p + kDigits + 1), d)) return false;
    total = t;
    writer = d;
    return true;
}

Bytes checkpointAssociated(const std::string &key) { return Bytes(key.begin(), key.end()); }

Result<Bytes> encodeCheckpoint(const std::vector<CheckpointSource> &sources, const std::string &key,
                               const DriveCrypto *crypto, bool *tooLarge, uint64_t limitBytes, uint64_t limitChanges) {
    Result<Bytes> r;
    if (tooLarge) *tooLarge = false;
    uint64_t total = 0, changes = 0;
    if (sources.empty() || sources.size() > kMaxCheckpointDevices) { r.status = Status::error(Status::BadArgument, "no computers to checkpoint"); return r; }
    Bytes o(kMagic, kMagic + 8);
    put32(o, kVersion);
    put32(o, uint32_t(sources.size()));
    for (const CheckpointSource &s : sources) {
        if (s.batches.empty() || s.batches.size() > kMaxSequenceValue) { r.status = Status::error(Status::BadArgument, "empty journal in a checkpoint"); return r; }
        o.insert(o.end(), s.device.begin(), s.device.end());
        put64(o, s.batches.size());
        total += s.batches.size();
    }
    const uint64_t limit = (limitBytes ? limitBytes : kMaxBatchObjectBytes) - kSealOverhead - 32;
    for (const CheckpointSource &s : sources) {
        for (size_t i = 0; i < s.batches.size(); ++i) {
            const Batch &b = *s.batches[i];
            if (b.device != s.device || b.sequence != i + 1) { r.status = Status::error(Status::BadArgument, "a journal with a gap in a checkpoint"); return r; }
            auto e = encodeBatch(b);
            if (!e.ok()) { r.status = e.status; return r; }
            changes += b.changes.size() + b.freed.size();
            if (changes > (limitChanges ? limitChanges : kMaxCheckpointChanges) || o.size() + 4 + e.value.size() + 8 > limit) {
                if (tooLarge) *tooLarge = true;
                r.status = Status::error(Status::BadArgument, "checkpoint is too large");
                return r;
            }
            put32(o, uint32_t(e.value.size()));
            o.insert(o.end(), e.value.begin(), e.value.end());
        }
    }
    {
        const Fingerprint digest = fingerprint(o.data(), o.size());  // of everything above: catches rot on a plain drive
        o.insert(o.end(), digest.begin(), digest.end());
    }
    put32(o, 0);  // the signature field: empty in this version (room for one in a later version)
    uint64_t keyTotal;
    DeviceId keyWriter;
    if (!parseCheckpointKey(key, keyTotal, keyWriter) || keyTotal != total) { r.status = Status::error(Status::BadArgument, "checkpoint name does not match its content"); return r; }
    if (crypto) o = seal(*crypto->key, Purpose::Journals, o, checkpointAssociated(key));
    r.value = std::move(o);
    return r;
}

Result<CheckpointContent> decodeCheckpoint(const Bytes &bytes, const std::string &key, const DriveCrypto *crypto, bool *unknownVersion,
                                           uint64_t limitBytes, uint64_t limitChanges) {
    Result<CheckpointContent> r;
    if (unknownVersion) *unknownVersion = false;
    uint64_t keyTotal;
    DeviceId keyWriter;
    if (!parseCheckpointKey(key, keyTotal, keyWriter)) { r.status = corrupt("not a checkpoint name"); return r; }
    if (bytes.size() > (limitBytes ? std::min<uint64_t>(limitBytes, kMaxBatchObjectBytes) : kMaxBatchObjectBytes)) { r.status = corrupt("object is larger than a checkpoint may be"); return r; }
    Bytes plainStore;
    const Bytes *plain = &bytes;
    if (crypto) {
        Opened o = open(*crypto->ring, Purpose::Journals, bytes, checkpointAssociated(key));
        if (!o.ok()) {
            r.status = corrupt(o.error == OpenError::NotSealed ? "not sealed, on an encrypted drive" : o.error == OpenError::UnknownKey ? "unknown key number" : "does not open");
            return r;
        }
        plainStore = std::move(o.data);
        plain = &plainStore;
    }
    Cursor in(*plain);
    const uint8_t *q;
    uint32_t version, devices;
    if (!in.take(8, q) || std::memcmp(q, kMagic, 8) != 0) { r.status = corrupt("wrong magic (sealed, on a plain drive, or not a checkpoint)"); return r; }
    if (!in.u32(version)) { r.status = corrupt("short"); return r; }
    if (version != kVersion) {
        if (unknownVersion) *unknownVersion = true;
        r.status = corrupt("unknown version");
        return r;
    }
    if (!in.u32(devices) || devices == 0 || devices > kMaxCheckpointDevices || uint64_t(devices) * 24 > in.left()) { r.status = corrupt("bad computer count"); return r; }
    uint64_t total = 0;
    r.value.positions.reserve(devices);
    for (uint32_t i = 0; i < devices; ++i) {
        DeviceId d;
        uint64_t pos;
        if (!in.take(16, q)) { r.status = corrupt("short"); return r; }
        std::memcpy(d.data(), q, 16);
        if (!in.u64(pos) || pos == 0 || pos > kMaxSequenceValue) { r.status = corrupt("bad position"); return r; }
        if (!r.value.positions.empty() && !(r.value.positions.back().first < d)) { r.status = corrupt("computers out of order"); return r; }
        total += pos;
        // every batch costs at least its 4-byte length: more batches than the bytes left can hold is refused before any work
        if (total > in.left() / 4 || total > keyTotal) { r.status = corrupt("positions exceed what the object holds"); return r; }
        r.value.positions.push_back({d, pos});
    }
    if (total != keyTotal) { r.status = corrupt("positions do not add up to the name"); return r; }
    r.value.batches.reserve(size_t(std::min<uint64_t>(total, 4096)));  // not for what the header claims: the batches grow it
    uint64_t changes = 0;
    for (const auto &p : r.value.positions) {
        for (uint64_t seq = 1; seq <= p.second; ++seq) {
            uint32_t len;
            if (!in.u32(len) || len > in.left() || !in.take(len, q)) { r.status = corrupt("a batch runs past the end"); return r; }
            auto b = decodeBatch(Bytes(q, q + len), journalKey(p.first, seq), nullptr);
            if (!b.ok()) { r.status = corrupt("a batch inside is damaged"); return r; }
            changes += b.value.changes.size() + b.value.freed.size();
            if (changes > (limitChanges ? limitChanges : kMaxCheckpointChanges)) { r.status = corrupt("more changes than a reader takes"); return r; }
            r.value.batches.push_back(std::move(b.value));
        }
    }
    {
        const size_t upTo = in.at();
        if (!in.take(32, q)) { r.status = corrupt("short"); return r; }
        const Fingerprint digest = fingerprint(plain->data(), upTo);
        if (std::memcmp(digest.data(), q, 32) != 0) { r.status = corrupt("digest does not match"); return r; }
    }
    uint32_t sig;
    if (!in.u32(sig) || sig > kMaxCheckpointSignature || !in.take(sig, q)) { r.status = corrupt("bad signature field"); return r; }
    if (in.left() != 0) { r.status = corrupt("bytes after the end"); return r; }
    return r;
}

}  // namespace jd
