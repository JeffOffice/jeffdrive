#include "drivexport_cli.h"
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include "export.h"
#include "http.h"
#ifdef _WIN32
#include <io.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef MessageBox
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

namespace jd {
namespace cli {
namespace fs = std::filesystem;

namespace {

// ---- the one buffer a passphrase is read into: fixed, locked in memory where the system allows it, and wiped after use.

constexpr size_t kBuf = kMaxSecretBytes + 8;
char gBuf[kBuf];
std::mutex gBufMutex;
bool gLocked = false;

void wipeBytes(void *p, size_t n) {
    volatile unsigned char *v = static_cast<volatile unsigned char *>(p);
    while (n--) *v++ = 0;
}
void wipeBuffer() { wipeBytes(gBuf, kBuf); }

void lockBuffer() {
#ifndef _WIN32
    if (!gLocked) gLocked = mlock(gBuf, kBuf) == 0;   // best effort: a refusal (a low limit) is not an error
#endif
}

// A secret as a string that never reallocates (so no stray copies are left on the heap).
void makeSecret(const char *p, size_t n, std::string &out) {
    out.clear();
    out.reserve(kMaxSecretBytes + 1);
    out.assign(p, n);
}

void wipeString(std::string &s) {
    if (!s.empty()) wipeBytes(&s[0], s.size());
}

// Removes a UTF-8 byte-order mark at the start and one line end ("\n" or "\r\n") at the end.
void cleanSecret(const char *&p, size_t &n) {
    if (n >= 3 && static_cast<unsigned char>(p[0]) == 0xEF && static_cast<unsigned char>(p[1]) == 0xBB && static_cast<unsigned char>(p[2]) == 0xBF) {
        p += 3;
        n -= 3;
    }
    if (n >= 1 && p[n - 1] == '\n') {
        --n;
        if (n >= 1 && p[n - 1] == '\r') --n;
    }
}

std::string withCommas(uint64_t n) {
    std::string s = std::to_string(n), out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i && (s.size() - i) % 3 == 0) out += ',';
        out += s[i];
    }
    return out;
}

#ifndef _WIN32

// ---- the terminal's echo, put back on every way out

termios gSaved, gQuiet;
volatile sig_atomic_t gArmed = 0;
int gTermFd = -1;
struct sigaction gPromptAction, gDefaultAction;
const int kPromptSignals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
struct sigaction gOldActions[sizeof(kPromptSignals) / sizeof(kPromptSignals[0])];

// Only calls that are safe in a signal handler (tcsetattr, sigaction, raise). The signal then takes its default action; for
// the stop signal, we are back here once the program is continued, and the echo is turned off again.
extern "C" void onPromptSignal(int sig) {
    const int saved = errno;
    if (gArmed) tcsetattr(gTermFd, TCSANOW, &gSaved);
    sigaction(sig, &gDefaultAction, nullptr);
    raise(sig);
    if (sig == SIGTSTP) {
        sigaction(sig, &gPromptAction, nullptr);
        if (gArmed) tcsetattr(gTermFd, TCSANOW, &gQuiet);
    }
    errno = saved;
}

// Echo off on `fd` (a terminal), with the handlers that put it back armed first. False if it could not be done.
bool armEcho(int fd) {
    if (tcgetattr(fd, &gSaved) != 0) return false;
    gQuiet = gSaved;
    gQuiet.c_lflag &= ~tcflag_t(ECHO);
    gTermFd = fd;
    std::memset(&gPromptAction, 0, sizeof gPromptAction);
    gPromptAction.sa_handler = onPromptSignal;
    sigemptyset(&gPromptAction.sa_mask);
    gPromptAction.sa_flags = SA_NODEFER;
    std::memset(&gDefaultAction, 0, sizeof gDefaultAction);
    gDefaultAction.sa_handler = SIG_DFL;
    sigemptyset(&gDefaultAction.sa_mask);
    return true;
}

void installPromptHandlers() {
    for (size_t i = 0; i < sizeof(kPromptSignals) / sizeof(kPromptSignals[0]); ++i) sigaction(kPromptSignals[i], &gPromptAction, &gOldActions[i]);
}
void removePromptHandlers() {
    for (size_t i = 0; i < sizeof(kPromptSignals) / sizeof(kPromptSignals[0]); ++i) sigaction(kPromptSignals[i], &gOldActions[i], nullptr);
}

// Puts the echo back (safe to call at any time, and more than once).
void restoreEcho() {
    if (gArmed) {
        tcsetattr(gTermFd, TCSANOW, &gSaved);
        gArmed = 0;
    }
}

// ---- Ctrl-C while the export runs: the first asks it to stop, the second leaves at once.

int gSigPipe[2] = {-1, -1};
extern "C" void onRunSignal(int) {
    const int saved = errno;
    const char c = 's';
    if (gSigPipe[1] >= 0) (void)!write(gSigPipe[1], &c, 1);
    errno = saved;
}

class RunSignals {
public:
    RunSignals(std::atomic<bool> &stop, std::function<void()> onSecond, std::function<void(const std::string &)> say) {
        if (pipe(gSigPipe) != 0) { gSigPipe[0] = gSigPipe[1] = -1; return; }
        for (int fd : gSigPipe) fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(gSigPipe[1], F_SETFL, O_NONBLOCK);
        thread_ = std::thread([this, &stop, onSecond, say]() {
            int count = 0;
            for (;;) {
                char c = 0;
                const ssize_t n = read(gSigPipe[0], &c, 1);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0 || c == 'q') return;
                if (++count == 1) {
                    stop = true;
                    say("Stopping at the next safe point. Press Ctrl-C again to quit at once.\n");
                } else {
                    onSecond();
                    _exit(130);
                }
            }
        });
        struct sigaction sa;
        std::memset(&sa, 0, sizeof sa);
        sa.sa_handler = onRunSignal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, &old_);
        armed_ = true;
    }
    ~RunSignals() {
        if (armed_) sigaction(SIGINT, &old_, nullptr);
        if (thread_.joinable()) {
            const char q = 'q';
            (void)!write(gSigPipe[1], &q, 1);
            thread_.join();
        }
        for (int &fd : gSigPipe) {
            if (fd >= 0) close(fd);
            fd = -1;
        }
    }

