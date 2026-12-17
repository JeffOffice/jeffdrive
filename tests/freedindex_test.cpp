// The index of the reserved folder (engine/freedindex.h): its lines, its checksums, a torn end, and that it only ever grows.
#include <filesystem>
#include <fstream>
#include <string>
#include "check.h"
#include "freedindex.h"
#include "platform.h"

using namespace jd;
namespace fs = std::filesystem;

namespace {
fs::path freshDir(const std::string &name) {
    fs::path p = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p);
    return p;
}
std::string slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
void spit(const fs::path &p, const std::string &t) {
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o << t;
}

DeviceId someId() {
    DeviceId id{};
    for (size_t i = 0; i < id.size(); ++i) id[i] = uint8_t(i + 1);
    return id;
}
std::string abKey() { std::string k; for (int i = 0; i < 32; ++i) k += "ab"; return k; }

SpareLine lineF() {
    SpareLine l;
    l.kind = 'F'; l.atMs = 1700000000000; l.path = "docs/a.txt"; l.version.device = someId(); l.version.sequence = 7; l.version.index = 0;
    l.spare = "s01020304-1.a.txt"; l.recipeKey = abKey();
    return l;
}
SpareLine lineH() {
    SpareLine l;
    l.kind = 'H'; l.atMs = 1700000001000; l.path = "docs/b.txt"; l.version.device = someId(); l.version.sequence = 8; l.version.index = 2;
    l.size = 4096; l.mtimeMs = 1699999999000;
    return l;
}
SpareLine lineM() {
    SpareLine l;
    l.kind = 'M'; l.atMs = 1700000002000; l.path = "docs/a.txt"; l.spare = "s01020304-1.a.txt"; l.size = 4096; l.mtimeMs = 1699999999000;
    l.changeNs = 1699999999123456789; l.inode = 5551212; l.recipeKey = abKey();
    return l;
}
SpareLine lineC() { SpareLine l; l.kind = 'C'; l.atMs = 1700000003000; l.path = "docs/b.txt"; return l; }
SpareLine lineD() { SpareLine l; l.kind = 'D'; l.atMs = 1700000004000; l.path = "docs/a.txt"; l.spare = "s01020304-1.a.txt"; return l; }
SpareLine lineR() { SpareLine l; l.kind = 'R'; l.atMs = 1700000005000; l.id8 = "01020304"; l.path = "docs/a (kept copy 1).txt"; return l; }
std::vector<SpareLine> all() { return {lineF(), lineH(), lineM(), lineC(), lineD(), lineR()}; }
}  // namespace

// The expected bytes of each line were made with another program (zlib's crc32 over the text before the last tab).
TEST(freedindex_golden_bytes_of_every_kind_of_line) {
    CHECK_EQ(encodeSpareLine(lineF()), std::string("F\t1700000000000\tdocs/a.txt\t0102030405060708090a0b0c0d0e0f10.7.0\ts01020304-1.a.txt\tabababababababababababababababababababababababababababababababab\t97050989\n"));
    CHECK_EQ(encodeSpareLine(lineH()), std::string("H\t1700000001000\tdocs/b.txt\t0102030405060708090a0b0c0d0e0f10.8.2\t4096\t1699999999000\t3c32b622\n"));
    CHECK_EQ(encodeSpareLine(lineM()), std::string("M\t1700000002000\tdocs/a.txt\ts01020304-1.a.txt\t4096\t1699999999000\t1699999999123456789\t5551212\tabababababababababababababababababababababababababababababababab\ta822620b\n"));
    CHECK_EQ(encodeSpareLine(lineC()), std::string("C\t1700000003000\tdocs/b.txt\t9c50b237\n"));
    CHECK_EQ(encodeSpareLine(lineD()), std::string("D\t1700000004000\tdocs/a.txt\ts01020304-1.a.txt\t6a26a678\n"));
    CHECK_EQ(encodeSpareLine(lineR()), std::string("R\t1700000005000\t01020304\tdocs/a (kept copy 1).txt\t6263af3e\n"));
    for (const SpareLine &l : all()) {
        std::string t = encodeSpareLine(l);
        t.pop_back();
        SpareLine back;
        CHECK(decodeSpareLine(t, back));
        CHECK(back == l);
    }
}

