// drivexport: writes a JeffDrive drive's files to an ordinary folder, from the bucket alone. No JeffDrive app, window, or
// computer's records are needed, so it can be used years from now. It only reads the bucket. See engine/export.h.
//
// Storage settings come from the environment, as for tests/drivebucket.cpp: JD_S3_ENDPOINT, JD_S3_REGION, JD_S3_BUCKET,
// JD_S3_ACCESS_KEY, JD_S3_SECRET_KEY, and optionally JD_S3_PREFIX (the drive's own area of the bucket), JD_S3_PATH_STYLE=0,
// JD_S3_INSECURE=1, and JD_S3_TMP (a scratch folder). The passphrase or recovery key is read from standard input or from a file,
// never from an argument, and is never printed.
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <string>
#include "export.h"
#include "http.h"
#include "s3store.h"
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#undef MessageBox
#else
#include <termios.h>
#include <unistd.h>
#endif

using namespace jd;
namespace fs = std::filesystem;

namespace {

std::atomic<bool> gStop{false};
extern "C" void onInterrupt(int) { gStop = true; }

const char *kHelp =
    "drivexport: write the files of a JeffDrive drive to an ordinary folder.\n"
    "\n"
    "Usage: drivexport [options] DESTINATION\n"
    "\n"
    "DESTINATION is a folder that does not exist yet or is empty. Running the same command again\n"
    "with the same folder finishes an export that was stopped: files already there and correct are\n"
    "left alone. A folder that holds anything else is refused.\n"
    "\n"
    "Options:\n"
    "  --as-of WHEN     the drive as it was then: YYYY-MM-DD (the end of that day, your local time)\n"
    "                   or a full time such as 2026-11-27T14:30:00Z or 2026-11-27T14:30 (local).\n"
    "                   Without it, the drive as it is now.\n"
    "  --folder PATH    only this folder of the drive, written straight into DESTINATION.\n"
    "  --key-file FILE  read the passphrase or recovery key from the first line of FILE.\n"
    "                   Without it, it is read from standard input (typed, with nothing shown, when\n"
    "                   standard input is a terminal). An empty answer means the drive was made\n"
    "                   with encryption off. It is never taken from an argument.\n"
    "  --help           show this text.\n"
    "\n"
    "Where the drive is, from environment variables (as in the JeffDrive tests):\n"
    "  JD_S3_ENDPOINT, JD_S3_BUCKET, JD_S3_ACCESS_KEY, JD_S3_SECRET_KEY   required\n"
    "  JD_S3_REGION       default us-east-1\n"
    "  JD_S3_PREFIX       the drive's own area of the bucket, if it has one\n"
    "  JD_S3_PATH_STYLE   set to 0 for bucket-name addressing\n"
    "  JD_S3_INSECURE     set to 1 to allow plain http to another computer\n"
    "  JD_S3_TMP          a folder for scratch files (default: the system's temporary folder)\n"
    "\n"
    "It never writes to the bucket and never touches any JeffDrive folder on this computer.\n"
    "A summary line is printed for every 1000 files and at the end. The exit code is 0 only if\n"
    "every file was written or already there; 1 if some file failed or the run was stopped; 2 if\n"
    "it could not start (wrong passphrase, bad settings, a destination that is not allowed).\n";

std::string env(const char *name, const char *dflt = "") {
    const char *v = std::getenv(name);
    return v ? v : dflt;
}

bool isTerminal() {
#ifdef _WIN32
    return _isatty(0) != 0;
#else
    return isatty(0) != 0;
#endif
}

// One line from standard input; nothing is shown while it is typed, when it is a terminal.
std::string readSecretLine() {
    const bool tty = isTerminal();
    if (tty) {
        std::fputs("Passphrase or recovery key (empty if the drive is not encrypted): ", stderr);
        std::fflush(stderr);
    }
#ifdef _WIN32
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool changed = tty && GetConsoleMode(in, &mode) && SetConsoleMode(in, mode & ~DWORD(ENABLE_ECHO_INPUT));
#else
    termios old{};
    const bool changed = tty && tcgetattr(0, &old) == 0;
    if (changed) {
        termios quiet = old;
        quiet.c_lflag &= ~tcflag_t(ECHO);
        tcsetattr(0, TCSANOW, &quiet);
    }
#endif
    std::string line;
    std::getline(std::cin, line);
#ifdef _WIN32
    if (changed) SetConsoleMode(in, mode);
#else
    if (changed) tcsetattr(0, TCSANOW, &old);
#endif
    if (tty) std::fputs("\n", stderr);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    return line;
}

bool readKeyFile(const std::string &path, std::string &out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::getline(in, out);
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n')) out.pop_back();
    return true;
}

// Days since 1970-01-01 of a civil date (proleptic Gregorian).
int64_t daysFromCivil(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

bool digits(const std::string &s, size_t at, size_t n, int &out) {
    if (at + n > s.size()) return false;
    out = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[at + i] < '0' || s[at + i] > '9') return false;
        out = out * 10 + (s[at + i] - '0');
    }
    return true;
}

