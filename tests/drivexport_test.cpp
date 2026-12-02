// The drivexport program's logic (tools/drivexport_cli.h): arguments, --as-of, the key file, the passphrase prompt and the
// terminal's echo, signals, the summary, and the exit code.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include "check.h"
#include "device.h"
#include "drivekey.h"
#include "drivexport_cli.h"
#include "export.h"
#include "journal.h"
#include "memstore.h"
#include "portable.h"
#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

using namespace jd;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

constexpr int64_t kNow = 1900000000000ll;   // the clock of the tests
const PassphraseParams kFastKey{1, 8192};

// Runs `body` with the time zone set to US Eastern (the rules written out, so no zone file is needed), then puts it back.
struct Zone {
    std::string before;
    bool had = false;
    explicit Zone(const char *tz) {
        if (const char *v = std::getenv("TZ")) { had = true; before = v; }
        setEnv("TZ", tz);
        tzset();
    }
    ~Zone() {
        setEnv("TZ", had ? before.c_str() : nullptr);
        tzset();
    }
};
const char *kEastern = "EST5EDT,M3.2.0,M11.1.0";

// A store that forwards to another and lets a test act when a request is made.
class Forward : public ObjectStore {
public:
    explicit Forward(ObjectStore &s) : s_(s) {}
    std::function<void()> onGet;
    Status put(const std::string &k, const Bytes &d) override { return s_.put(k, d); }
    Status putIfAbsent(const std::string &k, const Bytes &d) override { return s_.putIfAbsent(k, d); }
    Result<Bytes> get(const std::string &k) override { if (onGet) onGet(); return s_.get(k); }
    Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { if (onGet) onGet(); return s_.getRange(k, o, l); }
    Result<Tail> getTail(const std::string &k, uint64_t l) override { return s_.getTail(k, l); }
    Result<bool> exists(const std::string &k) override { return s_.exists(k); }
    Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return s_.list(p, a, n); }
    Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return s_.listFolders(p, n); }
    Status remove(const std::string &k) override { return s_.remove(k); }

private:
    ObjectStore &s_;
};

Bytes bytesOf(const std::string &s) { return Bytes(s.begin(), s.end()); }

std::string slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void putFile(const fs::path &p, const std::string &text, int mode = 0600) {
    fs::create_directories(p.parent_path());
    {
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        o << text;
    }
#ifndef _WIN32
    chmod(p.c_str(), mode_t(mode));
#else
    (void)mode;
#endif
}

// A small drive: one computer, three files, optionally encrypted.
struct Mini {
    fs::path base;
    MemStore mem;
    std::string secret;
    Mini(const std::string &name, const std::string &pass = "") : secret(pass) {
        base = fs::path(JD_TEST_TMP) / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        fs::create_directories(base);
        std::shared_ptr<const OwnedCrypto> crypto;
        if (pass.empty()) {
            CHECK(createUnencryptedDrive(mem).ok());
        } else {
            KeyResult k = createEncryptedDrive(mem, pass, kFastKey);
            CHECK(k.ok());
            crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
        }
        putFile(base / "src" / "a.txt", "alpha\n");
        putFile(base / "src" / "sub" / "b.bin", std::string(70000, 'b'));
        putFile(base / "src" / "c.txt", "gamma\n");
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = "Laptop";
        o.packTarget = 64 * 1024;
        o.crypto = crypto;
        Device d(mem, base / "src", base / "state", o);
        d.hooks.clock = []() { return kNow - 1000000; };
        CHECK(d.sync().ok());
        keys = journalKeys();
    }
    ~Mini() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    std::vector<std::string> journalKeys() {
        std::vector<std::string> v;
        for (const auto &kv : mem.objects)
            if (kv.first.compare(0, 8, "journal/") == 0) v.push_back(kv.first);
        return v;
    }
    std::vector<std::string> keys;
    fs::path dest(const std::string &n = "out") const { return base / n; }
};

// The program's environment for a test: output collected, a fixed clock, settings given, the bucket a MemStore.
struct Rig {
    std::string out, err;
    std::mutex m;
    std::map<std::string, std::string> env;
    std::shared_ptr<Forward> store;
    cli::Io io;
    explicit Rig(Mini &d) {
        store = std::make_shared<Forward>(d.mem);
        env = {{"JD_S3_ENDPOINT", "https://s3.example.com"}, {"JD_S3_BUCKET", "bucket"}, {"JD_S3_ACCESS_KEY", "AK"}, {"JD_S3_SECRET_KEY", "SK"},
               {"JD_S3_TMP", (d.base / "scratch").string()}};
        io.out = [this](const std::string &s) { std::lock_guard<std::mutex> l(m); out += s; };
        io.err = [this](const std::string &s) { std::lock_guard<std::mutex> l(m); err += s; };
        io.nowMs = []() { return kNow; };
        io.env = [this](const std::string &k) { auto it = env.find(k); return it == env.end() ? std::string() : it->second; };
        io.openStore = [this](S3Settings &&, std::string &) {
            struct Handle : ObjectStore {
                Forward &f;
                explicit Handle(Forward &x) : f(x) {}
                Status put(const std::string &k, const Bytes &d) override { return f.put(k, d); }
                Status putIfAbsent(const std::string &k, const Bytes &d) override { return f.putIfAbsent(k, d); }
                Result<Bytes> get(const std::string &k) override { return f.get(k); }
                Result<Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return f.getRange(k, o, l); }
                Result<Tail> getTail(const std::string &k, uint64_t l) override { return f.getTail(k, l); }
                Result<bool> exists(const std::string &k) override { return f.exists(k); }
                Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return f.list(p, a, n); }
                Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return f.listFolders(p, n); }
                Status remove(const std::string &k) override { return f.remove(k); }
            };
            return std::unique_ptr<ObjectStore>(new Handle(*store));
        };
    }
};

