#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <random>
#ifdef _WIN32
#include <process.h>
#define JD_GETPID _getpid
#else
#include <unistd.h>
#define JD_GETPID getpid
#endif
#include "check.h"

namespace jdtest {
const std::filesystem::path &tmpRoot() {
    static const std::filesystem::path p = [] {
        std::filesystem::path d = std::filesystem::path(JD_TEST_BASE) / ("p" + std::to_string(JD_GETPID()) + "-" + std::to_string(std::random_device{}()));
        std::error_code ec;
        std::filesystem::create_directories(d, ec);
        return d;
    }();
    return p;
}
}  // namespace jdtest

// The test that is running, for the crash handlers below (a crash gives a system's own message no name: on macOS only
// "Abort trap: 6"). JD_TEST_NAMES=1 also prints each name as the test starts.
static const char *g_current = "(none yet)";

static void reportCrash(const char *what) {
    std::fprintf(stderr, "\nCRASH in test %s: %s\n", g_current, what);
    std::fflush(stderr);
}

static void onSignal(int sig) {
    reportCrash(sig == SIGSEGV ? "SIGSEGV (a bad memory access)" : sig == SIGABRT ? "SIGABRT (an abort or a failed assert)" : "a fatal signal");
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

static void onTerminate() {
    std::string what = "std::terminate (no exception in flight; a joinable thread destroyed, or a noexcept function threw)";
    if (std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception &x) {
            what = std::string("uncaught exception: ") + x.what();
        } catch (...) {
            what = "uncaught exception of an unknown type";
        }
    }
    reportCrash(what.c_str());
    std::abort();
}

// Arguments: --slow also runs the tests marked SLOW_TEST; --times prints each
// test's seconds; any other argument runs only the tests whose name contains it.
int main(int argc, char **argv) {
    int failedTests = 0, skipped = 0, ran = 0;
    bool slow = false, times = false;
    const bool names = std::getenv("JD_TEST_NAMES") && *std::getenv("JD_TEST_NAMES") && std::strcmp(std::getenv("JD_TEST_NAMES"), "0") != 0;
    std::cout << std::unitbuf;   // (what was printed before a crash is in the log, not lost in the buffer)
    std::set_terminate(onTerminate);
    std::signal(SIGABRT, onSignal);
    std::signal(SIGSEGV, onSignal);
    std::vector<std::string> wanted;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--slow")) slow = true;
        else if (!std::strcmp(argv[i], "--times")) times = true;
        else wanted.push_back(argv[i]);
    }
    auto &r = jdtest::registry();
    for (auto &c : r) {
        bool want = wanted.empty();
        for (const std::string &w : wanted) want = want || std::string(c.name).find(w) != std::string::npos;
        if (!want) continue;
        if (c.slow && !slow) {
            ++skipped;
            continue;
        }
        ++ran;
        g_current = c.name;
        if (names) std::cout << "START " << c.name << "\n";
        jdtest::failuresInCurrent() = 0;
        auto t0 = std::chrono::steady_clock::now();
        c.fn();
        double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        if (times) std::cout << "  " << secs << " s  " << c.name << "\n";
        if (jdtest::failuresInCurrent() > 0) {
            ++failedTests;
            std::cout << "  in test " << c.name << "\n";
        }
    }
    jdtest::removeTmpRoot();
    std::cout << ran << " tests, " << failedTests << " failed";
    if (skipped) std::cout << ", " << skipped << " slow tests skipped (run with --slow)";
    std::cout << "\n";
    return failedTests == 0 ? 0 : 1;
}
