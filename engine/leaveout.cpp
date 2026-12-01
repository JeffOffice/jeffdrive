#include "leaveout.h"

#include <atomic>

namespace jd {

namespace {

using Text = std::vector<char32_t>;
constexpr char32_t kStar = U'*', kQuestion = U'?';
constexpr char32_t kBadByte = 0x110000;  // a byte that is not part of valid UTF-8 stands for itself, above every real character

// Reads one character of s[0, len); false (and one byte used) if the bytes there are not valid UTF-8.
bool readOne(const char *s, size_t len, size_t &at, char32_t &out) {
    const unsigned char c = static_cast<unsigned char>(s[at]);
    size_t n = 0;
    char32_t v = 0, least = 0;
    if (c < 0x80) { out = c; ++at; return true; }
    if (c >= 0xC2 && c <= 0xDF) { n = 1; v = c & 0x1F; least = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { n = 2; v = c & 0x0F; least = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { n = 3; v = c & 0x07; least = 0x10000; }
    else { out = kBadByte + c; ++at; return false; }
    if (at + n >= len) { out = kBadByte + c; ++at; return false; }
    for (size_t i = 1; i <= n; ++i) {
        const unsigned char d = static_cast<unsigned char>(s[at + i]);
        if ((d & 0xC0) != 0x80) { out = kBadByte + c; ++at; return false; }
        v = (v << 6) | (d & 0x3F);
    }
    if (v < least || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) { out = kBadByte + c; ++at; return false; }
    out = v;
    at += n + 1;
    return true;
}

// The simple case folding of one character, for the letters of ASCII, Latin (with marks), Greek, and Cyrillic.
char32_t fold(char32_t c) {
    if (c < 0x80) return c >= U'A' && c <= U'Z' ? c + 32 : c;
    if (c == 0xB5) return 0x3BC;  // the micro sign folds to the Greek small mu
    if (c < 0xC0) return c;
    if (c <= 0xDE) return c == 0xD7 ? c : c + 32;
    if (c < 0x100) return c;
    if (c <= 0x17F) {
        if (c <= 0x137) return c != 0x130 && c != 0x131 && (c & 1) == 0 ? c + 1 : c;
        if (c == 0x138) return c;
        if (c <= 0x148) return (c & 1) == 1 ? c + 1 : c;
        if (c == 0x149) return c;
        if (c <= 0x177) return (c & 1) == 0 ? c + 1 : c;
        if (c == 0x178) return 0xFF;
        if (c <= 0x17E) return (c & 1) == 1 ? c + 1 : c;
        return U's';  // the long s
    }
    if (c == 0x386) return 0x3AC;
    if (c >= 0x388 && c <= 0x38A) return c + 37;
    if (c == 0x38C) return 0x3CC;
    if (c == 0x38E || c == 0x38F) return c + 63;
    if ((c >= 0x391 && c <= 0x3A1) || (c >= 0x3A3 && c <= 0x3AB)) return c + 32;
    if (c == 0x3C2) return 0x3C3;  // the final sigma
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    if (c >= 0x410 && c <= 0x42F) return c + 32;
    return c;
}

// The folded characters of s[0, len), put in `out` (which keeps its room, so a loop over many names allocates once).
void foldInto(const char *s, size_t len, Text &out) {
    out.clear();
    for (size_t at = 0; at < len;) {
        char32_t c = 0;
        readOne(s, len, at, c);
        out.push_back(fold(c));
    }
}

Text folded(const std::string &s) {
    Text t;
    t.reserve(s.size());
    foldInto(s.data(), s.size(), t);
    return t;
}

// `*` any run (also none), `?` one character. On a mismatch it goes back to the last `*` only, and that star takes one more
// character each time, so the work is at most the pattern's length times the name's.
bool globMatch(const Text &p, const Text &n) {
    size_t pi = 0, ni = 0, star = SIZE_MAX, mark = 0;
    while (ni < n.size()) {
        if (pi < p.size() && p[pi] == kStar) {
            star = pi++;
            mark = ni;
        } else if (pi < p.size() && (p[pi] == kQuestion || p[pi] == n[ni])) {
            ++pi;
            ++ni;
        } else if (star != SIZE_MAX) {
            pi = star + 1;
            ni = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == kStar) ++pi;
    return pi == p.size();
}

std::atomic<uint64_t> g_patternFolds{0};

}  // namespace

uint64_t LeaveOutList::patternFolds() { return g_patternFolds.load(); }

const char *leaveOutFaultText(LeaveOutFault fault) {
    switch (fault) {
    case LeaveOutFault::None: return "";
    case LeaveOutFault::Empty: return "a name to leave out cannot be empty";
    case LeaveOutFault::TooLong: return "a name to leave out can be at most 100 bytes long";
    case LeaveOutFault::HasSlash: return "a name to leave out is one name, so it cannot hold a slash";
    case LeaveOutFault::HasBackslash: return "a name to leave out is one name, so it cannot hold a backslash";
    case LeaveOutFault::HasControl: return "a name to leave out cannot hold a control character";
    case LeaveOutFault::NotText: return "a name to leave out must be valid text";
    case LeaveOutFault::OnlyWildcards: return "a name to leave out needs at least one character that is not * or ?";
    }
    return "";
}

const std::vector<std::string> &LeaveOutList::defaults() {
    static const std::vector<std::string> d = {"*.tmp", "~$*", ".~lock.*#", "Thumbs.db", "desktop.ini", ".DS_Store", "node_modules"};
    return d;
}

LeaveOutFault LeaveOutList::check(const std::string &pattern) {
    if (pattern.empty()) return LeaveOutFault::Empty;
    if (pattern.size() > kLeaveOutMaxBytes) return LeaveOutFault::TooLong;
    for (char ch : pattern) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '/') return LeaveOutFault::HasSlash;
    }
    for (char ch : pattern)
        if (ch == '\\') return LeaveOutFault::HasBackslash;
    for (char ch : pattern) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F) return LeaveOutFault::HasControl;
    }
    bool literal = false;
    for (size_t at = 0; at < pattern.size();) {
        char32_t c = 0;
        if (!readOne(pattern.data(), pattern.size(), at, c)) return LeaveOutFault::NotText;
        if (c >= 0x80 && c <= 0x9F) return LeaveOutFault::HasControl;
        if (c != kStar && c != kQuestion) literal = true;
    }
    return literal ? LeaveOutFault::None : LeaveOutFault::OnlyWildcards;
}

