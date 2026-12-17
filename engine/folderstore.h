// A folder standing in for a bucket in tests: one file per object.
#pragma once
#include <filesystem>
#include "store.h"

namespace jd {

class FolderStore : public ObjectStore {
public:
    explicit FolderStore(std::filesystem::path root);

    // True when `key` is safe to map to a path under the root: it cannot
    // escape the folder or name something the store keeps for itself.
    static bool keyIsValid(const std::string &key);
    static constexpr size_t kMaxKeyLength = 1024;
    // Where unfinished puts live. Keys may not start with it, and listing
    // skips it, so a put that was killed halfway is invisible.
    static constexpr const char *kTempDir = ".jdtmp";

    Status put(const std::string &key, const Bytes &data) override;
    Status putIfAbsent(const std::string &key, const Bytes &data) override;
    Result<Bytes> get(const std::string &key) override;
    Result<Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) override;
    Result<Tail> getTail(const std::string &key, uint64_t length) override;
    Result<bool> exists(const std::string &key) override;
    Result<std::vector<std::string>> list(const std::string &prefix, const std::string &startAfter,
                                          size_t limit) override;
    // LastModified is the file's modification time (whole seconds, UTC).
    Result<std::vector<ListedObject>> listTimed(const std::string &prefix, const std::string &startAfter, size_t limit) override;
    Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) override;
    Status remove(const std::string &key) override;
    // Tests set the clock serviceTime() answers by (seconds since 1970); none: this computer's.
    void setServiceClock(std::function<int64_t()> clock) { clock_ = std::move(clock); }
    Result<int64_t> serviceTime() override;

private:
    Status store(const std::string &key, const Bytes &data, bool noReplace);
    std::filesystem::path pathFor(const std::string &key) const;
    std::filesystem::path root_;
    std::function<int64_t()> clock_;
};

}  // namespace jd
