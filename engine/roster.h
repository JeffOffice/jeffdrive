// The roster: a numbered row of tiny objects, one per computer that has published, so that a computer
// learns of a newcomer with one small request on its ordinary poll instead of a list of the whole
// journal folder. Each object is "roster/<8 digits>" and holds one computer's id; a computer adds its
// own at the next free number the first time it publishes (a write that refuses to replace, so two
// computers that join together take two numbers). It is a hint: a missing, damaged, or stale entry
// costs nothing but the old way of finding computers (the list on its own schedule).
// See docs/format.md, "The roster".
#pragma once
#include <string>
#include "drivecrypto.h"
#include "journal.h"

namespace jd {

constexpr const char *kRosterPrefix = "roster/";
constexpr size_t kRosterDigits = 8;
// A reader takes at most this many entries in one refresh (the rest on the next).
constexpr size_t kRosterEntriesPerRefresh = 256;
// A reader walks at most this many entries in all; past that the roster is left alone for the run and
// only the list of the journal folders finds computers.
constexpr uint64_t kRosterMaxEntries = 4096;
// A computer named only by the roster is asked for its journal this many times (the poll that found
// the name counts as the first); if none appears the name is dropped, and only the list can bring it back.
constexpr uint32_t kRosterProbationAsks = 3;
// An entry whose read fails this many polls in a row is given up on (damaged), so one bad object cannot
// stop the roster for good.
constexpr uint32_t kRosterReadTries = 3;
// A reader never fetches more than this of one entry; a longer object is damaged.
constexpr uint64_t kMaxRosterObjectBytes = 1024;

// "roster/" and the number in 8 digits (number >= 1).
std::string rosterKey(uint64_t number);

// The object to store under rosterKey(number): the computer's id only (no name), sealed on an encrypted
// drive and bound to the key it is stored under.
Bytes encodeRosterEntry(const DeviceId &d, uint64_t number, const DriveCrypto *crypto);
// The computer an entry names; Corrupt if the bytes are not an entry for exactly this key.
Result<DeviceId> decodeRosterEntry(const Bytes &bytes, uint64_t number, const DriveCrypto *crypto);

}  // namespace jd
