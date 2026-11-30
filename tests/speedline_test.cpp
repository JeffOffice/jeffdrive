// The raw line of the speed tool: per-object making and checking, without a network.
#include "check.h"
#include "memstore.h"
#include "speedline.h"

using namespace jd;
using namespace jdspeed;

TEST(speedline_objects_are_deterministic_and_differ_by_index) {
    CHECK(rawObject(3, 1000) == rawObject(3, 1000));
    CHECK(rawObject(3, 1000) != rawObject(4, 1000));
    CHECK_EQ(rawObject(0, 13).size(), size_t(13));
}

TEST(speedline_put_makes_whole_objects_and_a_short_last_one) {
    jdtest::MemStore store;
    RawSet set;
    set.totalBytes = 10u * 1024 * 1024 + 5;
    set.objectBytes = 4u * 1024 * 1024;
    std::string err;
    CHECK(rawPutSet(store, set, 3, 0, err) >= 0);
    CHECK(err.empty());
    CHECK_EQ(set.count(), size_t(3));
    uint64_t total = 0;
    for (const auto &kv : store.objects) total += kv.second.size();
    CHECK_EQ(total, set.totalBytes);
    CHECK_EQ(store.objects.size(), size_t(3));
    CHECK_EQ(store.objects[rawKey(2)].size(), size_t(2u * 1024 * 1024 + 5));
}

TEST(speedline_get_verifies_each_object_and_catches_a_change) {
    jdtest::MemStore store;
    RawSet set;
    set.totalBytes = 8u * 1024 * 1024;
    set.objectBytes = 2u * 1024 * 1024;
    std::string err;
    CHECK(rawPutSet(store, set, 4, 0, err) >= 0);
    CHECK(rawGetSet(store, set, 4, 0, err) >= 0);
    CHECK(err.empty());
    store.objects[rawKey(1)][100] ^= 1;
    CHECK(rawGetSet(store, set, 4, 0, err) < 0);
    CHECK(!err.empty());
    err.clear();
    store.objects[rawKey(1)].pop_back();
    CHECK(rawGetSet(store, set, 4, 0, err) < 0);
}

TEST(speedline_remove_leaves_nothing) {
    jdtest::MemStore store;
    RawSet set;
    set.totalBytes = 5u * 1024 * 1024;
    set.objectBytes = 1u * 1024 * 1024;
    std::string err;
    CHECK(rawPutSet(store, set, 2, 0, err) >= 0);
    rawRemoveSet(store, set);
    CHECK(store.objects.empty());
}

// The default (0 workers) on a few cores: the engine's publish has fewer connections than the 4 the raw line used to run.
TEST(speedline_raw_put_uses_the_connections_a_publish_will_use) {
    CHECK_EQ(engineWorkers(0, 80), 4);
    CHECK_EQ(publishConnections(0, 80), 4);
    CHECK_EQ(publishConnections(0, 8), 3);   // four workers, one thread cuts: three packs on their way
    CHECK_EQ(publishConnections(0, 4), 1);   // two workers, one cuts
    CHECK_EQ(publishConnections(0, 2), 1);   // one worker: the caller sends each pack itself, still one connection
    CHECK_EQ(publishConnections(0, 1), 1);
    CHECK_EQ(publishConnections(0, 0), 1);   // cores unknown count as one
    CHECK_EQ(publishConnections(4, 8), 3);   // asked for four on eight cores: the same cutting rule
    CHECK_EQ(publishConnections(6, 64), 6);
    CHECK_EQ(publishConnections(99, 64), 16);  // the pool keeps at most 16
    CHECK_EQ(engineWorkers(0, 8), 4);
    CHECK_EQ(engineWorkers(0, 4), 2);
}