bool oneLine(const std::string &s) { return !s.empty() && s.find('\n') == std::string::npos; }

#ifndef _WIN32
// A pipe that holds `text`, closed at the writing end: standard input for a test.
int pipeWith(const std::string &text) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    CHECK(write(fds[1], text.data(), text.size()) == ssize_t(text.size()));
    close(fds[1]);
    return fds[0];
}
#endif

}  // namespace

// ---- arguments

TEST(drivexport_args_are_read_and_a_dash_is_not_a_folder) {
    cli::Args a = cli::parseArgs({"--as-of", "2026-11-27", "--folder", "Work/", "--key-file", "k.txt", "out"});
    CHECK(a.ok);
    CHECK_EQ(a.dest, std::string("out"));
    CHECK_EQ(a.asOf, std::string("2026-11-27"));
    CHECK_EQ(a.folder, std::string("Work/"));
    CHECK_EQ(a.keyFile, std::string("k.txt"));
    CHECK(cli::parseArgs({"--help"}).help);
    CHECK(cli::parseArgs({"-h"}).help);
    // A name that starts with a dash is refused unless it comes after "--"; "-" alone is never a folder.
    for (const char *bad : {"-", "-x", "--nope"}) {
        cli::Args b = cli::parseArgs({bad});
        CHECK(!b.ok);
        CHECK(oneLine(b.error));
    }
    cli::Args d = cli::parseArgs({"--", "-odd"});
    CHECK(d.ok);
    CHECK_EQ(d.dest, std::string("-odd"));
    CHECK(!cli::parseArgs({"--", "-"}).ok);
    CHECK(cli::parseArgs({"--", "--odd"}).ok);
    CHECK(!cli::parseArgs({"a", "b"}).ok);
    CHECK(!cli::parseArgs({"--as-of"}).ok);
    CHECK(!cli::parseArgs({}).ok);
    CHECK(!cli::parseArgs({"--", ""}).ok);
}

TEST(drivexport_help_has_an_example_and_the_exit_codes) {
    const std::string h = cli::helpText();
    CHECK(h.find("Example") != std::string::npos);
    CHECK(h.find("https://s3.example.com") != std::string::npos);
    CHECK(h.find("JD_S3_ENDPOINT") != std::string::npos);
    for (const char *code : {"0 ", "1 ", "2 "}) CHECK(h.find(std::string("\n  ") + code) != std::string::npos);
    CHECK(h.find("incomplete") != std::string::npos);
    CHECK(h.find("--key-file") != std::string::npos);
}

// ---- --as-of

