// A device: one computer's side of a drive. It ties a real folder to the
// journals. This slice is the upload side only: publish() looks at the folder
// and writes what changed to the bucket; it never changes the folder.
#pragma once
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include "filestore.h"
#include "journal.h"
#include "pieceindex.h"
#include "store.h"

namespace jd {

// What publish() did, for the caller to show or log.
struct PublishSummary {
    uint64_t filesScanned = 0;
    uint64_t filesStored = 0;  // read through the cutter (new or changed on disk)
    uint64_t putsJournaled = 0;
    uint64_t deletesJournaled = 0;
    uint64_t foldersJournaled = 0;  // folder records written or removed
    uint64_t batchesWritten = 0;
    uint64_t skipped = 0;  // every name left out, whatever the reason
    uint64_t skippedInvalidName = 0;
    uint64_t skippedChangedWhileReading = 0;
    uint64_t bytesUploaded = 0;
    uint64_t storeRequests = 0;  // every request made to the store
};

class Device {
public:
    struct Options {
        std::string displayName = "This computer";  // used only when the device is created
        size_t changesPerBatch = kChangesPerWrittenBatch;
        size_t packTarget = kPackTarget;  // small in tests, to make many packs
    };
    // Only for tests: ways to stop or disturb publish() at exact moments.
    struct TestHooks {
        std::function<void(const std::string &path)> afterStore;  // file stored, not yet re-checked
        std::function<bool(size_t batchesWritten)> stopAfterBatch;  // true: stop here, as if killed
        std::function<bool()> stopBeforeSnapshot;                   // true: stop here, as if killed
    };

    // `stateFolder` must be outside `folder`; it is made if it is not there.
    Device(ObjectStore &store, std::filesystem::path folder, std::filesystem::path stateFolder);
    Device(ObjectStore &store, std::filesystem::path folder, std::filesystem::path stateFolder, Options options);
    ~Device();

    // Loads or makes the device identity, learns where the stored pieces are,
    // and folds this device's own batches after the snapshot into it (so a
    // program that died after writing a batch does not write it twice).
    // publish() calls it when it has not been called, and again after any
    // failure.
    Status open();
    Result<PublishSummary> publish();

    const DeviceId &id() const { return id_; }
    const std::string &name() const { return name_; }
    TestHooks hooks;

private:
    struct Entry {
        int64_t mtimeMs = 0;
        bool executable = false;
        VersionId version;
        Recipe recipe;
    };
    struct Snapshot {
        uint64_t lastSequence = 0;  // the last journal batch of this device that it includes
        uint64_t lamport = 0;
        std::map<std::string, Entry> files;
        std::set<std::string> folders;  // empty folders that have a record in the journal
    };
    class Counted;

    Status loadIdentity();
    void loadSnapshot();
    Status saveSnapshot() const;
    static void fold(Snapshot &s, const Batch &b);
    Status publishInner(PublishSummary &sum);

    std::unique_ptr<Counted> store_;
    std::filesystem::path folder_, state_;
    Options options_;
    DeviceId id_{};
    std::string name_;
    PieceIndex index_;
    Snapshot snap_;
    bool pieceIndexLoaded_ = false;
    bool opened_ = false;
    bool dirty_ = false;  // the snapshot differs from the one on disk
    std::unique_ptr<JournalWriter> writer_;
};

}  // namespace jd
