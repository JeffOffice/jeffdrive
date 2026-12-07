#include "journal.h"
#include <algorithm>
#include <cstring>

namespace jd {
namespace {

constexpr uint8_t kMagic[8] = {'J', 'D', 'J', 'R', 'N', 'L', 0x1A, '\n'};
constexpr size_t kSequenceDigits = 12;
constexpr uint64_t kMaxSequence = 999999999999ULL;
// Bytes of a change that no valid change is shorter than (kind, a path length,
// and at least one path byte): bounds how many changes an object can hold.
constexpr size_t kSmallestChange = 6;
constexpr size_t kEncodedPiece = 36;
constexpr size_t kSmallestFree = 6;  // kind, length, one byte of path

Status corrupt(const std::string &what) { return Status::error(Status::Corrupt, "damaged journal batch: " + what); }
constexpr const char *kUnknownKeyText = "damaged journal batch: unknown key number";
Status bad(const std::string &what) { return Status::error(Status::BadArgument, what); }

void put32(Bytes &b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void put64(Bytes &b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i))); }
void putStr(Bytes &b, const std::string &s) {
    put32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void putVersion(Bytes &b, const VersionId &v) {
    if (v.none()) {
        b.insert(b.end(), 28, 0);
        return;
    }
    b.insert(b.end(), v.device.begin(), v.device.end());
    put64(b, v.sequence);
    put32(b, v.index);
}

// Reads from a byte range, checking every step against what is left.
class Cursor {
public:
    Cursor(const Bytes &b) : p_(b.data()), n_(b.size()) {}
    size_t left() const { return n_ - pos_; }
    bool take(size_t k, const uint8_t *&out) {
        if (k > left()) return false;
        out = p_ + pos_;
        pos_ += k;
        return true;
    }
    bool u8(uint8_t &v) {
        const uint8_t *q;
        if (!take(1, q)) return false;
        v = *q;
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
    bool str(std::string &s, size_t maxLen) {
        uint32_t len;
        const uint8_t *q;
        if (!u32(len) || len > maxLen || !take(len, q)) return false;
        s.assign(reinterpret_cast<const char *>(q), len);
        return true;
    }
    bool version(VersionId &v) {
        const uint8_t *q;
        uint32_t idx;
        uint64_t seq;
        if (!take(16, q)) return false;
        std::memcpy(v.device.data(), q, 16);
        if (!u64(seq) || !u32(idx)) return false;
        v.sequence = seq;
        v.index = idx;
        if (seq == 0) {
            // one way to say "none", so equal batches are equal bytes
            if (idx != 0 || v.device != DeviceId{}) return false;
        }
        return true;
    }

private:
    const uint8_t *p_;
    size_t n_;
    size_t pos_ = 0;
};

// Whole-string UTF-8 check: no overlong forms, no surrogates, nothing above
// U+10FFFF. Also says whether any character is a control character
// (U+0000 to U+001F, U+007F, U+0080 to U+009F).
bool utf8NoControls(const std::string &s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = uint8_t(s[i]);
        uint32_t cp;
        size_t len;
        if (c < 0x80) { cp = c; len = 1; }
        else if (c >= 0xC2 && c <= 0xDF) { cp = c & 0x1F; len = 2; }
        else if (c >= 0xE0 && c <= 0xEF) { cp = c & 0x0F; len = 3; }
        else if (c >= 0xF0 && c <= 0xF4) { cp = c & 0x07; len = 4; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            uint8_t d = uint8_t(s[i + k]);
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        if (cp < 0x20 || (cp >= 0x7F && cp <= 0x9F)) return false;
        i += len;
    }
    return true;
}

Status checkRecipe(const Recipe &r) {
    uint64_t sum = 0;
    for (const RecipePiece &p : r.pieces) {
        if (p.length == 0 || p.length > kMaxPiece) return corrupt("bad piece length");
        if (sum > UINT64_MAX - p.length) return corrupt("sizes overflow");
        sum += p.length;
    }
    if (sum != r.size) return corrupt("recipe size does not match its pieces");
    return Status::good();
}

// True if one id is in the list twice (a list is at most 4,096 long)
bool hasRepeat(std::vector<VersionId> ids) {
    std::sort(ids.begin(), ids.end());
    return std::adjacent_find(ids.begin(), ids.end()) != ids.end();
}

}  // namespace

std::string toHex(const DeviceId &d) {
    static const char *digits = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) { s += digits[b >> 4]; s += digits[b & 15]; }
    return s;
}

