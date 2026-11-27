#include "check.h"
#include "fingerprint.h"

using namespace jd;

TEST(fingerprint_known_values) {
    const uint8_t abc[] = {'a', 'b', 'c'};
    CHECK_EQ(toHex(fingerprint(abc, 3)),
             std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(toHex(fingerprint(nullptr, 0)),
             std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
}
