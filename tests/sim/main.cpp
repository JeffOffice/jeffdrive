// drivesim: one run of the random simulation (see sim.h). Prints one summary
// line; on a failure prints the seed, step, check, path, and the last steps,
// and exits with 1. Usage:
//   drivesim [--seed N] [--steps N] [--devices 2..5] [--check-every N]
//            [--dir PATH] [--trace] [--durable] [--no-kind-swaps] [--skip CHECK]... [--no-fault unknown|listing|quiet-edit|rot|junk|moved|plain-plant|flip|cache-rot|checkpoint-rot|roster|leave-out]...
//            [--encrypted | --plain] [--restore-heavy] [--folder-choice] [--no-stamp] [--state-loss] [--print-hash] [--print-exempt] [--retention [--pretend-delete [--no-writer-stub]]]
//            [--plant vanish|journal|same|state|history|pieces|temp|quiet|join|secrecy|restore|no-lost-delete|no-stale-put|off-is-today|settings|same-online|state-online|state-online-list|join-online|quiet-online|temp-online|off-means-off|off-fetch|records-lost|records-lost-back]
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "sim.h"

int main(int argc, char **argv) {
    jdsim::Options o;
    for (int i = 1; i < argc; ++i) {
        auto value = [&](const char *name) -> const char * {
            if (std::strcmp(argv[i], name) != 0) return nullptr;
            if (i + 1 >= argc) {
                std::fprintf(stderr, "drivesim: %s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (const char *v = value("--seed")) o.seed = std::strtoull(v, nullptr, 10);
        else if (const char *v2 = value("--steps")) o.steps = std::strtoull(v2, nullptr, 10);
        else if (const char *v3 = value("--devices")) o.devices = std::atoi(v3);
        else if (const char *v4 = value("--check-every")) o.checkEvery = std::strtoull(v4, nullptr, 10);
        else if (const char *v5 = value("--dir")) o.dir = v5;
        else if (const char *v6 = value("--skip")) o.skip.insert(v6);
        else if (const char *v7 = value("--no-fault")) o.off.insert(v7);
        else if (const char *v8 = value("--plant")) o.plant = v8;
        else if (!std::strcmp(argv[i], "--encrypted")) o.crypt = jdsim::Options::Crypt::Encrypted;
        else if (!std::strcmp(argv[i], "--plain")) o.crypt = jdsim::Options::Crypt::Plain;
        else if (!std::strcmp(argv[i], "--restore-heavy")) o.restoreHeavy = true;
        else if (!std::strcmp(argv[i], "--folder-choice")) o.folderChoice = true;
        else if (!std::strcmp(argv[i], "--state-loss")) o.stateLoss = true;
        else if (!std::strcmp(argv[i], "--print-hash")) o.printHash = true;
        else if (!std::strcmp(argv[i], "--retention")) o.retention = true;
        else if (!std::strcmp(argv[i], "--pretend-delete")) o.pretendDelete = true;
        else if (!std::strcmp(argv[i], "--no-writer-stub")) o.noWriterStub = true;
        else if (!std::strcmp(argv[i], "--print-exempt")) o.printExempt = true;
        else if (!std::strcmp(argv[i], "--trace")) o.trace = true;
        else if (!std::strcmp(argv[i], "--durable")) o.durable = true;
        else if (!std::strcmp(argv[i], "--no-stamp")) o.noStamp = true;
        else if (!std::strcmp(argv[i], "--kind-swaps")) o.kindSwaps = true;  // the default; kept for old scripts
        else if (!std::strcmp(argv[i], "--no-kind-swaps")) o.kindSwaps = false;
        else {
            std::fprintf(stderr, "drivesim: unknown option %s\n", argv[i]);
            return 2;
        }
    }
    if (o.pretendDelete && !o.retention) {
        std::fprintf(stderr, "drivesim: --pretend-delete needs --retention (there is no cleaner without it)\n");
        return 2;
    }
    if (!o.plant.empty()) {
        bool known = false;
        for (const char *n : {"vanish", "journal", "same", "state", "history", "pieces", "temp", "quiet", "join", "secrecy", "restore", "restore-shadow", "restore-hold", "no-lost-delete", "no-lost-piece-head", "no-lost-piece-version", "no-lost-piece-plan", "no-lost-piece-jump", "no-lost-piece-hold", "no-lost-piece-holdorder", "no-lost-piece-settle", "no-lost-piece-policy", "no-lost-piece-copy", "no-lost-piece-sweep", "no-stale-put", "off-is-today", "settings", "settings-order", "settings-policy-lost", "settings-policy-silent", "settings-rule", "same-online", "state-online", "state-online-list", "join-online", "quiet-online", "temp-online", "off-means-off", "off-fetch", "records-lost", "records-lost-back", "hydrate-all", "hydrate-all-missing", "rename-followed", "rename-no-false-pair", "own-rename-keeps", "move-online"}) known = known || o.plant == n;
        if (!known) {
            std::fprintf(stderr, "drivesim: unknown plant %s\n", o.plant.c_str());
            return 2;
        }
    }
    if (o.dir.empty()) o.dir = std::filesystem::path("build") / "sim" / std::to_string(o.seed);  // build/ is not tracked; the same place sim.sh uses (the file system changes how directories list, so a replay must use it too)
    jdsim::RunResult r = jdsim::run(o);
    if (!r.ok) std::printf("%s\n", r.report.c_str());
    std::printf("%s\n", r.summary.c_str());
    if (!o.plant.empty()) std::printf("plant %s: %s\n", o.plant.c_str(), r.plantNote.c_str());
    if (o.printExempt) {
        std::printf("exempt-puts %llu\n", (unsigned long long)r.exemptPuts);
        std::printf("exempt-hidden-puts %llu\n", (unsigned long long)r.exemptHiddenPuts);
        std::printf("exempt-unreadable-own-puts %llu\n", (unsigned long long)r.exemptUnreadableOwnPuts);
    }
    if (o.printHash) std::printf("state %s\n%s\n", r.stateHash.c_str(), r.holds.c_str());
    return r.ok ? 0 : 1;
}