private:
    std::thread thread_;
    struct sigaction old_;
    bool armed_ = false;
};

#endif

std::mutex gScratchMutex;
fs::path gScratch;

// Removes this run's scratch folder, when it is what it should be: a real folder (not a link) named as the export names it.
void removeScratch() {
    fs::path p;
    {
        std::lock_guard<std::mutex> l(gScratchMutex);
        p = gScratch;
        gScratch.clear();
    }
    if (p.empty() || p.filename().string().compare(0, 17, "jeffdrive-export-") != 0) return;
    std::error_code ec;
    if (fs::symlink_status(p, ec).type() != fs::file_type::directory) return;
    fs::remove_all(p, ec);
}

// ---- --as-of

int64_t daysFromCivil(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

std::string utcText(int64_t sec) {
    int64_t days = sec / 86400, rem = sec % 86400;
    if (rem < 0) { rem += 86400; --days; }
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const int64_t doe = days - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    const int d = int(doy - (153 * mp + 2) / 5 + 1);
    const int m = int(mp < 10 ? mp + 3 : mp - 9);
    const int64_t y = yoe + era * 400 + (m <= 2);
    char buf[40];
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02dZ", int(y), m, d, int(rem / 3600), int(rem / 60 % 60), int(rem % 60));
    return buf;
}

bool digitsAt(const std::string &s, size_t at, size_t n, int &out) {
    if (at + n > s.size()) return false;
    out = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[at + i] < '0' || s[at + i] > '9') return false;
        out = out * 10 + (s[at + i] - '0');
    }
    return true;
}

