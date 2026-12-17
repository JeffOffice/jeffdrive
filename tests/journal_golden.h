// Batches whose encoded bytes are pinned by the golden test in journal_test.cpp: the bytes were made by the
// encoder as it was before version 4, so a version 3 batch (and a version 2 one) must keep encoding to exactly them.
// Each batch names its version: a writer now writes 5, and a golden batch that says nothing would move with it.
#pragma once
#include <vector>
#include "journal.h"

namespace jdgolden {

inline jd::Recipe recipe(uint8_t seed, int pieces) {
    jd::Recipe r;
    for (int i = 0; i < pieces; ++i) {
        jd::Fingerprint f{};
        f.fill(uint8_t(seed + i));
        r.pieces.push_back({f, uint32_t(1000 + i)});
        r.size += 1000 + uint64_t(i);
    }
    return r;
}

inline jd::DeviceId id(uint8_t n) {
    jd::DeviceId d{};
    d[0] = n;
    d[15] = uint8_t(n * 7 + 1);
    return d;
}

inline jd::Change change(jd::Change::Kind k, const std::string &path) {
    jd::Change c;
    c.kind = k;
    c.path = path;
    return c;
}

inline std::vector<jd::Batch> batches() {
    using namespace jd;
    std::vector<Batch> out;
    VersionId base;
    base.device = id(2);
    base.sequence = 4;
    base.index = 5;
    {  // version 3: every kind of change, replaces, marks, a pack name
        Batch b;
        b.version = 3;
        b.device = id(1);
        b.deviceName = "Jeff's laptop \xC3\xA9";
        b.sequence = 3;
        b.lamport = 9;
        b.timeMs = 1700000000000LL;
        Change p = change(Change::Put, "docs/a.txt");
        p.base = base;
        p.recipe = recipe(1, 2);
        p.mtimeMs = 1700000000124LL;
        p.executable = true;
        p.marks = 0xF1;
        p.replaces = {base, VersionId{id(3), 7, 1}};
        Change d = change(Change::Delete, "old/b.txt");
        d.base = base;
        d.marks = 2;
        Change empty = change(Change::Put, "z");
        b.changes = {p, d, change(Change::Folder, "empty/dir"), empty};
        Fingerprint pk{};
        pk.fill(0x5A);
        b.packs = {pk};
        out.push_back(b);
    }
    {  // version 2: no marks, no replaces
        Batch b;
        b.version = 2;
        b.device = id(4);
        b.deviceName = "old";
        b.sequence = 1;
        b.lamport = 1;
        b.timeMs = 5;
        Change p = change(Change::Put, "a/b");
        p.recipe = recipe(9, 3);
        p.mtimeMs = -77;
        b.changes = {p, change(Change::Delete, "gone")};
        out.push_back(b);
    }
    {  // version 3, one folder, nothing announced
        Batch b;
        b.version = 3;
        b.device = id(5);
        b.deviceName = "A";
        b.sequence = 999;
        b.lamport = 4000;
        b.timeMs = 1;
        b.changes = {change(Change::Folder, "only")};
        out.push_back(b);
    }
    return out;
}

}  // namespace jdgolden