bool deviceFromHex(const std::string &hex, DeviceId &out) {
    if (hex.size() != 32) return false;
    for (size_t i = 0; i < 32; ++i) {
        char c = hex[i];
        int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (v < 0) return false;
        if (i % 2 == 0) out[i / 2] = uint8_t(v << 4); else out[i / 2] |= uint8_t(v);
    }
    return true;
}

DeviceId randomDeviceId() {
    DeviceId d;
    randomBytes(d.data(), d.size());
    return d;
}

namespace {

// A part that is a device name on Windows, with or without an extension.
bool reservedDeviceName(const std::string &part) {
    std::string stem = part.substr(0, part.find('.'));
    if (stem.size() == 4 || stem.size() == 3) {
        std::string up;
        for (char c : stem) up += (c >= 'a' && c <= 'z') ? char(c - 32) : c;
        if (up == "CON" || up == "PRN" || up == "AUX" || up == "NUL") return true;
        if (up.size() == 4 && (up.compare(0, 3, "COM") == 0 || up.compare(0, 3, "LPT") == 0) && up[3] >= '1' &&
            up[3] <= '9')
            return true;
    }
    return false;
}

}  // namespace

PathFault pathFault(const std::string &path) {
    if (path.empty()) return PathFault::Shape;
    if (path.size() > kMaxPathBytes) return PathFault::TooLong;
    if (!utf8NoControls(path)) return PathFault::Text;
    PathFault fault = PathFault::None;
    auto note = [&](PathFault f) {
        if (fault == PathFault::None || f == PathFault::Shape) fault = f;
    };
    size_t start = 0, parts = 0;
    for (size_t i = 0; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') continue;
        const std::string part = path.substr(start, i - start);
        start = i + 1;
        ++parts;
        if (part.empty() || part == "." || part == "..") return PathFault::Shape;
        if (part.size() > kMaxPartBytes) note(PathFault::TooLong);
        if (part.find_first_of("\\:*?\"<>|") != std::string::npos) note(PathFault::SystemName);
        if (part.back() == '.' || part.back() == ' ') note(PathFault::SystemName);
        if (reservedDeviceName(part)) note(PathFault::SystemName);
        if (part.compare(0, 4, ".jd-") == 0) note(PathFault::SystemName);
    }
    if (parts > kMaxPathParts) note(PathFault::TooLong);
    return fault;
}

bool validPath(const std::string &path) { return pathFault(path) == PathFault::None; }

bool validDeviceName(const std::string &name) {
    return !name.empty() && name.size() <= kMaxNameBytes && utf8NoControls(name);
}

std::string journalPrefix(const DeviceId &d) { return std::string(kJournalPrefix) + toHex(d) + "/"; }

std::string journalKey(const DeviceId &d, uint64_t sequence) {
    std::string digits = std::to_string(sequence);
    if (digits.size() < kSequenceDigits) digits.insert(0, kSequenceDigits - digits.size(), '0');
    return journalPrefix(d) + digits;
}

bool parseJournalKey(const std::string &key, DeviceId &d, uint64_t &sequence) {
    const size_t pre = std::strlen(kJournalPrefix);
    if (key.size() != pre + 32 + 1 + kSequenceDigits) return false;
    if (key.compare(0, pre, kJournalPrefix) != 0 || key[pre + 32] != '/') return false;
    if (!deviceFromHex(key.substr(pre, 32), d)) return false;
    uint64_t v = 0;
    for (size_t i = pre + 33; i < key.size(); ++i) {
        if (key[i] < '0' || key[i] > '9') return false;
        v = v * 10 + uint64_t(key[i] - '0');
    }
    if (v == 0) return false;
    sequence = v;
    return true;
}