bool LeaveOutList::contains(const std::vector<std::string> &patterns, const std::string &pattern) {
    const Text want = folded(pattern);
    for (const std::string &p : patterns)
        if (folded(p) == want) return true;
    return false;
}

bool LeaveOutList::matchOne(const std::string &pattern, const std::string &name) { return globMatch(folded(pattern), folded(name)); }

LeaveOutList::LeaveOutList(const std::vector<std::string> &patterns) {
    static std::atomic<uint64_t> counter{0};
    stamp_ = ++counter;
    for (const std::string &p : patterns) {
        if (patterns_.size() >= kLeaveOutMaxPatterns) {
            refused_.push_back({p, LeaveOutFault::None, true});
            continue;
        }
        const LeaveOutFault fault = check(p);
        if (fault != LeaveOutFault::None) {
            refused_.push_back({p, fault, false});
            continue;
        }
        patterns_.push_back(p);
        ++g_patternFolds;
        foldedPatterns_.push_back(folded(p));
    }
}

bool LeaveOutList::matches(const std::string &name) const {
    if (patterns_.empty()) return false;
    Text n;
    foldInto(name.data(), name.size(), n);
    for (const Text &p : foldedPatterns_)
        if (globMatch(p, n)) return true;
    return false;
}

bool LeaveOutList::matchesPath(const std::string &path) const {
    if (patterns_.empty()) return false;
    Text n;  // one buffer for every part of the path
    size_t from = 0;
    while (from <= path.size()) {
        size_t slash = path.find('/', from);
        if (slash == std::string::npos) slash = path.size();
        if (slash > from) {
            foldInto(path.data() + from, slash - from, n);
            for (const Text &p : foldedPatterns_)
                if (globMatch(p, n)) return true;
        }
        from = slash + 1;
    }
    return false;
}

}  // namespace jd
