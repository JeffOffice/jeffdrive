// A tiny test harness: no framework to download or keep current.
// TEST(name) { CHECK(cond); CHECK_EQ(a, b); } registers a test; main() runs
// them all, prints one line per failed check and a final summary line.
#pragma once
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace jdtest {
// This process's own scratch folder, under the build's testtmp (JD_TEST_BASE): its name holds the process id and a random
// number, so test programs running at the same time (even from one build folder) never share a folder. main.cpp makes it on first use and removes it at the end.
const std::filesystem::path &tmpRoot();
inline void removeTmpRoot() { std::error_code ec; std::filesystem::remove_all(tmpRoot(), ec); }
struct Case { const char *name; void (*fn)(); bool slow; };
inline std::vector<Case> &registry() { static std::vector<Case> r; return r; }
inline int &failuresInCurrent() { static int n = 0; return n; }
struct Registrar { Registrar(const char *n, void (*f)(), bool slow = false) { registry().push_back({n, f, slow}); } };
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
// Whether this system lets a file with this name be made. Windows never holds a name with any of ? : * < > | " in it,
// so a test about a name the drive refuses can build that scene with real files only where this says yes; elsewhere it
// says why it did not run (a test line "SKIP ...") and returns.
inline bool canMakeName(const std::filesystem::path &dir, const std::string &name) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path p = dir / name;
    {
        std::ofstream o(p, std::ios::binary);
        o << "x";
    }
    const bool made = std::filesystem::exists(p, ec);
    std::filesystem::remove(p, ec);
    return made;
}
inline void skip(const char *test, const char *why) { std::cout << "SKIP " << test << ": " << why << "\n"; }
}  // namespace jdtest
#define JD_TEST_TMP (::jdtest::tmpRoot())

#define TEST(name)                                                        \
    static void jdtest_##name();                                          \
    static ::jdtest::Registrar jdtest_reg_##name(#name, &jdtest_##name);  \
    static void jdtest_##name()
// A test that takes more than about 2 seconds (or a speed line): it runs only
// under `drivetests --slow`.
#define SLOW_TEST(name)                                                        \
    static void jdtest_##name();                                               \
    static ::jdtest::Registrar jdtest_reg_##name(#name, &jdtest_##name, true); \
    static void jdtest_##name()
#define CHECK(c) do { if (!(c)) ::jdtest::fail(__FILE__, __LINE__, #c); } while (0)
#define CHECK_EQ(a, b) ::jdtest::checkEq((a), (b), #a, #b, __FILE__, __LINE__)
