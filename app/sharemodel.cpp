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

// What a job needs of the model, made once and shared (a job never reaches back into the model).
struct ShareEnv {
    std::function<std::unique_ptr<S3Store>(QString *)> open;
    std::function<int64_t()> now;
    QString folder;   // the JeffDrive folder (the path rule is asked again on the worker, just before the upload)
};

// How a job's answer reaches the model: through this, and only while the model lives. The model cuts it in its destructor, so a
// thread that outlives the model finds it cut and posts nothing.
struct ShareLink {
    std::atomic<bool> alive{true};
    ShareModel *model = nullptr;
};

namespace {

using Env = ShareEnv;

// Runs fn(model) on the window thread, if the model is still there then.
void postTo(const std::shared_ptr<ShareLink> &link, std::function<void(ShareModel *)> fn)
{
    if (!link->alive) return;
    QCoreApplication *app = QCoreApplication::instance();
    if (!app) return;
    QMetaObject::invokeMethod(app, [link, fn = std::move(fn)] { if (link->alive) fn(link->model); }, Qt::QueuedConnection);
}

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
// `clockRead`: the engine asked for the computer's clock after the file was sent, so an Unavailable is the link running out.
ShareProblem problemOf(const Status &st, const ShareClock &clock, bool clockRead = false)
{
    switch (st.code) {
    case Status::AccessRefused: return problemOf(ShareProblemKind::AccessDenied);
    case Status::Unavailable:
        if (clockRead) return problemOf(ShareProblemKind::TookTooLong);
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

// ---- the worker: one thread, jobs in order, dropped (not run) at quit. Its state is shared with its thread, so a thread the model
// had to let go of still has everything it touches.

struct ShareModel::Worker {
    struct State {
        std::mutex m;
        std::condition_variable cv;
        std::deque<std::function<void()>> jobs;
        bool quit = false, done = false;
    };
    std::shared_ptr<State> s = std::make_shared<State>();
    std::thread thread;
    Worker() : thread([st = s] { run(st); }) {}
    ~Worker()
    {
        stop();
        if (thread.joinable()) thread.detach();
    }
    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(s->m);
            s->quit = true;
            s->jobs.clear();
        }
        s->cv.notify_all();
    }
    // Joins the thread if it ends before the deadline; otherwise lets it go.
    void finish(std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(s->m);
        const bool ended = s->cv.wait_until(lock, deadline, [this] { return s->done; });
        lock.unlock();
        if (!thread.joinable()) return;
        if (ended) thread.join();
        else thread.detach();
    }
    void push(std::function<void()> fn)
    {
        {
            std::lock_guard<std::mutex> lock(s->m);
            s->jobs.push_back(std::move(fn));
        }
        s->cv.notify_one();
    }
    static void run(std::shared_ptr<State> st)
    {
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock<std::mutex> lock(st->m);
                st->cv.wait(lock, [&] { return st->quit || !st->jobs.empty(); });
                if (st->quit) break;
                fn = std::move(st->jobs.front());
                st->jobs.pop_front();
            }
            try {
                fn();   // (each job answers for itself, a failure included)
            } catch (...) {
            }
        }
        {
            std::lock_guard<std::mutex> lock(st->m);
            st->done = true;
        }
        st->cv.notify_all();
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
    case ShareProblemKind::NotConnected: return tr("JeffDrive is not set up yet. Set up JeffDrive, then share the file.");
    case ShareProblemKind::NotSupported: return tr("This drive's storage cannot make links. Links need an S3-compatible storage service.");
    case ShareProblemKind::FolderMissing: return tr("Your JeffDrive folder could not be found. If it is on another disk, connect that disk and try again.");
    case ShareProblemKind::OutsideFolder: return tr("Only a file inside your JeffDrive folder can be shared. Move or copy the file there first.");
    case ShareProblemKind::IsLink: return tr("This file is a shortcut (a symbolic link). Share the file it points to instead.");
    case ShareProblemKind::NotAFile: return tr("Only a single file can be shared, not a folder. To share several files, put them in one zip file and share that.");
    case ShareProblemKind::Missing: return tr("That file could not be found. It may have been moved, renamed, or deleted. Choose the file again.");
    case ShareProblemKind::NameNotAllowed: return tr("This file's name is too long or has characters that cannot be used in a link. Rename the file and try again.");
    case ShareProblemKind::Busy: return tr("JeffDrive is still generating another link. Wait for it to finish, or cancel it first.");
    case ShareProblemKind::ClockDisagrees:
        return tr("This computer's clock is off by more than 15 minutes. Set the clock to the right time, then try again.");
    case ShareProblemKind::AccessDenied: return tr("Your storage service turned down JeffDrive's access keys. Open the Status page and choose Enter the Keys Again.");
    case ShareProblemKind::Unreachable: return tr("JeffDrive could not reach the storage service. Check the connection and try again.");
    case ShareProblemKind::FileChanged: return tr("The file changed or could not be read while JeffDrive was sending it. Close the file in other programs, then try again.");
    case ShareProblemKind::TookTooLong: return tr("The file took longer to send than the link would last. Choose a longer time, or try again.");
    case ShareProblemKind::Expired: return tr("This link has expired. To share the file again, generate a new link.");
    case ShareProblemKind::Gone: return tr("This file is no longer shared. To share it again, generate a new link.");
    case ShareProblemKind::NoSuchRow: return tr("This file is no longer shared. To share it again, generate a new link.");
    case ShareProblemKind::Failed: return tr("JeffDrive ran into a problem and could not finish. Try again.");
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
    // A share needs neither the passphrase nor the drive key: the model's one copy of the settings has neither.
    const bool locked = m_o.config.locked();
    m_o.config.passphrase.clear();
    m_o.config.driveKey.clear();
    m_config = std::make_shared<const DriveConfig>(std::move(m_o.config));
    m_o.config = DriveConfig();
    if (!m_o.openStore) {
        // The same way the drive's runner opens its store (makeStore over the loaded config); sharing needs the S3 one.
        const std::shared_ptr<const DriveConfig> config = m_config;
        const StoreTuning tuning = m_o.tuning;
        m_o.openStore = [config, tuning, locked](QString *error) -> std::unique_ptr<S3Store> {
            if (config->secretError != SecretError::None || config->secretKey.isEmpty() || config->accessKey.isEmpty() || locked ||
                config->endpoint.isEmpty() || config->bucket.isEmpty())
                return nullptr;
            std::unique_ptr<ObjectStore> store = makeStore(*config, error, tuning);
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
    {
        auto env = std::make_shared<ShareEnv>();
        env->open = m_o.openStore;
        env->now = m_o.now;
        env->folder = m_config->folder;
        m_env = env;
    }
    m_link = std::make_shared<ShareLink>();
    m_link->model = this;
    m_cursor = std::make_shared<SweepCursor>();
    qRegisterMetaType<jd::ShareProgress>();
    qRegisterMetaType<jd::ShareReady>();
    qRegisterMetaType<jd::ShareProblem>();
    qRegisterMetaType<jd::ShareSweep>();
    m_sendWorker = std::make_unique<Worker>();
    m_otherWorker = std::make_unique<Worker>();
    m_tick.setInterval(m_o.tickMs);   // (started when there are rows)
    connect(&m_tick, &QTimer::timeout, this, &ShareModel::updateWords);
    m_sweepTimer.setSingleShot(true);
    connect(&m_sweepTimer, &QTimer::timeout, this, &ShareModel::trySweep);
}

ShareModel::~ShareModel()
{
    m_link->alive = false;   // nothing a job posts from now on reaches this object
    if (m_token) m_token->stop = true;
    m_sendWorker->stop();    // (a send stops at its next part; what waits is dropped)
    m_otherWorker->stop();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, m_o.quitWaitMs));
    m_sendWorker->finish(deadline);   // a thread still in a request is let go; it owns all it touches
    m_otherWorker->finish(deadline);
}

