#include "pieceindex.h"
#include <algorithm>
#include "pack.h"

namespace jd {

PieceLocation PieceIndex::locationOf(const Slot &s) const {
    PieceLocation out;
    out.packKey = packKeys_[s.pack];
    out.offset = s.offset;
    out.length = s.length;
    return out;
}

std::vector<PieceLocation> PieceIndex::locations(const Fingerprint &f) const {
    std::vector<PieceLocation> good, bad;
    auto it = pieces_.find(f);
    if (it == pieces_.end()) return good;
    auto take = [&](const Slot &s) {
        PieceLocation l = locationOf(s);
        (isBad(f, l.packKey) ? bad : good).push_back(std::move(l));
    };
    take(it->second);
    auto more = more_.find(f);
    if (more != more_.end())
        for (const Slot &s : more->second) take(s);
    good.insert(good.end(), bad.begin(), bad.end());
    return good;
}

bool PieceIndex::find(const Fingerprint &f, PieceLocation &out) const {
    auto it = pieces_.find(f);
    if (it == pieces_.end()) return false;
    if (bad_.empty()) {  // the usual case: one lookup
        out = locationOf(it->second);
        return true;
    }
    for (const PieceLocation &l : locations(f))
        if (!isBad(f, l.packKey)) {
            out = l;
            return true;
        }
    return false;
}

bool PieceIndex::contains(const Fingerprint &f) const {
    if (pieces_.count(f) == 0) return false;
    if (bad_.empty()) return true;
    PieceLocation unused;
    return find(f, unused);
}

bool PieceIndex::markBad(const Fingerprint &f, const std::string &packKey) {
    if (!bad_.insert({packKey, f}).second) return false;
    badChanged_ = true;
    return true;
}

void PieceIndex::clearBad(const Fingerprint &f, const std::string &packKey) {
    if (bad_.erase({packKey, f}) != 0) badChanged_ = true;
}

void PieceIndex::add(const Fingerprint &f, const std::string &packKey, uint64_t offset, uint32_t length, bool justWritten) {
    if (justWritten) clearBad(f, packKey);
    auto id = packIds_.find(packKey);
    if (id == packIds_.end()) {
        id = packIds_.emplace(packKey, uint32_t(packKeys_.size())).first;
        packKeys_.push_back(packKey);
        packFacts_.emplace_back();
    }
    const Slot slot{offset, id->second, length};
    auto first = pieces_.find(f);
    if (first != pieces_.end()) {
        if (first->second.pack == slot.pack) return;  // this pack is already known to hold it
        auto &more = more_[f];
        for (const Slot &s : more)
            if (s.pack == slot.pack) return;
        more.push_back(slot);
    } else {
        pieces_.emplace(f, slot);
    }
    PackFacts &pf = packFacts_[id->second];
    pf.dataEnd = std::max<uint64_t>(pf.dataEnd, offset + length);
    ++pf.entries;
}

uint64_t PieceIndex::packSizeEstimate(const std::string &packKey) const {
    auto id = packIds_.find(packKey);
    if (id == packIds_.end()) return 0;
    const PackFacts &pf = packFacts_[id->second];
    return pf.dataEnd + pf.entries * kPackEntrySize + kPackTrailerSize;
}

void PieceIndex::clear() {
    packFacts_.clear();
    pieces_.clear();
    more_.clear();
    packKeys_.clear();
    packIds_.clear();
    unreadable_.clear();
}

Status PieceIndex::rebuild(ObjectStore &store, std::vector<std::string> *damaged, const DriveCrypto *crypto, std::vector<std::string> *unknownKey) {
    clear();
    if (damaged) damaged->clear();
    if (unknownKey) unknownKey->clear();
    Status st = scanPacks(store, false, damaged, crypto, unknownKey);
    if (!st.ok()) clear();
    return st;
}

Status PieceIndex::addNewPacks(ObjectStore &store, std::vector<std::string> *damaged, const DriveCrypto *crypto, std::vector<std::string> *unknownKey) {
    if (damaged) damaged->clear();
    if (unknownKey) unknownKey->clear();
    return scanPacks(store, true, damaged, crypto, unknownKey);
}

Status PieceIndex::scanPacks(ObjectStore &store, bool onlyNew, std::vector<std::string> *damaged, const DriveCrypto *crypto, std::vector<std::string> *unknownKey) {
    constexpr size_t kPage = 1000;
    std::string after;
    for (;;) {
        auto page = store.list(kPackPrefix, after, kPage);
        if (!page.ok()) return page.status;
        for (const std::string &key : page.value) {
            if (onlyNew && (packIds_.count(key) || unreadable_.count(key))) continue;
            auto entries = readPackIndex(store, key, crypto);
            if (entries.status.code == Status::Corrupt) {
                if (unknownKey && isUnknownKey(entries.status)) unknownKey->push_back(key);
                else if (damaged) damaged->push_back(key);
                unreadable_.insert(key);
                continue;
            }
            if (!entries.ok()) return entries.status;
            if (entries.value.empty()) unreadable_.insert(key);
            for (const PackEntry &e : entries.value) add(e.fp, key, e.offset, e.length);
        }
        if (page.value.size() < kPage) break;  // a short page is the last: no list for "nothing more"
        after = page.value.back();
    }
    return Status::good();
}

}  // namespace jd
