// The few things std::filesystem cannot do. Each has one implementation per
// operating system (platform_posix.cpp, platform_win.cpp); no other engine
// file may call an operating-system function directly.
#pragma once
#include <filesystem>

namespace jd {

// Forces a file's contents to stable storage, so a power cut after a put
// returns cannot leave an empty object behind.
bool syncFile(const std::filesystem::path &file);
// Same for a folder's entries (makes a rename durable). Where the system has
// no such step, this does nothing and returns true.
bool syncFolder(const std::filesystem::path &dir);

}  // namespace jd
