// What asking "anything new?" costs in requests: measured on a drive of three
// computers and 2,000 files, and the month's ledger behind the idle-cost bar.
#include <cstdio>
#include "check.h"
#include "idle_rig.h"

using namespace jd;
using namespace jdtest;

namespace {
// 2,000 files across three computers, all synced everywhere.
void build(IdleRig &r) {
    r.fill(0, 1000, 1);
    r.fill(1, 600, 2);
    r.fill(2, 400, 3);
    for (int round = 0; round < 2; ++round)
        for (auto &c : r.pcs) CHECK(c.dev->sync().ok());
}
}  // namespace

TEST(idle_measure_what_a_quiet_pull_and_sync_cost) {
    IdleRig r("idle_measure", 3);
    build(r);
    CountingStore &a = *r.pcs[0].store;
    auto before = a.counts();
    CHECK(r.pcs[0].dev->pull().ok());
    std::printf("  idle pull:   %s\n", (a.counts() - before).text().c_str());
    before = a.counts();
    CHECK(r.pcs[0].dev->sync().ok());
    std::printf("  idle sync:   %s\n", (a.counts() - before).text().c_str());
    idleWrite(r.pcs[1].root / "d0" / "new.txt", idleBytes(99, 500));
    CHECK(r.pcs[1].dev->publish().ok());
    before = a.counts();
    auto p = r.pcs[0].dev->pull();
    CHECK(p.ok());
    CHECK_EQ(p.value.fetched, uint64_t(1));
    std::printf("  pull after one small change: %s\n", (a.counts() - before).text().c_str());
}
