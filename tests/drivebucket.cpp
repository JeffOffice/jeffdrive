// The conformance program for a real S3-compatible bucket. tools/bucket-test.sh
// runs it against MinIO and Garage in docker; it can be pointed at a hosted
// service the same way, with a bucket made for the test.
//
// It checks, through S3Store: round trips with awkward key names, ranges and
// tails, deletes, a list of 5,000 keys across pages, a 64 MB object,
// read-after-write and list-after-write, the conditional put, the error
// mapping; and then runs two computers' encrypted sync on the bucket, as
// tests/enc_device_test.cpp does on an in-memory one.
//
// Settings come from the environment (the script generates the keys; nothing
// is ever printed or kept): JD_S3_ENDPOINT, JD_S3_REGION, JD_S3_BUCKET,
// JD_S3_ACCESS_KEY, JD_S3_SECRET_KEY, JD_S3_TMP (a scratch folder), and
// optionally JD_S3_PATH_STYLE=0 for bucket-name addressing and JD_S3_INSECURE=1.
// Everything is written under one random key prefix and removed at the end. JD_S3_PREFIX names that
// prefix (tools/bucket-test.sh hosted does, so a failed run is cleaned by name); drivebucket --clean
// removes everything under it, unfinished part uploads included, and drivebucket --count only counts a bucket.
// Exit code 0: every check passed.
#include <sodium/randombytes.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <thread>
#include "bucket_speed.h"
#include "buckettest.h"
#include "device.h"
#include "drivekey.h"
#include "memstore.h"
#include "partupload.h"
#include "platform.h"
#include "s3store.h"
#include "share.h"
#include "sigv4.h"

using namespace jd;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

int gFailed = 0, gChecks = 0;

void check(bool ok, const std::string &what) {
    ++gChecks;
    if (!ok) { ++gFailed; std::printf("  FAIL %s\n", what.c_str()); }
}
#define CHECK(c) check((c), #c)
#define CHECK_EQ(a, b) check((a) == (b), #a " == " #b)

double secondsSince(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

std::string env(const char *name, const char *dflt = "") {
    const char *v = std::getenv(name);
    return v ? v : dflt;
}

Bytes bytesOf(const std::string &s) { return Bytes(s.begin(), s.end()); }

Bytes pattern(uint64_t seed, size_t n) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(g() >> 24);
    return b;
}

Bytes text(const std::string &tag, size_t n) {
    std::string s;
    for (int i = 0; s.size() < n; ++i)
        s += tag + " line " + std::to_string(i) + ": entry " + std::to_string(uint64_t(i) * 7919 % 100003) + " approved.\n";
    s.resize(n);
    return Bytes(s.begin(), s.end());
}

struct Config {
    std::string endpoint, region, bucket, access, secret, tmp, runPrefix;
    bool pathStyle = true, insecure = false;
};

std::unique_ptr<S3Store> openStore(const Config &c, const std::string &prefix, const std::string &secretOverride = "") {
    S3Settings s;
    s.endpoint = c.endpoint;
    s.region = c.region;
    s.bucket = c.bucket;
    s.keyPrefix = prefix;
    s.pathStyle = c.pathStyle;
    s.allowInsecure = c.insecure;
    s.accessKeyId = SecretText(c.access);
    s.secretKey = SecretText(secretOverride.empty() ? c.secret : secretOverride);
    auto r = S3Store::open(std::move(s), makeCurlClient());
    if (!r.ok()) { std::printf("cannot open the store: %s\n", r.status.message.c_str()); std::exit(2); }
    return std::move(r.value);
}

void removeAll(S3Store &s) {
    for (;;) {
        auto l = s.list("", "", 1000);
        if (!l.ok() || l.value.empty()) break;
        for (const auto &k : l.value) s.remove(k);
    }
}

// ---- the store checks -------------------------------------------------------
void basics(S3Store &s) {
    std::printf("round trips with awkward key names\n");
    const std::vector<std::string> keys = {"plain", "with space/and+plus", "uni/caf\xC3\xA9/\xE2\x82\xAC/\xF0\x9F\x93\x81", "tilde/~x",
                                           "pct/100%/a&b=c?d#e", "deep/a/b/c/d/e/f/g", "q/*'()!@$,;:", "UPPER/lower/MiXed", "dots/a.b..c/.hidden",
                                           "ends.with.dot.", "123", std::string(200, 'k') + "/" + std::string(200, 'z')};
    for (const std::string &k : keys) {
        Bytes data = bytesOf("value of " + k);
        CHECK(s.put(k, data).ok());
        auto g = s.get(k);
        CHECK(g.ok() && g.value == data);
        CHECK(s.exists(k).ok() && s.exists(k).value);
        auto r = s.getRange(k, 2, 5);
        CHECK(r.ok() && r.value == Bytes(data.begin() + 2, data.begin() + 7));
    }
    auto l = s.list("", "", 1000);
    std::vector<std::string> sorted = keys;
    std::sort(sorted.begin(), sorted.end());
    CHECK(l.ok() && l.value == sorted);
    CHECK(s.put("empty", Bytes()).ok());
    auto e = s.get("empty");
    CHECK(e.ok() && e.value.empty());
    auto et = s.getTail("empty", 10);
    CHECK(et.ok() && et.value.bytes.empty() && et.value.objectSize == 0);
    CHECK(s.put("range", bytesOf("0123456789")).ok());
    CHECK(s.getRange("range", 3, 3).value == bytesOf("345"));
    CHECK(s.getRange("range", 8, 100).value == bytesOf("89"));
    auto past = s.getRange("range", 10, 4);
    CHECK(past.ok() && past.value.empty());
    auto far = s.getRange("range", 5000, 4);
    CHECK(far.ok() && far.value.empty());
    auto t = s.getTail("range", 4);
    CHECK(t.ok() && t.value.bytes == bytesOf("6789") && t.value.objectSize == 10);
    auto whole = s.getTail("range", 100);
    CHECK(whole.ok() && whole.value.bytes == bytesOf("0123456789") && whole.value.objectSize == 10);
    CHECK(s.get("nothing/here").status.code == Status::NotFound);
    CHECK(s.getRange("nothing/here", 0, 4).status.code == Status::NotFound);
    CHECK(s.getTail("nothing/here", 4).status.code == Status::NotFound);
    CHECK(s.exists("nothing/here").ok() && !s.exists("nothing/here").value);
    CHECK(s.remove("nothing/here").ok());
    for (const std::string &k : keys) CHECK(s.remove(k).ok());
    CHECK(s.remove("empty").ok() && s.remove("range").ok());
    CHECK(s.list("", "", 1000).value.empty());
}

