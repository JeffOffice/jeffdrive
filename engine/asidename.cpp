#include "asidename.h"
#include <cctype>
#include <system_error>

namespace jd {
namespace fs = std::filesystem;

namespace {
bool idDigitsAndDash(const std::string &name, const std::string &idPrefix, size_t &i) {
    if (name.size() < 14 || name.compare(0, 4, ".jd-") != 0 || name[12] != '-' || name.compare(4, 8, idPrefix) != 0) return false;
    i = 13;
    while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) ++i;
    return i != 13;
}
}  // namespace

std::string asidePlainName(const std::string &idPrefix, uint64_t n, const std::string &leaf) {
    return ".jd-" + idPrefix + "-" + std::to_string(n) + ".jdq." + leaf;
}

std::string asideFolderName(const std::string &idPrefix, uint64_t n) { return ".jd-" + idPrefix + "-" + std::to_string(n) + ".jdqd"; }

fs::path asidePath(const fs::path &dest, const std::string &idPrefix, uint64_t n, size_t maxPath) {
    const std::string leaf = dest.filename().u8string();
    if (leaf.size() <= kAsidePlainLeafMax) return dest.parent_path() / fs::u8path(asidePlainName(idPrefix, n, leaf));
    if (dest.u8string().size() + kAsideFolderExtra > maxPath) return fs::path();
    return dest.parent_path() / fs::u8path(asideFolderName(idPrefix, n)) / fs::u8path(leaf);
}

bool asideMakeRoom(const fs::path &aside) {
    const fs::path folder = aside.parent_path();
    const std::string name = folder.filename().u8string();
    if (name.size() < 5 || name.compare(0, 4, ".jd-") != 0 || name.compare(name.size() - 5, 5, ".jdqd") != 0) return true;
    std::error_code ec;
    fs::create_directory(folder, ec);
    return !ec && fs::is_directory(folder, ec);
}

void asideDropRoom(const fs::path &aside) {
    const fs::path folder = aside.parent_path();
    const std::string name = folder.filename().u8string();
    if (name.size() < 5 || name.compare(0, 4, ".jd-") != 0 || name.compare(name.size() - 5, 5, ".jdqd") != 0) return;
    std::error_code ec;
    fs::remove(folder, ec);  // refuses a folder that holds something
}

bool asideLeaf(const std::string &name, const std::string &idPrefix, std::string &leaf) {
    size_t i = 0;
    if (!idDigitsAndDash(name, idPrefix, i)) return false;
    if (name.compare(i, 5, ".jdq.") != 0 || name.size() == i + 5) return false;
    leaf = name.substr(i + 5);
    return true;
}

bool asideFolder(const std::string &name, const std::string &idPrefix) {
    size_t i = 0;
    return idDigitsAndDash(name, idPrefix, i) && name.size() == i + 5 && name.compare(i, 5, ".jdqd") == 0;
}

std::string keptCopyStem(const std::string &stem, const std::string &ext) {
    const size_t mark = std::string(" (kept copy 999)").size();
    if (ext.size() + mark >= 255) return std::string();
    const size_t room = 255 - mark - ext.size();
    if (stem.size() <= room) return stem;
    size_t cut = room;
    while (cut > 0 && (static_cast<unsigned char>(stem[cut]) & 0xC0) == 0x80) --cut;  // not inside a character
    return stem.substr(0, cut);
}

std::string keptCopyLeaf(const std::string &stem, const std::string &ext, int n) {
    const std::string s = keptCopyStem(stem, ext);
    if (s.empty() && !stem.empty()) return std::string();
    return s + " (kept copy " + std::to_string(n) + ")" + ext;
}

}  // namespace jd
