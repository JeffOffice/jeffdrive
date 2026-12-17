#include "emblembackend.h"

namespace jd {

// (Linux has its own, in gioemblems.cpp)
#ifndef __linux__
std::unique_ptr<EmblemBackend> makeSystemEmblemBackend(const std::vector<std::string> &) { return nullptr; }
#endif

}  // namespace jd