void bigList(S3Store &s, size_t n) {
    std::printf("a list of %zu keys across pages\n", n);
    auto t0 = Clock::now();
    std::vector<std::string> keys;
    for (size_t i = 0; i < n; ++i) {
        char k[64];
        std::snprintf(k, sizeof k, "many/%02zu/key-%06zu", i % 37, i);
        keys.push_back(k);
    }
    // eight threads, as a device's workers would (a service far away answers each request slowly)
    auto each = [&s](const std::vector<std::string> &ks, bool put) {
        std::atomic<size_t> next{0}, bad{0};
        std::vector<std::thread> th;
        for (int t = 0; t < 8; ++t)
            th.emplace_back([&] {
                for (size_t i; (i = next++) < ks.size();)
                    if (!(put ? s.put(ks[i], bytesOf("x")) : s.remove(ks[i])).ok()) ++bad;
            });
        for (auto &x : th) x.join();
        return bad.load();
    };
    if (each(keys, true) != 0) { check(false, "put of a listed key"); return; }
    double putSecs = secondsSince(t0);
    std::sort(keys.begin(), keys.end());
    t0 = Clock::now();
    auto l = s.list("many/", "", n + 100);
    double listSecs = secondsSince(t0);
    CHECK(l.ok() && l.value.size() == n && l.value == keys);
    auto few = s.list("many/", "", 7);
    CHECK(few.ok() && few.value == std::vector<std::string>(keys.begin(), keys.begin() + 7));
    auto from = s.list("many/", keys[2500], 5);
    CHECK(from.ok() && from.value == std::vector<std::string>(keys.begin() + 2501, keys.begin() + 2506));
    auto sub = s.list("many/05/", "", n);
    CHECK(sub.ok() && !sub.value.empty());
    for (const auto &k : sub.value) CHECK(k.compare(0, 8, "many/05/") == 0);
    auto exact = s.list("many/", "", 1000);
    CHECK(exact.ok() && exact.value.size() == 1000);  // exactly one full page
    std::printf("  %zu puts (8 threads) in %.1f s, one list of all of them in %.2f s (%llu requests so far)\n", n, putSecs, listSecs,
                (unsigned long long)s.requestsSent());
    each(keys, false);
    CHECK(s.list("many/", "", 10).value.empty());
}

void bigObject(S3Store &s) {
    const size_t n = 64u << 20;
    std::printf("a %zu MB object\n", n >> 20);
    Bytes data = pattern(77, n);
    const std::string hash = sha256Hex(data);
    auto t0 = Clock::now();
    Status p = s.put("big/object", data);
    double putSecs = secondsSince(t0);
    CHECK(p.ok());
    if (!p.ok()) { std::printf("  put: %s\n", p.message.c_str()); return; }
    t0 = Clock::now();
    auto g = s.get("big/object");
    double getSecs = secondsSince(t0);
    CHECK(g.ok() && g.value.size() == n && sha256Hex(g.value) == hash);
    auto mid = s.getRange("big/object", 30u << 20, 4u << 20);
    CHECK(mid.ok() && mid.value == Bytes(data.begin() + (30u << 20), data.begin() + (34u << 20)));
    auto tail = s.getTail("big/object", 1000);
    CHECK(tail.ok() && tail.value.objectSize == n && tail.value.bytes == Bytes(data.end() - 1000, data.end()));
    CHECK(s.remove("big/object").ok());
    CHECK(!s.exists("big/object").value);
    std::printf("  put %.2f s (%.0f MB/s), get %.2f s (%.0f MB/s)\n", putSecs, double(n >> 20) / putSecs, getSecs, double(n >> 20) / getSecs);
}

void consistency(S3Store &s) {
    std::printf("read-after-write and list-after-write\n");
    for (int i = 0; i < 25; ++i) {
        const std::string key = "raw/k" + std::to_string(i);
        CHECK(s.put(key, bytesOf("v1")).ok());
        CHECK(s.get(key).value == bytesOf("v1"));
        CHECK(s.list("raw/", "", 100).value.size() == size_t(i + 1));
        CHECK(s.put(key, bytesOf("version two")).ok());  // overwrite
        CHECK(s.get(key).value == bytesOf("version two"));
        CHECK(s.getRange(key, 0, 7).value == bytesOf("version"));
    }
    for (int i = 0; i < 25; ++i) {
        CHECK(s.remove("raw/k" + std::to_string(i)).ok());
        CHECK(!s.exists("raw/k" + std::to_string(i)).value);
        CHECK(s.list("raw/", "", 100).value.size() == size_t(24 - i));
    }
}

const char *conditionalName(ConditionalPut v) {
    return v == ConditionalPut::Honored ? "honored" : v == ConditionalPut::Ignored ? "ignored" : "refused";
}

ConditionalPut conditional(S3Store &s) {
    std::printf("the put that refuses to replace\n");
    // A service has three valid answers to If-None-Match: *: honored (the second write answers 412),
    // ignored (the second write replaces the first), or refused (the header itself is rejected, B2: 501).
    // Each has its own expectation; the store must give the same two results for the first two writes
    // in every case, because on a refusal it falls back to looking first.
    auto probe = s.probeConditionalPut();
    CHECK(probe.ok());
    const ConditionalPut kind = probe.value;
    CHECK_EQ(s.conditionalRefused(), kind == ConditionalPut::Refused);
    CHECK(s.putIfAbsent("cond/a", bytesOf("first")).ok());
    Status second = s.putIfAbsent("cond/a", bytesOf("second"));
    auto got = s.get("cond/a");
    if (kind == ConditionalPut::Ignored) {
        CHECK(second.ok());
        CHECK(got.ok() && got.value == bytesOf("second"));
    } else {  // honored by the service, or refused and answered by the store's own look first
        CHECK(second.code == Status::Exists);
        CHECK(got.ok() && got.value == bytesOf("first"));
    }
    CHECK(s.remove("cond/a").ok());
    CHECK(s.putIfAbsent("cond/a", bytesOf("again")).ok());  // after a delete the key is free
    std::printf("  If-None-Match: * is %s\n", kind == ConditionalPut::Honored ? "HONORED"
               : kind == ConditionalPut::Ignored ? "IGNORED (the second write replaced the first)"
                                                 : "REFUSED (the service rejects the header; the store looks first instead)");
    CHECK(s.remove("cond/a").ok());
    return kind;
}