Result<Bytes> encodeBatch(const Batch &b) {
    Result<Bytes> r;
    auto fail = [&](const std::string &m) { r.status = bad(m); return r; };
    if (b.version < kMinJournalVersion || b.version > kMaxJournalVersion) return fail("unknown journal version");
    if (b.version < 4 && !b.freed.empty()) return fail("only a version 4 batch has free records");
    if (b.freed.size() > kMaxFreesPerBatch) return fail("too many free records");
    if (!validDeviceName(b.deviceName)) return fail("bad device name");
    if (b.sequence == 0 || b.sequence > kMaxSequence || b.sequence > kMaxClock) return fail("bad sequence");
    if (b.lamport == 0 || b.lamport > kMaxClock) return fail("bad clock value");
    if (b.changes.size() > kMaxChangesPerBatch) return fail("too many changes");
    if (b.packs.size() > kMaxAnnouncedPacks) return fail("too many pack names");
    Bytes &o = r.value;
    o.insert(o.end(), kMagic, kMagic + 8);
    put32(o, b.version);
    o.insert(o.end(), b.device.begin(), b.device.end());
    put64(o, b.sequence);
    put64(o, b.lamport);
    put64(o, uint64_t(b.timeMs));
    putStr(o, b.deviceName);
    put32(o, uint32_t(b.changes.size()));
    size_t replacesInBatch = 0;
    for (const Change &c : b.changes) {
        if (!validPath(c.path)) return fail("bad path: " + c.path);
        if (c.kind != Change::Put && c.kind != Change::Delete && c.kind != Change::Folder) return fail("bad change kind");
        if (c.kind == Change::Folder && !c.base.none()) return fail("a folder has no base");
        if (c.kind == Change::Folder && (c.marks != 0 || !c.replaces.empty())) return fail("a folder has no list of replaced versions");
        if (b.version < 3 && (c.marks != 0 || !c.replaces.empty())) return fail("a version 2 batch has no list of replaced versions");
        if (c.replaces.size() > kMaxReplaces) return fail("too many replaced versions in one change");
        replacesInBatch += c.replaces.size();
        if (replacesInBatch > kMaxReplacesPerBatch) return fail("too many replaced versions in one batch");
        for (const VersionId &id : c.replaces)
            if (id.sequence == 0) return fail("a replaced version with no sequence");
        if (hasRepeat(c.replaces)) return fail("the same replaced version twice in one change");
        o.push_back(uint8_t(c.kind));
        putStr(o, c.path);
        if (c.kind != Change::Folder) {
            putVersion(o, c.base);
            if (b.version >= 3) {
                o.push_back(c.marks);
                o.push_back(uint8_t(c.replaces.size()));
                o.push_back(uint8_t(c.replaces.size() >> 8));
                for (const VersionId &id : c.replaces) putVersion(o, id);
            }
        }
        if (c.kind == Change::Put) {
            Status s = checkRecipe(c.recipe);
            if (!s.ok()) return fail(s.message);
            put64(o, c.recipe.size);
            put64(o, uint64_t(c.mtimeMs));
            o.push_back(c.executable ? 1 : 0);
            put32(o, uint32_t(c.recipe.pieces.size()));
            for (const RecipePiece &p : c.recipe.pieces) {
                o.insert(o.end(), p.fp.begin(), p.fp.end());
                put32(o, p.length);
            }
        }
        // Encoding refuses what a reader would refuse (with room for the seal).
        if (o.size() + kSealOverhead > kMaxBatchObjectBytes) return fail("batch is too large");
    }
    put32(o, uint32_t(b.packs.size()));
    for (const Fingerprint &name : b.packs) o.insert(o.end(), name.begin(), name.end());
    if (b.version >= 4) {
        put32(o, uint32_t(b.freed.size()));
        for (const FreeRecord &f : b.freed) {
            if (!validPath(f.path)) return fail("bad path: " + f.path);
            o.push_back(1);
            putStr(o, f.path);
            if (o.size() + kSealOverhead > kMaxBatchObjectBytes) return fail("batch is too large");
        }
    }
    if (o.size() + kSealOverhead > kMaxBatchObjectBytes) return fail("batch is too large");
    return r;
}

