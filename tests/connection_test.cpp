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

TEST(connection_quantum_claim_needs_tls_1_3_and_an_exact_hybrid_group) {
    // TLS 1.2 cannot carry a hybrid exchange: a record that says so is wrong, and nothing is claimed from it
    CHECK(!summarize(ConnectionInfo{true, "TLSv1.2", "X25519MLKEM768", "ECDHE-RSA-AES128-GCM-SHA256"}).quantumProtected);
    CHECK(!summarize(ConnectionInfo{true, "", "X25519MLKEM768", "TLS_AES_256_GCM_SHA384"}).quantumProtected);   // (version not known)
    CHECK(!summarize(ConnectionInfo{true, "TLSv1.3", "x25519mlkemANYTHING", "TLS_AES_256_GCM_SHA384"}).quantumProtected);
    CHECK(!summarize(ConnectionInfo{true, "TLSv1.3", "X25519MLKEM768 ", ""}).quantumProtected);   // (the whole name, nothing around it)
    CHECK(!summarize(ConnectionInfo{true, "TLSv1.3", "secp256r1kyber", ""}).quantumProtected);
    for (const char *g : {"X25519MLKEM768", "SecP256r1MLKEM768", "SecP384r1MLKEM1024", "X25519Kyber768Draft00", "x25519mlkem768", "SECP384R1MLKEM1024"})
        CHECK(summarize(ConnectionInfo{true, "TLSv1.3", g, "TLS_AES_256_GCM_SHA384"}).quantumProtected);
    CHECK(classifyGroup("x25519mlkemANYTHING") == GroupKind::Unknown);
    CHECK(classifyGroup("secp256r1kyber") == GroupKind::Unknown);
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