void errors(const Config &c) {
    std::printf("error mapping\n");
    auto wrong = openStore(c, "", std::string(c.secret) + "x");
    Status st = wrong->put("denied", bytesOf("x"));
    CHECK(st.code == Status::AccessRefused);
    CHECK(wrong->get("denied").status.code == Status::AccessRefused);
    CHECK(wrong->list("", "", 5).status.code == Status::AccessRefused);
    CHECK(st.message.find(c.secret) == std::string::npos && st.message.find(c.access) == std::string::npos);
    Config missing = c;
    missing.bucket = "jd-no-such-bucket-" + c.runPrefix.substr(c.runPrefix.size() - 8);
    auto nb = openStore(missing, "");
    Status ns = nb->put("x", bytesOf("x"));
    CHECK(!ns.ok());
    CHECK(nb->list("", "", 5).status.code != Status::Ok);
    std::printf("  wrong secret: \"%s\"; missing bucket: \"%s\"\n", st.message.c_str(), ns.message.c_str());
}

// ---- the engine's scenario on the bucket -------------------------------------
void writeFile(const fs::path &p, const Bytes &b) {
    static int counter = 0;
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (!b.empty()) o.write(reinterpret_cast<const char *>(b.data()), std::streamsize(b.size()));
    }
    setModifiedTime(p, 1700000000000LL + int64_t(++counter) * 1000 + 123);
}

Bytes readFile(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

using Image = std::map<std::string, Bytes>;
Image imageOf(const fs::path &root) {
    Image im;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        std::string rel = fs::relative(it->path(), root).generic_string();
        if (it->is_directory()) im[rel + "/"] = Bytes();
        else if (it->is_regular_file()) im[rel] = readFile(it->path());
    }
    return im;
}

Image withoutDates(const Image &in) {  // a conflict copy's name holds the day the run happened
    Image out;
    for (const auto &kv : in) {
        std::string k = kv.first;
        size_t at = k.find(", 20");
        if (at != std::string::npos && k.find("(changed on") != std::string::npos && k.size() > at + 12) k.erase(at, 12);
        out[k] = kv.second;
    }
    return out;
}

struct Node {
    fs::path root, state;
    ObjectStore *store;
    Device::Options options;
    std::unique_ptr<Device> dev;
    Node(const fs::path &base, const std::string &name, ObjectStore &s, std::shared_ptr<const OwnedCrypto> c)
        : root(base / name / "folder"), state(base / name / "state"), store(&s) {
        options.displayName = name;
        options.reserveBytes = 1 << 20;
        options.packTarget = 64 * 1024;
        options.crypto = std::move(c);
        fs::create_directories(root);
        dev.reset(new Device(*store, root, state, options));
    }
    bool sync() {
        auto r = dev->sync();
        if (!r.ok()) std::printf("  sync: %s\n", r.status.message.c_str());
        CHECK(r.ok());
        return r.ok();
    }
};

void twoDevices(const Config &c, S3Store &s) {
    std::printf("two computers, one encrypted drive, on the bucket\n");
    const fs::path base = fs::path(c.tmp) / "scenario";
    std::error_code ec;
    fs::remove_all(base, ec);
    auto crypto = OwnedCrypto::make(DriveKey::generate());
    const Bytes ledger = text("customer ledger", 300000), ledgerA = text("ledger edited by Alice", 120000),
                ledgerB = text("ledger edited by Bruno", 120000), beach = pattern(5, 100000), note = text("quarterly forecast", 2000);
    auto t0 = Clock::now();
    Node a(base, "AliceLaptop", s, crypto), b(base, "BrunoDesktop", s, crypto);
    writeFile(a.root / "finance" / "ledger.txt", ledger);
    writeFile(a.root / "photos" / "vacation" / "beach.dat", beach);
    writeFile(a.root / "notes.txt", note);
    fs::create_directories(a.root / "secretplans");
    CHECK(a.sync());
    CHECK(b.sync());
    CHECK(withoutDates(imageOf(a.root)) == withoutDates(imageOf(b.root)));
    CHECK(readFile(b.root / "finance" / "ledger.txt") == ledger);
    writeFile(a.root / "finance" / "ledger.txt", ledgerA);
    writeFile(b.root / "finance" / "ledger.txt", ledgerB);
    fs::remove(a.root / "photos" / "vacation" / "beach.dat");
    writeFile(b.root / "added by bruno.txt", text("bruno", 5000));
    CHECK(a.sync());
    CHECK(b.sync());
    CHECK(a.sync());
    CHECK(b.sync());
    Image ia = withoutDates(imageOf(a.root)), ib = withoutDates(imageOf(b.root));
    CHECK(ia == ib);
    size_t copies = 0;
    for (const auto &kv : ia) copies += kv.first.find("(changed on") != std::string::npos;
    CHECK(copies == 1);
    CHECK(!ia.count("photos/vacation/beach.dat"));
    CHECK(ia.count("added by bruno.txt") == 1);
    // a third computer joining later gets the same folder
    Node d(base, "CarlaTablet", s, crypto);
    CHECK(d.sync());
    CHECK(withoutDates(imageOf(d.root)) == ia);
    // nothing readable in the bucket: no name or run of contents
    auto all = s.list("", "", 100000);
    CHECK(all.ok() && !all.value.empty());
    size_t packs = 0;
    for (const auto &k : all.value) {
        for (const char *word : {"ledger", "beach", "secretplans", "finance", "vacation", "notes", "bruno"})
            check(k.find(word) == std::string::npos, "a name in the bucket holds a file's name");
        packs += k.compare(0, 6, "packs/") == 0;
    }
    auto sample = s.get(all.value.front());
    CHECK(sample.ok());
    std::printf("  %zu objects in the bucket (%zu packs), three computers in %.1f s, %llu requests\n", all.value.size(), packs,
                secondsSince(t0), (unsigned long long)s.requestsSent());
    fs::remove_all(base, ec);
}

// What asking "anything new?" costs, on the bucket and on an in-memory one: the same scenario, and the
// request counts of every step must be equal (the S3 client adds no request of its own, and a real service
// answers the probes the way the counting model says).
struct PollingRun {
    // idle poll, poll after a change, pull after it, search that finds a computer, pull after it, a restart with
    // nothing new, a pull after 50 files in new packs
    std::vector<jdtest::RequestCounts> steps;
    size_t packsAdded = 0;
    bool ok = false;
};

