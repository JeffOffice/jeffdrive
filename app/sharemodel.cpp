#include "sharemodel.h"

#include "drivestore.h"
#include "partupload.h"
#include "s3store.h"
#include "share.h"
#include "synccontroller.h"
#include "syncstatus.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QMetaObject>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace jd {

namespace {

// What the engine's S3 store needs of this model's options, copied into each job (a job never reaches back into the model).
struct Env {
    std::function<std::unique_ptr<S3Store>(QString *)> open;
    std::function<int64_t()> now;
};

struct Opened {
    std::unique_ptr<S3Store> store;
    ShareClock clock;
    ShareProblem problem;
};

// The sentence for each kind, in the one place.
ShareProblem problemOf(ShareProblemKind kind)
{
    return {kind, ShareModel::problemSentence(kind)};
}

// The store, and the clock measured against the service. A store that cannot be had, or clocks that disagree, come back as the problem.
Opened openAndMeasure(const Env &env, bool refuseOnClock)
{
    Opened o;
    QString error;
    try {
        o.store = env.open ? env.open(&error) : nullptr;
    } catch (...) {
        o.store.reset();
    }
    if (!o.store) {
        o.problem = problemOf(error == QLatin1String("not-s3") ? ShareProblemKind::NotSupported : ShareProblemKind::NotConnected);
        return o;
    }
    o.clock = measureClock(*o.store, env.now());
    if (refuseOnClock && (o.clock.offset > kMaxClockDisagreeSeconds || o.clock.offset < -kMaxClockDisagreeSeconds))
        o.problem = problemOf(ShareProblemKind::ClockDisagrees);
    return o;
}

bool clockDisagrees(const ShareClock &c) { return c.offset > kMaxClockDisagreeSeconds || c.offset < -kMaxClockDisagreeSeconds; }

// The engine's answer as a problem. The engine's own words are never passed on (they may name a key).
ShareProblem problemOf(const Status &st, const ShareClock &clock)
{
    switch (st.code) {
    case Status::AccessRefused: return problemOf(ShareProblemKind::AccessDenied);
    case Status::Unavailable:
        if (st.message.find("ran out") != std::string::npos) return problemOf(ShareProblemKind::TookTooLong);
        return problemOf(ShareProblemKind::Unreachable);
    case Status::IoError: return problemOf(ShareProblemKind::Unreachable);
    case Status::NotFound: return problemOf(ShareProblemKind::Gone);
    case Status::LocalIo: return problemOf(ShareProblemKind::FileChanged);
    case Status::BadArgument:
        if (clockDisagrees(clock)) return problemOf(ShareProblemKind::ClockDisagrees);
        return problemOf(ShareProblemKind::Failed);
    default: return problemOf(ShareProblemKind::Failed);
    }
}

bool caseBlind()
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return true;
#else
    return false;
#endif
}

fs::path pathOf(const QString &p) { return fs::u8path(p.toStdString()); }

QString lower(QString s) { return caseBlind() ? s.toLower() : s; }

}   // namespace

// ---- the worker: one thread, jobs in order, dropped (not run) when it is destroyed

struct ShareModel::Worker {
    std::mutex m;
    std::condition_variable cv;
    std::deque<std::function<void()>> jobs;
    bool quit = false;
    std::thread thread;
    Worker() : thread([this] { run(); }) {}
    ~Worker()
    {
        {
            std::lock_guard<std::mutex> lock(m);
            quit = true;
            jobs.clear();
        }
        cv.notify_all();
        if (thread.joinable()) thread.join();
    }
    void push(std::function<void()> fn)
    {
        {
            std::lock_guard<std::mutex> lock(m);
            jobs.push_back(std::move(fn));
        }
        cv.notify_one();
    }
    void run()
    {
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lock(m);
                cv.wait(lock, [this] { return quit || !jobs.empty(); });
                if (quit) return;
                fn = std::move(jobs.front());
                jobs.pop_front();
            }
            try {
                fn();
            } catch (...) {
            }
        }
    }
};

struct ShareModel::Token {
    std::atomic<bool> stop{false};
};

// ---- words

QList<ShareLifetime> ShareModel::lifetimes()
{
    return {ShareLifetime::OneHour, ShareLifetime::OneDay, ShareLifetime::ThreeDays, ShareLifetime::SevenDays};
}

