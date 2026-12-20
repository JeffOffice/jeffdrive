#include "pack.h"
#include <chrono>
#include <cstring>
#include "cutter.h"
#include "putprobe.h"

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

constexpr const char *kUnknownKeyText = "damaged pack: unknown key number";

// What the sealed index is bound to besides the drive and the purpose: a fixed
// label, where the index starts in the pack, and the number of entries it holds.
Bytes indexAssociated(uint64_t indexOffset, uint32_t count) {
    static const char label[] = "JDPACKIX";
    Bytes ad(label, label + 8);
    put64(ad, indexOffset);
    put32(ad, count);
    return ad;
}
Bytes fpAssociated(const Fingerprint &fp) { return Bytes(fp.begin(), fp.end()); }

Status openFailure(OpenError e, const char *what) {
    if (e == OpenError::UnknownKey) return Status::error(Status::Corrupt, kUnknownKeyText);
    return corrupt(what);
}

}  // namespace

void sealPack(Bytes &pack, const std::vector<PackEntry> &entries, const DriveCrypto *crypto) {
    const uint64_t indexOffset = pack.size();
    pack.reserve(pack.size() + entries.size() * kPackEntrySize + kSealOverhead + kPackTrailerSize);
    Bytes index;
    index.reserve(entries.size() * kPackEntrySize);
    for (const PackEntry &e : entries) {
        index.insert(index.end(), e.fp.begin(), e.fp.end());
        put64(index, e.offset);
        put32(index, e.length);
    }
    if (crypto) index = seal(*crypto->key, Purpose::Pieces, index, indexAssociated(indexOffset, uint32_t(entries.size())));
    pack.insert(pack.end(), index.begin(), index.end());
    put64(pack, indexOffset);
    put32(pack, uint32_t(entries.size()));
    put32(pack, uint32_t(kPackEntrySize));
    put32(pack, crypto ? kPackVersionSealed : kPackVersion);
    put32(pack, 0);  // reserved: zero in version 1
    pack.insert(pack.end(), kMagic, kMagic + sizeof kMagic);
}

std::string packKeyFor(const Bytes &pack) {
    return std::string(kPackPrefix) + toHex(fingerprint(pack.data(), pack.size()));
}

std::string packKeyOfName(const Fingerprint &name) { return std::string(kPackPrefix) + toHex(name); }

bool packNameOfKey(const std::string &key, Fingerprint &name) {
    const size_t pre = std::strlen(kPackPrefix);
    if (key.size() != pre + 64 || key.compare(0, pre, kPackPrefix) != 0) return false;
    for (size_t i = 0; i < 32; ++i) {
        int v[2];
        for (int k = 0; k < 2; ++k) {
            const char c = key[pre + 2 * i + size_t(k)];
            v[k] = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (v[k] < 0) return false;
        }
        name[i] = uint8_t(v[0] * 16 + v[1]);
    }
    return true;
}

Status parseTrailer(const Bytes &trailer, uint64_t objectSize, PackTrailer &out, const DriveCrypto *crypto) {
    if (objectSize < kPackTrailerSize || trailer.size() != kPackTrailerSize) return corrupt("too short");
    if (objectSize > kMaxPackObjectBytes) return corrupt("larger than any pack a writer makes");
    const uint8_t *t = trailer.data();
    if (std::memcmp(t + 24, kMagic, sizeof kMagic) != 0) return corrupt("not a pack");
    // A later version may add data and change the entry size; this reader
    // only knows versions 1 and 2 and must not guess at others. Which one is
    // allowed depends on the drive: the two kinds are never mixed.
    const uint32_t version = get32(t + 16);
    if (version != kPackVersion && version != kPackVersionSealed) return corrupt("unknown version");
    if (version == kPackVersion && crypto) return corrupt("plain pack on an encrypted drive");
    if (version == kPackVersionSealed && !crypto) return corrupt("sealed pack on a plain drive");
    if (get32(t + 20) != 0) return corrupt("reserved field is not zero");
    if (get32(t + 12) != kPackEntrySize) return corrupt("unknown entry size");
    const uint64_t indexOffset = get64(t);
    const uint32_t count = get32(t + 8);
    const uint64_t beforeTrailer = objectSize - kPackTrailerSize;
    const uint64_t extra = version == kPackVersionSealed ? kSealOverhead : 0;
    if (indexOffset > beforeTrailer) return corrupt("index starts outside the object");
    const uint64_t room = beforeTrailer - indexOffset;
    if (room < extra) return corrupt("index is too short");
    // Bound the count by what the object can hold before multiplying, so the
    // product cannot overflow and no buffer is sized from a lie.
    if (count > kPackMaxEntries || count > (room - extra) / kPackEntrySize) return corrupt("entry count too large");
    if (uint64_t(count) * kPackEntrySize + extra != room) return corrupt("index size does not match count");
    out.indexOffset = indexOffset;
    out.count = count;
    out.version = version;
    out.indexBytes = room;
    return Status::good();
}