static Result<Batch> decodePlainBatch(const Bytes &bytes, const std::string &key);

bool isUnknownKeyBatch(const Status &st) { return st.code == Status::Corrupt && st.message == kUnknownKeyText; }

Result<Batch> decodeBatch(const Bytes &bytes, const std::string &key, const DriveCrypto *crypto) {
    if (!crypto) return decodePlainBatch(bytes, key);
    Opened o = open(*crypto->ring, Purpose::Journals, bytes, Bytes(key.begin(), key.end()));
    if (o.error == OpenError::UnknownKey) {
        Result<Batch> r;
        r.status = Status::error(Status::Corrupt, kUnknownKeyText);
        return r;
    }
    if (!o.ok()) {
        Result<Batch> r;
        r.status = corrupt(o.error == OpenError::NotSealed ? "not sealed, on an encrypted drive" : "does not open");
        return r;
    }
    return decodePlainBatch(o.data, key);
}

static Result<Batch> decodePlainBatch(const Bytes &bytes, const std::string &key) {
    Result<Batch> r;
    auto fail = [&](const std::string &m) { r.status = corrupt(m); r.value = Batch(); return r; };
    DeviceId keyDevice;
    uint64_t keySeq;
    if (!parseJournalKey(key, keyDevice, keySeq)) return fail("not a journal key");
    Cursor c(bytes);
    const uint8_t *q;
    if (!c.take(8, q) || std::memcmp(q, kMagic, 8) != 0) return fail("wrong magic");
    Batch &b = r.value;
    uint32_t count;
    if (!c.u32(b.version)) return fail("truncated header");
    if (b.version < kMinJournalVersion || b.version > kMaxJournalVersion) return fail("unknown version");
    uint64_t time;
    if (!c.take(16, q)) return fail("truncated header");
    std::memcpy(b.device.data(), q, 16);
    if (!c.u64(b.sequence) || !c.u64(b.lamport) || !c.u64(time)) return fail("truncated header");
    b.timeMs = int64_t(time);
    if (!c.str(b.deviceName, kMaxNameBytes)) return fail("bad device name length");
    if (!validDeviceName(b.deviceName)) return fail("bad device name");
    if (!c.u32(count)) return fail("truncated header");
    if (b.device != keyDevice || b.sequence != keySeq) return fail("header does not match its key");
    if (b.lamport == 0 || b.lamport > kMaxClock) return fail("bad clock value");
    if (b.sequence > kMaxClock) return fail("bad sequence");
    if (count > kMaxChangesPerBatch || count > c.left() / kSmallestChange) return fail("change count exceeds the object");
    size_t replacesInBatch = 0;
    for (uint32_t i = 0; i < count; ++i) {
        Change ch;
        uint8_t kind;
        if (!c.u8(kind) || kind < Change::Put || kind > Change::Folder) return fail("bad change kind");
        ch.kind = Change::Kind(kind);
        if (!c.str(ch.path, kMaxPathBytes)) return fail("bad path length");
        if (!validPath(ch.path)) return fail("bad path");
        if (ch.kind != Change::Folder && !c.version(ch.base)) return fail("bad base");
        if (ch.kind != Change::Folder && b.version >= 3) {
            uint8_t lo, hi;
            if (!c.u8(ch.marks) || !c.u8(lo) || !c.u8(hi)) return fail("truncated list of replaced versions");
            const size_t n = size_t(lo) | size_t(hi) << 8;
            if (n > kMaxReplaces) return fail("too many replaced versions in one change");
            if (n > c.left() / 28) return fail("list of replaced versions exceeds the object");
            replacesInBatch += n;
            if (replacesInBatch > kMaxReplacesPerBatch) return fail("too many replaced versions in one batch");
            ch.replaces.resize(n);
            for (VersionId &id : ch.replaces) {
                if (!c.version(id)) return fail("bad replaced version");
                if (id.sequence == 0) return fail("a replaced version with no sequence");
            }
            if (hasRepeat(ch.replaces)) return fail("the same replaced version twice in one change");
        }
        if (ch.kind == Change::Put) {
            uint8_t flags;
            uint32_t pieces;
            uint64_t mtime;
            if (!c.u64(ch.recipe.size) || !c.u64(mtime) || !c.u8(flags) || !c.u32(pieces)) return fail("truncated change");
            ch.mtimeMs = int64_t(mtime);
            if (flags > 1) return fail("unknown flags");
            ch.executable = flags == 1;
            if (pieces > c.left() / kEncodedPiece) return fail("piece count exceeds the object");
            ch.recipe.pieces.resize(pieces);
            for (RecipePiece &p : ch.recipe.pieces) {
                if (!c.take(32, q)) return fail("truncated piece");
                std::memcpy(p.fp.data(), q, 32);
                if (!c.u32(p.length)) return fail("truncated piece");
            }
            Status s = checkRecipe(ch.recipe);
            if (!s.ok()) return fail(s.message.substr(s.message.find(": ") + 2));
        }
        b.changes.push_back(std::move(ch));
    }
    uint32_t packs;
    if (!c.u32(packs)) return fail("truncated pack names");
    if (packs > kMaxAnnouncedPacks || packs > c.left() / 32) return fail("pack name count exceeds the object");
    b.packs.resize(packs);
    for (Fingerprint &name : b.packs) {
        if (!c.take(32, q)) return fail("truncated pack name");
        std::memcpy(name.data(), q, 32);
    }
    if (b.version >= 4) {
        uint32_t frees;
        if (!c.u32(frees)) return fail("truncated free records");
        if (frees > kMaxFreesPerBatch || frees > c.left() / kSmallestFree) return fail("free record count exceeds the object");
        b.freed.reserve(frees);
        for (uint32_t i = 0; i < frees; ++i) {
            uint8_t kind;
            FreeRecord f;
            if (!c.u8(kind) || kind != 1) return fail("bad free record kind");
            if (!c.str(f.path, kMaxPathBytes)) return fail("bad path length");
            if (!validPath(f.path)) return fail("bad path");
            b.freed.push_back(std::move(f));
        }
    }
    if (c.left() != 0) return fail(b.version >= 4 ? "bytes after the last free record" : "bytes after the last pack name");
    return r;
}

