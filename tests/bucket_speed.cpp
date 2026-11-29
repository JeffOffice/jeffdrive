#include "bucket_speed.h"
#include <sys/resource.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>
#include "device.h"
#include "ratelimit.h"
#include "s3store.h"

using namespace jd;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace jdspeed {
namespace {

double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

std::string loadAvg() {
    std::ifstream in("/proc/loadavg");
    std::string a, b, c;
    in >> a >> b >> c;
    return a + " " + b + " " + c;
}

// Counts the new connections the libcurl client had to open (a reused one counts none).
std::atomic<uint64_t> gConnections{0};
class CountingClient : public HttpClient {
public:
    explicit CountingClient(std::unique_ptr<HttpClient> inner) : inner_(std::move(inner)) {}
    HttpResult perform(const HttpRequest &request) override {
        HttpResult r = inner_->perform(request);
        gConnections += r.connections;
        return r;
    }

private:
    std::unique_ptr<HttpClient> inner_;
};

double cpuSeconds() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return double(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) + double(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}

// The process's peak resident memory since the last reset, in MB. The reset (writing 5 to clear_refs) makes
// each phase's peak its own; where that is not allowed the number is the peak of the whole run so far.
void resetPeak() {
    std::ofstream o("/proc/self/clear_refs");
    if (o) o << "5";
}
double peakMb() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line))
        if (line.compare(0, 6, "VmHWM:") == 0) return double(std::stoll(line.substr(6))) / 1024.0;
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return double(ru.ru_maxrss) / 1024.0;
}

void fill(Bytes &b, std::mt19937_64 &g) {
    size_t i = 0;
    for (; i + 8 <= b.size(); i += 8) {
        const uint64_t v = g();
        for (int k = 0; k < 8; ++k) b[i + size_t(k)] = uint8_t(v >> (8 * k));
    }
    for (; i < b.size(); ++i) b[i] = uint8_t(g());
}

std::unique_ptr<S3Store> open(const Target &t, const std::string &prefix, std::shared_ptr<TransferLimits> limits = nullptr) {
    S3Settings s;
    s.endpoint = t.endpoint;
    s.region = t.region;
    s.bucket = t.bucket;
    s.keyPrefix = prefix;
    s.pathStyle = t.pathStyle;
    s.allowInsecure = t.insecure;
    s.accessKeyId = SecretText(t.access);
    s.secretKey = SecretText(t.secret);
    S3Options o;
    o.maxGetBytes = uint64_t(4) << 30;
    auto r = S3Store::open(std::move(s), std::make_unique<CountingClient>(makeCurlClient(std::move(limits))), std::move(o));
    if (!r.ok()) { std::printf("cannot open the store: %s\n", r.status.message.c_str()); std::exit(2); }
    return std::move(r.value);
}

void clearArea(S3Store &s) {
    for (;;) {
        auto l = s.list("", "", 1000);
        if (!l.ok() || l.value.empty()) break;
        for (const auto &k : l.value) s.remove(k);
    }
}

