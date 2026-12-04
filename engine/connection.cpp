#include "connection.h"

#include <algorithm>
#include <cctype>

namespace jd {

namespace {

std::string lower(const std::string &s) {
    std::string o;
    for (char c : s) o += char(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

}  // namespace

GroupKind classifyGroup(const std::string &name) {
    const std::string n = lower(name);
    if (n.empty()) return GroupKind::Unknown;
    // A hybrid names both halves: a classic curve first, then the post-quantum method (ML-KEM, or Kyber, its draft name) with its size.
    for (const char *classic : {"x25519", "secp256r1", "secp384r1"}) {
        const std::string c = classic;
        if (n.compare(0, c.size(), c) != 0) continue;
        const std::string rest = n.substr(c.size());
        if (rest.compare(0, 5, "mlkem") == 0 || rest.compare(0, 5, "kyber") == 0) return GroupKind::Hybrid;
    }
    for (const char *known : {"x25519", "x448", "secp256r1", "secp384r1", "secp521r1", "prime256v1", "p-256", "p-384", "p-521", "ffdhe2048", "ffdhe3072", "ffdhe4096",
                              "ffdhe6144", "ffdhe8192"})
        if (n == known) return GroupKind::Classical;
    return GroupKind::Unknown;
}

ConnectionSummary summarize(const ConnectionInfo &info) {
    ConnectionSummary s;
    s.encrypted = info.secure;
    if (!info.secure) return s;
    if (info.tlsVersion == "TLSv1.3") s.tlsVersion = "1.3";
    else if (info.tlsVersion == "TLSv1.2") s.tlsVersion = "1.2";
    s.quantumProtected = classifyGroup(info.group) == GroupKind::Hybrid;
    return s;
}

void ConnectionRecord::set(const ConnectionInfo &info) {
    std::lock_guard<std::mutex> g(m_);
    last_ = info;
}

std::optional<ConnectionInfo> ConnectionRecord::last() const {
    std::lock_guard<std::mutex> g(m_);
    return last_;
}

}  // namespace jd