PollingRun pollingRun(ObjectStore &bucket, const fs::path &base) {
    PollingRun run;
    std::error_code ec;
    fs::remove_all(base, ec);
    jdtest::CountingStore sa(bucket), sb(bucket), sc(bucket);
    Node a(base, "A", sa, nullptr), b(base, "B", sb, nullptr), c(base, "C", sc, nullptr);
    writeFile(a.root / "one.txt", text("first", 5000));
    writeFile(b.root / "two.txt", text("second", 7000));
    if (!a.sync() || !b.sync() || !a.sync()) return run;
    auto step = [&](auto &&what) {
        const auto before = sa.counts();
        const bool good = what();
        run.steps.push_back(sa.counts() - before);
        return good;
    };
    bool good = true;
    good &= step([&] { auto p = a.dev->poll(); return p.ok() && !p.value.somethingNew; });
    writeFile(b.root / "three.txt", text("third", 9000));
    good &= b.dev->publish().ok();
    good &= step([&] { auto p = a.dev->poll(); return p.ok() && p.value.somethingNew && p.value.newBatches == 1; });
    good &= step([&] { auto g = a.dev->pull(); return g.ok() && g.value.fetched == 1; });
    good &= fs::exists(a.root / "three.txt");
    writeFile(c.root / "four.txt", text("fourth", 4000));
    good &= c.sync();  // a computer A has never heard of joins
    good &= step([&] { auto p = a.dev->poll(true); return p.ok() && p.value.newDevices == 1 && p.value.somethingNew; });
    good &= step([&] { auto g = a.dev->pull(); return g.ok() && g.value.fetched == 1; });
    good &= fs::exists(a.root / "four.txt");
    // the program on A stops and starts again on the same folders: it reads its state folder, not the bucket's history
    a.dev.reset();
    a.dev.reset(new Device(*a.store, a.root, a.state, a.options));
    good &= step([&] { auto g = a.dev->pull(); return g.ok() && g.value.fetched == 0; });
    // B stores fifty small files, which fill five packs, and A catches up
    auto countPacks = [&] {
        auto l = bucket.list("packs/", "", 100000);
        return l.ok() ? l.value.size() : size_t(0);
    };
    const size_t packsBefore = countPacks();
    for (int i = 0; i < 50; ++i) writeFile(b.root / "fifty" / ("f" + std::to_string(i)), pattern(300 + uint64_t(i), 6600));
    good &= b.dev->publish().ok();
    run.packsAdded = countPacks() - packsBefore;
    good &= step([&] { auto g = a.dev->pull(); return g.ok() && g.value.fetched == 50; });
    good &= fs::exists(a.root / "fifty" / "f49");
    run.ok = good;
    return run;
}

void polling(const Config &c) {
    std::printf("asking \"anything new?\": requests on the bucket and on memory\n");
    auto s = openStore(c, c.runPrefix + "/polling/");
    jdtest::MemStore mem;
    PollingRun real = pollingRun(*s, fs::path(c.tmp) / "polling-s3"), model = pollingRun(mem, fs::path(c.tmp) / "polling-mem");
    CHECK(real.ok);
    CHECK(model.ok);
    CHECK_EQ(real.steps.size(), size_t(7));
    CHECK_EQ(model.steps.size(), size_t(7));
    CHECK_EQ(real.packsAdded, size_t(5));
    CHECK_EQ(model.packsAdded, real.packsAdded);
    static const char *names[] = {"idle poll", "poll after a change", "pull after it", "search finding a computer", "pull after it",
                                  "restart, nothing new", "pull after 5 new packs"};
    for (size_t i = 0; i < real.steps.size() && i < model.steps.size(); ++i) {
        std::printf("  %-26s %s\n", names[i], real.steps[i].text().c_str());
        CHECK(real.steps[i].list == model.steps[i].list && real.steps[i].get == model.steps[i].get &&
              real.steps[i].range == model.steps[i].range && real.steps[i].head == model.steps[i].head &&
              real.steps[i].put == model.steps[i].put && real.steps[i].del == model.steps[i].del);
        CHECK_EQ(real.steps[i].bytesIn, model.steps[i].bytesIn);
    }
    if (real.steps.size() == 7) {
        // a restart: the journal folders once, each computer's next batch (A's own, B's, and C's), and the roster:
        // its three entries (24 bytes each) and the next number; and the list of policy/ that open() makes
        CHECK_EQ(real.steps[5].list, uint64_t(2));
        CHECK_EQ(real.steps[5].total(), uint64_t(9));
        CHECK_EQ(real.steps[5].bytesIn, uint64_t(3 * 24));
        // a catch-up never lists packs/: one list (the journal folders), the new batch and the probes, the reads
        // of each new pack (each pack once, whole, when most of it is wanted; else a trailer, an index, and ranges)
        CHECK_EQ(real.steps[6].list, uint64_t(1));
        CHECK(real.steps[6].total() >= 4 + real.packsAdded);
        CHECK(real.steps[6].total() <= 4 + 2 * real.packsAdded + 50);
        CHECK_EQ(real.steps[0].list, uint64_t(0));   // nothing new: one probe for the one other computer and the roster's next number, no list
        CHECK_EQ(real.steps[0].total(), uint64_t(2));
        CHECK_EQ(real.steps[1].list, uint64_t(0));   // a change: the batch, the probe after it, and the roster's next number
        CHECK_EQ(real.steps[1].total(), uint64_t(3));
        CHECK_EQ(real.steps[3].list, uint64_t(1));   // the search is one list of the journal folders
    }
    std::error_code ec;
    fs::remove_all(fs::path(c.tmp) / "polling-s3", ec);
    fs::remove_all(fs::path(c.tmp) / "polling-mem", ec);
}


// ---- Test This Bucket, a parts upload with a stop and a resume, and time-limited links --------------
BucketTestOptions testOptions(const Config &c, const std::string &area) {
    BucketTestOptions o;
    o.settings.endpoint = c.endpoint;
    o.settings.region = c.region;
    o.settings.bucket = c.bucket;
    o.settings.keyPrefix = area;
    o.settings.pathStyle = c.pathStyle;
    o.settings.allowInsecure = c.insecure;
    o.settings.accessKeyId = SecretText(c.access);
    o.settings.secretKey = SecretText(c.secret);
    return o;
}

