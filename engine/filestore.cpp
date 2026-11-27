#include "filestore.h"
#include <atomic>
#include <fstream>
#include "platform.h"

namespace jd {
namespace fs = std::filesystem;

namespace {
constexpr size_t kReadChunk = 1024 * 1024;

Status io(const std::string &what) { return Status::error(Status::IoError, what); }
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

}  // namespace jd