namespace {
// The local time of these tests is a clock written out in the test, US Eastern with the rules of 2007 on (daylight time from
// 02:00 on the second Sunday of March to 02:00 on the first Sunday of November), so every system, Windows included, settles
// local times the same way. The Windows C library knows neither a zone name nor the rules in TZ, so the same tests run
// against the system's real zone only where TZ works (the "_in_the_real_system_zone" ones; not on Windows).
using Parse = std::function<cli::AsOf(const std::string &, int64_t)>;

int64_t daysFromCivilT(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
// The day of the month of the n-th Sunday (n from 1) of that month.
int nthSunday(int y, int m, int n) {
    const int64_t first = daysFromCivilT(y, m, 1);
    const int wd = int(((first % 7) + 11) % 7);  // 0 = Sunday (1970-01-01 was a Thursday)
    return 1 + (7 - wd) % 7 + 7 * (n - 1);
}
// The offset from UTC, in seconds, at a UTC instant.
int64_t easternOffsetAt(int64_t utc) {
    const int64_t days = utc >= 0 ? utc / 86400 : -((-utc + 86399) / 86400);
    // Which year: from the civil date of that day.
    int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int month = int(mp < 10 ? mp + 3 : mp - 9);
    const int year = int(yoe + era * 400 + (month <= 2));
    const int64_t start = (daysFromCivilT(year, 3, nthSunday(year, 3, 2)) * 86400) + 2 * 3600 + 5 * 3600;   // 02:00 EST
    const int64_t stop = (daysFromCivilT(year, 11, nthSunday(year, 11, 1)) * 86400) + 2 * 3600 + 4 * 3600;  // 02:00 EDT
    return utc >= start && utc < stop ? -4 * 3600 : -5 * 3600;
}
bool brokenDown(int64_t local, std::tm &t) {
    const int64_t days = local >= 0 ? local / 86400 : -((-local + 86399) / 86400);
    const int64_t rest = local - days * 86400;
    int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int d = int(doy - (153 * mp + 2) / 5 + 1);
    const int m = int(mp < 10 ? mp + 3 : mp - 9);
    t = std::tm{};
    t.tm_year = int(yoe + era * 400 + (m <= 2)) - 1900;
    t.tm_mon = m - 1;
    t.tm_mday = d;
    t.tm_hour = int(rest / 3600);
    t.tm_min = int(rest % 3600 / 60);
    t.tm_sec = int(rest % 60);
    return true;
}
// A local clock from a rule: offsetAt(utc) in seconds, and the two hints of mktime (0: standard, 1: daylight; `std` and `dst` offsets).
cli::LocalClock clockOf(std::function<int64_t(int64_t)> offsetAt, int64_t stdOff, int64_t dstOff) {
    cli::LocalClock c;
    c.make = [=](std::tm &t) {
        const int64_t wall = daysFromCivilT(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday) * 86400 + t.tm_hour * 3600 + t.tm_min * 60 + t.tm_sec;
        return time_t(wall - (t.tm_isdst > 0 ? dstOff : stdOff));
    };
    c.local = [=](time_t t, std::tm &out) { return brokenDown(int64_t(t) + offsetAt(int64_t(t)), out); };
    return c;
}
Parse eastern() {
    static const cli::LocalClock c = clockOf(easternOffsetAt, -5 * 3600, -4 * 3600);
    return [](const std::string &s, int64_t n) { return cli::parseAsOf(s, n, c); };
}
Parse utcClock() {
    static const cli::LocalClock c = clockOf([](int64_t) { return int64_t(0); }, 0, 0);
    return [](const std::string &s, int64_t n) { return cli::parseAsOf(s, n, c); };
}
cli::AsOf systemParse(const std::string &s, int64_t n) { return cli::parseAsOf(s, n); }

void asOf_accepts_the_two_forms(const Parse &parse) {
    const int64_t far = int64_t(1) << 50;
    cli::AsOf a = parse("2026-11-27T14:30:00Z", far);
    CHECK(a.ok);
    CHECK_EQ(a.ms, int64_t(1795789800000));
    CHECK(a.note.empty());
    CHECK_EQ(parse("2026-11-27T14:30Z", far).ms, a.ms);
    CHECK_EQ(parse("2026-11-27T09:30:00-05:00", far).ms, a.ms);
    CHECK_EQ(parse("2026-11-27T16:30:00+02:00", far).ms, a.ms);
    CHECK_EQ(parse("2026-11-27T14:30:00+14:00", far).ms, a.ms - 14 * 3600 * 1000);
    CHECK(parse("2026-11-27T14:30:00-14:00", far).ok);
    // Local time (US Eastern in this test): 14:30 is 19:30 UTC in November.
    CHECK_EQ(parse("2026-11-27T14:30", far).ms, a.ms + 5 * 3600 * 1000);
    CHECK_EQ(parse("2026-11-27T14:30:15", far).ms, a.ms + 5 * 3600 * 1000 + 15000);
    // A date alone is the last millisecond of that local day: 23:59:59.999 EDT in July is 03:59:59.999 UTC the next day.
    cli::AsOf day = parse("2026-07-01", far);
    CHECK(day.ok);
    CHECK_EQ(day.ms, int64_t(1782964800000) - 1);
    CHECK(day.note.empty());
    CHECK(parse("2200-12-31", far).ok);
    CHECK(parse("2020-01-01", far).ok);
    CHECK(parse("2028-02-29", far).ok);   // a leap day
}

void asOf_refuses_what_is_not_a_moment(const Parse &parse) {
    const int64_t far = int64_t(1) << 50;
    const char *bad[] = {"2026-02-31", "2026-13-01", "2026-00-10", "2026-04-31", "2027-02-29", "2026-11-27T14:30:60", "2026-11-27T24:00",
                         "2026-11-27T14:60", "2026-11-27T14:30:00+14:30", "2026-11-27T14:30:00+15:00", "2026-11-27T14:30:00-14:01",
                         "2026-11-27T14:30:00+05:60", "2026-11-27T14:30:00Zjunk", "2026-11-27junk", "2026-11-27T14:30:00 ", "2026-11-27 14:30",
                         "2026-11-27T14:30:00.5Z", "2019-12-31", "2201-01-01", "1999-01-01", "26-11-27", "2026-1-5", "yesterday", "", "2026-11-27T14",
                         "2026-11-27T14:30:00+0200", "2026-11-27t14:30", "2026-11-27T14:30z", " 2026-11-27", "2026/11/27", "+2026-11-27"};
    for (const char *s : bad) {
        cli::AsOf r = parse(s, far);
        if (r.ok) std::fprintf(stdout, "accepted: [%s]\n", s);
        CHECK(!r.ok);
        CHECK(oneLine(r.error));
        CHECK(r.error.find("--as-of") != std::string::npos);
    }
    // The reason names the problem.
    CHECK(parse("2026-02-31", far).error.find("February") != std::string::npos);
    CHECK(parse("2026-13-01", far).error.find("month") != std::string::npos);
    CHECK(parse("2026-11-27T14:30:60", far).error.find("second") != std::string::npos);
    CHECK(parse("2026-11-27T14:30:00+15:00", far).error.find("14:00") != std::string::npos);
    CHECK(parse("2019-12-31", far).error.find("2020") != std::string::npos);
}

void asOf_refuses_the_future(const Parse &parse) {
    const int64_t now = parse("2026-11-27T14:30:00Z", int64_t(1) << 50).ms;
    CHECK(parse("2026-11-27T14:30:00Z", now).ok);          // exactly now
    cli::AsOf f = parse("2026-11-27T14:30:01Z", now);
    CHECK(!f.ok);
    CHECK(oneLine(f.error));
    CHECK(f.error.find("not happened") != std::string::npos);
    CHECK(!parse("2026-11-27T14:31", now).ok);
    CHECK(!parse("2026-11-27", now).ok);     // the end of today has not come
    const cli::AsOf today = parse("2026-11-27", now);
    CHECK(oneLine(today.error));
    CHECK(today.error.find("The end of that day has not come yet. Leave out --as-of to export the drive as it is now.") != std::string::npos);
    CHECK(parse("2026-11-26", now).ok);
}

void asOf_settles_a_local_time_that_is_missing_or_twice(const Parse &parse, const Parse &parseUtc) {
    const int64_t far = int64_t(1) << 50;
    // 2026-03-08: at 02:00 the clocks jump to 03:00, so 02:30 does not exist. The later instant is 03:30 EDT = 07:30 UTC.
    cli::AsOf gap = parse("2026-03-08T02:30", far);
    CHECK(gap.ok);
    CHECK_EQ(gap.ms, parse("2026-03-08T07:30:00Z", far).ms);
    CHECK(oneLine(gap.note));
    CHECK(gap.note.find("does not exist") != std::string::npos);
    // 2026-11-01: at 02:00 the clocks go back to 01:00, so 01:30 happens twice. The later one is 01:30 EST = 06:30 UTC.
    cli::AsOf twice = parse("2026-11-01T01:30", far);
    CHECK(twice.ok);
    CHECK_EQ(twice.ms, parse("2026-11-01T06:30:00Z", far).ms);
    CHECK(oneLine(twice.note));
    CHECK(twice.note.find("twice") != std::string::npos);
    // An ordinary time near the change has no note, and an explicit offset never does.
    CHECK(parse("2026-11-01T03:30", far).note.empty());
    CHECK(parse("2026-03-08T02:30-05:00", far).note.empty());
    // A zone with no daylight saving is never ambiguous.
    CHECK(parseUtc("2026-03-08T02:30", far).note.empty());
    CHECK_EQ(parseUtc("2026-03-08T02:30", far).ms, parseUtc("2026-03-08T02:30:00Z", far).ms);
}

}  // namespace

TEST(drivexport_as_of_accepts_the_two_forms) {
    asOf_accepts_the_two_forms(eastern());
}

#ifndef _WIN32
TEST(drivexport_as_of_accepts_the_two_forms_in_the_real_system_zone) {
    Zone z(kEastern);
    asOf_accepts_the_two_forms(systemParse);
}
#endif

TEST(drivexport_as_of_refuses_what_is_not_a_moment) {
    asOf_refuses_what_is_not_a_moment(eastern());
}

#ifndef _WIN32
TEST(drivexport_as_of_refuses_what_is_not_a_moment_in_the_real_system_zone) {
    Zone z(kEastern);
    asOf_refuses_what_is_not_a_moment(systemParse);
}
#endif

TEST(drivexport_as_of_refuses_the_future) {
    asOf_refuses_the_future(eastern());
}

#ifndef _WIN32
TEST(drivexport_as_of_refuses_the_future_in_the_real_system_zone) {
    Zone z(kEastern);
    asOf_refuses_the_future(systemParse);
}
#endif

TEST(drivexport_as_of_settles_a_local_time_that_is_missing_or_twice) {
    asOf_settles_a_local_time_that_is_missing_or_twice(eastern(), utcClock());
}

#ifndef _WIN32
TEST(drivexport_as_of_settles_a_local_time_that_is_missing_or_twice_in_the_real_system_zone) {
    Zone z(kEastern);
    asOf_settles_a_local_time_that_is_missing_or_twice(systemParse, [](const std::string &s, int64_t n) {
        Zone utc("UTC0");
        return cli::parseAsOf(s, n);
    });
}
#endif


// ---- the key file

#ifndef _WIN32
TEST(drivexport_key_file_is_checked_and_cleaned) {
    const fs::path d = fs::path(JD_TEST_TMP) / "dx_keyfile";
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d);
    std::string secret, warn, err;
    auto read = [&](const fs::path &p) { secret.clear(); warn.clear(); err.clear(); return cli::readKeyFile(p.string(), secret, warn, err); };
    // A folder, an empty file, a file that is only a line end, one that is too large, one that is not there: each its own message.
    CHECK(!read(d));
    const std::string forFolder = err;
    CHECK(oneLine(forFolder));
    putFile(d / "empty", "");
    CHECK(!read(d / "empty"));
    const std::string forEmpty = err;
    CHECK(oneLine(forEmpty));
    putFile(d / "nl", "\n");
    CHECK(!read(d / "nl"));
    CHECK(oneLine(err));
    putFile(d / "big", std::string(4097, 'x'));
    CHECK(!read(d / "big"));
    const std::string forBig = err;
    CHECK(oneLine(forBig));
    CHECK(!read(d / "missing"));
    const std::string forMissing = err;
    CHECK(oneLine(forMissing));
    CHECK(forFolder != forEmpty && forEmpty != forBig && forBig != forMissing && forFolder != forBig && forFolder != forMissing);
    CHECK(forFolder.find("folder") != std::string::npos);
    CHECK(forEmpty.find("empty") != std::string::npos);
    CHECK(forBig.find("4096") != std::string::npos);
    // 4096 bytes is fine; one line end is removed (\n or \r\n), and only one; a byte-order mark is removed.
    putFile(d / "max", std::string(4096, 'x'));
    CHECK(read(d / "max"));
    CHECK_EQ(secret.size(), size_t(4096));
    putFile(d / "lf", "open sesame\n");
    CHECK(read(d / "lf"));
    CHECK_EQ(secret, std::string("open sesame"));
    putFile(d / "crlf", "open sesame\r\n");
    CHECK(read(d / "crlf"));
    CHECK_EQ(secret, std::string("open sesame"));
    putFile(d / "two", "open sesame\n\n");
    CHECK(read(d / "two"));
    CHECK_EQ(secret, std::string("open sesame\n"));
    putFile(d / "bare", "open sesame");
    CHECK(read(d / "bare"));
    CHECK_EQ(secret, std::string("open sesame"));
    putFile(d / "bom", "\xEF\xBB\xBFopen sesame\r\n");
    CHECK(read(d / "bom"));
    CHECK_EQ(secret, std::string("open sesame"));
    putFile(d / "onlybom", "\xEF\xBB\xBF\n");
    CHECK(!read(d / "onlybom"));
    // A file other users can read is used, with a warning; one only the owner can read is not warned about.
    putFile(d / "open", "pw\n", 0644);
    CHECK(read(d / "open"));
    CHECK_EQ(secret, std::string("pw"));
    CHECK(oneLine(warn));
    putFile(d / "group", "pw\n", 0640);
    CHECK(read(d / "group") && !warn.empty());
    putFile(d / "private", "pw\n", 0600);
    CHECK(read(d / "private"));
    CHECK(warn.empty());
    CHECK(cli::secretBufferIsClear());
    fs::remove_all(d, ec);
}

