// The random simulation: 2 to 5 pretend computers share one in-memory
// bucket and are driven through random steps (the user adds, changes,
// renames, moves, and deletes files; computers go offline, come back, lose
// the connection in the middle of a request, or lose power at a chosen point
// and start again on the same folders). From time to time everything is
// brought back and settled, and a list of promises is checked (see sim.cpp).
// One run is one seed; everything random comes from it, so a failure can be
// played again with the same seed.
//
// This is the first line of the version 1 bar: every run ends with all
// computers holding the same files, and every version that ever finished
// saving is in the folder or in history.
#pragma once
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>

namespace jdsim {

struct Options {
    uint64_t seed = 1;
    uint64_t steps = 1000;
    int devices = 3;            // 2 to 5
    uint64_t checkEvery = 1000;  // settle and check this often, and at the end
    std::filesystem::path dir;   // the computers' folders go under here
    bool trace = false;          // print every step as it happens
    // Real fsync calls cost time and the simulation never loses unflushed
    // writes (it models a power cut by destroying the Device), so they are
    // off unless this is set.
    bool durable = false;
    // Folder-by-file swaps: with this on, a name is sometimes a file, sometimes
    // a folder, and the user replaces one by the other. Two computers that do
    // this at once leave a file and files under it in the drive (an open rule
    // question, see the report of slice 1g), so it is off until the rule is
    // decided. Off: file names and folder names
    // are disjoint, so the rest of the engine can be tested without that clash.
    bool kindSwaps = false;
    // Names of checks to leave out (for a seed that waits for a rule decision):
    // settle, same, state, history, pieces, temp, quiet, join, pull-keeps.
    std::set<std::string> skip;
};

struct RunResult {
    bool ok = true;
    std::string report;   // on failure: the seed, step, check, path, and the last steps
    std::string summary;  // one line of what the run did
    uint64_t steps = 0;
};

RunResult run(const Options &options);

}  // namespace jdsim
