#include <chrono>
#include <cstring>
#include "check.h"

// Arguments: --slow also runs the tests marked SLOW_TEST; --times prints each
// test's seconds; any other argument runs only the tests whose name contains it.
int main(int argc, char **argv) {
    int failedTests = 0, skipped = 0, ran = 0;
    bool slow = false, times = false;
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
    std::cout << ran << " tests, " << failedTests << " failed";
    if (skipped) std::cout << ", " << skipped << " slow tests skipped (run with --slow)";
    std::cout << "\n";
    return failedTests == 0 ? 0 : 1;
}