Status parseIndex(const Bytes &index, const PackTrailer &trailer, std::vector<PackEntry> &out, const DriveCrypto *crypto) {
    out.clear();
    const bool sealed = trailer.version == kPackVersionSealed;
    if (sealed != (crypto != nullptr)) return corrupt("pack and drive kinds differ");
    if (index.size() != trailer.indexBytes) return corrupt("index size");
    Bytes opened;
    if (sealed) {
        Opened o = open(*crypto->ring, Purpose::Pieces, index, indexAssociated(trailer.indexOffset, trailer.count));
        if (!o.ok()) return openFailure(o.error, "index does not open");
        opened = std::move(o.data);
    }
    const Bytes &plain = sealed ? opened : index;
    if (plain.size() != uint64_t(trailer.count) * kPackEntrySize) return corrupt("index size");
    const uint32_t lo = sealed ? uint32_t(kSealOverhead) + 1 : 1;
    const uint32_t hi = uint32_t(kMaxPiece) + (sealed ? uint32_t(kSealOverhead) : 0);
    out.reserve(trailer.count);  // count is already bounded by the checks above
    for (uint32_t i = 0; i < trailer.count; ++i) {
        const uint8_t *p = plain.data() + size_t(i) * kPackEntrySize;
        PackEntry e;
        std::memcpy(e.fp.data(), p, 32);
        e.offset = get64(p + 32);
        e.length = get32(p + 40);
        if (e.length < lo || e.length > hi) return corrupt("piece length out of range");
        // Written so that offset + length is never computed: it could wrap.
        if (e.offset > trailer.indexOffset || e.length > trailer.indexOffset - e.offset)
            return corrupt("piece lies outside the data area");
        out.push_back(e);
    }
    return Status::good();
}

Result<Bytes> readWholePack(ObjectStore &store, const std::string &packKey) {
    Result<Bytes> r = store.getRange(packKey, 0, kMaxPackObjectBytes + 1);
    if (r.ok() && r.value.size() > kMaxPackObjectBytes) {
        r.value.clear();
        r.status = corrupt("pack is larger than any pack a writer makes");
    }
    return r;
}

Result<std::vector<PackEntry>> readPackIndex(ObjectStore &store, const std::string &packKey, const DriveCrypto *crypto) {
    Result<std::vector<PackEntry>> r;
    auto tail = store.getTail(packKey, kPackTrailerSize);
    if (!tail.ok()) { r.status = tail.status; return r; }
    PackTrailer tr;
    r.status = parseTrailer(tail.value.bytes, tail.value.objectSize, tr, crypto);
    if (!r.ok()) return r;
    auto idx = store.getRange(packKey, tr.indexOffset, tr.indexBytes);
    if (!idx.ok()) { r.status = idx.status; return r; }
    r.status = parseIndex(idx.value, tr, r.value, crypto);
    if (!r.ok()) r.value.clear();
    return r;
}

Result<std::vector<PackEntry>> parseWholePackIndex(const Bytes &whole, const DriveCrypto *crypto) {
    Result<std::vector<PackEntry>> r;
    if (whole.size() < kPackTrailerSize) { r.status = corrupt("too short"); return r; }
    const Bytes trailerBytes(whole.end() - std::ptrdiff_t(kPackTrailerSize), whole.end());
    PackTrailer tr;
    r.status = parseTrailer(trailerBytes, whole.size(), tr, crypto);
    if (!r.ok()) return r;
    // parseTrailer has checked that the index lies inside the object, before the trailer.
    const Bytes idx(whole.begin() + std::ptrdiff_t(tr.indexOffset), whole.begin() + std::ptrdiff_t(tr.indexOffset + tr.indexBytes));
    r.status = parseIndex(idx, tr, r.value, crypto);
    if (!r.ok()) r.value.clear();
    return r;
}

bool isUnknownKey(const Status &st) { return st.code == Status::Corrupt && st.message == kUnknownKeyText; }

