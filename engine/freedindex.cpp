#include "freedindex.h"

#include <array>
#include <fstream>
#include "platform.h"

namespace fs = std::filesystem;

namespace jd {

namespace {
const char kHead[] = "JDSPARE 1\n";

uint32_t crc32(const std::string &s) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char ch : s) c = table[(c ^ ch) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}
std::string hex8(uint32_t v) {
    static const char d[] = "0123456789abcdef";
    std::string s(8, '0');
    for (int i = 7; i >= 0; --i, v >>= 4) s[size_t(i)] = d[v & 15];
    return s;
}
bool isHex(const std::string &s, size_t n) {
    if (s.size() != n) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
bool validSpare(const std::string &s) {
    if (s.empty() || s.size() > 255 || s == "." || s == "..") return false;
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\') return false;
    return true;
}
bool validIndexPath(const std::string &p) { return validPath(p); }

std::string versionText(const VersionId &v) { return toHex(v.device) + "." + std::to_string(v.sequence) + "." + std::to_string(v.index); }
bool parseUnsigned(const std::string &s, uint64_t &out) {
    if (s.empty() || s.size() > 19) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + uint64_t(c - '0');
    }
    out = v;
    return true;
}
bool parseSigned(const std::string &s, int64_t &out) {
    const bool neg = !s.empty() && s[0] == '-';
    uint64_t v;
    if (!parseUnsigned(neg ? s.substr(1) : s, v) || v > uint64_t(INT64_MAX)) return false;
    out = neg ? -int64_t(v) : int64_t(v);
    return true;
}
bool parseVersion(const std::string &s, VersionId &out) {
    const size_t a = s.find('.');
    if (a == std::string::npos) return false;
    const size_t b = s.find('.', a + 1);
    if (b == std::string::npos) return false;
    VersionId v;
    uint64_t seq, idx;
    if (!deviceFromHex(s.substr(0, a), v.device) || !parseUnsigned(s.substr(a + 1, b - a - 1), seq) || !parseUnsigned(s.substr(b + 1), idx) ||
        idx > UINT32_MAX)
        return false;
    v.sequence = seq;
    v.index = uint32_t(idx);
    out = v;
    return true;
}
std::vector<std::string> splitTabs(const std::string &s) {
    std::vector<std::string> out;
    size_t at = 0;
    for (;;) {
        const size_t t = s.find('\t', at);
        if (t == std::string::npos) { out.push_back(s.substr(at)); return out; }
        out.push_back(s.substr(at, t - at));
        at = t + 1;
    }
}

// The field lists of the kinds, in order, after the kind and the time: 'p' path, 'v' version, 's' spare, 'k' recipe key, 'i' id8, 'z' size,
// 'm' mtimeMs, 'c' changeNs, 'n' inode.
const char *fieldsOf(char kind) {
    switch (kind) {
    case 'F': return "pvsk";
    case 'H': return "pvzm";
    case 'M': return "pszmcnk";
    case 'C': return "p";
    case 'D': return "ps";
    case 'R': return "ip";
    default: return nullptr;
    }
}
}  // namespace

fs::path freedFolder(const fs::path &dataFolder) { return dataFolder / kFreedFolderName; }
fs::path freedIndexPath(const fs::path &dataFolder, const DeviceId &id) { return freedFolder(dataFolder) / ("index." + toHex(id).substr(0, 8)); }

std::string encodeSpareLine(const SpareLine &l) {
    const char *fields = fieldsOf(l.kind);
    if (!fields) return std::string();
    std::string body(1, l.kind);
    body += "\t" + std::to_string(l.atMs);
    for (const char *f = fields; *f; ++f) {
        std::string v;
        switch (*f) {
        case 'p': if (!validIndexPath(l.path)) return std::string(); v = l.path; break;
        case 'v': v = versionText(l.version); break;
        case 's': if (!validSpare(l.spare)) return std::string(); v = l.spare; break;
        case 'k': if (!isHex(l.recipeKey, 64)) return std::string(); v = l.recipeKey; break;
        case 'i': if (!isHex(l.id8, 8)) return std::string(); v = l.id8; break;
        case 'z': v = std::to_string(l.size); break;
        case 'm': v = std::to_string(l.mtimeMs); break;
        case 'c': v = std::to_string(l.changeNs); break;
        case 'n': v = std::to_string(l.inode); break;
        }
        body += "\t" + v;
    }
    return body + "\t" + hex8(crc32(body)) + "\n";
}

bool decodeSpareLine(const std::string &line, SpareLine &out) {
    const size_t last = line.rfind('\t');
    if (last == std::string::npos || line.find('\n') != std::string::npos) return false;
    const std::string body = line.substr(0, last);
    if (line.substr(last + 1) != hex8(crc32(body))) return false;
    const std::vector<std::string> f = splitTabs(body);
    if (f.size() < 2 || f[0].size() != 1) return false;
    SpareLine l;
    l.kind = f[0][0];
    const char *fields = fieldsOf(l.kind);
    if (!fields || f.size() != 2 + std::string(fields).size() || !parseSigned(f[1], l.atMs)) return false;
    size_t i = 2;
    for (const char *p = fields; *p; ++p, ++i) {
        const std::string &v = f[i];
        bool ok = true;
        switch (*p) {
        case 'p': ok = validIndexPath(v); l.path = v; break;
        case 'v': ok = parseVersion(v, l.version); break;
        case 's': ok = validSpare(v); l.spare = v; break;
        case 'k': ok = isHex(v, 64); l.recipeKey = v; break;
        case 'i': ok = isHex(v, 8); l.id8 = v; break;
        case 'z': ok = parseUnsigned(v, l.size); break;
        case 'm': ok = parseSigned(v, l.mtimeMs); break;
        case 'c': ok = parseSigned(v, l.changeNs); break;
        case 'n': ok = parseUnsigned(v, l.inode); break;
        }
        if (!ok) return false;
    }
    out = std::move(l);
    return true;
}

