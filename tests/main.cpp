#include "check.h"

// Optional arguments: run only the tests whose name contains one of them.
int main(int argc, char **argv) {
    int failedTests = 0;
    auto &r = jdtest::registry();
    for (auto &c : r) {
        bool wanted = argc < 2;
        for (int i = 1; i < argc; ++i) wanted = wanted || std::string(c.name).find(argv[i]) != std::string::npos;
        if (!wanted) continue;
        jdtest::failuresInCurrent() = 0;
        c.fn();
        if (jdtest::failuresInCurrent() > 0) {
            ++failedTests;
            std::cout << "  in test " << c.name << "\n";
        }
    }
    std::cout << r.size() << " tests, " << failedTests << " failed\n";
    return failedTests == 0 ? 0 : 1;
}
