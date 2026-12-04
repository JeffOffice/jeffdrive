// engine/nameclash.h: which entry of a folder stands where a differently spelled name is wanted. Pure: the disk's answer is handed in.
#include "check.h"
#include "nameclash.h"

using namespace jd;

TEST(nameclash_the_entry_the_disk_says_is_the_same_place_is_the_clash) {
    const std::vector<std::string> in = {"a.txt", "Q.dat", "z"};
    CHECK(clashingEntry(in, "q.dat", [](const std::string &e) { return e == "Q.dat"; }) == "Q.dat");
}

TEST(nameclash_a_folder_that_holds_the_wanted_name_itself_has_no_clash) {
    const std::vector<std::string> in = {"Q.dat", "q.dat"};
    CHECK(clashingEntry(in, "q.dat", [](const std::string &) { return true; }).empty());
}

TEST(nameclash_no_entry_in_the_place_means_no_clash) {
    const std::vector<std::string> in = {"a.txt", "b.txt"};
    CHECK(clashingEntry(in, "q.dat", [](const std::string &) { return false; }).empty());
    CHECK(clashingEntry({}, "q.dat", [](const std::string &) { return true; }).empty());
}
