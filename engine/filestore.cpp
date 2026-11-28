#include "filestore.h"
#include <deque>
#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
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
constexpr uint64_t kRangeGap = 256 * 1024;  // ranges this close are fetched as one
// What one request is worth in bytes: about what a hosted service moves while a request waits (0.25 s at 40 MB/s is
// 10 MB). A pack wanted in several ranges, whose unwanted bytes are fewer than this for each range, comes whole.
constexpr uint64_t kRangeWorth = 8 * 1024 * 1024;

struct Dest {
    size_t job;
    uint64_t at;  // offset in the file being rebuilt
};
struct Want {
    Fingerprint fp;
    std::vector<Dest> dests;
};
// A piece no known pack holds yet, wanted from the packs that are to be fetched whole and read for their index.
struct LateWant {
    Want want;
    uint32_t stored = 0;  // its length as a pack holds it
};
}  // namespace

// A piece that fails to verify goes on the bad list and the job is run again
// with the next location, if the piece has one. Each pass adds at least one
// location to the list, so this ends.
std::vector<Status> FileStore::restoreMany(const std::vector<RestoreJob> &jobs, const std::set<std::string> &wholeFirst) {
    triedBad_.clear();
    std::vector<Status> status(jobs.size());
    std::vector<size_t> todo(jobs.size());
    for (size_t i = 0; i < todo.size(); ++i) todo[i] = i;
    while (!todo.empty()) {
        std::vector<RestoreJob> sub;
        for (size_t i : todo) sub.push_back(jobs[i]);
        std::vector<bool> retry;
        std::vector<Status> got = restoreManyPass(sub, wholeFirst, retry);
        std::vector<size_t> next;
        for (size_t k = 0; k < todo.size(); ++k) {
            status[todo[k]] = got[k];
            if (!got[k].ok() && retry[k]) next.push_back(todo[k]);
        }
        todo = std::move(next);
    }
    return status;
}

