// An in-memory bucket for tests that need speed, and a wrapper that counts
// the requests made through it.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include "store.h"

namespace jdtest {

// Every request holds one lock, so a device's workers may call it at the same time.
// Tests read `objects` directly only while no request is running.
class MemStore : public jd::ObjectStore {
public:
    jd::Status put(const std::string &key, const jd::Bytes &data) override {
        std::lock_guard<std::mutex> lock(m_);
        objects[key] = data;
        stamp(key);
        return jd::Status::good();
    }
    jd::Status putIfAbsent(const std::string &key, const jd::Bytes &data) override {
        std::lock_guard<std::mutex> lock(m_);
        if (objects.count(key)) return jd::Status::error(jd::Status::Exists, "object exists");
        objects[key] = data;
        stamp(key);
        return jd::Status::good();
    }
    jd::Result<jd::Bytes> get(const std::string &key) override { return getRange(key, 0, UINT64_MAX); }
    jd::Result<jd::Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) override {
        std::lock_guard<std::mutex> lock(m_);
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
        std::lock_guard<std::mutex> lock(m_);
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
        std::lock_guard<std::mutex> lock(m_);
        jd::Result<bool> r;
        r.value = objects.count(key) != 0;
        return r;
    }
    jd::Result<std::vector<std::string>> list(const std::string &prefix, const std::string &startAfter,
                                              size_t limit) override {
        std::lock_guard<std::mutex> lock(m_);
        jd::Result<std::vector<std::string>> r;
        for (auto &kv : objects) {
            if (r.value.size() >= limit) break;
            if (kv.first.compare(0, prefix.size(), prefix) != 0) continue;
            if (!startAfter.empty() && kv.first <= startAfter) continue;
            r.value.push_back(kv.first);
        }
        return r;
    }
    // The LastModified of each key: what a test set (setModified), else the moment of the put by `modifiedClock`
    // (none: serviceClock, then this computer's). An object a test put straight into `objects` has none: kNoTime.
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &prefix, const std::string &startAfter,
                                                        size_t limit) override {
        std::lock_guard<std::mutex> lock(m_);
        jd::Result<std::vector<jd::ListedObject>> r;
        for (auto &kv : objects) {
            if (r.value.size() >= limit) break;
            if (kv.first.compare(0, prefix.size(), prefix) != 0) continue;
            if (!startAfter.empty() && kv.first <= startAfter) continue;
            auto t = modified.find(kv.first);
            r.value.push_back({kv.first, t == modified.end() || listsNoTimes ? jd::kNoTime : t->second});
        }
        return r;
    }
    void setModified(const std::string &key, int64_t seconds) {
        std::lock_guard<std::mutex> lock(m_);
        modified[key] = seconds;
    }
    std::function<int64_t()> modifiedClock;
    bool listsNoTimes = false;   // a store that lists no LastModified (listTimed gives kNoTime for every key)
    std::map<std::string, int64_t> modified;
    jd::Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) override {
        std::lock_guard<std::mutex> lock(m_);
        jd::Result<std::vector<std::string>> r;
        std::vector<std::string> keys;
        for (auto &kv : objects) keys.push_back(kv.first);
        r.value = jd::foldersIn(prefix, keys, limit);
        return r;
    }
    jd::Status remove(const std::string &key) override {
        std::lock_guard<std::mutex> lock(m_);
        objects.erase(key);
        modified.erase(key);
        return jd::Status::good();
    }
    // The service's clock, which a test sets (none: this computer's); serviceClockFails: the time is not known.
    jd::Result<int64_t> serviceTime() override {
        if (serviceClockFails) {
            jd::Result<int64_t> r;
            r.status = jd::Status::error(jd::Status::Unavailable, "no service time");
            return r;
        }
        if (!serviceClock) return jd::ObjectStore::serviceTime();
        jd::Result<int64_t> r;
        r.value = serviceClock();
        return r;
    }
    std::function<int64_t()> serviceClock;
    bool serviceClockFails = false;
    std::map<std::string, jd::Bytes> objects;

private:
    void stamp(const std::string &key) {
        modified[key] = modifiedClock ? modifiedClock() : serviceClock ? serviceClock()
                        : int64_t(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }
    std::mutex m_;
};