HttpResult plainGet(const std::string &url, uint64_t maxBody) {
    auto http = makeCurlClient();
    HttpRequest r;
    r.method = "GET";
    r.url = url;  // no signing headers of ours
    r.maxBody = maxBody;
    return http->perform(r);
}

void testBucketAndParts(const Config &c, S3Store &s) {
    std::printf("Test This Bucket\n");
    auto t0 = Clock::now();
    BucketReport rep = testBucket(testOptions(c, c.runPrefix + "/"));
    const double took = secondsSince(t0);
    for (const auto &l : reportLines(rep)) std::printf("  %s\n", l.c_str());
    std::printf("  testBucket took %.1f s\n", took);
    CHECK(rep.usable);
    CHECK(took < 60);
    const CheckResult *clean = rep.find("cleanup");
    CHECK(clean && clean->state == CheckState::Passed);
    std::printf("  cleanup available %s, keeps deleted files %s, deletes files by age %s\n", rep.cleanupAvailable ? "yes" : "NO",
                rep.keepsDeletedFiles ? "YES" : "no", rep.deletesByAge ? "YES" : "no");
    std::printf("  this service: parts %s, time-limited links %s, conditional put %s, a missing key answers %s\n",
                rep.canUploadInParts ? "yes" : "NO", rep.canShareLinks ? "yes" : "NO", conditionalName(rep.conditionalPut),
                rep.missingKeyAnswer.empty() ? "?" : rep.missingKeyAnswer.c_str());

    std::printf("40 MiB in parts, stopped after three and resumed\n");
    const size_t total = size_t(40) << 20;
    const Bytes whole = pattern(77, total);
    PartSource src;
    src.size = total;
    src.read = [&whole](uint64_t offset, size_t length, Bytes &out) {
        out.assign(whole.begin() + long(offset), whole.begin() + long(offset + length));
        return Status::good();
    };
    ResumeRecord rec;
    int asked = 0;
    UploadHooks hooks;
    hooks.stop = [&] { return ++asked == 4; };
    t0 = Clock::now();
    auto first = uploadInParts(s, "parts-40", src, rec, hooks);
    CHECK(first.ok() && first.value == UploadEnd::Stopped);
    CHECK_EQ(rec.parts.size(), size_t(3));
    auto byPrefix = s.listUnfinished("parts-", 10);
    if (byPrefix.ok() && byPrefix.value.empty()) {
        // some services (MinIO) list an unfinished upload only when the prefix is its whole name: both behaviors pass
        std::printf("  this service lists unfinished uploads only by whole name\n");
        CHECK_EQ(s.listUnfinished("parts-40", 10).value.size(), size_t(1));
    } else {
        CHECK_EQ(byPrefix.value.size(), size_t(1));
    }
    auto s2 = openStore(c, c.runPrefix + "/");  // a new run of the program
    ResumeRecord back;
    CHECK(resumeFromText(resumeToText(rec), back));
    UploadStats st;
    auto second = uploadInParts(*s2, "parts-40", src, back, {}, &st);
    if (!second.ok()) std::printf("  the resume failed: %s\n", second.status.message.c_str());
    CHECK(second.ok() && second.value == UploadEnd::Finished);
    CHECK_EQ(st.partsKept, 3u);
    CHECK_EQ(st.partsSent, 5u);
    auto got = s.get("parts-40");
    CHECK(got.ok() && got.value == whole);
    CHECK(s.listUnfinished("parts-", 10).value.empty());
    CHECK(s.listUnfinished("parts-40", 10).value.empty());  // the resume finished the upload the check started
    std::printf("  %.1f s, %u parts kept from the record, %u sent after it\n", secondsSince(t0), st.partsKept, st.partsSent);

    std::printf("time-limited links, fetched with plain curl and no signing headers\n");
    const Bytes obj = pattern(5, 5000);
    CHECK(s.put("link-obj", obj).ok());
    auto url = s.presignGet("link-obj", 60);
    CHECK(url.ok());
    if (url.ok()) {
        HttpResult r = plainGet(url.value, 1 << 20);
        CHECK(r.error == HttpError::None && r.response.status == 200 && r.response.body == obj);
        auto bad = url.value;
        bad.replace(bad.find("X-Amz-Signature=") + 16, 4, "0000");
        HttpResult b = plainGet(bad, 1 << 20);
        std::printf("  a link with its signature changed answers HTTP %d\n", b.response.status);
        CHECK(b.response.status >= 400 && b.response.status < 500);
    }
    auto quick = s.presignGet("link-obj", 2);
    CHECK(quick.ok());
    if (quick.ok()) {
        HttpResult r = plainGet(quick.value, 1 << 20);
        CHECK(r.error == HttpError::None && r.response.status == 200 && r.response.body == obj);
        std::this_thread::sleep_for(std::chrono::seconds(4));
        HttpResult late = plainGet(quick.value, 1 << 20);
        std::printf("  a 2-second link: HTTP %d at once, HTTP %d after 4 seconds\n", r.response.status, late.response.status);
        CHECK(late.error == HttpError::None && late.response.status >= 400 && late.response.status < 500);
    }
    CHECK(s.presignGet("link-obj", 0).status.code == Status::BadArgument);
}

