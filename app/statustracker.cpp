#include "statustracker.h"

#include "runnerbridge.h"

#include <QByteArray>

namespace jd {

namespace {
QString text(const std::string &s) { return QString::fromStdString(s); }
}

std::vector<Issue> StatusTracker::issuesFrom(const RunnerStatus &st)
{
    std::vector<Issue> out;
    for (const Problem &p : st.problems) {
        Issue i;
        i.count = qint64(p.count);
        switch (p.kind) {
        case ProblemKind::BucketUnreachable: continue;   // "not connected" says it; it is not a problem
        case ProblemKind::AccessDenied: i.kind = IssueKind::AccessDenied; break;
        case ProblemKind::DiskFull: i.kind = IssueKind::DiskFull; break;
        case ProblemKind::FolderMissing: i.kind = IssueKind::FolderMissing; break;
        case ProblemKind::DamagedPiece: i.kind = IssueKind::DamagedPiece; break;
        case ProblemKind::NameNotAllowedHere: i.kind = IssueKind::NameNotAllowed; i.path = text(p.path); break;
        case ProblemKind::FileInUse: i.kind = IssueKind::FileInUse; i.path = text(p.path); break;
        case ProblemKind::ConflictKept:
            i.kind = IssueKind::ConflictKept;
            i.path = text(p.path);
            i.otherPath = text(p.otherPath);
            break;
        case ProblemKind::Other: {
            // The engine has no kinds for a full bucket or a bucket that is gone: they arrive as its own words. Anything that
            // names a file, or counts files, is one the engine could not read.
            const QByteArray msg = QByteArray::fromStdString(p.message).toLower();
            if (msg.contains("nosuchbucket") || msg.contains("bucket does not exist")) i.kind = IssueKind::BucketGone;
            else if (msg.contains("quota") || msg.contains("storage is full")) i.kind = IssueKind::StorageFull;
            else if (!p.path.empty() || p.count > 0) {
                i.kind = IssueKind::CouldNotRead;
                i.path = text(p.path);
            } else i.kind = IssueKind::Other;
            break;
        }
        }
        out.push_back(std::move(i));
    }
    if (st.ranOutOfWatches) {
        Issue i;
        i.kind = IssueKind::TooManyFiles;
        out.push_back(i);
    }
    return out;
}

SyncStatus StatusTracker::update(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now)
{
    SyncStatus s = RunnerBridge::toStatus(st, runnerNowMs, now);
    const bool syncing = s.state == SyncStatus::State::Syncing && st.state == RunState::Syncing;
    s.uploading = syncing && st.leftIsEstimate;

    m_totals.update(syncing, qint64(st.filesLeft), qint64(st.bytesLeft));
    s.filesTotal = syncing ? m_totals.files() : 0;
    s.bytesTotal = syncing ? m_totals.bytes() : 0;

    if (st.state == RunState::NotConnected) {
        if (!m_wasNotConnected) m_notConnectedSince = now;
        s.notConnectedSince = m_notConnectedSince;
        if (st.retryAtMs > 0 && now.isValid()) s.retryAt = now.addMSecs(st.retryAtMs - runnerNowMs);
    }
    m_wasNotConnected = st.state == RunState::NotConnected;

    const uint64_t passes = st.publishPasses + st.pullPasses + st.pollPasses;
    if (passes != m_lastPasses) {
        m_lastPasses = passes;
        m_lastChecked = now;
    }
    s.lastChecked = m_lastChecked;

    const std::string front = st.recent.empty() ? std::string() : st.recent.front().path;
    const int64_t frontAt = st.recent.empty() ? -1 : st.recent.front().atMs;
    if (syncing && !m_wasSyncing) {
        m_frontAtStart = front;
        m_frontAtMsAtStart = frontAt;
    }
    m_wasSyncing = syncing;
    if (syncing && (front != m_frontAtStart || frontAt != m_frontAtMsAtStart)) s.lastFile = text(front);

    for (const RecentChange &c : st.recent) {
        RecentEntry e;
        e.path = text(c.path);
        e.kind = c.kind == RecentChange::Added ? RecentEntry::Added : c.kind == RecentChange::Changed ? RecentEntry::Changed : RecentEntry::Deleted;
        e.here = c.here;
        e.computer = text(c.byComputer);
        if (now.isValid()) e.at = now.addMSecs(c.atMs - runnerNowMs);
        s.recent.push_back(std::move(e));
    }
    s.issues = issuesFrom(st);
    return s;
}

} // namespace jd