const DriveConfig &ShareModel::config() const { return *m_config; }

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
    if (m_rows.isEmpty()) m_tick.stop();
    else if (!m_tick.isActive()) m_tick.start();
    Q_EMIT rowsChanged();
}

// A list that was read before a change of ours must not undo it: the change is kept to be put on top of the list when it arrives.
void ShareModel::noteAdded(const ShareRow &row)
{
    if (!m_loading) return;
    m_removedWhileLoading.remove(row.key);
    m_addedWhileLoading.push_back(row);
}

void ShareModel::noteRemoved(const QString &key)
{
    if (!m_loading) return;
    m_removedWhileLoading.insert(key);
    for (int i = int(m_addedWhileLoading.size()) - 1; i >= 0; --i)
        if (m_addedWhileLoading.at(i).key == key) m_addedWhileLoading.remove(i);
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
    if (m_config->folder.isEmpty()) return problemOf(ShareProblemKind::NotConnected);
    QString real;
    const ShareProblem refused = checkFile(m_config->folder, localPath, &real);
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
    const std::shared_ptr<ShareLink> link = m_link;
    const std::shared_ptr<const ShareEnv> env = m_env;
    const std::function<qint64()> steadyFn = m_o.steadyMs;
    const qint64 gap = m_o.progressGapMs;
    const std::string path = real.toStdString();
    m_sendWorker->push([=] {
        bool answered = false;
        auto finish = [link, token, &answered](ShareProblem problem, std::shared_ptr<ShareReady> made, bool cancelled) {
            answered = true;
            postTo(link, [token, problem, made, cancelled](ShareModel *self) {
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
            postTo(link, [sent, total](ShareModel *self) { Q_EMIT self->shareProgress(ShareProgress{sent, total}); });
        };
        try {
            if (token->stop) { finish({}, nullptr, true); return; }
            Opened o = openAndMeasure(*env, true);
            if (!o.problem.ok()) { finish(o.problem, nullptr, false); return; }
            // The path rule once more, right before the upload: a file swapped for a link or a folder since the first look is refused.
            QString again;
            const ShareProblem recheck = ShareModel::checkFile(env->folder, QString::fromStdString(path), &again);
            if (!recheck.ok()) { finish(recheck, nullptr, false); return; }
            const std::string sendPath = again.toStdString();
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
            // The engine reads the clock only after the file was sent: an Unavailable after that is the link running out.
            auto clockRead = std::make_shared<std::atomic<bool>>(false);
            hooks.localNow = [env, clockRead] {
                *clockRead = true;
                return env->now();
            };
            note(0, true);
            Result<ShareMade> made = createShare(*o.store, sendPath, seconds, o.clock, hooks);
            if (!made.ok()) {
                if (made.status.code == Status::Paused) { finish({}, nullptr, true); return; }
                finish(problemOf(made.status, o.clock, clockRead->load()), nullptr, false);
                return;
            }
            const QString key = QString::fromStdString(made.value.key);
            const qint64 expiry = qint64(made.value.expiry);
            auto ready = std::make_shared<ShareReady>();
            Share parsed;
            parseShareKey(made.value.key, parsed);
            ready->name = QString::fromStdString(parsed.name);
            ready->link = QString::fromStdString(made.value.link);
            ready->expiry = QDateTime::fromSecsSinceEpoch(expiry);
            const int64_t offset = o.clock.offset;
            // A cancel that came too late to stop the send (a small file is one request) takes the copy away again.
            ShareProblem leftBehind;
            bool removed = false;
            if (token->stop) {
                const Status st = stopShare(*o.store, made.value.key);
                if (st.ok() || st.code == Status::NotFound) removed = true;
                else leftBehind = problemOf(st, o.clock);
            }
            if (!removed) {
                postTo(link, [key, expiry, offset, name = ready->name](ShareModel *self) {
                    // the new row joins the list at once (when a list is showing), in key order
                    self->m_offset = offset;
                    const ShareRow row = self->makeRow(key, name, expiry);
                    self->noteAdded(row);
                    if (!self->m_loaded) return;
                    for (const ShareRow &have : self->m_rows)
                        if (have.key == key) return;   // a list read after the upload already holds it
                    QVector<ShareRow> rows = self->m_rows;
                    rows.push_back(row);
                    std::stable_sort(rows.begin(), rows.end(), [](const ShareRow &a, const ShareRow &b) { return a.key < b.key; });
                    self->setRows(rows);
                });
            }
            note(total, true);
            if (removed) { finish({}, nullptr, true); return; }
            if (!leftBehind.ok()) { finish(leftBehind, nullptr, false); return; }
            finish({}, ready, false);
        } catch (...) {
            if (!answered) finish(problemOf(ShareProblemKind::Failed), nullptr, false);
        }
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
    m_addedWhileLoading.clear();
    m_removedWhileLoading.clear();
    Q_EMIT loadingChanged();
    const std::shared_ptr<ShareLink> link = m_link;
    const std::shared_ptr<const ShareEnv> env = m_env;
    const size_t maxShares = m_o.maxShares, maxScanned = m_o.maxScanned;
    m_otherWorker->push([=] {
        struct Answer {
            ShareProblem problem;
            ShareList list;
            int64_t offset = 0;
        };
        auto answer = std::make_shared<Answer>();
        try {
            Opened o = openAndMeasure(*env, false);
            if (!o.problem.ok()) {
                answer->problem = o.problem;
            } else {
                auto listed = listShares(*o.store, maxShares, maxScanned);
                if (!listed.ok()) answer->problem = problemOf(listed.status, o.clock);
                else answer->list = std::move(listed.value);
                if (!clockDisagrees(o.clock)) answer->offset = o.clock.offset;
            }
        } catch (...) {
            answer->problem = problemOf(ShareProblemKind::Failed);
        }
        postTo(link, [answer](ShareModel *self) {
            self->m_loading = false;
            const QVector<ShareRow> added = std::move(self->m_addedWhileLoading);
            const QSet<QString> removed = std::move(self->m_removedWhileLoading);
            self->m_addedWhileLoading.clear();
            self->m_removedWhileLoading.clear();
            Q_EMIT self->loadingChanged();
            if (!answer->problem.ok()) { Q_EMIT self->listFailed(answer->problem); return; }
            self->m_offset = answer->offset;
            QVector<ShareRow> rows;
            QSet<QString> have;
            for (const Share &s : answer->list.shares) {
                const QString key = QString::fromStdString(s.key);
                if (removed.contains(key)) continue;   // stopped after the list was read
                have.insert(key);
                rows.push_back(self->makeRow(key, QString::fromStdString(s.name), qint64(s.expiry)));
            }
            bool joined = false;
            for (const ShareRow &a : added) {   // made after the list was read
                if (have.contains(a.key)) continue;
                have.insert(a.key);
                rows.push_back(a);
                joined = true;
            }
            if (joined) std::stable_sort(rows.begin(), rows.end(), [](const ShareRow &a, const ShareRow &b) { return a.key < b.key; });
            self->m_truncated = answer->list.truncated;
            self->m_skipped = int(answer->list.skipped);
            self->m_loaded = true;
            self->setRows(rows);
        });
    });
}

ShareProblem ShareModel::copyLink(const QString &key)
{
    const auto at = std::find_if(m_rows.begin(), m_rows.end(), [&](const ShareRow &r) { return r.key == key; });
    if (at == m_rows.end()) return problemOf(ShareProblemKind::NoSuchRow);
    if (m_busyKeys.contains(key)) return {};   // one is running for this share
    m_busyKeys.insert(key);
    const QString name = at->name;
    const std::shared_ptr<ShareLink> link = m_link;
    const std::shared_ptr<const ShareEnv> env = m_env;
    m_otherWorker->push([=] {
        struct Answer {
            ShareProblem problem;
            ShareReady made;
        };
        auto answer = std::make_shared<Answer>();
        try {
            Opened o = openAndMeasure(*env, true);
            if (o.problem.ok()) {
                auto made = shareLink(*o.store, key.toStdString(), o.clock);
                Share parsed;
                parseShareKey(key.toStdString(), parsed);
                if (made.ok()) {
                    answer->made.name = name;
                    answer->made.link = QString::fromStdString(made.value);
                    answer->made.expiry = QDateTime::fromSecsSinceEpoch(qint64(parsed.expiry));
                } else if (made.status.code == Status::BadArgument && !clockDisagrees(o.clock)) {
                    answer->problem = problemOf(ShareProblemKind::Expired);   // (the key parsed: the only other refusal is "no time left")
                } else {
                    answer->problem = problemOf(made.status, o.clock);
                }
            } else {
                answer->problem = o.problem;
            }
        } catch (...) {
            answer->problem = problemOf(ShareProblemKind::Failed);
        }
        postTo(link, [answer, key](ShareModel *self) {
            self->m_busyKeys.remove(key);
            if (answer->problem.ok()) { Q_EMIT self->linkReady(answer->made); return; }
            if (answer->problem.kind == ShareProblemKind::Gone) {
                QVector<ShareRow> rows = self->m_rows;
                rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const ShareRow &r) { return r.key == key; }), rows.end());
                self->noteRemoved(key);
                self->setRows(rows);
            } else if (answer->problem.kind == ShareProblemKind::Expired) {
                self->updateWords();
            }
            Q_EMIT self->linkFailed(answer->problem);
        });
    });
    return {};
}

ShareProblem ShareModel::stop(const QString &key)
{
    const auto at = std::find_if(m_rows.begin(), m_rows.end(), [&](const ShareRow &r) { return r.key == key; });
    if (at == m_rows.end()) return problemOf(ShareProblemKind::NoSuchRow);
    if (m_busyKeys.contains(key)) return {};   // one is running for this share
    m_busyKeys.insert(key);
    const QString name = at->name;
    const std::shared_ptr<ShareLink> link = m_link;
    const std::shared_ptr<const ShareEnv> env = m_env;
    m_otherWorker->push([=] {
        ShareProblem problem;
        try {
            Opened o = openAndMeasure(*env, false);
            if (!o.problem.ok()) {
                problem = o.problem;
            } else {
                const Status st = stopShare(*o.store, key.toStdString());
                if (!st.ok() && st.code != Status::NotFound) problem = problemOf(st, o.clock);
            }
        } catch (...) {
            problem = problemOf(ShareProblemKind::Failed);
        }
        postTo(link, [problem, key, name](ShareModel *self) {
            self->m_busyKeys.remove(key);
            if (!problem.ok()) { Q_EMIT self->stopFailed(problem); return; }
            QVector<ShareRow> rows = self->m_rows;
            rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const ShareRow &r) { return r.key == key; }), rows.end());
            self->noteRemoved(key);
            self->setRows(rows);
            Q_EMIT self->stopped(name);
        });
    });
    return {};
}