JournalWriter::JournalWriter(ObjectStore &store, DeviceId device, std::string name, uint64_t nextSequence,
                             uint64_t lamportSeen, const DriveCrypto *crypto)
    : store_(store), device_(device), name_(std::move(name)), next_(nextSequence), lamportSeen_(lamportSeen),
      crypto_(crypto) {}

Status JournalWriter::resume() {
    JournalReader reader(store_, crypto_);
    uint64_t after = 0;
    for (;;) {
        std::string damaged;
        auto got = reader.readAfter(device_, after, 256, &damaged);
        for (const Batch &b : got.value) {
            after = b.sequence;
            observe(b.lamport);
        }
        if (!got.ok()) {
            if (damaged.empty()) return got.status;
            // A damaged object is not written over: start after the last key there is.
            auto top = reader.highestSequence(device_);
            if (!top.ok()) return top.status;
            after = std::max(after, top.value);
            break;
        }
        if (got.value.empty()) break;
    }
    next_ = after + 1;
    return Status::good();
}

Result<Batch> JournalWriter::append(std::vector<Change> changes, int64_t timeMs, std::vector<Fingerprint> packs,
                                    std::vector<FreeRecord> freed) {
    Result<Batch> r;
    if (changes.empty() && freed.empty()) { r.status = bad("a batch needs at least one change"); return r; }
    if (freed.size() > kFreesPerWrittenBatch) { r.status = bad("too many free records in one batch"); return r; }
    if (next_ > kMaxSequence) { r.status = bad("journal is full"); return r; }
    Batch b;
    b.device = device_;
    b.deviceName = name_;
    b.sequence = next_;
    b.lamport = lamportSeen_ + 1;
    b.timeMs = timeMs;
    b.changes = std::move(changes);
    b.packs = std::move(packs);
    if (!freed.empty()) {
        b.version = 4;
        b.freed = std::move(freed);
    }
    auto bytes = encodeBatch(b);
    if (!bytes.ok()) { r.status = bytes.status; return r; }
    const std::string key = journalKey(device_, b.sequence);
    if (crypto_) bytes.value = seal(*crypto_->key, Purpose::Journals, bytes.value, Bytes(key.begin(), key.end()));
    // One step that refuses to replace: another writer holding this sequence
    // is never overwritten, however the two requests would have interleaved.
    Status s = store_.putIfAbsent(key, bytes.value);
    if (s.code == Status::Exists) { r.status = Status::error(Status::Exists, "journal object already exists: " + key); return r; }
    if (!s.ok()) { r.status = s; return r; }
    ++next_;
    lamportSeen_ = b.lamport;
    r.value = std::move(b);
    return r;
}