namespace {
struct Parsed {
    FreedIndexRead read;
    size_t cutAt = 0;         // the offset just after the last complete line (or the head): what follows it is an unfinished fragment
    bool headOk = false;
    bool tornHead = false;    // empty, or a strict prefix of the head: the very first write was cut off
    bool lastBad = false;     // the last complete line is not a record
};
Parsed parse(const std::string &text) {
    Parsed p;
    p.read.exists = true;
    const size_t headLen = sizeof(kHead) - 1;
    if (text.compare(0, headLen, kHead) != 0) {
        if (text.size() < headLen && std::string(kHead).compare(0, text.size(), text) == 0) {
            p.tornHead = true;
            p.read.readable = p.read.tornTail = true;  // read as an index with no lines; the next append rewrites its head
        }
        return p;
    }
    p.headOk = p.read.readable = true;
    p.cutAt = headLen;
    size_t at = headLen;
    while (at < text.size()) {
        const size_t nl = text.find('\n', at);
        if (nl == std::string::npos) break;  // an unfinished last line
        SpareLine l;
        if (decodeSpareLine(text.substr(at, nl - at), l)) {
            p.read.lines.push_back(std::move(l));
            p.lastBad = false;
        } else {
            ++p.read.damaged;  // a whole line that is not a record is damage, even the last one: only a fragment is a torn write
            p.lastBad = true;
        }
        p.cutAt = nl + 1;
        at = nl + 1;
    }
    p.read.tornTail = p.cutAt < text.size();
    return p;
}
bool slurp(const fs::path &file, std::string &text) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}
}  // namespace

FreedIndexRead readFreedIndex(const fs::path &file) {
    FreedIndexRead none;
    const FileFacts facts = fileFacts(file);
    if (facts.kind == FileFacts::Missing) return none;
    none.exists = true;
    std::string text;
    if (facts.kind != FileFacts::File || facts.size > kFreedIndexMaxBytes || !slurp(file, text)) return none;
    return parse(text).read;
}

Status appendFreedIndex(const fs::path &dataFolder, const DeviceId &id, const std::vector<SpareLine> &lines) {
    std::string add;
    for (const SpareLine &l : lines) {
        const std::string one = encodeSpareLine(l);
        if (one.empty()) return Status::error(Status::BadArgument, "a record of the freed-files index cannot be written");
        add += one;
    }
    const fs::path file = freedIndexPath(dataFolder, id);
    std::error_code ec;
    bool made = false;
    if (!fs::is_directory(freedFolder(dataFolder), ec)) {
        fs::create_directories(freedFolder(dataFolder), ec);
        if (ec) return Status::error(Status::IoError, "cannot make " + freedFolder(dataFolder).string());
        syncFolder(dataFolder);
    }
    std::string text;
    const FileFacts facts = fileFacts(file);
    if (facts.kind == FileFacts::Missing) {
        text = kHead;
        made = true;
    } else {
        if (facts.kind != FileFacts::File || facts.size > kFreedIndexMaxBytes || !slurp(file, text))
            return Status::error(Status::IoError, "cannot read " + file.string());
        const Parsed p = parse(text);
        if (p.tornHead) {  // the first write was cut off: nothing was ever recorded, so the head is written again
            fs::resize_file(file, 0, ec);
            if (ec || !syncFile(file)) return Status::error(Status::IoError, "cannot cut the torn head of " + file.string());
            made = true;
        } else {
            if (!p.headOk) return Status::error(Status::Corrupt, "the freed-files index is not an index: " + file.string());
            // A whole last line with a wrong checksum may be the newest record, damaged: it is never cut, and nothing is put after it.
            if (p.lastBad) return Status::error(Status::Corrupt, "the last record of the freed-files index is damaged; not adding to it: " + file.string());
            if (p.cutAt < text.size()) {  // cut off a torn tail, durably, before anything follows it
                fs::resize_file(file, p.cutAt, ec);
                if (ec || !syncFile(file)) return Status::error(Status::IoError, "cannot cut the torn end of " + file.string());
            }
        }
    }
    {
        std::ofstream out(file, std::ios::binary | std::ios::app);
        if (!out) return Status::error(Status::IoError, "cannot write " + file.string());
        if (made) out.write(kHead, std::streamsize(sizeof(kHead) - 1));
        out.write(add.data(), std::streamsize(add.size()));
        out.flush();
        if (!out) return Status::error(Status::IoError, "cannot write " + file.string());
    }
    if (!syncFile(file)) return Status::error(Status::IoError, "cannot flush " + file.string());
    if (made) syncFolder(freedFolder(dataFolder));
    return Status::good();
}

}  // namespace jd
