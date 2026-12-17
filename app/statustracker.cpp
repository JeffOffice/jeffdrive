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
        case ProblemKind::FolderEmpty: i.kind = IssueKind::FolderEmpty; i.otherPath = text(p.otherPath); break;
        case ProblemKind::DamagedPiece: i.kind = IssueKind::DamagedPiece; break;
        case ProblemKind::NameNotAllowedHere: i.kind = IssueKind::NameNotAllowed; i.path = text(p.path); break;
        case ProblemKind::FileInUse: i.kind = IssueKind::FileInUse; i.path = text(p.path); break;
        case ProblemKind::FileLocked: i.kind = IssueKind::FileLocked; i.path = text(p.path); break;
        case ProblemKind::FileLockedIncoming: i.kind = IssueKind::FileLockedIncoming; i.path = text(p.path); break;
        case ProblemKind::FileNoPermission: i.kind = IssueKind::FileNoPermission; i.path = text(p.path); break;
        case ProblemKind::BucketGone: i.kind = IssueKind::BucketGone; break;
        case ProblemKind::StorageFull: i.kind = IssueKind::StorageFull; break;
        case ProblemKind::DriveTooNew: i.kind = IssueKind::DriveTooNew; break;
        case ProblemKind::ConflictKept:
            i.kind = IssueKind::ConflictKept;
            i.path = text(p.path);
            i.otherPath = text(p.otherPath);
            break;
        case ProblemKind::KeptCopy:
            i.kind = IssueKind::KeptCopy;
            i.path = text(p.path);
            i.otherPath = text(p.otherPath);
            break;
        case ProblemKind::NameClash:
            i.kind = IssueKind::NameClash;
            i.path = text(p.path);
            i.otherPath = text(p.otherPath);
            break;
        case ProblemKind::Other:
            // Only what names a file, or counts files, is one the engine could not read (for a reason it has no word for).
            if (!p.path.empty() || p.count > 0) {
                i.kind = IssueKind::CouldNotRead;
                i.path = text(p.path);
            } else {
                i.kind = IssueKind::Other;
            }
            break;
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
        case ProblemKind::BucketGone:
        case ProblemKind::StorageFull:
        case ProblemKind::DriveTooNew:
        case ProblemKind::FolderMissing:
        case ProblemKind::FolderEmpty: return true;
        case ProblemKind::Other:
            if (p.path.empty() && p.count == 0) return true;
            break;
        default: break;
        }
    }
    return false;
}
}

SyncStatus StatusTracker::update(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now)
{
    using State = SyncStatus::State;
    SyncStatus s = RunnerBridge::toStatus(st, runnerNowMs, now);

    const bool syncing = s.state == State::Syncing;
    // The runner says which way the pass goes (a publish and the pull that follows it are one continuous pass from outside: its
    // status stays Syncing between them). A status that only has the estimate flag, as older callers fill in, still reads as sending.
    s.uploading = syncing && (st.uploading || st.leftIsEstimate);
    s.currentFile = syncing ? text(st.currentFile) : QString();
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