// ---- the passphrase prompt

TEST(drivexport_secret_line_is_read_from_standard_input) {
    Mini m("dx_line");
    Rig r(m);
    std::string secret, err;
    auto read = [&](const std::string &text) {
        int fd = pipeWith(text);
        r.io.inFd = fd;
        secret.clear();
        err.clear();
        const bool ok = cli::readSecretLine(r.io, secret, err);
        close(fd);
        return ok;
    };
    CHECK(read("hunter2\n"));
    CHECK_EQ(secret, std::string("hunter2"));
    CHECK(cli::secretBufferIsClear());
    CHECK(read("hunter2\r\nsecond line\n"));
    CHECK_EQ(secret, std::string("hunter2"));
    CHECK(read("no end of line"));
    CHECK_EQ(secret, std::string("no end of line"));
    CHECK(read(""));          // end of input: an empty answer
    CHECK(secret.empty());
    CHECK(read("\n"));
    CHECK(secret.empty());
    CHECK(read(std::string(4096, 'k') + "\n"));
    CHECK_EQ(secret.size(), size_t(4096));
    CHECK(!read(std::string(4097, 'k') + "\n"));
    CHECK(oneLine(err));
    CHECK(secret.empty());
    CHECK(!read(std::string(60000, 'k')));
    CHECK(cli::secretBufferIsClear());
    // Not a terminal: nothing is asked and nothing is printed.
    CHECK(r.err.empty());
    // A descriptor that cannot be read is an error, not an empty answer.
    r.io.inFd = -1;
    CHECK(!cli::readSecretLine(r.io, secret, err));
    CHECK(oneLine(err));
}

