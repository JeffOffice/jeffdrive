// A name clash: the drive wants a file at one spelling of a name, and this computer's disk already holds an entry at that place
// whose own name is spelled differently (Q.dat and q.dat on a disk that ignores letter case). The engine never decides this from a
// table of letters: it asks the disk.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace jd {

// Which entry of a folder stands in the place of `wanted`: "" when the folder holds `wanted` itself (nothing clashes), else the first
// entry for which the disk says it is the same place as `wanted` (`sameAsWanted`), else "".
std::string clashingEntry(const std::vector<std::string> &entries, const std::string &wanted,
                          const std::function<bool(const std::string &)> &sameAsWanted);

// Finds, for one pull, the drive paths this disk holds under another spelling. A folder is listed at most once; a path is checked from
// the top, and the first folder or file along it that is on the disk but not in its parent's listing under the wanted spelling is the
// clash (recorded once, at that place). Only the first `detailMax` clashes are asked which entry holds the place; the rest are counted.
class NameClashFinder {
public:
    // The names in a folder ("" is the drive's folder); false when it cannot be listed.
    using Lister = std::function<bool(const std::string &folder, std::vector<std::string> &names)>;
    using Exists = std::function<bool(const std::string &rel)>;
    // Is the entry `entry` of `folder` the same place on the disk as `rel`?
    using Same = std::function<bool(const std::string &folder, const std::string &entry, const std::string &rel)>;
    NameClashFinder(Lister lister, Exists exists, Same same, size_t detailMax) : lister_(std::move(lister)), exists_(std::move(exists)), same_(std::move(same)), detailMax_(detailMax) {}
    // Never throws: on any error nothing is recorded.
    void note(const std::string &rel);
    uint64_t total() const { return total_; }
    const std::map<std::string, std::string> &detail() const { return detail_; }  // path -> the name the disk holds there

private:
    struct Listing {
        bool ok = false;
        std::vector<std::string> names;
        std::set<std::string> set;
    };
    const Listing &listing(const std::string &folder);
    Lister lister_;
    Exists exists_;
    Same same_;
    size_t detailMax_;
    std::map<std::string, Listing> listings_;
    std::set<std::string> seen_;
    std::map<std::string, std::string> detail_;
    uint64_t total_ = 0;
};

}  // namespace jd
