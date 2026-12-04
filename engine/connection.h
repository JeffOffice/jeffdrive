#pragma once
// How the connection to the storage service is protected: what was agreed (TLS version, key exchange group, cipher), the
// plain-words reading of it, and the place the last agreement is kept for the app.
// Nothing here opens a connection, and nothing asks the TLS library for anything: JeffDrive only records what was agreed.

#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace jd {

// What one https connection agreed. Any field the library does not say is empty ("not known").
struct ConnectionInfo {
    bool secure = false;     // false: plain http (only this computer, or when the person allowed it)
    std::string tlsVersion;  // as the library names it, e.g. "TLSv1.3"
    std::string group;       // the key exchange group, e.g. "X25519MLKEM768"
    std::string cipher;      // e.g. "TLS_AES_256_GCM_SHA384"
};

// Hybrid groups pair a classic exchange with a post-quantum one (ML-KEM, or its draft name Kyber): an eavesdropper must break both.
// Only the exact names in a short list count (compared without regard to case).
enum class GroupKind { Unknown, Classical, Hybrid };
GroupKind classifyGroup(const std::string &name);

// The facts a person is told, with nothing the library did not say.
struct ConnectionSummary {
    bool encrypted = false;
    std::string tlsVersion;         // "1.3", "1.2", or "" when not known
    bool quantumProtected = false;  // only with TLS 1.3 and a group known to be hybrid
};
ConnectionSummary summarize(const ConnectionInfo &info);

// Whether the TLS library libcurl reports (curl_version_info's ssl_version, e.g. "OpenSSL/3.5.9") is the OpenSSL this program is itself linked to
// (`linked`, e.g. "3.5.9"): the same major, minor, and patch number, no more and no less. Only then is libcurl's SSL pointer read as an
// OpenSSL object; with two copies, or another library, it is never touched and the connection says only that it is encrypted.
bool sameOpenSsl(const std::string &curlSslVersion, const std::string &linked);
// The OpenSSL this program runs with, as major.minor.patch (read at run time, not from the header); "" when not linked to one, or older than 3.0.
std::string linkedOpenSslVersion();

// The last agreement of one drive's connections, written by the HTTP client's workers and read by the app.
class ConnectionRecord {
public:
    void set(const ConnectionInfo &info);
    std::optional<ConnectionInfo> last() const;
    // `f` is called (from the thread that set it, outside the lock) whenever the record changes; it must only hand the news on. Null: none.
    // When this returns, no call of the old function is still running.
    void setOnChange(std::function<void()> f);
private:
    mutable std::mutex m_;
    std::mutex notify_;   // (held while the function runs, so it can be taken away safely)
    std::function<void()> onChange_;
    std::optional<ConnectionInfo> last_;
};

}  // namespace jd
