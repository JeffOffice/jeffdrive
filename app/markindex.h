#pragma once
// Which paths of a drive are not in sync, and what a folder or file therefore looks like. Fed from the runner's MarkSnapshot; no
// Qt, so every system's marks (a Linux emblem now, a Windows or Mac badge later) ask the same index.
//
// Only paths that are NOT in sync are stored. For each of them every folder above it gets a count, so a folder's mark (the worst
// thing inside it) is one lookup, and a drive that is fully in sync stores nothing. Rebuilding costs one count per path and
// folder above it (counterUpdates() says how many); a query costs one lookup, and one Leave Out match for a name.

#include "leaveout.h"
#include "syncrunner.h"

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace jd {

// In the order of how bad: a folder shows the highest mark of anything in it.
enum class Mark : uint8_t {
    Unknown = 0,   // nothing is known yet (before the first scan, or a pass is running): never drawn as in sync
    InSync,
    Waiting,       // changing constantly; waits until still
    Syncing,
    Attention,     // a kept copy, or the file that took the name
    Problem,
    LeftOut        // matches this computer's Leave Out list: not synced, never marked, never colors a folder
};

class MarkIndex {
public:
    void setLeaveOut(const std::vector<std::string> &patterns);
    // Replaces everything from one snapshot.
    void update(const MarkSnapshot &snapshot);

    // True when "not in a list" means in sync: the first scan is done, no pass runs, and the lists are whole.
    bool settled() const { return settled_; }
    // The mark of a file or folder (path relative to the drive's folder, "/" between parts; "" is the folder itself).
    Mark markOf(const std::string &path) const;
    // The paths that have a mark of their own (files, and folders the runner itself lists), worst mark each.
    const std::unordered_map<std::string, Mark> &listed() const { return own_; }
    // Folders that have something not in sync inside them.
    size_t foldersWithTrouble() const { return folders_.size(); }

    // Work done, for tests: counts added to folders by all updates so far, and Leave Out matches made by update() and markOf().
    uint64_t counterUpdates() const { return counterUpdates_; }
    uint64_t leaveOutChecks() const { return leaveOutChecks_; }

private:
    using Counts = std::array<uint32_t, 6>;   // by Mark, Unknown..Problem
    bool leftOut(const std::string &path) const;
    void add(const std::string &path, Mark m);

    LeaveOutList leaveOut_;
    std::unordered_map<std::string, Mark> own_;
    std::unordered_map<std::string, Counts> folders_;
    bool settled_ = false, scanned_ = false, running_ = false;
    mutable uint64_t leaveOutChecks_ = 0;
    uint64_t counterUpdates_ = 0;
};

}  // namespace jd