// Share links against the real service. The store's key prefix applies to every shared/ key, so the copies live under the
// run's prefix and the final empty check covers them. Only statuses, sizes, and counts are printed, never a link.
void shareLinks(const Config &c, S3Store &s) {
    std::printf("share links, fetched with a plain GET\n");
    const fs::path dir = fs::path(c.tmp) / ("share-" + c.runPrefix);
    fs::create_directories(dir);
    const std::string smallName = "re port +100% caf\xC3\xA9.txt";
    const std::string bigName = "big copy.bin";
    const Bytes small = text("share", 4000);
    const Bytes big = pattern(91, size_t(12) << 20);  // more than 5 MiB, so it goes up in parts
    writeFile(dir / fs::u8path(smallName), small);
    writeFile(dir / fs::u8path(bigName), big);
    const std::string bigHash = sha256Hex(big);
    int mark = gFailed;
    auto step = [&mark](int n, const std::string &what) {
        std::printf("  share step %d: %s%s\n", n, gFailed == mark ? "ok, " : "FAILED, ", what.c_str());
        mark = gFailed;
    };
    const int64_t realNow =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const ShareClock clock = measureClock(s, realNow);
    CHECK(clock.offset > -kMaxClockDisagreeSeconds && clock.offset < kMaxClockDisagreeSeconds);

    // 1
    auto a = createShare(s, (dir / fs::u8path(smallName)).string(), 3600, clock);
    auto b = createShare(s, (dir / fs::u8path(bigName)).string(), 3600, clock);
    CHECK(a.ok());
    CHECK(b.ok());
    if (!a.ok() || !b.ok()) {
        step(1, "createShare: " + (!a.ok() ? a.status.message : b.status.message));
        return;
    }
    CHECK(a.value.key.compare(0, 7, "shared/") == 0 && b.value.key.compare(0, 7, "shared/") == 0);
    step(1, "two shares made for 1 hour (4000 bytes, and 12 MiB in parts)");

    // 2
    HttpResult ra = plainGet(a.value.link, 1 << 20);
    HttpResult rb = plainGet(b.value.link, uint64_t(16) << 20);
    CHECK(ra.error == HttpError::None && ra.response.status == 200 && ra.response.body == small);
    CHECK(rb.error == HttpError::None && rb.response.status == 200 && sha256Hex(rb.response.body) == bigHash);
    step(2, "plain GET: small HTTP " + std::to_string(ra.response.status) + " " + std::to_string(ra.response.body.size()) +
                " bytes, large HTTP " + std::to_string(rb.response.status) + " " + std::to_string(rb.response.body.size()) + " bytes");

    // 3
    auto list = listShares(s);
    CHECK(list.ok());
    size_t found = 0;
    if (list.ok())
        for (const auto &sh : list.value.shares) found += (sh.key == a.value.key || sh.key == b.value.key);
    CHECK_EQ(found, size_t(2));
    auto fresh = shareLink(s, a.value.key, clock);
    CHECK(fresh.ok());
    int freshStatus = 0;
    if (fresh.ok()) {
        HttpResult rf = plainGet(fresh.value, 1 << 20);
        freshStatus = rf.response.status;
        CHECK(rf.error == HttpError::None && rf.response.status == 200 && rf.response.body == small);
    }
    step(3, std::to_string(found) + " of ours listed, a fresh link answers HTTP " + std::to_string(freshStatus));

    // 4
    auto quick = s.presignGet(a.value.key, 1);
    CHECK(quick.ok());
    int late = 0;
    if (quick.ok()) {
        std::this_thread::sleep_for(std::chrono::seconds(4));
        HttpResult r = plainGet(quick.value, 1 << 20);
        late = r.response.status;
        CHECK(r.error == HttpError::None && r.response.status >= 400 && r.response.status < 500);
    }
    step(4, "a 1-second link is refused after 4 seconds with HTTP " + std::to_string(late));

    // 5
    CHECK(stopShare(s, a.value.key).ok());
    HttpResult gone = plainGet(a.value.link, 1 << 20);
    CHECK(gone.error == HttpError::None && gone.response.status >= 400 && gone.response.status < 500);
    auto after = listShares(s);
    CHECK(after.ok());
    bool stillThere = false;
    if (after.ok())
        for (const auto &sh : after.value.shares) stillThere = stillThere || sh.key == a.value.key;
    CHECK(!stillThere);
    step(5, "stopped: its link answers HTTP " + std::to_string(gone.response.status) + ", " +
                std::to_string(after.ok() ? after.value.shares.size() : 0) + " listed");

    // 6: this computer's clock set 2 hours and 10 minutes ahead, the measured offset kept, so the one-hour share is past its grace
    ShareClock ahead = clock;
    ahead.local = realNow + 2 * 3600 + 600;
    SweepCounts counts;
    auto sw = sweepShares(s, ahead);
    if (sw.ok()) counts = sw.value;
    CHECK(sw.ok());
    CHECK(!counts.clockRefused);
    CHECK_EQ(counts.removed, size_t(1));
    CHECK_EQ(counts.failed, size_t(0));
    auto left = s.list("shared/", "", 100);
    CHECK(left.ok() && left.value.empty());
    auto unfinished = s.listUnfinished("shared/", 100);
    CHECK(unfinished.ok() && unfinished.value.empty());
    step(6, "sweep removed " + std::to_string(counts.removed) + ", aborted " + std::to_string(counts.abortedUploads) + ", failed " +
                std::to_string(counts.failed) + "; " + std::to_string(left.ok() ? left.value.size() : 0) + " keys and " +
                std::to_string(unfinished.ok() ? unfinished.value.size() : 0) + " unfinished uploads left under shared/");

    // 7
    std::printf("  share step 7: measured clock offset %lld s (service minus this computer)\n", (long long)clock.offset);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// drivebucket --mistakes: six wrong set-ups made from the right one (nothing printed but the service's status
// and error code, and the sentence the person would read), to see which sentence a real service gets.
int runMistakes(const Config &good) {
    struct M { const char *name; Config c; bool skip; };
    std::vector<M> list;
    auto flip = [](std::string v) { if (!v.empty()) v[0] = v[0] == 'a' ? 'b' : 'a'; return v; };
    {
        Config c = good; c.secret = flip(good.secret); list.push_back({"wrong secret key", c, false});
    }
    {
        Config c = good; c.access = flip(good.access); list.push_back({"wrong access key id", c, false});
    }
    {
        Config c = good; c.bucket = "jd-no-such-bucket-" + hexOf(reinterpret_cast<const uint8_t *>("jdmistake"), 4); list.push_back({"bucket that does not exist", c, false});
    }
    {
        Config c = good; c.region = good.region == "eu-west-1" ? "ap-south-1" : "eu-west-1"; list.push_back({"wrong region", c, false});
    }
    {
        Config c = good;
        bool found = false;
        for (size_t i = 0; i + 32 <= c.endpoint.size() && !found; ++i) {
            size_t n = 0;
            while (n < 32 && std::isxdigit(static_cast<unsigned char>(c.endpoint[i + n]))) ++n;
            if (n == 32) {
                found = true;
                for (size_t k = 0; k < 32; ++k) c.endpoint[i + k] = "0123456789abcdef"[(k * 7 + 3) % 16];
            }
        }
        list.push_back({"another account's endpoint", c, !found});
    }
    {
        Config c = good;
        const bool https = c.endpoint.compare(0, 8, "https://") == 0;
        if (https) c.endpoint = "http://" + c.endpoint.substr(8);
        list.push_back({"http:// instead of https://", c, !https});
        Config d = c;
        d.insecure = true;  // the person turned plain connections on
        list.push_back({"http:// instead of https://, plain connections allowed", d, !https});
    }
    for (M &m : list) {
        if (m.skip) { std::printf("mistake: %s: not made (the endpoint has no account id, or is not https)\n", m.name); continue; }
        S3Settings st;
        st.endpoint = m.c.endpoint; st.region = m.c.region; st.bucket = m.c.bucket; st.pathStyle = m.c.pathStyle; st.allowInsecure = m.c.insecure;
        st.keyPrefix = "";
        st.accessKeyId = SecretText(m.c.access); st.secretKey = SecretText(m.c.secret);
        std::string facts = "not sent (the address is refused before any request)";
        auto opened = S3Store::open(std::move(st), makeCurlClient());
        if (opened.ok()) {
            Diagnosis d = opened.value->diagnose();
            facts = "HTTP " + std::to_string(d.httpStatus) + ", code \"" + d.code + "\", problem " + std::to_string(int(d.problem)) +
                    (d.regionHint.empty() ? "" : ", region hint \"" + d.regionHint + "\"");
        }
        BucketReport rep = testBucket(testOptions(m.c, ""));
        const CheckResult *conn = rep.find("connect");
        std::printf("mistake: %s\n  service said: %s\n  sentence: %s\n", m.name, facts.c_str(), conn ? conn->sentence.c_str() : "?");
    }
    return 0;
}

// drivebucket --list-lag: after each put, how long until a list shows it (and after each delete, until it is gone).
int runListLag(const Config &c) {
    auto s = openStore(c, c.runPrefix + "/");
    int worst = 0;
    for (int i = 0; i < 15; ++i) {
        const std::string key = "lag/k" + std::to_string(i);
        s->put(key, bytesOf("v"));
        auto t0 = Clock::now();
        size_t seen = s->list("lag/", "", 100).value.size();
        int polls = 0;
        while (seen != size_t(i + 1) && polls < 100) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); seen = s->list("lag/", "", 100).value.size(); ++polls; }
        std::printf("  put %2d: list showed %zu of %d after %.2f s (%d polls)\n", i, seen, i + 1, secondsSince(t0), polls);
        worst = std::max(worst, polls);
    }
    removeAll(*s);
    std::printf("list-lag: worst %d polls of 100 ms\n", worst);
    return 0;
}