// A store that makes every request wait `ms` first (a service far away: each request costs its round trip before
// any byte moves). Used only by this tool, so the engine under test is not touched.
class DelayedStore : public ObjectStore {
public:
    DelayedStore(ObjectStore &inner, int ms) : inner_(inner), ms_(ms) {}
    // What was asked since the last takeCounts(): requests by kind of key, and how many different packs they were for.
    struct Counts {
        uint64_t journal = 0, packs = 0, other = 0, tails = 0, lists = 0, distinctPacks = 0, largestPut = 0;
    };
    Counts takeCounts() {
        std::lock_guard<std::mutex> lock(m_);
        Counts c = counts_;
        c.distinctPacks = packsSeen_.size();
        counts_ = Counts();
        packsSeen_.clear();
        return c;
    }
    Status put(const std::string &k, const Bytes &d) override { note(k, false, false, d.size()); return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { note(k, false, false, d.size()); return inner_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { Flight f(*this, k); note(k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { Flight f(*this, k); note(k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { Flight f(*this, k); note(k, true); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { note(k); return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { note("", false, true); return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { note("", false, true); return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { note(k); return inner_.remove(k); }

    // Seconds spent with 0, 1, 2, ... pack reads in flight (from the start of the request's wait to its answer)
    // since the last call.
    struct FlightTimes {
        std::vector<double> seconds = std::vector<double>(33, 0.0);
    };
    FlightTimes takeFlight() {
        std::lock_guard<std::mutex> lock(m_);
        account();
        FlightTimes f;
        f.seconds = hist_;
        std::fill(hist_.begin(), hist_.end(), 0.0);
        return f;
    }

private:
    // Counts one pack read as in flight for the life of the object.
    struct Flight {
        Flight(DelayedStore &s, const std::string &k) : s_(s), on_(k.compare(0, 6, "packs/") == 0) { if (on_) s_.move(+1); }
        ~Flight() { if (on_) s_.move(-1); }
        DelayedStore &s_;
        bool on_;
    };
    void account() {
        const auto now = Clock::now();
        hist_[std::min<size_t>(level_, hist_.size() - 1)] += std::chrono::duration<double>(now - last_).count();
        last_ = now;
    }
    void move(int d) {
        std::lock_guard<std::mutex> lock(m_);
        account();
        level_ += d;
    }
    void note(const std::string &k, bool tail = false, bool list = false, uint64_t putBytes = 0) {
        if (ms_ > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms_));
        std::lock_guard<std::mutex> lock(m_);
        if (list) ++counts_.lists;
        else if (k.compare(0, 6, "packs/") == 0) { ++counts_.packs; packsSeen_.insert(k); counts_.largestPut = std::max(counts_.largestPut, putBytes); }
        else if (k.compare(0, 8, "journal/") == 0) ++counts_.journal;
        else ++counts_.other;
        if (tail) ++counts_.tails;
    }
    ObjectStore &inner_;
    int ms_;
    std::mutex m_;
    Counts counts_;
    std::set<std::string> packsSeen_;
    size_t level_ = 0;
    Clock::time_point last_ = Clock::now();
    std::vector<double> hist_ = std::vector<double>(33, 0.0);
};

// The parallel line: `workers` threads each take the next part of the object, as a part of a parts upload
// (put) or as a ranged get. Returns the seconds from the first request to the last answer, or a negative
// number with `err` set.
constexpr uint64_t kLinePart = 16ull << 20;
double parallelPut(S3Store &s, const std::string &key, const Bytes &data, int workers, int delayMs, std::string &err) {
    const auto t0 = Clock::now();
    if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    auto up = s.startUpload(key);
    if (!up.ok()) { err = up.status.message; return -1; }
    const uint32_t parts = uint32_t((data.size() + kLinePart - 1) / kLinePart);
    std::vector<UploadPart> done(parts);
    std::atomic<uint32_t> next{0};
    std::mutex m;
    std::vector<std::thread> threads;
    for (int w = 0; w < workers; ++w)
        threads.emplace_back([&] {
            for (;;) {
                const uint32_t i = next++;
                if (i >= parts) return;
                if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
                const uint64_t from = uint64_t(i) * kLinePart, to = std::min<uint64_t>(data.size(), from + kLinePart);
                Bytes slice(data.begin() + std::ptrdiff_t(from), data.begin() + std::ptrdiff_t(to));
                auto tag = s.uploadPart(key, up.value, i + 1, slice);
                std::lock_guard<std::mutex> lock(m);
                if (!tag.ok()) { if (err.empty()) err = tag.status.message; continue; }
                done[i] = UploadPart{i + 1, to - from, tag.value};
            }
        });
    for (auto &th : threads) th.join();
    if (err.empty()) {
        if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        Status st = s.completeUpload(key, up.value, done);
        if (!st.ok()) err = st.message;
    }
    if (!err.empty()) { s.abortUpload(key, up.value); return -1; }
    return since(t0);
}
double parallelGet(S3Store &s, const std::string &key, uint64_t size, int workers, int delayMs, std::string &err) {
    const auto t0 = Clock::now();
    const uint32_t parts = uint32_t((size + kLinePart - 1) / kLinePart);
    std::atomic<uint32_t> next{0};
    std::atomic<uint64_t> got{0};
    std::mutex m;
    std::vector<std::thread> threads;
    for (int w = 0; w < workers; ++w)
        threads.emplace_back([&] {
            for (;;) {
                const uint32_t i = next++;
                if (i >= parts) return;
                if (delayMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
                auto r = s.getRange(key, uint64_t(i) * kLinePart, kLinePart);
                std::lock_guard<std::mutex> lock(m);
                if (!r.ok()) { if (err.empty()) err = r.status.message; continue; }
                got += r.value.size();
            }
        });
    for (auto &th : threads) th.join();
    if (err.empty() && got != size) err = "a ranged get came back short";
    return err.empty() ? since(t0) : -1;
}

// The device's number of workers, where the engine has the option.
template <class O> auto setTransfers(O &o, int n, int) -> decltype((void)o.transfers, void()) { if (n > 0) o.transfers = n; }
template <class O> void setTransfers(O &, int, long) {}
template <class O> auto setFetch(O &o, int n, int) -> decltype((void)o.fetchConnections, void()) { if (n > 0) o.fetchConnections = n; }
template <class O> void setFetch(O &, int, long) {}

struct Tree {
    uint64_t bytes = 0;
    int files = 0;
};

// 2,000 small files (1 KB to about 100 KB) and four large ones that fill the rest.
Tree makeTree(const fs::path &root, uint64_t totalBytes) {
    std::mt19937_64 g(20260607);
    Tree tree;
    fs::create_directories(root);
    auto put = [&](const fs::path &p, size_t size) {
        Bytes b(size);
        fill(b, g);
        fs::create_directories(p.parent_path());
        std::ofstream o(p, std::ios::binary);
        o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
        tree.bytes += size;
        ++tree.files;
    };
    for (int i = 0; i < 2000; ++i) put(root / ("small" + std::to_string(i % 40)) / ("f" + std::to_string(i)), 1024 + size_t(g() % 100000));
    const uint64_t left = totalBytes > tree.bytes ? totalBytes - tree.bytes : 0;
    for (int i = 0; i < 4; ++i) put(root / "large" / ("big" + std::to_string(i)), size_t(left / 4));
    return tree;
}

bool sameTree(const fs::path &a, const fs::path &b) {
    std::map<std::string, uint64_t> x, y;
    for (auto it = fs::recursive_directory_iterator(a); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) x[fs::relative(it->path(), a).generic_string()] = it->file_size();
    for (auto it = fs::recursive_directory_iterator(b); it != fs::recursive_directory_iterator(); ++it)
        if (it->is_regular_file()) y[fs::relative(it->path(), b).generic_string()] = it->file_size();
    if (x != y) return false;
    Bytes bufA(1 << 20), bufB(1 << 20);
    for (const auto &kv : x) {
        std::ifstream fa(a / kv.first, std::ios::binary), fb(b / kv.first, std::ios::binary);
        while (fa && fb) {
            fa.read(reinterpret_cast<char *>(bufA.data()), std::streamsize(bufA.size()));
            fb.read(reinterpret_cast<char *>(bufB.data()), std::streamsize(bufB.size()));
            if (fa.gcount() != fb.gcount() || !std::equal(bufA.begin(), bufA.begin() + fa.gcount(), bufB.begin())) return false;
        }
    }
    return true;
}

}  // namespace

int runSpeed(const Target &t, int workers, int totalMb, int rawMb, int delayMs, int fetchConnections, int packMb) {
    const std::string prefix = "speed-" + std::to_string(std::random_device{}() % 1000000) + "/";
    const fs::path base = fs::path(t.tmp) / "speed";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base);
    auto s3 = open(t, prefix);
    DelayedStore delayed(*s3, delayMs);
    ObjectStore *store = &delayed;  // what the engine and the single-stream line use (it also counts what is asked)
    int bad = 0;
    const int lineWorkers = workers > 0 ? workers : 4;
    std::printf("speed: workers %d, data %d MB, raw object %d MB, request delay %d ms, pack target %d MB, load at start %s\n", workers, totalMb, rawMb, delayMs, packMb, loadAvg().c_str());

    // The line: one plain put and get through S3Store, one stream (the single line), and the same object moved
    // with as many requests in flight as the engine has workers (the parallel line, the one the engine is held to).
    double rawPut = 0, rawGet = 0, rawPutPar = 0, rawGetPar = 0, rawGetFetch = 0;
    const int fetchLine = fetchConnections > 0 ? fetchConnections : lineWorkers;
    if (rawMb > 0) {
        Bytes big(size_t(rawMb) << 20);
        std::mt19937_64 g(7);
        fill(big, g);
        resetPeak();
        double cpu0 = cpuSeconds();
        auto t0 = Clock::now();
        Status st = store->put("raw", big);
        double secs = since(t0);
        if (!st.ok()) { std::printf("  raw put failed: %s\n", st.message.c_str()); return 1; }
        rawPut = rawMb / secs;
        std::printf("  raw put   %7.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", rawPut, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        resetPeak();
        cpu0 = cpuSeconds();
        t0 = Clock::now();
        auto got = store->get("raw");
        secs = since(t0);
        if (!got.ok()) { std::printf("  raw get failed: %s\n", got.status.message.c_str()); return 1; }
        rawGet = rawMb / secs;
        std::printf("  raw get   %7.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", rawGet, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        got.value = Bytes();
        store->remove("raw");
        // the parallel line: the object again, `lineWorkers` parts of 16 MB in flight each way
        resetPeak();
        cpu0 = cpuSeconds();
        std::string err;
        secs = parallelPut(*s3, "raw", big, lineWorkers, delayMs, err);
        if (secs < 0) { std::printf("  raw parallel put failed: %s\n", err.c_str()); return 1; }
        rawPutPar = rawMb / secs;
        std::printf("  raw put x%-2d %6.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", lineWorkers, rawPutPar, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        big = Bytes();
        resetPeak();
        cpu0 = cpuSeconds();
        secs = parallelGet(*s3, "raw", uint64_t(rawMb) << 20, lineWorkers, delayMs, err);
        if (secs < 0) { std::printf("  raw parallel get failed: %s\n", err.c_str()); return 1; }
        rawGetPar = rawMb / secs;
        std::printf("  raw get x%-2d %6.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", lineWorkers, rawGetPar, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        if (fetchLine != lineWorkers) {  // the pull keeps this many requests in flight: the line at that many
            resetPeak();
            cpu0 = cpuSeconds();
            secs = parallelGet(*s3, "raw", uint64_t(rawMb) << 20, fetchLine, delayMs, err);
            if (secs < 0) { std::printf("  raw parallel get failed: %s\n", err.c_str()); return 1; }
            rawGetFetch = rawMb / secs;
            std::printf("  raw get x%-2d %6.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", fetchLine, rawGetFetch, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        }
        store->remove("raw");
    }

    const Tree tree = makeTree(base / "a", uint64_t(totalMb) << 20);
    std::printf("  made %d files, %.0f MB\n", tree.files, double(tree.bytes) / 1048576.0);

    // What cutting and fingerprinting alone cost, on one thread: the share of the publish that stays on one.
    {
        const double cpu0 = cpuSeconds();
        auto t0 = Clock::now();
        for (auto it = fs::recursive_directory_iterator(base / "a"); it != fs::recursive_directory_iterator(); ++it)
            if (it->is_regular_file()) cutRecipe(it->path());
        std::printf("  cut and fingerprint alone: %.1f s wall, %.1f s cpu, %.0f MB/s\n", since(t0), cpuSeconds() - cpu0, double(tree.bytes) / 1048576.0 / since(t0));
    }

    Device::Options o;
    setTransfers(o, workers, 0);
    setFetch(o, fetchConnections, 0);
    o.packTarget = size_t(packMb) << 20;
    resetPeak();
    double cpu0 = cpuSeconds();
    auto t0 = Clock::now();
    DelayedStore::Counts pubCounts, pullCounts;
    delayed.takeCounts();
    {
        Device a(*store, base / "a", base / "sa", o);
        auto r = a.publish();
        const double secs = since(t0);
        if (!r.ok()) { std::printf("  publish failed: %s\n", r.status.message.c_str()); return 1; }
        pubCounts = delayed.takeCounts();
        const double mbs = double(tree.bytes) / 1048576.0 / secs;
        std::printf("  publish   %7.1f MB/s  (%.1f s, %.0f%% of the parallel raw put, %.0f%% of the single stream, %llu requests, cpu %.1f s, peak %.0f MB, load %s)\n", mbs, secs,
                    rawPutPar > 0 ? 100.0 * mbs / rawPutPar : 0.0, rawPut > 0 ? 100.0 * mbs / rawPut : 0.0, (unsigned long long)r.value.storeRequests, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
    }
    fs::create_directories(base / "b");
    const uint64_t connBeforePull = gConnections.load();
    delayed.takeFlight();
    resetPeak();
    cpu0 = cpuSeconds();
    t0 = Clock::now();
    {
        Device b(*store, base / "b", base / "sb", o);
        auto r = b.pull();
        const double secs = since(t0);
        if (!r.ok()) { std::printf("  pull failed: %s\n", r.status.message.c_str()); return 1; }
        pullCounts = delayed.takeCounts();
        const double mbs = double(tree.bytes) / 1048576.0 / secs;
        std::printf("  pull      %7.1f MB/s  (%.1f s, %.0f%% of the parallel raw get, %.0f%% of the single stream, %llu requests, cpu %.1f s, peak %.0f MB, load %s)\n", mbs, secs,
                    rawGetPar > 0 ? 100.0 * mbs / rawGetPar : 0.0, rawGet > 0 ? 100.0 * mbs / rawGet : 0.0, (unsigned long long)r.value.storeRequests, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        std::printf("  packs written %llu, largest pack %.1f MB stored\n", (unsigned long long)pubCounts.distinctPacks, double(pubCounts.largestPut) / 1048576.0);
        std::printf("  requests: publish %llu journal, %llu pack (%llu packs); pull %llu journal, %llu pack for %llu packs (%llu of them tails), %llu lists, %llu other\n",
                    (unsigned long long)pubCounts.journal, (unsigned long long)pubCounts.packs, (unsigned long long)pubCounts.distinctPacks,
                    (unsigned long long)pullCounts.journal, (unsigned long long)pullCounts.packs, (unsigned long long)pullCounts.distinctPacks,
                    (unsigned long long)pullCounts.tails, (unsigned long long)pullCounts.lists, (unsigned long long)pullCounts.other);
        {
            const auto &tm = r.value.times;
            const auto fl = delayed.takeFlight();
            const double rest = secs - tm.restore - tm.groupSync - tm.rename - tm.save;
            std::printf("  pull time: %.1f s = restore %.1f (this thread waiting for the workers %.1f) + group sync %.1f + rename %.1f + snapshot saves %.1f + setup and journal %.1f; %llu groups; workers' own time: writing %.1f s, fsync %.1f s (all four together); %.0f MB downloaded\n",
                        secs, tm.restore, tm.wait, tm.groupSync, tm.rename, tm.save, rest, (unsigned long long)tm.groups, tm.write, tm.sync, double(r.value.bytesDownloaded) / 1048576.0);
            const int histMax = fetchConnections > 0 ? fetchConnections : lineWorkers;
            std::printf("  pull pack reads in flight (seconds with n in flight):");
            for (size_t n = 0; n < fl.seconds.size() && n <= size_t(histMax); ++n) std::printf(" %zu: %.1f%s", n, fl.seconds[n], n < size_t(histMax) ? "," : "");
            std::printf("; new connections %llu\n", (unsigned long long)(gConnections.load() - connBeforePull));
        }
        if (rawGetFetch > 0) std::printf("  pull is %.0f%% of the parallel raw get at %d requests in flight (%.1f MB/s)\n", 100.0 * mbs / rawGetFetch, fetchLine, rawGetFetch);
        std::printf("  pull memory: %llu fetches; at most %llu requests in flight, %llu replies held, %llu busy threads, %llu files open and unfinished\n", (unsigned long long)r.value.fetches,
                    (unsigned long long)r.value.peakFetching, (unsigned long long)r.value.peakHeld, (unsigned long long)r.value.peakBusy, (unsigned long long)r.value.peakOpen);
        if (r.value.fetched != uint64_t(tree.files)) { std::printf("  FAIL: fetched %llu of %d files\n", (unsigned long long)r.value.fetched, tree.files); ++bad; }
    }
    if (!sameTree(base / "a", base / "b")) { std::printf("  FAIL: the pulled folder differs\n"); ++bad; }
    clearArea(*s3);
    fs::remove_all(base, ec);
    std::printf("speed: %s\n", bad ? "FAILED" : "done");
    return bad ? 1 : 0;
}

namespace {

// Four threads move 1 MB objects for `seconds` through one limited client; the rate is what the whole
// device got, from the first request to the last answer.
double measure(S3Store &s, bool up, int seconds, std::atomic<int> &next, int keyCount, double &elapsed) {
    std::atomic<uint64_t> bytes{0};
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::seconds(seconds);
    std::vector<std::thread> threads;
    for (int w = 0; w < 4; ++w)
        threads.emplace_back([&, w] {
            Bytes data(1 << 20, uint8_t(w + 1));
            while (Clock::now() < deadline) {
                const int k = next++ % keyCount;
                if (up) {
                    if (s.put("lim/" + std::to_string(k), data).ok()) bytes += data.size();
                } else {
                    auto g = s.get("lim/" + std::to_string(k));
                    if (g.ok()) bytes += g.value.size();
                }
            }
        });
    for (auto &th : threads) th.join();
    elapsed = since(start);
    return double(bytes.load()) / elapsed;
}

}  // namespace

int runLimitCheck(const Target &t, unsigned long long rate, int seconds) {
    const std::string prefix = "limit-" + std::to_string(std::random_device{}() % 1000000) + "/";
    auto limits = std::make_shared<TransferLimits>();
    auto store = open(t, prefix, limits);
    const int keyCount = 64;
    // Put the objects the download reads, without a limit.
    {
        auto free = open(t, prefix);
        Bytes data(1 << 20, 9);
        for (int k = 0; k < keyCount; ++k) free->put("lim/" + std::to_string(k), data);
    }
    limits->upload.setRate(rate);
    limits->download.setRate(rate);
    std::atomic<int> next{0};
    int bad = 0;
    for (bool up : {true, false}) {
        double elapsed = 0;
        const double got = measure(*store, up, seconds, next, keyCount, elapsed);
        const double pct = 100.0 * got / double(rate);
        std::printf("limit: %s %.2f MB/s of %.2f MB/s asked (%.1f%%) over %.1f s, load %s\n", up ? "upload  " : "download", got / 1048576.0,
                    double(rate) / 1048576.0, pct, elapsed, loadAvg().c_str());
        if (pct < 90 || pct > 110) ++bad;
    }
    clearArea(*store);
    std::printf("limit: %s\n", bad ? "FAILED" : "within 10%");
    return bad ? 1 : 0;
}

}  // namespace jdspeed
