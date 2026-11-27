#include "pieceindex.h"
#include "pack.h"

namespace jd {

bool PieceIndex::find(const Fingerprint &f, PieceLocation &out) const {
    auto it = pieces_.find(f);
    if (it == pieces_.end()) return false;
    out.packKey = packKeys_[it->second.pack];
    out.offset = it->second.offset;
    out.length = it->second.length;
    return true;
}

void PieceIndex::add(const Fingerprint &f, const std::string &packKey, uint64_t offset, uint32_t length) {
    if (pieces_.count(f)) return;
    auto id = packIds_.find(packKey);
    if (id == packIds_.end()) {
        id = packIds_.emplace(packKey, uint32_t(packKeys_.size())).first;
        packKeys_.push_back(packKey);
    }
    pieces_.emplace(f, Slot{offset, id->second, length});
}

void PieceIndex::clear() {
    pieces_.clear();
    packKeys_.clear();
    packIds_.clear();
}

Status PieceIndex::rebuild(ObjectStore &store, std::vector<std::string> *damaged) {
    clear();
    if (damaged) damaged->clear();
    std::string after;
    for (;;) {
        auto page = store.list(kPackPrefix, after, 1000);
        if (!page.ok()) { clear(); return page.status; }
        if (page.value.empty()) break;
        for (const std::string &key : page.value) {
            auto entries = readPackIndex(store, key);
            if (entries.status.code == Status::Corrupt) {
                if (damaged) damaged->push_back(key);
                continue;
            }
            if (!entries.ok()) { clear(); return entries.status; }
            for (const PackEntry &e : entries.value) add(e.fp, key, e.offset, e.length);
        }
        after = page.value.back();
    }
    return Status::good();
}

}  // namespace jd
