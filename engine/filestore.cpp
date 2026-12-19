#include "filestore.h"
#include "putprobe.h"
#include <deque>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include "platform.h"
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace jd {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
constexpr size_t kReadChunk = 1024 * 1024;

Status io(const std::string &what) { return Status::error(Status::IoError, what); }
Status localIo(const std::string &what) { return Status::error(Status::LocalIo, what); }
}  // namespace

FileStore::FileStore(ObjectStore &store, PieceIndex &index, size_t packTarget, const DriveCrypto *crypto, TransferPool *pool)
    : store_(store), index_(index), crypto_(crypto), pool_(pool), packTarget_(packTarget), writer_(store, index, packTarget, crypto, pool),
      cutter_([this](const uint8_t *d, size_t n) { onPiece(d, n); }), buffer_(kReadChunk) {}

void FileStore::onPiece(const uint8_t *data, size_t size) {
    if (!error_.ok() || !current_) return;  // after a failure, drain without storing
    auto r = writer_.add(data, size);
    if (!r.ok()) {
        error_ = r.status;
        return;
    }
    current_->pieces.push_back(RecipePiece{r.value, uint32_t(size)});
    current_->size += size;
}

Result<Recipe> cutRecipe(const fs::path &path, const DriveCrypto *crypto) {
    Result<Recipe> r;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        r.status = io("not a readable file: " + path.string());
        return r;
    }
    IFile in(path, std::ios::binary);
    if (!in) {
        r.status = io("cannot open " + path.string());
        return r;
    }
    Recipe &out = r.value;
    Cutter cutter([&out, crypto](const uint8_t *d, size_t n) {
        out.pieces.push_back(RecipePiece{pieceFingerprint(crypto, d, n), uint32_t(n)});
        out.size += n;
    });
    Bytes buffer(kReadChunk);
    while (in) {
        in.read(reinterpret_cast<char *>(buffer.data()), std::streamsize(buffer.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) cutter.feed(buffer.data(), size_t(got));
    }
    cutter.finish();
    if (in.bad()) {
        r.status = io("read failed: " + path.string());
        r.value = Recipe();
    }
    return r;
}

Result<Recipe> FileStore::storeFile(const fs::path &path) {
    Result<Recipe> r;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        r.status = io("not a readable file: " + path.string());
        return r;
    }
    IFile in(path, std::ios::binary);
    if (!in) {
        r.status = io("cannot open " + path.string());
        return r;
    }
    current_ = &r.value;
    error_ = Status::good();
    while (error_.ok() && in) {
        in.read(reinterpret_cast<char *>(buffer_.data()), std::streamsize(buffer_.size()));
        std::streamsize got = in.gcount();
        if (got > 0) cutter_.feed(buffer_.data(), size_t(got));
    }
    cutter_.finish();  // also resets the cutter if we stopped early
    current_ = nullptr;
    if (error_.ok() && in.bad()) error_ = io("read failed: " + path.string());
    if (!error_.ok()) {
        r.status = error_;
        r.value = Recipe();
    }
    return r;
}

// Tries each location of a piece, good ones first. A location whose bytes do
// not verify (or whose pack is gone) goes on the bad list, and the next is
// tried; one that was on the list and verifies now comes off it. A failing
// store is not the pack's fault and marks nothing.
Result<Bytes> FileStore::readAnyLocation(const RecipePiece &p) {
    Result<Bytes> r;
    const std::vector<PieceLocation> locs = index_.locations(p.fp);
    if (locs.empty()) {
        r.status = Status::error(Status::NotFound, "piece " + toHex(p.fp) + " is not in the index");
        return r;
    }
    r.status = Status::error(Status::Corrupt, "index and recipe disagree on a piece's length");
    for (const PieceLocation &where : locs) {
        const bool wasBad = index_.isBad(p.fp, where.packKey);
        if (where.length != storedLength(crypto_, p.length)) {
            index_.markBad(p.fp, where.packKey);
            continue;
        }
        auto got = readPiece(store_, where, p.fp, crypto_);
        if (got.ok()) {
            if (wasBad) index_.clearBad(p.fp, where.packKey);
            return got;
        }
        r.status = got.status;
        if (got.status.code != Status::Corrupt && got.status.code != Status::NotFound) {
            r.value.clear();
            return r;
        }
        index_.markBad(p.fp, where.packKey);
    }
    return r;
}

Status FileStore::restoreFile(const Recipe &recipe, const fs::path &outPath) {
    // Check the recipe before touching the disk. Its numbers are summed
    // without overflow, and no buffer is sized from any of them.
    uint64_t sum = 0;
    for (const RecipePiece &p : recipe.pieces) {
        if (p.length == 0 || p.length > kMaxPiece) return Status::error(Status::Corrupt, "recipe has a bad piece length");
        if (sum > UINT64_MAX - p.length) return Status::error(Status::Corrupt, "recipe sizes overflow");
        sum += p.length;
    }
    if (sum != recipe.size) return Status::error(Status::Corrupt, "recipe size does not match its pieces");

    std::error_code ec;
    if (outPath.has_parent_path()) {
        fs::create_directories(outPath.parent_path(), ec);
        if (ec) return io("cannot create folder: " + ec.message());
    }
    static std::atomic<uint64_t> counter{0};
    fs::path tmp = outPath;
    tmp += ".jdpart" + std::to_string(counter++);
    Status result;
    {
        OFile out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return io("cannot create " + tmp.string());
        for (const RecipePiece &p : recipe.pieces) {
            auto bytes = readAnyLocation(p);
            if (!bytes.ok()) {
                result = bytes.status;
                break;
            }
            out.write(reinterpret_cast<const char *>(bytes.value.data()), std::streamsize(bytes.value.size()));
            if (!out) {
                result = io("write failed: " + tmp.string());
                break;
            }
        }
        if (result.ok()) {
            out.flush();
            if (!out) result = io("write failed: " + tmp.string());
        }
    }
    if (result.ok() && !syncFile(tmp)) result = io("cannot sync " + tmp.string());
    if (result.ok()) {
        if (!replaceFile(tmp, outPath, ec)) result = io("cannot move into place: " + ec.message());
    }
    if (!result.ok()) fs::remove(tmp, ec);
    return result;
}

