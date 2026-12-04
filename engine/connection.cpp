#include "connection.h"

#include <algorithm>
#include <cctype>
#ifdef JD_TLS_OPENSSL
#include <openssl/crypto.h>
#endif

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
    // Only names known to be a classic exchange paired with ML-KEM (or Kyber, its draft name), whole and exact: a new or odd name claims nothing.
    for (const char *hybrid : {"x25519mlkem768", "secp256r1mlkem768", "secp384r1mlkem1024", "x25519kyber768draft00"})
        if (n == hybrid) return GroupKind::Hybrid;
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
    s.quantumProtected = s.tlsVersion == "1.3" && classifyGroup(info.group) == GroupKind::Hybrid;   // (TLS 1.2 has no hybrid exchange)
    return s;
}

bool sameOpenSsl(const std::string &curlSslVersion, const std::string &linked) {
    static const std::string prefix = "OpenSSL/";
    if (linked.empty() || curlSslVersion.compare(0, prefix.size(), prefix) != 0) return false;
    size_t i = prefix.size();
    std::string numbers;
    for (int part = 0; part < 3; ++part) {
        const size_t from = i;
        while (i < curlSslVersion.size() && std::isdigit(static_cast<unsigned char>(curlSslVersion[i]))) ++i;
        if (i == from) return false;
        if (part) numbers += '.';
        numbers += curlSslVersion.substr(from, i - from);
        if (part < 2) {
            if (i >= curlSslVersion.size() || curlSslVersion[i] != '.') return false;
            ++i;
        }
    }
    if (i < curlSslVersion.size() && curlSslVersion[i] != '-' && curlSslVersion[i] != ' ') return false;   // (not "3.5.9a", not "3.5.90")
    return numbers == linked;
}

std::string linkedOpenSslVersion() {
#ifdef JD_TLS_OPENSSL
    const unsigned long n = OpenSSL_version_num();
    if (n < 0x30000000UL) return std::string();
    return std::to_string((n >> 28) & 0xF) + "." + std::to_string((n >> 20) & 0xFF) + "." + std::to_string((n >> 4) & 0xFFFF);
#else
    return std::string();
#endif
}

void ConnectionRecord::set(const ConnectionInfo &info) {
    bool changed;
    {
        std::lock_guard<std::mutex> g(m_);
        changed = !last_ || last_->secure != info.secure || last_->tlsVersion != info.tlsVersion || last_->group != info.group || last_->cipher != info.cipher;
        last_ = info;
    }
    if (!changed) return;
    std::lock_guard<std::mutex> g(notify_);
    if (onChange_) onChange_();
}

void ConnectionRecord::setOnChange(std::function<void()> f) {
    std::lock_guard<std::mutex> g(notify_);
    onChange_ = std::move(f);
}

std::optional<ConnectionInfo> ConnectionRecord::last() const {
    std::lock_guard<std::mutex> g(m_);
    return last_;
}

}  // namespace jd
