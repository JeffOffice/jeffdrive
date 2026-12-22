// What the bucket test showed about list-after-write (buckettest.h cleanupAvailable), kept in the drive's state folder as state/list-proven
// so the sync reads it when it starts (Device does, and cleanup plans nothing until it is true). The app writes it when setup ends.
#pragma once
#include <filesystem>

namespace jd {

// False when the file could not be written.
bool saveListAfterWriteProven(const std::filesystem::path &stateFolder, bool proven);

}  // namespace jd