Result<std::vector<DeviceId>> JournalReader::devices() {
    Result<std::vector<DeviceId>> r;
    auto f = store_.listFolders(kJournalPrefix, 100000);
    if (!f.ok()) { r.status = f.status; return r; }
    const size_t pre = std::strlen(kJournalPrefix);
    for (const std::string &name : f.value) {
        DeviceId d;
        if (name.size() == pre + 33 && name[pre + 32] == '/' && deviceFromHex(name.substr(pre, 32), d)) r.value.push_back(d);
    }
    return r;
}

Result<uint64_t> JournalReader::highestSequence(const DeviceId &device) {
    Result<uint64_t> r;
    const std::string prefix = journalPrefix(device);
    std::string cursor;
    for (;;) {
        auto l = store_.list(prefix, cursor, 500);
        if (!l.ok()) { r.status = l.status; return r; }
        if (l.value.empty()) return r;
        for (const std::string &k : l.value) {
            DeviceId d;
            uint64_t seq;
            if (parseJournalKey(k, d, seq) && d == device) r.value = std::max(r.value, seq);
            cursor = k;
        }
    }
}

Result<std::vector<Batch>> JournalReader::readAfter(const DeviceId &device, uint64_t after, size_t maxBatches,
                                                    std::string *damagedKey) {
    Result<std::vector<Batch>> r;
    const std::string prefix = journalPrefix(device);
    for (uint64_t seq = after + 1; r.value.size() < maxBatches && seq <= kMaxSequence; ++seq) {
        const std::string k = journalKey(device, seq);
        // One byte more than a batch may have shows that an object is too long, without fetching it.
        auto got = store_.getRange(k, 0, kMaxBatchObjectBytes + 1);
        if (got.status.code == Status::AccessRefused) {
            // Amazon's answer for a key that is not there, when the access key may not list. Is it that?
            if (!(memory_ && memory_->forbiddenMeansMissing)) {
                auto l = store_.list(prefix, seq <= 1 ? std::string() : journalKey(device, seq - 1), 1);
                if (!l.ok()) { r.status = l.status; return r; }
                if (!l.value.empty() && l.value[0] == k) { r.status = got.status; return r; }  // there, and refused
                if (memory_) memory_->forbiddenMeansMissing = true;
            }
            return r;
        }
        if (got.status.code == Status::NotFound) return r;  // the next batch has not arrived (or a gap)
        if (!got.ok()) { r.status = got.status; return r; }
        if (got.value.size() > kMaxBatchObjectBytes) {
            r.status = corrupt("object is larger than any batch a writer makes");
            if (damagedKey) *damagedKey = k;
            return r;
        }
        auto b = decodeBatch(got.value, k, crypto_);
        if (!b.ok()) {
            r.status = b.status;
            if (damagedKey) *damagedKey = k;
            return r;
        }
        r.value.push_back(std::move(b.value));
    }
    return r;
}

}  // namespace jd
