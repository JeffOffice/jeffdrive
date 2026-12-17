#include "historymodel.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace jd {

namespace {

QString tr(const char *s) { return QCoreApplication::translate("jd::HistoryModel", s); }

// The time and size text of some locales hold no-break spaces; the screens and tests get plain ones.
QString plain(QString s)
{
    s.replace(QChar(0x202F), QLatin1Char(' '));
    s.replace(QChar(0x00A0), QLatin1Char(' '));
    return s;
}

QString quoted(const QString &s) { return QString::fromUtf8("\xE2\x80\x9C") + s + QString::fromUtf8("\xE2\x80\x9D"); }
QString quoted(const std::string &s) { return quoted(QString::fromStdString(s)); }

QString timeOf(const QDateTime &at, const QLocale &locale) { return plain(locale.toString(at.time(), locale.timeFormat(QLocale::ShortFormat))); }

QString dateOf(const QDateTime &at, const QDateTime &now, const QLocale &locale)
{
    return locale.toString(at.date(), at.date().year() == now.date().year() ? QStringLiteral("MMMM d") : QStringLiteral("MMMM d, yyyy"));
}

QString localeN(quint64 n, const QLocale &l) { return l.toString(n); }

QString sizeText(qint64 bytes, const QLocale &locale)
{
    return plain(locale.formattedDataSize(bytes, 1, QLocale::DataSizeTraditionalFormat));
}

// What the bucket says and nothing else: a version is never called unavailable for its age (nothing is removed by age).
Avail availOf(Availability a)
{
    if (a == Availability::No) return Avail::NotAvailable;
    if (a == Availability::Unknown) return Avail::MayNotBeAvailable;
    return Avail::Available;
}

QString availText(Avail a)
{
    if (a == Avail::NotAvailable) return tr("Not available");
    if (a == Avail::MayNotBeAvailable) return tr("May not be available");
    return {};
}

// "Kept until December 24": only where a retention that is not Forever promises the item (keptUntilMs is 0 otherwise) and the day has not come.
QString keptText(int64_t keptUntilMs, const QDateTime &now, const QTimeZone &zone, const QLocale &locale)
{
    if (keptUntilMs <= 0) return {};
    const QDateTime until = QDateTime::fromMSecsSinceEpoch(keptUntilMs, zone);
    if (until <= now) return {};
    return QCoreApplication::translate("jd::HistoryModel", "Kept until %1").arg(dateOf(until, now.toTimeZone(zone), locale));
}

Fate fateOfStatus(const Status &s) { return s.code == Status::Paused ? Fate::NotRunning : Fate::Failed; }

// What a worker hands back for each kind of request.
struct VersionsR {
    Status status;
    VersionPage page;
};
struct DeletedR {
    Status status;
    DeletedPage page;
};
struct PreviewR {
    Status status;
    DiffTotals totals;
    QStringList unavailable;
    bool cancelled = false;
};
struct NoneR {};

} // namespace

namespace detail {
struct RestoreR {
    RestoreOutcome single;
    FolderRestore folder;
    bool isFolder = false;
};
} // namespace detail
using detail::RestoreR;

struct HistoryModel::Token {
    std::atomic<bool> stop{false};
};

// What a restore tells the window while it runs; written on the runner's thread, read on the window's.
struct HistoryModel::Core {
    SyncRunner *runner = nullptr;
    HistoryOptions hopts;
    std::function<void()> onTask;
    std::function<bool(const std::string &, const std::string &)> killAt;
    bool drivePolicy = true;
    std::chrono::steady_clock::time_point retentionAt{};
    bool haveRetention = false;
    std::unique_ptr<History> hist;   // made and used on the runner's thread only (it keeps the as-of view between a preview and its apply)
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> q;
    bool quit = false;
    std::thread th;

    History &history(Device &d)
    {
        if (!hist) {
            hist = std::make_unique<History>(d, hopts);
            if (killAt) hist->killAt = killAt;
        }
        // The drive's effective retention, asked for at most once a minute (a request or two to the bucket).
        const auto now = std::chrono::steady_clock::now();
        if (drivePolicy && (!haveRetention || now - retentionAt > std::chrono::seconds(60))) {
            hist->refreshRetention();
            retentionAt = now;
            haveRetention = true;
        }
        return *hist;
    }
    void enqueue(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> lock(m);
            if (quit) return;
            q.push_back(std::move(job));
        }
        cv.notify_one();
    }
    void loop()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(m);
                cv.wait(lock, [&] { return quit || !q.empty(); });
                if (quit) return;   // what waits is dropped
                job = std::move(q.front());
                q.pop_front();
            }
            job();
        }
    }
    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(m);
            quit = true;
            q.clear();
        }
        cv.notify_all();
        if (th.joinable()) th.join();
    }
};

namespace {
// The progress of one restore: the engine's callback (runner thread) writes it; the window reads it.
struct Prog {
    std::atomic<quint64> filesDone{0}, bytesDone{0};
    std::atomic<quint64> filesTotal{0}, bytesTotal{0};   // the engine may say them (restoreDeletedFolder) after the job started
    std::mutex m;
    QString current;
    std::vector<std::pair<QString, QString>> kept;   // path, keptAs
    qint64 lastPost = -1;
};
} // namespace

HistoryModel::HistoryModel(SyncRunner *runner, Options options, QObject *parent) : QObject(parent), m_o(std::move(options)), m_runner(runner)
{
    init();
}

HistoryModel::HistoryModel(SyncRunner *runner, QObject *parent) : QObject(parent), m_runner(runner)
{
    init();
}