int daysInMonth(int y, int m) {
    static const int d[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : d[m - 1];
}

bool systemLocalOf(time_t t, std::tm &out) {
#ifdef _WIN32
    return localtime_s(&out, &t) == 0;
#else
    return localtime_r(&t, &out) != nullptr;
#endif
}

// The local wall time as seconds since 1970 UTC. A time that does not exist (the clocks skipped it) or happens twice (they went
// back) gets the later instant, and `note` says so. False if the system cannot make the time.
bool localSeconds(const LocalClock &clock, int y, int mo, int d, int h, int mi, int s, int64_t &sec, std::string &note) {
    std::tm base{};
    base.tm_year = y - 1900;
    base.tm_mon = mo - 1;
    base.tm_mday = d;
    base.tm_hour = h;
    base.tm_min = mi;
    base.tm_sec = s;
    auto make = [&](int isdst) {
        std::tm t = base;
        t.tm_isdst = isdst;
        return clock.make(t);
    };
    auto matches = [&](time_t t) {
        std::tm l{};
        return t != time_t(-1) && clock.local(t, l) && l.tm_year == base.tm_year && l.tm_mon == base.tm_mon && l.tm_mday == base.tm_mday &&
               l.tm_hour == h && l.tm_min == mi && l.tm_sec == s;
    };
    const time_t a = make(0), b = make(1);
    if (a == time_t(-1) && b == time_t(-1)) return false;
    const bool ma = matches(a), mb = matches(b);
    if (ma && mb && a != b) {
        sec = std::max<int64_t>(a, b);
        note = "That local time happens twice (the clocks go back); using the later one, " + utcText(sec) + ".";
    } else if (ma || mb) {
        sec = ma ? int64_t(a) : int64_t(b);
    } else {
        sec = std::max<int64_t>(a == time_t(-1) ? INT64_MIN : int64_t(a), b == time_t(-1) ? INT64_MIN : int64_t(b));
        note = "That local time does not exist (the clocks skip it); using the later moment, " + utcText(sec) + ".";
    }
    return true;
}

AsOf asOfFail(const std::string &why) {
    AsOf r;
    r.error = "--as-of: " + why;
    return r;
}

}  // namespace

// ---- arguments

Args parseArgs(const std::vector<std::string> &args) {
    Args a;
    auto fail = [&](const std::string &why) {
        a.ok = false;
        a.error = why;
        return a;
    };
    bool rest = false;
    bool haveDest = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &s = args[i];
        auto value = [&](std::string &into) {
            if (i + 1 >= args.size()) return false;
            into = args[++i];
            return true;
        };
        if (!rest && s == "--") { rest = true; continue; }
        if (!rest && (s == "--help" || s == "-h")) { a.help = true; return a; }
        if (!rest && s == "--as-of") { if (!value(a.asOf)) return fail("--as-of needs a value (see --help)"); continue; }
        if (!rest && s == "--folder") { if (!value(a.folder)) return fail("--folder needs a value (see --help)"); continue; }
        if (!rest && s == "--key-file") { if (!value(a.keyFile)) return fail("--key-file needs a value (see --help)"); continue; }
        if (!rest && !s.empty() && s[0] == '-') {
            if (s == "-") return fail("\"-\" is not a folder name; to use a folder whose name starts with a dash, put -- before it");
            return fail("unknown option " + s + " (see --help; a folder whose name starts with a dash goes after --)");
        }
        if (rest && s == "-") return fail("\"-\" cannot be used as the destination folder; give a folder name");
        if (haveDest) return fail("only one destination folder may be given (see --help)");
        if (s.empty()) return fail("the destination folder name is empty (see --help)");
        a.dest = s;
        haveDest = true;
    }
    if (!haveDest) return fail("give the destination folder (see --help)");
    return a;
}

const LocalClock &systemClock() {
    static const LocalClock c{[](std::tm &t) { return std::mktime(&t); }, systemLocalOf};
    return c;
}

AsOf parseAsOf(const std::string &s, int64_t nowMs) { return parseAsOf(s, nowMs, systemClock()); }

