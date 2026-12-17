// The guard on the service's clock that the cleanup asks before it moves or removes anything. The clock is the
// service's Date header (ObjectStore::serviceTime()); a wrong one must stop the work, not shorten a wait. It is
// refused when the time is missing; when it differs from this computer's clock by more than an hour; when it is
// earlier than any LastModified seen in a listing (the service's own stamps cannot be in its future); or when it
// is earlier than a service time remembered from before (a clock that went back). Nothing calls this for a removal
// yet: it is the function the cleanup will call.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "store.h"

namespace jd {

// How far the service's clock may be from this computer's.
constexpr int64_t kServiceClockToleranceSeconds = 3600;

enum class TimeRefusal { None, Missing, FarFromLocal, BeforeLastModified, BeforeRemembered };

struct TimeVerdict {
    TimeRefusal refusal = TimeRefusal::None;
    int64_t serviceTime = 0;   // the service's time, when it gave one
    std::string reason;        // plain words for the person, empty when accepted
    bool ok() const { return refusal == TimeRefusal::None; }
};

class ServiceClockGuard {
public:
    // `remembered`: the latest service time an earlier run accepted (kNoTime: none).
    explicit ServiceClockGuard(int64_t remembered = kNoTime) : remembered_(remembered) {}

    // A LastModified seen in a listing (kNoTime is ignored: nothing was seen).
    void sawModified(int64_t seconds) { if (seconds != kNoTime && seconds > newest_) newest_ = seconds; }
    void sawModified(const std::vector<ListedObject> &listing) { for (const ListedObject &o : listing) sawModified(o.modified); }

    // Judges one answer of serviceTime() against this computer's clock `localNow` (seconds since 1970). An accepted
    // time becomes the remembered one (never lower than before).
    TimeVerdict check(const Result<int64_t> &service, int64_t localNow);
    // Asks the store for its time, then judges it.
    TimeVerdict check(ObjectStore &store, int64_t localNow) { return check(store.serviceTime(), localNow); }

    int64_t newestModified() const { return newest_; }   // kNoTime: none seen
    int64_t remembered() const { return remembered_; }   // kNoTime: none

private:
    int64_t newest_ = kNoTime;
    int64_t remembered_ = kNoTime;
};

}  // namespace jd
