#pragma once
// Every test class registers itself here; main.cpp runs them all in one program.

#include <QObject>
#include <functional>
#include <vector>

namespace jdtest {
using Maker = std::function<QObject *()>;
std::vector<Maker> &registry();
struct Registrar {
    explicit Registrar(Maker m) { registry().push_back(std::move(m)); }
};
} // namespace jdtest

#define JD_TEST(Class) static jdtest::Registrar registrar_##Class([] { return static_cast<QObject *>(new Class); })