AsOf parseAsOf(const std::string &s, int64_t nowMs, const LocalClock &clock) {
    const char *shape = "--as-of takes YYYY-MM-DD or YYYY-MM-DDTHH:MM[:SS] with an optional Z or +HH:MM, such as 2026-11-27T14:30:00Z";
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (s.size() < 10 || !digitsAt(s, 0, 4, y) || s[4] != '-' || !digitsAt(s, 5, 2, mo) || s[7] != '-' || !digitsAt(s, 8, 2, d)) {
        AsOf r;
        r.error = shape;
        return r;
    }
    if (y < 2020 || y > 2200) return asOfFail("the year must be from 2020 to 2200");
    if (mo < 1 || mo > 12) return asOfFail("month " + std::to_string(mo) + " does not exist; months are 01 to 12");
    if (d < 1 || d > daysInMonth(y, mo)) {
        static const char *names[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
        return asOfFail(s.substr(0, 10) + " is not a real date; " + names[mo - 1] + " " + std::to_string(y) + " has " + std::to_string(daysInMonth(y, mo)) + " days");
    }
    AsOf r;
    int64_t sec = 0;
    std::string note;
    const bool dayOnly = s.size() == 10;
    if (dayOnly) {
        if (!localSeconds(clock, y, mo, d, 23, 59, 59, sec, note)) return asOfFail("this computer cannot work out that local time");
        r.ms = sec * 1000 + 999;
    } else {
        if (s[10] != 'T' || !digitsAt(s, 11, 2, h) || s.size() < 16 || s[13] != ':' || !digitsAt(s, 14, 2, mi)) {
            r.error = shape;
            return r;
        }
        size_t at = 16;
        if (at < s.size() && s[at] == ':') {
            if (!digitsAt(s, at + 1, 2, se)) { r.error = shape; return r; }
            at += 3;
        }
        if (h > 23) return asOfFail("the hour must be 00 to 23");
        if (mi > 59) return asOfFail("the minute must be 00 to 59");
        if (se > 59) return asOfFail("the second must be 00 to 59 (60 is not accepted)");
        if (at == s.size()) {
            if (!localSeconds(clock, y, mo, d, h, mi, se, sec, note)) return asOfFail("this computer cannot work out that local time");
        } else {
            int64_t offset = 0;
            if (s[at] == 'Z' && at + 1 == s.size()) {
            } else if ((s[at] == '+' || s[at] == '-') && at + 6 == s.size() && s[at + 3] == ':') {
                int oh = 0, om = 0;
                if (!digitsAt(s, at + 1, 2, oh) || !digitsAt(s, at + 4, 2, om)) { r.error = shape; return r; }
                if (oh > 14 || om > 59 || (oh == 14 && om > 0)) return asOfFail("the offset must be between -14:00 and +14:00");
                offset = int64_t(oh * 3600 + om * 60) * (s[at] == '+' ? 1 : -1);
            } else {
                r.error = shape;
                return r;
            }
            sec = daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - offset;
        }
        r.ms = sec * 1000;
    }
    if (r.ms > nowMs)
        return asOfFail(dayOnly ? "The end of that day has not come yet. Leave out --as-of to export the drive as it is now."
                                : "that moment has not happened yet");
    r.ok = true;
    r.note = note;
    return r;
}

// ---- the key

bool readKeyFile(const std::string &path, std::string &secret, std::string &warning, std::string &error) {
    secret.clear();
    warning.clear();
#ifdef _WIN32
    // (a wide path, so that a name with letters beyond the ANSI code page opens)
    FILE *f = _wfopen(std::filesystem::u8path(path).c_str(), L"rb");
    if (!f) { error = "the key file could not be opened"; return false; }
    std::lock_guard<std::mutex> lock(gBufMutex);
    const size_t n = std::fread(gBuf, 1, kBuf, f);
    std::fclose(f);
    if (n == 0) { error = "the key file is empty"; return false; }
    if (n > kMaxSecretBytes) { wipeBuffer(); error = "the key file is larger than 4096 bytes"; return false; }
    const char *p = gBuf;
    size_t len = n;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        error = "the key file could not be opened: " + std::string(std::strerror(errno));
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0) { close(fd); error = "the key file could not be looked at"; return false; }
    if (S_ISDIR(st.st_mode)) { close(fd); error = "the key file is a folder, not a file"; return false; }
    if (!S_ISREG(st.st_mode)) { close(fd); error = "the key file is not an ordinary file"; return false; }
    if (st.st_size == 0) { close(fd); error = "the key file is empty"; return false; }
    if (st.st_size > off_t(kMaxSecretBytes)) { close(fd); error = "the key file is larger than 4096 bytes"; return false; }
    if (st.st_mode & (S_IRGRP | S_IROTH)) warning = "the key file can be read by other users of this computer; run chmod 600 on it";
    std::lock_guard<std::mutex> lock(gBufMutex);
    lockBuffer();
    size_t n = 0;
    for (;;) {
        const ssize_t got = read(fd, gBuf + n, kBuf - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += size_t(got);
    }
    close(fd);
    if (n == 0 || n > kMaxSecretBytes) {
        wipeBuffer();
        error = n == 0 ? "the key file could not be read" : "the key file is larger than 4096 bytes";
        return false;
    }
    const char *p = gBuf;
    size_t len = n;
#endif
    cleanSecret(p, len);
    if (len == 0) {
        wipeBuffer();
        error = "the key file has no text in it besides a line end";
        return false;
    }
    makeSecret(p, len, secret);
    wipeBuffer();
    return true;
}

bool readSecretLine(Io &io, std::string &secret, std::string &error) {
    secret.clear();
    std::lock_guard<std::mutex> lock(gBufMutex);
    lockBuffer();
    bool tty = false;
#ifdef _WIN32
    tty = _isatty(io.inFd) != 0;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool changed = tty && GetConsoleMode(in, &mode) && SetConsoleMode(in, mode & ~DWORD(ENABLE_ECHO_INPUT));
    if (changed && io.err) io.err("Passphrase or recovery key (empty if the drive is not encrypted): ");
#else
    tty = io.inFd >= 0 && isatty(io.inFd) != 0;
    bool changed = false;
    if (tty && armEcho(io.inFd)) {
        gArmed = 1;
        if (io.handleSignals) installPromptHandlers();
        if (tcsetattr(io.inFd, TCSAFLUSH, &gQuiet) == 0) changed = true;
        else gArmed = 0;
    }
    // The prompt comes after echo is off, so a person who sees it can type.
    if (tty && io.err) io.err("Passphrase or recovery key (empty if the drive is not encrypted): ");
#endif
    size_t n = 0;
    bool tooLong = false, failed = false;
    int failure = 0;
    for (;;) {
#ifdef _WIN32
        const int got = _read(io.inFd, gBuf + n, unsigned(kBuf - n));
#else
        const ssize_t got = read(io.inFd, gBuf + n, kBuf - n);
        if (got < 0 && errno == EINTR) continue;
#endif
        if (got < 0) { failed = true; failure = errno; break; }
        if (got == 0) break;
        const char *nl = static_cast<const char *>(std::memchr(gBuf + n, '\n', size_t(got)));
        if (nl) { n = size_t(nl - gBuf) + 1; break; }
        n += size_t(got);
        if (n > kMaxSecretBytes) { tooLong = true; break; }
    }
#ifdef _WIN32
    if (changed) SetConsoleMode(in, mode);
#else
    if (changed) {
        restoreEcho();
        if (io.handleSignals) removePromptHandlers();
    }
#endif
    if (tty && io.err) io.err("\n");
    const char *p = gBuf;
    size_t len = n;
    cleanSecret(p, len);
    if (failed) {
        error = std::string("the passphrase could not be read: ") + std::strerror(failure);
    } else if (tooLong || len > kMaxSecretBytes) {
        error = "that is longer than 4096 bytes; a passphrase or recovery key is not that long";
    } else {
        makeSecret(p, len, secret);
        wipeBuffer();
        return true;
    }
    wipeBuffer();
    return false;
}

bool secretBufferIsClear() {
    std::lock_guard<std::mutex> lock(gBufMutex);
    for (size_t i = 0; i < kBuf; ++i)
        if (gBuf[i] != 0) return false;
    return true;
}

void hardenProcess() {
#ifndef _WIN32
    rlimit none{0, 0};
    setrlimit(RLIMIT_CORE, &none);
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0);
#endif
#endif
}

