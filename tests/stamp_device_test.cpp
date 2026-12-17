// R5a: every current build leaves its stamp object when it opens a drive on which its own newest batch is not version 5
// (engine/protocol.h, docs/format.md "Locking out older builds").
#include <filesystem>
#include <fstream>
#include "check.h"
#include "device.h"
#include "journal.h"
#include "memstore.h"
#include "protocol.h"

using namespace jd;
using jdtest::CountingStore;
using jdtest::MemStore;
namespace fs = std::filesystem;

namespace {

struct Dirs {
    fs::path base, root, state;
    explicit Dirs(const std::string &name) {
        base = fs::path(JD_TEST_TMP) / name;
        std::error_code ec;
        fs::remove_all(base, ec);
        root = base / "folder";
        state = base / "state";
        fs::create_directories(root);
    }
    ~Dirs() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
};

Device::Options small() {
    Device::Options o;
    o.reserveBytes = 1 << 20;
    return o;
}

void writeText(const fs::path &p, const std::string &t) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << t;
}

// A store that refuses every write under stamp/.
class NoStampStore : public MemStore {
public:
    Status put(const std::string &key, const Bytes &data) override {
        if (key.compare(0, 6, "stamp/") == 0) return Status::error(Status::AccessRefused, "not allowed");
        return MemStore::put(key, data);
    }
};

}  // namespace

TEST(stamp_a_new_computer_leaves_a_stamp_object_when_it_opens_and_is_stamped_with_no_batch) {
    Dirs d("stamp_new");
    MemStore mem;
    Device dev(mem, d.root, d.state, small());
    CHECK(dev.open().ok());
    const std::string key = stampKey(dev.id());
    CHECK_EQ(mem.objects.count(key), size_t(1));
    auto v = decodeStamp(mem.objects[key], dev.id(), nullptr);
    CHECK(v.ok());
    CHECK_EQ(v.value, uint64_t(0));
    // It has written nothing else, so no journal, yet no roster entry: only its stamp names it, and that is enough.
    CHECK(allComputersStamped(mem).value);
    CHECK_EQ(mem.objects.count(journalKey(dev.id(), 1)), size_t(0));
}

TEST(stamp_no_stamp_is_written_when_the_newest_own_batch_is_version_5) {
    Dirs d("stamp_v5");
    MemStore mem;
    DeviceId id;
    {
        Device dev(mem, d.root, d.state, small());
        writeText(d.root / "a.txt", "hello");
        CHECK(dev.publish().ok());
        id = dev.id();
    }
    mem.objects.erase(stampKey(id));
    CountingStore counted(mem);
    Device again(counted, d.root, d.state, small());
    CHECK(again.open().ok());
    CHECK(again.id() == id);
    CHECK_EQ(counted.puts.load(), 0);
    CHECK_EQ(mem.objects.count(stampKey(id)), size_t(0));
    CHECK(allComputersStamped(mem).value);
}

TEST(stamp_an_idle_computer_whose_batches_are_old_is_stamped_at_its_journal_end) {
    Dirs d("stamp_old");
    MemStore mem;
    DeviceId id;
    {
        Device dev(mem, d.root, d.state, small());
        writeText(d.root / "a.txt", "hello");
        CHECK(dev.publish().ok());
        id = dev.id();
    }
    // A build from before the stamp opens the same state folder and writes one more batch, as version 3.
    Batch old;
    old.version = 3;
    old.device = id;
    old.deviceName = "old";
    old.sequence = 2;
    old.lamport = 5;
    old.timeMs = 1700000000000LL;
    Change f;
    f.kind = Change::Folder;
    f.path = "newdir";
    old.changes = {f};
    auto e = encodeBatch(old);
    CHECK(e.ok());
    mem.objects[journalKey(id, 2)] = e.value;
    mem.objects.erase(stampKey(id));
    CHECK(!allComputersStamped(mem).value);
    Device again(mem, d.root, d.state, small());
    CHECK(again.open().ok());
    CHECK(again.id() == id);
    CHECK_EQ(mem.objects.count(stampKey(id)), size_t(1));
    auto v = decodeStamp(mem.objects[stampKey(id)], id, nullptr);
    CHECK(v.ok());
    CHECK_EQ(v.value, uint64_t(2));
    CHECK(allComputersStamped(mem).value);
}

TEST(stamp_the_option_off_writes_nothing_and_a_refused_write_does_not_fail_the_open) {
    Dirs d("stamp_off");
    MemStore mem;
    Device::Options o = small();
    o.writeStamp = false;
    Device quiet(mem, d.root, d.state, o);
    CHECK(quiet.open().ok());
    CHECK_EQ(mem.objects.count(stampKey(quiet.id())), size_t(0));
    Dirs e("stamp_refused");
    NoStampStore refusing;
    Device dev(refusing, e.root, e.state, small());
    CHECK(dev.open().ok());
    CHECK_EQ(refusing.objects.count(stampKey(dev.id())), size_t(0));
}

// ---- the report a person sees, and retiring a computer ----

TEST(stamp_a_device_reports_what_cleanup_would_do_and_retires_a_computer_that_is_gone) {
    Dirs d("stamp_report");
    MemStore mem;
    Device dev(mem, d.root, d.state, small());
    writeText(d.root / "a.txt", "hello");
    CHECK(dev.publish().ok());
    // Another computer's journal is damaged (cut short): the drive is paused, naming it.
    Batch b;
    b.version = 5;
    b.device = DeviceId{9};
    b.deviceName = "old laptop";
    b.sequence = 1;
    b.lamport = 1;
    b.timeMs = 1700000000000LL;
    Change f;
    f.kind = Change::Folder;
    f.path = "x";
    b.changes = {f};
    auto e = encodeBatch(b);
    CHECK(e.ok());
    Bytes cut = e.value;
    cut.resize(cut.size() / 2);
    mem.objects[journalKey(b.device, 1)] = cut;
    const auto before = mem.objects;
    auto rep = dev.cleanupReport();
    CHECK(rep.ok());
    CHECK(rep.value.refused);
    CHECK(rep.value.refusal.paused);
    CHECK(rep.value.refusal.hasDevice && rep.value.refusal.device == b.device);
    CHECK(!rep.value.figures.known);
    CHECK(mem.objects == before);   // a report only reads
    // It cannot retire itself; it can retire the other, which un-pauses the drive.
    CHECK_EQ(dev.retireComputer(dev.id()).code, Status::BadArgument);
    CHECK(dev.retireComputer(b.device).ok());
    CHECK_EQ(mem.objects.count(retiredKey(b.device)), size_t(1));
    rep = dev.cleanupReport();
    CHECK(rep.ok());
    CHECK(rep.value.figures.known);
    CHECK(rep.value.refusal.why != Why::DamagedBatch);
    CHECK(!rep.value.refusal.paused);
}