void HistoryModel::init()
{
    if (!m_o.steadyMs)
        m_o.steadyMs = [] {
            return qint64(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        };
    if (m_o.pageSize < 1) m_o.pageSize = 50;
    m_alive = std::make_shared<bool>(true);
    m_core = std::make_unique<Core>();
    m_core->runner = m_runner;
    m_core->hopts = m_o.engine;
    m_core->drivePolicy = m_o.drivePolicy;
    m_core->onTask = m_o.onTask;
    m_core->killAt = m_o.killAt;
    Core *core = m_core.get();
    core->th = std::thread([core] { core->loop(); });
    m_watch = new QTimer(this);
    m_watch->setInterval(m_o.watchMs);
    connect(m_watch, &QTimer::timeout, this, &HistoryModel::checkDrive);
    qRegisterMetaType<jd::DayPreview>();
    qRegisterMetaType<jd::RestoreProgress>();
    qRegisterMetaType<jd::RestoreReport>();
}

HistoryModel::~HistoryModel()
{
    *m_alive = false;   // nothing the jobs post from now on reaches this object
    if (m_restoreToken) m_restoreToken->stop = true;
    if (m_previewToken) m_previewToken->stop = true;
    m_core->stop();
}

QDateTime HistoryModel::nowTime() const
{
    const QDateTime t = m_o.now ? m_o.now() : QDateTime::currentDateTime();
    return t.toTimeZone(m_o.zone);
}

void HistoryModel::post(std::function<void()> fn)
{
    QCoreApplication *app = QCoreApplication::instance();
    if (!app) return;
    std::shared_ptr<bool> alive = m_alive;
    QMetaObject::invokeMethod(app, [alive, fn = std::move(fn)] { if (*alive) fn(); }, Qt::QueuedConnection);
}

// Runs `work` as a task on the runner's thread (from this model's thread, so the window never waits), then `done` on the window thread.
template <class R>
void HistoryModel::submit(std::shared_ptr<Token> token, std::function<R(History &)> work, std::function<void(Fate, const QString &, R &)> done)
{
    Core *core = m_core.get();
    std::shared_ptr<bool> alive = m_alive;
    auto doneP = std::make_shared<std::function<void(Fate, const QString &, R &)>>(std::move(done));
    HistoryModel *self = this;
    core->enqueue([core, alive, token, work = std::move(work), doneP, self]() mutable {
        (void)token;
        auto result = std::make_shared<R>();
        Fate fate = Fate::Done;
        QString detail;
        if (!core->runner) {
            fate = Fate::NotConnected;
        } else {
            std::string failure;
            const TaskResult t = core->runner->runTask(
                [&](Device &dev) {
                    if (core->onTask) core->onTask();
                    *result = work(core->history(dev));
                },
                &failure);
            if (t == TaskResult::NotRun) fate = Fate::NotRunning;
            else if (t == TaskResult::Failed) {
                fate = Fate::Failed;
                detail = QString::fromStdString(failure);
            }
        }
        QCoreApplication *app = QCoreApplication::instance();
        if (!app) return;
        QMetaObject::invokeMethod(
            app, [alive, doneP, result, fate, detail, self] {
                if (*alive) (*doneP)(fate, detail, *result);
            },
            Qt::QueuedConnection);
    });
}

// ---- words

QString HistoryModel::whenText(const QDateTime &at, const QDateTime &now, const QLocale &locale)
{
    if (!at.isValid()) return {};
    const QDateTime n = now.toTimeZone(at.timeZone());
    const QString time = timeOf(at, locale);
    if (at.date() == n.date()) return tr("Today, %1").arg(time);
    if (at.date().addDays(1) == n.date()) return tr("Yesterday, %1").arg(time);
    return tr("%1, %2").arg(dateOf(at, n, locale), time);
}

QString HistoryModel::momentText(const QDateTime &at, const QDateTime &now, const QLocale &locale)
{
    if (!at.isValid()) return {};
    return tr("%1 at %2").arg(dateOf(at, now.toTimeZone(at.timeZone()), locale), timeOf(at, locale));
}

QString HistoryModel::filesText(quint64 n, const QLocale &locale)
{
    const QString num = locale.toString(n);
    return n == 1 ? tr("%1 file").arg(num) : tr("%1 files").arg(num);
}

QString HistoryModel::fateSentence(Fate fate, const QString &detail)
{
    switch (fate) {
    case Fate::Done: return {};
    case Fate::NotConnected: return tr("JeffDrive is not connected to a drive, so history is not available.");
    case Fate::NotRunning: return tr("JeffDrive is not running right now, so history is not available. Start JeffDrive and try again.");
    case Fate::Failed: break;
    }
    const QString base = tr("JeffDrive ran into a problem and could not finish this. Nothing more was changed.");
    return detail.isEmpty() ? base : base + QLatin1Char(' ') + tr("Details: %1").arg(detail);
}

QString HistoryModel::outcomeSentence(const RestoreOutcome &o)
{
    const QString name = quoted(o.path);
    switch (o.result) {
    case RestoreResult::Restored:
        if (!o.keptAs.empty())
            return tr("Restored %1. Your changes to it had not been synced yet, so they were kept as %2.").arg(name, quoted(o.keptAs));
        return tr("Restored %1.").arg(name);
    case RestoreResult::AlreadyThere: return tr("%1 already has exactly this content, so nothing changed.").arg(name);
    case RestoreResult::NoSuchVersion: return tr("That version is no longer in the drive, so %1 was not restored.").arg(name);
    case RestoreResult::MissingPiece:
        return tr("Part of this version is missing from the drive, so %1 was not restored. The file on this computer was not changed.").arg(name);
    case RestoreResult::NoSpace: return tr("This computer does not have enough free space to restore %1. Free some space and try again.").arg(name);
    case RestoreResult::NameNotAllowed: {
        QString s = tr("%1 has a name this drive does not allow, so it was not restored.").arg(name);
        if (o.fault == PathFault::TooLong) s += QLatin1Char(' ') + tr("The name is too long.");
        else if (o.fault == PathFault::SystemName) s += QLatin1Char(' ') + tr("Some computers do not allow that name.");
        return s;
    }
    case RestoreResult::OutsideFolder: return tr("%1 would land outside the JeffDrive folder, so it was not restored.").arg(name);
    case RestoreResult::InTheWay:
        if (o.driveFolder) return tr("The drive has a folder named %1 that holds files this computer leaves out, so the file was not restored.").arg(name);
        return tr("Something is in the way of %1: a file where a folder must go, or a folder where the file goes. Move it and try again.").arg(name);
    case RestoreResult::Failed:
        if (o.detail.empty()) return tr("%1 could not be restored.").arg(name);
        return tr("%1 could not be restored: %2").arg(name, QString::fromStdString(o.detail));
    case RestoreResult::Cancelled:
    case RestoreResult::Killed: return tr("Stopped before %1 was restored.").arg(name);
    case RestoreResult::MovedToDeleted: return tr("%1 moved to Deleted Files.").arg(name);
    case RestoreResult::NewerKept: return tr("%1 has changes that are not saved to the drive yet, so it stays in place.").arg(name);
    case RestoreResult::LeftOut: return tr("This name is on this computer's Leave Out list. Remove it from the list in Settings to restore the file here.");
    case RestoreResult::FolderEmpty: return folderEmptySentence();
    }
    return tr("%1 could not be restored.").arg(name);
}

QString HistoryModel::folderEmptySentence()
{
    return tr("This folder is empty, so nothing can be restored into it. Reconnect the disk, or choose Delete All on the Drives page.");
}

QString HistoryModel::outOfDateText() const
{
    return tr("The drive has changed since this list was read, so it may be out of date. Open it again to refresh it.");
}

// ---- state

void HistoryModel::setProblem(Fate fate, const QString &detail)
{
    const HistoryProblem p{fate, fateSentence(fate, detail)};
    const bool changed = p.fate != m_problem.fate || p.sentence != m_problem.sentence;
    m_problem = p;
    if (changed) Q_EMIT problemChanged();
}

void HistoryModel::clearProblem()
{
    if (m_problem.fate == Fate::Done && m_problem.sentence.isEmpty()) return;
    m_problem = {};
    Q_EMIT problemChanged();
}

void HistoryModel::markBaseline()
{
    if (m_runner) {
        const RunnerStatus st = m_runner->status();
        m_baseGeneration = st.driveGeneration;
    }
    m_haveBaseline = true;
    if (m_outOfDate) {
        m_outOfDate = false;
        Q_EMIT outOfDateChanged();
    }
    if (!m_watch->isActive()) m_watch->start();
}

void HistoryModel::checkDrive()
{
    if (!m_runner || !m_haveBaseline || m_outOfDate) return;
    const RunnerStatus st = m_runner->status();
    if (st.driveGeneration != m_baseGeneration) {
        m_outOfDate = true;
        Q_EMIT outOfDateChanged();
    }
}

VersionRow HistoryModel::rowOf(const VersionInfo &v, const QDateTime &now) const
{
    VersionRow r;
    r.when = QDateTime::fromMSecsSinceEpoch(v.timeMs, m_o.zone);
    r.whenText = whenText(r.when, now, m_o.locale);
    r.size = qint64(v.size);
    r.sizeText = sizeText(r.size, m_o.locale);
    r.computer = QString::fromStdString(v.computer);
    r.current = v.isCurrent;
    r.isDelete = v.isDelete;
    r.avail = availOf(v.available);
    r.availText = availText(r.avail);
    r.keptText = keptText(v.keptUntilMs, now, m_o.zone, m_o.locale);
    return r;
}

DeletedRow HistoryModel::rowOf(const DeletedFile &d, const QDateTime &now) const
{
    DeletedRow r;
    r.path = QString::fromStdString(d.path);
    const int slash = r.path.lastIndexOf(QLatin1Char('/'));
    r.name = slash < 0 ? r.path : r.path.mid(slash + 1);
    r.folder = slash < 0 ? QString() : r.path.left(slash);
    r.when = QDateTime::fromMSecsSinceEpoch(d.deletedAtMs, m_o.zone);
    r.whenText = whenText(r.when, now, m_o.locale);
    r.computer = QString::fromStdString(d.computer);
    r.size = qint64(d.lastSize);
    r.sizeText = sizeText(r.size, m_o.locale);
    r.avail = availOf(d.available);
    r.availText = availText(r.avail);
    r.keptText = keptText(d.keptUntilMs, now, m_o.zone, m_o.locale);
    return r;
}

// ---- Version History

void HistoryModel::openVersions(const QString &path)
{
    ++m_versionsGen;
    m_versions.clear();
    m_versionIds.clear();
    m_versionsPath = path;
    m_versionsTotal = m_versionsHave = 0;
    m_versionsLoading = true;
    markBaseline();
    Q_EMIT versionsChanged();
    const quint64 gen = m_versionsGen;
    const std::string p = path.toStdString();
    const size_t limit = size_t(m_o.pageSize);
    submit<VersionsR>(
        nullptr,
        [p, limit](History &h) {
            VersionsR r;
            auto v = h.versions(p, 0, limit);
            r.status = v.status;
            if (v.ok()) r.page = std::move(v.value);
            return r;
        },
        [this, gen](Fate fate, const QString &detail, VersionsR &r) {
            if (gen != m_versionsGen) return;
            m_versionsLoading = false;
            if (fate != Fate::Done || !r.status.ok()) {
                const Fate f = fate != Fate::Done ? fate : fateOfStatus(r.status);
                const QString d = fate != Fate::Done ? detail : QString::fromStdString(r.status.message);
                setProblem(f, d);
                Q_EMIT listFailed(m_problem.sentence);
                Q_EMIT versionsChanged();
                return;
            }
            clearProblem();
            const QDateTime now = nowTime();
            for (const VersionInfo &v : r.page.items) {
                m_versions.push_back(rowOf(v, now));
                m_versionIds.push_back(v.id);
            }
            m_versionsTotal = qint64(r.page.total);
            m_versionsHave = qint64(m_versions.size());
            Q_EMIT versionsChanged();
        });
}

void HistoryModel::moreVersions()
{
    if (m_versionsLoading || !versionsHaveMore()) return;
    m_versionsLoading = true;
    const quint64 gen = m_versionsGen;
    const std::string p = m_versionsPath.toStdString();
    const uint64_t offset = uint64_t(m_versionsHave);
    const size_t limit = size_t(m_o.pageSize);
    submit<VersionsR>(
        nullptr,
        [p, offset, limit](History &h) {
            VersionsR r;
            auto v = h.versions(p, offset, limit);
            r.status = v.status;
            if (v.ok()) r.page = std::move(v.value);
            return r;
        },
        [this, gen](Fate fate, const QString &detail, VersionsR &r) {
            if (gen != m_versionsGen) return;
            m_versionsLoading = false;
            if (fate != Fate::Done || !r.status.ok()) {
                setProblem(fate != Fate::Done ? fate : fateOfStatus(r.status), fate != Fate::Done ? detail : QString::fromStdString(r.status.message));
                Q_EMIT listFailed(m_problem.sentence);
                Q_EMIT versionsChanged();
                return;
            }
            clearProblem();
            const QDateTime now = nowTime();
            for (const VersionInfo &v : r.page.items) {
                m_versions.push_back(rowOf(v, now));
                m_versionIds.push_back(v.id);
            }
            m_versionsTotal = qint64(r.page.total);
            m_versionsHave = qint64(m_versions.size());
            Q_EMIT versionsChanged();
        });
}

// ---- Deleted Files

void HistoryModel::openDeleted(const QString &folder)
{
    ++m_deletedGen;
    m_deleted.clear();
    m_deletedFolder = folder;
    m_deletedTotal = 0;
    m_deletedMore = false;
    m_deletedNext = DeletedCursor();
    m_deletedLoading = true;
    markBaseline();
    Q_EMIT deletedChanged();
    const quint64 gen = m_deletedGen;
    const std::string f = folder.toStdString();
    const size_t limit = size_t(m_o.pageSize);
    submit<DeletedR>(
        nullptr,
        [f, limit](History &h) {
            DeletedR r;
            auto d = h.deleted(f, DeletedCursor(), limit);
            r.status = d.status;
            if (d.ok()) r.page = std::move(d.value);
            return r;
        },
        [this, gen](Fate fate, const QString &detail, DeletedR &r) {
            if (gen != m_deletedGen) return;
            m_deletedLoading = false;
            if (fate != Fate::Done || !r.status.ok()) {
                setProblem(fate != Fate::Done ? fate : fateOfStatus(r.status), fate != Fate::Done ? detail : QString::fromStdString(r.status.message));
                Q_EMIT listFailed(m_problem.sentence);
                Q_EMIT deletedChanged();
                return;
            }
            clearProblem();
            const QDateTime now = nowTime();
            for (const DeletedFile &d : r.page.items) m_deleted.push_back(rowOf(d, now));
            m_deletedTotal = qint64(r.page.total);
            m_deletedMore = r.page.more;
            m_deletedNext = r.page.next;
            Q_EMIT deletedChanged();
        });
}

void HistoryModel::moreDeleted()
{
    if (m_deletedLoading || !m_deletedMore) return;
    m_deletedLoading = true;
    const quint64 gen = m_deletedGen;
    const std::string f = m_deletedFolder.toStdString();
    const DeletedCursor cursor = m_deletedNext;
    const size_t limit = size_t(m_o.pageSize);
    submit<DeletedR>(
        nullptr,
        [f, cursor, limit](History &h) {
            DeletedR r;
            auto d = h.deleted(f, cursor, limit);
            r.status = d.status;
            if (d.ok()) r.page = std::move(d.value);
            return r;
        },
        [this, gen](Fate fate, const QString &detail, DeletedR &r) {
            if (gen != m_deletedGen) return;
            m_deletedLoading = false;
            if (fate != Fate::Done || !r.status.ok()) {
                setProblem(fate != Fate::Done ? fate : fateOfStatus(r.status), fate != Fate::Done ? detail : QString::fromStdString(r.status.message));
                Q_EMIT listFailed(m_problem.sentence);
                Q_EMIT deletedChanged();
                return;
            }
            clearProblem();
            const QDateTime now = nowTime();
            for (const DeletedFile &d : r.page.items) m_deleted.push_back(rowOf(d, now));
            m_deletedTotal = qint64(r.page.total);
            m_deletedMore = r.page.more;
            m_deletedNext = r.page.next;
            Q_EMIT deletedChanged();
        });
}

// ---- restores

Started HistoryModel::refuseIfBusy(bool forPreview) const
{
    if (m_restoring) return {false, tr("Another restore is still running. Wait for it to finish, or stop it first.")};
    if (!forPreview && otherWork) {
        const QString other = otherWork();
        if (!other.isEmpty()) return {false, other};
    }
    if (m_previewing) {
        if (forPreview) return {false, tr("A preview is still being prepared. Wait for it to finish, or cancel it first.")};
        return {false, tr("A preview is still being prepared. Wait for it to finish, or cancel it first.")};
    }
    return {true, {}};
}

void HistoryModel::startRestore(RestoreReport::Kind kind, std::shared_ptr<Token> token)
{
    m_restoring = true;
    m_restoreKind = kind;
    m_restoreToken = std::move(token);
    Q_EMIT busyChanged();
    Q_EMIT restoreStarted();
}

void HistoryModel::cancelRestore()
{
    if (m_restoring && m_restoreToken) m_restoreToken->stop = true;
}

void HistoryModel::deliverProgress(const RestoreProgress &p)
{
    if (m_restoring) Q_EMIT restoreProgress(p);
}

namespace {

QString progressText(quint64 done, quint64 total, const QLocale &locale)
{
    if (total == 0) return tr("%1 restored so far").arg(HistoryModel::filesText(done, locale));
    return total == 1 ? tr("Restoring %1 of %2 file").arg(locale.toString(done), locale.toString(total))
                      : tr("Restoring %1 of %2 files").arg(locale.toString(done), locale.toString(total));
}

RestoreProgress snapshot(Prog &p, const QLocale &locale)
{
    RestoreProgress s;
    s.filesDone = p.filesDone;
    s.bytesDone = p.bytesDone;
    s.filesTotal = p.filesTotal;
    s.bytesTotal = p.bytesTotal;
    {
        std::lock_guard<std::mutex> lock(p.m);
        s.current = p.current;
    }
    s.text = progressText(s.filesDone, s.filesTotal, locale);
    return s;
}

} // namespace

// The one place every restore (one file, a copy, a deleted file, a folder, a day) is started: it runs `act` on the runner's thread with a
// control that counts, throttles, and can be cancelled, then turns what came back into a report.
void HistoryModel::finishRestore(const RestoreReport &report)
{
    m_restoring = false;
    m_restoreToken.reset();
    Q_EMIT busyChanged();
    Q_EMIT restoreFinished(report);
}

namespace {

// What the engine says it did with newer files (FolderRestore::movedToDeleted and ::newerKept).
struct NewerCounts {
    quint64 movedToDeleted = 0;
    quint64 newerKept = 0;
};
NewerCounts newerCountsOf(const FolderRestore &f) { return {f.movedToDeleted, f.newerKept}; }

QString keptSentence(const QString &path, const QString &keptAs)
{
    return tr("Your changes to %1 had not been synced yet, so they were kept as %2.").arg(quoted(path), quoted(keptAs));
}

RestoreReport buildReport(RestoreReport::Kind kind, Fate fate, const QString &detail, const RestoreR &r, Prog &prog, const QLocale &locale)
{
    RestoreReport rep;
    rep.kind = kind;
    const quint64 total = prog.filesTotal;
    {
        std::lock_guard<std::mutex> lock(prog.m);
        for (const auto &k : prog.kept) rep.keptCopies << k.second;
    }
    if (fate != Fate::Done) {
        rep.state = fate == Fate::NotConnected ? RestoreReport::State::NotConnected
                    : fate == Fate::NotRunning ? RestoreReport::State::NotRunning
                                               : RestoreReport::State::Failed;
        rep.headline = HistoryModel::fateSentence(fate, detail);
        rep.restored = prog.filesDone;
        rep.bytes = prog.bytesDone;
        if (rep.restored > 0) rep.details << tr("%1 restored before it stopped.").arg(HistoryModel::filesText(rep.restored, locale));
        return rep;
    }
    if (!r.isFolder) {
        const RestoreOutcome &o = r.single;
        const bool cancelled = o.result == RestoreResult::Cancelled || o.result == RestoreResult::Killed;
        rep.state = cancelled ? RestoreReport::State::Cancelled : RestoreReport::State::Done;
        rep.canContinue = cancelled;
        rep.restored = o.result == RestoreResult::Restored ? 1 : 0;
        rep.bytes = o.result == RestoreResult::Restored ? o.bytes : 0;
        if (!cancelled && o.result != RestoreResult::Restored && o.result != RestoreResult::AlreadyThere) rep.notRestored = 1;
        if (!o.keptAs.empty()) rep.keptCopies = QStringList{QString::fromStdString(o.keptAs)};
        if (kind == RestoreReport::Kind::Copy && o.result == RestoreResult::Restored) {
            rep.headline = tr("Saved a copy as %1.").arg(quoted(o.path));
            if (!o.keptAs.empty()) rep.headline += QLatin1Char(' ') + keptSentence(QString::fromStdString(o.path), QString::fromStdString(o.keptAs));
        } else {
            rep.headline = HistoryModel::outcomeSentence(o);
        }
        return rep;
    }
    const FolderRestore &f = r.folder;
    rep.restored = f.restored;
    rep.bytes = f.bytes;
    rep.moreFailures = f.failures.size() >= 1000;
    if (!f.status.ok()) {
        rep.restored = 0;
        rep.bytes = 0;
        if (f.driveChanged) {
            rep.state = RestoreReport::State::Refused;
            rep.headline = tr("Your drive changed after the preview, so nothing was restored. Preview again, then restore.");
        } else if (f.folderEmpty) {
            rep.state = RestoreReport::State::Refused;
            rep.headline = HistoryModel::folderEmptySentence();
        } else if (f.status.code == Status::Paused) {
            rep.state = RestoreReport::State::NotRunning;
            rep.headline = HistoryModel::fateSentence(Fate::NotRunning);
        } else {
            rep.state = RestoreReport::State::Failed;
            rep.headline = tr("The restore could not be done: %1").arg(QString::fromStdString(f.status.message));
        }
        return rep;
    }
    rep.notRestored = f.missingPiece + f.noSpace + f.badName + f.otherFailures;
    if (f.cancelled) {
        rep.state = RestoreReport::State::Cancelled;
        rep.canContinue = true;
        if (f.restored == 0) rep.headline = tr("Stopped before any file was restored. Run it again to continue.");
        else if (total == 0) rep.headline = tr("Stopped after restoring %1. Run it again to continue.").arg(HistoryModel::filesText(f.restored, locale));
        else if (total == 1) rep.headline = tr("Stopped after restoring %1 of %2 file. Run it again to continue.").arg(locale.toString(f.restored), locale.toString(total));
        else rep.headline = tr("Stopped after restoring %1 of %2 files. Run it again to continue.").arg(locale.toString(f.restored), locale.toString(total));
    } else {
        rep.state = RestoreReport::State::Done;
        if (f.restored > 0) rep.headline = tr("Restored %1.").arg(HistoryModel::filesText(f.restored, locale));
        else if (rep.notRestored > 0) rep.headline = tr("No files were restored.");
        else rep.headline = tr("Nothing needed restoring.");
    }
    {
        std::lock_guard<std::mutex> lock(prog.m);
        int listed = 0;
        for (const auto &k : prog.kept) {
            if (listed++ >= HistoryModel::kKeptListed) break;
            rep.details << keptSentence(k.first, k.second);
        }
        const qint64 more = qint64(prog.kept.size()) - HistoryModel::kKeptListed;
        if (more == 1) rep.details << tr("1 more kept copy was made next to its file.");
        else if (more > 1) rep.details << tr("%1 more kept copies were made next to their files.").arg(locale.toString(more));
    }
    if (f.missingPiece == 1) rep.details << tr("1 file could not be restored because part of it is missing from the drive.");
    else if (f.missingPiece > 1) rep.details << tr("%1 files could not be restored because part of each is missing from the drive.").arg(locale.toString(f.missingPiece));
    if (f.noSpace > 0) rep.details << tr("%1 could not be restored because this computer ran out of free space.").arg(HistoryModel::filesText(f.noSpace, locale));
    if (f.badName == 1) rep.details << tr("1 file could not be restored because its name is not allowed here.");
    else if (f.badName > 1) rep.details << tr("%1 files could not be restored because their names are not allowed here.").arg(locale.toString(f.badName));
    if (f.otherFailures > 0) {
        quint64 shown = 0;
        for (const RestoreOutcome &o : f.failures) {
            if (o.result == RestoreResult::MissingPiece || o.result == RestoreResult::NoSpace || o.result == RestoreResult::NameNotAllowed) continue;
            if (shown >= 5) break;
            rep.details << HistoryModel::outcomeSentence(o);
            ++shown;
        }
        if (f.otherFailures > shown) rep.details << tr("%1 more could not be restored.").arg(HistoryModel::filesText(f.otherFailures - shown, locale));
    }
    {
        const NewerCounts nc = newerCountsOf(f);
        if (nc.movedToDeleted > 0) rep.details << HistoryModel::movedSentence(nc.movedToDeleted, locale);
        if (nc.newerKept > 0) rep.details << HistoryModel::newerKeptSentence(nc.newerKept, locale);
    }
    if (f.leftOut > 0) rep.details << HistoryModel::leftOutSentence(f.leftOut, locale);
    if (f.alreadyThere == 1) rep.details << tr("1 file was already as it should be.");
    else if (f.alreadyThere > 1) rep.details << tr("%1 files were already as they should be.").arg(locale.toString(f.alreadyThere));
    return rep;
}

} // namespace


// ---- Restore to a Day: the words of the preview, and what the apply asks of the engine

// Newer files (files that did not exist then) move to Deleted Files. The preview says so, and applyOptions() below asks the engine
// for it: the two go together, or the preview would promise what the apply does not do.
static constexpr bool kNewerFilesMove = true;

// The one place the apply call's options are made.
static ApplyOptions applyOptions(const DriveStamp &stamp)
{
    ApplyOptions ao;
    ao.checkStamp = true;
    ao.stamp = stamp;
    ao.removeNewer = kNewerFilesMove;
    return ao;
}


QString HistoryModel::movedSentence(quint64 n, const QLocale &locale)
{
    return n == 1 ? tr("1 newer file moved to Deleted Files.") : tr("%1 newer files moved to Deleted Files.").arg(locale.toString(n));
}

QString HistoryModel::newerKeptSentence(quint64 n, const QLocale &locale)
{
    return n == 1 ? tr("1 newer file has changes that are not saved to the drive yet, so it was left in place.")
                  : tr("%1 newer files have changes that are not saved to the drive yet, so they were left in place.").arg(locale.toString(n));
}

QString HistoryModel::leftOutSentence(quint64 n, const QLocale &locale)
{
    return n == 1 ? tr("1 file on the Leave Out list was skipped.") : tr("%1 files on the Leave Out list were skipped.").arg(locale.toString(n));
}

std::vector<PreviewLine> HistoryModel::previewLines(const DayPreview &p, quint64 goBack, quint64 bringBack, quint64 newer, quint64 newerKept, quint64 unavailable,
                                                    bool newerMoves, const QLocale &loc)
{
    std::vector<PreviewLine> l;
    auto add = [&l](PreviewLine::Kind k, const QString &text) { l.push_back({k, text, k == PreviewLine::MovesToDeleted}); };
    if (p.nothingToDo) {
        add(PreviewLine::NothingToChange, tr("Nothing needs to change. Your files already match how they were on %1.").arg(p.momentText));
        return l;
    }
    if (p.folder.isEmpty()) add(PreviewLine::Opening, tr("Your JeffDrive folder will look the way it did on %1.").arg(p.momentText));
    else add(PreviewLine::Opening, tr("The folder %1 will look the way it did on %2.").arg(quoted(p.folder), p.momentText));
    if (goBack == 1) add(PreviewLine::GoBack, tr("1 file goes back to an older version."));
    else if (goBack > 1) add(PreviewLine::GoBack, tr("%1 go back to older versions.").arg(filesText(goBack, loc)));
    if (bringBack == 1) add(PreviewLine::BringBack, tr("1 deleted file comes back."));
    else if (bringBack > 1) add(PreviewLine::BringBack, tr("%1 deleted files come back.").arg(localeN(bringBack, loc)));
    if (newerMoves) {
        if (newer == 1) add(PreviewLine::MovesToDeleted, tr("1 file that did not exist then will move to Deleted Files. You can restore it from there."));
        else if (newer > 1) add(PreviewLine::MovesToDeleted, tr("%1 files that did not exist then will move to Deleted Files. You can restore each of them from there.").arg(localeN(newer, loc)));
        if (newerKept == 1) add(PreviewLine::NewerKept, tr("1 newer file has changes that are not saved to the drive yet, so it stays in place."));
        else if (newerKept > 1) add(PreviewLine::NewerKept, tr("%1 newer files have changes that are not saved to the drive yet, so they stay in place.").arg(localeN(newerKept, loc)));
    } else {
        if (newer == 1) add(PreviewLine::NewerLeft, tr("1 file that did not exist then is left as it is."));
        else if (newer > 1) add(PreviewLine::NewerLeft, tr("%1 files that did not exist then are left as they are.").arg(localeN(newer, loc)));
    }
    if (unavailable == 1) add(PreviewLine::CannotRestore, tr("1 file cannot be restored because part of it is no longer in the drive."));
    else if (unavailable > 1) add(PreviewLine::CannotRestore, tr("%1 files cannot be restored because part of each is no longer in the drive.").arg(localeN(unavailable, loc)));
    if (p.leftOutFiles == 1) add(PreviewLine::LeftOut, tr("1 file on this computer's Leave Out list will be skipped."));
    else if (p.leftOutFiles > 1) add(PreviewLine::LeftOut, tr("%1 files on this computer's Leave Out list will be skipped.").arg(localeN(p.leftOutFiles, loc)));
    if (p.downloadBytes > 0) add(PreviewLine::Download, tr("%1 will be downloaded.").arg(sizeText(qint64(p.downloadBytes), loc)));
    add(PreviewLine::Reassurance, tr("Nothing is removed for good. Today's versions stay in Version History, so you can undo this."));
    return l;
}

Started HistoryModel::launchRestore(RestoreReport::Kind kind, quint64 filesTotal, quint64 bytesTotal, std::function<RestoreR(History &, const RestoreControl &)> act)
{
    auto token = std::make_shared<Token>();
    auto prog = std::make_shared<Prog>();
    prog->filesTotal = filesTotal;
    prog->bytesTotal = bytesTotal;
    startRestore(kind, token);
    const QLocale locale = m_o.locale;
    const std::function<qint64()> steady = m_o.steadyMs;
    const qint64 gap = m_o.progressGapMs;
    HistoryModel *self = this;
    submit<RestoreR>(
        token,
        [act = std::move(act), token, prog, locale, steady, gap, self](History &h) {
            RestoreControl c;
            c.cancelled = [token] { return token->stop.load(); };
            // The file being worked on is named as it starts, and again as it finishes; the count moves only as files finish.
            auto note = [prog, locale, steady, gap, self](const QString &current, const RestoreOutcome *o) {
                bool send = false;
                {
                    std::lock_guard<std::mutex> lock(prog->m);
                    prog->current = current;
                    if (o && !o->keptAs.empty()) prog->kept.emplace_back(QString::fromStdString(o->path), QString::fromStdString(o->keptAs));
                    const qint64 now = steady();
                    if (prog->lastPost < 0 || now - prog->lastPost >= gap) {
                        prog->lastPost = now;
                        send = true;
                    }
                }
                if (send) {
                    const RestoreProgress s = snapshot(*prog, locale);
                    self->post([self, s] { self->deliverProgress(s); });
                }
            };
            c.onStart = [note](const std::string &path, uint64_t) { note(QString::fromStdString(path), nullptr); };
            c.onTotal = [prog](uint64_t files, uint64_t bytes) {
                prog->filesTotal = files;
                prog->bytesTotal = bytes;
            };
            c.onFile = [prog, note](const RestoreOutcome &o) {
                if (o.result == RestoreResult::Cancelled || o.result == RestoreResult::Killed) return;
                if (o.result != RestoreResult::MovedToDeleted && o.result != RestoreResult::NewerKept && o.result != RestoreResult::LeftOut) ++prog->filesDone;   // the total counts files restored
                if (o.result == RestoreResult::Restored) prog->bytesDone += o.bytes;
                note(QString::fromStdString(o.path), &o);
            };
            if (token->stop) {   // stopped while it waited its turn
                RestoreR r;
                r.single.result = RestoreResult::Cancelled;
                return r;
            }
            return act(h, c);
        },
        [this, kind, prog, locale](Fate fate, const QString &detail, RestoreR &r) {
            if (fate == Fate::Done && !r.isFolder && prog->filesDone == 0 && r.single.result != RestoreResult::Cancelled) {
                prog->filesDone = 1;
                if (r.single.result == RestoreResult::Restored) prog->bytesDone = r.single.bytes;
                std::lock_guard<std::mutex> lock(prog->m);
                prog->current = QString::fromStdString(r.single.path);
            }
            if (fate == Fate::Done) deliverProgress(snapshot(*prog, locale));
            finishRestore(buildReport(kind, fate, detail, r, *prog, locale));
        });
    return {true, {}};
}

Started HistoryModel::restoreVersion(int row)
{
    if (row < 0 || size_t(row) >= m_versions.size()) return {false, tr("Choose a version first.")};
    if (m_versions[size_t(row)].isDelete) return {false, tr("This entry is where the file was deleted, so there is nothing to restore from it.")};
    if (Started s = refuseIfBusy(false); !s.ok) return s;
    const VersionId id = m_versionIds[size_t(row)];
    const std::string path = m_versionsPath.toStdString();
    return launchRestore(RestoreReport::Kind::Version, 1, quint64(m_versions[size_t(row)].size), [id, path](History &h, const RestoreControl &c) {
        RestoreR r;
        r.single = h.restoreVersion(path, id, std::string(), c);
        return r;
    });
}

Started HistoryModel::saveVersionAs(int row, const QString &name)
{
    if (row < 0 || size_t(row) >= m_versions.size()) return {false, tr("Choose a version first.")};
    if (m_versions[size_t(row)].isDelete) return {false, tr("This entry is where the file was deleted, so there is nothing to restore from it.")};
    if (name.trimmed().isEmpty()) return {false, tr("Type a name for the copy first.")};
    if (Started s = refuseIfBusy(false); !s.ok) return s;
    const VersionId id = m_versionIds[size_t(row)];
    const std::string path = m_versionsPath.toStdString();
    const std::string as = name.toStdString();
    return launchRestore(RestoreReport::Kind::Copy, 1, quint64(m_versions[size_t(row)].size), [id, path, as](History &h, const RestoreControl &c) {
        RestoreR r;
        r.single = h.restoreVersion(path, id, as, c);
        return r;
    });
}

Started HistoryModel::restoreDeleted(int row)
{
    if (row < 0 || size_t(row) >= m_deleted.size()) return {false, tr("Choose a file first.")};
    if (Started s = refuseIfBusy(false); !s.ok) return s;
    const std::string path = m_deleted[size_t(row)].path.toStdString();
    return launchRestore(RestoreReport::Kind::DeletedFile, 1, quint64(m_deleted[size_t(row)].size), [path](History &h, const RestoreControl &c) {
        RestoreR r;
        r.single = h.restoreDeleted(path, std::string(), c);
        return r;
    });
}

Started HistoryModel::restoreDeletedFolder(const QString &folder)
{
    if (Started s = refuseIfBusy(false); !s.ok) return s;
    const std::string f = folder.toStdString();
    const quint64 total = m_deletedFolder == folder && m_deletedTotal > 0 ? quint64(m_deletedTotal) : 0;
    return launchRestore(RestoreReport::Kind::DeletedFolder, total, 0, [f](History &h, const RestoreControl &c) {
        RestoreR r;
        r.isFolder = true;
        r.folder = h.restoreDeletedFolder(f, c);
        return r;
    });
}

Started HistoryModel::applyDay(const DayPreview &p)
{
    if (!p.valid) return {false, tr("Preview what will change first, then restore.")};
    if (!p.canApply) return {false, tr("Nothing needs to change, so there is nothing to restore.")};
    if (Started s = refuseIfBusy(false); !s.ok) return s;
    const std::string f = p.folder.toStdString();
    const DriveStamp stamp = p.stamp;
    const int64_t ms = p.moment.toMSecsSinceEpoch();
    return launchRestore(RestoreReport::Kind::Day, p.goBackFiles + p.bringBackFiles, p.downloadBytes, [f, stamp, ms](History &h, const RestoreControl &c) {
        RestoreR r;
        r.isFolder = true;
        r.folder = h.applyAsOf(ms, f, applyOptions(stamp), c);
        return r;
    });
}

// ---- Restore to a Day: the preview

Started HistoryModel::previewDay(const QDateTime &moment, const QString &folder)
{
    if (!moment.isValid()) return {false, tr("Choose a day and time first.")};
    if (Started s = refuseIfBusy(true); !s.ok) return s;
    auto token = std::make_shared<Token>();
    m_previewToken = token;
    m_previewing = true;
    Q_EMIT busyChanged();
    markBaseline();
    const int64_t ms = moment.toMSecsSinceEpoch();
    const std::string f = folder.toStdString();
    submit<PreviewR>(
        token,
        [ms, f, token](History &h) {
            PreviewR r;
            if (token->stop) {
                r.cancelled = true;
                return r;
            }
            auto d = h.diffAsOf(ms, f, true, [&](const DiffItem &item) {
                if (item.kind != DiffItem::Newer && item.available != Availability::Yes && r.unavailable.size() < HistoryModel::kUnavailableListed)
                    r.unavailable << QString::fromStdString(item.path);
                return !token->stop.load();
            });
            r.status = d.status;
            if (d.ok()) r.totals = d.value;
            if (token->stop || (d.ok() && d.value.stopped)) {
                r.cancelled = true;
                h.dropAsOfView();
            }
            return r;
        },
        [this, token, moment, folder](Fate fate, const QString &detail, PreviewR &r) {
            if (m_previewToken == token) {
                m_previewToken.reset();
                m_previewing = false;
                Q_EMIT busyChanged();
            }
            if (fate != Fate::Done) {
                setProblem(fate, detail);
                Q_EMIT previewFailed(m_problem.sentence);
                return;
            }
            if (r.cancelled || token->stop) {   // (a cancel that came as the plan was finished still cancels it)
                Q_EMIT previewCancelled();
                return;
            }
            if (!r.status.ok()) {
                setProblem(fateOfStatus(r.status), QString::fromStdString(r.status.message));
                Q_EMIT previewFailed(m_problem.sentence);
                return;
            }
            clearProblem();
            const DiffTotals &t = r.totals;
            const QLocale &loc = m_o.locale;
            DayPreview p;
            p.valid = true;
            p.moment = moment;
            p.folder = folder;
            p.momentText = momentText(moment.toTimeZone(m_o.zone), nowTime(), loc);
            p.goBackFiles = t.goBackFiles;
            p.goBackBytes = t.goBackBytes;
            p.bringBackFiles = t.bringBackFiles;
            p.bringBackBytes = t.bringBackBytes;
            p.newerFiles = t.newerFiles;
            p.newerBytes = t.newerBytes;
            p.sameFiles = t.sameFiles;
            p.unavailableFiles = t.unavailableFiles;
            p.unavailableBytes = t.unavailableBytes;
            p.leftOutFiles = t.leftOutFiles;
            const quint64 want = t.goBackBytes + t.bringBackBytes;
            p.downloadBytes = want > t.unavailableBytes ? want - t.unavailableBytes : 0;
            p.unavailablePaths = r.unavailable;
            p.stamp = t.stamp;
            const quint64 moves = kNewerFilesMove ? t.newerFiles - std::min(t.newerFiles, t.newerUnsavedFiles) : 0;   // those that stay are counted apart
            p.nothingToDo = t.goBackFiles + t.bringBackFiles == 0 && moves == 0;
            p.canApply = !p.nothingToDo;
            p.explanation = previewLines(p, t.goBackFiles, t.bringBackFiles, kNewerFilesMove ? moves : t.newerFiles, t.newerUnsavedFiles, t.unavailableFiles, kNewerFilesMove, loc);
            for (const PreviewLine &pl : p.explanation) p.lines << pl.text;
            Q_EMIT previewReady(p);
        });
    return {true, {}};
}

void HistoryModel::cancelPreview()
{
    if (m_previewing && m_previewToken) m_previewToken->stop = true;
}

void HistoryModel::dropPreview()
{
    submit<NoneR>(
        nullptr, [](History &h) { h.dropAsOfView(); return NoneR(); }, [](Fate, const QString &, NoneR &) {});
}

} // namespace jd