// "YYYY-MM-DD": the last millisecond of that day, local time. "YYYY-MM-DDTHH:MM[:SS]" with a zone ("Z" or +hh:mm) or
// without one (local time): that moment.
bool parseWhen(const std::string &s, int64_t &ms) {
    int y, mo, d, h = 0, mi = 0, se = 0;
    if (!digits(s, 0, 4, y) || s.size() < 10 || s[4] != '-' || !digits(s, 5, 2, mo) || s[7] != '-' || !digits(s, 8, 2, d)) return false;
    if (mo < 1 || mo > 12 || d < 1 || d > 31) return false;
    auto local = [&](int hh, int mm, int ss, int addDays) {
        std::tm t{};
        t.tm_year = y - 1900;
        t.tm_mon = mo - 1;
        t.tm_mday = d + addDays;
        t.tm_hour = hh;
        t.tm_min = mm;
        t.tm_sec = ss;
        t.tm_isdst = -1;
        return int64_t(std::mktime(&t));
    };
    if (s.size() == 10) {
        ms = local(0, 0, 0, 1) * 1000 - 1;
        return true;
    }
    if ((s[10] != 'T' && s[10] != ' ') || !digits(s, 11, 2, h) || s.size() < 16 || s[13] != ':' || !digits(s, 14, 2, mi)) return false;
    size_t at = 16;
    if (at < s.size() && s[at] == ':') {
        if (!digits(s, at + 1, 2, se)) return false;
        at += 3;
    }
    if (h > 23 || mi > 59 || se > 60) return false;
    if (at == s.size()) {
        ms = local(h, mi, se, 0) * 1000;
        return true;
    }
    int64_t offset = 0;
    if (s[at] == 'Z' && at + 1 == s.size()) {
    } else if ((s[at] == '+' || s[at] == '-') && at + 6 == s.size() && s[at + 3] == ':') {
        int oh, om;
        if (!digits(s, at + 1, 2, oh) || !digits(s, at + 4, 2, om)) return false;
        offset = (oh * 3600 + om * 60) * (s[at] == '+' ? 1 : -1);
    } else {
        return false;
    }
    ms = (daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se - offset) * 1000;
    return true;
}

std::string withCommas(uint64_t n) {
    std::string s = std::to_string(n), out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (i && (s.size() - i) % 3 == 0) out += ',';
        out += s[i];
    }
    return out;
}

}  // namespace

