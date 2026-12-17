#include "servicetime.h"

namespace jd {

TimeVerdict ServiceClockGuard::check(const Result<int64_t> &service, int64_t localNow) {
    TimeVerdict v;
    if (!service.ok()) {
        v.refusal = TimeRefusal::Missing;
        v.reason = "The service did not tell JeffDrive the time, so cleanup waits.";
        return v;
    }
    v.serviceTime = service.value;
    const int64_t apart = service.value - localNow;
    if (apart > kServiceClockToleranceSeconds || apart < -kServiceClockToleranceSeconds) {
        v.refusal = TimeRefusal::FarFromLocal;
        v.reason = "The service's clock and this computer's clock are more than an hour apart, so cleanup waits. Check the date and time on this computer.";
    } else if (newest_ != kNoTime && service.value < newest_) {
        v.refusal = TimeRefusal::BeforeLastModified;
        v.reason = "The service's clock is earlier than the time it gave a file in this bucket, so cleanup waits.";
    } else if (remembered_ != kNoTime && service.value < remembered_) {
        v.refusal = TimeRefusal::BeforeRemembered;
        v.reason = "The service's clock went backward since the last time JeffDrive looked, so cleanup waits.";
    } else {
        remembered_ = service.value;
    }
    return v;
}

}  // namespace jd