// A pseudo-terminal: the master end for the test, the slave end that is the program's standard input.
struct Pty {
    int master = -1, slave = -1;
    Pty() {
        master = posix_openpt(O_RDWR | O_NOCTTY);
        CHECK(master >= 0);
        CHECK(grantpt(master) == 0 && unlockpt(master) == 0);
        slave = open(ptsname(master), O_RDWR | O_NOCTTY);
        CHECK(slave >= 0);
    }
    ~Pty() {
        if (master >= 0) close(master);
        if (slave >= 0) close(slave);
    }
    bool echo() const {
        termios t{};
        CHECK(tcgetattr(master, &t) == 0);
        return (t.c_lflag & ECHO) != 0;
    }
    bool waitFor(bool wantEcho) const {
        for (int i = 0; i < 400; ++i) {
            if (echo() == wantEcho) return true;
            usleep(10000);
        }
        return false;
    }
};

bool waitUntil(const std::function<bool()> &f, int ms = 4000) {
    for (int i = 0; i < ms / 5; ++i) {
        if (f()) return true;
        usleep(5000);
    }
    return f();
}

TEST(drivexport_echo_is_off_only_while_the_passphrase_is_typed) {
    Mini m("dx_echo");
    Rig r(m);
    Pty pty;
    r.io.inFd = pty.slave;
    CHECK(pty.echo());
    std::string secret, err;
    bool ok = false;
    std::thread t([&]() { ok = cli::readSecretLine(r.io, secret, err); });
    // The prompt is shown after echo is off, so seeing it means typing is hidden.
    CHECK(waitUntil([&]() { std::lock_guard<std::mutex> l(r.m); return !r.err.empty(); }));
    CHECK(!pty.echo());
    const std::string typed = "hunter2\n";
    CHECK(write(pty.master, typed.data(), typed.size()) == ssize_t(typed.size()));
    t.join();
    CHECK(ok);
    CHECK_EQ(secret, std::string("hunter2"));
    CHECK(pty.echo());
    // What was typed was not shown: nothing but the end of the line may have come back to the master.
    pollfd p{pty.master, POLLIN, 0};
    char buf[256];
    std::string back;
    while (poll(&p, 1, 200) > 0) {
        ssize_t n = read(pty.master, buf, sizeof buf);
        if (n <= 0) break;
        back.append(buf, size_t(n));
    }
    CHECK(back.find("hunter2") == std::string::npos);
    CHECK(cli::secretBufferIsClear());
    {
        std::lock_guard<std::mutex> l(r.m);
        CHECK(r.err.find("hunter2") == std::string::npos);
    }

    // End of input (Ctrl-D): an empty answer, and echo is back.
    {
        std::string s2, e2;
        bool ok2 = false;
        const size_t before = r.err.size();
        std::thread t2([&]() { ok2 = cli::readSecretLine(r.io, s2, e2); });
        CHECK(waitUntil([&]() { std::lock_guard<std::mutex> l(r.m); return r.err.size() > before; }));
        CHECK(!pty.echo());
        const char eof = 4;
        CHECK(write(pty.master, &eof, 1) == 1);
        t2.join();
        CHECK(ok2);
        CHECK(s2.empty());
        CHECK(pty.echo());
    }
    // A read that fails (the other end hung up): an error, and echo is back.
    {
        std::string s3, e3;
        bool ok3 = true;
        const size_t before = r.err.size();
        std::thread t3([&]() { ok3 = cli::readSecretLine(r.io, s3, e3); });
        CHECK(waitUntil([&]() { std::lock_guard<std::mutex> l(r.m); return r.err.size() > before; }));
        CHECK(!pty.echo());
        close(pty.master);
        pty.master = -1;
        t3.join();
        // Reading a hung-up terminal gives the end of input or an error; either way the answer is not a passphrase.
        CHECK(!ok3 || s3.empty());
    }
}

