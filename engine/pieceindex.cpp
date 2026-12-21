#include "pieceindex.h"
#include <algorithm>
#include <cstring>
#include "gcguard.h"
#include "pack.h"

namespace jd {

PieceLocation PieceIndex::locationOf(const Slot &s) const {
    PieceLocation out;
    out.packKey = packKeys_[s.pack];
    out.offset = s.offset;
    out.length = s.length;
    return out;
}

std::vector<Fingerprint> PieceIndex::piecesInPack(const std::string &packKey) const {
    std::vector<Fingerprint> out;
    auto id = packIds_.find(packKey);
    if (id == packIds_.end()) return out;
    for (const auto &kv : pieces_)
        if (kv.second.pack == id->second) out.push_back(kv.first);
    for (const auto &kv : more_)
        for (const Slot &s : kv.second)
            if (s.pack == id->second) out.push_back(kv.first);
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
    changed_ = true;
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

uint64_t PieceIndex::packSizeEstimate(const std::string &packKey, bool sealed) const {
    auto id = packIds_.find(packKey);
    if (id == packIds_.end()) return 0;
    const PackFacts &pf = packFacts_[id->second];
    return pf.dataEnd + pf.entries * kPackEntrySize + (sealed ? kSealOverhead : 0) + kPackTrailerSize;
}

void PieceIndex::clear() {
    packFacts_.clear();
    pieces_.clear();
    more_.clear();
    packKeys_.clear();
    packIds_.clear();
    unreadable_.clear();
    changed_ = true;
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

Status PieceIndex::addPack(ObjectStore &store, const std::string &key, const DriveCrypto *crypto, bool *damaged) {
    if (damaged) *damaged = false;
    if (hasPack(key)) return Status::good();
    auto entries = readPackIndex(store, key, crypto);
    if (entries.status.code == Status::NotFound || entries.status.code == Status::Corrupt) {
        unreadable_.insert(key);
        changed_ = true;
        if (damaged) *damaged = true;
        return Status::good();
    }
    if (!entries.ok()) return entries.status;
    addPackEntries(key, entries.value);
    return Status::good();
}

void PieceIndex::addPackEntries(const std::string &key, const std::vector<PackEntry> &entries) {
    if (entries.empty()) markUnreadable(key);
    for (const PackEntry &e : entries) add(e.fp, key, e.offset, e.length);
}

void PieceIndex::adoptPack(const std::string &key, const std::vector<PackEntry> &entries) {
    if (unreadable_.erase(key) != 0) changed_ = true;
    addPackEntries(key, entries);
}

Status PieceIndex::adoptTrash(ObjectStore &store, const DriveCrypto *crypto, std::vector<std::string> *damaged, size_t *added) {
    if (added) *added = 0;
    std::string cursor;
    for (;;) {
        auto l = store.list(kTrashPrefix, cursor, 1000);
        if (!l.ok()) return l.status;
        if (l.value.empty()) return Status::good();
        for (const std::string &key : l.value) {
            if (key.back() == '/' || hasPack(key)) continue;
            auto entries = readPackIndex(store, key, crypto);
            if (entries.status.code == Status::NotFound) continue;
            if (entries.status.code == Status::Corrupt || (entries.ok() && entries.value.empty())) {
                unreadable_.insert(key);
                if (damaged) damaged->push_back(key);
                continue;
            }
            if (!entries.ok()) return entries.status;
            addPackEntries(key, entries.value);
            if (added) ++*added;
        }
        cursor = l.value.back();
    }
}

void PieceIndex::markUnreadable(const std::string &key) {
    unreadable_.insert(key);
    changed_ = true;
}

namespace {
const char kIndexMagic[8] = {'J', 'D', 'P', 'I', 'D', 'X', 0x01, '\n'};
void p32(Bytes &o, uint32_t v) { for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i))); }
void p64(Bytes &o, uint64_t v) { for (int i = 0; i < 8; ++i) o.push_back(uint8_t(v >> (8 * i))); }
}  // namespace

Bytes PieceIndex::save() const {
    std::vector<std::vector<PackEntry>> byPack(packKeys_.size());
    auto put = [&](const Fingerprint &f, const Slot &s) { byPack[s.pack].push_back({f, s.offset, s.length}); };
    for (const auto &kv : pieces_) put(kv.first, kv.second);
    for (const auto &kv : more_)
        for (const Slot &s : kv.second) put(kv.first, s);
    Bytes o(kIndexMagic, kIndexMagic + 8);
    uint64_t count = 0;
    for (size_t i = 0; i < packKeys_.size(); ++i) {
        Fingerprint name;
        if (packNameOfKey(packKeys_[i], name)) ++count;
    }
    p64(o, count);
    for (size_t i = 0; i < packKeys_.size(); ++i) {
        Fingerprint name;
        if (!packNameOfKey(packKeys_[i], name)) continue;
        o.insert(o.end(), name.begin(), name.end());
        p32(o, uint32_t(byPack[i].size()));
        for (const PackEntry &e : byPack[i]) {
            o.insert(o.end(), e.fp.begin(), e.fp.end());
            p64(o, e.offset);
            p32(o, e.length);
        }
    }
    uint64_t bad = 0;
    for (const std::string &k : unreadable_) { Fingerprint n; if (packNameOfKey(k, n)) ++bad; }
    p64(o, bad);
    for (const std::string &k : unreadable_) {
        Fingerprint n;
        if (packNameOfKey(k, n)) o.insert(o.end(), n.begin(), n.end());
    }
    const Fingerprint sum = fingerprint(o.data(), o.size());
    o.insert(o.end(), sum.begin(), sum.end());
    return o;
}

bool PieceIndex::load(const Bytes &raw) {
    clear();
    changed_ = false;
    auto fail = [&]() { clear(); changed_ = false; return false; };
    if (raw.size() < 8 + 8 + 8 + 32 || std::memcmp(raw.data(), kIndexMagic, 8) != 0) return fail();
    const size_t body = raw.size() - 32;
    const Fingerprint sum = fingerprint(raw.data(), body);
    if (std::memcmp(sum.data(), raw.data() + body, 32) != 0) return fail();
    size_t at = 8;
    auto left = [&]() { return body - at; };
    auto u32 = [&]() { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(raw[at + size_t(i)]) << (8 * i); at += 4; return v; };
    auto u64 = [&]() { uint64_t v = 0; for (int i = 0; i < 8; ++i) v |= uint64_t(raw[at + size_t(i)]) << (8 * i); at += 8; return v; };
    uint64_t packs = u64();
    for (uint64_t p = 0; p < packs; ++p) {
        if (left() < 36) return fail();
        Fingerprint name;
        std::memcpy(name.data(), &raw[at], 32);
        at += 32;
        const std::string key = packKeyOfName(name);
        const uint32_t n = u32();
        if (n > left() / kPackEntrySize) return fail();
        for (uint32_t i = 0; i < n; ++i) {
            Fingerprint f;
            std::memcpy(f.data(), &raw[at], 32);
            at += 32;
            const uint64_t off = u64();
            const uint32_t len = u32();
            add(f, key, off, len);
        }
    }
    if (left() < 8) return fail();
    const uint64_t bad = u64();
    if (bad > left() / 32) return fail();
    for (uint64_t i = 0; i < bad; ++i) {
        Fingerprint name;
        std::memcpy(name.data(), &raw[at], 32);
        at += 32;
        unreadable_.insert(packKeyOfName(name));
    }
    if (left() != 0) return fail();
    changed_ = false;
    return true;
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
