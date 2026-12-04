#pragma once
// How the connection to the storage service is protected: what was agreed (TLS version, key exchange group, cipher), the
// plain-words reading of it, the preferences the client asks for, and the place the last agreement is kept for the app.
// Nothing here opens a connection. A preference is only ever a preference: no answer from the library is an error.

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
enum class GroupKind { Unknown, Classical, Hybrid };
GroupKind classifyGroup(const std::string &name);

// The facts a person is told, with nothing the library did not say.
struct ConnectionSummary {
    bool encrypted = false;
    std::string tlsVersion;         // "1.3", "1.2", or "" when not known
    bool quantumProtected = false;  // only when the group is known to be hybrid
};
ConnectionSummary summarize(const ConnectionInfo &info);

// What to ask of the TLS library, given the name it reports (curl_version_info's ssl_version, e.g. "OpenSSL/3.5.9").
// Empty means "leave the library's own default alone".
struct TlsPreferences {
    std::string curves;        // key exchange groups, colon separated
    std::string tls13Ciphers;  // TLS 1.3 cipher suites, colon separated
};
TlsPreferences tlsPreferencesFor(const std::string &sslVersion);

// The last agreement of one drive's connections, written by the HTTP client's workers and read by the app.
class ConnectionRecord {
public:
    void set(const ConnectionInfo &info);
    std::optional<ConnectionInfo> last() const;
private:
    mutable std::mutex m_;
    std::optional<ConnectionInfo> last_;
};

}  // namespace jd
