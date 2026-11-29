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
