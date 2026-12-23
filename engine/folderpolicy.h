// The folder policy of one computer (online-only files, design 4.1): which folders keep their files on this computer's disk and
// which do not. It is the one file `state/policy` of the state folder, and nothing of it is written to the bucket.
//
//   JDPOLICY 1
//   default keep            (or: default off)
//   keep <folder>           (a rule line: `keep` or `off`, one space, a folder path; sorted by path, each path once)
//   off <folder>
//   sha256 <64 hex digits>  (the SHA-256 of every byte before this line; the last line, and the file ends with its newline)
//
// The rule of a path is that of the longest folder rule that is the path's own folder or a folder above it (cut at a "/"); with
// none, the default. A folder path is a drive path (journal.h validPath) with no "/" at either end.
#pragma once
#include <cstddef>
#include <map>
#include <string>
#include <vector>
#include "store.h"

namespace jd {

enum class FolderRule { Keep, Off };

// A policy has at most this many rule lines; a file with more is not a policy (a person's folders are tens, not thousands).
constexpr size_t kPolicyMaxRules = 10000;

class FolderPolicy {
public:
    FolderRule defaultRule = FolderRule::Keep;
    std::map<std::string, FolderRule> byFolder;

    // Every folder is kept, no rule lines: what a computer that keeps everything writes.
    static FolderPolicy keepEverything() { return FolderPolicy(); }
    // Default off, with the given folders kept: what "Choose folders" writes.
    static FolderPolicy chooseFolders(const std::vector<std::string> &keptFolders);

    // The rule of a file (`isFolder` false) or a folder: a file is covered by the folders above it, a folder also by a rule of its own.
    FolderRule ruleFor(const std::string &path, bool isFolder = false) const;
    // True if every rule line names a valid folder path and there are at most kPolicyMaxRules of them.
    bool valid() const;

    // The bytes of the file; empty if the policy is not valid().
    Bytes encode() const;
    // False (and `out` untouched) unless `raw` is exactly a file encode() could have made: the head, one default line, rule lines in
    // strictly increasing order, a last sha256 line that is right, and nothing after it.
    static bool decode(const Bytes &raw, FolderPolicy &out);

    // True if a rule line sits at `folder` itself or at a folder above it (the rule a folder's own place would give it).
    bool hasRuleAtOrAbove(const std::string &folder) const;
    // True if a rename from `from` to `to` arrives where a rule of its own governs: a rule at `to` itself, or at a folder above `to` that is
    // neither `from` nor above it (a rule both places share does not count: the folder stayed in it).
    bool renameBlocked(const std::string &from, const std::string &to) const;
    // A folder renamed from `from` to `to` (design 7, "Effect"; the lead's amendment of Dec 22): the rule at `from` and every rule below it are
    // added under `to` (`from/x` becomes `to/x`) and, unless `keepOld`, dropped from where they were. A rule that governs `to` by itself (renameBlocked) makes it
    // the same policy, and so does having no rule at or below `from`; a rule that already sits under `to` stays as it is.
    FolderPolicy withRuleMoved(const std::string &from, const std::string &to, bool keepOld = false) const;
    // withRuleMoved, and for another computer's rename (C4): a folder kept only by a rule above `from` (none at `from`) that arrives at a place
    // nothing keeps gets a keep rule at `to`, and (the mirror) one off only by a rule above it that arrives
    // where this computer keeps things gets an off rule there: a rename elsewhere does not change what this computer holds. Nothing
    // changes if renameBlocked.
    FolderPolicy withRenameFollowed(const std::string &from, const std::string &to, bool keepOld = false) const;

    bool operator==(const FolderPolicy &o) const { return defaultRule == o.defaultRule && byFolder == o.byFolder; }
    bool operator!=(const FolderPolicy &o) const { return !(*this == o); }
};

}  // namespace jd
