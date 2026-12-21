// The cleanup PLAN of old versions (docs/design.md "Cleaning up"; the retention amendments R1 to R3, R5, R9). plan() is a pure
// function of what was read from the bucket (PlanInput): it returns Refused, with the reason, or a Plan that carries its proof.
// It reads no bucket, writes nothing, and nothing in this build acts on a Plan: no code path removes an object, copies one to
// the holding area, or writes an intent. A later slice adds the one function that does, and it takes a Plan.
//
// What is live (never removable), R1: a piece is live if a readable batch names it as
//   1. a head of any path (a put or delete that no counted version supersedes: visible, conflict copy, kept copy, hidden, dropped);
//   2. a version V that is not old: V is old only when EVERY counted version that replaced it was replaced longer ago than
//      the effective retention plus 7 days (the age of a replacement is the service's LastModified of the journal object holding
//      it; a replacement with no known time is young). The setting Forever makes every version live;
//   3. a version named by a restore or export hold that is fresh (not renewed for 24 hours of service time: stale, ignored).
// A pack is in a Plan only if it holds ZERO live pieces (a pack with one live piece is never in it, and copies are not counted),
// has a readable index, is announced by a readable batch (a pack no batch names stays for ever), is not named by this computer's
// gc-pending, has a known LastModified, and is not among the newest kNewestPacksKept packs by LastModified.
//
// What it refuses (R2, R5, R10): a damaged or unknown-version batch, a gap, an unknown key number, a computer whose journal cannot
// be read to its end (the drive is PAUSED; a retired computer, O4, is not waited for); unreadable policy/, gc/ or roster/; a service
// time that is missing, over an hour from the local clock, earlier than any LastModified seen, or earlier than the newest intent; a
// computer that is not stamped (protocol.h; a computer in the roster with no stamp counts as not stamped); a bucket whose
// list-after-write consistency is not proven; a fresh hold (until holds can be read); a sweep over the cap.
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>
#include "fingerprint.h"
#include "journal.h"
#include "policy.h"
#include "protocol.h"
#include "store.h"