int ShareModel::lifetimeSeconds(ShareLifetime l)
{
    switch (l) {
    case ShareLifetime::OneHour: return 3600;
    case ShareLifetime::OneDay: return 24 * 3600;
    case ShareLifetime::ThreeDays: return 3 * 24 * 3600;
    case ShareLifetime::SevenDays: return 7 * 24 * 3600;
    }
    return 7 * 24 * 3600;
}

QString ShareModel::lifetimeLabel(ShareLifetime l)
{
    switch (l) {
    case ShareLifetime::OneHour: return tr("1 hour");
    case ShareLifetime::OneDay: return tr("1 day");
    case ShareLifetime::ThreeDays: return tr("3 days");
    case ShareLifetime::SevenDays: return tr("7 days");
    }
    return tr("7 days");
}

QString ShareModel::expiresText(const QDateTime &expiry, const QDateTime &now)
{
    const qint64 left = now.secsTo(expiry);
    if (left <= 0) return tr("expired");
    if (left < 60) return tr("expires in less than a minute");
    if (left < 3600) {
        const qint64 n = left / 60;
        return n == 1 ? tr("expires in %1 minute").arg(n) : tr("expires in %1 minutes").arg(n);
    }
    if (left < 24 * 3600) {
        const qint64 n = left / 3600;
        return n == 1 ? tr("expires in %1 hour").arg(n) : tr("expires in %1 hours").arg(n);
    }
    const qint64 n = left / (24 * 3600);
    return n == 1 ? tr("expires in %1 day").arg(n) : tr("expires in %1 days").arg(n);
}

QString ShareModel::problemSentence(ShareProblemKind kind)
{
    switch (kind) {
    case ShareProblemKind::None: return QString();
    case ShareProblemKind::NotConnected: return tr("JeffDrive is not connected to a drive, so it cannot make a link.");
    case ShareProblemKind::NotSupported: return tr("This drive's storage cannot make links. Links need an S3-compatible storage service.");
    case ShareProblemKind::FolderMissing: return tr("The JeffDrive folder could not be found.");
    case ShareProblemKind::OutsideFolder: return tr("Only a file inside your JeffDrive folder can be shared.");
    case ShareProblemKind::IsLink: return tr("This file is a shortcut (a symbolic link). Share the file it points to instead.");
    case ShareProblemKind::NotAFile: return tr("Only a single file can be shared, not a folder.");
    case ShareProblemKind::Missing: return tr("That file could not be found.");
    case ShareProblemKind::NameNotAllowed: return tr("This file's name cannot be used in a link. Rename the file and try again.");
    case ShareProblemKind::Busy: return tr("Another file is still being sent. Wait for it to finish, or cancel it first.");
    case ShareProblemKind::ClockDisagrees:
        return tr("This computer's clock and the storage service's clock differ by more than 15 minutes, so JeffDrive cannot make or check links safely. Set this computer's clock right and try again.");
    case ShareProblemKind::AccessDenied: return tr("The storage service refused JeffDrive's keys. Check this drive's access keys.");
    case ShareProblemKind::Unreachable: return tr("JeffDrive could not reach the storage service. Check the connection and try again.");
    case ShareProblemKind::FileChanged: return tr("JeffDrive could not read the file, or it changed while it was being sent. Try again.");
    case ShareProblemKind::TookTooLong: return tr("The file took longer to send than the link would last. Choose a longer time, or try again.");
    case ShareProblemKind::Expired: return tr("This link has already expired.");
    case ShareProblemKind::Gone: return tr("This shared copy is gone.");
    case ShareProblemKind::NoSuchRow: return tr("That shared file is not in the list any more. Refresh the list.");
    case ShareProblemKind::Failed: return tr("JeffDrive ran into a problem and could not finish.");
    }
    return QString();
}

// ---- the path rule

