#include "filestore.h"
#include <deque>
#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <tuple>
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

namespace {
constexpr size_t kReadChunk = 1024 * 1024;

Status io(const std::string &what) { return Status::error(Status::IoError, what); }
Status localIo(const std::string &what) { return Status::error(Status::LocalIo, what); }
}  // namespace

FileStore::FileStore(ObjectStore &store, PieceIndex &index, size_t packTarget, const DriveCrypto *crypto, TransferPool *pool)
    : store_(store), index_(index), crypto_(crypto), pool_(pool), writer_(store, index, packTarget, crypto, pool),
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
    std::ifstream in(path, std::ios::binary);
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
    std::ifstream in(path, std::ios::binary);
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
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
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
        fs::rename(tmp, outPath, ec);
        if (ec) result = io("cannot move into place: " + ec.message());
    }
    if (!result.ok()) fs::remove(tmp, ec);
    return result;
}

namespace {
constexpr uint64_t kRangeGap = 64 * 1024;  // ranges this close are fetched as one
constexpr size_t kWholePackShare = 3;      // whole pack when wanted * 3 > its size

struct Dest {
    size_t job;
    uint64_t at;  // offset in the file being rebuilt
};
struct Want {
    Fingerprint fp;
    std::vector<Dest> dests;
};
}  // namespace

// A piece that fails to verify goes on the bad list and the job is run again
// with the next location, if the piece has one. Each pass adds at least one
// location to the list, so this ends.
std::vector<Status> FileStore::restoreMany(const std::vector<RestoreJob> &jobs) {
    triedBad_.clear();
    std::vector<Status> status(jobs.size());
    std::vector<size_t> todo(jobs.size());
    for (size_t i = 0; i < todo.size(); ++i) todo[i] = i;
    while (!todo.empty()) {
        std::vector<RestoreJob> sub;
        for (size_t i : todo) sub.push_back(jobs[i]);
        std::vector<bool> retry;
        std::vector<Status> got = restoreManyPass(sub, retry);
        std::vector<size_t> next;
        for (size_t k = 0; k < todo.size(); ++k) {
            status[todo[k]] = got[k];
            if (!got[k].ok() && retry[k]) next.push_back(todo[k]);
        }
        todo = std::move(next);
    }
    return status;
}

