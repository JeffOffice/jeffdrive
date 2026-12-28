// The random simulation: 2 to 5 pretend computers share one in-memory
// bucket and are driven through random steps (the user adds, changes,
// renames, moves, and deletes files; computers go offline, come back, lose
// the connection in the middle of a request, or lose power at a chosen point
// and start again on the same folders). From time to time everything is
// brought back and settled, and a list of promises is checked (see sim.cpp).
// One run is one seed; everything random comes from it, so a failure can be
// played again with the same seed.
//
// This is the first line of the version 1 bar: every run ends with all
// computers holding the same files, and every version that ever finished
// saving is in the folder or in history.
#pragma once
#include <cstdint>
#include <filesystem>
#include <set>
#include <vector>
#include <string>

namespace jdsim {

struct Options {
    uint64_t seed = 1;
    uint64_t steps = 1000;
    int devices = 3;            // 2 to 5
    uint64_t checkEvery = 1000;  // settle and check this often, and at the end
    std::filesystem::path dir;   // the computers' folders go under here
    bool trace = false;          // print every step as it happens
    // Real fsync calls cost time and the simulation never loses unflushed
    // writes (it models a power cut by destroying the Device), so they are
    // off unless this is set.
    bool durable = false;
    // Leaves out the stamp object every computer writes at open (the sim's store swallows the put): the run is then comparable, hash for hash,
    // with one from a build that has no stamp.
    bool noStamp = false;
    // Folder-by-file swaps: with this on, a name is sometimes a file, sometimes
    // a folder, and the user replaces one by the other. Two computers that do
    // this at once leave a file and files under it in the drive; the state
    // settles it (docs/format.md, "A file under a file's name"). Off: file
    // names and folder names are disjoint.
    bool kindSwaps = true;
    // Names of checks to leave out (for a seed that waits for a rule decision):
    // settle, same, state, history, pieces, temp, quiet, join, pull-keeps, no-lost-delete, no-stale-put, no-comeback, no-lost-piece (off-is-today and settings are not left out by name; skipping same, state, temp, quiet, or join skips their online arms too).
    std::set<std::string> skip;
    // Whether the drive is encrypted. Auto: the seed decides (about half are). Every computer of
    // a seed shares one key made from the seed. Encrypted seeds also run the faults moved,
    // plain-plant, and flip, and a check that no object of the bucket holds a file or computer name.
    enum class Crypt { Auto, Plain, Encrypted };
    Crypt crypt = Crypt::Auto;
    // A dedicated run of the restore step (about 30 times as often as the default mix; the default weights, and so the
    // request ledger caps, do not change).
    bool restoreHeavy = false;
    // The fault step state-loss, and one computer in about two of three seeds that keeps no executable flag (as a computer on Windows):
    // a computer loses its snapshot and state while its files stay (about 10 steps in 1000), and the promise no-comeback judges what it
    // does with files the drive deleted meanwhile. Off by default and drawing nothing then, so every other run is what it was.
    bool stateLoss = false;
    // Also compute RunResult::stateHash (it only reads; no step or random choice changes).
    bool printHash = false;
    // Also print, on a line of its own, how many puts the no-stale-put check let pass as a repeat of the drive's file (RunResult::exemptPuts).
    bool printExempt = false;
    // Online-only files: every second computer (the 2nd, 4th) is made one that may choose folders (Device::Options::folderChoice): it is
    // asked the setup question before its first pull, and some of its steps set its folder policy, damage the policy file, or start its
    // program again with the option off. Off: every computer is off and nothing of this exists, so a run is what it was before.
    bool folderChoice = false;
    // Retention cleanup (docs/design retention, R11; slice F): the simulator models time. A service clock (LastModified of every object, and the
    // Date header, which can differ from it and jump), a clock of each computer (one up to a year off), jumps of days, a policy that changes
    // mid-run, a computer off past the wait, and a cleaner step that gathers and calls plan() and only RECORDS what it would remove. The check
    // no-lost-piece runs at every settle (see checkNoLostPiece in sim.cpp). Off: none of this exists, no draw is taken, and a run is what it was.
    bool retention = false;
    // Only with retention: the engine's REAL cleaner and trash sweep (engine/cleaner.h: intent, 7-day wait, re-plan, last looks, copy to trash/, remove,
    // then the 14-day sweep) run on the simulated bucket at the simulated clocks, and every removal under packs/ or trash/ goes through SimStore::remove,
    // which judges it with no-lost-piece. Hooks of the cleaner let a computer die, another computer's cleaner step, or a restore take a hold between
    // its steps; at the hooks of a computer's publish a cleaner may take a step too. The name is old (the cleaner once only pretended) and stays.
    bool pretendDelete = false;
    // With pretendDelete: leave out the stand-in for the writer's half (see writerStub in sim.cpp), so that a put which reuses a piece of a pack the
    // cleaner has removed (the engine's piece index never forgets a pack) is found as the loss it is. Until slice D builds that half, such runs fail.
    bool noWriterStub = false;
    // Planted fault (a test of the checks, not of the engine): one edit to a disk or to the bucket, after the last settle and
    // just before the named check of the final check (restore: inside the first restore step that gets as far as the comparison).
    // That check must then fail with its own message. Empty: nothing is planted and the run is what it was without the option.
    // Names: vanish, journal, same, state, history, pieces, temp, quiet, join, secrecy (encrypted drives only), restore, restore-shadow (a restore to a moment whose state holds a copy name made by the shadow rule: a restored file is taken away), restore-hold (a restore killed while it removed the folder's only file, then refused as "folder is empty": the plant puts the file back, so the refusal is false and must fail), no-lost-delete, no-stale-put, no-lost-piece-head (with retention: the pack of a head's only copy of a piece is removed from the bucket), no-lost-piece-version (the pack that is the only copy of pieces that only a version inside its retention needs), no-lost-piece-hold, no-lost-piece-holdorder, no-lost-piece-settle, no-lost-piece-policy, no-lost-piece-copy, no-lost-piece-sweep (each turns off ONE rule of the engine's real cleaner or sweep, and turns on retention, pretendDelete and noWriterStub: the holds are not listed again after the gather; the holds are read after the journals and a held version no batch shows is dropped; the cleaner does not settle its own computer's writer state; the 24-hour wait after a policy; a pack is removed with no copy in trash/; the sweep does not restore a pack that holds a live piece with no readable copy in packs/. Not a final-check edit: the run must FAIL in no-lost-piece within 600 seeds, see tools/sim_plant.sh), no-lost-piece-plan (not a fault: on the quiet drive of the final check the cleaner is taken through its steps with the clock moved on, and what plan() chose is removed; the check must still pass, and a failure is a finding about plan()), off-is-today, settings (this one turns folderChoice on: a lowered pin), and its other parts settings-order, settings-policy-lost, settings-policy-silent, settings-rule (all fail in check settings), and for online-only files (each turns folderChoice on): same-online, state-online, state-online-list (a file put on the disk of a computer that keeps it online-only), join-online, quiet-online, temp-online, off-means-off, rename-followed (7a: the model's policy of a computer that followed a rename gains a rule), rename-no-false-pair (8: a policy write no rename explains), own-rename-keeps (7b: the model's policy of a computer that renamed a folder itself gains a rule), move-online (the same for a computer that renamed an online-only folder on the drive), off-fetch (a piece of a file in an off folder read from storage and not placed: only the request-log half of off-means-off sees it).
    std::string plant;
    // Names of fault steps to leave out (all are on by default; each is rare):
    //   unknown    the system will not say what a path is, for a few network steps
    //   listing    a folder's listing breaks off part way
    //   quiet-edit a file is changed in place, keeping its size and modification time
    //   rot        bytes in the data area of a stored pack change; at the next check every
    //              computer runs verify() first. A rotted piece that no computer still holds
    //              is allowed to stay lost (see checkRot in sim.cpp)
    //   junk       an object in a journal folder that belongs to no computer
    //   cache-rot  a computer is stopped and a file of its local journal cache or pack index is
    //              damaged or removed; it starts again at its next step and must read what it lost
    //              from the bucket
    //   checkpoint-rot a checkpoint in the bucket is damaged, removed, copied to another name, or forged
    //              (the wrong kind for the drive, huge counts, or ahead of a journal); every computer that
    //              joins must skip it, and end with the view of one that reads every journal
    //   roster     a roster entry is lost, damaged, cut short, names a computer that is not there, or is read stale
    //   leave-out  not a fault: now and then a computer's Leave Out list changes while its program runs (about 6 steps in 1000).
    //              A name on a computer's list is never uploaded from it, never brought to it, never changed, moved, or removed
    //              there by a sync, pull, or restore, and deletes nothing in the drive; a restore of such a name is refused.
    //              The checks that compare computers leave each computer's own left-out names out.
    // Encrypted drives only:
    //   moved      a sealed batch of a computer is copied into the journal folder of another
    //              computer; no computer may apply it
    //   plain-plant an unsealed, well-formed batch that deletes a real current file is put in a
    //              journal folder; no computer may apply it
    //   flip       one bit changes in a sealed journal batch (put back at the next check) or in
    //              a sealed pack's index (handled like rot)
    std::set<std::string> off;
    // The disk folds case, so q.dat and Q.dat are one file (Windows, macOS). Auto: asked of the disk. On such a disk the pool
    // holds no pair of names that differ only in case, because the sim would write one name and the drive hear the other.
    enum class FoldsCase { Auto, No, Yes };
    FoldsCase foldsCase = FoldsCase::Auto;
};

struct RunResult {
    bool ok = true;
    std::string report;   // on failure: the seed, step, check, path, and the last steps
    std::string summary;  // one line of what the run did
    uint64_t steps = 0;
    uint64_t exemptHiddenPuts = 0;  // puts that clause (iii) let pass for the second exemption: no readable record mentions the name, and the deletion or newer version sits in a record that could not be read
    uint64_t exemptUnreadableOwnPuts = 0;  // puts that clause (iii) let pass only because the last arrival there was the computer's own put in an unreadable record
    uint64_t exemptPuts = 0;  // puts that clause (iii) of no-stale-put let pass: the drive's file at the path had the put's bytes and flag
    std::string stateHash;  // with Options::printHash: 16 hex digits over the final bucket and every computer's folder
    std::string holds;      // with Options::printHash: how often a folder was held (empty folder), published held, and Delete All was chosen; not hashed
    std::vector<std::string> names;  // every name in the pool of file and folder names
    std::string plantNote;           // with Options::plant: "applied", "no target (why)", or "not reached (why)"; empty otherwise
};

RunResult run(const Options &options);

// A check of the second no-stale-put exemption on small journals made inside; "" when it behaves, else what was wrong.
std::string selfTestHiddenExemption();

}  // namespace jdsim