std::vector<Status> FileStore::restoreManyPass(const std::vector<RestoreJob> &jobs, const std::set<std::string> &wholeFirst, std::vector<bool> &retry) {
    retry.assign(jobs.size(), false);
    std::vector<Status> status(jobs.size());
    std::vector<std::fstream> files(jobs.size());
    // Packs named for a whole fetch whose index is not known: each is read once, for its index and its pieces.
    std::vector<std::string> discoverKeys;
    for (const std::string &k : wholeFirst)
        if (!index_.hasPack(k)) discoverKeys.push_back(k);
    std::unordered_map<Fingerprint, LateWant, FingerprintHash> unresolved;
    std::unordered_set<Fingerprint, FingerprintHash> resolved;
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
        std::vector<std::pair<size_t, Dest>> lates;  // (piece number, where) of pieces to be found in a discovered pack
        for (const RecipePiece &p : recipe.pieces) {
            PieceLocation where;
            if (!index_.find(p.fp, where)) {
                // Every location is on the bad list: a look at each, once, which clears the mark of a
                // pack that has healed (written again under its own name).
                const std::vector<PieceLocation> any = index_.locations(p.fp);
                if (any.empty()) {
                    if (!discoverKeys.empty()) {
                        lates.push_back({size_t(&p - recipe.pieces.data()), Dest{j, at}});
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
        for (const auto &late : lates) {
            const RecipePiece &p = recipe.pieces[late.first];
            LateWant &lw = unresolved[p.fp];
            lw.want.fp = p.fp;
            lw.stored = storedLength(crypto_, p.length);
            lw.want.dests.push_back(late.second);
        }
    }
    if (unresolved.empty()) discoverKeys.clear();

    // A piece after opening: its plain bytes (in `scratch` on an encrypted drive, else inside the fetched reply).
    struct PieceOut {
        Status st;
        Bytes scratch;
        const uint8_t *plain = nullptr;
        size_t plainSize = 0;
    };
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
    // One piece, opened and checked (by a worker, or by this thread when there are no workers): written to
    // everyone who wants it. Only this thread touches the files, the index, and the statuses.
    auto apply = [&](const std::string &key, const Want &w, PieceOut &po) {
        if (!po.st.ok()) return condemn(key, w, po.st);
        index_.clearBad(w.fp, key);
        // (a vector that grew may have copied `scratch`: its own data() is the safe address on an encrypted drive)
        const uint8_t *plain = crypto_ ? po.scratch.data() : po.plain;
        const size_t plainSize = crypto_ ? po.scratch.size() : po.plainSize;
        for (const Dest &d : w.dests) {
            if (!status[d.job].ok()) continue;
            std::fstream &f = files[d.job];
            f.seekp(std::streamoff(d.at));
            f.write(reinterpret_cast<const char *>(plain), std::streamsize(plainSize));
            if (probe_.written) probe_.written();
            if (!f) fail(d.job, localIo("write failed: " + jobs[d.job].tmp.string()));
        }
    };
    // The request itself failed: a missing pack is the pack's fault, anything else is not.
    auto failAll = [&](const std::string &key, const Want &w, const Status &st) {
        if (st.code == Status::NotFound || st.code == Status::Corrupt) return condemn(key, w, st);
        for (const Dest &d : w.dests) fail(d.job, st);
    };

    // The fetches, in the order the packs come: a whole pack, or one stretch of ranges that lie close.
    // Workers make the requests and open and check every piece of what came back (decrypting and hashing,
    // which is most of the work); this thread takes the finished fetches in the order they were asked for
    // and does everything that changes state: the files (one writer), the index, the statuses. So what lands
    // on disk does not depend on who was quick. At most `window` (the workers) fetches are asked for and not yet
    // taken in, so memory holds at most that many packs (or ranges), each as it came and, on an encrypted
    // drive, again opened; the raw copy is let go as soon as its pieces are open.
    struct Fetch {
        const std::string *key;
        std::map<std::pair<uint64_t, uint32_t>, Want> *pieces;
        bool whole;
        std::map<std::pair<uint64_t, uint32_t>, Want>::iterator first, last;  // the pieces a range stretch covers
        uint64_t start, end;
        bool discover = false;  // a whole pack whose index is not known: `pieces` is not used
    };
    std::vector<Fetch> fetches;
    for (auto &pk : wanted) {
        const std::string &key = pk.first;
        auto &pieces = pk.second;
        uint64_t total = 0;
        for (auto &pw : pieces) total += pw.first.second;
        const uint64_t size = index_.packSizeEstimate(key);
        if (size != 0 && total * kWholePackShare >= size) {
            fetches.push_back({&key, &pieces, true, pieces.begin(), pieces.end(), 0, 0});
            continue;
        }
        // Ranges, merged when they touch or lie within kRangeGap.
        const size_t first = fetches.size();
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
        // So many ranges that the bytes between them cost less than the requests: the whole pack, once.
        const uint64_t ranges = fetches.size() - first;
        if (size != 0 && ranges > 1 && size - std::min(size, total) <= ranges * kRangeWorth) {
            fetches.erase(fetches.begin() + std::ptrdiff_t(first), fetches.end());
            fetches.push_back({&key, &pieces, true, pieces.begin(), pieces.end(), 0, 0});
        }
    }
    for (const std::string &k : discoverKeys) fetches.push_back({&k, nullptr, true, {}, {}, 0, 0, true});
    auto request = [this](const Fetch &f) {
        return f.whole ? readWholePack(store_, *f.key) : store_.getRange(*f.key, f.start, f.end - f.start);
    };
    struct Box {
        Result<Bytes> got;
        std::vector<PieceOut> pieces;  // one per piece of the fetch, in the order the fetch lists them
        // A discovered pack: its index, and the pieces of it that are wanted, opened.
        Status indexStatus;
        std::vector<PackEntry> entries;
        std::vector<std::pair<Fingerprint, PieceOut>> found;
    };
    auto openOne = [this](const uint8_t *data, size_t have, uint32_t stored, const Fingerprint &fp) {
        PieceOut po;
        if (have < stored) { po.st = Status::error(Status::Corrupt, "piece is cut short"); return po; }
        po.st = openPiece(crypto_, data, stored, fp, po.scratch, &po.plain, &po.plainSize);
        if (probe_.opened) probe_.opened();
        return po;
    };
    // Runs on a worker: the request, then every piece of the reply opened and checked.
    auto fetchAndOpen = [this, request, openOne, &unresolved](const Fetch &f, Box &box) {
        try {
            box.got = request(f);
            if (!box.got.ok()) return;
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
                        box.found.push_back({e.fp, openOne(raw.data() + e.offset, raw.size() - size_t(e.offset), e.length, e.fp)});
                    }
                }
                if (crypto_) Bytes().swap(box.got.value);
            } else if (f.whole) {
                box.pieces.reserve(f.pieces->size());
                for (auto &pw : *f.pieces) {
                    const uint64_t off = pw.first.first;
                    if (off > raw.size()) { PieceOut po; po.st = Status::error(Status::Corrupt, "piece is cut short"); box.pieces.push_back(std::move(po)); continue; }
                    box.pieces.push_back(openOne(raw.data() + off, raw.size() - size_t(off), pw.first.second, pw.second.fp));
                }
            } else {
                for (auto at = f.first;; ++at) {
                    const uint64_t rel = at->first.first - f.start;
                    if (rel > raw.size()) { PieceOut po; po.st = Status::error(Status::Corrupt, "piece is cut short"); box.pieces.push_back(std::move(po)); }
                    else box.pieces.push_back(openOne(raw.data() + rel, raw.size() - size_t(rel), at->first.second, at->second.fp));
                    if (at == f.last) break;
                }
            }
            if (crypto_) Bytes().swap(box.got.value);  // the opened copies are what is written; unencrypted pieces point into it
        } catch (...) {
            box.pieces.clear();
            box.got.status = Status::error(Status::IoError, "a pack could not be fetched");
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
    std::deque<std::pair<TransferPool::Ticket, std::shared_ptr<Box>>> flying;  // never more than `window`
    size_t next = 0;
    const size_t window = pool_ ? pool_->workers() : 0;
    bool stopped = false;
    auto launch = [&] {
        while (pool_ && !stopped && flying.size() < window && next < fetches.size()) {
            if (pause_ && pause_->load()) { stopped = true; break; }
            auto box = std::make_shared<Box>();
            const Fetch f = fetches[next++];
            auto ticket = pool_->submit([box, f, fetchAndOpen] { fetchAndOpen(f, *box); });
            flying.push_back({ticket, std::move(box)});
        }
    };
    for (size_t done = 0; done < fetches.size(); ++done) {
        std::shared_ptr<Box> box;
        const Fetch &f = fetches[done];
        if (pool_) {
            launch();
            if (flying.empty()) {  // paused: the rest is not fetched
                for (size_t k = done; k < fetches.size(); ++k) markPaused(fetches[k]);
                break;
            }
            pool_->wait(flying.front().first);
            box = std::move(flying.front().second);
            flying.pop_front();
        } else {
            if (pause_ && pause_->load()) {
                stopped = true;
                for (size_t k = done; k < fetches.size(); ++k) markPaused(fetches[k]);
                break;
            }
            box = std::make_shared<Box>();
            fetchAndOpen(f, *box);
        }
        size_t k = 0;
        if (f.discover) {
            const std::string &key = *f.key;
            if (!box->got.ok()) {
                if (box->got.status.code == Status::NotFound || box->got.status.code == Status::Corrupt) index_.markUnreadable(key);
                else if (discoverError.ok()) discoverError = box->got.status;
                continue;
            }
            if (!box->indexStatus.ok()) {
                index_.markUnreadable(key);
                continue;
            }
            index_.addPackEntries(key, box->entries);
            for (auto &fo : box->found) {
                if (resolved.count(fo.first)) continue;
                apply(key, unresolved[fo.first].want, fo.second);
                if (fo.second.st.ok()) resolved.insert(fo.first);
            }
            continue;
        }
        if (f.whole) {
            for (auto &pw : *f.pieces) {
                if (!box->got.ok()) failAll(*f.key, pw.second, box->got.status);
                else apply(*f.key, pw.second, box->pieces[k++]);
            }
            continue;
        }
        for (auto at = f.first;; ++at) {
            if (!box->got.ok()) failAll(*f.key, at->second, box->got.status);
            else apply(*f.key, at->second, box->pieces[k++]);
            if (at == f.last) break;
        }
    }
    for (auto &f : flying) pool_->discard(f.first);
    // Pieces no discovered pack held: their files fail (a stop before the packs were read is a pause).
    for (auto &kv : unresolved) {
        if (resolved.count(kv.first)) continue;
        Status st = stopped ? Status::error(Status::Paused, "paused")
                            : !discoverError.ok() ? discoverError
                                                  : Status::error(Status::NotFound, "piece " + toHex(kv.first) + " is not in the index");
        for (const Dest &d : kv.second.want.dests) fail(d.job, st);
    }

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