Status openPiece(const DriveCrypto *crypto, const uint8_t *data, size_t stored, const Fingerprint &fp, Bytes &scratch,
                 const uint8_t **plain, size_t *plainSize) {
    if (!crypto) {
        if (fingerprint(data, stored) != fp) return corrupt("piece does not match its fingerprint");
        *plain = data;
        *plainSize = stored;
        return Status::good();
    }
    if (stored <= kSealOverhead || stored > kMaxPiece + kSealOverhead) return corrupt("piece length out of range");
    Opened o = open(*crypto->ring, Purpose::Pieces, data, stored, fpAssociated(fp));
    if (!o.ok()) return openFailure(o.error, "piece does not open");
    if (o.data.empty() || o.data.size() > kMaxPiece) return corrupt("piece length out of range");
    if (keyedFingerprint(*crypto->key, o.data.data(), o.data.size()) != fp)
        return corrupt("piece does not match its fingerprint");
    scratch = std::move(o.data);
    *plain = scratch.data();
    *plainSize = scratch.size();
    return Status::good();
}

Result<Bytes> readPiece(ObjectStore &store, const PieceLocation &where, const Fingerprint &fp, const DriveCrypto *crypto) {
    Result<Bytes> r;
    // No piece is longer than kMaxPiece (plus the seal on an encrypted drive),
    // so a bigger number is a lie, and we must not size a buffer from it.
    const size_t most = kMaxPiece + (crypto ? kSealOverhead : 0);
    if (where.length == 0 || where.length > most) {
        r.status = corrupt("piece length out of range");
        return r;
    }
    auto got = store.getRange(where.packKey, where.offset, where.length);
    if (!got.ok()) { r.status = got.status; return r; }
    if (got.value.size() != where.length) {
        r.status = corrupt("piece is cut short");
        return r;
    }
    const uint8_t *plain = nullptr;
    size_t n = 0;
    Bytes scratch;
    r.status = openPiece(crypto, got.value.data(), got.value.size(), fp, scratch, &plain, &n);
    if (!r.ok()) return r;
    r.value = crypto ? std::move(scratch) : std::move(got.value);
    return r;
}

PackWriter::PackWriter(ObjectStore &store, PieceIndex &index, size_t target, const DriveCrypto *crypto, TransferPool *pool)
    : store_(store), index_(index), target_(target), crypto_(crypto), pool_(pool) {
    if (pool_) {
        gate_ = std::make_shared<Gate>();
        gate_->limit = std::max<size_t>(1, pool_->workers());
    }
}

PackWriter::~PackWriter() {
    // A pack not started is dropped; one on the wire is waited for (it points at the store), and if it
    // arrived it is written down like any other, so the next publish does not send it again.
    for (InFlight &f : flying_) {
        pool_->discard(f.ticket);
        if (f.job->key.empty() || !f.job->status.ok()) continue;
        for (const PackEntry &e : f.job->entries) index_.add(e.fp, f.job->key, e.offset, e.length, true);
        index_.packWritten(f.job->key);
    }
}

size_t PackWriter::packsHeld() {
    if (!gate_) return data_.empty() ? 0 : 1;
    std::lock_guard<std::mutex> lock(gate_->m);
    return gate_->running + gate_->waiting + (data_.empty() ? 0 : 1);
}

void PackWriter::noteHeld() { peak_ = std::max(peak_, packsHeld()); }

size_t PackWriter::peakPacksHeld() const { return peak_; }

Result<Fingerprint> PackWriter::add(const uint8_t *data, size_t size) {
    Result<Fingerprint> r;
    if (size == 0 || size > kMaxPiece) {
        r.status = Status::error(Status::BadArgument, "a piece must be 1 byte to 4 MB");
        return r;
    }
    if (!error_.ok()) {
        r.status = error_;
        return r;
    }
    r.value = pieceFingerprint(crypto_, data, size);
    const bool indexed = index_.contains(r.value);
    if (indexed || pending_.count(r.value) || flyingPieces_.count(r.value)) {
        if (indexed && recordReuse_) reused_.insert(r.value);
        return r;
    }
    if (data_.empty()) data_.reserve(target_ + kMaxPiece + kSealOverhead);
    PackEntry e;
    e.fp = r.value;
    e.offset = data_.size();
    if (crypto_) {
        const Bytes sealed = jd::seal(*crypto_->key, Purpose::Pieces, Bytes(data, data + size), fpAssociated(e.fp));
        e.length = uint32_t(sealed.size());
        data_.insert(data_.end(), sealed.begin(), sealed.end());
    } else {
        e.length = uint32_t(size);
        data_.insert(data_.end(), data, data + size);
    }
    entries_.push_back(e);
    pending_.insert(e.fp);
    if (entries_.size() == 1) noteHeld();  // a new pack has begun
    if (data_.size() >= target_ || entries_.size() >= kPackMaxEntries) r.status = seal();
    return r;
}