// Requests by the class a service prices them in: a list costs about ten
// times a get, and a range or tail is a get. Bytes are in and out of the store.
struct RequestCounts {
    uint64_t list = 0, get = 0, range = 0, head = 0, put = 0, del = 0;
    uint64_t bytesIn = 0, bytesOut = 0;
    uint64_t total() const { return list + get + range + head + put + del; }
    RequestCounts &operator+=(const RequestCounts &o) {
        list += o.list; get += o.get; range += o.range; head += o.head; put += o.put; del += o.del;
        bytesIn += o.bytesIn; bytesOut += o.bytesOut;
        return *this;
    }
    RequestCounts operator-(const RequestCounts &o) const {
        RequestCounts r;
        r.list = list - o.list; r.get = get - o.get; r.range = range - o.range; r.head = head - o.head;
        r.put = put - o.put; r.del = del - o.del; r.bytesIn = bytesIn - o.bytesIn; r.bytesOut = bytesOut - o.bytesOut;
        return r;
    }
    bool operator==(const RequestCounts &o) const {
        return list == o.list && get == o.get && range == o.range && head == o.head && put == o.put &&
               del == o.del && bytesIn == o.bytesIn && bytesOut == o.bytesOut;
    }
    std::string text() const {
        return "list " + std::to_string(list) + ", get " + std::to_string(get) + ", range/tail " + std::to_string(range) +
               ", head " + std::to_string(head) + ", put " + std::to_string(put) + ", delete " + std::to_string(del) +
               "; bytes in " + std::to_string(bytesIn) + ", out " + std::to_string(bytesOut);
    }
};

// Counts every request on its way to another store.
class CountingStore : public jd::ObjectStore {
public:
    explicit CountingStore(jd::ObjectStore &inner) : inner_(inner) {}
    // Counters are atomic and `asked` is locked, because a device's workers call it together.
    std::atomic<int> puts{0}, gets{0}, ranges{0}, tails{0}, lists{0}, existsCalls{0}, removes{0};
    int total() const { return puts + gets + ranges + tails + lists + existsCalls + removes; }
    std::atomic<uint64_t> bytesPut{0};  // bytes sent by put and putIfAbsent
    std::map<std::string, int> asked;  // (read when no request runs) how many get, range, tail, and exists requests each key got
    RequestCounts counts() const {
        RequestCounts c;
        c.list = lists; c.get = gets; c.range = ranges + tails; c.head = existsCalls; c.put = puts; c.del = removes;
        c.bytesIn = bytesGot; c.bytesOut = bytesPut;
        return c;
    }
    std::atomic<uint64_t> biggestRangeAsked{0};  // the largest length any range request asked for
    std::atomic<uint64_t> bytesGot{0};           // bytes that came back from get, getRange, and getTail
    jd::Status put(const std::string &k, const jd::Bytes &d) override { ++puts; bytesPut += d.size(); return inner_.put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override {
        ++puts;
        bytesPut += d.size();
        return inner_.putIfAbsent(k, d);
    }
    jd::Result<jd::Bytes> get(const std::string &k) override {
        ++gets;
        note(k);
        auto r = inner_.get(k);
        bytesGot += r.value.size();
        return r;
    }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        ++ranges;
        note(k);
        { uint64_t seen = biggestRangeAsked; while (seen < l && !biggestRangeAsked.compare_exchange_weak(seen, l)) {} }
        auto r = inner_.getRange(k, o, l);
        bytesGot += r.value.size();
        return r;
    }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override {
        ++tails;
        note(k);
        auto r = inner_.getTail(k, l);
        bytesGot += r.value.bytes.size();
        return r;
    }
    jd::Result<bool> exists(const std::string &k) override { ++existsCalls; note(k); return inner_.exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        ++lists;
        return inner_.list(p, a, n);
    }
    jd::Result<std::vector<jd::ListedObject>> listTimed(const std::string &p, const std::string &a, size_t n) override {
        ++lists;
        return inner_.listTimed(p, a, n);
    }
    jd::Status copy(const std::string &from, const std::string &to) override { ++puts; return inner_.copy(from, to); }
    std::atomic<int> folderLists{0};  // of the lists: those made with a delimiter
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override {
        ++lists;
        ++folderLists;
        return inner_.listFolders(p, n);
    }
    jd::Status remove(const std::string &k) override { ++removes; return inner_.remove(k); }
    jd::Result<int64_t> serviceTime() override { return inner_.serviceTime(); }

private:
    void note(const std::string &k) {
        std::lock_guard<std::mutex> lock(m_);
        ++asked[k];
    }
    std::mutex m_;
    jd::ObjectStore &inner_;
};

