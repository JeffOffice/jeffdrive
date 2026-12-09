// Three computers on one bucket, each behind its own request counter, for the
// tests and the ledger that are about what asking "anything new?" costs.
#pragma once
#include <filesystem>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include "device.h"
#include "memstore.h"
#include "platform.h"

namespace jdtest {

// How many batches before a rig's computers write a drive checkpoint: never, unless a test lowers it.
inline uint64_t idleCheckpointBatches = ~0ull;

inline jd::Bytes idleBytes(uint64_t seed, size_t n) {
    jd::Bytes b(n);
    uint64_t x = seed * 6364136223846793005ull + 1442695040888963407ull;
    for (size_t i = 0; i < n; ++i) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        b[i] = uint8_t(x >> 33);
    }
    return b;
}

inline void idleWrite(const std::filesystem::path &p, const jd::Bytes &b) {
    static int counter = 0;
    std::filesystem::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    jd::setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

struct IdleComputer {
    std::filesystem::path root, state;
    std::unique_ptr<CountingStore> store;
    std::unique_ptr<jd::Device> dev;
};

struct IdleRig {
    std::filesystem::path base;
    MemStore mem;
    std::vector<IdleComputer> pcs;
    IdleRig(const std::string &name, int n, jd::ObjectStore *through = nullptr) {
        base = std::filesystem::path(JD_TEST_TMP) / name;
        std::error_code ec;
        std::filesystem::remove_all(base, ec);
        pcs.resize(size_t(n));
        for (int i = 0; i < n; ++i) {
            IdleComputer &c = pcs[size_t(i)];
            c.root = base / ("pc" + std::to_string(i)) / "folder";
            c.state = base / ("pc" + std::to_string(i)) / "state";
            std::filesystem::create_directories(c.root);
            c.store.reset(new CountingStore(through ? *through : static_cast<jd::ObjectStore &>(mem)));
            c.dev.reset(new jd::Device(*c.store, c.root, c.state, options(i)));
        }
    }
    static jd::Device::Options options(int i) {
        jd::Device::Options o;
        o.reserveBytes = 1 << 20;
        o.packTarget = 64 << 10;  // many packs: a pack index rebuilt whole shows in the count
        o.displayName = "pc" + std::to_string(i);
        o.checkpointEveryBatches = idleCheckpointBatches;
        o.checkpointEveryMs = 0;
        return o;
    }
    // The program stops and starts again: a new Device on the same folder, state folder, and bucket.
    void restart(int i) {
        IdleComputer &c = pcs[size_t(i)];
        c.dev.reset();
        c.dev.reset(new jd::Device(*c.store, c.root, c.state, options(i)));
    }
    struct Same { bool equal = true; };
    // Whether computer `i` has exactly the files of computer 0 or 1 (whichever is not `i`), content and all.
    Same sameFilesAsOthers(int i) {
        Same s;
        const int other = i == 0 ? 1 : 0;
        auto list = [](const std::filesystem::path &root) {
            std::map<std::string, std::string> m;
            std::error_code ec;
            for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end; it.increment(ec)) {
                if (!it->is_regular_file()) continue;
                std::ifstream in(it->path(), std::ios::binary);
                m[std::filesystem::relative(it->path(), root).generic_string()] =
                    std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            return m;
        };
        pcs[size_t(other)].dev->pull();
        s.equal = list(pcs[size_t(i)].root) == list(pcs[size_t(other)].root);
        return s;
    }
    // The state folder is lost too (a new computer in the same folder, or a wiped state).
    void newComputerIn(int i, const std::string &name) {
        IdleComputer &c = pcs[size_t(i)];
        c.dev.reset();
        c.root = base / name / "folder";
        c.state = base / name / "state";
        std::filesystem::create_directories(c.root);
        c.dev.reset(new jd::Device(*c.store, c.root, c.state, options(i)));
    }
    ~IdleRig() {
        pcs.clear();
        std::error_code ec;
        std::filesystem::remove_all(base, ec);
    }
    // `files` small files in folders of 50 on computer `i`.
    void fill(int i, int files, uint64_t seed) {
        for (int f = 0; f < files; ++f)
            idleWrite(pcs[size_t(i)].root / ("d" + std::to_string(f / 50)) / ("f" + std::to_string(seed) + "_" + std::to_string(f)),
                      idleBytes(seed * 100000 + uint64_t(f), 300 + size_t(f % 7) * 200));
    }
};


// A long-lived drive of three computers: `batches` journal batches in all, and a pack for every fifth batch
// (the others only remove a file, which makes a batch and no pack). Everything is read by everyone at the end.
inline void buildLongDrive(IdleRig &r, int batches) {
    std::vector<std::vector<std::string>> made(3);
    for (int i = 0; i < batches; ++i) {
        const size_t pc = size_t(i % 3);
        auto &mine = made[pc];
        // A computer that deletes its last file is asked about it (an empty folder is not a deletion): each keeps one file.
        if (i < 3) idleWrite(r.pcs[pc].root / "keep.txt", idleBytes(uint64_t(i) + 9000, 300));
        if (i % 5 != 0 && mine.empty()) {
            std::filesystem::create_directories(r.pcs[pc].root / ("e" + std::to_string(i)));  // a folder record, no pack
        } else if (i % 5 == 0) {
            const std::string rel = "d" + std::to_string(pc) + "/b" + std::to_string(i);
            idleWrite(r.pcs[pc].root / rel, idleBytes(uint64_t(i) + 5000, 900));
            mine.push_back(rel);
        } else {
            std::filesystem::remove(r.pcs[pc].root / mine.back());
            mine.pop_back();
        }
        auto p = r.pcs[pc].dev->publish();
        if (!p.ok()) { std::printf("buildLongDrive: publish failed: %s\n", p.status.message.c_str()); return; }
    }
    for (auto &c : r.pcs) c.dev->pull();
}

// Fifty small files at once on computer `i`, enough to fill about five packs.
inline void fillFifty(IdleRig &r, int i, uint64_t seed) {
    for (int f = 0; f < 50; ++f)
        idleWrite(r.pcs[size_t(i)].root / "fifty" / ("f" + std::to_string(seed) + "_" + std::to_string(f)),
                  idleBytes(seed * 1000 + uint64_t(f), 6600));
}

inline size_t packsInBucket(const MemStore &m) {
    size_t n = 0;
    for (const auto &kv : m.objects)
        if (kv.first.compare(0, 6, "packs/") == 0) ++n;
    return n;
}

}  // namespace jdtest
