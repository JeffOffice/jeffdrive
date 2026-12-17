// The folder policy (engine/folderpolicy.h): the rule of a path, the bytes of state/policy, and what is refused.
#include <string>
#include "check.h"
#include "fingerprint.h"
#include "folderpolicy.h"

using namespace jd;

namespace {
Bytes bytesOf(const std::string &s) { return Bytes(s.begin(), s.end()); }
std::string textOf(const Bytes &b) { return std::string(b.begin(), b.end()); }

// The file as an independent tool writes it: the body, then the SHA-256 (sha256sum of the body) in the last line.
const char kChooseBody[] = "JDPOLICY 1\ndefault off\nkeep Documents\nkeep Photos/2026\noff Photos/2026/raw\n";
const char kChooseHash[] = "f5485a8ed72e4bb77080c4b7d97a646b059554d86d44b37df5dd06209eeb536c";
const char kKeepBody[] = "JDPOLICY 1\ndefault keep\n";
const char kKeepHash[] = "bfb3ba236cb4fe0b582a28ccaa2ea39aad63bd65b7935f9edb308c4b0670b0b7";

FolderPolicy choosePolicy() {
    FolderPolicy p;
    p.defaultRule = FolderRule::Off;
    p.byFolder["Documents"] = FolderRule::Keep;
    p.byFolder["Photos/2026"] = FolderRule::Keep;
    p.byFolder["Photos/2026/raw"] = FolderRule::Off;
    return p;
}
}  // namespace

TEST(folderpolicy_golden_bytes_for_keep_everything_and_for_a_choice) {
    CHECK_EQ(textOf(FolderPolicy::keepEverything().encode()), std::string(kKeepBody) + "sha256 " + kKeepHash + "\n");
    CHECK_EQ(textOf(choosePolicy().encode()), std::string(kChooseBody) + "sha256 " + kChooseHash + "\n");
    FolderPolicy back;
    CHECK(FolderPolicy::decode(choosePolicy().encode(), back));
    CHECK(back == choosePolicy());
    FolderPolicy kept;
    CHECK(FolderPolicy::decode(FolderPolicy::keepEverything().encode(), kept));
    CHECK(kept.defaultRule == FolderRule::Keep && kept.byFolder.empty());
}

TEST(folderpolicy_the_longest_folder_rule_at_a_slash_boundary_wins) {
    const FolderPolicy p = choosePolicy();
    CHECK(p.ruleFor("Documents/a.txt") == FolderRule::Keep);
    CHECK(p.ruleFor("Documents/sub/deep/a.txt") == FolderRule::Keep);
    CHECK(p.ruleFor("Photos/2026/a.jpg") == FolderRule::Keep);
    CHECK(p.ruleFor("Photos/2026/raw/a.cr2") == FolderRule::Off);  // the longer rule beats the one above it
    CHECK(p.ruleFor("Photos/2026/raw/x/y/a.cr2") == FolderRule::Off);
    CHECK(p.ruleFor("Photos/2025/a.jpg") == FolderRule::Off);       // the default
    CHECK(p.ruleFor("Photos/a.jpg") == FolderRule::Off);
    CHECK(p.ruleFor("Documents2/a.txt") == FolderRule::Off);         // "Documents" is a name, not a prefix of "Documents2"
    CHECK(p.ruleFor("Photos/2026x/a.jpg") == FolderRule::Off);
    CHECK(p.ruleFor("top.txt") == FolderRule::Off);                  // no folder: the default
    // A file named like a rule's folder is covered by the folders above it, not by that rule; the folder itself is.
    CHECK(p.ruleFor("Documents") == FolderRule::Off);
    CHECK(p.ruleFor("Documents", true) == FolderRule::Keep);
    CHECK(p.ruleFor("Photos/2026/raw", true) == FolderRule::Off);
    CHECK(p.ruleFor("Photos/2026", true) == FolderRule::Keep);
    FolderPolicy keep;
    keep.byFolder["Big"] = FolderRule::Off;
    CHECK(keep.ruleFor("Big/a") == FolderRule::Off);
    CHECK(keep.ruleFor("Small/a") == FolderRule::Keep);
}

TEST(folderpolicy_chooseFolders_is_default_off_with_the_folders_kept) {
    const FolderPolicy p = FolderPolicy::chooseFolders({"A", "B/C"});
    CHECK(p.defaultRule == FolderRule::Off);
    CHECK(p.ruleFor("A/x") == FolderRule::Keep && p.ruleFor("B/C/x") == FolderRule::Keep && p.ruleFor("B/x") == FolderRule::Off);
}