std::vector<Fingerprint> PackWriter::takeReused() {
    std::vector<Fingerprint> out(reused_.begin(), reused_.end());
    reused_.clear();
    return out;
}

Status PackWriter::flush() {
    if (!pool_) return entries_.empty() ? Status::good() : seal();
    const auto t0 = std::chrono::steady_clock::now();
    if (!entries_.empty() && error_.ok()) sealAsync();
    while (!flying_.empty()) takeOne();
    flushWait_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return error_;
}

Status PackWriter::seal() {
    if (pool_) return sealAsync();
    const size_t dataSize = data_.size();
    std::string key;
    size_t pad = 0;
    Status st = sealNamed(data_, entries_, crypto_, nameBlocked_, key, pad);
    if (st.ok()) st = store_.put(key, data_);
    if (!st.ok()) {  // the pack is built again from its pieces at the next flush
        data_.erase(data_.begin() + std::ptrdiff_t(dataSize + pad), data_.end());
        if (pad != 0) {
            data_.erase(data_.begin(), data_.begin() + std::ptrdiff_t(pad));
            for (PackEntry &e : entries_) e.offset -= pad;
        }
        return st;
    }
    for (const PackEntry &e : entries_) index_.add(e.fp, key, e.offset, e.length, true);
    index_.packWritten(key);
    ++packsPut_;
    data_.clear();
    entries_.clear();
    pending_.clear();
    return Status::good();
}

// The pack is handed to the pool, where a job waits for a free connection (one of `limit`), seals the pack,
// names it by its hash, and puts it; once a put has failed, a job not yet started puts nothing. The caller
// waits only when twice the workers' worth of packs are handed over and not yet taken in.
Status PackWriter::sealAsync() {
    const auto t0 = std::chrono::steady_clock::now();
    const double readyS = steadySeconds();
    while (flying_.size() >= ahead_ * pool_->workers()) takeAny();
    slotWait_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (!error_.ok()) return error_;
    auto job = std::make_shared<Job>();
    job->data = std::move(data_);
    job->entries = std::move(entries_);
    job->blocked = nameBlocked_;
    data_ = Bytes();
    entries_.clear();
    for (const PackEntry &e : job->entries) flyingPieces_.insert(e.fp);
    pending_.clear();
    {
        std::lock_guard<std::mutex> lock(gate_->m);
        ++gate_->waiting;
        peak_ = std::max(peak_, gate_->running + gate_->waiting);
    }
    ObjectStore *store = &store_;
    const DriveCrypto *crypto = crypto_;
    std::shared_ptr<Gate> gate = gate_;
    const std::function<void(const std::string &)> probe = sealedProbe;
    TransferPool::Ticket t = pool_->submit([job, store, crypto, gate, readyS, probe] {
        bool took = false;
        try {
            {
                std::unique_lock<std::mutex> lock(gate->m);
                gate->cv.wait(lock, [&] { return gate->failed || gate->running < gate->limit; });
                --gate->waiting;
                if (gate->failed) {
                    gate->cv.wait(lock, [&] { return job->prep != 1; });  // not while the caller is sealing it
                    Bytes().swap(job->data);
                    job->skipped = true;  // the failure itself is reported by the pack that failed
                    job->status = Status::error(Status::IoError, "not sent: an earlier pack failed");
                    job->done = true;
                    gate->cv.notify_all();
                    return;
                }
                ++gate->running;
                took = true;
            }
            bool mine = false;
            {
                std::unique_lock<std::mutex> lock(gate->m);
                if (job->prep == 0) job->prep = 1, mine = true;
                else gate->cv.wait(lock, [&] { return job->prep == 2; });
            }
            if (mine) sealJob(*job, crypto, probe);
            if (job->status.ok()) {
                gPutReadyS = readyS;
                job->status = store->put(job->key, job->data);
                gPutReadyS = 0;
            }
        } catch (...) {
            job->status = Status::error(Status::IoError, "a pack could not be sent");
        }
        Bytes().swap(job->data);  // the bytes are no longer held, sent or not
        // The failure is noted and the connection freed in one step, so the next job to take it sees the failure.
        std::lock_guard<std::mutex> lock(gate->m);
        if (!job->status.ok()) gate->failed = true;
        if (took) --gate->running;
        job->done = true;
        gate->cv.notify_all();
    });
    flying_.push_back({t, std::move(job)});
    return Status::good();
}