namespace {
constexpr uint64_t kRangeGap = 256 * 1024;  // ranges this close are fetched as one
// What one request is worth in bytes: about what a hosted service moves while a request waits (0.25 s at 40 MB/s is
// 10 MB). A pack wanted in several ranges, whose unwanted bytes are fewer than this for each range, comes whole.
constexpr uint64_t kRangeWorth = 8 * 1024 * 1024;

struct Dest {
    size_t job;
    uint64_t at;  // offset in the file being rebuilt
    size_t piece = 0;  // the piece's number in the recipe
};
struct Want {
    Fingerprint fp;
    std::vector<Dest> dests;
};
// A piece no known pack holds yet, wanted from the packs that are to be fetched whole and read for their index.
struct LateWant {
    Want want;
    uint32_t stored = 0;  // its length as a pack holds it
    std::atomic<bool> claimed{false};  // a copy that checked out has been written (one copy is enough)
};
// A file being rebuilt. Workers write verified pieces into it, each under the file's own lock; the last piece
// closes it and makes it durable. The file is made (opened) by its first piece. Written only before the calling
// thread looks at it again (or under the lock).
struct JobFile {
    IOFile f;
    std::mutex m;
    size_t left = 0;         // pieces still to be written (a piece wanted twice counts twice)
    uint64_t unsynced = 0;   // bytes written since the last sync
    bool counted = false;    // open, with pieces still to come: one of the files the cap counts
    bool dead = false;       // failed, or held back: pieces still arriving for it are dropped
    bool held = false;       // held back because too many files were open (a later pass makes it)
    bool preset = false;     // already holds pieces (from the local file, an earlier pass, or written while held): opened without emptying it
    std::vector<char> done;  // per piece: written and verified into the file
    std::atomic<bool> writeFailed{false}, syncFailed{false};
};
// Hands the allocator's free memory back to the system (the buffers of replies that are gone), where it can be asked to.
void giveMemoryBack() {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}
// A reply is one big buffer taken by whichever fetch thread asked and freed by another. Left to the allocator's
// habit (the size that is mapped on its own grows as big buffers are freed), such buffers end up in the arenas of
// the fetch threads, each keeping the most it has held, so a pull at 12 connections holds far more than 14 replies
// and gives none of it back. A fixed size of 1 MB and over is mapped for each buffer and handed back when it is freed.
void mapBigBuffersOnTheirOwn() {
#if defined(__GLIBC__)
    static std::once_flag once;
    std::call_once(once, [] { mallopt(M_MMAP_THRESHOLD, 1 << 20); });
#endif
}
// A counting gate: how many threads may be opening, checking, and writing at once.
struct Gate {
    explicit Gate(size_t n) : free(std::ptrdiff_t(n)), size(n) {}
    // What a thread that asked for a place is told: whether it has one (not when the gate was closed), how many places
    // are taken counting this one (really: after a shrink there may be more than there are places, until they leave),
    // and how many there are, as they stand under the lock.
    struct Place {
        bool ok;
        size_t taken, places;
    };
    Place enter() {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return free > 0 || closed; });
        if (closed) return {false, 0, size};
        --free;
        return {true, size_t(++used), size};
    }
    // Nobody waits any more and nobody enters again: whoever is waiting is let go without a place (a pass that is
    // being abandoned must not leave a thread asleep here, for the caller waits for every thread it started).
    void close() {
        {
            std::lock_guard<std::mutex> lock(m);
            closed = true;
        }
        cv.notify_all();
    }
    void leave() {
        {
            std::lock_guard<std::mutex> lock(m);
            ++free;
            --used;
        }
        cv.notify_one();
    }
    // A new number of places. Lowered below what is taken, `free` goes negative: nobody enters until enough have
    // left, and those inside are never asked to go.
    void resize(size_t n) {
        {
            std::lock_guard<std::mutex> lock(m);
            free += std::ptrdiff_t(n) - std::ptrdiff_t(size);
            size = n;
        }
        cv.notify_all();
    }
    std::mutex m;
    std::condition_variable cv;
    std::ptrdiff_t free;
    size_t size;
    std::ptrdiff_t used = 0;  // places taken now
    bool closed = false;
};
struct Guard {
    std::function<void()> f;
    ~Guard() { f(); }
};
// What a kept file's mask is tied to: the mask holds one flag per piece and then this tag of the recipe it was made
// for (the pieces' fingerprints and lengths, and the size), so a mask is never taken for another file's.
constexpr size_t kMaskTagBytes = 8;
uint64_t recipeTag(const Recipe &r) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](uint8_t b) { h = (h ^ b) * 1099511628211ull; };
    for (const RecipePiece &p : r.pieces) {
        for (uint8_t b : p.fp) mix(b);
        for (int k = 0; k < 4; ++k) mix(uint8_t(p.length >> (8 * k)));
    }
    for (int k = 0; k < 8; ++k) mix(uint8_t(r.size >> (8 * k)));
    return h;
}
std::vector<char> maskWithTag(std::vector<char> done, const Recipe &r) {
    const uint64_t t = recipeTag(r);
    for (int k = 0; k < 8; ++k) done.push_back(char(uint8_t(t >> (8 * k))));
    return done;
}
// The flags of a kept mask, when it is the mask of this recipe and the file holds every piece it says it does
// (it reaches the end of the last of them); an empty answer otherwise.
std::vector<char> maskFlags(const std::vector<char> &mask, const Recipe &r, const fs::path &tmp) {
    const size_t n = r.pieces.size();
    if (mask.size() != n + kMaskTagBytes || fileFacts(tmp).kind != FileFacts::File) return {};
    const std::vector<char> want = maskWithTag(std::vector<char>(n, 0), r);
    if (!std::equal(mask.begin() + std::ptrdiff_t(n), mask.end(), want.begin() + std::ptrdiff_t(n))) return {};
    uint64_t at = 0, end = 0;
    for (size_t i = 0; i < n; ++i) {
        at += r.pieces[i].length;
        if (mask[i]) end = at;
    }
    std::error_code ec;
    const uint64_t have = fs::file_size(tmp, ec);
    if (ec || have < end) return {};
    return std::vector<char>(mask.begin(), mask.begin() + std::ptrdiff_t(n));
}
// A big file is made durable as it grows, so the caller's one sync for the group is short and the disk works
// while the packs come. Small files are left to that one call (a sync of each would cost more than the file).
constexpr uint64_t kSyncEvery = 64ull << 20;
constexpr uint64_t kSyncAtLeast = 4ull << 20;
}  // namespace


std::vector<Status> FileStore::restoreMany(const std::vector<RestoreJob> &jobs, const std::vector<Hint> &hints) {
    return restoreStream(jobs, hints, RestoreOptions(), nullptr);
}

// A piece that fails to verify goes on the bad list and the job is run again
// with the next location, if the piece has one. Each pass adds at least one
// location to the list, so this ends.
std::vector<Status> FileStore::restoreStream(const std::vector<RestoreJob> &jobs, const std::vector<Hint> &hints, const RestoreOptions &options,
                                             const ReadyFn &onReady) {
    triedBad_.clear();
    std::vector<Status> status(jobs.size());
    std::vector<size_t> todo(jobs.size());
    for (size_t i = 0; i < todo.size(); ++i) todo[i] = i;
    // What a job wrote in one pass stays in its temporary file for the next one: the mask is the caller's, or ours.
    std::vector<std::vector<char>> own(jobs.size());
    auto maskOf = [&](size_t i) { return jobs[i].kept ? jobs[i].kept : &own[i]; };
    bool aborted = false, first = true;
    while (!todo.empty() && !aborted) {
        std::vector<RestoreJob> sub;
        for (size_t i : todo) {
            sub.push_back(jobs[i]);
            sub.back().kept = maskOf(i);
        }
        std::vector<bool> retry;
        ReadyFn mapped;
        if (onReady)
            mapped = [&](const std::vector<size_t> &part) {
                std::vector<size_t> whole;
                for (size_t k : part) whole.push_back(todo[k]);
                return onReady(whole);
            };
        std::vector<Status> got = restoreManyPass(sub, hints, options, mapped, retry, aborted, first);
        first = false;
        std::vector<size_t> next;
        for (size_t k = 0; k < todo.size(); ++k) {
            status[todo[k]] = got[k];
            if (!got[k].ok() && retry[k]) next.push_back(todo[k]);
        }
        todo = std::move(next);
    }
    // A temporary file is left only for a caller that asked to keep it and may try again (NotFound).
    for (size_t i = 0; i < jobs.size(); ++i) {
        if (status[i].ok() || (jobs[i].kept && status[i].code == Status::NotFound && !jobs[i].kept->empty())) continue;
        std::error_code e;
        if (!status[i].ok()) fs::remove(jobs[i].tmp, e);
        maskOf(i)->clear();
    }
    return status;
}