ShareProblem ShareModel::checkFile(const QString &folder, const QString &localPath, QString *resolved)
{
    std::error_code ec;
    if (folder.trimmed().isEmpty()) return problemOf(ShareProblemKind::FolderMissing);
    const fs::path root = fs::canonical(pathOf(folder), ec);
    if (ec || !fs::is_directory(root, ec)) return problemOf(ShareProblemKind::FolderMissing);
    if (localPath.trimmed().isEmpty()) return problemOf(ShareProblemKind::Missing);
    const fs::path given = pathOf(localPath);
    const fs::file_status link = fs::symlink_status(given, ec);
    if (ec || link.type() == fs::file_type::not_found) return problemOf(ShareProblemKind::Missing);
    if (link.type() == fs::file_type::symlink) return problemOf(ShareProblemKind::IsLink);
    const fs::path real = fs::canonical(given, ec);   // (the system's own ".." and links, not a tidy-up of the words)
    if (ec) return problemOf(ShareProblemKind::Missing);
    const QString rootText = lower(QString::fromStdString(root.generic_u8string()));
    const QString realText = lower(QString::fromStdString(real.generic_u8string()));
    const QString prefix = rootText.endsWith(QLatin1Char('/')) ? rootText : rootText + QLatin1Char('/');
    if (!realText.startsWith(prefix) || realText.size() == prefix.size()) return problemOf(ShareProblemKind::OutsideFolder);
    if (!fs::is_regular_file(real, ec) || ec) return problemOf(ShareProblemKind::NotAFile);
    if (!shareNameOk(real.filename().u8string())) return problemOf(ShareProblemKind::NameNotAllowed);
    if (resolved) *resolved = QString::fromStdString(real.u8string());
    return {};
}

// ---- the model

ShareModel::ShareModel(Options options, QObject *parent) : QObject(parent), m_o(std::move(options))
{
    if (!m_o.now)
        m_o.now = [] { return int64_t(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()); };
    if (!m_o.steadyMs)
        m_o.steadyMs = [] { return qint64(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); };
    if (!m_o.openStore) {
        // The same way the drive's runner opens its store (makeStore over the loaded config); sharing needs the S3 one.
        const DriveConfig config = m_o.config;
        const StoreTuning tuning = m_o.tuning;
        m_o.openStore = [config, tuning](QString *error) -> std::unique_ptr<S3Store> {
            if (config.secretError != SecretError::None || config.secretKey.isEmpty() || config.accessKey.isEmpty() || config.locked() ||
                config.endpoint.isEmpty() || config.bucket.isEmpty())
                return nullptr;
            std::unique_ptr<ObjectStore> store = makeStore(config, error, tuning);
            if (!store) return nullptr;
            S3Store *s3 = dynamic_cast<S3Store *>(store.get());
            if (!s3) {
                if (error) *error = QStringLiteral("not-s3");
                return nullptr;
            }
            store.release();
            return std::unique_ptr<S3Store>(s3);
        };
    }
    m_alive = std::make_shared<bool>(true);
    m_cursor = std::make_shared<SweepCursor>();
    qRegisterMetaType<jd::ShareProgress>();
    qRegisterMetaType<jd::ShareReady>();
    qRegisterMetaType<jd::ShareProblem>();
    qRegisterMetaType<jd::ShareSweep>();
    m_sendWorker = std::make_unique<Worker>();
    m_otherWorker = std::make_unique<Worker>();
    m_tick.setInterval(m_o.tickMs);
    connect(&m_tick, &QTimer::timeout, this, &ShareModel::updateWords);
    m_tick.start();
    m_sweepTimer.setSingleShot(true);
    connect(&m_sweepTimer, &QTimer::timeout, this, &ShareModel::trySweep);
}

ShareModel::~ShareModel()
{
    *m_alive = false;   // nothing a job posts from now on reaches this object
    if (m_token) m_token->stop = true;
    m_sendWorker.reset();    // (a send stops at its next part)
    m_otherWorker.reset();
}

void ShareModel::post(std::function<void()> fn)
{
    QCoreApplication *app = QCoreApplication::instance();
    if (!app) return;
    std::shared_ptr<bool> alive = m_alive;
    QMetaObject::invokeMethod(app, [alive, fn = std::move(fn)] { if (*alive) fn(); }, Qt::QueuedConnection);
}

qint64 ShareModel::steady() const { return m_o.steadyMs(); }
int64_t ShareModel::localNow() const { return m_o.now(); }
QDateTime ShareModel::serviceNow() const { return QDateTime::fromSecsSinceEpoch(qint64(localNow() + m_offset)); }

ShareRow ShareModel::makeRow(const QString &key, const QString &name, qint64 expiry) const
{
    ShareRow r;
    r.key = key;
    r.name = name;
    r.expiry = QDateTime::fromSecsSinceEpoch(expiry);
    r.expiryText = m_o.locale.toString(r.expiry, QLocale::ShortFormat);
    r.expiresText = expiresText(r.expiry, serviceNow());
    r.state = r.expiry <= serviceNow() ? ShareRow::State::Expired : ShareRow::State::Live;
    return r;
}

