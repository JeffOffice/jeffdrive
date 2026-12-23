#include "folderpolicy.h"

#include <vector>
#include "fingerprint.h"
#include "journal.h"

namespace jd {

namespace {
const char kHead[] = "JDPOLICY 1\n";
constexpr size_t kMaxFileBytes = 16u << 20;  // 10,000 rules of 4,096 bytes each is far less than this

bool validFolder(const std::string &f) {
    return !f.empty() && f.front() != '/' && f.back() != '/' && validPath(f);
}
const char *ruleWord(FolderRule r) { return r == FolderRule::Keep ? "keep" : "off"; }
}  // namespace

FolderPolicy FolderPolicy::chooseFolders(const std::vector<std::string> &keptFolders) {
    FolderPolicy p;
    p.defaultRule = FolderRule::Off;
    for (const std::string &f : keptFolders) p.byFolder[f] = FolderRule::Keep;
    return p;
}

FolderRule FolderPolicy::ruleFor(const std::string &path, bool isFolder) const {
    if (!byFolder.empty()) {
        if (isFolder) {
            auto it = byFolder.find(path);
            if (it != byFolder.end()) return it->second;
        }
        for (size_t at = path.rfind('/'); at != std::string::npos && at > 0; at = path.rfind('/', at - 1)) {
            auto it = byFolder.find(path.substr(0, at));
            if (it != byFolder.end()) return it->second;
        }
    }
    return defaultRule;
}

bool FolderPolicy::hasRuleAtOrAbove(const std::string &folder) const {
    if (byFolder.empty()) return false;
    if (byFolder.count(folder)) return true;
    for (size_t at = folder.rfind('/'); at != std::string::npos && at > 0; at = folder.rfind('/', at - 1))
        if (byFolder.count(folder.substr(0, at))) return true;
    return false;
}

bool FolderPolicy::renameBlocked(const std::string &from, const std::string &to) const {
    if (byFolder.empty()) return false;
    if (byFolder.count(to)) return true;
    for (size_t at = to.rfind('/'); at != std::string::npos && at > 0; at = to.rfind('/', at - 1)) {
        const std::string above = to.substr(0, at);
        if (!byFolder.count(above)) continue;
        const bool sharedWithFrom = from == above || (from.size() > above.size() && from.compare(0, above.size(), above) == 0 && from[above.size()] == '/');
        if (!sharedWithFrom) return true;
    }
    return false;
}

FolderPolicy FolderPolicy::withRuleMoved(const std::string &from, const std::string &to, bool keepOld) const {
    FolderPolicy p = *this;
    if (from == to || renameBlocked(from, to)) return p;
    // The rule at `from` and every rule below it, in the order of the map (a path and what is below it are next to each other).
    std::vector<std::pair<std::string, FolderRule>> moving;
    for (auto it = byFolder.lower_bound(from); it != byFolder.end() && it->first.compare(0, from.size(), from) == 0; ++it) {
        const std::string &k = it->first;
        if (k == from || k[from.size()] == '/') moving.push_back(*it);  // (not "Docs2" or "Docs-old": same prefix, other folders)
    }
    for (const auto &m : moving) {
        if (!keepOld) p.byFolder.erase(m.first);
        p.byFolder.emplace(to + m.first.substr(from.size()), m.second);  // a rule already below `to` stays
    }
    return p;
}

FolderPolicy FolderPolicy::withRenameFollowed(const std::string &from, const std::string &to, bool keepOld) const {
    FolderPolicy p = withRuleMoved(from, to, keepOld);
    // R7-5 for another computer's rename: a folder kept only by an enclosing rule, arriving where nothing keeps it, is kept at its new name.
    // The mirror: a folder off only by an enclosing rule, arriving where this computer keeps things, is off at its new name.
    if (from != to && !renameBlocked(from, to) && !byFolder.count(from)) {
        const FolderRule was = ruleFor(from, true), now = ruleFor(to, true);
        if (was != now) p.byFolder[to] = was;
    }
    return p;
}

bool FolderPolicy::valid() const {
    if (byFolder.size() > kPolicyMaxRules) return false;
    for (const auto &kv : byFolder)
        if (!validFolder(kv.first)) return false;
    return true;
}

Bytes FolderPolicy::encode() const {
    if (!valid()) return Bytes();
    std::string t = kHead;
    t += defaultRule == FolderRule::Keep ? "default keep\n" : "default off\n";
    for (const auto &kv : byFolder) t += std::string(ruleWord(kv.second)) + " " + kv.first + "\n";
    const Fingerprint f = fingerprint(reinterpret_cast<const uint8_t *>(t.data()), t.size());
    t += "sha256 " + toHex(f) + "\n";
    return Bytes(t.begin(), t.end());
}

bool FolderPolicy::decode(const Bytes &raw, FolderPolicy &out) {
    if (raw.size() > kMaxFileBytes || raw.empty() || raw.back() != '\n') return false;
    const std::string text(raw.begin(), raw.end());
    const size_t headLen = sizeof(kHead) - 1;
    if (text.compare(0, headLen, kHead) != 0) return false;
    FolderPolicy p;
    bool haveDefault = false;
    std::string previous;
    bool havePrevious = false;
    size_t at = headLen;
    while (at < text.size()) {
        const size_t nl = text.find('\n', at);
        if (nl == std::string::npos) return false;
        const std::string line = text.substr(at, nl - at);
        const size_t lineStart = at;
        at = nl + 1;
        if (line.compare(0, 7, "sha256 ") == 0) {
            if (at != text.size() || !haveDefault) return false;
            const Fingerprint f = fingerprint(reinterpret_cast<const uint8_t *>(text.data()), lineStart);
            if (line.substr(7) != toHex(f)) return false;
            out = std::move(p);
            return true;
        }
        if (!haveDefault) {
            if (line == "default keep") p.defaultRule = FolderRule::Keep;
            else if (line == "default off") p.defaultRule = FolderRule::Off;
            else return false;
            haveDefault = true;
            continue;
        }
        FolderRule r;
        if (line.compare(0, 5, "keep ") == 0) r = FolderRule::Keep;
        else if (line.compare(0, 4, "off ") == 0) r = FolderRule::Off;
        else return false;
        const std::string folder = line.substr(r == FolderRule::Keep ? 5 : 4);
        if (!validFolder(folder) || (havePrevious && !(previous < folder)) || p.byFolder.size() >= kPolicyMaxRules) return false;
        p.byFolder[folder] = r;
        previous = folder;
        havePrevious = true;
    }
    return false;  // no sha256 line
}

}  // namespace jd