int main(int argc, char **argv) {
    std::string dest, asOfText, folder, keyFile;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](std::string &into) {
            if (i + 1 >= argc) { std::fprintf(stderr, "drivexport: %s needs a value (see --help)\n", a.c_str()); std::exit(2); }
            into = argv[++i];
        };
        if (a == "--help" || a == "-h") { std::fputs(kHelp, stdout); return 0; }
        else if (a == "--as-of") next(asOfText);
        else if (a == "--folder") next(folder);
        else if (a == "--key-file") next(keyFile);
        else if (!a.empty() && a[0] == '-' && a != "-") { std::fprintf(stderr, "drivexport: unknown option %s (see --help)\n", a.c_str()); return 2; }
        else if (dest.empty()) dest = a;
        else { std::fprintf(stderr, "drivexport: only one destination folder may be given (see --help)\n"); return 2; }
    }
    if (dest.empty()) { std::fprintf(stderr, "drivexport: give the destination folder (see --help)\n"); return 2; }
    ExportOptions o;
    if (!asOfText.empty()) {
        if (!parseWhen(asOfText, o.asOfMs)) {
            std::fprintf(stderr, "drivexport: --as-of takes YYYY-MM-DD or a time like 2026-11-27T14:30:00Z\n");
            return 2;
        }
        o.asOf = true;
    }
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    o.folder = folder;
    const std::string tmp = env("JD_S3_TMP");
    if (!tmp.empty()) o.scratch = tmp;

    S3Settings s;
    s.endpoint = env("JD_S3_ENDPOINT");
    s.region = env("JD_S3_REGION", "us-east-1");
    s.bucket = env("JD_S3_BUCKET");
    const std::string prefix = env("JD_S3_PREFIX");
    s.keyPrefix = prefix.empty() || prefix.back() == '/' ? prefix : prefix + "/";
    s.pathStyle = env("JD_S3_PATH_STYLE", "1") != "0";
    s.allowInsecure = env("JD_S3_INSECURE") == "1";
    s.accessKeyId = SecretText(env("JD_S3_ACCESS_KEY"));
    s.secretKey = SecretText(env("JD_S3_SECRET_KEY"));
    if (s.endpoint.empty() || s.bucket.empty() || s.accessKeyId.empty() || s.secretKey.empty()) {
        std::fprintf(stderr, "drivexport: set JD_S3_ENDPOINT, JD_S3_BUCKET, JD_S3_ACCESS_KEY, and JD_S3_SECRET_KEY (see --help)\n");
        return 2;
    }
    std::string secret;
    if (!keyFile.empty()) {
        if (!readKeyFile(keyFile, secret)) { std::fprintf(stderr, "drivexport: the key file could not be read\n"); return 2; }
    } else {
        secret = readSecretLine();
    }
    auto opened = S3Store::open(std::move(s), makeCurlClient());
    if (!opened.ok()) { std::fprintf(stderr, "drivexport: cannot use these storage settings: %s\n", opened.status.message.c_str()); return 2; }
    S3Store &store = *opened.value;

    std::signal(SIGINT, onInterrupt);
    uint64_t done = 0, total = 0;
    ExportControl c;
    c.cancelled = []() { return gStop.load(); };
    c.onTotal = [&](uint64_t files, uint64_t bytes) {
        total = files;
        std::printf("exporting %s files, %s bytes\n", withCommas(files).c_str(), withCommas(bytes).c_str());
        std::fflush(stdout);
    };
    c.onFile = [&](const std::string &, int) {
        if (++done % 1000 == 0) {
            std::printf("%s of %s files done\n", withCommas(done).c_str(), withCommas(total).c_str());
            std::fflush(stdout);
        }
    };
    const ExportResult r = exportFromBucket(store, secret, dest, o, c);
    secret.assign(secret.size(), '\0');
    if (!r.status.ok()) {
        std::fprintf(stderr, "drivexport: %s\n", r.refused.empty() ? r.status.message.c_str() : r.refused.c_str());
        return 2;
    }
    std::printf("%s files written (%s bytes), %s already there, %s failed%s\n", withCommas(r.written).c_str(), withCommas(r.bytesWritten).c_str(),
                withCommas(r.alreadyThere).c_str(), withCommas(r.failed).c_str(), r.cancelled ? ", stopped before the end" : "");
    for (size_t i = 0; i < r.failures.size() && i < 50; ++i)
        std::printf("  failed: %s: %s\n", r.failures[i].path.c_str(), r.failures[i].reason.c_str());
    if (r.failed > 50) std::printf("  and %s more\n", withCommas(r.failed - 50).c_str());
    if (r.cancelled) std::printf("Run the same command again to finish.\n");
    return r.ok() ? 0 : 1;
}