const char *helpText() {
    return
        "drivexport: write the files of a JeffDrive drive to an ordinary folder.\n"
        "\n"
        "Usage: drivexport [options] DESTINATION\n"
        "\n"
        "DESTINATION is a folder that does not exist yet or is empty. If an export is stopped, run the same\n"
        "command again with the same folder to finish it: files that are already there and correct are\n"
        "left alone. A folder that holds anything else is refused. A name that starts with a dash must\n"
        "come after --.\n"
        "\n"
        "Options:\n"
        "  --as-of WHEN     the drive as it was then, in one of two forms. YYYY-MM-DD is the end of that day\n"
        "                   by your computer's clock, such as 2026-11-27. YYYY-MM-DDTHH:MM[:SS] is a time,\n"
        "                   with an optional Z (UTC) or an offset such as +02:00 or -05:00; without one it\n"
        "                   is your local time. Years 2020 to 2200; a moment that has not happened yet is\n"
        "                   refused. Without --as-of, the drive as it is now.\n"
        "  --folder PATH    only this folder of the drive, written straight into DESTINATION.\n"
        "  --key-file FILE  read the passphrase or recovery key from FILE (up to 4096 bytes; one final line\n"
        "                   end and a byte-order mark are ignored). Without it, the key is read from standard\n"
        "                   input: typed with nothing shown when that is a terminal. An empty answer means the\n"
        "                   drive was made with encryption off. It is never taken from an argument, and it is\n"
        "                   never printed.\n"
        "  --help           show this text.\n"
        "\n"
        "Where the drive is, from environment variables:\n"
        "  JD_S3_ENDPOINT, JD_S3_BUCKET, JD_S3_ACCESS_KEY, JD_S3_SECRET_KEY   required\n"
        "  JD_S3_REGION       default us-east-1\n"
        "  JD_S3_PREFIX       the drive's own area of the bucket, if it has one\n"
        "  JD_S3_PATH_STYLE   set to 0 for bucket-name addressing\n"
        "  JD_S3_INSECURE     set to 1 to allow plain http to another computer\n"
        "  JD_S3_TMP          a folder for scratch files (default: the system's temporary folder)\n"
        "\n"
        "Example: the drive as it was at noon UTC on November 27, 2026, into a new folder, with the\n"
        "passphrase kept in a file only you can read:\n"
        "  export JD_S3_ENDPOINT=https://s3.example.com JD_S3_BUCKET=my-bucket\n"
        "  export JD_S3_ACCESS_KEY=... JD_S3_SECRET_KEY=...\n"
        "  drivexport --as-of 2026-11-27T12:00:00Z --key-file ~/drive-key.txt ~/Restored\n"
        "\n"
        "It never writes to the bucket and never touches any JeffDrive folder on this computer. A summary\n"
        "line is printed every 1000 files and at the end. Press Ctrl-C once to stop at the next safe point\n"
        "(the summary is still printed), and twice to quit at once.\n"
        "\n"
        "\"Incomplete\" means part of the drive's record could not be read, so files recorded after the\n"
        "unreadable or missing part are not in the export, even though every file that could be read was\n"
        "written. The summary and the reason are printed, and the exit code is 1.\n"
        "\n"
        "Exit codes:\n"
        "  0  every file was written or was already there, and nothing is incomplete\n"
        "  1  a file failed, the run was stopped, or the export is incomplete\n"
        "  2  it did not start: wrong passphrase, bad settings or arguments, or a destination that is not allowed\n";
}

