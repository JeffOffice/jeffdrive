#include "nameclash.h"
#include <algorithm>

namespace jd {

std::string clashingEntry(const std::vector<std::string> &entries, const std::string &wanted,
                          const std::function<bool(const std::string &)> &sameAsWanted) {
    if (std::find(entries.begin(), entries.end(), wanted) != entries.end()) return {};
    for (const std::string &e : entries)
        if (sameAsWanted(e)) return e;
    return {};
}

}  // namespace jd
