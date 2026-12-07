// The random simulation (tests/sim), a few hundred steps in the quick set and
// a few thousand in the slow one. tools/sim.sh runs the long version.
#include <cstdio>
#include <cctype>
#include <filesystem>
#include <set>
#include <string>
#include "check.h"
#include "platform.h"
#include "sim/sim.h"

namespace {
void simulate(uint64_t seed, uint64_t steps, int devices, uint64_t checkEvery) {
    jdsim::Options o;
    o.seed = seed;
    o.steps = steps;
    o.devices = devices;
    o.checkEvery = checkEvery;
    o.dir = std::filesystem::path(JD_TEST_TMP) / ("sim" + std::to_string(seed));
    jdsim::RunResult r = jdsim::run(o);
    std::printf("  %s\n", r.summary.c_str());
    if (!r.ok) std::printf("%s\n", r.report.c_str());
    CHECK(r.ok);
    std::error_code ec;
    std::filesystem::remove_all(o.dir, ec);
}
}  // namespace

TEST(sim_three_devices_300_random_steps_end_the_same) { simulate(7, 300, 3, 150); }
// A system with no executable flag (Windows): seed 7 on Linux with the flag switched off.
TEST(sim_three_devices_300_random_steps_end_the_same_with_no_executable_flag) {
    jd::setNoExecutableFlag(true);
    simulate(7, 300, 3, 150);
    jd::setNoExecutableFlag(false);
}
// A disk that folds case (Windows) cannot hold Q.dat and q.dat as two files; the pool then holds no such pair. Seed 7 on Windows
// wrote q.dat over Q.dat, and the drive heard the other name.
TEST(sim_pool_has_no_names_that_differ_only_in_case_on_a_disk_that_folds_case) {
    for (auto mode : {jdsim::Options::FoldsCase::Yes, jdsim::Options::FoldsCase::No}) {
        jdsim::Options o;
        o.seed = 7;
        o.steps = 1;
        o.devices = 3;
        o.checkEvery = 1;
        o.foldsCase = mode;
        o.dir = std::filesystem::path(JD_TEST_TMP) / "simcase";
        jdsim::RunResult r = jdsim::run(o);
        CHECK(r.ok);
        std::set<std::string> lower;
        bool clash = false;
        for (std::string n : r.names) {
            for (char &c : n) c = char(std::tolower(static_cast<unsigned char>(c)));
            clash |= !lower.insert(n).second;
        }
        CHECK(clash == (mode == jdsim::Options::FoldsCase::No));
        std::error_code ec;
        std::filesystem::remove_all(o.dir, ec);
    }
}
// --print-hash: the hash of the final bucket and folders repeats for one seed and differs between seeds.
TEST(sim_state_hash_repeats_for_one_seed_and_differs_between_seeds) {
    auto hashOf = [](uint64_t seed, const char *tag) {
        jdsim::Options o;
        o.seed = seed;
        o.steps = 150;
        o.devices = 3;
        o.checkEvery = 150;
        o.printHash = true;
        o.dir = std::filesystem::path(JD_TEST_TMP) / (std::string("simhash") + tag);
        jdsim::RunResult r = jdsim::run(o);
        CHECK(r.ok);
        std::error_code ec;
        std::filesystem::remove_all(o.dir, ec);
        return r.stateHash;
    };
    const std::string a = hashOf(3, "a"), b = hashOf(3, "b"), c = hashOf(4, "c");
    CHECK(a.size() == 16);
    CHECK(a == b);
    CHECK(a != c);
}
SLOW_TEST(sim_slow_four_devices_4000_random_steps_end_the_same) { simulate(11, 4000, 4, 1000); }
