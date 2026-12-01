#include "statusmodel.h"

#include <QCoreApplication>

#include <algorithm>
#include <map>

namespace jd {

namespace {

QString tr(const char *text) { return QCoreApplication::translate("jd::StatusModel", text); }

QString baseName(const QString &path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

QString fileCountText(qint64 n, const QLocale &locale)
{
    const QString num = locale.toString(n);
    return n == 1 ? tr("%1 file").arg(num) : tr("%1 files").arg(num);
}

QString sizeText(qint64 bytes, const QLocale &locale)
{
    return locale.formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat);
}

// "2:10 PM" on the day, otherwise "11/29/26 at 2:10 PM".
QString dayAndTime(const QDateTime &at, const QDateTime &now, const QLocale &locale, bool *sameDay = nullptr)
{
    const QString time = locale.toString(at.time(), QLocale::ShortFormat);
    if (sameDay) *sameDay = at.date() == now.date();
    if (at.date() == now.date()) return time;
    return tr("%1 at %2").arg(locale.toString(at.date(), QLocale::ShortFormat), time);
}

ActionButton button(RowAction a)
{
    ActionButton b;
    b.action = a;
    switch (a) {
    case RowAction::OpenFolder: b.label = tr("Open Folder"); break;
    case RowAction::TryAgain: b.label = tr("Try Again"); break;
    case RowAction::EnterKeys: b.label = tr("Enter the Keys Again…"); break;
    case RowAction::None: break;
    }
    return b;
}

// The words of one kind of problem. `n` is how many files or names it stands for.
ProblemRow rowFor(IssueKind kind, qint64 n, const QLocale &locale)
{
    ProblemRow r;
    r.kind = kind;
    r.count = n;
    r.needsYou = StatusModel::needsThePerson(kind);
    const QString num = locale.toString(n);
    const bool one = n <= 1;
    switch (kind) {
    case IssueKind::AccessDenied:
        r.sentence = tr("Your storage service turned down JeffDrive's access keys.");
        r.advice = tr("Nothing has been lost. Syncing is waiting. This usually means the keys were deleted or replaced at your storage service.");
        r.actions = {button(RowAction::EnterKeys), button(RowAction::TryAgain)};
        break;
    case IssueKind::StorageFull:
        r.sentence = tr("Your storage service says it is full.");
        r.advice = tr("Nothing has been lost. Syncing is waiting. Free some space at your storage service, or raise its limit, and then try again.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::BucketGone:
        r.sentence = tr("The bucket JeffDrive uses cannot be found.");
        r.advice = tr("It may have been deleted or renamed at your storage service. Nothing on this computer was changed. Put it back, or enter the keys of a bucket that holds your drive.");
        r.actions = {button(RowAction::EnterKeys), button(RowAction::TryAgain)};
        break;
    case IssueKind::FolderMissing:
        r.sentence = tr("The JeffDrive folder is missing.");
        r.advice = tr("It may have been moved, renamed, or deleted, or its disk may be unplugged. Put it back where it was, and syncing will start again.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::DiskFull:
        r.sentence = tr("This computer is out of space.");
        r.advice = tr("Free some space on this computer, and syncing will go on. Nothing has been lost.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::DamagedPiece:
        r.sentence = tr("Part of your drive in storage failed its check.");
        r.advice = tr("The files on this computer are untouched. JeffDrive will keep trying, and another of your computers may hold a good copy.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::CouldNotRead:
        r.sentence = one ? tr("A file could not be read.") : tr("%1 files could not be read.").arg(num);
        r.advice = tr("Another program may be using it, or JeffDrive may not be allowed to open it. JeffDrive will keep trying.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::NameNotAllowed:
        r.sentence = one ? tr("A name cannot be used on this storage.") : tr("%1 names cannot be used on this storage.").arg(num);
        r.advice = one ? tr("Rename it, and JeffDrive will send it. Everything else keeps syncing.")
                       : tr("Rename them, and JeffDrive will send them. Everything else keeps syncing.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::Other:
        r.sentence = tr("Something is stopping JeffDrive from syncing.");
        r.advice = tr("JeffDrive will try again by itself, and you can try again now.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::TooManyFiles:
        r.sentence = tr("JeffDrive cannot watch every folder at once.");
        r.advice = tr("This computer has no more folder watches to give, so JeffDrive looks for changes every 30 seconds instead of at once. Your files are still syncing.");
        break;
    case IssueKind::FileInUse:
        r.sentence = one ? tr("A file is in use and keeps changing.") : tr("%1 files are in use and keep changing.").arg(num);
        r.advice = one ? tr("JeffDrive will send it when it has been still for a few seconds.")
                       : tr("JeffDrive will send them when they have been still for a few seconds.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::ConflictKept:
        break;   // (told by the caller: it names the files)
    }
    return r;
}

QString recentWhat(const RecentEntry &e)
{
    if (e.here) {
        switch (e.kind) {
        case RecentEntry::Added: return tr("Added here");
        case RecentEntry::Changed: return tr("Changed here");
        case RecentEntry::Deleted: return tr("Deleted here");
        }
    }
    if (e.computer.isEmpty()) {
        switch (e.kind) {
        case RecentEntry::Added: return tr("Added on another computer");
        case RecentEntry::Changed: return tr("Changed on another computer");
        case RecentEntry::Deleted: return tr("Deleted on another computer");
        }
    }
    switch (e.kind) {
    case RecentEntry::Added: return tr("Added on %1").arg(e.computer);
    case RecentEntry::Changed: return tr("Changed on %1").arg(e.computer);
    case RecentEntry::Deleted: return tr("Deleted on %1").arg(e.computer);
    }
    return {};
}

// What the headline of a syncing drive says: the time left only when it is steady (the runner has 3 seconds of data and the
// count it works from is a plan, not a guess from what the watcher saw).
SyncStatus forHeadline(const SyncStatus &st, int needYou)
{
    SyncStatus s = st;
    if (s.state == SyncStatus::State::Syncing && s.leftIsEstimate) s.secondsLeft = -1;
    if (s.state == SyncStatus::State::NeedsYou && needYou > 0) s.problemCount = needYou;
    return s;
}

} // namespace

bool ProblemRow::operator==(const ProblemRow &o) const
{
    return kind == o.kind && sentence == o.sentence && file == o.file && advice == o.advice && count == o.count && needsYou == o.needsYou && actions == o.actions;
}

bool StatusView::operator==(const StatusView &o) const
{
    return mark == o.mark && headline == o.headline && detail == o.detail && extra == o.extra && showProgress == o.showProgress && permille == o.permille &&
           activity == o.activity && amount == o.amount && current == o.current && setUpVisible == o.setUpVisible && openFolderVisible == o.openFolderVisible &&
           openFolderEnabled == o.openFolderEnabled && pauseVisible == o.pauseVisible && pauseIsResume == o.pauseIsResume && retryVisible == o.retryVisible &&
           reenterVisible == o.reenterVisible && folder == o.folder && files == o.files && problems == o.problems && recent == o.recent && ticks == o.ticks &&
           fastTicks == o.fastTicks;
}

bool StatusModel::needsThePerson(IssueKind kind)
{
    return kind != IssueKind::TooManyFiles && kind != IssueKind::FileInUse && kind != IssueKind::ConflictKept;
}

QString StatusModel::whenText(const QDateTime &at, const QDateTime &now, const QLocale &locale)
{
    if (!at.isValid()) return {};
    if (at.date() == now.date()) return locale.toString(at.time(), QLocale::ShortFormat);
    if (at.date().addDays(1) == now.date()) return tr("Yesterday");
    return locale.toString(at.date(), QLocale::ShortFormat);
}

std::vector<ProblemRow> StatusModel::problemRows(const std::vector<Issue> &issues, const QString &folder, const QLocale &locale)
{
    struct Group {
        QStringList paths;
        qint64 count = 0;
    };
    std::map<int, Group> groups;   // by kind, in the order the enum lists them: what needs the person first
    std::vector<Issue> conflicts;
    for (const Issue &i : issues) {
        if (i.kind == IssueKind::ConflictKept) {
            if (std::find(conflicts.begin(), conflicts.end(), i) == conflicts.end()) conflicts.push_back(i);
            continue;
        }
        Group &g = groups[int(i.kind)];
        if (!i.path.isEmpty() && !g.paths.contains(i.path)) g.paths << i.path;
        g.count = std::max(g.count, i.count);
    }
    std::vector<ProblemRow> rows;
    for (const auto &[k, g] : groups) {
        const IssueKind kind = IssueKind(k);
        const qint64 n = std::max<qint64>(1, std::max<qint64>(g.count, g.paths.size()));
        ProblemRow r = rowFor(kind, n, locale);
        if (!g.paths.isEmpty()) r.file = n > 1 ? tr("%1 and %2 more").arg(g.paths.first(), locale.toString(n - 1)) : g.paths.first();
        else if (kind == IssueKind::FolderMissing) r.file = folder;
        rows.push_back(std::move(r));
    }
    for (const Issue &c : conflicts) {
        ProblemRow r = rowFor(IssueKind::ConflictKept, 1, locale);
        const QString original = c.otherPath.isEmpty() ? c.path : c.otherPath;
        r.sentence = tr("Both versions of \"%1\" were kept.").arg(baseName(original));
        r.advice = tr("The copy \"%1\" is saved beside it.").arg(baseName(c.path));
        r.file = c.path;
        r.actions = {ActionButton{RowAction::OpenFolder, tr("Show Both")}};
        rows.push_back(std::move(r));
    }
    return rows;
}

StatusView StatusModel::view(const SyncStatus &st, const QDateTime &now, const QString &folder, const QLocale &locale)
{
    using State = SyncStatus::State;
    StatusView v;
    v.mark = markFor(st);
    v.problems = problemRows(st.issues, folder, locale);
    int needYou = 0;
    for (const ProblemRow &r : v.problems) needYou += r.needsYou;
    v.headline = forHeadline(st, needYou).headline(locale);

    v.setUpVisible = !st.setUp;
    v.openFolderVisible = st.setUp;
    v.openFolderEnabled = st.setUp && !folder.isEmpty();
    v.pauseVisible = st.setUp && st.state != State::Starting && st.state != State::CannotStart;
    v.pauseIsResume = st.setUp && st.state == State::Paused;
    v.retryVisible = st.canRetry();
    v.reenterVisible = st.setUp && st.keysMissing;
    if (!st.setUp) return v;

    if (!folder.isEmpty()) v.folder = folder;
    if (st.state == State::UpToDate || (st.fileCount > 0 && st.state != State::Starting && st.state != State::CannotStart)) v.files = fileCountText(st.fileCount, locale);

    switch (st.state) {
    case State::UpToDate: {
        QString when;
        if (st.lastChecked.isValid()) {
            const qint64 secs = st.lastChecked.secsTo(now);
            if (secs < 60) when = tr("Checked just now");
            else if (secs < 3600) {
                const qint64 m = secs / 60;
                when = m == 1 ? tr("Checked %1 minute ago").arg(locale.toString(m)) : tr("Checked %1 minutes ago").arg(locale.toString(m));
            } else if (st.lastChecked.date() == now.date()) when = tr("Last checked at %1").arg(dayAndTime(st.lastChecked, now, locale));
            else when = tr("Last checked %1").arg(dayAndTime(st.lastChecked, now, locale));
            v.ticks = true;
        }
        v.detail = when.isEmpty() ? v.files : when + QStringLiteral(" · ") + v.files;
        break;
    }
    case State::Syncing: {
        v.showProgress = true;
        const qint64 total = st.bytesTotal > 0 ? st.bytesTotal : st.filesTotal;
        const qint64 left = st.bytesTotal > 0 ? st.bytesLeft : st.filesLeft;
        if (total > 0) {
            const qint64 done = std::clamp<qint64>(total - left, 0, total);
            v.permille = int(done * 1000 / total);
        }
        if (st.filesTotal > 0) {
            const qint64 done = std::clamp<qint64>(st.filesTotal - st.filesLeft, 0, st.filesTotal);
            const QString a = locale.toString(done), b = locale.toString(st.filesTotal);
            const bool one = st.filesTotal == 1;
            v.activity = st.uploading ? (one ? tr("Uploading %1 of %2 file").arg(a, b) : tr("Uploading %1 of %2 files").arg(a, b))
                                      : (one ? tr("Downloading %1 of %2 file").arg(a, b) : tr("Downloading %1 of %2 files").arg(a, b));
        } else {
            v.activity = st.uploading ? tr("Uploading files") : tr("Downloading files");
        }
        if (st.bytesTotal > 0) {
            const qint64 done = std::clamp<qint64>(st.bytesTotal - st.bytesLeft, 0, st.bytesTotal);
            v.amount = tr("%1 of %2").arg(sizeText(done, locale), sizeText(st.bytesTotal, locale));
        }
        if (!st.lastFile.isEmpty()) v.current = st.uploading ? tr("Uploaded %1").arg(st.lastFile) : tr("Downloaded %1").arg(st.lastFile);
        break;
    }
    case State::Paused: {
        if (!st.pausedUntil.isValid()) v.detail = tr("Paused by you. It stays paused until you resume.");
        else if (st.pausedUntil.date() == now.date()) v.detail = tr("Paused by you. Resumes at %1.").arg(locale.toString(st.pausedUntil.time(), QLocale::ShortFormat));
        else v.detail = tr("Paused by you. Resumes %1 at %2.").arg(locale.toString(st.pausedUntil.date(), QLocale::LongFormat), locale.toString(st.pausedUntil.time(), QLocale::ShortFormat));
        break;
    }
    case State::NotConnected: {
        v.detail = tr("JeffDrive will sync when the connection is back.");
        QStringList parts;
        if (st.notConnectedSince.isValid()) parts << tr("Not connected since %1.").arg(dayAndTime(st.notConnectedSince, now, locale));
        if (st.retryAt.isValid()) {
            const qint64 ms = now.msecsTo(st.retryAt);
            if (ms <= 0) parts << tr("Trying again now.");
            else {
                const qint64 secs = (ms + 999) / 1000;
                parts << (secs == 1 ? tr("Trying again in %1 second.").arg(locale.toString(secs)) : tr("Trying again in %1 seconds.").arg(locale.toString(secs)));
                v.ticks = v.fastTicks = true;
            }
        }
        v.extra = parts.join(QLatin1Char(' '));
        break;
    }
    case State::CannotStart: v.detail = st.reason; break;
    case State::NeedsYou:
    case State::Starting: break;
    }

    int shown = 0;
    for (const RecentEntry &e : st.recent) {
        if (shown++ >= kRecentMax) break;
        RecentRow r;
        r.name = e.path;
        r.path = folder.isEmpty() ? QString() : folder + QLatin1Char('/') + e.path;
        r.what = recentWhat(e);
        r.when = whenText(e.at, now, locale);
        v.recent.push_back(std::move(r));
    }
    return v;
}

void PassTotals::update(bool inPass, qint64 filesLeft, qint64 bytesLeft)
{
    if (!inPass) {
        m_in = false;
        m_files = m_bytes = 0;
        return;
    }
    if (!m_in) {
        m_in = true;
        m_files = m_bytes = 0;
    }
    m_files = std::max(m_files, filesLeft);
    m_bytes = std::max(m_bytes, bytesLeft);
}

} // namespace jd
