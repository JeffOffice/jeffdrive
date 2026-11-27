// A tiny test harness: no framework to download or keep current.
// TEST(name) { CHECK(cond); CHECK_EQ(a, b); } registers a test; main() runs
// them all, prints one line per failed check and a final summary line.
#pragma once
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace jdtest {
struct Case { const char *name; void (*fn)(); };
inline std::vector<Case> &registry() { static std::vector<Case> r; return r; }
inline int &failuresInCurrent() { static int n = 0; return n; }
struct Registrar { Registrar(const char *n, void (*f)()) { registry().push_back({n, f}); } };
inline void fail(const char *file, int line, const std::string &what) {
    ++failuresInCurrent();
    std::cout << "FAIL " << file << ":" << line << ": " << what << "\n";
}
template <class A, class B>
void checkEq(const A &a, const B &b, const char *as, const char *bs, const char *file, int line) {
    if (!(a == b)) {
        std::ostringstream o;
        o << as << " == " << bs << " (got " << a << " vs " << b << ")";
        fail(file, line, o.str());
    }
}
}  // namespace jdtest

#define TEST(name)                                                        \
    static void jdtest_##name();                                          \
    static ::jdtest::Registrar jdtest_reg_##name(#name, &jdtest_##name);  \
    static void jdtest_##name()
#define CHECK(c) do { if (!(c)) ::jdtest::fail(__FILE__, __LINE__, #c); } while (0)
#define CHECK_EQ(a, b) ::jdtest::checkEq((a), (b), #a, #b, __FILE__, __LINE__)
