#include "check.h"

int main() {
    int failedTests = 0;
    auto &r = jdtest::registry();
    for (auto &c : r) {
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
