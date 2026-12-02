#include "bucket_speed.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/resource.h>
#endif
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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
#include "putprobe.h"
#include "getstats.h"
#include "putstats.h"
#include "ratelimit.h"
#include "speedline.h"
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

// What the speed tool saw of the requests since the last take(): a record for every pack or raw-line put, and a
// count of every other request by method (a HEAD before a put would show here).
struct PutLog {
    std::mutex m;
    std::vector<PutRecord> puts;
    std::map<std::string, uint64_t> others;
    std::vector<RescueInfo> rescues;  // puts abandoned for crawling (each is asked again, and then has its own record)
    void add(const HttpRequest &q, const HttpResult &r) {
        const bool pack = q.method == "PUT" && (q.url.find("/packs/") != std::string::npos || q.url.find("/rawline/") != std::string::npos);
        std::lock_guard<std::mutex> lock(m);
        if (!pack) { ++others[q.method]; return; }
        if (r.error == HttpError::Rescued) { rescues.push_back(r.rescue); return; }
        const HttpTiming &t = r.timing;
        PutRecord p;
        p.key = q.url.substr(q.url.rfind('/') + 1);
        p.conn = t.connId >= 0 ? uint64_t(t.connId) : t.handle;
        p.fresh = r.connections > 0;
        p.readyS = gPutReadyS;
        p.callS = gPutCallS;
        p.startS = t.startS;
        p.endS = t.endS;
        p.connectS = t.connectS;
        p.pretransferS = t.pretransferS;
        p.startTransferS = t.startTransferS;
        p.totalS = t.totalS;
        p.firstReadS = t.firstReadS;
        p.bytes = q.payload().size();
        puts.push_back(std::move(p));
    }
    std::vector<PutRecord> take(std::map<std::string, uint64_t> *otherOut = nullptr, std::vector<RescueInfo> *rescueOut = nullptr) {
        std::lock_guard<std::mutex> lock(m);
        std::vector<PutRecord> v;
        v.swap(puts);
        if (otherOut) *otherOut = others;
        others.clear();
        if (rescueOut) *rescueOut = rescues;
        rescues.clear();
        return v;
    }
};
PutLog gPutLog;

// The same for gets: a record for every pack or raw-line read of 1 MB or more; smaller GETs (tails, indexes) and
// the other requests are counted by method.
struct GetLog {
    std::mutex m;
    std::vector<GetRecord> gets;
    std::map<std::string, uint64_t> others;
    std::vector<RescueInfo> rescues;  // gets abandoned for crawling (each is asked again, and then has its own record)
    void add(const HttpRequest &q, const HttpResult &r) {
        const bool where = q.url.find("/packs/") != std::string::npos || q.url.find("/rawline/") != std::string::npos;
        const uint64_t n = r.timing.bodyBytes;
        std::lock_guard<std::mutex> lock(m);
        if (q.method == "GET" && where && r.error == HttpError::Rescued) { rescues.push_back(r.rescue); return; }
        if (q.method != "GET" || !where || n < (1u << 20)) { if (q.method != "PUT" || !where) ++others[q.method == "GET" && where ? "GET small" : q.method]; return; }
        const HttpTiming &t = r.timing;
        GetRecord g;
        g.key = q.url.substr(q.url.rfind('/') + 1);
        g.conn = t.connId >= 0 ? uint64_t(t.connId) : t.handle;
        g.fresh = r.connections > 0;
        for (const auto &h : q.headers) {
            std::string k = h.first;
            for (char &c : k) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (k == "range") g.ranged = true;
        }
        g.readyS = gGetReadyS;
        g.inlineProcS = gGetInlineProcS;
        gGetInlineProcS = 0;
        g.startS = t.startS;
        g.endS = t.endS;
        g.connectS = t.connectS;
        g.pretransferS = t.pretransferS;
        g.startTransferS = t.startTransferS;
        g.totalS = t.totalS;
        g.bodyCallbackS = t.bodyCallbackS;
        g.bytes = n;
        g.bytesFirst2S = t.bodyBytesFirst2S;
        gets.push_back(std::move(g));
    }
    std::vector<GetRecord> take(std::map<std::string, uint64_t> *otherOut = nullptr, std::vector<RescueInfo> *rescueOut = nullptr) {
        std::lock_guard<std::mutex> lock(m);
        std::vector<GetRecord> v;
        v.swap(gets);
        if (otherOut) *otherOut = others;
        others.clear();
        if (rescueOut) *rescueOut = rescues;
        rescues.clear();
        return v;
    }
};
GetLog gGetLog;