// Runs `child` in a new process (a copy of this one); its output is what it writes to the pipe. Returns the wait status.
struct Child {
    pid_t pid = -1;
    int outFd = -1;
    std::string text;
    int status = 0;
};
Child spawn(const std::function<int(int outFd)> &body) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    Child c;
    c.pid = fork();
    if (c.pid == 0) {
        close(fds[0]);
        int code = 99;
        try {
            code = body(fds[1]);
        } catch (...) {
        }
        _exit(code);
    }
    close(fds[1]);
    c.outFd = fds[0];
    return c;
}
void drain(Child &c) {
    char buf[4096];
    for (;;) {
        pollfd p{c.outFd, POLLIN, 0};
        if (poll(&p, 1, 0) <= 0) break;
        ssize_t n = read(c.outFd, buf, sizeof buf);
        if (n <= 0) break;
        c.text.append(buf, size_t(n));
    }
}
bool reap(Child &c, int ms = 20000, int flags = 0) {
    for (int i = 0; i < ms / 5; ++i) {
        drain(c);
        pid_t w = waitpid(c.pid, &c.status, WNOHANG | flags);
        if (w == c.pid) { drain(c); close(c.outFd); return true; }
        usleep(5000);
    }
    kill(c.pid, SIGKILL);
    waitpid(c.pid, &c.status, 0);
    close(c.outFd);
    return false;
}

TEST(drivexport_echo_is_back_when_a_signal_arrives_during_the_prompt) {
    for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP}) {
        Pty pty;
        Child c = spawn([&](int outFd) {
            cli::hardenProcess();
            cli::Io io;
            io.inFd = pty.slave;
            io.handleSignals = true;
            io.err = [outFd](const std::string &s) { (void)!write(outFd, s.data(), s.size()); };
            std::string secret, err;
            const bool ok = cli::readSecretLine(io, secret, err);
            return ok && secret == "after" ? 0 : 3;
        });
        // The child shows its prompt once echo is off.
        bool prompted = false;
        for (int i = 0; i < 800 && !prompted; ++i) {
            drain(c);
            prompted = !c.text.empty();
            if (!prompted) usleep(5000);
        }
        CHECK(prompted);
        CHECK(!pty.echo());
        kill(c.pid, sig);
        if (sig == SIGTSTP) {
            // Stopped (or, in a process group the system orphans, the stop is ignored): echo is on while stopped, and off
            // again once it goes on reading. Then the line is typed and the child finishes.
            bool stopped = false;
            for (int i = 0; i < 400 && !stopped; ++i) {
                int st = 0;
                if (waitpid(c.pid, &st, WUNTRACED | WNOHANG) == c.pid && WIFSTOPPED(st)) stopped = true;
                else usleep(5000);
            }
            if (stopped) {
                CHECK(pty.echo());
                kill(c.pid, SIGCONT);
            }
            CHECK(pty.waitFor(false));
            const std::string line = "after\n";
            CHECK(write(pty.master, line.data(), line.size()) == ssize_t(line.size()));
            CHECK(reap(c));
            CHECK(WIFEXITED(c.status) && WEXITSTATUS(c.status) == 0);
            CHECK(pty.echo());
            continue;
        }
        CHECK(reap(c));
        CHECK(WIFSIGNALED(c.status));
        if (WIFSIGNALED(c.status)) CHECK_EQ(WTERMSIG(c.status), sig);   // the default action, not an exit
        CHECK(pty.waitFor(true));
        if (!pty.echo()) std::fprintf(stdout, "echo still off after signal %d\n", sig);
    }
}

// ---- the whole program

TEST(drivexport_exports_a_drive_and_exits_0) {
    Mini m("dx_run");
    Rig r(m);
    r.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({m.dest().string()}, r.io), 0);
    close(r.io.inFd);
    CHECK_EQ(slurp(m.dest() / "a.txt"), std::string("alpha\n"));
    CHECK_EQ(slurp(m.dest() / "sub" / "b.bin"), std::string(70000, 'b'));
    CHECK(r.out.find("3 files written (70,012 bytes), 0 already there, 0 failed") != std::string::npos);
    CHECK(r.err.empty());
    // Again on the same folder: nothing to write, still 0.
    Rig again(m);
    again.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({m.dest().string()}, again.io), 0);
    close(again.io.inFd);
    CHECK(again.out.find("0 files written (0 bytes), 3 already there, 0 failed") != std::string::npos);
    // One folder of the drive, and the drive as it was before it existed (an empty export).
    Rig sub(m);
    sub.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({"--folder", "sub", m.dest("sub").string()}, sub.io), 0);
    close(sub.io.inFd);
    CHECK_EQ(slurp(m.dest("sub") / "b.bin"), std::string(70000, 'b'));
    Rig old(m);
    old.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({"--as-of", "2026-01-01", m.dest("old").string()}, old.io), 0);
    close(old.io.inFd);
    CHECK(old.out.find("0 files written") != std::string::npos);
}