void ShareModel::setRows(QVector<ShareRow> rows)
{
    m_rows = std::move(rows);
    Q_EMIT rowsChanged();
}

void ShareModel::updateWords()
{
    bool changed = false;
    const QDateTime now = serviceNow();
    for (ShareRow &r : m_rows) {
        const QString text = expiresText(r.expiry, now);
        const ShareRow::State state = r.expiry <= now ? ShareRow::State::Expired : ShareRow::State::Live;
        if (text != r.expiresText || state != r.state) {
            r.expiresText = text;
            r.state = state;
            changed = true;
        }
    }
    if (changed) Q_EMIT rowsChanged();
}

void ShareModel::setSharing(bool on)
{
    if (m_sharing == on) return;
    m_sharing = on;
    Q_EMIT sharingChanged();
}

// ---- making a share

ShareProblem ShareModel::share(const QString &localPath, ShareLifetime lifetime)
{
    if (m_sharing) return problemOf(ShareProblemKind::Busy);
    if (m_o.config.folder.isEmpty()) return problemOf(ShareProblemKind::NotConnected);
    QString real;
    const ShareProblem refused = checkFile(m_o.config.folder, localPath, &real);
    if (!refused.ok()) return refused;
    const qint64 total = qint64(QFileInfo(real).size());
    const int64_t seconds = lifetimeSeconds(lifetime);
    auto token = std::make_shared<Token>();
    m_token = token;
    setSharing(true);
    Q_EMIT shareStarted();

    struct Prog {
        std::mutex m;
        qint64 last = -1;
    };
    auto prog = std::make_shared<Prog>();
    ShareModel *self = this;
    const Env env{m_o.openStore, m_o.now};
    const std::function<qint64()> steadyFn = m_o.steadyMs;
    const qint64 gap = m_o.progressGapMs;
    const std::string path = real.toStdString();
    m_sendWorker->push([=] {
        auto finish = [self, token](ShareProblem problem, std::shared_ptr<ShareReady> made, bool cancelled) {
            self->post([self, token, problem, made, cancelled] {
                if (self->m_token == token) self->m_token.reset();
                self->setSharing(false);
                if (cancelled) { Q_EMIT self->shareCancelled(); return; }
                if (!problem.ok()) { Q_EMIT self->shareFailed(problem); return; }
                Q_EMIT self->shareFinished(*made);
            });
        };
        auto note = [=](qint64 sent, bool force) {
            {
                std::lock_guard<std::mutex> lock(prog->m);
                const qint64 now = steadyFn();
                if (!force && prog->last >= 0 && now - prog->last < gap) return;
                prog->last = now;
            }
            self->post([self, sent, total] { Q_EMIT self->shareProgress(ShareProgress{sent, total}); });
        };
        if (token->stop) { finish({}, nullptr, true); return; }
        Opened o = openAndMeasure(env, true);
        if (!o.problem.ok()) { finish(o.problem, nullptr, false); return; }
        ShareHooks hooks;
        auto calls = std::make_shared<std::atomic<int>>(0);
        const uint64_t part = choosePartSize(uint64_t(total));
        hooks.stop = [=] {
            // The engine asks once before it begins and then before each part of a large file: the k-th question after the first
            // means k-1 parts are done.
            const int k = ++*calls;
            if (k >= 2) note(std::min<qint64>(total, qint64(k - 2) * qint64(part)), false);
            return token->stop.load();
        };
        hooks.localNow = env.now;
        note(0, true);
        Result<ShareMade> made = createShare(*o.store, path, seconds, o.clock, hooks);
        if (!made.ok()) {
            if (made.status.code == Status::Paused) { finish({}, nullptr, true); return; }
            finish(problemOf(made.status, o.clock), nullptr, false);
            return;
        }
        note(total, true);
        auto ready = std::make_shared<ShareReady>();
        Share parsed;
        parseShareKey(made.value.key, parsed);
        ready->name = QString::fromStdString(parsed.name);
        ready->link = QString::fromStdString(made.value.link);
        ready->expiry = QDateTime::fromSecsSinceEpoch(qint64(made.value.expiry));
        const QString key = QString::fromStdString(made.value.key);
        const qint64 expiry = qint64(made.value.expiry);
        const int64_t offset = o.clock.offset;
        self->post([self, key, expiry, offset, name = ready->name] {
            // the new row joins the list at once (when a list is showing), in key order
            self->m_offset = offset;
            if (!self->m_loaded) return;
            QVector<ShareRow> rows = self->m_rows;
            rows.push_back(self->makeRow(key, name, expiry));
            std::stable_sort(rows.begin(), rows.end(), [](const ShareRow &a, const ShareRow &b) { return a.key < b.key; });
            self->setRows(rows);
        });
        finish({}, ready, false);
    });
    return {};
}

