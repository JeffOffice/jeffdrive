#include "filestore.h"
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

FileStore::FileStore(ObjectStore &store, PieceIndex &index, size_t packTarget)
    : store_(store), index_(index), writer_(store, index, packTarget),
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

Result<Recipe> cutRecipe(const fs::path &path) {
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
    Cutter cutter([&out](const uint8_t *d, size_t n) {
        out.pieces.push_back(RecipePiece{fingerprint(d, n), uint32_t(n)});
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
            PieceLocation where;
            if (!index_.find(p.fp, where)) {
                result = Status::error(Status::NotFound, "piece " + toHex(p.fp) + " is not in the index");
                break;
            }
            if (where.length != p.length) {
                result = Status::error(Status::Corrupt, "index and recipe disagree on a piece's length");
                break;
            }
            auto bytes = readPiece(store_, where, p.fp);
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

std::vector<Status> FileStore::restoreMany(const std::vector<RestoreJob> &jobs) {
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
                fail(j, Status::error(Status::NotFound, "piece " + toHex(p.fp) + " is not in the index"));
                break;
            }
            if (where.length != p.length) {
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
    auto deliver = [&](const std::pair<uint64_t, uint32_t> &loc, const Want &w, const uint8_t *data, size_t have) {
        if (have < loc.second) {
            for (const Dest &d : w.dests) fail(d.job, Status::error(Status::Corrupt, "piece is cut short"));
            return;
        }
        if (fingerprint(data, loc.second) != w.fp) {
            for (const Dest &d : w.dests) fail(d.job, Status::error(Status::Corrupt, "piece does not match its fingerprint"));
            return;
        }
        for (const Dest &d : w.dests) {
            if (!status[d.job].ok()) continue;
            std::fstream &f = files[d.job];
            f.seekp(std::streamoff(d.at));
            f.write(reinterpret_cast<const char *>(data), std::streamsize(loc.second));
            if (!f) fail(d.job, localIo("write failed: " + jobs[d.job].tmp.string()));
        }
    };
    auto failAll = [&](const Want &w, const Status &st) {
        for (const Dest &d : w.dests) fail(d.job, st);
    };

    for (auto &pk : wanted) {
        const std::string &key = pk.first;
        auto &pieces = pk.second;
        uint64_t total = 0;
        for (auto &pw : pieces) total += pw.first.second;
        const uint64_t size = index_.packSizeEstimate(key);
        if (size != 0 && total * kWholePackShare > size) {
            auto got = store_.get(key);
            for (auto &pw : pieces) {
                if (!got.ok()) { failAll(pw.second, got.status); continue; }
                const uint64_t off = pw.first.first;
                if (off > got.value.size()) { failAll(pw.second, Status::error(Status::Corrupt, "piece is cut short")); continue; }
                deliver(pw.first, pw.second, got.value.data() + off, got.value.size() - size_t(off));
            }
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
            auto got = store_.getRange(key, start, end - start);
            for (auto at = it;; ++at) {
                if (!got.ok()) failAll(at->second, got.status);
                else {
                    const uint64_t rel = at->first.first - start;
                    if (rel > got.value.size()) failAll(at->second, Status::error(Status::Corrupt, "piece is cut short"));
                    else deliver(at->first, at->second, got.value.data() + rel, got.value.size() - size_t(rel));
                }
                if (at == last) break;
            }
            it = std::next(last);
        }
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