// ---- the cleanup

void ShareModel::setController(SyncController *controller)
{
    disconnect(m_controllerLink);
    if (!controller) return;
    m_controllerLink = connect(controller, &SyncController::changed, this, [this, controller] { noteStatus(controller->status()); });
    noteStatus(controller->status());
}

void ShareModel::noteStatus(const SyncStatus &status)
{
    // A sweep starts only while the status is UpToDate now (not Syncing, Paused, NotConnected, or NeedsYou): a due one waits for the next.
    m_upToDate = status.state == SyncStatus::State::UpToDate;
    if (!m_upToDate) return;
    if (!m_seenUpToDate) {
        m_seenUpToDate = true;
        m_sweepDue = true;
        scheduleSweep(m_o.firstSweepMs);
        return;
    }
    if (m_waitingForGate) {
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
    if (!m_upToDate) {   // asked again at the next UpToDate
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
    const std::shared_ptr<ShareLink> link = m_link;
    const std::shared_ptr<const ShareEnv> env = m_env;
    const size_t work = m_o.sweepWork;
    auto cursor = std::make_shared<SweepCursor>(*m_cursor);
    m_otherWorker->push([=] {
        auto answer = std::make_shared<ShareSweep>();
        try {
            Opened o = openAndMeasure(*env, false);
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
        } catch (...) {
            *answer = ShareSweep();
            answer->problem = problemOf(ShareProblemKind::Failed);
        }
        postTo(link, [answer, cursor](ShareModel *self) {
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
