#pragma once
// Turns the runner's status into the app's, keeping what the runner does not say itself: how big the pass is, since when the
// drive has been unreachable, and when it was last looked at. One per runner, used on one thread.

#include "statusmodel.h"
#include "syncstatus.h"

#include "syncrunner.h"

namespace jd {

class StatusTracker {
public:
    // `runnerNowMs` is the runner's clock now, `now` the app's.
    SyncStatus update(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now);

    // The runner's problems as the Status page tells them apart (BucketUnreachable is not one: it is "not connected").
    static std::vector<Issue> issuesFrom(const RunnerStatus &st);
private:
    PassTotals m_totals;
    QDateTime m_offlineSince;
    bool m_wasSyncing = false;
    std::string m_frontAtStart;   // the newest recent change when the pass began
    int64_t m_frontAtMsAtStart = -1;
    uint64_t m_lastLooks = 0;     // polls and pulls so far (the runner's counters start at 0)
    QDateTime m_lastChecked;
};

} // namespace jd
