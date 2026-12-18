#include "statusmodel.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <map>

namespace jd {

namespace {

QString baseName(const QString &path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

QString fileCountText(qint64 n, const QLocale &locale)
{
    const QString num = locale.toString(n);
    return n == 1 ? QCoreApplication::translate("jd::StatusModel", "%1 file").arg(num) : QCoreApplication::translate("jd::StatusModel", "%1 files").arg(num);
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
    return QCoreApplication::translate("jd::StatusModel", "%1 at %2").arg(locale.toString(at.date(), QLocale::ShortFormat), time);
}

ActionButton button(RowAction a)
{
    ActionButton b;
    b.action = a;
    switch (a) {
    case RowAction::OpenFolder: b.label = QCoreApplication::translate("jd::StatusModel", "Open Folder"); break;
    case RowAction::TryAgain: b.label = QCoreApplication::translate("jd::StatusModel", "Try Again"); break;
    case RowAction::EnterKeys: b.label = QCoreApplication::translate("jd::StatusModel", "Enter the Keys Again…"); break;
    case RowAction::DeleteAll: b.label = QCoreApplication::translate("jd::StatusModel", "Delete All"); break;
    case RowAction::Dismiss: case RowAction::DismissChoiceProblem: b.label = QCoreApplication::translate("jd::StatusModel", "Dismiss"); break;
    case RowAction::Choose: b.label = QCoreApplication::translate("jd::StatusModel", "Choose…"); break;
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
        r.sentence = QCoreApplication::translate("jd::StatusModel", "Your storage service turned down JeffDrive's access keys.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "Nothing has been lost. Syncing is waiting. This usually means the keys were deleted or replaced at your storage service.");
        r.actions = {button(RowAction::EnterKeys), button(RowAction::TryAgain)};
        break;
    case IssueKind::StorageFull:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "Your storage service says it is full.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "Nothing has been lost. Syncing is waiting. Free some space at your storage service, or raise its limit, and then try again.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::BucketGone:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "The bucket JeffDrive uses cannot be found.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "It may have been deleted or renamed at your storage service. Nothing on this computer was changed. Put it back, or enter the keys of a bucket that holds your drive.");
        r.actions = {button(RowAction::EnterKeys), button(RowAction::TryAgain)};
        break;
    case IssueKind::FolderMissing:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "The JeffDrive folder is missing.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "It may have been moved, renamed, or deleted, or its disk may be unplugged. Put it back where it was, and syncing will start again.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::FolderEmpty:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "This folder is empty.");
        r.advice = one ? QCoreApplication::translate("jd::StatusModel", "It held 1 file at the last sync. If the disk is disconnected, reconnect it. To delete this file from the drive, choose Delete All.")
                       : QCoreApplication::translate("jd::StatusModel", "It held %1 files at the last sync. If the disk is disconnected, reconnect it. To delete these files from the drive, choose Delete All.").arg(num);
        r.actions = {button(RowAction::TryAgain), button(RowAction::DeleteAll)};   // (the safe one is the main one)
        break;
    case IssueKind::DiskFull:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "This computer is out of space.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "Free some space on this computer, and syncing will go on. Nothing has been lost.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::DamagedPiece:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "Part of your drive in storage failed its check.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "The files on this computer are untouched. JeffDrive will keep trying, and another of your computers may hold a good copy.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::CouldNotRead:
        r.sentence = one ? QCoreApplication::translate("jd::StatusModel", "A file could not be read.") : QCoreApplication::translate("jd::StatusModel", "%1 files could not be read.").arg(num);
        r.advice = QCoreApplication::translate("jd::StatusModel", "Another program may be using it, or JeffDrive may not be allowed to open it. JeffDrive will keep trying.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::FileNoPermission:
        r.sentence = one ? QCoreApplication::translate("jd::StatusModel", "JeffDrive is not allowed to read it.") : QCoreApplication::translate("jd::StatusModel", "JeffDrive is not allowed to read %1 files.").arg(num);
        r.advice = one ? QCoreApplication::translate("jd::StatusModel", "Check the file's permissions. Everything else keeps syncing, and JeffDrive will keep trying.")
                       : QCoreApplication::translate("jd::StatusModel", "Check the files' permissions. Everything else keeps syncing, and JeffDrive will keep trying.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::NameNotAllowed:
        r.sentence = one ? QCoreApplication::translate("jd::StatusModel", "A name cannot be used on this storage.") : QCoreApplication::translate("jd::StatusModel", "%1 names cannot be used on this storage.").arg(num);
        r.advice = one ? QCoreApplication::translate("jd::StatusModel", "Rename it, and JeffDrive will send it. Everything else keeps syncing.")
                       : QCoreApplication::translate("jd::StatusModel", "Rename them, and JeffDrive will send them. Everything else keeps syncing.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::DriveTooNew:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "This drive was set up by a newer JeffDrive. Update JeffDrive to open it.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "Nothing has been lost or changed. JeffDrive will open this drive after you update it and start it again.");
        break;
    case IssueKind::Other:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "Something is stopping JeffDrive from syncing.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "JeffDrive will try again by itself, and you can try again now.");
        r.actions = {button(RowAction::TryAgain)};
        break;
    case IssueKind::TooManyFiles:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "JeffDrive cannot watch every folder at once.");
        r.advice = QCoreApplication::translate("jd::StatusModel", "This computer has no more folder watches to give, so JeffDrive looks for changes every 30 seconds instead of at once. Your files are still syncing.");
        break;
    case IssueKind::FileInUse:
        r.sentence = one ? QCoreApplication::translate("jd::StatusModel", "A file is in use and keeps changing.") : QCoreApplication::translate("jd::StatusModel", "%1 files are in use and keep changing.").arg(num);
        r.advice = one ? QCoreApplication::translate("jd::StatusModel", "JeffDrive will send it when it has been still for a few seconds.")
                       : QCoreApplication::translate("jd::StatusModel", "JeffDrive will send them when they have been still for a few seconds.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::FileLocked:
        r.sentence = one ? QCoreApplication::translate("jd::StatusModel", "A file is open in another program.") : QCoreApplication::translate("jd::StatusModel", "%1 files are open in another program.").arg(num);
        r.advice = one ? QCoreApplication::translate("jd::StatusModel", "JeffDrive will send it when the other program lets go of it.")
                       : QCoreApplication::translate("jd::StatusModel", "JeffDrive will send them when the other program lets go of them.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::FileLockedIncoming:   // (a change from the drive that could not be put there: the advice says it is waiting and will come in)
        r.sentence = one ? QCoreApplication::translate("jd::StatusModel", "A file is open in another program.") : QCoreApplication::translate("jd::StatusModel", "%1 files are open in another program.").arg(num);
        r.advice = one ? QCoreApplication::translate("jd::StatusModel", "A newer version is waiting. JeffDrive will bring it in when this file is closed.")
                       : QCoreApplication::translate("jd::StatusModel", "Newer versions are waiting. JeffDrive will bring them in when these files are closed.");
        r.actions = {button(RowAction::OpenFolder)};
        break;
    case IssueKind::NameClash:
        r.sentence = QCoreApplication::translate("jd::StatusModel", "%1 files were not synced, because this computer cannot have two names in the same folder that differ only in capital letters.").arg(num);
        r.advice = QCoreApplication::translate("jd::StatusModel", "Nothing has been lost. Rename one of the files on a computer that has both.");
        r.actions = {button(RowAction::OpenFolder)};
        break;   // (one file: the caller says its sentence, which names both files)
    case IssueKind::ConflictKept:
    case IssueKind::KeptCopy:
    case IssueKind::AwaitingChoice:
    case IssueKind::HeldUnsure:
    case IssueKind::ChoiceFailed:
        break;   // (told by the caller: it names the files)
    }
    return r;
}

QString recentWhat(const RecentEntry &e)
{
    if (e.here) {
        switch (e.kind) {
        case RecentEntry::Added: return QCoreApplication::translate("jd::StatusModel", "Added here");
        case RecentEntry::Changed: return QCoreApplication::translate("jd::StatusModel", "Changed here");
        case RecentEntry::Deleted: return QCoreApplication::translate("jd::StatusModel", "Deleted here");
        }
    }
    if (e.computer.isEmpty()) {
        switch (e.kind) {
        case RecentEntry::Added: return QCoreApplication::translate("jd::StatusModel", "Added on another computer");
        case RecentEntry::Changed: return QCoreApplication::translate("jd::StatusModel", "Changed on another computer");
        case RecentEntry::Deleted: return QCoreApplication::translate("jd::StatusModel", "Deleted on another computer");
        }
    }
    switch (e.kind) {
    case RecentEntry::Added: return QCoreApplication::translate("jd::StatusModel", "Added on %1").arg(e.computer);
    case RecentEntry::Changed: return QCoreApplication::translate("jd::StatusModel", "Changed on %1").arg(e.computer);
    case RecentEntry::Deleted: return QCoreApplication::translate("jd::StatusModel", "Deleted on %1").arg(e.computer);
    }
    return {};
}

// What the headline of a syncing drive says: the time left only when it is steady (the runner has 3 seconds of data and the
// count it works from is a plan, not a guess from what the watcher saw).
SyncStatus forHeadline(const SyncStatus &st, int needYou)
{
    SyncStatus s = st;
    if (s.state == SyncStatus::State::Syncing) {
        s.filesLeft = 0;   // (the line under it counts: one number scheme)
        if (s.leftIsEstimate) s.secondsLeft = -1;
    }
    if (s.state == SyncStatus::State::NeedsYou && needYou > 0) s.problemCount = needYou;
    return s;
}

} // namespace

bool ProblemRow::operator==(const ProblemRow &o) const
{
    return kind == o.kind && sentence == o.sentence && file == o.file && advice == o.advice && count == o.count && target == o.target && needsYou == o.needsYou && actions == o.actions;
}

bool StatusView::operator==(const StatusView &o) const
{
    return mark == o.mark && headline == o.headline && detail == o.detail && extra == o.extra && showProgress == o.showProgress && permille == o.permille &&
           trayLine == o.trayLine && activity == o.activity && amount == o.amount && current == o.current && setUpVisible == o.setUpVisible && openFolderVisible == o.openFolderVisible &&
           openFolderEnabled == o.openFolderEnabled && pauseVisible == o.pauseVisible && pauseIsResume == o.pauseIsResume && retryVisible == o.retryVisible &&
           reenterVisible == o.reenterVisible && folder == o.folder && files == o.files && problems == o.problems && recent == o.recent;   // (not nextChangeMs: when the text next changes is not something to see)
}

QString StatusModel::folderToShow(const QString &driveFolder, const QString &path)
{
    if (driveFolder.isEmpty()) return {};
    const QString drive = QDir::cleanPath(driveFolder);
    const QString canonDrive = QFileInfo(drive).canonicalFilePath();
    if (canonDrive.isEmpty() || path.isEmpty()) return drive;
    const QString clean = QDir::cleanPath(path);
    if (!clean.startsWith(drive + QLatin1Char('/'))) return drive;   // (not in the drive's folder, in words)
    for (QString dir = clean.left(clean.lastIndexOf(QLatin1Char('/'))); dir.size() > drive.size(); dir = dir.left(dir.lastIndexOf(QLatin1Char('/')))) {
        // (the real place, with links followed: it must still be inside the drive's folder)
        const QString real = QFileInfo(dir).canonicalFilePath();
        if (real.isEmpty() || !QFileInfo(real).isDir()) continue;
        if (real == canonDrive) return drive;
        if (real.startsWith(canonDrive + QLatin1Char('/'))) return dir;
        return drive;   // (a link that leads out)
    }
    return drive;
}

QString StatusModel::busyLabel() { return QCoreApplication::translate("jd::StatusModel", "Trying…"); }

bool StatusModel::needsThePerson(IssueKind kind)
{
    return kind != IssueKind::TooManyFiles && kind != IssueKind::FileInUse && kind != IssueKind::FileLocked && kind != IssueKind::FileLockedIncoming && kind != IssueKind::ConflictKept && kind != IssueKind::KeptCopy && kind != IssueKind::AwaitingChoice && kind != IssueKind::HeldUnsure && kind != IssueKind::ChoiceFailed && kind != IssueKind::NameClash;
}

QString StatusModel::whenText(const QDateTime &at, const QDateTime &now, const QLocale &locale)
{
    if (!at.isValid()) return {};
    if (at.date() == now.date()) return locale.toString(at.time(), QLocale::ShortFormat);
    if (at.date().addDays(1) == now.date()) return QCoreApplication::translate("jd::StatusModel", "Yesterday");
    return locale.toString(at.date(), QLocale::ShortFormat);
}

std::vector<ProblemRow> StatusModel::problemRows(const std::vector<Issue> &issues, const QString &folder, const QLocale &locale)
{
    struct Group {
        QStringList paths;
        qint64 count = 0;
        bool restoreStopped = false;   // FolderEmpty: the hold began right after a restore that was stopped (the issue's otherPath says so)
    };
    std::map<int, Group> groups;   // by kind, in the order the enum lists them: what needs the person first
    std::vector<Issue> conflicts, clashes, kept, awaiting, held, choiceFailed;
    for (const Issue &i : issues) {
        if (i.kind == IssueKind::NameClash) {
            if (std::find(clashes.begin(), clashes.end(), i) == clashes.end()) clashes.push_back(i);
            continue;
        }
        if (i.kind == IssueKind::KeptCopy) {
            if (std::find(kept.begin(), kept.end(), i) == kept.end()) kept.push_back(i);
            continue;
        }
        if (i.kind == IssueKind::AwaitingChoice || i.kind == IssueKind::HeldUnsure || i.kind == IssueKind::ChoiceFailed) {
            std::vector<Issue> &into = i.kind == IssueKind::AwaitingChoice ? awaiting : i.kind == IssueKind::HeldUnsure ? held : choiceFailed;
            if (std::find(into.begin(), into.end(), i) == into.end()) into.push_back(i);
            continue;
        }
        if (i.kind == IssueKind::ConflictKept) {
            if (std::find(conflicts.begin(), conflicts.end(), i) == conflicts.end()) conflicts.push_back(i);
            continue;
        }
        Group &g = groups[int(i.kind)];
        if (!i.path.isEmpty() && !g.paths.contains(i.path)) g.paths << i.path;
        g.count = std::max(g.count, i.count);
        if (i.kind == IssueKind::FolderEmpty && !i.otherPath.isEmpty()) g.restoreStopped = true;
    }
    std::vector<ProblemRow> rows;
    for (const auto &[k, g] : groups) {
        const IssueKind kind = IssueKind(k);
        const qint64 n = std::max<qint64>(1, std::max<qint64>(g.count, g.paths.size()));
        ProblemRow r = rowFor(kind, n, locale);
        if (g.restoreStopped) r.advice += QLatin1Char(' ') + QCoreApplication::translate("jd::StatusModel", "A restore was stopped before it finished.");
        if (!g.paths.isEmpty()) r.file = n > 1 ? QCoreApplication::translate("jd::StatusModel", "%1 and %2 more").arg(g.paths.first(), locale.toString(n - 1)) : g.paths.first();
        else if (kind == IssueKind::FolderMissing || kind == IssueKind::FolderEmpty) r.file = folder;
        if (n == 1 && g.paths.size() == 1 && !folder.isEmpty()) r.target = folder + QLatin1Char('/') + g.paths.first();
        rows.push_back(std::move(r));
    }
    if (!clashes.empty()) {
        const qint64 n = std::max<qint64>(qint64(clashes.size()), clashes.front().count);
        ProblemRow r = rowFor(IssueKind::NameClash, n, locale);
        const QString wanted = baseName(clashes.front().path), held = baseName(clashes.front().otherPath);
        if (n == 1 && wanted.compare(held, Qt::CaseInsensitive) == 0)
            r.sentence = QCoreApplication::translate("jd::StatusModel", "“%1” was not synced, because “%2” is already in the same folder and this computer treats capital and small letters as the same.").arg(wanted, held);
        else if (n == 1 && wanted.normalized(QString::NormalizationForm_C).compare(held.normalized(QString::NormalizationForm_C), Qt::CaseInsensitive) == 0) {   // (an accented letter stored two ways)
            r.sentence = QCoreApplication::translate("jd::StatusModel", "A second file named “%1” was not synced. Its name looks the same as one already in the folder but is stored differently, and this computer treats the two as the same.").arg(wanted);
            r.advice = QCoreApplication::translate("jd::StatusModel", "Nothing has been lost. Rename either file on a computer that has both.");
        } else if (n == 1)   // (the disk treats them as one for another reason: a short name, say)
            r.sentence = QCoreApplication::translate("jd::StatusModel", "“%1” was not synced, because this computer treats its name as the same as “%2”, which is already in the same folder.").arg(wanted, held);
        r.file = n > 1 ? QCoreApplication::translate("jd::StatusModel", "%1 and %2 more").arg(clashes.front().path, locale.toString(n - 1)) : clashes.front().path;
        if (n == 1 && !folder.isEmpty()) {   // (the file that is on the disk, not the one that is not)
            const QString wantedPath = clashes.front().path;
            const int slash = wantedPath.lastIndexOf(QLatin1Char('/'));
            r.target = folder + QLatin1Char('/') + wantedPath.left(slash + 1) + clashes.front().otherPath;
        }
        rows.push_back(std::move(r));
    }
    if (!kept.empty()) {   // (one card for all: a note, not a red one; the person dismisses it)
        const qint64 n = std::max<qint64>(qint64(kept.size()), kept.front().count);
        ProblemRow r = rowFor(IssueKind::KeptCopy, n, locale);
        r.sentence = n == 1 ? QCoreApplication::translate("jd::StatusModel", "1 file was kept as a copy.")
                            : QCoreApplication::translate("jd::StatusModel", "%1 files were kept as copies.").arg(locale.toString(n));
        r.advice = n == 1 ? QCoreApplication::translate("jd::StatusModel", "This computer had lost track of the folder, and this file did not match the drive. It is named “… (kept copy 1)”. Check it and delete it if you do not need it.")
                          : QCoreApplication::translate("jd::StatusModel", "This computer had lost track of the folder, and these files did not match the drive. They are named “… (kept copy 1)”. Check them and delete the ones you do not need.");
        constexpr int kShown = 3;
        QStringList lines;
        for (size_t k = 0; k < kept.size() && k < size_t(kShown); ++k) lines << kept[k].path;
        r.file = lines.join(QLatin1Char('\n'));
        if (n > lines.size()) r.file += QLatin1Char('\n') + QCoreApplication::translate("jd::StatusModel", "and %1 more").arg(locale.toString(n - lines.size()));
        if (!folder.isEmpty()) r.target = folder + QLatin1Char('/') + kept.front().path;
        r.actions = {ActionButton{RowAction::OpenFolder, QCoreApplication::translate("jd::StatusModel", "Show in Folder")},
                     ActionButton{RowAction::Dismiss, QCoreApplication::translate("jd::StatusModel", "Dismiss")}};
        rows.push_back(std::move(r));
    }
    // Files this computer holds that the drive deleted earlier (they wait for the person), files held back because the drive could not be
    // asked, and files that could not be moved to the Trash: notes, one card each, the first few named.
    {
        constexpr int kShown = 3;
        auto named = [&](const std::vector<Issue> &list, qint64 n, bool withReason) {
            QStringList lines;
            for (size_t k = 0; k < list.size() && k < size_t(kShown); ++k)
                lines << (withReason ? QCoreApplication::translate("jd::StatusModel", "%1: %2").arg(list[k].path, list[k].otherPath) : list[k].path);
            QString out = lines.join(QLatin1Char('\n'));
            if (n > lines.size()) out += QLatin1Char('\n') + QCoreApplication::translate("jd::StatusModel", "and %1 more").arg(locale.toString(n - lines.size()));
            return out;
        };
        auto countOf = [](const std::vector<Issue> &list) { return std::max<qint64>(qint64(list.size()), list.front().count); };
        if (!awaiting.empty()) {
            const qint64 n = countOf(awaiting);
            ProblemRow r = rowFor(IssueKind::AwaitingChoice, n, locale);
            r.sentence = n == 1 ? QCoreApplication::translate("jd::StatusModel", "1 file is waiting for your choice.")
                                : QCoreApplication::translate("jd::StatusModel", "%1 files are waiting for your choice.").arg(locale.toString(n));
            r.advice = n == 1 ? QCoreApplication::translate("jd::StatusModel", "It was deleted from the drive earlier, and this computer still has a copy. Nothing has been sent to the drive for it.")
                              : QCoreApplication::translate("jd::StatusModel", "They were deleted from the drive earlier, and this computer still has copies. Nothing has been sent to the drive for them.");
            r.file = named(awaiting, n, false);
            r.actions = {button(RowAction::Choose)};
            rows.push_back(std::move(r));
        }
        if (!choiceFailed.empty()) {
            const qint64 n = countOf(choiceFailed);
            ProblemRow r = rowFor(IssueKind::ChoiceFailed, n, locale);
            const bool keep = choiceFailed.front().keepFailed;
            r.sentence = keep ? (n == 1 ? QCoreApplication::translate("jd::StatusModel", "1 file could not be kept as a copy.")
                                        : QCoreApplication::translate("jd::StatusModel", "%1 files could not be kept as copies.").arg(locale.toString(n)))
                              : (n == 1 ? QCoreApplication::translate("jd::StatusModel", "1 file could not be deleted here.")
                                        : QCoreApplication::translate("jd::StatusModel", "%1 files could not be deleted here.").arg(locale.toString(n)));
            // (the engine drops a file from its waiting set when it changed or is gone: that one no longer waits)
            const size_t waits = size_t(std::count_if(choiceFailed.begin(), choiceFailed.end(), [](const Issue &i) { return i.stillWaits; }));
            const bool one = n == 1;
            if (waits == choiceFailed.size())
                r.advice = one ? QCoreApplication::translate("jd::StatusModel", "It is still on this computer and still waits for your choice.")
                               : QCoreApplication::translate("jd::StatusModel", "They are still on this computer and still wait for your choice.");
            else if (waits == 0)
                r.advice = one ? QCoreApplication::translate("jd::StatusModel", "It is still on this computer, but it no longer waits for your choice.")
                               : QCoreApplication::translate("jd::StatusModel", "They are still on this computer, but they no longer wait for your choice.");
            else
                r.advice = QCoreApplication::translate("jd::StatusModel", "They are still on this computer. Some still wait for your choice, and the rest no longer do.");
            r.file = named(choiceFailed, n, true);
            if (!folder.isEmpty()) r.target = folder + QLatin1Char('/') + choiceFailed.front().path;
            r.actions = {ActionButton{RowAction::OpenFolder, QCoreApplication::translate("jd::StatusModel", "Show in Folder")}, button(RowAction::DismissChoiceProblem)};
            rows.push_back(std::move(r));
        }
        if (!held.empty()) {
            const qint64 n = countOf(held);
            ProblemRow r = rowFor(IssueKind::HeldUnsure, n, locale);
            r.sentence = QCoreApplication::translate("jd::StatusModel", "Some files are not backed up yet.");
            r.advice = held.front().otherPath;
            r.file = named(held, n, false);
            r.actions = {button(RowAction::TryAgain)};
            rows.push_back(std::move(r));
        }
    }
    if (conflicts.size() > 3) {   // (a card each up to three: more are one card with a count)
        ProblemRow r = rowFor(IssueKind::ConflictKept, qint64(conflicts.size()), locale);
        r.sentence = QCoreApplication::translate("jd::StatusModel", "Both versions of %1 files were kept.").arg(locale.toString(qint64(conflicts.size())));
        r.advice = QCoreApplication::translate("jd::StatusModel", "The copies are saved beside the originals.");
        r.actions = {ActionButton{RowAction::OpenFolder, QCoreApplication::translate("jd::StatusModel", "Show Them")}};
        rows.push_back(std::move(r));
        return rows;
    }
    for (const Issue &c : conflicts) {
        ProblemRow r = rowFor(IssueKind::ConflictKept, 1, locale);
        const QString original = c.otherPath.isEmpty() ? c.path : c.otherPath;
        r.sentence = QCoreApplication::translate("jd::StatusModel", "Both versions of “%1” were kept.").arg(baseName(original));
        r.advice = QCoreApplication::translate("jd::StatusModel", "The copy “%1” is saved beside it.").arg(baseName(c.path));
        // (the advice names the copy: no file line to say it twice)
        if (!folder.isEmpty()) r.target = folder + QLatin1Char('/') + c.path;
        r.actions = {ActionButton{RowAction::OpenFolder, QCoreApplication::translate("jd::StatusModel", "Show Both")}};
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
    QString choiceLine;   // the tray's line while files wait for the person's choice
    qint64 waiting = 0;   // files that are not sent (or fetched) yet: in use, or not readable
    for (const ProblemRow &r : v.problems)
        if (r.kind == IssueKind::FileInUse || r.kind == IssueKind::FileLocked || r.kind == IssueKind::FileLockedIncoming || r.kind == IssueKind::CouldNotRead || r.kind == IssueKind::NameClash || r.kind == IssueKind::AwaitingChoice || r.kind == IssueKind::HeldUnsure) waiting += r.count;
    if (st.setUp && st.state == State::UpToDate && waiting > 0) {   // (it is not "everything" while a file waits)
        const QString num = locale.toString(waiting);
        v.headline = waiting == 1 ? QCoreApplication::translate("jd::StatusModel", "Up to date, except %1 file").arg(num)
                                  : QCoreApplication::translate("jd::StatusModel", "Up to date, except %1 files").arg(num);
        v.mark = TrayMark::None;
        // Files that wait for the person's choice are a question, and the window may be hidden to the tray: the icon and its line say so.
        for (const ProblemRow &r : v.problems)
            if (r.kind == IssueKind::AwaitingChoice) {
                v.mark = TrayMark::Exclamation;
                choiceLine = r.sentence;
                break;
            }
    }
    // The tray says what the page says: the headline, and for a drive that is syncing, the line under it too.
    v.trayLine = st.setUp && st.state == State::UpToDate && waiting == 0 ? st.sentence(locale) : choiceLine.isEmpty() ? v.headline : choiceLine;

    v.setUpVisible = !st.setUp;
    v.openFolderVisible = st.setUp;
    v.openFolderEnabled = st.setUp && !folder.isEmpty();
    const bool heldByProgram = st.state == State::Paused && st.heldByApp;   // (nothing for the person to resume)
    v.pauseVisible = st.setUp && st.state != State::Starting && st.state != State::CannotStart && !heldByProgram;
    v.pauseIsResume = st.setUp && st.state == State::Paused && !heldByProgram;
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
            if (secs < 60) when = QCoreApplication::translate("jd::StatusModel", "Checked just now");
            else if (secs < 3600) {
                const qint64 m = secs / 60;
                when = m == 1 ? QCoreApplication::translate("jd::StatusModel", "Checked %1 minute ago").arg(locale.toString(m)) : QCoreApplication::translate("jd::StatusModel", "Checked %1 minutes ago").arg(locale.toString(m));
            } else if (st.lastChecked.date() == now.date()) when = QCoreApplication::translate("jd::StatusModel", "Last checked at %1").arg(dayAndTime(st.lastChecked, now, locale));
            else when = QCoreApplication::translate("jd::StatusModel", "Last checked %1").arg(dayAndTime(st.lastChecked, now, locale));
        }
        v.detail = when.isEmpty() ? v.files : when + QStringLiteral(" · ") + v.files;
        if (st.lastChecked.isValid()) {
            const qint64 ms = std::max<qint64>(0, st.lastChecked.msecsTo(now));
            if (ms < 3600 * 1000) v.nextChangeMs = (ms / 60000 + 1) * 60000 - ms;   // (the minute turns over)
            else if (st.lastChecked.date() == now.date()) v.nextChangeMs = now.msecsTo(QDateTime(now.date().addDays(1), QTime(0, 0)));   // (the date is added)
        }
        break;
    }
    case State::Syncing: {
        if (st.restoring) break;   // (the headline says it; the restore's own screen has the file count)
        v.showProgress = true;
        const bool byBytes = st.bytesTotal > 0;
        const qint64 total = byBytes ? st.bytesTotal : st.filesTotal;
        if (total > 0) v.permille = int(std::clamp<qint64>(byBytes ? st.bytesDone : st.filesDone, 0, total) * 1000 / total);
        if (st.filesTotal > 0) {
            const qint64 done = std::clamp<qint64>(st.filesDone, 0, st.filesTotal);
            const QString a = locale.toString(done), b = locale.toString(st.filesTotal);
            const bool one = st.filesTotal == 1;
            v.activity = st.uploading ? (one ? QCoreApplication::translate("jd::StatusModel", "Uploading %1 of %2 file").arg(a, b) : QCoreApplication::translate("jd::StatusModel", "Uploading %1 of %2 files").arg(a, b))
                                      : (one ? QCoreApplication::translate("jd::StatusModel", "Downloading %1 of %2 file").arg(a, b) : QCoreApplication::translate("jd::StatusModel", "Downloading %1 of %2 files").arg(a, b));
        } else {
            v.activity = st.uploading ? QCoreApplication::translate("jd::StatusModel", "Uploading files") : QCoreApplication::translate("jd::StatusModel", "Downloading files");
        }
        if (byBytes) {   // (what the bar shows, with its percent)
            const qint64 done = std::clamp<qint64>(st.bytesDone, 0, st.bytesTotal);
            v.amount = QCoreApplication::translate("jd::StatusModel", "%1 of %2").arg(sizeText(done, locale), sizeText(st.bytesTotal, locale)) + QStringLiteral(" · ") +
                       locale.toString(v.permille / 10) + locale.percent();
        }
        if (!st.currentFile.isEmpty()) {   // (the file in flight; when the engine names none, the one finished last)
            v.current = st.uploading ? QCoreApplication::translate("jd::StatusModel", "Uploading “%1”").arg(st.currentFile) : QCoreApplication::translate("jd::StatusModel", "Downloading “%1”").arg(st.currentFile);
        } else if (!st.lastFile.isEmpty()) {
            if (st.lastFileKind == RecentEntry::Deleted) v.current = QCoreApplication::translate("jd::StatusModel", "Removed “%1”").arg(st.lastFile);
            else v.current = st.uploading ? QCoreApplication::translate("jd::StatusModel", "Uploaded “%1”").arg(st.lastFile) : QCoreApplication::translate("jd::StatusModel", "Downloaded “%1”").arg(st.lastFile);
        }
        {   // "Syncing · Uploading 23 of 214 files · about 6 minutes left" (the time only when it is steady, as the headline has it)
            SyncStatus bare = st;
            bare.filesLeft = 0;
            bare.secondsLeft = -1;
            v.trayLine = bare.sentence(locale);
            if (!v.activity.isEmpty()) v.trayLine += QStringLiteral(" · ") + v.activity;
            if (st.secondsLeft >= 0 && !st.leftIsEstimate) v.trayLine += QStringLiteral(" · ") + QCoreApplication::translate("jd::SyncStatus", "%1 left").arg(timeLeftText(st.secondsLeft, locale));
        }
        break;
    }
    case State::Paused: {
        if (st.heldByApp) v.detail = st.heldReason.isEmpty() ? QCoreApplication::translate("jd::StatusModel", "Paused by JeffDrive. It will go on by itself.")
                                                            : QCoreApplication::translate("jd::StatusModel", "Paused by JeffDrive because %1. It will go on by itself.").arg(st.heldReason);
        else if (!st.pausedUntil.isValid()) v.detail = QCoreApplication::translate("jd::StatusModel", "Paused by you. It stays paused until you resume.");
        else if (st.pausedUntil.date() == now.date()) v.detail = QCoreApplication::translate("jd::StatusModel", "Paused by you. Resumes at %1.").arg(locale.toString(st.pausedUntil.time(), QLocale::ShortFormat));
        else v.detail = QCoreApplication::translate("jd::StatusModel", "Paused by you. Resumes %1 at %2.").arg(locale.toString(st.pausedUntil.date(), QLocale::LongFormat), locale.toString(st.pausedUntil.time(), QLocale::ShortFormat));
        break;
    }
    case State::NotConnected: {
        v.detail = QCoreApplication::translate("jd::StatusModel", "JeffDrive will sync when the connection is back.");
        QStringList parts;
        if (st.notConnectedSince.isValid()) parts << QCoreApplication::translate("jd::StatusModel", "Not connected since %1.").arg(dayAndTime(st.notConnectedSince, now, locale));
        if (st.retryAt.isValid()) {
            const qint64 ms = now.msecsTo(st.retryAt);
            if (ms <= 0) parts << QCoreApplication::translate("jd::StatusModel", "Trying again now.");
            else {
                const qint64 secs = (ms + 999) / 1000;
                v.nextChangeMs = ms - (secs - 1) * 1000;   // (the second turns over)
                parts << (secs == 1 ? QCoreApplication::translate("jd::StatusModel", "Trying again in %1 second.").arg(locale.toString(secs)) : QCoreApplication::translate("jd::StatusModel", "Trying again in %1 seconds.").arg(locale.toString(secs)));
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

void PassTotals::update(bool inPass, bool uploading, qint64 filesLeft, qint64 bytesLeft)
{
    if (!inPass || (m_in && uploading != m_uploading)) {   // (a pass the other way is a new pass)
        m_in = false;
        m_files = m_bytes = m_filesDone = m_bytesDone = 0;
        if (!inPass) return;
    }
    m_in = true;
    m_uploading = uploading;
    // What is done never goes back; a plan that grows (more files found, more changes made) only grows the total.
    m_filesDone = std::max(m_filesDone, m_files - filesLeft);
    m_bytesDone = std::max(m_bytesDone, m_bytes - bytesLeft);
    m_files = std::max(m_files, m_filesDone + filesLeft);
    m_bytes = std::max(m_bytes, m_bytesDone + bytesLeft);
}

} // namespace jd
