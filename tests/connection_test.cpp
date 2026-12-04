#include "check.h"
#include "connection.h"

#include <thread>

using namespace jd;

TEST(connection_hybrid_groups_count_as_protected_against_quantum_computers) {
    CHECK(classifyGroup("X25519MLKEM768") == GroupKind::Hybrid);
    CHECK(classifyGroup("SecP256r1MLKEM768") == GroupKind::Hybrid);
    CHECK(classifyGroup("SecP384r1MLKEM1024") == GroupKind::Hybrid);
    CHECK(classifyGroup("X25519Kyber768Draft00") == GroupKind::Hybrid);   // the older name
    CHECK(classifyGroup("x25519mlkem768") == GroupKind::Hybrid);          // (libraries differ in case)
}

TEST(connection_classic_and_unknown_groups_claim_nothing) {
    for (const char *g : {"X25519", "secp256r1", "prime256v1", "P-384", "x448", "ffdhe2048"}) CHECK(classifyGroup(g) == GroupKind::Classical);
    CHECK(classifyGroup("") == GroupKind::Unknown);
    CHECK(classifyGroup("something-new") == GroupKind::Unknown);
    CHECK(classifyGroup("MLKEM") == GroupKind::Unknown);   // a bare word is not a known hybrid
}

TEST(connection_summary_says_only_what_is_known) {
    ConnectionInfo hybrid{true, "TLSv1.3", "X25519MLKEM768", "TLS_AES_256_GCM_SHA384"};
    ConnectionSummary s = summarize(hybrid);
    CHECK(s.encrypted);
    CHECK_EQ(s.tlsVersion, std::string("1.3"));
    CHECK(s.quantumProtected);
    ConnectionInfo classic{true, "TLSv1.2", "X25519", "ECDHE-RSA-AES128-GCM-SHA256"};
    s = summarize(classic);
    CHECK(s.encrypted);
    CHECK_EQ(s.tlsVersion, std::string("1.2"));
    CHECK(!s.quantumProtected);
    ConnectionInfo unknown{true, "", "", ""};   // a library that tells nothing
    s = summarize(unknown);
    CHECK(s.encrypted);
    CHECK_EQ(s.tlsVersion, std::string());
    CHECK(!s.quantumProtected);
    ConnectionInfo oddVersion{true, "SSLv3", "", ""};   // not a name this reads: not repeated
    CHECK_EQ(summarize(oddVersion).tlsVersion, std::string());
    ConnectionInfo plain{false, "", "", ""};
    CHECK(!summarize(plain).encrypted);
    CHECK(!summarize(ConnectionInfo{false, "TLSv1.3", "X25519MLKEM768", ""}).quantumProtected);   // (a plain connection is never called protected)
}

TEST(connection_preferences_are_asked_only_of_a_library_that_can_answer) {
    const TlsPreferences modern = tlsPreferencesFor("OpenSSL/3.5.9");
    CHECK(modern.curves.empty());   // (this version already offers the hybrid group first: nothing to narrow)
    CHECK(modern.tls13Ciphers.find("TLS_AES_256_GCM_SHA384") == 0);
    CHECK(modern.tls13Ciphers.find("TLS_CHACHA20_POLY1305_SHA256") != std::string::npos);
    CHECK(modern.tls13Ciphers.find("TLS_AES_128_GCM_SHA256") != std::string::npos);   // (kept last, so a service that wants it still connects)
    // the same list for every OpenSSL, old or new; never a curve list (an unknown group is a hard failure there)
    for (const char *v : {"OpenSSL/3.0.13", "OpenSSL/1.1.1w", "OpenSSL/3.6.0", "OpenSSL/4.0.0"}) {
        CHECK(tlsPreferencesFor(v).curves.empty());
        CHECK(!tlsPreferencesFor(v).tls13Ciphers.empty());
    }
    // a library that does not take these options is left alone
    for (const char *v : {"Schannel", "", "SecureTransport", "mbedTLS/3.6.0", "LibreSSL/3.9.0", "BoringSSL"}) {
        CHECK(tlsPreferencesFor(v).curves.empty());
        CHECK(tlsPreferencesFor(v).tls13Ciphers.empty());
    }
}

TEST(connection_record_holds_the_last_agreement_and_none_before) {
    ConnectionRecord r;
    CHECK(!r.last().has_value());
    r.set(ConnectionInfo{true, "TLSv1.2", "X25519", "A"});
    r.set(ConnectionInfo{true, "TLSv1.3", "X25519MLKEM768", "B"});
    CHECK(r.last().has_value());
    CHECK_EQ(r.last()->cipher, std::string("B"));
    std::thread t([&] { for (int i = 0; i < 100; ++i) r.set(ConnectionInfo{true, "TLSv1.3", "", "C"}); });
    for (int i = 0; i < 100; ++i) (void)r.last();
    t.join();
    CHECK_EQ(r.last()->cipher, std::string("C"));
}