// Counts the new connections the libcurl client had to open (a reused one counts none).
std::atomic<uint64_t> gConnections{0};
class CountingClient : public HttpClient {
public:
    explicit CountingClient(std::unique_ptr<HttpClient> inner) : inner_(std::move(inner)) {}
    HttpResult perform(const HttpRequest &request) override {
        HttpResult r = inner_->perform(request);
        gConnections += r.connections;
        gPutLog.add(request, r);
        gGetLog.add(request, r);
        return r;
    }
    bool downloadLimited() const override { return inner_->downloadLimited(); }
    bool uploadLimited() const override { return inner_->uploadLimited(); }

private:
    std::unique_ptr<HttpClient> inner_;
};

// The lines for one phase's puts: the summary, the requests that were not pack puts, and (verbose) one line per put.
// Requests abandoned for crawling in a phase: how many, and with --speed-verbose each one's age and rate when it was
// abandoned, beside the median rate of the others of its kind (the seconds saved cannot be known).
void printRescues(const std::vector<RescueInfo> &rescues, bool verbose) {
    std::printf("    rescued (abandoned for crawling and asked again): %zu\n", rescues.size());
    if (!verbose) return;
    for (const RescueInfo &i : rescues)
        std::printf("      %s: after %.1f s at %.2f MB/s, the %zu others at a median of %.2f MB/s; %.1f of %.1f MB left\n", i.kind == FlightKind::Get ? "get" : "put", i.ageS,
                    i.rate / 1048576.0, i.peers, i.peerRate / 1048576.0, double(i.left) / 1048576.0, double(i.left + i.done) / 1048576.0);
}

void printPuts(const char *what, std::vector<PutRecord> recs, const std::map<std::string, uint64_t> &others, const std::vector<RescueInfo> &rescues, bool verbose) {
    std::printf("  %s, per put:\n%s", what, formatSummary(summarize(recs), "    ").c_str());
    std::printf("    other requests in the phase:");
    if (others.empty()) std::printf(" none");
    for (const auto &kv : others) std::printf(" %s %llu", kv.first.c_str(), (unsigned long long)kv.second);
    std::printf("\n");
    printRescues(rescues, verbose);
    if (verbose && !recs.empty()) {
        double zero = recs[0].startS;
        for (const auto &r : recs) zero = std::min(zero, r.startS);
        std::printf("%s", formatPuts(recs, zero, "    ").c_str());
    }
}

void printGets(const char *what, std::vector<GetRecord> recs, const std::map<std::string, uint64_t> &others, const std::vector<RescueInfo> &rescues, bool verbose) {
    std::printf("  %s, per get:\n%s", what, formatGetSummary(summarizeGets(recs), "    ").c_str());
    std::printf("    other requests in the phase:");
    if (others.empty()) std::printf(" none");
    for (const auto &kv : others) std::printf(" %s %llu", kv.first.c_str(), (unsigned long long)kv.second);
    std::printf("\n");
    printRescues(rescues, verbose);
    if (verbose && !recs.empty()) {
        double zero = recs[0].startS;
        for (const auto &r : recs) zero = std::min(zero, r.startS);
        std::printf("%s", formatGets(recs, zero, "    ").c_str());
    }
}

#ifdef _WIN32
// 100-nanosecond ticks of a FILETIME
static double ticksSeconds(const FILETIME &t) { return double((uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 1e7; }
double cpuSeconds() {
    FILETIME creation, exitTime, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernel, &user)) return 0;
    return ticksSeconds(kernel) + ticksSeconds(user);
}
#else
double cpuSeconds() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return double(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) + double(ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}
#endif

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
#ifdef _WIN32
    return 0;   // (no /proc here; the number is only a report)