TEST(drivexport_does_not_start_on_bad_input_and_exits_2) {
    Mini m("dx_refuse");
    auto go = [&](std::vector<std::string> args, const std::string &stdinText, std::map<std::string, std::string> drop = {}) {
        Rig r(m);
        for (const auto &kv : drop) r.env.erase(kv.first);
        r.io.inFd = pipeWith(stdinText);
        const int code = cli::run(args, r.io);
        close(r.io.inFd);
        return std::make_pair(code, r.err + r.out);
    };
    CHECK_EQ(go({}, "").first, 2);
    CHECK_EQ(go({"-"}, "").first, 2);
    CHECK_EQ(go({"--as-of", "2026-02-31", m.dest().string()}, "").first, 2);
    CHECK_EQ(go({"--as-of", "2999-01-01", m.dest().string()}, "").first, 2);
    CHECK(!fs::exists(m.dest()));
    auto missing = go({m.dest().string()}, "", {{"JD_S3_BUCKET", ""}});
    CHECK_EQ(missing.first, 2);
    CHECK(missing.second.find("JD_S3_BUCKET") != std::string::npos);
    // A folder with other things in it.
    putFile(m.dest("busy") / "mine.txt", "x");
    auto busy = go({m.dest("busy").string()}, "");
    CHECK_EQ(busy.first, 2);
    CHECK(busy.second.find("not empty") != std::string::npos);
    CHECK_EQ(slurp(m.dest("busy") / "mine.txt"), std::string("x"));
    // The help text, to standard output.
    Rig h(m);
    CHECK_EQ(cli::run({"--help"}, h.io), 0);
    CHECK_EQ(h.out, std::string(cli::helpText()));
    CHECK(h.err.empty());
}

TEST(drivexport_an_encrypted_drive_needs_its_key_and_never_shows_it) {
    Mini m("dx_enc", "correct horse");
    const fs::path kf = m.base / "key.txt";
    auto go = [&](std::vector<std::string> args, const std::string &stdinText) {
        Rig r(m);
        r.io.inFd = pipeWith(stdinText);
        const int code = cli::run(args, r.io);
        close(r.io.inFd);
        return std::make_pair(code, r.err + r.out);
    };
    // An empty answer at the prompt.
    auto none = go({m.dest("a").string()}, "\n");
    CHECK_EQ(none.first, 2);
    CHECK(none.second.find("This drive is encrypted. Type its passphrase or recovery key.") != std::string::npos);
    // A wrong one: never printed back, and no length either.
    auto wrong = go({m.dest("b").string()}, "tr0ub4dor&3\n");
    CHECK_EQ(wrong.first, 2);
    CHECK(wrong.second.find("tr0ub4dor") == std::string::npos);
    CHECK(wrong.second.find("11") == std::string::npos);
    CHECK(!fs::exists(m.dest("b") / "a.txt"));
    // The right one, typed and from a file.
    auto good = go({m.dest("c").string()}, "correct horse\n");
    CHECK_EQ(good.first, 0);
    CHECK(good.second.find("correct horse") == std::string::npos);
    CHECK_EQ(slurp(m.dest("c") / "a.txt"), std::string("alpha\n"));
    putFile(kf, "\xEF\xBB\xBF" "correct horse\r\n", 0600);
    auto viaFile = go({"--key-file", kf.string(), m.dest("d").string()}, "");
    CHECK_EQ(viaFile.first, 0);
    CHECK_EQ(slurp(m.dest("d") / "a.txt"), std::string("alpha\n"));
    // A key file the others can read is used, with a warning on standard error.
    putFile(kf, "correct horse\n", 0644);
    Rig w(m);
    w.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({"--key-file", kf.string(), m.dest("e").string()}, w.io), 0);
    close(w.io.inFd);
    CHECK(w.err.find("warning") != std::string::npos);
    CHECK(w.out.find("warning") == std::string::npos);
    // A bad key file: refused before anything is asked of the bucket.
    CHECK_EQ(go({"--key-file", m.base.string(), m.dest("f").string()}, "").first, 2);
    putFile(kf, "", 0600);
    CHECK_EQ(go({"--key-file", kf.string(), m.dest("g").string()}, "").first, 2);
}

TEST(drivexport_wipes_the_passphrase_once_the_drive_is_open) {
    Mini m("dx_wipe", "correct horse");
    Rig r(m);
    int probes = 0;
    bool allZero = false;
    size_t size = 0;
    r.io.secretProbe = [&](const std::string &s) {
        ++probes;
        size = s.size();
        allZero = std::all_of(s.begin(), s.end(), [](char c) { return c == '\0'; });
    };
    // Held in the bucket's reads until the export is under way, to see the passphrase is already gone by then.
    int64_t laterGets = 0;
    bool zeroAtLaterGet = true;
    r.store->onGet = [&]() {
        if (probes) { ++laterGets; zeroAtLaterGet = zeroAtLaterGet && allZero; }
    };
    r.io.inFd = pipeWith("correct horse\n");
    CHECK_EQ(cli::run({m.dest().string()}, r.io), 0);
    close(r.io.inFd);
    CHECK_EQ(probes, 1);
    CHECK(allZero);
    CHECK(size > 0);                  // the probe sees the wiped string, not an empty one
    CHECK(laterGets > 0);             // the pieces and journals were fetched after the wipe
    CHECK(cli::secretBufferIsClear());
}