std::vector<Status> FileStore::restoreManyPass(const std::vector<RestoreJob> &jobs, const std::vector<Hint> &hints, const RestoreOptions &opt,
                                               const ReadyFn &onReady, std::vector<bool> &retry, bool &aborted, bool firstPass) {
    retry.assign(jobs.size(), false);
    std::vector<Status> status(jobs.size());
    std::deque<JobFile> files(jobs.size());
    std::vector<char> handed(jobs.size(), 0);
    // However this call ends, an exception included, no temporary file of a job that was not handed over is left,
    // except the one a caller keeps for NotFound (its mask is not touched before the end).
    const int unwinding = std::uncaught_exceptions();
    Guard removeTemps{[&] {
        if (std::uncaught_exceptions() <= unwinding) return;
        for (size_t j = 0; j < jobs.size(); ++j) {
            if (handed[j] || (jobs[j].kept && status[j].code == Status::NotFound && !jobs[j].kept->empty())) continue;
            if (files[j].f.is_open()) files[j].f.close();
            std::error_code e;
            fs::remove(jobs[j].tmp, e);
            if (jobs[j].kept) jobs[j].kept->clear();
        }
    }};
    std::atomic<uint64_t> writeNs{0}, syncNs{0};
    std::atomic<size_t> fetchNow{0}, heldNow{0}, busyNow{0}, openNow{0};
    std::atomic<uint64_t> peakFetching{0}, peakHeld{0}, peakBusy{0}, peakOpen{0}, peakHeldBytes{0};
    auto rise = [](std::atomic<uint64_t> &peak, size_t now) {
        uint64_t seen = peak.load();
        while (now > seen && !peak.compare_exchange_weak(seen, now)) {}
    };
    TransferPool *pool = opt.pool ? opt.pool : pool_;
    if (pool) mapBigBuffersOnTheirOwn();
    // A tuner changes the count while the pass runs; the pool must have the threads for the most it may ask for.
    ConnectionTuner *tuner = pool && opt.tuner ? opt.tuner.get() : nullptr;
    if (tuner) tuner->setPassCap(pool->workers());
    const size_t connections = std::max<size_t>(1, tuner ? tuner->current() : opt.connections ? opt.connections : pool ? pool->workers() : 1);
    auto gate = std::make_shared<Gate>(std::max<size_t>(1, opt.busy ? opt.busy : connections));
    const size_t maxOpen = std::max<size_t>(1, opt.maxOpen);
    // Files held open and unfinished at most `lastingCap`; the one slot left over serves a file that may not stay
    // open: each of its pieces is written by opening it, writing, and closing it, one such write at a time, so
    // nothing fetched for it is thrown away. With room for one file only there is no such slot.
    const bool transientOk = maxOpen >= 2;
    const size_t lastingCap = transientOk ? maxOpen - 1 : maxOpen;
    std::mutex transientM;
    // Files that are finished (every piece written, the file closed and, when big, durable): taken by the calling thread.
    std::mutex doneM;
    std::vector<size_t> completed;
    // Wakes the calling thread: a file finished, a fetch ended, or the pause was set (see setPause()).
    Wake ownWake;
    Wake &wake = wake_ ? *wake_ : ownWake;
    // Packs named for a whole fetch whose index is not known: each is read once, for its index and its pieces.
    std::vector<std::string> discoverKeys;
    std::map<std::string, size_t> discoverRank;
    for (const Hint &h : hints)
        if (!index_.hasPack(h.key) && discoverRank.emplace(h.key, h.rank).second) discoverKeys.push_back(h.key);
    std::unordered_map<Fingerprint, LateWant, FingerprintHash> unresolved;
    std::unordered_set<Fingerprint, FingerprintHash> resolved;
    // pack -> (offset, length) -> who wants that piece
    std::map<std::string, std::map<std::pair<uint64_t, uint32_t>, Want>> wanted;
    std::error_code ec;
    // Closes a temporary file that may be kept: what is buffered is written first, and a stream that has failed (a
    // piece the mask says is written may not be) makes it a write failure, which keeps nothing.
    auto closeTemp = [this](JobFile &jf, const fs::path &tmp) {
        jf.f.flush();
        if (probe_.closeFault && probe_.closeFault(tmp.string())) jf.f.setstate(std::ios::badbit);
        jf.f.close();
        if (!jf.f) jf.writeFailed = true;
        if (probe_.tempClosed) probe_.tempClosed();
    };
    // A job that fails: its file is closed (removed at the end of the pass, unless it is kept), and pieces still to come for it are dropped.
    auto fail = [&](size_t j, Status st) {
        if (status[j].ok()) status[j] = std::move(st);
        JobFile &jf = files[j];
        std::lock_guard<std::mutex> lock(jf.m);
        jf.dead = true;
        if (jf.f.is_open()) {
            closeTemp(jf, jobs[j].tmp);
            if (jf.counted) --openNow;
            jf.counted = false;
        }
    };
    // Pieces taken from the local old version of the same path, before any fetch is planned: each candidate is
    // read from the local file and checked against its fingerprint exactly as a fetched piece is, then written into
    // the job's temporary file; only what did not check out is planned for fetching. The local file is only read.
    // Each lane holds at most one piece and two open files (the local file and the temporary one), and there are
    // at most maxOpen / 2 lanes, so the files open stay inside maxOpen.
    std::vector<std::vector<char>> reused(jobs.size());
    for (size_t j = 0; j < jobs.size(); ++j) {  // a file kept from an earlier pass of this pull: what it holds stays
        if (!jobs[j].kept || jobs[j].kept->empty()) continue;
        reused[j] = maskFlags(*jobs[j].kept, *jobs[j].recipe, jobs[j].tmp);
        if (reused[j].empty()) {  // not this file's mask, or the file no longer holds what it says: from nothing
            jobs[j].kept->clear();
            std::error_code e;
            fs::remove(jobs[j].tmp, e);
        }
    }
    {
        std::vector<size_t> cand;
        for (size_t j = 0; j < jobs.size(); ++j)
            if (maxOpen >= 2 && jobs[j].local && !jobs[j].localPath.empty() && reused[j].empty()) cand.push_back(j);
        std::atomic<size_t> next{0}, openFiles{0};
        std::atomic<uint64_t> usedPieces{0}, usedBytes{0}, badPieces{0}, peakFiles{0};
        auto sane = [](const Recipe &r) {
            uint64_t sum = 0;
            for (const RecipePiece &p : r.pieces) {
                if (p.length == 0 || p.length > kMaxPiece || sum > UINT64_MAX - p.length) return false;
                sum += p.length;
            }
            return sum == r.size;
        };
        auto one = [&](size_t j) {
            const Recipe &now = *jobs[j].recipe;
            const Recipe &old = *jobs[j].local;
            if (!sane(now) || !sane(old)) return;
            {  // a plain file of the recorded size; never a link (its target is not this path's file)
                const FileFacts lf = fileFacts(jobs[j].localPath);
                if (lf.kind != FileFacts::File || lf.size != old.size) return;
            }
            std::unordered_map<Fingerprint, std::pair<uint64_t, uint32_t>, FingerprintHash> oldAt;
            uint64_t at = 0;
            for (const RecipePiece &p : old.pieces) {
                oldAt.emplace(p.fp, std::make_pair(at, p.length));
                at += p.length;
            }
            bool any = false;
            for (const RecipePiece &p : now.pieces) {
                auto it = oldAt.find(p.fp);
                if (it != oldAt.end() && it->second.second == p.length) { any = true; break; }
            }
            if (!any) return;
            IFile in(jobs[j].localPath, std::ios::binary);
            if (!in) return;
            ++openFiles;
            rise(peakFiles, openFiles.load());
            std::vector<char> done(now.pieces.size(), 0);
            uint64_t pieces = 0, bytes = 0, bad = 0;
            bool broken = false;
            {
                std::error_code e2;
                if (jobs[j].tmp.has_parent_path()) fs::create_directories(jobs[j].tmp.parent_path(), e2);
                IOFile out(jobs[j].tmp, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
                if (out) {
                    ++openFiles;
                    rise(peakFiles, openFiles.load());
                    if (probe_.reuseOpen) probe_.reuseOpen();
                    Bytes buf;
                    uint64_t to = 0;
                    for (size_t i = 0; i < now.pieces.size() && !broken; ++i) {
                        const RecipePiece &p = now.pieces[i];
                        const uint64_t dest = to;
                        to += p.length;
                        auto it = oldAt.find(p.fp);
                        if (it == oldAt.end() || it->second.second != p.length) continue;
                        if (pause_ && pause_->load()) break;
                        buf.resize(p.length);
                        in.clear();
                        in.seekg(std::streamoff(it->second.first));
                        in.read(reinterpret_cast<char *>(buf.data()), std::streamsize(p.length));
                        if (size_t(in.gcount()) != p.length || pieceFingerprint(crypto_, buf.data(), buf.size()) != p.fp) {
                            ++bad;
                            continue;
                        }
                        out.seekp(std::streamoff(dest));
                        out.write(reinterpret_cast<const char *>(buf.data()), std::streamsize(p.length));
                        if (!out) { broken = true; break; }
                        done[i] = 1;
                        ++pieces;
                        bytes += p.length;
                    }
                    if (!broken) {
                        out.flush();
                        broken = !out;
                    }
                    out.close();
                    if (!out) broken = true;
                    --openFiles;
                } else {
                    broken = true;
                }
            }
            in.close();
            --openFiles;
            badPieces += bad;
            std::error_code e3;
            if (!broken && pieces == now.pieces.size() && now.size >= kSyncAtLeast && !syncFile(jobs[j].tmp)) broken = true;
            if (broken || pieces == 0) {  // nothing of it is used: every piece is fetched as without reuse
                fs::remove(jobs[j].tmp, e3);
                return;
            }
            reused[j] = std::move(done);
            usedPieces += pieces;
            usedBytes += bytes;
        };
        auto lane = [&] {
            for (;;) {
                const size_t k = next++;
                if (k >= cand.size()) return;
                try {
                    one(cand[k]);
                } catch (...) {
                    std::error_code e4;
                    fs::remove(jobs[cand[k]].tmp, e4);
                    reused[cand[k]].clear();
                }
            }
        };
        if (!cand.empty()) {
            TransferPool *wp = opt.pool ? opt.pool : pool_;
            const size_t lanes = std::max<size_t>(1, std::min({cand.size(), std::max<size_t>(1, maxOpen / 2), wp ? wp->workers() : size_t(1)}));
            if (lanes > 1 && wp) {
                std::vector<TransferPool::Ticket> tickets;
                for (size_t k = 0; k < lanes; ++k) tickets.push_back(wp->submit(lane));
                for (auto t : tickets) wp->wait(t);
            } else {
                lane();
            }
        }
        if (firstPass) {  // a job run again after a failed piece is not counted twice
            stats_.reusedPieces += usedPieces;
            stats_.reusedBytes += usedBytes;
            stats_.reuseFailed += badPieces;
        }
        stats_.peakOpen = std::max(stats_.peakOpen, peakFiles.load());
    }
    std::vector<char> hasLate(jobs.size(), 0);
    for (size_t j = 0; j < jobs.size(); ++j) {
        const Recipe &recipe = *jobs[j].recipe;
        uint64_t sum = 0;
        for (const RecipePiece &p : recipe.pieces) {
            if (p.length == 0 || p.length > kMaxPiece) { fail(j, Status::error(Status::Corrupt, "recipe has a bad piece length")); break; }
            if (sum > UINT64_MAX - p.length) { fail(j, Status::error(Status::Corrupt, "recipe sizes overflow")); break; }
            sum += p.length;
        }
        if (status[j].ok() && sum != recipe.size) fail(j, Status::error(Status::Corrupt, "recipe size does not match its pieces"));
        if (!status[j].ok()) continue;
        uint64_t at = 0;
        std::vector<std::pair<PieceLocation, Dest>> locs;
        std::vector<Fingerprint> locFps;  // the fingerprint of each entry of locs
        std::vector<std::pair<size_t, Dest>> lates;  // (piece number, where) of pieces to be found in a discovered pack
        for (const RecipePiece &p : recipe.pieces) {
            if (!reused[j].empty() && reused[j][size_t(&p - recipe.pieces.data())]) {  // already written from the local file
                at += p.length;
                continue;
            }
            PieceLocation where;
            if (!index_.find(p.fp, where)) {
                // Every location is on the bad list: a look at each, once, which clears the mark of a
                // pack that has healed (written again under its own name).
                const std::vector<PieceLocation> any = index_.locations(p.fp);
                if (any.empty()) {
                    if (!discoverKeys.empty()) {
                        lates.push_back({size_t(&p - recipe.pieces.data()), Dest{j, at, size_t(&p - recipe.pieces.data())}});
                        at += p.length;
                        continue;
                    }
                    fail(j, Status::error(Status::NotFound, "piece " + toHex(p.fp) + " is not in the index"));
                    break;
                }
                bool chosen = false;
                for (const PieceLocation &l : any)
                    if (triedBad_.insert({p.fp, l.packKey}).second) {
                        where = l;
                        chosen = true;
                        break;
                    }
                if (!chosen) {
                    fail(j, Status::error(Status::Corrupt, "no copy of piece " + toHex(p.fp) + " matches its fingerprint"));
                    break;
                }
            }
            if (where.length != storedLength(crypto_, p.length)) {
                if (index_.markBad(p.fp, where.packKey) && index_.contains(p.fp)) retry[j] = true;
                fail(j, Status::error(Status::Corrupt, "index and recipe disagree on a piece's length"));
                break;
            }
            locs.push_back({where, Dest{j, at, size_t(&p - recipe.pieces.data())}});
            locFps.push_back(p.fp);
            at += p.length;
        }
        if (!status[j].ok()) continue;
        if (jobs[j].tmp.has_parent_path()) {
            fs::create_directories(jobs[j].tmp.parent_path(), ec);
            if (ec) { fail(j, localIo("cannot create folder: " + ec.message())); continue; }
        }
        files[j].left = locs.size() + lates.size();
        files[j].preset = !reused[j].empty();
        files[j].done = reused[j].empty() ? std::vector<char>(recipe.pieces.size(), 0) : reused[j];
        hasLate[j] = !lates.empty();
        if (files[j].left == 0 && files[j].preset) {  // every piece came from the local file: finished at once
            completed.push_back(j);
            continue;
        }
        if (files[j].left == 0) {  // an empty file: made now, finished at once
            OFile empty(jobs[j].tmp, std::ios::binary | std::ios::trunc);
            if (!empty) { fail(j, localIo("cannot create " + jobs[j].tmp.string())); continue; }
            empty.close();
            completed.push_back(j);
            continue;
        }
        for (auto &l : locs) {
            Want &w = wanted[l.first.packKey][{l.first.offset, l.first.length}];
            w.fp = locFps[size_t(&l - locs.data())];
            w.dests.push_back(l.second);
        }
        for (const auto &late : lates) {
            const RecipePiece &p = recipe.pieces[late.first];
            LateWant &lw = unresolved[p.fp];
            lw.want.fp = p.fp;
            lw.stored = storedLength(crypto_, p.length);
            lw.want.dests.push_back(late.second);
        }
    }
    if (unresolved.empty()) discoverKeys.clear();

    // A piece after opening, checking, and writing (by a worker): whether it checked out.
    using PieceOut = Status;
    // This location of the piece is no good: it goes on the bad list, and a job
    // that has another location for the piece is run again.
    auto condemn = [&](const std::string &key, const Want &w, Status st) {
        const bool fresh = index_.markBad(w.fp, key);
        bool another = fresh && index_.contains(w.fp);
        if (!another)
            for (const PieceLocation &l : index_.locations(w.fp))
                if (triedBad_.count({w.fp, l.packKey}) == 0) another = true;  // a bad one not looked at yet
        for (const Dest &d : w.dests) {
            fail(d.job, st);
            if (another) retry[d.job] = true;
        }
    };
    // A piece that checked out is let into the index (this thread only); the files were written by the worker.
    auto settle = [&](const std::string &key, const Want &w, const PieceOut &po) {
        if (!po.ok()) return condemn(key, w, po);
        index_.clearBad(w.fp, key);
    };
    // The request itself failed: a missing pack is the pack's fault, anything else is not.
    std::atomic<bool> fatal{false};  // a failure that is not the pack's fault: the rest is not fetched
    auto failAll = [&](const std::string &key, const Want &w, const Status &st) {
        if (st.code == Status::NotFound || st.code == Status::Corrupt) return condemn(key, w, st);
        fatal = true;
        for (const Dest &d : w.dests) fail(d.job, st);
    };

    // The fetches: a whole pack, or one stretch of ranges that lie close. Made in the order of the first file
    // that wants each, so files finish steadily. Workers make the requests and open and check every piece of
    // what came back (decrypting and hashing, which is most of the work); this thread takes the finished fetches
    // in and does everything that changes state apart from the files: the index and the statuses. At most
    // `connections` replies are held (each is let go as soon as its pieces are written), however many fetches
    // wait in the pool.
    struct Fetch {
        const std::string *key;
        std::map<std::pair<uint64_t, uint32_t>, Want> *pieces;
        bool whole;
        std::map<std::pair<uint64_t, uint32_t>, Want>::iterator first, last;  // the pieces a range stretch covers
        uint64_t start, end;
        bool discover = false;  // a whole pack whose index is not known: `pieces` is not used
        size_t rank = 0;
        std::vector<size_t> touched;  // the jobs with pieces in it
        bool unknownSize = false;     // a whole pack whose size the plan does not know (no index read yet)
    };
    std::vector<Fetch> fetches;
    auto touchedBy = [](Fetch &f) {
        if (f.discover) return;
        for (auto at = f.first;; ++at) {
            for (const Dest &d : at->second.dests) f.touched.push_back(d.job);
            if (f.whole ? std::next(at) == f.last : at == f.last) break;
        }
        std::sort(f.touched.begin(), f.touched.end());
        f.touched.erase(std::unique(f.touched.begin(), f.touched.end()), f.touched.end());
        f.rank = f.touched.front();
    };
    // A pack whose index is known and that is mostly wanted: one request for the stretch from its first wanted
    // piece to its last, which leaves out the index and the trailer that were read already, so that no byte of
    // a pack is asked for twice. (A pack whose index is not known is fetched whole, with the index in it.)
    auto oneStretch = [&](const std::string &key, std::map<std::pair<uint64_t, uint32_t>, Want> &pieces) {
        uint64_t end = 0;
        for (auto &pw : pieces) end = std::max<uint64_t>(end, pw.first.first + pw.first.second);
        if (gPullWholeObjects.load()) {  // speed tool experiment: the whole object with a plain GET
            fetches.push_back({&key, &pieces, true, pieces.begin(), pieces.end(), 0, 0, false, 0, {}});
            return;
        }
        fetches.push_back({&key, &pieces, false, pieces.begin(), std::prev(pieces.end()), pieces.begin()->first.first, end, false, 0, {}});
    };
    for (auto &pk : wanted) {
        const std::string &key = pk.first;
        auto &pieces = pk.second;
        uint64_t total = 0;
        for (auto &pw : pieces) total += pw.first.second;
        const uint64_t size = index_.packSizeEstimate(key, crypto_ != nullptr);
        if (size != 0 && total * kWholePackShare >= size) {
            oneStretch(key, pieces);
            continue;
        }
        // Ranges, merged when they touch or lie within kRangeGap.
        const size_t first = fetches.size();
        auto it = pieces.begin();
        while (it != pieces.end()) {
            auto last = it;
            uint64_t start = it->first.first, end = start + it->first.second, taken = it->first.second;
            for (auto nx = std::next(it); nx != pieces.end() && nx->first.first <= end + kRangeGap; ++nx) {
                const uint64_t nend = std::max<uint64_t>(end, nx->first.first + nx->first.second);
                if (opt.wantedOnly && (taken + nx->first.second) * kWholePackShare < nend - start) break;
                end = nend;
                taken += nx->first.second;
                last = nx;
            }
            fetches.push_back({&key, &pieces, false, it, last, start, end, false, 0, {}});
            it = std::next(last);
        }
        // So many ranges that the bytes between them cost less than the requests: the whole pack, once.
        const uint64_t ranges = fetches.size() - first;
        if (!opt.wantedOnly && size != 0 && ranges > 1 && size - std::min(size, total) <= ranges * kRangeWorth) {
            fetches.erase(fetches.begin() + std::ptrdiff_t(first), fetches.end());
            oneStretch(key, pieces);
        }
    }
    for (Fetch &f : fetches) touchedBy(f);
    for (const std::string &k : discoverKeys) {
        fetches.push_back({&k, nullptr, true, {}, {}, 0, 0, true, 0, {}});
        fetches.back().rank = discoverRank[k];
    }
    std::stable_sort(fetches.begin(), fetches.end(), [](const Fetch &a, const Fetch &b) { return a.rank < b.rank; });
    // Replies in memory are bounded by what this pass really asks for: the largest fetch of the plan (the bytes of the
    // stretch or the pack as the index knows them) decides how many connections the budget allows. A pack whose index
    // is not known has no size the plan can know (a batch names a pack without its size): it is taken to be as big as
    // this computer's own packs can be, and never smaller, whatever replies have come (a small tail pack that replies
    // first says nothing about the rest); each reply bigger than the largest so far lowers the cap again. The count is
    // held at the one the pull started with until kUnknownRepliesToStep whole-pack replies of such packs have come in
    // this pull. The count the pull started with is never lowered.
    std::atomic<uint64_t> largestFetch{0};
    std::atomic<bool> holding{false};
    std::mutex capM;
    auto capForLargest = [&](uint64_t largest) { return std::min(pool->workers(), connectionsInBudget(largest, opt.memoryBudget)); };
    if (tuner) {
        uint64_t largest = 0;
        bool anyUnknown = false;
        for (Fetch &f : fetches) {
            uint64_t n = f.end - f.start;
            if (f.discover || f.whole) {
                n = f.discover ? 0 : index_.packSizeEstimate(*f.key, crypto_ != nullptr);
                if (n == 0) {
                    f.unknownSize = anyUnknown = true;
                    n = uint64_t(packTarget_) + kMaxPiece + kUnreadPackIndexAllowance;
                }
            }
            largest = std::max(largest, std::min<uint64_t>(n, kMaxPackObjectBytes));
        }
        largestFetch = largest;
        holding = anyUnknown && unknownReplies_.load() < kUnknownRepliesToStep;
        tuner->setPassCap(holding ? 0 : capForLargest(largest));  // (0: the count the pull started with)
    }
    // The count in use: the tuner's, and never more than the plan has fetches for (the start count always stands).
    auto connectionsNow = [&]() -> size_t {
        if (!tuner) return connections;
        return std::max<size_t>(1, std::min(tuner->current(), std::max<size_t>(fetches.size(), std::max<size_t>(1, opt.connections))));
    };
    // For the planner: how many fetches each file is spread over (a file in one fetch is made and finished
    // by one worker and never waits open), and how many of those are in flight or taken in.
    std::vector<uint32_t> spread(jobs.size(), 0), began(jobs.size(), 0), taken(jobs.size(), 0);
    for (const Fetch &f : fetches)
        for (size_t j : f.touched) ++spread[j];
    auto spans = [&](size_t j) { return spread[j] > 1 && !hasLate[j]; };

    auto request = [this](const Fetch &f) {
        if (f.whole && gPullWholeObjects.load()) return store_.get(*f.key);  // speed tool experiment
        return f.whole ? readWholePack(store_, *f.key) : store_.getRange(*f.key, f.start, f.end - f.start);
    };
    struct Box {
        Result<Bytes> got;
        std::vector<PieceOut> pieces;  // one per piece of the fetch, in the order the fetch lists them
        // A discovered pack: its index, and the pieces of it that are wanted, opened.
        Status indexStatus;
        std::vector<PackEntry> entries;
        std::vector<std::pair<Fingerprint, PieceOut>> found;
        bool skipped = false;  // a pause came before the request was made
        std::atomic<bool> fetchEnded{false};  // the fetch job is over (its reply may still be being opened)
        TransferPool::Ticket proc = 0;  // the busy thread opening the reply, when it is not the fetch thread
        bool hasProc = false;
        size_t bytes = 0;  // what the reply holds in memory until it is let go
    };
    // Writes one verified piece to everyone who wants it.
    // Takes one of the places for a file kept open, or says there is none. The count is raised only when a place is
    // really taken (a plain add that is turned away and taken back would show a thread's refusal as one more file
    // open to the peak, which then read one over the cap while no more than the cap were ever open).
    auto takeSlot = [&openNow, lastingCap]() {
        size_t seen = openNow.load();
        while (seen < lastingCap)
            if (openNow.compare_exchange_weak(seen, seen + 1)) return true;
        return false;
    };
    auto writeOut = [this, &files, &jobs, &writeNs, &syncNs, &openNow, &peakOpen, &rise, &doneM, &completed, &wake, lastingCap, transientOk, &transientM, &closeTemp, takeSlot](const Want &w, const uint8_t *bytes, size_t n) {
        using Tick = std::chrono::steady_clock;
        for (const Dest &d : w.dests) {
            JobFile &jf = files[d.job];
            bool finished = false, midway = false, transient = false;
            const auto from = Tick::now();
            std::unique_lock<std::mutex> shortOpen(transientM, std::defer_lock);
            {
                std::lock_guard<std::mutex> lock(jf.m);
                if (jf.dead) continue;
                if (!jf.f.is_open()) {
                    // The first piece makes the file. One that is not also its last leaves the file open and
                    // unfinished: only so many of those at once; a file over that is written one piece at a time,
                    // opened and closed for each, as is a file opened for its last piece, all through the one
                    // slot left over (with no room for that, a file that cannot take a place is held back for a
                    // later pass). So the files open never pass `maxOpen`.
                    const bool lasting = jf.left > 1;
                    bool slot = false;
                    if (transientOk && !lasting) {
                        transient = true;
                        shortOpen.lock();
                    } else if (!takeSlot()) {
                        if (probe_.slotRefused) probe_.slotRefused();
                        if (!transientOk) {
                            jf.dead = jf.held = true;
                            continue;
                        }
                        transient = true;
                        shortOpen.lock();
                    } else {
                        slot = true;
                    }
                    jf.f.open(jobs[d.job].tmp, std::ios::in | std::ios::out | std::ios::binary | (jf.preset ? std::ios::openmode() : std::ios::trunc));
                    if (!jf.f) {
                        if (slot) --openNow;
                        jf.dead = true;
                        jf.writeFailed = true;
                        continue;
                    }
                    if (probe_.tempOpened) probe_.tempOpened();
                    jf.counted = slot;
                    if (slot) rise(peakOpen, openNow.load());
                    if (transient) rise(peakOpen, openNow.load() + 1);
                    jf.preset = true;  // from now on it holds pieces: never emptied again
                }
                jf.f.seekp(std::streamoff(d.at));
                jf.f.write(reinterpret_cast<const char *>(bytes), std::streamsize(n));
                if (jf.f && d.piece < jf.done.size()) jf.done[d.piece] = 1;
                jf.unsynced += n;
                finished = --jf.left == 0;
                midway = !finished && jf.unsynced >= kSyncEvery;
                if (finished || midway) {
                    jf.f.flush();
                    jf.unsynced = 0;
                }
                if (!jf.f) jf.writeFailed = true;
                if (finished || transient) {
                    if (!jf.f) jf.writeFailed = true;
                    closeTemp(jf, jobs[d.job].tmp);
                    if (jf.counted) --openNow;
                    jf.counted = false;
                }
            }
            if (shortOpen.owns_lock()) shortOpen.unlock();
            writeNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Tick::now() - from).count());
            if (probe_.written) probe_.written();
            if ((finished || midway) && !jf.writeFailed && jobs[d.job].recipe->size >= kSyncAtLeast) {
                const auto s0 = Tick::now();
                const bool ok = syncFile(jobs[d.job].tmp);
                syncNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Tick::now() - s0).count());
                if (!ok) jf.syncFailed = true;
            }
            if (finished) {
                {
                    std::lock_guard<std::mutex> lock(doneM);
                    completed.push_back(d.job);
                }
                wake.notify();
            }
        }
    };
    // Runs on a worker (or on the caller with no workers): opens and checks one piece, and writes it.
    auto openOne = [this, writeOut](const uint8_t *data, size_t have, uint32_t stored, const Want &w, std::atomic<bool> *claim) -> PieceOut {
        if (have < stored) return Status::error(Status::Corrupt, "piece is cut short");
        Bytes scratch;
        const uint8_t *plain = nullptr;
        size_t plainSize = 0;
        Status st = openPiece(crypto_, data, stored, w.fp, scratch, &plain, &plainSize);
        if (probe_.opened) probe_.opened();
        if (!st.ok()) return st;
        if (claim && claim->exchange(true)) return st;  // another pack's copy was written already
        writeOut(w, crypto_ ? scratch.data() : plain, crypto_ ? scratch.size() : plainSize);
        return st;
    };
    // The reply's pieces opened, checked, and written (by one of the busy threads, as many as the budget allows).
    auto process = [this, openOne, &unresolved](const Fetch &f, Box &box) {
        try {
            const Bytes &raw = box.got.value;
            if (f.discover) {
                auto idx = parseWholePackIndex(raw, crypto_);
                box.indexStatus = idx.status;
                if (idx.ok()) {
                    box.entries = std::move(idx.value);
                    std::unordered_set<Fingerprint, FingerprintHash> opened;  // a pack listing a piece again costs nothing more
                    for (const PackEntry &e : box.entries) {
                        auto w = unresolved.find(e.fp);
                        if (w == unresolved.end() || w->second.stored != e.length || !opened.insert(e.fp).second) continue;
                        box.found.push_back({e.fp, openOne(raw.data() + e.offset, raw.size() - size_t(e.offset), e.length, w->second.want, &w->second.claimed)});
                    }
                }
            } else if (f.whole) {
                box.pieces.reserve(f.pieces->size());
                for (auto &pw : *f.pieces) {
                    const uint64_t off = pw.first.first;
                    if (off > raw.size()) { box.pieces.push_back(Status::error(Status::Corrupt, "piece is cut short")); continue; }
                    box.pieces.push_back(openOne(raw.data() + off, raw.size() - size_t(off), pw.first.second, pw.second, nullptr));
                }
            } else {
                for (auto at = f.first;; ++at) {
                    const uint64_t rel = at->first.first - f.start;
                    if (rel > raw.size()) box.pieces.push_back(Status::error(Status::Corrupt, "piece is cut short"));
                    else box.pieces.push_back(openOne(raw.data() + rel, raw.size() - size_t(rel), at->first.second, at->second, nullptr));
                    if (at == f.last) break;
                }
            }
        } catch (...) {
            box.pieces.clear();
            box.got.status = Status::error(Status::IoError, "a pack could not be fetched");
        }
        Bytes().swap(box.got.value);  // the reply is let go as soon as its pieces are written
    };
    // Memory: a fetch takes one of connections + 2 slots before it asks and gives it back when its reply is
    // written, so at most that many replies exist at once (the 2 are replies being opened while every connection is asking).
    const size_t startCount = connectionsNow();
    auto slots = std::make_shared<Gate>(startCount + 2);
    // With a tuner, the fetch threads outnumber the count in use: this holds the requests to the count.
    std::shared_ptr<Gate> fetchGate = tuner ? std::make_shared<Gate>(startCount) : nullptr;
    std::atomic<size_t> askedCount{0};
    std::mutex applyM;
    size_t applied = startCount;
    std::atomic<size_t> appliedNow{startCount};
    std::atomic<bool> trimWanted{false};  // the count went down: memory is given back once the replies of the old count are gone
    std::atomic<size_t> heldBytes{0};
    std::function<void()> topUpNow;  // set below: asks for fetches at once when the count has gone up
    // After a fetch has ended: puts a changed count into force (the places for replies and the requests at once).
    auto applyCount = [&] {
        if (probe_.applyingCount) probe_.applyingCount();
        size_t c;
        {
            std::lock_guard<std::mutex> lock(applyM);
            c = connectionsNow();  // read under the lock: a count read before it may be one that has been replaced meanwhile
            if (c == applied) return;
            if (c < applied) trimWanted = true;
            applied = c;
            appliedNow = c;
            slots->resize(c + 2);
            fetchGate->resize(c);
            // Under the lock, so two changes are reported in the order they were made (a report that overtook another
            // would leave the listener with the older count).
            if (probe_.connectionsChanged) probe_.connectionsChanged(c);
        }
        if (topUpNow) topUpNow();
    };
    TransferPool *processPool = pool ? opt.process : nullptr;
    // Runs on a fetch thread: the request (a wait, not work); then the reply goes to a busy thread (the process
    // pool, or this thread when there is none, under the gate) and this thread is free to ask again.
    auto fetchAndOpen = [this, request, process, gate, slots, fetchGate, tuner, &largestFetch, &holding, &capM, &capForLargest, &applyCount, &askedCount, &fetches, &heldBytes, &peakHeldBytes, &trimWanted, &appliedNow, processPool, &fetchNow, &heldNow, &busyNow, &peakFetching, &peakHeld, &peakBusy, &rise](const Fetch &f, std::shared_ptr<Box> box) {
        gGetReadyS = steadySeconds();  // for the speed tool's per-get records
        const Gate::Place place = slots->enter();
        if (!place.ok) {  // the pass is being abandoned
            box->got.status = Status::error(Status::IoError, "a pack could not be fetched");
            return;
        }
        if (probe_.replyHeld) probe_.replyHeld(place.taken, place.places);
        rise(peakHeld, ++heldNow);
        auto work = [=, &heldNow, &busyNow, &peakBusy, &rise, &heldBytes, &trimWanted, &appliedNow] {
            rise(peakBusy, ++busyNow);
            process(f, *box);
            --busyNow;
            heldBytes -= box->bytes;
            --heldNow;
            slots->leave();
            if (probe_.replyReleased) probe_.replyReleased();
            if (trimWanted.load() && heldNow.load() <= appliedNow.load() && trimWanted.exchange(false)) giveMemoryBack();
        };
        if (fetchGate && !fetchGate->enter().ok) {
            --heldNow;
            slots->leave();
            if (probe_.replyReleased) probe_.replyReleased();
            box->got.status = Status::error(Status::IoError, "a pack could not be fetched");
            return;
        }
        try {
            rise(peakFetching, ++fetchNow);
            box->got = request(f);
            --fetchNow;
        } catch (...) {
            --fetchNow;
            box->got.status = Status::error(Status::IoError, "a pack could not be fetched");
        }
        if (fetchGate) fetchGate->leave();
        if (tuner && box->got.ok()) {
            const uint64_t size = box->got.value.size();
            {
                std::lock_guard<std::mutex> lock(capM);
                const uint64_t before = largestFetch.load();
                bool changed = false;
                if (f.unknownSize && ++unknownReplies_ >= kUnknownRepliesToStep && holding.exchange(false)) changed = true;
                if (size > largestFetch.load()) largestFetch = size;  // a reply bigger than the plan thought
                if (changed || largestFetch.load() != before) tuner->setPassCap(holding ? 0 : capForLargest(largestFetch.load()));
            }
            tuner->completed(fetches.size() - std::min(fetches.size(), askedCount.load()));
            applyCount();
        }
        if (!box->got.ok()) {
            --heldNow;
            slots->leave();
            if (probe_.replyReleased) probe_.replyReleased();
            return;
        }
        box->bytes = box->got.value.size();
        rise(peakHeldBytes, heldBytes += box->bytes);
        if (processPool) {
            box->proc = processPool->submit(work);
            box->hasProc = true;
        } else {
            gate->enter();
            const double procFrom = steadySeconds();
            work();
            gGetInlineProcS += steadySeconds() - procFrom;
            gate->leave();
        }
    };
    // Pieces not fetched because of a pause: their files wait for the next call.
    auto markPaused = [&](const Fetch &f) {
        if (f.discover) return;  // its files are failed below, with the pieces it would have found
        for (auto at = f.first; at != f.pieces->end(); ++at) {
            for (const Dest &d : at->second.dests) fail(d.job, Status::error(Status::Paused, "paused"));
            if (!f.whole && at == f.last) break;
        }
    };
    Status discoverError;  // a pack that could not be fetched (not for being missing or damaged)

    // The planner: which fetch goes next. The first not yet asked for in the order of the files, unless it would
    // leave more than `maxOpen` files open and unfinished (as far as the plan knows); then the first that opens
    // none or few enough, which is a pack that completes open files. A fetch that cannot be held back (nothing
    // else is in flight) goes anyway; a piece that would open one more than the limit is then held back by
    // the writer, and its file is made in a later pass.
    std::vector<char> asked(fetches.size(), 0);
    size_t firstFree = 0, openPlanned = 0;
    auto nextFetch = [&](bool nothingFlying) -> size_t {
        while (firstFree < fetches.size() && asked[firstFree]) ++firstFree;
        size_t pick = fetches.size(), seen = 0;
        for (size_t i = firstFree; i < fetches.size() && seen < 512; ++i) {
            if (asked[i]) continue;
            ++seen;
            size_t added = 0;
            for (size_t j : fetches[i].touched)
                if (began[j] == 0 && spans(j)) ++added;
            if (openPlanned + added <= lastingCap) { pick = i; break; }
        }
        if (pick == fetches.size() && nothingFlying && firstFree < fetches.size()) pick = firstFree;
        if (pick == fetches.size()) return pick;
        asked[pick] = 1;
        ++askedCount;
        for (size_t j : fetches[pick].touched) {
            if (began[j]++ == 0 && spans(j)) ++openPlanned;
        }
        return pick;
    };
    struct Flying {
        TransferPool::Ticket ticket;
        std::shared_ptr<Box> box;
        size_t fetch;
    };
    // `flying` holds every fetch handed to the pool and not yet taken in; `pending` is how many of those have
    // not ended. Whoever ends a fetch (a pool thread) asks for the next one, so the pool stays full while the
    // calling thread is inside a hand-over or waiting for the oldest fetch. All of this is under `planM`.
    std::mutex planM;
    std::deque<Flying> flying;
    size_t pending = 0;
    std::atomic<bool> stopped{false}, closing{false};
    // handed to the pool and not ended: the running ones and as many waiting; and not taken in yet, ended or not (each
    // is a few bytes: its reply is let go)
    std::function<void()> topUp = [&] {
        std::lock_guard<std::mutex> lock(planM);
        while (pool && !stopped && !fatal && !closing && pending < connectionsNow() * 2 && flying.size() < connectionsNow() * 16) {
            if (pause_ && pause_->load()) { stopped = true; break; }
            const size_t i = nextFetch(flying.empty());
            if (i == fetches.size()) break;
            auto box = std::make_shared<Box>();
            const Fetch f = fetches[i];
            const std::atomic<bool> *pause = pause_;
            ++pending;
            auto ticket = pool->submit([box, f, fetchAndOpen, pause, &pending, &planM, &topUp, &wake] {
                Guard ended{[&] {
                    {
                        std::lock_guard<std::mutex> lock(planM);
                        --pending;
                    }
                    topUp();
                    box->fetchEnded = true;
                    wake.notify();
                }};
                if (pause && pause->load()) { box->skipped = true; return; }
                fetchAndOpen(f, box);
            });
            flying.push_back({ticket, std::move(box), i});
        }
    };
    // An exception (the caller's hand-over, say) leaves no fetch running for the locals that are about to go. It is declared
    // after topUp, which a fetch calls as it ends, so it runs (and waits for the fetches) before topUp is destroyed.
    Guard drain{[&] {
        if (std::uncaught_exceptions() <= unwinding) return;
        closing = true;
        slots->close();  // a fetch thread asleep for a place is let go: the replies that would free one are dropped below
        if (fetchGate) fetchGate->close();
        std::deque<Flying> rest;
        {
            std::lock_guard<std::mutex> lock(planM);
            rest.swap(flying);
        }
        for (auto &fl : rest) {
            pool->discard(fl.ticket);
            if (fl.box->hasProc) processPool->discard(fl.box->proc);
        }
    }};
    if (tuner) {
        tuner->begin();
        topUpNow = [&] { topUp(); };
    }
    std::vector<size_t> ready;
    auto collect = [&] {
        std::vector<size_t> done;
        {
            std::lock_guard<std::mutex> lock(doneM);
            done.swap(completed);
        }
        for (size_t j : done) {
            if (!status[j].ok()) continue;
            if (files[j].writeFailed) { fail(j, localIo("write failed: " + jobs[j].tmp.string())); continue; }
            if (files[j].syncFailed) { fail(j, io("cannot sync " + jobs[j].tmp.string())); continue; }
            // What is handed on is exactly as long as the recipe says: a longer file (a kept file that was changed
            // meanwhile) is cut, a shorter one is a failure.
            std::error_code se;
            const uint64_t have = fs::file_size(jobs[j].tmp, se);
            const uint64_t want = jobs[j].recipe->size;
            if (!se && have > want) fs::resize_file(jobs[j].tmp, want, se);
            if (se || have < want) { fail(j, localIo("write failed: " + jobs[j].tmp.string())); files[j].writeFailed = true; continue; }
            ready.push_back(j);
        }
    };
    auto deliver = [&](bool all) {
        collect();
        const size_t group = std::max<size_t>(1, opt.groupSize);
        // A pause hands over every file that is finished, whatever the group size: they are not fetched again.
        const bool paused = pause_ && pause_->load();
        while (onReady && !aborted && (ready.size() >= group || ((all || paused) && !ready.empty()))) {
            const size_t n = std::min(ready.size(), group);
            std::vector<size_t> part(ready.begin(), ready.begin() + std::ptrdiff_t(n));
            ready.erase(ready.begin(), ready.begin() + std::ptrdiff_t(n));
            for (size_t j : part) handed[j] = 1;
            if (!onReady(part)) closing = aborted = true;
        }
    };
    // Takes one fetch in: the index and the statuses.
    auto takeIn = [&](size_t fi, Box &box) {
        const Fetch &f = fetches[fi];
        {
            std::lock_guard<std::mutex> lock(planM);
            for (size_t j : f.touched)
                if (++taken[j] == spread[j] && spans(j)) --openPlanned;
        }
        if (box.skipped) {
            stopped = true;
            markPaused(f);
            return;
        }
        ++stats_.fetches;
        size_t k = 0;
        if (f.discover) {
            const std::string &key = *f.key;
            if (!box.got.ok()) {
                if (box.got.status.code == Status::NotFound || box.got.status.code == Status::Corrupt) index_.markUnreadable(key);
                else {
                    fatal = true;
                    if (discoverError.ok()) discoverError = box.got.status;
                }
                return;
            }
            if (!box.indexStatus.ok()) {
                index_.markUnreadable(key);
                return;
            }
            index_.addPackEntries(key, box.entries);
            for (auto &fo : box.found) {
                if (resolved.count(fo.first)) continue;
                settle(key, unresolved[fo.first].want, fo.second);
                if (fo.second.ok()) resolved.insert(fo.first);
            }
            return;
        }
        if (f.whole) {
            for (auto &pw : *f.pieces) {
                if (!box.got.ok()) failAll(*f.key, pw.second, box.got.status);
                else settle(*f.key, pw.second, box.pieces[k++]);
            }
            return;
        }
        for (auto at = f.first;; ++at) {
            if (!box.got.ok()) failAll(*f.key, at->second, box.got.status);
            else settle(*f.key, at->second, box.pieces[k++]);
            if (at == f.last) break;
        }
    };
    deliver(false);
    for (;;) {
        if (aborted) break;
        std::shared_ptr<Box> box;
        size_t fi = 0;
        if (pool) {
            topUp();
            Flying front;
            {
                std::lock_guard<std::mutex> lock(planM);
                if (flying.empty()) break;
                front = flying.front();  // the box stays in the queue until it has ended
            }
            const auto waitFrom = Clock::now();
            if (!pool->runsOnWait()) {
                // Until the oldest fetch has ended; but once a pause is set, the files that are finished are handed over
                // as they come, without waiting for fetches that are still going.
                for (;;) {
                    {
                        std::unique_lock<std::mutex> lock(wake.m);
                        wake.cv.wait(lock, [&] {
                            if (front.box->fetchEnded.load()) return true;
                            if (!(pause_ && pause_->load())) return false;
                            std::lock_guard<std::mutex> done(doneM);
                            return !completed.empty();
                        });
                    }
                    if (front.box->fetchEnded.load() || aborted) break;
                    deliver(true);
                }
            }
            pool->wait(front.ticket);
            if (front.box->hasProc) processPool->wait(front.box->proc);
            stats_.wait += std::chrono::duration<double>(Clock::now() - waitFrom).count();
            {
                std::lock_guard<std::mutex> lock(planM);
                flying.pop_front();
            }
            box = std::move(front.box);
            fi = front.fetch;
        } else {
            if (pause_ && pause_->load()) { stopped = true; break; }
            if (fatal) break;
            fi = nextFetch(true);
            if (fi == fetches.size()) break;
            box = std::make_shared<Box>();
            fetchAndOpen(fetches[fi], box);
        }
        takeIn(fi, *box);
        if (pool) topUp();  // the pool is kept busy through the hand-over below
        deliver(false);
    }
    // A stop (pause, a request that failed for a reason of its own, or the caller): what is in flight is taken
    // in, what was never asked for is not fetched.
    if (aborted) {
        closing = true;
        slots->close();
        if (fetchGate) fetchGate->close();
        std::deque<Flying> rest;
        {
            std::lock_guard<std::mutex> lock(planM);
            rest.swap(flying);
        }
        for (auto &fl : rest) {
            pool->discard(fl.ticket);
            if (fl.box->hasProc) processPool->discard(fl.box->proc);
        }
    } else {
        while (!flying.empty()) {
            pool->wait(flying.front().ticket);
            if (flying.front().box->hasProc) processPool->wait(flying.front().box->proc);
            takeIn(flying.front().fetch, *flying.front().box);
            flying.pop_front();
        }
    }
    for (size_t i = 0; i < fetches.size(); ++i)
        if (!asked[i]) markPaused(fetches[i]);
    deliver(true);
    // Pieces no discovered pack held: their files fail (a stop before the packs were read is a pause).
    for (auto &kv : unresolved) {
        if (resolved.count(kv.first)) continue;
        Status st = (stopped || fatal || aborted) && discoverError.ok() ? Status::error(Status::Paused, "paused")
                    : !discoverError.ok()                               ? discoverError
                                                                        : Status::error(Status::NotFound, "piece " + toHex(kv.first) + " is not in the index");
        for (const Dest &d : kv.second.want.dests) fail(d.job, st);
    }

    for (size_t j = 0; j < jobs.size(); ++j) {
        JobFile &jf = files[j];
        if (jf.f.is_open()) {
            if (!jf.f) jf.writeFailed = true;
            closeTemp(jf, jobs[j].tmp);
        }
        if (jf.held && jf.left != 0 && status[j].ok()) {
            retry[j] = true;
            status[j] = Status::error(Status::Unavailable, "too many files open at once");
        }
        if (jf.writeFailed) fail(j, localIo("write failed: " + jobs[j].tmp.string()));
        if (jf.syncFailed) fail(j, io("cannot sync " + jobs[j].tmp.string()));
        if (status[j].ok() && (jf.left != 0 || (onReady && !handed[j]))) status[j] = Status::error(Status::Paused, "paused");
        if (!status[j].ok()) {
            // What was written stays for the next pass (a job to run again), or for the caller (NotFound: a piece
            // it has still to locate); the rest is removed.
            const bool keep = jobs[j].kept && (retry[j] || status[j].code == Status::NotFound) && !jf.writeFailed && !jf.syncFailed &&
                              !jf.done.empty() && std::count(jf.done.begin(), jf.done.end(), char(1)) > 0 && fileFacts(jobs[j].tmp).kind == FileFacts::File;
            if (keep) {
                *jobs[j].kept = maskWithTag(jf.done, *jobs[j].recipe);
            } else {
                fs::remove(jobs[j].tmp, ec);
                if (jobs[j].kept) jobs[j].kept->clear();
            }
        }
    }
    stats_.write += double(writeNs.load()) / 1e9;
    stats_.sync += double(syncNs.load()) / 1e9;
    stats_.peakFetching = std::max(stats_.peakFetching, peakFetching.load());
    stats_.peakHeld = std::max(stats_.peakHeld, peakHeld.load());
    stats_.peakHeldBytes = std::max(stats_.peakHeldBytes, peakHeldBytes.load());
    if (tuner && tuner->peak() > opt.connections) giveMemoryBack();  // the pass went above the start count: its buffers are not kept
    stats_.peakBusy = std::max(stats_.peakBusy, peakBusy.load());
    stats_.peakOpen = std::max(stats_.peakOpen, peakOpen.load());
    return status;
}

}  // namespace jd
