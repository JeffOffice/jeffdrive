#include "pack.h"
#include <cstring>
#include "cutter.h"

namespace jd {
namespace {

// "JDPACK" then 0x1A (stops a text viewer) and a newline. Written and
// compared as bytes, so the machine's byte order never matters.
constexpr uint8_t kMagic[8] = {'J', 'D', 'P', 'A', 'C', 'K', 0x1A, '\n'};

void put32(Bytes &b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
void put64(Bytes &b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
uint32_t get32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 3; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}
uint64_t get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

Status corrupt(const char *what) { return Status::error(Status::Corrupt, std::string("damaged pack: ") + what); }

}  // namespace

void sealPack(Bytes &pack, const std::vector<PackEntry> &entries) {
    const uint64_t indexOffset = pack.size();
    pack.reserve(pack.size() + entries.size() * kPackEntrySize + kPackTrailerSize);
    for (const PackEntry &e : entries) {
        pack.insert(pack.end(), e.fp.begin(), e.fp.end());
        put64(pack, e.offset);
        put32(pack, e.length);
    }
    put64(pack, indexOffset);
    put32(pack, uint32_t(entries.size()));
    put32(pack, uint32_t(kPackEntrySize));
    put32(pack, kPackVersion);
    put32(pack, 0);  // reserved: zero in version 1
    pack.insert(pack.end(), kMagic, kMagic + sizeof kMagic);
}

std::string packKeyFor(const Bytes &pack) {
    return std::string(kPackPrefix) + toHex(fingerprint(pack.data(), pack.size()));
}

Status parseTrailer(const Bytes &trailer, uint64_t objectSize, PackTrailer &out) {
    if (objectSize < kPackTrailerSize || trailer.size() != kPackTrailerSize) return corrupt("too short");
    const uint8_t *t = trailer.data();
    if (std::memcmp(t + 24, kMagic, sizeof kMagic) != 0) return corrupt("not a pack");
    // A later version may add data and change the entry size; this reader
    // only knows version 1 and must not guess at others.
    if (get32(t + 16) != kPackVersion) return corrupt("unknown version");
    if (get32(t + 20) != 0) return corrupt("reserved field is not zero");
    if (get32(t + 12) != kPackEntrySize) return corrupt("unknown entry size");
    const uint64_t indexOffset = get64(t);
    const uint32_t count = get32(t + 8);
    const uint64_t beforeTrailer = objectSize - kPackTrailerSize;
    if (indexOffset > beforeTrailer) return corrupt("index starts outside the object");
    // Bound the count by what the object can hold before multiplying, so the
    // product cannot overflow and no buffer is sized from a lie.
    if (count > kPackMaxEntries || count > (beforeTrailer - indexOffset) / kPackEntrySize)
        return corrupt("entry count too large");
    if (uint64_t(count) * kPackEntrySize != beforeTrailer - indexOffset) return corrupt("index size does not match count");
    out.indexOffset = indexOffset;
    out.count = count;
    return Status::good();
}

Status parseIndex(const Bytes &index, const PackTrailer &trailer, std::vector<PackEntry> &out) {
    out.clear();
    if (index.size() != uint64_t(trailer.count) * kPackEntrySize) return corrupt("index size");
    out.reserve(trailer.count);  // count is already bounded by the checks above
    for (uint32_t i = 0; i < trailer.count; ++i) {
        const uint8_t *p = index.data() + size_t(i) * kPackEntrySize;
        PackEntry e;
        std::memcpy(e.fp.data(), p, 32);
        e.offset = get64(p + 32);
        e.length = get32(p + 40);
        if (e.length == 0 || e.length > kMaxPiece) return corrupt("piece length out of range");
        // Written so that offset + length is never computed: it could wrap.
        if (e.offset > trailer.indexOffset || e.length > trailer.indexOffset - e.offset)
            return corrupt("piece lies outside the data area");
        out.push_back(e);
    }
    return Status::good();
}

Result<std::vector<PackEntry>> readPackIndex(ObjectStore &store, const std::string &packKey) {
    Result<std::vector<PackEntry>> r;
    auto tail = store.getTail(packKey, kPackTrailerSize);
    if (!tail.ok()) { r.status = tail.status; return r; }
    PackTrailer tr;
    r.status = parseTrailer(tail.value.bytes, tail.value.objectSize, tr);
    if (!r.ok()) return r;
    auto idx = store.getRange(packKey, tr.indexOffset, uint64_t(tr.count) * kPackEntrySize);
    if (!idx.ok()) { r.status = idx.status; return r; }
    r.status = parseIndex(idx.value, tr, r.value);
    if (!r.ok()) r.value.clear();
    return r;
}

Result<Bytes> readPiece(ObjectStore &store, const PieceLocation &where, const Fingerprint &fp) {
    Result<Bytes> r;
    // No piece is longer than kMaxPiece, so a bigger number is a lie, and we
    // must not size a buffer from it.
    if (where.length == 0 || where.length > kMaxPiece) {
        r.status = corrupt("piece length out of range");
        return r;
    }
    auto got = store.getRange(where.packKey, where.offset, where.length);
    if (!got.ok()) { r.status = got.status; return r; }
    if (got.value.size() != where.length) {
        r.status = corrupt("piece is cut short");
        return r;
    }
    if (fingerprint(got.value.data(), got.value.size()) != fp) {
        r.status = corrupt("piece does not match its fingerprint");
        return r;
    }
    r.value = std::move(got.value);
    return r;
}

PackWriter::PackWriter(ObjectStore &store, PieceIndex &index, size_t target)
    : store_(store), index_(index), target_(target) {}

Result<Fingerprint> PackWriter::add(const uint8_t *data, size_t size) {
    Result<Fingerprint> r;
    if (size == 0 || size > kMaxPiece) {
        r.status = Status::error(Status::BadArgument, "a piece must be 1 byte to 4 MB");
        return r;
    }
    r.value = fingerprint(data, size);
    if (index_.contains(r.value) || pending_.count(r.value)) return r;
    if (data_.empty()) data_.reserve(target_ + kMaxPiece);
    PackEntry e;
    e.fp = r.value;
    e.offset = data_.size();
    e.length = uint32_t(size);
    data_.insert(data_.end(), data, data + size);
    entries_.push_back(e);
    pending_.insert(e.fp);
    if (data_.size() >= target_ || entries_.size() >= kPackMaxEntries) r.status = seal();
    return r;
}

Status PackWriter::flush() { return entries_.empty() ? Status::good() : seal(); }

Status PackWriter::seal() {
    const size_t dataSize = data_.size();
    sealPack(data_, entries_);
    const std::string key = packKeyFor(data_);
    Status st = store_.put(key, data_);
    if (!st.ok()) {
        data_.resize(dataSize);  // keep the pieces; a later flush retries
        return st;
    }
    for (const PackEntry &e : entries_) index_.add(e.fp, key, e.offset, e.length, true);
    ++packsPut_;
    data_.clear();
    entries_.clear();
    pending_.clear();
    return Status::good();
}

}  // namespace jd