TEST(freedindex_a_line_with_a_bad_field_is_not_written_and_not_read) {
    SpareLine l = lineF();
    l.path = "/abs";                CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.path = "a/../b"; CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.spare = "a/b";   CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.spare = "";      CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.spare = "a\tb";  CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.spare = std::string(256, 'x'); CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.recipeKey = "ab";  CHECK(encodeSpareLine(l).empty());
    l = lineF(); l.recipeKey = std::string(64, 'A'); CHECK(encodeSpareLine(l).empty());  // lowercase only
    l = lineR(); l.id8 = "0102030";  CHECK(encodeSpareLine(l).empty());
    l = lineC(); l.kind = 'X';       CHECK(encodeSpareLine(l).empty());
    l = lineC(); l.kind = 0;         CHECK(encodeSpareLine(l).empty());
    // Read side: a right checksum does not make a wrong shape a record.
    SpareLine out;
    CHECK(!decodeSpareLine("", out));
    CHECK(!decodeSpareLine("C\t1\ta\n", out));
    std::string good = encodeSpareLine(lineM());
    good.pop_back();
    CHECK(decodeSpareLine(good, out));
    for (size_t i = 0; i < good.size(); ++i)
        for (int bit = 0; bit < 8; ++bit) {
            std::string x = good;
            x[i] = char(x[i] ^ (1 << bit));
            if (decodeSpareLine(x, out)) { CHECK(false); return; }  // one changed bit is always seen (CRC-32)
        }
    for (size_t len = 0; len < good.size(); ++len) CHECK(!decodeSpareLine(good.substr(0, len), out));
}

TEST(freedindex_append_makes_the_folder_and_the_file_and_read_gives_the_lines_back) {
    const fs::path data = freshDir("freedindex_basic");
    const DeviceId id = someId();
    CHECK_EQ(freedIndexPath(data, id), data / ".jd-freed" / "index.01020304");
    CHECK(!readFreedIndex(freedIndexPath(data, id)).exists);
    CHECK(appendFreedIndex(data, id, {lineH()}).ok());
    FreedIndexRead r = readFreedIndex(freedIndexPath(data, id));
    CHECK(r.exists && r.readable && !r.tornTail);
    CHECK_EQ(r.damaged, size_t(0));
    CHECK_EQ(r.lines.size(), size_t(1));
    CHECK(r.lines[0] == lineH());
    CHECK_EQ(slurp(freedIndexPath(data, id)).compare(0, 10, "JDSPARE 1\n"), 0);
    std::vector<SpareLine> rest = {lineF(), lineM(), lineC(), lineD(), lineR()};
    CHECK(appendFreedIndex(data, id, rest).ok());
    r = readFreedIndex(freedIndexPath(data, id));
    CHECK_EQ(r.lines.size(), size_t(6));
    CHECK(r.lines[0] == lineH() && r.lines[1] == lineF() && r.lines[5] == lineR());
    // Another id has a file of its own, the first one is not touched.
    DeviceId other = id;
    other[0] = 0x99;
    CHECK(appendFreedIndex(data, other, {lineC()}).ok());
    CHECK_EQ(readFreedIndex(freedIndexPath(data, id)).lines.size(), size_t(6));
    CHECK_EQ(readFreedIndex(freedIndexPath(data, other)).lines.size(), size_t(1));
    // A record that cannot be written stops the whole append: nothing of it is in the file.
    SpareLine bad = lineC();
    bad.path = "/no";
    const std::string before = slurp(freedIndexPath(data, id));
    CHECK(!appendFreedIndex(data, id, {lineC(), bad}).ok());
    CHECK(slurp(freedIndexPath(data, id)) == before);
}

TEST(freedindex_a_file_with_only_its_head_is_an_index_and_stays) {
    const fs::path data = freshDir("freedindex_headonly");
    const DeviceId id = someId();
    CHECK(appendFreedIndex(data, id, {}).ok());
    FreedIndexRead r = readFreedIndex(freedIndexPath(data, id));
    CHECK(r.exists && r.readable && r.lines.empty());
    CHECK(fs::exists(freedIndexPath(data, id)));
}

TEST(freedindex_a_torn_last_line_is_ignored_and_the_next_append_cuts_it_off) {
    const fs::path data = freshDir("freedindex_torn");
    const DeviceId id = someId();
    const fs::path file = freedIndexPath(data, id);
    CHECK(appendFreedIndex(data, id, {lineH(), lineF()}).ok());
    const std::string whole = slurp(file);
    const size_t secondStart = whole.find('\n', 10) + 1;  // where the second line starts
    // Cut the file at every length inside the second line: the first line is read, the second is ignored.
    for (size_t len = secondStart; len < whole.size(); ++len) {
        spit(file, whole.substr(0, len));
        FreedIndexRead r = readFreedIndex(file);
        CHECK(r.readable);
        CHECK_EQ(r.lines.size(), size_t(1));
        CHECK_EQ(r.damaged, size_t(0));
        CHECK_EQ(r.tornTail, len > secondStart);
        // The next append cuts the torn end and adds after the good line.
        CHECK(appendFreedIndex(data, id, {lineC()}).ok());
        r = readFreedIndex(file);
        CHECK_EQ(r.lines.size(), size_t(2));
        CHECK(r.lines[0] == lineH() && r.lines[1] == lineC());
        CHECK(!r.tornTail && r.damaged == 0);
    }
}