// A bucket whose key may not list a missing object's absence the honest way:
// a get, range, tail, or exists of a key that is not there answers
// AccessRefused (what Amazon does when the key cannot list the bucket).
// `denied` keys answer so even though they exist.
class ForbiddenMissingStore : public jd::ObjectStore {
public:
    explicit ForbiddenMissingStore(jd::ObjectStore &inner) : inner_(inner) {}
    std::set<std::string> denied;
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_.put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return inner_.putIfAbsent(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { return fix(k, inner_.get(k)); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return fix(k, inner_.getRange(k, o, l)); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return fix(k, inner_.getTail(k, l)); }
    jd::Result<bool> exists(const std::string &k) override {
        if (denied.count(k)) return refused<jd::Result<bool>>();
        auto r = inner_.exists(k);
        if (r.ok() && !r.value) return refused<jd::Result<bool>>();
        return r;
    }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_.list(p, a, n); }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_.listFolders(p, n); }
    jd::Status remove(const std::string &k) override { return inner_.remove(k); }

private:
    template <class T> static T refused() {
        T t;
        t.status = jd::Status::error(jd::Status::AccessRefused, "the service refused access");
        return t;
    }
    template <class T> T fix(const std::string &k, T r) {
        if (denied.count(k) || r.status.code == jd::Status::NotFound) return refused<T>();
        return r;
    }
    jd::ObjectStore &inner_;
};

// Makes one request fail: the `failAt`-th one counted from arm() (1 is the
// next request). The request is not carried out. Every other request goes through.
class FailingStore : public jd::ObjectStore {
public:
    explicit FailingStore(jd::ObjectStore &inner) : inner_(inner) {}
    void arm(int failAt) { seen = 0; failAt_ = failAt; }
    std::atomic<int> seen{0};       // requests since arm()
    std::atomic<bool> failed{false};  // the failure happened
    std::atomic<bool> failedOnRoster{false};  // ... on a request for a roster key (a hint: no caller fails for it)
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return hit(k) ? bad<jd::Status>() : inner_.put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override {
        return hit(k) ? bad<jd::Status>() : inner_.putIfAbsent(k, d);
    }
    jd::Result<jd::Bytes> get(const std::string &k) override { return hit(k) ? bad<jd::Result<jd::Bytes>>() : inner_.get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override {
        return hit(k) ? bad<jd::Result<jd::Bytes>>() : inner_.getRange(k, o, l);
    }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override {
        return hit(k) ? bad<jd::Result<jd::Tail>>() : inner_.getTail(k, l);
    }
    jd::Result<bool> exists(const std::string &k) override { return hit(k) ? bad<jd::Result<bool>>() : inner_.exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override {
        return hit(p) ? bad<jd::Result<std::vector<std::string>>>() : inner_.list(p, a, n);
    }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override {
        return hit(p) ? bad<jd::Result<std::vector<std::string>>>() : inner_.listFolders(p, n);
    }
    jd::Status remove(const std::string &k) override { return hit(k) ? bad<jd::Status>() : inner_.remove(k); }

private:
    bool hit(const std::string &key) {
        const int n = ++seen;
        if (failAt_ != 0 && n == failAt_) { failed = true; failedOnRoster = key.compare(0, 7, "roster/") == 0; return true; }
        return false;
    }
    static void set(jd::Status &s) { s = jd::Status::error(jd::Status::IoError, "injected failure"); }
    template <class T> static void set(T &r) { r.status = jd::Status::error(jd::Status::IoError, "injected failure"); }
    template <class T> static T bad() { T t; set(t); return t; }
    jd::ObjectStore &inner_;
    int failAt_ = 0;
};

}  // namespace jdtest