void ShareModel::cancelShare()
{
    if (m_sharing && m_token) m_token->stop = true;
}

// ---- the list

void ShareModel::refresh()
{
    if (m_loading) return;
    m_loading = true;
    Q_EMIT loadingChanged();
    ShareModel *self = this;
    const Env env{m_o.openStore, m_o.now};
    const size_t maxShares = m_o.maxShares, maxScanned = m_o.maxScanned;
    m_otherWorker->push([=] {
        struct Answer {
            ShareProblem problem;
            ShareList list;
            int64_t offset = 0;
        };
        auto answer = std::make_shared<Answer>();
        Opened o = openAndMeasure(env, false);
        if (!o.problem.ok()) {
            answer->problem = o.problem;
        } else {
            auto listed = listShares(*o.store, maxShares, maxScanned);
            if (!listed.ok()) answer->problem = problemOf(listed.status, o.clock);
            else answer->list = std::move(listed.value);
            if (!clockDisagrees(o.clock)) answer->offset = o.clock.offset;
        }
        self->post([self, answer] {
            self->m_loading = false;
            Q_EMIT self->loadingChanged();
            if (!answer->problem.ok()) { Q_EMIT self->listFailed(answer->problem); return; }
            self->m_offset = answer->offset;
            QVector<ShareRow> rows;
            for (const Share &s : answer->list.shares) rows.push_back(self->makeRow(QString::fromStdString(s.key), QString::fromStdString(s.name), qint64(s.expiry)));
            self->m_truncated = answer->list.truncated;
            self->m_skipped = int(answer->list.skipped);
            self->m_loaded = true;
            self->setRows(rows);
        });
    });
}

ShareProblem ShareModel::copyLink(int row)
{
    if (row < 0 || row >= m_rows.size()) return problemOf(ShareProblemKind::NoSuchRow);
    const QString key = m_rows.at(row).key;
    const QString name = m_rows.at(row).name;
    ShareModel *self = this;
    const Env env{m_o.openStore, m_o.now};
    m_otherWorker->push([=] {
        struct Answer {
            ShareProblem problem;
            ShareReady made;
        };
        auto answer = std::make_shared<Answer>();
        Opened o = openAndMeasure(env, true);
        if (o.problem.ok()) {
            auto link = shareLink(*o.store, key.toStdString(), o.clock);
            Share parsed;
            parseShareKey(key.toStdString(), parsed);
            if (link.ok()) {
                answer->made.name = name;
                answer->made.link = QString::fromStdString(link.value);
                answer->made.expiry = QDateTime::fromSecsSinceEpoch(qint64(parsed.expiry));
            } else if (link.status.code == Status::BadArgument && !clockDisagrees(o.clock)) {
                answer->problem = problemOf(ShareProblemKind::Expired);   // (the key parsed: the only other refusal is "no time left")
            } else {
                answer->problem = problemOf(link.status, o.clock);
            }
        } else {
            answer->problem = o.problem;
        }
        self->post([self, answer, key] {
            if (answer->problem.ok()) { Q_EMIT self->linkReady(answer->made); return; }
            if (answer->problem.kind == ShareProblemKind::Gone) {
                QVector<ShareRow> rows = self->m_rows;
                rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const ShareRow &r) { return r.key == key; }), rows.end());
                self->setRows(rows);
            } else if (answer->problem.kind == ShareProblemKind::Expired) {
                self->updateWords();
            }
            Q_EMIT self->linkFailed(answer->problem);
        });
    });
    return {};
}

