// The file layer (engine/platform.h): file identity and change time, opening with full sharing, replacing and moving
// files, and the arithmetic of the Windows side, which is the same on every system and so tested on all of them. Where a
// test needs a system's own behavior, it runs on every system that has one (Windows included, where it is the only test of
// the Windows code that CI can run).
#include <chrono>
#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>
#include "check.h"
#include "platform.h"

extern std::atomic<size_t> gLiveBytes;  // pack_test.cpp: the bytes the allocator holds now

using namespace jd;
namespace fs = std::filesystem;

namespace {
fs::path platDir(const char *name) {
    const fs::path d = fs::path(JD_TEST_TMP) / name;
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}
void writeText(const fs::path &p, const std::string &t) {
    OFile o(p, std::ios::binary | std::ios::trunc);
    o << t;
}
std::string readText(const fs::path &p) {
    IFile in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
void napMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}  // namespace

TEST(platform_file_times_and_identities_are_computed_the_same_on_every_system) {
    // 1970-01-01 is 116444736000000000 hundred-nanosecond steps after 1601.
    CHECK_EQ(unixMsFromFileTime(116444736000000000ULL), int64_t(0));
    CHECK_EQ(unixNsFromFileTime(116444736000000000ULL), int64_t(0));
    CHECK_EQ(unixMsFromFileTime(116444736000000000ULL + 12345678ULL), int64_t(1234));      // truncated to the millisecond
    CHECK_EQ(unixNsFromFileTime(116444736000000000ULL + 12345678ULL), int64_t(1234567800));  // kept to the step
    CHECK_EQ(fileTimeFromUnixMs(1700000000123LL), uint64_t(116444736000000000ULL) + uint64_t(1700000000123LL) * 10000);
    CHECK_EQ(unixMsFromFileTime(fileTimeFromUnixMs(1700000000123LL)), int64_t(1700000000123LL));
    // An identity: stable, different per file and per volume, never 0 (0 is "unknown"), even for the all-zero input.
    CHECK_EQ(fileIdentity(7, 42, 0), fileIdentity(7, 42, 0));
    CHECK(fileIdentity(7, 42, 0) != fileIdentity(7, 43, 0));
    CHECK(fileIdentity(7, 42, 0) != fileIdentity(8, 42, 0));
    CHECK(fileIdentity(7, 42, 0) != fileIdentity(7, 42, 1));
    CHECK(fileIdentity(0, 0, 0) != 0);
    FileFacts a, b;
    CHECK(!a.identityKnown());
    CHECK(!sameIdentity(a, b));  // two unknowns are not one file
    a.inode = b.inode = 5;
    CHECK(sameIdentity(a, b));
    b.inode = 6;
    CHECK(!sameIdentity(a, b));
    // What a move that must not replace says to the system's codes.
    CHECK(moveResultFromWinError(0) == MoveResult::Moved);
    CHECK(moveResultFromWinError(80) == MoveResult::Exists);   // ERROR_FILE_EXISTS
    CHECK(moveResultFromWinError(183) == MoveResult::Exists);  // ERROR_ALREADY_EXISTS
    CHECK(moveResultFromWinError(2) == MoveResult::Failed);    // ERROR_FILE_NOT_FOUND
    CHECK(moveResultFromWinError(5) == MoveResult::Failed);    // ERROR_ACCESS_DENIED
}

TEST(platform_facts_give_each_file_an_identity_and_a_change_time) {
    const fs::path d = platDir("plat_facts");
    writeText(d / "a.txt", "one");
    writeText(d / "b.txt", "two");
    const FileFacts a = fileFacts(d / "a.txt"), b = fileFacts(d / "b.txt"), dir = fileFacts(d);
    CHECK(a.kind == FileFacts::File && b.kind == FileFacts::File && dir.kind == FileFacts::Folder);
    CHECK(a.identityKnown() && b.identityKnown());
    CHECK(a.inode != b.inode);  // the bug: one identity for every file made the second one look like a name collision
    CHECK(a.changeNs > 0);
    CHECK(sameIdentity(a, fileFacts(d / "a.txt")));
    CHECK_EQ(a.size, uint64_t(3));
    // A second name of a file is the same file.
    std::error_code ec;
    if (makeHardLink(d / "a.txt", d / "a2.txt", ec)) CHECK(sameIdentity(a, fileFacts(d / "a2.txt")));
    else CHECK(ec);
    CHECK(!makeHardLink(d / "a.txt", d / "b.txt", ec));  // a name that is taken stays what it is
    CHECK(ec);
    CHECK_EQ(readText(d / "b.txt"), std::string("two"));
    CHECK(fileFacts(d / "nope.txt").kind == FileFacts::Missing);
}

// An edit that keeps the size and puts the old modification time back (touch -r, a restore from a backup) is still seen:
// the change time moves, and it is what Device::trusted compares.
TEST(platform_a_quiet_edit_still_moves_the_change_time) {
    const fs::path d = platDir("plat_quiet");
    const fs::path p = d / "f.bin";
    writeText(p, "aaaaaaaa");
    setModifiedTime(p, 1700000000123LL);
    const FileFacts before = fileFacts(p);
    CHECK_EQ(before.mtimeMs, int64_t(1700000000123LL));
    napMs(60);
    {
        IOFile f(p, std::ios::in | std::ios::out | std::ios::binary);
        CHECK(f.is_open());
        f.seekp(3);
        f.write("Z", 1);
    }
    setModifiedTime(p, 1700000000123LL);
    const FileFacts after = fileFacts(p);
    CHECK_EQ(after.size, before.size);
    CHECK_EQ(after.mtimeMs, before.mtimeMs);
    CHECK(sameIdentity(before, after));
    CHECK(after.changeNs > before.changeNs);
    // A system that gives neither is read as unknown, never as "unchanged".
    setNoIdentityForTest(true);
    const FileFacts none = fileFacts(p);
    setNoIdentityForTest(false);
    CHECK(none.changeNs == 0 && none.inode == 0 && none.kind == FileFacts::File && none.size == before.size);
}

// A change of the modification time alone (what touch -r and a restore do) moves the change time too. On Windows this is
// SetFileTime and FILE_BASIC_INFO.ChangeTime; the quiet-edit test above counts on the write, this one on the time set.
TEST(platform_setting_only_the_time_moves_the_change_time) {
    const fs::path d = platDir("plat_timeonly");
    const fs::path p = d / "f.bin";
    writeText(p, "aaaaaaaa");
    setModifiedTime(p, 1700000000123LL);
    const FileFacts before = fileFacts(p);
    if (before.changeNs == 0) return;
    napMs(60);
    setModifiedTime(p, 1700000005123LL);
    const FileFacts after = fileFacts(p);
    CHECK_EQ(after.mtimeMs, int64_t(1700000005123LL));
    if (!(after.changeNs > before.changeNs)) std::printf("  change time before %lld, after %lld\n", (long long)before.changeNs, (long long)after.changeNs);
    CHECK(after.changeNs > before.changeNs);
}

TEST(platform_files_open_with_full_sharing_so_nothing_is_locked_by_the_engine) {
    const fs::path d = platDir("plat_share");
    const fs::path p = d / "f.txt";
    writeText(p, "old contents");
    IFile reader(p, std::ios::binary);
    CHECK(reader.is_open() && reader.good());
    char c = 0;
    reader.read(&c, 1);
    CHECK_EQ(c, 'o');
    // Another program (here, the same one) renames the open file over a new one, and the reader goes on with the old bytes.
    writeText(d / "new.txt", "new contents");
    std::error_code ec;
    CHECK(replaceFile(d / "new.txt", p, ec));
    CHECK(!ec);
    CHECK_EQ(readText(p), std::string("new contents"));
    std::string rest(11, '\0');
    reader.read(&rest[0], 11);
    CHECK_EQ(rest, std::string("ld contents"));
    CHECK(!fs::exists(d / "new.txt"));
    // An open file can be deleted, and another can be written while it is read.
    IFile again(p, std::ios::binary);
    CHECK(again.is_open());
    fs::remove(p, ec);
    CHECK(!ec);
    reader.close();
    again.close();
    // Failures are failures, not exceptions.
    IFile none(d / "missing", std::ios::binary);
    CHECK(!none.is_open() && !none);
    OFile nowhere(d / "no" / "such" / "folder.txt", std::ios::binary);
    CHECK(!nowhere.is_open() && !nowhere);
}

TEST(platform_streams_read_write_seek_and_append_as_fstream_does) {
    const fs::path d = platDir("plat_stream");
    const fs::path p = d / "s.bin";
    {
        IOFile f(p, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
        CHECK(f.is_open());
        f.write("0123456789", 10);
        f.seekp(4);
        f.write("xy", 2);
        f.seekg(2);
        char b[6] = {};
        f.read(b, 5);
        CHECK_EQ(std::string(b, 5), std::string("23xy6"));
        f.close();
        CHECK(!f.is_open());
        f.open(p, std::ios::in | std::ios::binary);  // reusable after close, as fstream is
        CHECK(f.is_open() && f.good());
    }
    CHECK_EQ(readText(p), std::string("0123xy6789"));
    {
        OFile o(p, std::ios::binary | std::ios::app);
        o << "!";
    }
    CHECK_EQ(readText(p), std::string("0123xy6789!"));
    {
        OFile o(p, std::ios::binary | std::ios::trunc);
    }
    CHECK_EQ(readText(p), std::string());
    IFile in(p, std::ios::binary);
    in.seekg(0, std::ios::end);
    CHECK_EQ(int64_t(in.tellg()), int64_t(0));
}

// A stream not yet opened holds no file buffer: some libraries (libc++) give every file buffer its own 4 KB when it is made,
// and a restore makes one stream for each file it will write, hundreds of thousands at a time.
TEST(platform_a_stream_not_yet_opened_holds_nothing_but_itself) {
    const size_t n = 200;
    std::vector<std::unique_ptr<FileStream>> many;
    many.reserve(n);
    const size_t before = gLiveBytes.load();
    for (size_t i = 0; i < n; ++i) many.push_back(std::make_unique<FileStream>());
    const size_t held = gLiveBytes.load() - before;
    CHECK(held <= n * (sizeof(FileStream) + 32));
    // and one that is closed behaves as one that was never opened
    CHECK(!many[0]->is_open());
    CHECK(many[0]->good());
    many[0]->close();
    CHECK(many[0]->fail());
    const fs::path d = platDir("plat_lazy");
    many[1]->open(d / "x.bin", std::ios::out | std::ios::binary | std::ios::trunc);
    CHECK(many[1]->is_open());
    many[1]->write("ab", 2);
    many[1]->close();
    CHECK(!many[1]->is_open());
    CHECK_EQ(readText(d / "x.bin"), std::string("ab"));
}

TEST(platform_replace_and_move_say_what_they_did) {
    const fs::path d = platDir("plat_move");
    writeText(d / "a", "A");
    writeText(d / "b", "B");
    std::error_code ec;
    // No replace: a name that is taken stays, and the answer says so.
    CHECK(renameNoReplace(d / "a", d / "b") == MoveResult::Exists);
    CHECK_EQ(readText(d / "a"), std::string("A"));
    CHECK_EQ(readText(d / "b"), std::string("B"));
    CHECK(renameNoReplace(d / "a", d / "c") == MoveResult::Moved);
    CHECK(!fs::exists(d / "a"));
    CHECK_EQ(readText(d / "c"), std::string("A"));
    CHECK(renameNoReplace(d / "gone", d / "e") == MoveResult::Failed);
    // Replace: the old file is gone, the new one is there; a missing source changes nothing.
    CHECK(replaceFile(d / "c", d / "b", ec));
    CHECK_EQ(readText(d / "b"), std::string("A"));
    CHECK(!fs::exists(d / "c"));
    CHECK(!replaceFile(d / "gone", d / "b", ec));
    CHECK(ec);
    CHECK_EQ(readText(d / "b"), std::string("A"));
    // Replace into a name that is not there yet is a plain move.
    writeText(d / "n", "N");
    CHECK(replaceFile(d / "n", d / "fresh", ec));
    CHECK_EQ(readText(d / "fresh"), std::string("N"));
}
