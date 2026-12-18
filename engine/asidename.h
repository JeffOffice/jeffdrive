// Where a file goes while a pull or a restore moves it aside, and the name of a kept copy made beside a file.
// Both are local: no other computer sees them, so they are not part of the drive's format.
#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

namespace jd {

// The longest leaf the plain aside name ".jd-<id8>-<n>.jdq.<leaf>" can carry: 255 less ".jd-" (4), 8 hex digits, "-", up to 20
// digits of the counter, and ".jdq." (5). Real names stay far below this; a longer one is moved aside into a folder.
constexpr size_t kAsidePlainLeafMax = 217;
// What the folder form adds to a path: "/", ".jd-", 8, "-", 20 digits, ".jdqd".
constexpr size_t kAsideFolderExtra = 39;

// The plain aside name: ".jd-<id8>-<n>.jdq.<leaf>".
std::string asidePlainName(const std::string &idPrefix, uint64_t n, const std::string &leaf);
// The folder of the folder form: ".jd-<id8>-<n>.jdqd". The file in it keeps its own leaf.
std::string asideFolderName(const std::string &idPrefix, uint64_t n);

// Where the file at `dest` is moved to: beside it under the plain name, or for a leaf over kAsidePlainLeafMax inside the aside
// folder under its own leaf. Empty if the path would pass `maxPath` bytes (the caller says so to the person). Nothing is made yet.
std::filesystem::path asidePath(const std::filesystem::path &dest, const std::string &idPrefix, uint64_t n, size_t maxPath);
// Makes the folder an asidePath answer needs (nothing for the plain form). False if it could not be made.
bool asideMakeRoom(const std::filesystem::path &aside);
// Takes away the empty folder of the folder form after its file is gone (nothing for the plain form, or a folder that holds something).
void asideDropRoom(const std::filesystem::path &aside);
// Removes the file at an aside path, and the aside folder around it if it had one. Like fs::remove: true if the file was removed.
bool removeAside(const std::filesystem::path &aside, std::error_code &ec);

// The leaf a plain aside name was made from (false: not an aside name of this computer).
bool asideLeaf(const std::string &name, const std::string &idPrefix, std::string &leaf);
// True for the folder name of the folder form made by this computer.
bool asideFolder(const std::string &name, const std::string &idPrefix);

// The leaf of a kept copy: stem + " (kept copy N)" + ext, with the stem cut (never inside a character) so that the leaf stays within 255
// bytes for any N up to 999. An extension too long to leave room for a stem of about 20 bytes is cut as well, so the same name comes
// out on every computer. Empty only if no name can be made.
std::string keptCopyLeaf(const std::string &stem, const std::string &ext, int n);
// The stem and the extension as they are after that cut (the same if they fit).
std::string keptCopyStem(const std::string &stem, const std::string &ext);
std::string keptCopyExt(const std::string &stem, const std::string &ext);

}  // namespace jd
