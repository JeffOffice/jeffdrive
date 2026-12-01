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
    // What the engine's own words about a problem of kind Other mean (see the comment in the .cpp). `namesAFile`: the problem has a
    // path or a count.
    static IssueKind kindOfOther(const std::string &message, bool namesAFile);

    // True while a status is being held back at `runnerNowMs` (a publish pass has ended and its pull has not begun).
    bool holding(qint64 runnerNowMs) const;

private:
    PassTotals m_totals;
    QDateTime m_offlineSince;
    bool m_wasSyncing = false;
    std::string m_frontAtStart;   // the newest recent change when the pass began
    int64_t m_frontAtMsAtStart = -1;
    uint64_t m_lastLooks = 0;     // polls and pulls so far (the runner's counters start at 0)
    uint64_t m_lastPublish = 0, m_lastPull = 0;
    bool m_holding = false;
    qint64 m_holdSince = 0;
    uint64_t m_holdPulls = 0;
    QDateTime m_lastChecked;
};

} // namespace jd