TEST(drivexport_incomplete_prints_the_summary_then_the_reason_and_exits_1) {
    Mini m("dx_incomplete");
    // Make the drive have a hole: a second batch, then the first is removed from the middle.
    // (Three files were published in one batch; add two more batches, then take the middle one away.)
    {
        Device::Options o;
        o.reserveBytes = 1 << 20;
        o.displayName = "Laptop";
        Device d(m.mem, m.base / "src", m.base / "state", o);
        d.hooks.clock = []() { return kNow - 900000; };
        CHECK(d.open().ok());
        putFile(m.base / "src" / "d.txt", "delta\n");
        CHECK(d.sync().ok());
        putFile(m.base / "src" / "e.txt", "epsilon\n");
        d.hooks.clock = []() { return kNow - 800000; };
        CHECK(d.sync().ok());
    }
    const std::vector<std::string> keys = m.journalKeys();
    CHECK(keys.size() >= 3);
    m.mem.objects.erase(keys[keys.size() - 2]);
    Rig r(m);
    r.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({m.dest().string()}, r.io), 1);
    close(r.io.inFd);
    const size_t summary = r.out.find("files written");
    CHECK(summary != std::string::npos);
    CHECK(r.out.find("failed") != std::string::npos);
    const size_t reason = r.err.find("incomplete");
    CHECK(reason != std::string::npos);
    CHECK(r.err.find("record object") != std::string::npos);
    CHECK(r.err.find("not used because an earlier one is missing") != std::string::npos);
    CHECK(slurp(m.dest() / "a.txt") == "alpha\n");   // what could be read was still written
}

TEST(drivexport_exits_1_when_a_file_fails) {
    Mini m("dx_fail");
    // Take away the pack (all three files are in it) so no file can be fetched.
    std::string packKey;
    for (const auto &kv : m.mem.objects)
        if (kv.first.compare(0, 6, "packs/") == 0 && kv.second.size() > 20000) packKey = kv.first;
    CHECK(!packKey.empty());
    m.mem.objects.erase(packKey);
    Rig r(m);
    r.io.inFd = pipeWith("");
    CHECK_EQ(cli::run({m.dest().string()}, r.io), 1);
    close(r.io.inFd);
    CHECK(r.out.find("failed: sub/b.bin") != std::string::npos);
    CHECK(r.out.find("3 failed") != std::string::npos);
    CHECK(r.err.find("incomplete") == std::string::npos);
}

TEST(drivexport_the_first_ctrl_c_stops_the_run_and_exits_1) {
    Mini m("dx_stop1");
    Child c = spawn([&](int outFd) {
        Rig r(m);
        r.io.handleSignals = true;
        r.io.out = [outFd](const std::string &s) { (void)!write(outFd, s.data(), s.size()); };
        r.io.err = r.io.out;
        r.io.inFd = pipeWith("");
        std::atomic<int> gets{0};
        // While the drive is being opened: the signal arrives, and the next request finds the run asked to stop.
        r.store->onGet = [&]() {
            if (++gets == 2) {
                kill(getpid(), SIGINT);
                usleep(400000);
            }
        };
        return cli::run({m.dest().string()}, r.io);
    });
    CHECK(reap(c));
    CHECK(WIFEXITED(c.status));
    CHECK_EQ(WEXITSTATUS(c.status), 1);
    CHECK(c.text.find("stopped") != std::string::npos);
    CHECK(c.text.find("files written") != std::string::npos);   // what was done is still printed
    CHECK(!fs::exists(m.dest() / "a.txt"));
    // The scratch folder of the run is gone.
    size_t left = 0;
    if (fs::exists(m.base / "scratch"))
        for (const auto &e : fs::directory_iterator(m.base / "scratch")) { (void)e; ++left; }
    CHECK_EQ(left, size_t(0));
}

TEST(drivexport_the_second_ctrl_c_quits_at_once_with_130_and_removes_the_scratch_folder) {
    Mini m("dx_stop2");
    Child c = spawn([&](int outFd) {
        Rig r(m);
        r.io.handleSignals = true;
        r.io.out = [outFd](const std::string &s) { (void)!write(outFd, s.data(), s.size()); };
        r.io.err = r.io.out;
        r.io.inFd = pipeWith("");
        std::atomic<int> gets{0};
        r.store->onGet = [&]() {
            if (++gets == 2) {
                kill(getpid(), SIGINT);
                usleep(300000);
                kill(getpid(), SIGINT);
                usleep(20000000);   // never gets this far
            }
        };
        return cli::run({m.dest().string()}, r.io);
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(reap(c, 15000));
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10));
    CHECK(WIFEXITED(c.status));
    CHECK_EQ(WEXITSTATUS(c.status), 130);
    size_t left = 0;
    if (fs::exists(m.base / "scratch"))
        for (const auto &e : fs::directory_iterator(m.base / "scratch")) { (void)e; ++left; }
    CHECK_EQ(left, size_t(0));
}

TEST(drivexport_turns_off_core_files_and_still_works) {
    Mini m("dx_harden");
    Child c = spawn([&](int outFd) {
        cli::hardenProcess();
        rlimit rl{};
        getrlimit(RLIMIT_CORE, &rl);
        if (rl.rlim_cur != 0 || rl.rlim_max != 0) return 10;
#ifdef __linux__
        if (prctl(PR_GET_DUMPABLE) != 0) return 11;
#endif
        Rig r(m);
        r.io.out = [outFd](const std::string &s) { (void)!write(outFd, s.data(), s.size()); };
        r.io.err = r.io.out;
        r.io.inFd = pipeWith("");
        const int code = cli::run({m.dest().string()}, r.io);
        if (code != 0) return 20 + code;
        return slurp(m.dest() / "a.txt") == "alpha\n" ? 0 : 12;
    });
    CHECK(reap(c));
    CHECK(WIFEXITED(c.status));
    CHECK_EQ(WEXITSTATUS(c.status), 0);
}
#endif
