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

const NameClashFinder::Listing &NameClashFinder::listing(const std::string &folder) {
    auto it = listings_.find(folder);
    if (it != listings_.end()) return it->second;
    Listing l;
    l.ok = lister_(folder, l.names);
    if (l.ok) l.set.insert(l.names.begin(), l.names.end());
    return listings_.emplace(folder, std::move(l)).first->second;
}

void NameClashFinder::note(const std::string &rel) {
    try {
        std::string folder;
        for (size_t at = 0; at < rel.size();) {
            size_t e = rel.find('/', at);
            if (e == std::string::npos) e = rel.size();
            const std::string part = rel.substr(at, e - at);
            const std::string prefix = rel.substr(0, e);
            if (seen_.count(prefix)) return;   // (already said, with everything under it)
            const Listing &l = listing(folder);
            if (!l.ok) return;
            if (!l.set.count(part)) {
                if (!exists_(prefix)) return;   // nothing stands there: no clash
                seen_.insert(prefix);
                ++total_;
                if (detail_.size() < detailMax_) {
                    const std::string held = clashingEntry(l.names, part, [&](const std::string &n) { return same_(folder, n, prefix); });
                    if (!held.empty()) detail_[prefix] = held;
                }
                return;
            }
            folder = prefix;
            at = e + 1;
        }
    } catch (...) {
    }
}

}  // namespace jd
