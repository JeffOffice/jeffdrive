// Three computers on one bucket, each behind its own request counter, for the
// tests and the ledger that are about what asking "anything new?" costs.
#pragma once
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include "device.h"
#include "memstore.h"
#include "platform.h"

namespace jdtest {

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
            jd::Device::Options o;
            o.reserveBytes = 1 << 20;
            o.packTarget = 64 << 10;  // many packs: a pack index rebuilt whole shows in the count
            o.displayName = "pc" + std::to_string(i);
            c.dev.reset(new jd::Device(*c.store, c.root, c.state, o));
        }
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

}  // namespace jdtest
