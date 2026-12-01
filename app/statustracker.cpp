#include "statustracker.h"

#include "runnerbridge.h"

#include <QByteArray>

namespace jd {

namespace {
QString text(const std::string &s) { return QString::fromStdString(s); }
}

// The engine has no typed kinds for a full bucket or a bucket that is gone yet: they arrive as ProblemKind::Other with the storage
// service's own words, and these are the only words this program matches. When the engine sends typed kinds this function goes.
IssueKind StatusTracker::kindOfOther(const std::string &message, bool namesAFile)
{
    const QByteArray msg = QByteArray::fromStdString(message).toLower();
    if (msg.contains("nosuchbucket") || msg.contains("bucket does not exist")) return IssueKind::BucketGone;
    if (msg.contains("quota") || msg.contains("storage is full")) return IssueKind::StorageFull;
    // Anything that names a file, or counts files, is one the engine could not read.
    return namesAFile ? IssueKind::CouldNotRead : IssueKind::Other;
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
            i.kind = kindOfOther(p.message, !p.path.empty() || p.count > 0);
            if (i.kind == IssueKind::CouldNotRead) i.path = text(p.path);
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

namespace {
// How long a finished publish pass waits for the pull that follows it before the page may say "up to date".
constexpr qint64 kHoldMs = 2000;

// Did the pass that just ended go wrong (so that nothing was checked)?
bool wentWrong(const RunnerStatus &st)
{
    if (st.state != RunState::UpToDate && st.state != RunState::Syncing) return true;
    for (const Problem &p : st.problems) {
        switch (p.kind) {
        case ProblemKind::BucketUnreachable:
        case ProblemKind::AccessDenied:
        case ProblemKind::DamagedPiece:
        case ProblemKind::DiskFull:
        case ProblemKind::FolderMissing: return true;
        case ProblemKind::Other:
            if (p.path.empty() && p.count == 0) return true;
            break;
        default: break;
        }
    }
    return false;
}
}

bool StatusTracker::holding(qint64 runnerNowMs) const
{
    return m_holding && runnerNowMs - m_holdSince < kHoldMs;
}

SyncStatus StatusTracker::update(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now)
{
    using State = SyncStatus::State;
    SyncStatus s = RunnerBridge::toStatus(st, runnerNowMs, now);

    // The runner finishes a publish pass (and says so: up to date) and only then starts the pull that follows it. Between the two
    // the page keeps saying "syncing", for no more than a moment, so that "everything is up to date" is not flashed.
    const bool between = (st.state == RunState::UpToDate || st.state == RunState::Starting) && !st.pausedByUser && !st.heldByApp;
    if (between && st.publishPasses > m_lastPublish && st.pullPasses == m_lastPull) {
        m_holding = true;
        m_holdSince = runnerNowMs;
        m_holdPulls = st.pullPasses;
    }
    if (!between || st.pullPasses != m_holdPulls || runnerNowMs - m_holdSince >= kHoldMs) m_holding = false;
    m_lastPublish = st.publishPasses;
    m_lastPull = st.pullPasses;
    if (m_holding) {
        s.state = State::Syncing;
        s.filesLeft = s.bytesLeft = 0;
        s.secondsLeft = -1;
    }

    const bool syncing = s.state == State::Syncing;
    s.uploading = m_holding || (syncing && st.leftIsEstimate);
    m_totals.update(syncing, s.uploading, s.filesLeft, s.bytesLeft);
    s.filesTotal = syncing ? m_totals.files() : 0;
    s.bytesTotal = syncing ? m_totals.bytes() : 0;
    s.filesDone = syncing ? m_totals.filesDone() : 0;
    s.bytesDone = syncing ? m_totals.bytesDone() : 0;

    // Not connected since when: kept through a pause (the person may pause and resume while still offline); only a real
    // reconnect (anything but not connected or paused) starts it over.
    if (st.state == RunState::NotConnected) {
        if (!m_offlineSince.isValid()) m_offlineSince = now;
        s.notConnectedSince = m_offlineSince;
        if (st.retryAtMs > 0 && now.isValid()) s.retryAt = now.addMSecs(st.retryAtMs - runnerNowMs);
    } else if (st.state != RunState::Paused) {
        m_offlineSince = QDateTime();
    }

    // Checked: a poll or a pull that ended well (a failed or paused one, or a publish, looked at nothing).
    const uint64_t looks = st.pollPasses + st.pullPasses;
    if (looks != m_lastLooks) {
        m_lastLooks = looks;
        if (!wentWrong(st)) m_lastChecked = now;
    }
    s.lastChecked = m_lastChecked;

    const std::string front = st.recent.empty() ? std::string() : st.recent.front().path;
    const int64_t frontAt = st.recent.empty() ? -1 : st.recent.front().atMs;
    if (syncing && !m_wasSyncing) {
        m_frontAtStart = front;
        m_frontAtMsAtStart = frontAt;
    }
    m_wasSyncing = syncing;
    if (syncing && (front != m_frontAtStart || frontAt != m_frontAtMsAtStart)) {
        s.lastFile = text(front);
        const RecentChange::Kind k = st.recent.front().kind;
        s.lastFileKind = k == RecentChange::Added ? RecentEntry::Added : k == RecentChange::Changed ? RecentEntry::Changed : RecentEntry::Deleted;
    }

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