TEST(freedindex_a_whole_last_line_with_a_bad_checksum_is_damaged_never_cut_and_appends_refuse) {
    const fs::path data = freshDir("freedindex_lastbad");
    const DeviceId id = someId();
    const fs::path file = freedIndexPath(data, id);
    CHECK(appendFreedIndex(data, id, {lineH(), lineF()}).ok());
    std::string flipped = slurp(file);
    flipped[flipped.size() - 3] = flipped[flipped.size() - 3] == '0' ? '1' : '0';
    spit(file, flipped);
    FreedIndexRead r = readFreedIndex(file);
    CHECK(r.readable && !r.tornTail && r.lines.size() == 1 && r.damaged == 1);
    // The newest record is the one the start-up reconcile needs: nothing cuts it, and nothing is added behind it.
    CHECK_EQ(appendFreedIndex(data, id, {lineD()}).code, Status::Corrupt);
    CHECK_EQ(slurp(file), flipped);
    // An unfinished fragment after it is still only a fragment: appends keep refusing, and nothing of the whole line goes.
    spit(file, flipped + "F\tpart");
    CHECK(!appendFreedIndex(data, id, {lineD()}).ok());
    CHECK_EQ(slurp(file), flipped + "F\tpart");
}

TEST(freedindex_a_zero_length_or_part_head_file_is_a_torn_first_write_and_is_rewritten) {
    const fs::path data = freshDir("freedindex_tornhead");
    const DeviceId id = someId();
    const fs::path file = freedIndexPath(data, id);
    fs::create_directories(file.parent_path());
    const std::string head = "JDSPARE 1\n";
    for (size_t len = 0; len < head.size(); ++len) {
        spit(file, head.substr(0, len));
        FreedIndexRead r = readFreedIndex(file);
        CHECK(r.exists && r.readable && r.lines.empty() && r.tornTail);
        CHECK(appendFreedIndex(data, id, {lineC()}).ok());
        CHECK_EQ(slurp(file), head + encodeSpareLine(lineC()));
        r = readFreedIndex(file);
        CHECK(r.readable && !r.tornTail && r.lines.size() == 1);
    }
    // Only a prefix of the head is torn: another first line is not an index.
    spit(file, "JDSPARX");
    CHECK(!readFreedIndex(file).readable);
    CHECK_EQ(appendFreedIndex(data, id, {lineC()}).code, Status::Corrupt);
    CHECK_EQ(slurp(file), std::string("JDSPARX"));
}

TEST(freedindex_a_bad_line_before_a_good_one_is_skipped_and_counted) {
    const fs::path data = freshDir("freedindex_middle");
    const DeviceId id = someId();
    const fs::path file = freedIndexPath(data, id);
    fs::create_directories(file.parent_path());
    const std::string head = "JDSPARE 1\n";
    std::string bad = encodeSpareLine(lineF());
    bad[12] = bad[12] == 'x' ? 'y' : 'x';
    spit(file, head + encodeSpareLine(lineH()) + bad + "not a line at all\n" + encodeSpareLine(lineC()));
    FreedIndexRead r = readFreedIndex(file);
    CHECK(r.readable && !r.tornTail);
    CHECK_EQ(r.damaged, size_t(2));
    CHECK_EQ(r.lines.size(), size_t(2));
    CHECK(r.lines[0] == lineH() && r.lines[1] == lineC());
    // Appending leaves the damage where it is (nothing is rewritten) and adds after it.
    CHECK(appendFreedIndex(data, id, {lineD()}).ok());
    r = readFreedIndex(file);
    CHECK(r.lines.size() == 3 && r.damaged == 2);
}

TEST(freedindex_a_file_that_is_not_an_index_is_never_replaced) {
    const fs::path data = freshDir("freedindex_notindex");
    const DeviceId id = someId();
    const fs::path file = freedIndexPath(data, id);
    fs::create_directories(file.parent_path());
    spit(file, "JDSPARE 2\nsomething else\n");
    FreedIndexRead r = readFreedIndex(file);
    CHECK(r.exists && !r.readable && r.lines.empty());
    CHECK(!appendFreedIndex(data, id, {lineC()}).ok());
    CHECK_EQ(slurp(file), std::string("JDSPARE 2\nsomething else\n"));
    spit(file, "JDSPARE 1 and more\n");
    CHECK(!appendFreedIndex(data, id, {lineC()}).ok());
    CHECK(fs::exists(file));
    // One that is over the size limit is not read (a sparse file: no disk is used).
    spit(file, "JDSPARE 1\n");
    std::error_code ec;
    fs::resize_file(file, kFreedIndexMaxBytes + 1, ec);
    if (!ec) {
        r = readFreedIndex(file);
        CHECK(r.exists && !r.readable);
        CHECK(!appendFreedIndex(data, id, {lineC()}).ok());
    }
}