std::vector<Status> FileStore::restoreManyPass(const std::vector<RestoreJob> &jobs, std::vector<bool> &retry) {
    retry.assign(jobs.size(), false);
    std::vector<Status> status(jobs.size());
    std::vector<std::fstream> files(jobs.size());
    // pack -> (offset, length) -> who wants that piece
    std::map<std::string, std::map<std::pair<uint64_t, uint32_t>, Want>> wanted;
    auto fail = [&](size_t j, Status st) {
        if (status[j].ok()) status[j] = std::move(st);
    };
    std::error_code ec;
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
        for (const RecipePiece &p : recipe.pieces) {
            PieceLocation where;
            if (!index_.find(p.fp, where)) {
                // Every location is on the bad list: a look at each, once, which clears the mark of a
                // pack that has healed (written again under its own name).
                const std::vector<PieceLocation> any = index_.locations(p.fp);
                if (any.empty()) {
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
            locs.push_back({where, Dest{j, at}});
            at += p.length;
        }
        if (!status[j].ok()) continue;
        if (jobs[j].tmp.has_parent_path()) {
            fs::create_directories(jobs[j].tmp.parent_path(), ec);
            if (ec) { fail(j, localIo("cannot create folder: " + ec.message())); continue; }
        }
        files[j].open(jobs[j].tmp, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
        if (!files[j]) { fail(j, localIo("cannot create " + jobs[j].tmp.string())); continue; }
        for (auto &l : locs) {
            Want &w = wanted[l.first.packKey][{l.first.offset, l.first.length}];
            w.fp = recipe.pieces[size_t(&l - locs.data())].fp;
            w.dests.push_back(l.second);
        }
    }

    // Writes one piece, already in memory, to everyone who wants it.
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
    auto deliver = [&](const std::string &key, const std::pair<uint64_t, uint32_t> &loc, const Want &w, const uint8_t *data, size_t have) {
        if (have < loc.second) return condemn(key, w, Status::error(Status::Corrupt, "piece is cut short"));
        Bytes scratch;
        const uint8_t *plain = nullptr;
        size_t plainSize = 0;
        Status opened = openPiece(crypto_, data, loc.second, w.fp, scratch, &plain, &plainSize);
        if (!opened.ok()) return condemn(key, w, opened);
        index_.clearBad(w.fp, key);
        for (const Dest &d : w.dests) {
            if (!status[d.job].ok()) continue;
            std::fstream &f = files[d.job];
            f.seekp(std::streamoff(d.at));
            f.write(reinterpret_cast<const char *>(plain), std::streamsize(plainSize));
            if (!f) fail(d.job, localIo("write failed: " + jobs[d.job].tmp.string()));
        }
    };
    // The request itself failed: a missing pack is the pack's fault, anything else is not.
    auto failAll = [&](const std::string &key, const Want &w, const Status &st) {
        if (st.code == Status::NotFound || st.code == Status::Corrupt) return condemn(key, w, st);
        for (const Dest &d : w.dests) fail(d.job, st);
    };

    // The fetches, in the order the packs come: a whole pack, or one stretch of ranges that lie close.
    // Workers make the requests (at most a worker's worth in memory at once); this thread checks every
    // piece and writes it, in the same order as ever, so what lands on disk does not depend on who was quick.
    struct Fetch {
        const std::string *key;
        std::map<std::pair<uint64_t, uint32_t>, Want> *pieces;
        bool whole;
        std::map<std::pair<uint64_t, uint32_t>, Want>::iterator first, last;  // the pieces a range stretch covers
        uint64_t start, end;
    };
    std::vector<Fetch> fetches;
    for (auto &pk : wanted) {
        const std::string &key = pk.first;
        auto &pieces = pk.second;
        uint64_t total = 0;
        for (auto &pw : pieces) total += pw.first.second;
        const uint64_t size = index_.packSizeEstimate(key);
        if (size != 0 && total * kWholePackShare > size) {
            fetches.push_back({&key, &pieces, true, pieces.begin(), pieces.end(), 0, 0});
            continue;
        }
        // Ranges, merged when they touch or lie within kRangeGap.
        auto it = pieces.begin();
        while (it != pieces.end()) {
            auto last = it;
            uint64_t start = it->first.first, end = start + it->first.second;
            for (auto nx = std::next(it); nx != pieces.end() && nx->first.first <= end + kRangeGap; ++nx) {
                end = std::max<uint64_t>(end, nx->first.first + nx->first.second);
                last = nx;
            }
            fetches.push_back({&key, &pieces, false, it, last, start, end});
            it = std::next(last);
        }
    }
    auto request = [this](const Fetch &f) {
        return f.whole ? readWholePack(store_, *f.key) : store_.getRange(*f.key, f.start, f.end - f.start);
    };
    struct Box {
        Result<Bytes> got;
    };
    // Pieces not fetched because of a pause: their files wait for the next call.
    auto markPaused = [&](const Fetch &f) {
        for (auto at = f.first; at != f.pieces->end(); ++at) {
            for (const Dest &d : at->second.dests) fail(d.job, Status::error(Status::Paused, "paused"));
            if (!f.whole && at == f.last) break;
        }
    };
    std::deque<std::pair<TransferPool::Ticket, std::shared_ptr<Box>>> flying;
    size_t next = 0;
    const size_t window = pool_ ? pool_->workers() : 0;
    bool stopped = false;
    auto launch = [&] {
        while (pool_ && !stopped && flying.size() < window && next < fetches.size()) {
            if (pause_ && pause_->load()) { stopped = true; break; }
            auto box = std::make_shared<Box>();
            const Fetch f = fetches[next++];
            auto ticket = pool_->submit([box, f, request] {
                try { box->got = request(f); }
                catch (...) { box->got.status = Status::error(Status::IoError, "a pack could not be fetched"); }
            });
            flying.push_back({ticket, std::move(box)});
        }
    };
    for (size_t done = 0; done < fetches.size(); ++done) {
        Result<Bytes> got;
        const Fetch &f = fetches[done];
        if (pool_) {
            launch();
            if (flying.empty()) {  // paused: the rest is not fetched
                for (size_t k = done; k < fetches.size(); ++k) markPaused(fetches[k]);
                break;
            }
            pool_->wait(flying.front().first);
            got = std::move(flying.front().second->got);
            flying.pop_front();
        } else {
            if (pause_ && pause_->load()) {
                for (size_t k = done; k < fetches.size(); ++k) markPaused(fetches[k]);
                break;
            }
            got = request(f);
        }
        if (f.whole) {
            for (auto &pw : *f.pieces) {
                if (!got.ok()) { failAll(*f.key, pw.second, got.status); continue; }
                const uint64_t off = pw.first.first;
                if (off > got.value.size()) { condemn(*f.key, pw.second, Status::error(Status::Corrupt, "piece is cut short")); continue; }
                deliver(*f.key, pw.first, pw.second, got.value.data() + off, got.value.size() - size_t(off));
            }
            continue;
        }
        for (auto at = f.first;; ++at) {
            if (!got.ok()) failAll(*f.key, at->second, got.status);
            else {
                const uint64_t rel = at->first.first - f.start;
                if (rel > got.value.size()) condemn(*f.key, at->second, Status::error(Status::Corrupt, "piece is cut short"));
                else deliver(*f.key, at->first, at->second, got.value.data() + rel, got.value.size() - size_t(rel));
            }
            if (at == f.last) break;
        }
    }
    for (auto &f : flying) pool_->discard(f.first);

    for (size_t j = 0; j < jobs.size(); ++j) {
        if (files[j].is_open()) {
            files[j].flush();
            if (!files[j]) fail(j, localIo("write failed: " + jobs[j].tmp.string()));
            files[j].close();
        }
        if (!status[j].ok()) fs::remove(jobs[j].tmp, ec);
    }
    return status;
}

}  // namespace jd
