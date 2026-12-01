// The Leave Out list: names this computer does not sync. It belongs to one computer (it is never written to the bucket) and it
// only ever makes this computer stop looking: leaving a name out never deletes, moves, or changes anything, here or in the drive.
//
// A pattern matches ONE name (a file's or a folder's own name, never a path). `*` matches any run of characters (also none), `?`
// matches one character, and everything else is itself. (Names are compared as the bytes the file system gives: a name written
// with composed letters and the same name written with a letter and a separate mark do not match each other.) Letters are compared without regard to case: ASCII, and the simple case
// folding this file carries for Latin, Greek, and Cyrillic letters (the engine has no Unicode library, so a letter of another
// script matches only the same letter). A folder whose name matches leaves out everything beneath it. There is no negation, no
// path pattern, and no regular expression, and the match never backtracks past the last `*`, so its time is bounded by the sizes
// of the pattern and the name.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace jd {

constexpr size_t kLeaveOutMaxPatterns = 200;
constexpr size_t kLeaveOutMaxBytes = 100;

enum class LeaveOutFault {
    None,
    Empty,         // no characters
    TooLong,       // over kLeaveOutMaxBytes bytes
    HasSlash,      // a name has no slash: a pattern matches one name, not a path
    HasBackslash,
    HasControl,    // a control character (a tab, a line break, and so on)
    NotText,       // not valid UTF-8
    OnlyWildcards  // nothing but `*` and `?`: it would leave out every name
};
// Plain English for the log; the app words these itself.
const char *leaveOutFaultText(LeaveOutFault fault);

// A pattern a list did not take: it failed check(), or it came after the kLeaveOutMaxPatterns that were taken (overLimit; the
// fault is then None).
struct LeaveOutRefusal {
    std::string pattern;
    LeaveOutFault fault = LeaveOutFault::None;
    bool overLimit = false;
};

class LeaveOutList {
public:
    LeaveOutList() = default;
    // Takes the patterns that pass check(), up to kLeaveOutMaxPatterns of them. A name that no pattern takes would sync, so the
    // ones not taken are kept in refused() for the caller to report or to refuse the whole list.
    explicit LeaveOutList(const std::vector<std::string> &patterns);
    const std::vector<LeaveOutRefusal> &refused() const { return refused_; }

    // The list a computer starts with.
    static const std::vector<std::string> &defaults();
    // Whether one pattern may be on the list.
    static LeaveOutFault check(const std::string &pattern);
    // Whether `pattern` is already among `patterns` (letter case does not count).
    static bool contains(const std::vector<std::string> &patterns, const std::string &pattern);

    // True if the pattern matches this one name.
    static bool matchOne(const std::string &pattern, const std::string &name);
    // True if a pattern of the list matches this name.
    bool matches(const std::string &name) const;
    // True if the name of the path itself, or of any folder above it, matches ("a/node_modules/b.js": yes). Parts are
    // separated by `/`.
    bool matchesPath(const std::string &path) const;

    bool empty() const { return patterns_.empty(); }
    const std::vector<std::string> &patterns() const { return patterns_; }
    // How many times a pattern has been folded for matching, by any list (a test counts it: a list folds each pattern once).
    static uint64_t patternFolds();
    // A number that differs between lists (so a holder can tell that the list changed); 0 for none made yet.
    uint64_t stamp() const { return stamp_; }

private:
    std::vector<std::string> patterns_;
    std::vector<std::vector<char32_t>> foldedPatterns_;  // patterns_, folded once, in the same order
    std::vector<LeaveOutRefusal> refused_;
    uint64_t stamp_ = 0;
};

}  // namespace jd
