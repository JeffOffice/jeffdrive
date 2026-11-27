// An in-memory bucket for tests that need speed, and a wrapper that counts
// the requests made through it.
#pragma once
#include <algorithm>
#include <map>
#include "store.h"

namespace jdtest {

class MemStore : public jd::ObjectStore {
public:
    jd::Status put(const std::string &key, const jd::Bytes &data) override {
        objects[key] = data;
        return jd::Status::good();
    }
    jd::Result<jd::Bytes> get(const std::string &key) override { return getRange(key, 0, UINT64_MAX); }
    jd::Result<jd::Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) override {
        jd::Result<jd::Bytes> r;
        auto it = objects.find(key);
        if (it == objects.end()) { r.status = jd::Status::error(jd::Status::NotFound, "no such object"); return r; }
        const jd::Bytes &o = it->second;
        if (offset >= o.size() || length == 0) return r;
        uint64_t n = std::min<uint64_t>(length, o.size() - offset);
        r.value.assign(o.begin() + offset, o.begin() + offset + n);
        return r;
    }
    jd::Result<jd::Tail> getTail(const std::string &key, uint64_t length) override {
        jd::Result<jd::Tail> r;
        auto it = objects.find(key);
        if (it == objects.end()) { r.status = jd::Status::error(jd::Status::NotFound, "no such object"); return r; }
        const jd::Bytes &o = it->second;
        uint64_t n = std::min<uint64_t>(length, o.size());
        r.value.objectSize = o.size();
        r.value.bytes.assign(o.end() - n, o.end());
        return r;
    }
    jd::Result<bool> exists(const std::string &key) override {
        jd::Result<bool> r;
        r.value = objects.count(key) != 0;
        return r;
    }
    jd::Result<std::vector<std::string>> list(const std::string &prefix, const std::string &startAfter,
                                              size_t limit) override {
        jd::Result<std::vector<std::string>> r;
        for (auto &kv : objects) {
            if (r.value.size() >= limit) break;
            if (kv.first.compare(0, prefix.size(), prefix) != 0) continue;
            if (!startAfter.empty() && kv.first <= startAfter) continue;
            r.value.push_back(kv.first);
        }
        return r;
    }
    jd::Status remove(const std::string &key) override {
        objects.erase(key);
        return jd::Status::good();
    }
    std::map<std::string, jd::Bytes> objects;
};

// Counts every request on its way to another store.
class CountingStore : public jd::ObjectStore {
public:
    explicit CountingStore(jd::ObjectStore &inner) : inner_(inner) {}
    int puts = 0, gets = 0, ranges = 0, tails = 0, lists = 0;
    uint64_t biggestRangeAsked = 0;  // the largest length any range request asked for
    jd::Status put(const std::string &k, const jd::Bytes &d) override { ++puts; return inner_.put(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { ++gets; return inner_.get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        ++ranges;
        biggestRangeAsked = std::max(biggestRangeAsked, l);
        return inner_.getRange(k, o, l);
    }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { ++tails; return inner_.getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override { return inner_.exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        ++lists;
        return inner_.list(p, a, n);
    }
    jd::Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    jd::ObjectStore &inner_;
};

}  // namespace jdtest