namespace jd {

// The wait D between the intent and the removal, measured twice (service time and this computer's own clock).
constexpr int64_t kCleanWaitSeconds = int64_t(7) * 24 * 3600;
// A version stays live this long after its replacement beyond the retention: the 7-day wait.
constexpr int64_t kCleanGraceSeconds = kCleanWaitSeconds;
// A hold not renewed for this long (service time) is stale and ignored.
constexpr int64_t kHoldStaleSeconds = int64_t(24) * 3600;
// Never planned, whatever else is true: the newest packs by LastModified.
constexpr size_t kNewestPacksKept = 20;
// One sweep removes at most this share of the drive's pack bytes, and at most this many bytes.
constexpr uint64_t kSweepMaxPercent = 20;
constexpr uint64_t kSweepMaxBytes = uint64_t(50) << 30;

// One batch as the plan needs it: the batch and the service's LastModified of its journal object.
struct PlanBatch {
    Batch batch;
    int64_t modified = kNoTime;
};

// One computer of the drive. A computer is anything named by a journal, the roster, a stamp object, or a retired record.
struct PlanDevice {
    DeviceId id{};
    std::string name;                  // its display name from a readable batch (for the words shown), may be empty
    // The batches 1, 2, ... in order, as far as they could be read (sequence i + 1 at index i). A gap or a damaged batch ends it.
    std::vector<PlanBatch> batches;
    uint64_t highestKey = 0;           // the highest sequence among its journal keys (0: none)
    bool damaged = false;              // the batch after the readable ones was read and is damaged, or has a version this build does not read
    bool unknownKey = false;           // ... and it is sealed with a key number this drive does not have
    bool readError = false;            // the bucket did not answer for it
    int64_t unreadableSince = kNoTime; // the LastModified of the first object that could not be read (for "since"), when known
    bool newestReadable = false;       // the batch under highestKey was read and opened (by its own key)
    uint32_t newestVersion = 0;        // and its version
    bool inRoster = false;
    std::optional<uint64_t> stampSequence;       // its valid stamp object
    std::optional<RetiredRecord> retired;        // its retired record
};

// A restore or export hold (R8): the versions it will read, and when it was last renewed (service LastModified).
struct PlanHold {
    std::string key;
    int64_t modified = kNoTime;
    std::vector<VersionId> versions;
};

struct PlanPack {
    std::string key;                   // "packs/<hex>"
    int64_t modified = kNoTime;        // the service's LastModified
    uint64_t bytes = 0;                // the object's size
    bool indexReadable = false;
    std::vector<std::pair<Fingerprint, uint32_t>> pieces;   // each piece of its index with its stored length
};

struct PlanIntent {
    DeviceId device{};
    uint64_t number = 0;
    int64_t modified = kNoTime;
};

struct PlanInput {
    DeviceId self{};                   // this computer: its next intent number is worked out for it
    std::vector<PlanDevice> devices;
    std::vector<PlanPack> packs;
    std::vector<PolicyEntry> policies;
    bool policiesReadable = true;      // false: policy/ could not be listed, or an object in it could not be read
    bool gcReadable = true;            // false: gc/ could not be listed or read
    bool holdsReadable = true;         // false: a fresh hold exists that could not be read (a fresh hold that cannot be decoded)
    std::vector<PlanIntent> intents;
    std::vector<PlanHold> holds;
    std::set<std::string> pendingPacks;   // this computer's state/gc-pending: packs a put in progress reuses a piece from
    bool serviceTimeKnown = false;
    int64_t serviceNow = 0;            // the service's time (its Date header)
    int64_t localNow = 0;              // this computer's own clock
    std::string damagedRoster;         // the key of a roster entry that cannot be read ("" none): it may name any computer, so the plan refuses
    bool listAfterWriteProven = false; // R10: the bucket test showed list-after-write for this bucket
};

enum class Why {
    DamagedBatch,        // a batch that is damaged or of a version this build does not read (the drive is paused)
    Gap,                 // a batch is missing below a later one (paused)
    UnknownKey,          // a batch sealed with a key number the drive does not have (paused)
    Unreadable,          // the bucket did not answer for a computer's journal (paused)
    RetiredIsActive,     // a retired computer's journal runs past what was readable when it was retired
    PolicyUnreadable,
    GcUnreadable,
    TimeMissing,
    TimeFarFromLocal,
    TimeBeforeModified,
    TimeBeforeIntent,
    NotStamped,
    StampAhead,          // a computer's stamp says its journal ended beyond what the listing shows (a stale or short listing)
    RosterDamaged,       // a roster entry cannot be read (it may name a computer)
    ListNotProven,
    ModifiedMissing,     // a pack with no LastModified
    HoldUnreadable,      // a fresh hold: holds cannot be read yet
    HoldNamesUnread,     // a fresh hold names a version the plan's journals did not show (Refused::holdKey): never dropped
    OverTheCap,          // more than one sweep may remove
};
const char *whyName(Why w);

struct Refused {
    Why why = Why::DamagedBatch;
    std::string reason;                // plain words for the person
    bool paused = false;               // O4: the drive's cleanup is paused until the computer is retired
    DeviceId device{};                 // the computer it is about, when it is about one
    bool hasDevice = false;
    std::string computer;              // its name
    std::string holdKey;               // HoldNamesUnread: the hold's key
    int64_t since = kNoTime;           // service time from which its records cannot be read, when known
    std::vector<DeviceId> devices;     // NotStamped: all of them
    std::vector<std::string> deviceNames;   // ... and their names, in the same order (the name of a computer that never wrote a batch is its id's start)
    // The person may mark the computer (device) as gone for good: only where its records truly cannot be read (a damaged batch, a gap) or an
    // old build never stamped. Not for a key this drive lacks (this computer may only be behind), a slow bucket, or a clock.
    bool canRetire = false;
};

struct PlanPackProof {
    std::string key;
    int64_t modified = kNoTime;        // the LastModified the plan saw
    uint64_t bytes = 0;
};

struct Plan {
    std::vector<PlanPackProof> packs;               // sorted by key
    std::map<DeviceId, uint64_t> lastBatch;         // every computer's last batch number read
    uint64_t intentNumber = 0;                      // the number this computer's next intent takes (its highest + 1)
    int64_t serviceNow = 0;
    int64_t localNow = 0;
    uint64_t effectiveDays = kForeverDays;          // the effective retention it was made under
    uint64_t freeBytes = 0;                         // the bytes of `packs`
};

// R9: what the person is told. Only known when every computer's records could be read (a drive that is paused has no figures).
struct Figures {
    bool known = false;
    uint64_t effectiveDays = kForeverDays;
    uint64_t totalPackBytes = 0;
    uint64_t freeableBytes = 0;        // "Can be freed now": packs with no live piece that a plan may take
    uint64_t freeablePacks = 0;
    uint64_t heldBytes = 0;            // "Held by pieces still in use": old pieces in packs that still hold a live one
    uint64_t heldPacks = 0;
    uint64_t waitingBytes = 0;         // packs with no live piece that no plan takes now (new, unread, not announced, named by gc-pending)
    uint64_t versionsOld = 0;          // versions no longer kept (their pieces may still be held)
    uint64_t versionsKept = 0;
};

using PlanResult = std::variant<Refused, Plan>;
PlanResult plan(const PlanInput &in);
Figures dryRun(const PlanInput &in);
// Every piece that is live under R1 (holds included), for a check that no live piece is left without a copy (the trash sweep). It decides
// nothing about refusing: call plan() first.
std::set<Fingerprint> livePieces(const PlanInput &in);

// ---- The wait and the intent: pure rules for a later slice's mover ----

// What an intent recorded when it was written.
struct IntentRecord {
    int64_t serviceAt = 0;
    int64_t localAt = 0;
    uint64_t effectiveDays = kForeverDays;
    std::vector<PlanPackProof> packs;
    std::map<DeviceId, uint64_t> lastBatch;   // every computer's last batch number the plan read (Plan::lastBatch of the plan it came from)
};
// True only when BOTH clocks say D has passed since the intent (a clock that went back, or one that jumped forward alone, does not
// shorten the wait).
bool waitPassed(const IntentRecord &intent, int64_t serviceNow, int64_t localNow);
// The packs a mover may take after the wait: those in the intent AND in a fresh plan made under no longer a retention than the intent
// (a retention that grew voids the intent), with the same LastModified, once the wait has passed on the clocks the FRESH plan was made
// with (never a clock the caller passes), and only when every computer's journal still ends where the intent saw it. Empty otherwise.
std::vector<std::string> deletableAfterWait(const IntentRecord &intent, const Plan &fresh);

}  // namespace jd
