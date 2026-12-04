// The random simulation (tests/sim), a few hundred steps in the quick set and
// a few thousand in the slow one. tools/sim.sh runs the long version.
#include <cstdio>
#include <filesystem>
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
SLOW_TEST(sim_slow_four_devices_4000_random_steps_end_the_same) { simulate(11, 4000, 4, 1000); }