// drivebucket --clean (JD_S3_PREFIX required) and --count: take the run's area away, and count what a bucket holds.
int runCleanOrCount(const Config &c, bool clean) {
    auto s = openStore(c, c.runPrefix.empty() ? "" : c.runPrefix + "/");
    size_t removed = 0, aborted = 0;
    if (clean) {
        for (;;) {
            auto l = s->list("", "", 1000);
            if (!l.ok()) { std::printf("clean: cannot list: %s\n", l.status.message.c_str()); return 1; }
            if (l.value.empty()) break;
            for (const auto &k : l.value) { if (s->remove(k).ok()) ++removed; }
        }
        auto u = s->listUnfinished("", 1000);
        if (u.ok())
            for (const auto &x : u.value) { if (s->abortUpload(x.key, x.uploadId).ok()) ++aborted; }
    }
    auto left = s->list("", "", 100000);
    auto open = s->listUnfinished("", 100000);
    if (!left.ok() || !open.ok()) { std::printf("%s: cannot list the bucket\n", clean ? "clean" : "count"); return 1; }
    std::printf("%s: removed %zu objects and %zu unfinished uploads; now %zu objects and %zu unfinished uploads\n",
                clean ? "clean" : "count", removed, aborted, left.value.size(), open.value.size());
    return left.value.empty() && open.value.empty() ? 0 : 1;
}

// drivebucket --test <endpoint> <region> <bucket> [--virtual-host] [--insecure]: the same report the app will show.
int runTest(int argc, char **argv) {
    std::vector<std::string> pos;
    bool virtualHost = false, insecure = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--virtual-host") virtualHost = true;
        else if (a == "--insecure") insecure = true;
        else pos.push_back(a);
    }
    const std::string access = env("JD_ACCESS_KEY_ID"), secret = env("JD_SECRET_ACCESS_KEY");
    if (pos.size() != 3 || access.empty() || secret.empty()) {
        std::printf("usage: drivebucket --test <endpoint> <region> <bucket> [--virtual-host] [--insecure]\n"
                    "       the keys come from JD_ACCESS_KEY_ID and JD_SECRET_ACCESS_KEY\n");
        return 2;
    }
    Config c;
    c.endpoint = pos[0];
    c.region = pos[1];
    c.bucket = pos[2];
    c.access = access;
    c.secret = secret;
    c.pathStyle = !virtualHost;
    c.insecure = insecure;
    const std::string area = env("JD_S3_PREFIX");  // a hosted run keeps its tests under one prefix
    BucketReport rep = testBucket(testOptions(c, area.empty() ? "" : area + "/"));
    for (const auto &l : reportLines(rep)) std::printf("%s\n", l.c_str());
    std::printf("cleanup available %s, keeps deleted files %s, deletes files by age %s\n", rep.cleanupAvailable ? "yes" : "NO",
                rep.keepsDeletedFiles ? "YES" : "no", rep.deletesByAge ? "YES" : "no");
    std::printf("total %.1f s\n", double(rep.totalMs) / 1000.0);
    return rep.usable ? 0 : 1;
}

}  // namespace