TEST(folderpolicy_every_single_bit_change_makes_the_file_no_policy) {
    const Bytes good = choosePolicy().encode();
    FolderPolicy sink;
    CHECK(FolderPolicy::decode(good, sink));
    for (size_t i = 0; i < good.size(); ++i)
        for (int bit = 0; bit < 8; ++bit) {
            Bytes x = good;
            x[i] ^= uint8_t(1 << bit);
            FolderPolicy out = FolderPolicy::keepEverything();
            if (FolderPolicy::decode(x, out)) {
                CHECK(false);
                return;
            }
            CHECK(out == FolderPolicy::keepEverything());  // refused: untouched
        }
    for (size_t len = 0; len < good.size(); ++len) {  // every cut-short file
        FolderPolicy out;
        CHECK(!FolderPolicy::decode(Bytes(good.begin(), good.begin() + std::ptrdiff_t(len)), out));
    }
    Bytes more = good;
    more.push_back('\n');
    FolderPolicy out;
    CHECK(!FolderPolicy::decode(more, out));
}

TEST(folderpolicy_a_file_a_program_would_not_write_is_refused_even_with_a_right_checksum) {
    // The checksum is right in each (made here from the body): only the shape of the body is wrong.
    auto signedFile = [](const std::string &body) {
        const Fingerprint f = fingerprint(reinterpret_cast<const uint8_t *>(body.data()), body.size());
        return bytesOf(body + "sha256 " + toHex(f) + "\n");
    };
    FolderPolicy sink;
    CHECK(FolderPolicy::decode(signedFile("JDPOLICY 1\ndefault keep\nkeep A\nkeep B\n"), sink));  // the shape is otherwise fine
    const char *bad[] = {
        "JDPOLICY 1\ndefault keep\nkeep B\nkeep A\n",        // out of order
        "JDPOLICY 1\ndefault keep\nkeep A\nkeep A\n",        // a folder twice
        "JDPOLICY 1\ndefault keep\nkeep A\noff A\n",         // a folder with two rules
        "JDPOLICY 1\ndefault keep\nkeep /A\n",               // a leading slash
        "JDPOLICY 1\ndefault keep\nkeep A/\n",               // a trailing slash
        "JDPOLICY 1\ndefault keep\nkeep A/../B\n",           // a dot dot part
        "JDPOLICY 1\ndefault keep\nkeep A//B\n",             // an empty part
        "JDPOLICY 1\ndefault keep\nkeep \n",                 // no folder
        "JDPOLICY 1\ndefault keep\nmaybe A\n",               // an unknown rule word
        "JDPOLICY 1\nkeep A\n",                              // no default line
        "JDPOLICY 1\ndefault keep\ndefault off\n",           // two default lines
        "JDPOLICY 1\ndefault maybe\n",                       // an unknown default
        "JDPOLICY 2\ndefault keep\n",                        // another version
        "JDPOLICY 1\ndefault keep\nkeep A\tB\n",            // a control character in a folder
        "default keep\n",                                     // no head
    };
    for (const char *b : bad) {
        FolderPolicy out;
        CHECK(!FolderPolicy::decode(signedFile(b), out));
    }
    // A last line that is not the checksum, two checksum lines, and a line after it.
    const std::string body = "JDPOLICY 1\ndefault keep\n";
    const Fingerprint f = fingerprint(reinterpret_cast<const uint8_t *>(body.data()), body.size());
    FolderPolicy out;
    CHECK(!FolderPolicy::decode(bytesOf(body), out));
    CHECK(!FolderPolicy::decode(bytesOf(body + "sha256 " + toHex(f) + "\nkeep A\n"), out));
    CHECK(!FolderPolicy::decode(bytesOf(body + "sha256 " + toHex(f) + "\nsha256 " + toHex(f) + "\n"), out));
    CHECK(!FolderPolicy::decode(Bytes(), out));
}

TEST(folderpolicy_a_policy_that_is_not_valid_writes_no_bytes) {
    FolderPolicy p;
    p.byFolder["/bad"] = FolderRule::Off;
    CHECK(!p.valid());
    CHECK(p.encode().empty());
    FolderPolicy q;
    for (size_t i = 0; i <= kPolicyMaxRules; ++i) q.byFolder["f" + std::to_string(i)] = FolderRule::Off;
    CHECK(!q.valid());  // one over the limit
    CHECK(q.encode().empty());
    q.byFolder.erase("f0");
    CHECK(q.valid());
    FolderPolicy back;
    CHECK(FolderPolicy::decode(q.encode(), back));
    CHECK_EQ(back.byFolder.size(), kPolicyMaxRules);
}