// `pad` bytes of zeros in front of the pieces: the offsets move, the pieces do not. A pack is named by its bytes, so a pack of the same
// pieces in the same order is named like one that is already there.
void PackWriter::padPack(Bytes &data, std::vector<PackEntry> &entries, size_t pad) {
    if (pad == 0) return;
    data.insert(data.begin(), pad, uint8_t(0));
    for (PackEntry &e : entries) e.offset += pad;
}

namespace {
constexpr size_t kMaxNamePads = 64;  // one is enough unless a name is taken by chance; a hundred in a row cannot happen
}

Status PackWriter::sealNamed(Bytes &data, std::vector<PackEntry> &entries, const DriveCrypto *crypto, const NameBlocked &blocked,
                             std::string &key, size_t &pad) {
    pad = 0;
    const size_t plainSize = data.size();
    for (;;) {
        sealPack(data, entries, crypto);
        key = packKeyFor(data);
        if (!blocked) return Status::good();
        Result<bool> b = blocked(key);
        if (!b.ok()) return b.status;
        if (!b.value) return Status::good();
        if (pad >= kMaxNamePads) return Status::error(Status::IoError, "no free name for a pack");
        data.resize(plainSize + pad);   // back to the unsealed pieces, then one more byte of padding
        padPack(data, entries, 1);
        ++pad;
    }
}

// Seals the pack and names it by its hash: the part of a put that needs no connection. Whoever calls it has
// marked the job (prep 1) under the gate's mutex first, so one thread does it for each pack.
void PackWriter::sealJob(Job &j, const DriveCrypto *crypto, const std::function<void(const std::string &)> &probe) {
    size_t pad = 0;
    j.status = sealNamed(j.data, j.entries, crypto, j.blocked, j.key, pad);
    if (!j.status.ok()) { j.key.clear(); return; }
    if (probe) probe(j.key);
}

// While the caller would only wait for a connection to free, it seals and names the packs queued behind the ones
// being put, so a connection that frees starts its put at once. The sealed pack replaces the plain one in the
// job, so the memory held is the same. Not with a pool that runs on the waiting thread (nothing is waiting there).
bool PackWriter::sealOne() {
    if (pool_->runsOnWait()) return false;
    std::shared_ptr<Job> job;
    {
        std::lock_guard<std::mutex> lock(gate_->m);
        if (gate_->failed) return false;
        for (InFlight &f : flying_)
            if (f.job->prep == 0 && !f.job->done) {
                f.job->prep = 1;
                job = f.job;
                break;
            }
    }
    if (!job) return false;
    sealJob(*job, crypto_, sealedProbe);
    std::lock_guard<std::mutex> lock(gate_->m);
    job->prep = 2;
    gate_->cv.notify_all();
    return true;
}

// A slot is free as soon as any put has finished: the caller does not wait for the oldest while a later pack is
// already in. (A pool that runs jobs only on the waiting thread has nothing finished until somebody waits, so the
// oldest is waited for, which runs the jobs in order.)
void PackWriter::takeAny() {
    auto firstDone = [&] {
        for (auto it = flying_.begin(); it != flying_.end(); ++it)
            if (it->job->done) return it;
        return flying_.end();
    };
    auto it = flying_.end();
    for (;;) {
        std::unique_lock<std::mutex> lock(gate_->m);
        it = firstDone();
        if (it != flying_.end() || pool_->runsOnWait()) break;
        lock.unlock();
        if (sealOne()) continue;
        lock.lock();
        gate_->cv.wait(lock, [&] { return (it = firstDone()) != flying_.end(); });
        break;
    }
    takeAt(it == flying_.end() ? flying_.begin() : it);
}

void PackWriter::takeOne() {
    while (sealOne()) {}
    takeAt(flying_.begin());
}

void PackWriter::takeAt(std::deque<InFlight>::iterator it) {
    InFlight f = std::move(*it);
    flying_.erase(it);
    pool_->wait(f.ticket);
    Job &j = *f.job;
    for (const PackEntry &e : j.entries) flyingPieces_.erase(e.fp);
    if (!j.status.ok()) {
        if (error_.ok() && !j.skipped) error_ = j.status;
        return;
    }
    for (const PackEntry &e : j.entries) index_.add(e.fp, j.key, e.offset, e.length, true);
    index_.packWritten(j.key);
    ++packsPut_;
}

}  // namespace jd