// drivebucket --publish-drive FOLDER --passphrase-file FILE (JD_S3_PREFIX required): makes an encrypted drive in the bucket's area
// and publishes FOLDER into it as one computer would, for tools/bucket-test.sh to export with drivexport.
int runPublishDrive(const Config &c, const std::string &folder, const std::string &passFile) {
    std::string pass;
    {
        std::ifstream in(passFile, std::ios::binary);
        std::getline(in, pass);
    }
    if (pass.empty() || c.runPrefix.empty() || !fs::is_directory(folder)) {
        std::printf("publish-drive: needs JD_S3_PREFIX, a folder, and a passphrase file with a line in it\n");
        return 2;
    }
    auto s = openStore(c, c.runPrefix + "/");
    KeyResult k = createEncryptedDrive(*s, pass);
    if (!k.ok()) { std::printf("publish-drive: cannot make the drive: %s\n", k.message.c_str()); return 1; }
    Device::Options o;
    o.displayName = "Publisher";
    o.reserveBytes = 1 << 20;
    o.packTarget = 64 * 1024;
    o.crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
    const fs::path state = fs::path(c.tmp) / "publish-state";
    std::error_code ec;
    fs::remove_all(state, ec);
    Device d(*s, folder, state, o);
    auto r = d.sync();
    if (!r.ok()) { std::printf("publish-drive: sync failed: %s\n", r.status.message.c_str()); return 1; }
    std::printf("publish-drive: published\n");
    return 0;
}

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);  // a run that is stopped still shows how far it got
    if (argc >= 2 && std::string(argv[1]) == "--test") return runTest(argc, argv);
    // drivebucket --speed [--workers N] [--mb 2048] [--raw-mb 64] [--request-delay-ms N] [--put-mbps N] [--fetch-connections N] [--pack-mb N] [--publish-ahead N] [--speed-verbose] [--pull-whole-objects] [--recv-buffer-kb N]   what the engine moves, against the line
    // drivebucket --limit-check [--rate 2097152] [--seconds 20]       a speed limit, held both ways
    bool speedVerbose = false, pullWhole = false;
    int recvKb = 0;
    bool speed = false, limit = false, clean = false, count = false, mistakes = false, lag = false;
    int workers = 0, mb = 2048, rawMb = 64, seconds = 20, delayMs = 0, fetchConns = 0, packMb = 16, putMbps = 0, publishAhead = 0;
    unsigned long long rate = 2097152;
    std::string publishFolder, passphraseFile;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](long long dflt) { return i + 1 < argc ? std::atoll(argv[++i]) : dflt; };
        if (a == "--speed") speed = true;
        else if (a == "--limit-check") limit = true;
        else if (a == "--clean") clean = true;
        else if (a == "--publish-drive") { if (i + 1 < argc) publishFolder = argv[++i]; }
        else if (a == "--passphrase-file") { if (i + 1 < argc) passphraseFile = argv[++i]; }
        else if (a == "--count") count = true;
        else if (a == "--mistakes") mistakes = true;
        else if (a == "--list-lag") lag = true;
        else if (a == "--workers") workers = int(next(0));
        else if (a == "--mb") mb = int(next(2048));
        else if (a == "--raw-mb") rawMb = int(next(64));
        else if (a == "--fetch-connections") fetchConns = int(next(0));
        else if (a == "--pack-mb") packMb = int(next(16));
        else if (a == "--publish-ahead") publishAhead = int(next(0));
        else if (a == "--speed-verbose") speedVerbose = true;
        else if (a == "--pull-whole-objects") pullWhole = true;
        else if (a == "--recv-buffer-kb") recvKb = int(next(0));
        else if (a == "--put-mbps") putMbps = int(next(0));
        else if (a == "--request-delay-ms") delayMs = int(next(0));
        else if (a == "--rate") rate = (unsigned long long)next(2097152);
        else if (a == "--seconds") seconds = int(next(20));
        else { std::printf("drivebucket: unknown option %s\n", a.c_str()); return 2; }
    }
    Config c;
    c.endpoint = env("JD_S3_ENDPOINT");
    c.region = env("JD_S3_REGION", "us-east-1");
    c.bucket = env("JD_S3_BUCKET");
    c.access = env("JD_S3_ACCESS_KEY");
    c.secret = env("JD_S3_SECRET_KEY");
    c.tmp = env("JD_S3_TMP", (fs::temp_directory_path() / "drivebucket").string().c_str());
    c.pathStyle = env("JD_S3_PATH_STYLE", "1") != "0";
    c.insecure = env("JD_S3_INSECURE") == "1";
    if (c.endpoint.empty() || c.bucket.empty() || c.access.empty() || c.secret.empty()) {
        std::printf("drivebucket: set JD_S3_ENDPOINT, JD_S3_BUCKET, JD_S3_ACCESS_KEY, and JD_S3_SECRET_KEY\n");
        return 2;
    }
    if (!publishFolder.empty()) {
        c.runPrefix = env("JD_S3_PREFIX");
        fs::create_directories(c.tmp);
        return runPublishDrive(c, publishFolder, passphraseFile);
    }
    if (mistakes) return runMistakes(c);
    if (lag) { c.runPrefix = env("JD_S3_PREFIX", "lag-probe"); return runListLag(c); }
    if (clean || count) {
        c.runPrefix = env("JD_S3_PREFIX");
        if (clean && c.runPrefix.empty()) { std::printf("drivebucket: --clean needs JD_S3_PREFIX\n"); return 2; }
        return runCleanOrCount(c, clean);
    }
    if (speed && (packMb < 4 || packMb > 64)) { std::printf("drivebucket: --pack-mb takes 4 to 64\n"); return 2; }
    if (speed || limit) {
        jdspeed::Target t;
        t.endpoint = c.endpoint; t.region = c.region; t.bucket = c.bucket; t.access = c.access; t.secret = c.secret;
        t.tmp = c.tmp; t.pathStyle = c.pathStyle; t.insecure = c.insecure;
        fs::create_directories(c.tmp);
        return speed ? jdspeed::runSpeed(t, workers, mb, rawMb, delayMs, fetchConns, packMb, putMbps, speedVerbose, publishAhead, pullWhole, recvKb) : jdspeed::runLimitCheck(t, rate, seconds);
    }
    uint8_t rnd[6];
    randombytes_buf(rnd, sizeof rnd);
    c.runPrefix = env("JD_S3_PREFIX");
    if (c.runPrefix.empty()) c.runPrefix = "conformance-" + hexOf(rnd, sizeof rnd);
    fs::create_directories(c.tmp);
    auto t0 = Clock::now();

    auto s = openStore(c, c.runPrefix + "/");
    auto probe = s->list("", "", 1);
    if (!probe.ok()) {
        std::printf("drivebucket: cannot reach the bucket: %s\n", probe.status.message.c_str());
        return 2;
    }
    std::printf("endpoint %s, %s addressing, region %s\n", c.endpoint.c_str(), c.pathStyle ? "path-style" : "bucket-name", c.region.c_str());
    basics(*s);
    consistency(*s);
    const ConditionalPut conditionalKind = conditional(*s);
    errors(c);
    bigList(*s, 5000);
    bigObject(*s);
    testBucketAndParts(c, *s);
    shareLinks(c, *s);
    twoDevices(c, *s);
    polling(c);
    removeAll(*s);
    check(s->list("", "", 10).value.empty(), "the run's area is empty again");
    std::printf("conditional put: %s\n", conditionalName(conditionalKind));
    std::printf("%d checks, %d failed, %.0f s\n", gChecks, gFailed, secondsSince(t0));
    return gFailed == 0 ? 0 : 1;
}