#else
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return double(ru.ru_maxrss) / (1024.0 * 1024.0);   // (macOS: bytes)
#else
    return double(ru.ru_maxrss) / 1024.0;   // (Linux: kilobytes)
#endif
#endif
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
    // `putMbps` > 0: each put also takes its size / putMbps seconds on its own connection (a pretend line, per
    // connection, for this tool only: the memory-speed local server never leaves a slot empty otherwise).
    DelayedStore(ObjectStore &inner, int ms, int putMbps = 0) : inner_(inner), ms_(ms), putMbps_(putMbps) {}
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
    Status put(const std::string &k, const Bytes &d) override { PutFlight f(*this, k); note(k, false, false, d.size()); slowBytes(d.size()); gPutCallS = steadySeconds(); return inner_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { PutFlight f(*this, k); note(k, false, false, d.size()); slowBytes(d.size()); gPutCallS = steadySeconds(); return inner_.putIfAbsent(k, d); }
    // Seconds with 0, 1, 2, ... pack puts in flight since the last call.
    std::vector<double> takePutFlight() {
        std::lock_guard<std::mutex> lock(m_);
        accountPut();
        std::vector<double> h = putHist_;
        std::fill(putHist_.begin(), putHist_.end(), 0.0);
        return h;
    }
    Result<Bytes> get(const std::string &k) override { Flight f(*this, k); note(k); return inner_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { Flight f(*this, k); note(k); return inner_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { Flight f(*this, k); note(k, true); return inner_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { note(k); return inner_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { note("", false, true); return inner_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { note("", false, true); return inner_.listFolders(p, n); }
    Status remove(const std::string &k) override { note(k); return inner_.remove(k); }
    bool isNetwork() const override { return inner_.isNetwork(); }
    bool downloadLimited() const override { return inner_.downloadLimited(); }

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
    void slowBytes(size_t n) {
        if (putMbps_ > 0) std::this_thread::sleep_for(std::chrono::duration<double>(double(n) / (double(putMbps_) * 1048576.0)));
    }
    struct PutFlight {
        PutFlight(DelayedStore &s, const std::string &k) : s_(s), on_(k.compare(0, 6, "packs/") == 0) { if (on_) s_.movePut(+1); }
        ~PutFlight() { if (on_) s_.movePut(-1); }
        DelayedStore &s_;
        bool on_;
    };
    void accountPut() {
        const auto now = Clock::now();
        putHist_[std::min<size_t>(putLevel_, putHist_.size() - 1)] += std::chrono::duration<double>(now - putLast_).count();
        putLast_ = now;
    }
    void movePut(int d) {
        std::lock_guard<std::mutex> lock(m_);
        accountPut();
        putLevel_ += d;
    }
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
    int putMbps_ = 0;
    size_t putLevel_ = 0;
    Clock::time_point putLast_ = Clock::now();
    std::vector<double> putHist_ = std::vector<double>(33, 0.0);
    std::mutex m_;
    Counts counts_;
    std::set<std::string> packsSeen_;
    size_t level_ = 0;
    Clock::time_point last_ = Clock::now();
    std::vector<double> hist_ = std::vector<double>(33, 0.0);
};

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

int runSpeed(const Target &t, int workers, int totalMb, int rawMb, int delayMs, int fetchConnections, int packMb, int putMbps, bool verbose, int packAhead, bool pullWhole, int recvBufferKb) {
    gPullWholeObjects = pullWhole;
    gRecvBufferBytes = long(recvBufferKb) * 1024;
    const std::string prefix = "speed-" + std::to_string(std::random_device{}() % 1000000) + "/";
    const fs::path base = fs::path(t.tmp) / "speed";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base);
    auto s3 = open(t, prefix);
    DelayedStore delayed(*s3, delayMs, putMbps);
    DelayedStore rawLine(*s3, 0, putMbps);  // the raw parallel put goes through the same pretend line
    ObjectStore *store = &delayed;  // what the engine and the single-stream line use (it also counts what is asked)
    int bad = 0;
    // The lines use the connections the engine will: the pull's workers, and the publish's after the cutting thread.
    const unsigned cores = jd::coresHere();
    const int lineWorkers = jdspeed::engineWorkers(workers, cores);
    const int putLine = jdspeed::publishConnections(workers, cores);
    std::printf("speed: workers %d, data %d MB, raw object %d MB, request delay %d ms, put line %d MB/s per connection (0: none), pack target %d MB, load at start %s\n", workers, totalMb, rawMb, delayMs, putMbps, packMb, loadAvg().c_str());

    // The line. Single stream: one plain put and get of `rawMb` MB, short, so it may burst; it is printed and
    // used for no percentage. The parallel line is measured over the same bytes as the tree, in objects of the
    // pack size, with as many requests in flight as the engine uses: raw put xN right before the publish, raw
    // get xN right before the pull (the line drifts, and a short sample bursts). Each object is made from its
    // index and checked by length and sum as it comes back, so only about N objects are in memory.
    // Stored in the bucket at most: the raw set (--mb) while the publish adds its packs (about --mb), so about
    // 2x --mb; the raw set is removed right after the raw get, before the pull.
    double rawPut = 0, rawGet = 0, rawPutPar = 0, rawGetPar = 0;
    std::vector<PutRecord> rawPuts, pubPuts;
    std::map<std::string, uint64_t> rawPutOthers, pubOthers, rawGetOthers, pullGetOthers;
    std::vector<GetRecord> rawGets;
    std::vector<RescueInfo> rawPutRescues, pubRescues, rawGetRescues;
    std::vector<RescueInfo> pullGetRescues;
    const int fetchLine = fetchConnections > 0 ? fetchConnections : lineWorkers;
    jdspeed::RawSet rawSet;
    rawSet.totalBytes = uint64_t(totalMb) << 20;
    rawSet.objectBytes = uint64_t(packMb) << 20;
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
        std::printf("  single stream, short (may burst): raw put %.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", rawPut, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        resetPeak();
        cpu0 = cpuSeconds();
        t0 = Clock::now();
        auto got = store->get("raw");
        secs = since(t0);
        if (!got.ok()) { std::printf("  raw get failed: %s\n", got.status.message.c_str()); return 1; }
        rawGet = rawMb / secs;
        std::printf("  single stream, short (may burst): raw get %.1f MB/s  (%d MB in %.1f s, cpu %.1f s, peak %.0f MB, load %s)\n", rawGet, rawMb, secs, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        store->remove("raw");
    }

    const Tree tree = makeTree(base / "a", uint64_t(totalMb) << 20);
    std::printf("  made %d files, %.0f MB\n", tree.files, double(tree.bytes) / 1048576.0);
    if (totalMb > 0) {
        resetPeak();
        const double cpu0 = cpuSeconds();
        std::string err;
        gPutLog.take();
        const double secs = jdspeed::rawPutSet(rawLine, rawSet, putLine, delayMs, err);
        std::map<std::string, uint64_t> rawOthers;
        rawPuts = gPutLog.take(&rawOthers, &rawPutRescues);
        rawPutOthers = rawOthers;
        if (secs < 0) { std::printf("  raw parallel put failed: %s\n", err.c_str()); return 1; }
        rawPutPar = totalMb / secs;
        std::printf("  raw put x%-2d %6.1f MB/s  (%d MB in %.1f s, objects of %d MB, cpu %.1f s, peak %.0f MB, load %s; connections the publish will use)\n", putLine, rawPutPar, totalMb, secs, packMb, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
    }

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
    o.packAhead = packAhead;
    resetPeak();
    double cpu0 = cpuSeconds();
    auto t0 = Clock::now();
    DelayedStore::Counts pubCounts, pullCounts;
    std::vector<double> pubHist;
    double pubSlot = 0, pubFlush = 0, pubSecs = 0;
    delayed.takeCounts();
    delayed.takePutFlight();
    gPutLog.take();
    {
        Device a(*store, base / "a", base / "sa", o);
        auto r = a.publish();
        const double secs = since(t0);
        if (!r.ok()) { std::printf("  publish failed: %s\n", r.status.message.c_str()); return 1; }
        pubPuts = gPutLog.take(&pubOthers, &pubRescues);
        pubCounts = delayed.takeCounts();
        pubHist = delayed.takePutFlight();
        pubSlot = r.value.packSlotWait;
        pubFlush = r.value.packFlushWait;
        pubSecs = secs;
        const double mbs = double(tree.bytes) / 1048576.0 / secs;
        std::printf("  publish   %7.1f MB/s  (%.1f s, %.0f%% of the line over the same %d MB, %llu requests, cpu %.1f s, peak %.0f MB, load %s)\n", mbs, secs,
                    rawPutPar > 0 ? 100.0 * mbs / rawPutPar : 0.0, totalMb, (unsigned long long)r.value.storeRequests, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
    }
    if (totalMb > 0) {
        resetPeak();
        const double cpu0 = cpuSeconds();
        std::string err;
        gGetLog.take();
        const double secs = jdspeed::rawGetSet(*s3, rawSet, fetchLine, delayMs, err);
        rawGets = gGetLog.take(&rawGetOthers, &rawGetRescues);
        if (secs < 0) { std::printf("  raw parallel get failed: %s\n", err.c_str()); return 1; }
        rawGetPar = totalMb / secs;
        std::printf("  raw get x%-2d %6.1f MB/s  (%d MB in %.1f s, objects of %d MB, cpu %.1f s, peak %.0f MB, load %s)\n", fetchLine, rawGetPar, totalMb, secs, packMb, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        jdspeed::rawRemoveSet(*s3, rawSet);
    }
    fs::create_directories(base / "b");
    const uint64_t connBeforePull = gConnections.load();
    double pullMbs = 0;
    std::vector<std::pair<size_t, double>> pullLine;  // connections in use over the pull, when the engine chose them
    gGetLog.take();
    delayed.takeFlight();
    resetPeak();
    cpu0 = cpuSeconds();
    t0 = Clock::now();
    {
        Device b(*store, base / "b", base / "sb", o);
        auto r = b.pull();
        const double secs = since(t0);
        std::vector<GetRecord> pullGets = gGetLog.take(&pullGetOthers, &pullGetRescues);
        if (!r.ok()) { std::printf("  pull failed: %s\n", r.status.message.c_str()); return 1; }
        pullCounts = delayed.takeCounts();
        const double mbs = double(tree.bytes) / 1048576.0 / secs;
        pullMbs = mbs;
        pullLine = r.value.connectionSeconds;
        std::printf("  pull      %7.1f MB/s  (%.1f s, %.0f%% of the line over the same %d MB, %llu requests, cpu %.1f s, peak %.0f MB, load %s)\n", mbs, secs,
                    rawGetPar > 0 ? 100.0 * mbs / rawGetPar : 0.0, totalMb, (unsigned long long)r.value.storeRequests, cpuSeconds() - cpu0, peakMb(), loadAvg().c_str());
        if (!pullLine.empty()) {
            std::printf("  pull connections:");
            for (size_t i = 0; i < pullLine.size(); ++i) std::printf("%s %zu for %.1f s", i ? "," : "", pullLine[i].first, pullLine[i].second);
            std::printf(" (the engine chose the number; the percentage above is against raw get x%d, the count it started at)\n", fetchLine);
        } else {
            std::printf("  pull connections: %d, fixed\n", fetchLine);
        }
        std::printf("  pull per connection: %.1f MB/s each, %.1f MB/s in all over %d connections (raw get x%d: %.1f MB/s each, %.1f in all)\n", mbs / fetchLine, mbs, fetchLine, fetchLine,
                    rawGetPar / fetchLine, rawGetPar);
        {
            
            std::printf("  publish pack puts in flight (seconds with n in flight):");
            for (size_t n = 0; n < pubHist.size() && n <= size_t(putLine); ++n) std::printf(" %zu: %.1f%s", n, pubHist[n], n < size_t(putLine) ? "," : "");
            std::printf("\n  publish waits: cutting thread waited for a free slot %.1f s, and %.1f s at the end for the last packs (of %.1f s)\n", pubSlot, pubFlush, pubSecs);
            std::printf("  pack ahead per worker: %d (0 is the engine's own, 2)\n", packAhead);
            printPuts("raw put", rawPuts, rawPutOthers, rawPutRescues, verbose);
            printPuts("publish", pubPuts, pubOthers, pubRescues, verbose);
            std::printf("  pull fetches: %s; receive buffer %s\n", pullWhole ? "whole objects with a plain GET (--pull-whole-objects)" : "the engine's own (Range GETs of the wanted stretch)",
                        recvBufferKb > 0 ? (std::to_string(recvBufferKb) + " KB").c_str() : "libcurl's own");
            printGets("raw get", rawGets, rawGetOthers, rawGetRescues, verbose);
            printGets("pull", pullGets, pullGetOthers, pullGetRescues, verbose);
        }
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
            int histMax = fetchConnections > 0 ? fetchConnections : lineWorkers;
            for (const auto &p : pullLine) histMax = std::max(histMax, int(p.first));
            std::printf("  pull pack reads in flight (seconds with n in flight):");
            for (size_t n = 0; n < fl.seconds.size() && n <= size_t(histMax); ++n) std::printf(" %zu: %.1f%s", n, fl.seconds[n], n < size_t(histMax) ? "," : "");
            std::printf("; new connections %llu\n", (unsigned long long)(gConnections.load() - connBeforePull));
        }
        std::printf("  pull memory: %llu fetches; at most %llu requests in flight, %llu replies held (%.0f MB of reply bytes at the most), %llu busy threads, %llu files open and unfinished\n", (unsigned long long)r.value.fetches,
                    (unsigned long long)r.value.peakFetching, (unsigned long long)r.value.peakHeld, double(r.value.peakHeldBytes) / 1048576.0, (unsigned long long)r.value.peakBusy, (unsigned long long)r.value.peakOpen);
        if (r.value.fetched != uint64_t(tree.files)) { std::printf("  FAIL: fetched %llu of %d files\n", (unsigned long long)r.value.fetched, tree.files); ++bad; }
    }
    {
        // The raw get above ran before the pull, at the count the pull started at. When the engine chose a higher
        // count, the line is measured again at that count (the set is put again, then read and removed), so the
        // percentage is a same-count comparison. Costs one more put and one more get of --mb.
        int reached = 0;
        for (const auto &p : pullLine) reached = std::max(reached, int(p.first));
        if (totalMb > 0 && reached > fetchLine) {
            std::string err;
            const double putSecs = jdspeed::rawPutSet(rawLine, rawSet, lineWorkers, delayMs, err);
            if (putSecs < 0) { std::printf("  raw put for the second raw get failed: %s\n", err.c_str()); ++bad; }
            else {
                gGetLog.take();
                const double secs = jdspeed::rawGetSet(*s3, rawSet, reached, delayMs, err);
                std::map<std::string, uint64_t> others;
                gGetLog.take(&others);
                jdspeed::rawRemoveSet(*s3, rawSet);
                if (secs < 0) { std::printf("  second raw get failed: %s\n", err.c_str()); ++bad; }
                else {
                    const double again = totalMb / secs;
                    std::printf("  raw get x%-2d %6.1f MB/s  (after the pull, at the highest count the pull reached; %d MB in %.1f s)\n", reached, again, totalMb, secs);
                    std::printf("  pull vs raw get at the same count x%d: %.0f%% (pull %.1f MB/s; the line drifts, so read it with the percentage against x%d, %.0f%%)\n", reached,
                                again > 0 ? 100.0 * pullMbs / again : 0.0, pullMbs, fetchLine, rawGetPar > 0 ? 100.0 * pullMbs / rawGetPar : 0.0);
                }
            }
        }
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