ShareProblem ShareModel::stop(int row)
{
    if (row < 0 || row >= m_rows.size()) return problemOf(ShareProblemKind::NoSuchRow);
    const QString key = m_rows.at(row).key;
    const QString name = m_rows.at(row).name;
    ShareModel *self = this;
    const Env env{m_o.openStore, m_o.now};
    m_otherWorker->push([=] {
        ShareProblem problem;
        Opened o = openAndMeasure(env, false);
        if (!o.problem.ok()) {
            problem = o.problem;
        } else {
            const Status st = stopShare(*o.store, key.toStdString());
            if (!st.ok() && st.code != Status::NotFound) problem = problemOf(st, o.clock);
        }
        self->post([self, problem, key, name] {
            if (!problem.ok()) { Q_EMIT self->stopFailed(problem); return; }
            QVector<ShareRow> rows = self->m_rows;
            rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const ShareRow &r) { return r.key == key; }), rows.end());
            self->setRows(rows);
            Q_EMIT self->stopped(name);
        });
    });
    return {};
}

// ---- the cleanup

void ShareModel::setController(SyncController *controller)
{
    if (!controller) return;
    connect(controller, &SyncController::changed, this, [this, controller] { noteStatus(controller->status()); });
    noteStatus(controller->status());
}

void ShareModel::noteStatus(const SyncStatus &status)
{
    m_paused = status.state == SyncStatus::State::Paused;   // by the person, or held back by the program (metered connection, battery)
    if (!m_seenUpToDate && status.state == SyncStatus::State::UpToDate) {
        m_seenUpToDate = true;
        m_sweepDue = true;
        scheduleSweep(m_o.firstSweepMs);
        return;
    }
    if (m_waitingForGate && !m_paused) {
        m_waitingForGate = false;
        scheduleSweep(m_o.sweepAgainMs);
    }
}

void ShareModel::scheduleSweep(int ms)
{
    m_sweepTimer.start(std::max(0, ms));
}

int ShareModel::sweepsInLastHour() const
{
    const qint64 now = steady();
    int n = 0;
    for (qint64 t : m_sweepTimes)
        if (now - t < 3600 * 1000) ++n;
    return n;
}

void ShareModel::trySweep()
{
    if (!m_sweepDue || m_sweeping) return;
    if (m_paused) {   // asked again as soon as syncing may go on
        m_waitingForGate = true;
        return;
    }
    startSweep();
}

void ShareModel::startSweep()
{
    const qint64 now = steady();
    while (!m_sweepTimes.empty() && now - m_sweepTimes.front() >= 3600 * 1000) m_sweepTimes.pop_front();
    if (int(m_sweepTimes.size()) >= m_o.maxSweepsPerHour) {   // the cap: the cursor stays, and the next hour goes on from it
        scheduleSweep(int(std::max<qint64>(1000, 3600 * 1000 - (now - m_sweepTimes.front()))));
        return;
    }
    m_sweepTimes.push_back(now);
    m_sweeping = true;
    ShareModel *self = this;
    const Env env{m_o.openStore, m_o.now};
    const size_t work = m_o.sweepWork;
    auto cursor = std::make_shared<SweepCursor>(*m_cursor);
    m_otherWorker->push([=] {
        auto answer = std::make_shared<ShareSweep>();
        Opened o = openAndMeasure(env, false);
        if (!o.problem.ok()) {
            answer->problem = o.problem;
        } else {
            auto r = sweepShares(*o.store, o.clock, *cursor, work);
            if (!r.ok()) {
                answer->problem = problemOf(r.status, o.clock);
            } else {
                answer->removed = int(r.value.removed);
                answer->aborted = int(r.value.abortedUploads);
                answer->failed = int(r.value.failed);
                answer->more = r.value.more;
                answer->clockRefused = r.value.clockRefused;
                if (r.value.clockRefused) answer->problem = problemOf(ShareProblemKind::ClockDisagrees);
            }
        }
        self->post([self, answer, cursor] {
            self->m_sweeping = false;
            const bool good = answer->problem.ok();
            *self->m_cursor = good && answer->more ? *cursor : SweepCursor();   // (a finished pass starts over next time)
            Q_EMIT self->swept(*answer);
            if (answer->removed + answer->aborted > 0 && self->m_loaded) self->refresh();
            if (good && answer->more) self->scheduleSweep(self->m_o.sweepAgainMs);
            else self->scheduleSweep(self->m_o.sweepEveryMs);
        });
    });
}

}   // namespace jd