Io realIo() {
    Io io;
    io.inFd = 0;
    io.out = [](const std::string &s) { std::fputs(s.c_str(), stdout); std::fflush(stdout); };
    io.err = [](const std::string &s) { std::fputs(s.c_str(), stderr); std::fflush(stderr); };
    io.nowMs = []() { return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()); };
    io.env = [](const std::string &name) {
        const char *v = std::getenv(name.c_str());
        return std::string(v ? v : "");
    };
    io.openStore = [](S3Settings &&settings, std::string &why) -> std::unique_ptr<ObjectStore> {
        auto opened = S3Store::open(std::move(settings), makeCurlClient());
        if (!opened.ok()) {
            why = opened.status.message;
            return nullptr;
        }
        return std::unique_ptr<ObjectStore>(std::move(opened.value));
    };
    io.handleSignals = true;
    return io;
}

int run(const std::vector<std::string> &argv, Io &io) {
    auto err = [&](const std::string &s) { if (io.err) io.err(s); };
    auto out = [&](const std::string &s) { if (io.out) io.out(s); };
    const Args a = parseArgs(argv);
    if (a.help) {
        out(helpText());
        return 0;
    }
    if (!a.ok) {
        err("drivexport: " + a.error + "\n");
        return 2;
    }
    ExportOptions o;
    if (!a.asOf.empty()) {
        const AsOf w = parseAsOf(a.asOf, io.nowMs());
        if (!w.ok) {
            err("drivexport: " + w.error + "\n");
            return 2;
        }
        if (!w.note.empty()) err("drivexport: " + w.note + "\n");
        o.asOf = true;
        o.asOfMs = w.ms;
    }
    std::string folder = a.folder;
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    o.folder = folder;
    o.clock = io.nowMs;
    const std::string tmp = io.env("JD_S3_TMP");
    if (!tmp.empty()) o.scratch = tmp;

    S3Settings s;
    s.endpoint = io.env("JD_S3_ENDPOINT");
    s.region = io.env("JD_S3_REGION");
    if (s.region.empty()) s.region = "us-east-1";
    s.bucket = io.env("JD_S3_BUCKET");
    const std::string prefix = io.env("JD_S3_PREFIX");
    s.keyPrefix = prefix.empty() || prefix.back() == '/' ? prefix : prefix + "/";
    const std::string pathStyle = io.env("JD_S3_PATH_STYLE");
    s.pathStyle = pathStyle.empty() ? true : pathStyle != "0";
    s.allowInsecure = io.env("JD_S3_INSECURE") == "1";
    s.accessKeyId = SecretText(io.env("JD_S3_ACCESS_KEY"));
    s.secretKey = SecretText(io.env("JD_S3_SECRET_KEY"));
    if (s.endpoint.empty() || s.bucket.empty() || s.accessKeyId.empty() || s.secretKey.empty()) {
        err("drivexport: set JD_S3_ENDPOINT, JD_S3_BUCKET, JD_S3_ACCESS_KEY, and JD_S3_SECRET_KEY (see --help)\n");
        return 2;
    }
    std::string why;
    std::unique_ptr<ObjectStore> store = io.openStore(std::move(s), why);
    if (!store) {
        err("drivexport: cannot use these storage settings: " + why + "\n");
        return 2;
    }
    // The key: from the file, or typed. Nothing is asked of the bucket before it is in hand.
    std::string secret;
    if (!a.keyFile.empty()) {
        std::string warning, problem;
        if (!readKeyFile(a.keyFile, secret, warning, problem)) {
            err("drivexport: " + problem + "\n");
            return 2;
        }
        if (!warning.empty()) err("drivexport: warning: " + warning + "\n");
    } else {
        std::string problem;
        if (!readSecretLine(io, secret, problem)) {
            err("drivexport: " + problem + "\n");
            return 2;
        }
    }

    std::atomic<bool> stop{false};
    uint64_t done = 0, total = 0;
    ExportControl c;
    c.cancelled = [&]() { return stop.load(); };
    c.opened = [&]() {
        wipeString(secret);
        if (io.secretProbe) io.secretProbe(secret);
    };
    c.scratchMade = [&](const fs::path &p) {
        std::lock_guard<std::mutex> l(gScratchMutex);
        gScratch = p;
    };
    c.onTotal = [&](uint64_t files, uint64_t bytes) {
        total = files;
        out("exporting " + withCommas(files) + " files, " + withCommas(bytes) + " bytes\n");
    };
    c.onFile = [&](const std::string &, int) {
        if (++done % 1000 == 0) out(withCommas(done) + " of " + withCommas(total) + " files done\n");
    };
#ifndef _WIN32
    std::unique_ptr<RunSignals> signals;
    if (io.handleSignals)
        signals.reset(new RunSignals(stop, [&]() {
            restoreEcho();
            removeScratch();
            err("\ndrivexport: quit at once; run the same command again to finish.\n");
        }, err));
#endif
    const ExportResult r = exportFromBucket(*store, secret, a.dest, o, c);
    wipeString(secret);
    secret.clear();
    {
        std::lock_guard<std::mutex> l(gScratchMutex);
        gScratch.clear();
    }
    if (!r.status.ok() && !r.incomplete) {
        err("drivexport: " + (r.refused.empty() ? r.status.message : r.refused) + "\n");
        return 2;
    }
    out(withCommas(r.written) + " files written (" + withCommas(r.bytesWritten) + " bytes), " + withCommas(r.alreadyThere) + " already there, " +
        withCommas(r.failed) + " failed" + (r.cancelled ? ", stopped before the end" : "") + "\n");
    for (size_t i = 0; i < r.failures.size() && i < 50; ++i) out("  failed: " + r.failures[i].path + ": " + r.failures[i].reason + "\n");
    if (r.failed > 50) out("  and " + withCommas(r.failed - 50) + " more\n");
    if (r.cancelled) out("Stopped. Run the same command again to finish.\n");
    if (r.incomplete) {
        err("drivexport: incomplete: " + r.incompleteReason + "\n");
        err("drivexport: the files that could be read were written; the rest of the drive is not in this export.\n");
        return 1;
    }
    return r.ok() ? 0 : 1;
}

}  // namespace cli
}  // namespace jd
