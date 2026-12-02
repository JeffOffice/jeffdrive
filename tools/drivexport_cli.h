// The logic of the drivexport program (tools/drivexport.cpp), apart from the program's main(), so the tests can run it: the
// arguments, the --as-of parser, reading the passphrase or recovery key, the summary, and the exit code. The terminal (a file
// descriptor), the clock, the environment, the bucket, and the two output streams are passed in.
#pragma once
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "s3store.h"
#include "store.h"

namespace jd {
namespace cli {

// The largest passphrase, recovery key, or key file that is read, in bytes.
constexpr size_t kMaxSecretBytes = 4096;

struct Io {
    int inFd = 0;                                      // where the passphrase is read from (a terminal is typed into with echo off)
    std::function<void(const std::string &)> out;      // standard output
    std::function<void(const std::string &)> err;      // standard error (the prompt too)
    std::function<int64_t()> nowMs;                    // the clock, ms since 1970 UTC
    std::function<std::string(const std::string &)> env;  // an environment variable, "" if it is not set
    // The bucket for these settings; null, with `why`, if they cannot be used.
    std::function<std::unique_ptr<ObjectStore>(S3Settings &&, std::string &why)> openStore;
    // True only in the program itself: Ctrl-C and the other signals are caught (see run()). Tests that send signals set it in
    // a child process.
    bool handleSignals = false;
    // Only for tests: sees the passphrase string at the moment the drive is open and it has been wiped (every byte zero).
    std::function<void(const std::string &)> secretProbe;
};

// The real terminal, clock, environment, and S3 bucket.
Io realIo();

struct Args {
    bool ok = true;
    bool help = false;
    std::string error;       // when !ok: one line, no "drivexport:" in front
    std::string dest, asOf, folder, keyFile;
};
// `args` are the command line without the program's name.
Args parseArgs(const std::vector<std::string> &args);

struct AsOf {
    bool ok = false;
    int64_t ms = 0;          // ms since 1970 UTC
    std::string note;        // one line to tell the person, if a local time had to be settled (daylight saving)
    std::string error;       // when !ok: one line
};
// How a local wall time becomes an instant. The system's own is mktime and localtime; a test gives one of its own, since the
// C library of Windows knows neither zone names nor the rules of a TZ setting.
struct LocalClock {
    // Like mktime: the wall time in the fields, tm_isdst 0 or 1 as the hint; seconds since 1970 UTC, or -1.
    std::function<time_t(std::tm &)> make;
    // Like localtime_r: the wall time at that instant. False if it cannot be said.
    std::function<bool(time_t, std::tm &)> local;
};
const LocalClock &systemClock();
// "YYYY-MM-DD" (the end of that day, local time) or "YYYY-MM-DDTHH:MM[:SS]" with an optional "Z" or "+HH:MM" / "-HH:MM".
// `nowMs`: a moment after it is refused.
AsOf parseAsOf(const std::string &text, int64_t nowMs);
// The same with the local time read through `clock`.
AsOf parseAsOf(const std::string &text, int64_t nowMs, const LocalClock &clock);

// The passphrase or recovery key from a file: refuses a folder, an empty file, and one over kMaxSecretBytes; removes one
// final line end ("\n" or "\r\n") and a UTF-8 byte-order mark. `warning` (not a refusal): the file can be read by other users.
bool readKeyFile(const std::string &path, std::string &secret, std::string &warning, std::string &error);
// One line from `io.inFd`. On a terminal, echo is off only while it is read and is back on every way out of the function
// and on SIGINT, SIGTERM, SIGHUP, SIGQUIT, and SIGTSTP (when `io.handleSignals`).
bool readSecretLine(Io &io, std::string &secret, std::string &error);
// True if the fixed buffer the secret is read into holds nothing but zeros (for the tests).
bool secretBufferIsClear();
// No core files, and (Linux) not dumpable, so the secret and the key cannot be read from a dump. Call first thing.
void hardenProcess();

const char *helpText();
// The whole program: 0 complete, 1 stopped / some file failed / incomplete, 2 not started.
int run(const std::vector<std::string> &args, Io &io);

}  // namespace cli
}  // namespace jd
