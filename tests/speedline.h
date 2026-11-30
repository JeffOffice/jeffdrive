// The raw line of drivebucket --speed: N objects of one size moved by `workers` threads, each object made
// from its index (so nothing holds the whole payload) and checked on the way back by its length and a sum.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "putprobe.h"
#include "store.h"
#include "transferpool.h"

namespace jdspeed {

struct RawSet {
    std::vector<uint64_t> sums;  // one per object, filled by the put
    uint64_t totalBytes = 0, objectBytes = 0;
    size_t count() const { return size_t((totalBytes + objectBytes - 1) / objectBytes); }
    uint64_t sizeOf(size_t i) const { return std::min<uint64_t>(objectBytes, totalBytes - uint64_t(i) * objectBytes); }
};

// The workers a device gets from the tool's --workers (0: the engine's own default for `cores`, kept between 1 and 16 as
// the pool keeps it), and the connections a publish then uses: the cutting thread is one of the busy threads, so
// cuttingWindow() of them, and one when that is none (the caller sends each pack itself). The raw lines are run with
// these numbers, so the percentages compare like with like.
inline int engineWorkers(int workers, unsigned cores) {
    return std::min(jd::kMaxTransfers, std::max(jd::kMinTransfers, workers > 0 ? workers : jd::defaultTransfers(cores)));
}
inline int publishConnections(int workers, unsigned cores) {
    return int(std::max<size_t>(1, jd::cuttingWindow(size_t(engineWorkers(workers, cores)), cores)));
}

inline std::string rawKey(size_t i) { return "rawline/" + std::to_string(i); }

// Deterministic from (index, size): a splitmix64 stream, cheap enough not to colour the line's own time.
inline jd::Bytes rawObject(size_t index, size_t size) {
    jd::Bytes b(size);
    uint64_t x = 0x9E3779B97F4A7C15ull * (uint64_t(index) + 1);
    for (size_t i = 0; i < size; i += 8) {
        uint64_t z = (x += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        z ^= z >> 31;
        for (size_t k = 0; k < 8 && i + k < size; ++k) b[i + k] = uint8_t(z >> (8 * k));
    }
    return b;
}

inline uint64_t rawSum(const jd::Bytes &b) {
    uint64_t h = 1469598103934665603ull ^ b.size();
    size_t i = 0;
    for (; i + 8 <= b.size(); i += 8) {
        uint64_t v = 0;
        for (int k = 0; k < 8; ++k) v |= uint64_t(b[i + size_t(k)]) << (8 * k);
        h = (h ^ v) * 1099511628211ull;
        h ^= h >> 29;
    }
    for (; i < b.size(); ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

// `workers` threads take the next object each. Returns the seconds from the first request to the last answer
// (object making and checking included, and cheap), or a negative number with `err` set.
template <class Work>
double rawRun(size_t count, int workers, std::string &err, Work work) {
    const auto t0 = std::chrono::steady_clock::now();
    std::atomic<size_t> next{0};
    std::mutex m;
    std::vector<std::thread> threads;
    for (int w = 0; w < std::max(1, workers); ++w)
        threads.emplace_back([&] {
            for (;;) {
                const size_t i = next++;
                if (i >= count) return;
                std::string e = work(i);
                if (!e.empty()) { std::lock_guard<std::mutex> lock(m); if (err.empty()) err = e; }
            }
        });
    for (auto &th : threads) th.join();
    return err.empty() ? std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() : -1.0;
}

inline double rawPutSet(jd::ObjectStore &s, RawSet &set, int workers, int delayMs, std::string &err) {
    set.sums.assign(set.count(), 0);
    return rawRun(set.count(), workers, err, [&](size_t i) -> std::string {
        const double readyS = jd::steadySeconds();  // for the speed tool's records: the object is wanted from here
        if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        jd::Bytes b = rawObject(i, size_t(set.sizeOf(i)));
        set.sums[i] = rawSum(b);
        jd::gPutReadyS = readyS;
        jd::Status st = s.put(rawKey(i), b);
        jd::gPutReadyS = 0;
        return st.ok() ? std::string() : st.message;
    });
}

inline double rawGetSet(jd::ObjectStore &s, const RawSet &set, int workers, int delayMs, std::string &err) {
    return rawRun(set.count(), workers, err, [&](size_t i) -> std::string {
        if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        auto r = s.get(rawKey(i));
        if (!r.ok()) return r.status.message;
        if (r.value.size() != set.sizeOf(i)) return "a raw object came back with the wrong length";
        if (rawSum(r.value) != set.sums[i]) return "a raw object came back changed";
        return std::string();
    });
}

inline void rawRemoveSet(jd::ObjectStore &s, const RawSet &set) {
    for (size_t i = 0; i < set.count(); ++i) s.remove(rawKey(i));
}

}  // namespace jdspeed
