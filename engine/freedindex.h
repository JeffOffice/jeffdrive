// The index of the reserved folder `.jd-freed` (online-only files, design 6): `.jd-freed/index.<id8>` in the data folder, one file for
// each computer id (<id8> is the first 8 hex digits of the id), so that a rewind of the state folder cannot rewind it.
//
// It is append-only text. The first line is `JDSPARE 1`; every line after it is one record, its fields separated by a tab, ending in the
// CRC-32 of the bytes before the tab that precedes it, in 8 lowercase hex digits:
//
//   F <atMs> <path> <version> <spare> <recipeKey> <crc>        a file the computer is about to free (written and flushed before the Free batch)
//   H <atMs> <path> <version> <size> <mtimeMs> <crc>           a file a pull or hydrate may be about to place (flushed before its first rename)
//   M <atMs> <path> <spare> <size> <mtimeMs> <changeNs> <inode> <recipeKey> <crc>   the file was moved to the spare
//   C <atMs> <path> <crc>                                      cancelled: the path was planned or placed no more
//   D <atMs> <path> <spare> <crc>                              the spare was removed, or rescued
//   R <atMs> <id8> <path> <crc>                                a rescued copy of a spare, at this path, by the computer with this id8
//
// A <version> is `<32 hex>.<sequence>.<index>`; <recipeKey> is 64 lowercase hex digits; <spare> is a name under `.jd-freed` (no "/", no
// control character, at most 255 bytes). A path is a drive path (journal.h validPath).
//
// A torn LAST line (cut short: no newline) is ignored, and the next append cuts it off first; so is a first write cut inside the head (an
// empty file, or a part of `JDSPARE 1`), which is written again. A complete line with a wrong checksum is never torn: it is skipped and
// counted, never taken for a record, and if it is the last one the file is damaged: appends refuse (the newest record may be that line). The file is never deleted (not when it holds nothing, not by a compaction), because
// the start-up reconcile reads old lines to tell a freed file from a deleted one. The rules of a compaction (dead lines kept 30 days)
// are in docs/format.md; this module only reads and appends: it compacts nothing.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include "journal.h"
#include "store.h"

namespace jd {

struct SpareLine {
    char kind = 0;  // 'F', 'H', 'M', 'C', 'D', or 'R'
    int64_t atMs = 0;
    std::string path;       // the drive path (for R: the path of the rescued copy)
    VersionId version;      // F, H
    std::string spare;      // F, M, D
    std::string recipeKey;  // F, M
    std::string id8;        // R
    uint64_t size = 0;      // H, M
    int64_t mtimeMs = 0;    // H, M
    int64_t changeNs = 0;   // M
    uint64_t inode = 0;     // M
    bool operator==(const SpareLine &o) const {
        return kind == o.kind && atMs == o.atMs && path == o.path && version == o.version && spare == o.spare && recipeKey == o.recipeKey &&
               id8 == o.id8 && size == o.size && mtimeMs == o.mtimeMs && changeNs == o.changeNs && inode == o.inode;
    }
};

// The folder and the file for a computer id, under the data folder.
constexpr const char *kFreedFolderName = ".jd-freed";
std::filesystem::path freedFolder(const std::filesystem::path &dataFolder);
std::filesystem::path freedIndexPath(const std::filesystem::path &dataFolder, const DeviceId &id);

// One line with its checksum and its newline; empty if the record cannot be written (an unknown kind, a field a line cannot hold).
std::string encodeSpareLine(const SpareLine &line);
// False unless `line` (no newline) is a complete record with a right checksum and valid fields.
bool decodeSpareLine(const std::string &line, SpareLine &out);

struct FreedIndexRead {
    bool exists = false;       // the file is there (even if it cannot be read)
    bool readable = false;     // it was read, its first line is the head, and it is not over the size limit
    std::vector<SpareLine> lines;
    size_t damaged = 0;        // complete lines that are not records
    bool tornTail = false;     // an unfinished last line (or head) was ignored
};
constexpr uint64_t kFreedIndexMaxBytes = 64u << 20;  // an index this big is not read (real ones are kilobytes; compaction keeps them small)
FreedIndexRead readFreedIndex(const std::filesystem::path &file);

// Appends records and makes them durable before it returns: the file is made (with `.jd-freed`) by the first append; a torn tail is cut
// first (a damaged last line refuses); an index whose first line is not the head is refused, never replaced.
Status appendFreedIndex(const std::filesystem::path &dataFolder, const DeviceId &id, const std::vector<SpareLine> &lines);

}  // namespace jd
