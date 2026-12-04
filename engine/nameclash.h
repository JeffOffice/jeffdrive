// A name clash: the drive wants a file at one spelling of a name, and this computer's disk already holds an entry at that place
// whose own name is spelled differently (Q.dat and q.dat on a disk that ignores letter case). The engine never decides this from a
// table of letters: it asks the disk.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace jd {

// Which entry of a folder stands in the place of `wanted`: "" when the folder holds `wanted` itself (nothing clashes), else the first
// entry for which the disk says it is the same place as `wanted` (`sameAsWanted`), else "".
std::string clashingEntry(const std::vector<std::string> &entries, const std::string &wanted,
                          const std::function<bool(const std::string &)> &sameAsWanted);

}  // namespace jd
