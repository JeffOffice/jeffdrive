#include "exportmodel.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QMetaObject>

#include <chrono>
#include <mutex>

namespace jd {

namespace {

std::filesystem::path pathOf(const QString &p) { return std::filesystem::u8path(p.toStdString()); }

// The engine's words ("the destination is not a folder") as a sentence ("The destination is not a folder.").
QString sentenceOf(const std::string &words)
{
    QString s = QString::fromStdString(words).trimmed();
    if (s.isEmpty()) return s;
    s[0] = s.at(0).toUpper();
    if (!s.endsWith(QLatin1Char('.')) && !s.endsWith(QLatin1Char('!')) && !s.endsWith(QLatin1Char('?'))) s += QLatin1Char('.');
    return s;
}

}   // namespace

struct ExportModel::Token {
    std::atomic<bool> stop{false};
};

// What the export's thread hands back: the engine's answer, and how the task itself ended.
struct ExportModel::Done {
    ExportResult result;
    TaskResult task = TaskResult::Done;
    QString failure;
};

ExportModel::ExportModel(SyncRunner *runner, Options options, QObject *parent) : QObject(parent), m_o(std::move(options)), m_runner(runner)
{
    init();
}

ExportModel::ExportModel(SyncRunner *runner, QObject *parent) : QObject(parent), m_runner(runner)
{
    init();
}

void ExportModel::init()
{
    if (!m_o.steadyMs)
        m_o.steadyMs = [] {
            return qint64(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        };
    m_alive = std::make_shared<bool>(true);
    qRegisterMetaType<jd::ExportProgress>();
    qRegisterMetaType<jd::ExportSummary>();
}

ExportModel::~ExportModel()
{
    *m_alive = false;   // nothing the thread posts from now on reaches this object
    if (m_token) m_token->stop = true;
    if (m_thread.joinable()) m_thread.join();   // (the export stops at its next round; the runner lets the task go)
    if (m_history) m_history->otherWork = nullptr;
}

void ExportModel::post(std::function<void()> fn)
{
    QCoreApplication *app = QCoreApplication::instance();
    if (!app) return;
    std::shared_ptr<bool> alive = m_alive;
    QMetaObject::invokeMethod(app, [alive, fn = std::move(fn)] { if (*alive) fn(); }, Qt::QueuedConnection);
}

QDate ExportModel::latestDay() const
{
    const QDateTime now = m_o.now ? m_o.now() : QDateTime::currentDateTime();
    return now.toTimeZone(m_o.zone).date().addDays(-1);
}

bool ExportModel::holdsExport(const QString &folder)
{
    return !folder.isEmpty() && QFileInfo(folder + QLatin1Char('/') + QString::fromLatin1(kExportMarker)).isFile();
}

QString ExportModel::refusalSentence(const std::string &engineWords) { return sentenceOf(engineWords); }

void ExportModel::setHistory(HistoryModel *history)
{
    if (m_history) m_history->otherWork = nullptr;
    m_history = history;
    if (history) history->otherWork = [this] { return m_running ? tr("An export is running right now. Wait for it to finish, then restore.") : QString(); };
}

void ExportModel::setBridge(RunnerBridge *bridge)
{
    if (m_bridge) m_bridge->setExporting(false);
    m_bridge = bridge;
    if (m_bridge) m_bridge->setExporting(m_running);
}

void ExportModel::setRunning(bool on)
{
    if (m_running == on) return;
    m_running = on;
    if (m_bridge) m_bridge->setExporting(on);
    Q_EMIT busyChanged();
}

void ExportModel::cancel()
{
    if (m_running && m_token) m_token->stop = true;
}

ExportSummary ExportModel::summaryOf(const ExportResult &r)
{
    ExportSummary s;
    s.written = r.written;
    s.alreadyThere = r.alreadyThere;
    s.failed = r.failed;
    s.bytesWritten = r.bytesWritten;
    s.filesTotal = r.filesTotal;
    for (const ExportFailure &f : r.failures) {
        if (s.failedPaths.size() >= kFailuresListed) break;
        s.failedPaths << QString::fromStdString(f.path);
        s.failedReasons << QString::fromStdString(f.reason);
    }
    s.cancelled = r.cancelled;
    s.incomplete = r.incomplete;
    if (r.incomplete) s.incompleteReason = sentenceOf(r.incompleteReason);
    if (!r.incomplete && !r.cancelled && !r.status.ok()) {
        s.stopReason = sentenceOf(r.refused.empty() ? r.status.message : r.refused);
        if (s.stopReason.isEmpty()) s.stopReason = tr("The export could not go on.");
    }
    return s;
}

Started ExportModel::start(const QString &destination, const QDate &day, const QString &folder)
{
    if (!m_runner) return {false, tr("JeffDrive is not connected to a drive, so there is nothing to export.")};
    if (m_running) return {false, tr("Another export is still running. Wait for it to finish, or stop it first.")};
    if (m_history && m_history->restoring()) return {false, tr("A restore is running right now. Wait for it to finish, then start the export.")};
    if (destination.trimmed().isEmpty()) return {false, tr("Choose a folder to export to first.")};
    ExportOptions eo = m_o.engine;
    if (day.isValid()) {
        if (day > latestDay()) return {false, tr("The end of that day has not come yet. Choose an earlier day, or export the drive as it is now.")};
        eo.asOf = true;
        eo.asOfMs = QDateTime(day.addDays(1), QTime(0, 0), m_o.zone).toMSecsSinceEpoch() - 1;
    }
    eo.folder = folder.toStdString();
    if (m_thread.joinable()) m_thread.join();   // (the last one has ended: it only posted its answer)

    auto token = std::make_shared<Token>();
    m_token = token;
    setRunning(true);
    Q_EMIT started();

    struct Prog {
        std::mutex m;
        QString current;
        quint64 filesDone = 0, filesTotal = 0, bytesTotal = 0;
        qint64 lastPost = -1;
    };
    auto prog = std::make_shared<Prog>();
    ExportModel *self = this;
    SyncRunner *runner = m_runner;
    const std::function<qint64()> steady = m_o.steadyMs;
    const qint64 gap = m_o.progressGapMs;
    const auto killAt = m_o.killAt;
    const auto onTask = m_o.onTask;
    const std::filesystem::path dest = pathOf(destination);
    m_thread = std::thread([=] {
        auto done = std::make_shared<Done>();
        auto note = [=](bool force) {
            ExportProgress p;
            {
                std::lock_guard<std::mutex> lock(prog->m);
                const qint64 now = steady();
                if (!force && prog->lastPost >= 0 && now - prog->lastPost < gap) return;
                prog->lastPost = now;
                p.filesDone = prog->filesDone;
                p.filesTotal = prog->filesTotal;
                p.bytesTotal = prog->bytesTotal;
                p.current = prog->current;
            }
            self->post([self, p] { Q_EMIT self->progress(p); });
        };
        std::string failure;
        done->task = runner->runTask(
            [&](Device &dev) {
                if (onTask) onTask();
                ExportControl c;
                c.cancelled = [token] { return token->stop.load(); };
                c.onTotal = [=](uint64_t files, uint64_t bytes) {
                    {
                        std::lock_guard<std::mutex> lock(prog->m);
                        prog->filesTotal = files;
                        prog->bytesTotal = bytes;
                    }
                    self->post([self, files, bytes] { Q_EMIT self->totals(files, bytes); });
                };
                c.onStart = [=](const std::string &path, uint64_t) {
                    {
                        std::lock_guard<std::mutex> lock(prog->m);
                        prog->current = QString::fromStdString(path);
                    }
                    note(false);
                };
                c.onFile = [=](const std::string &, int) {
                    {
                        std::lock_guard<std::mutex> lock(prog->m);
                        ++prog->filesDone;
                    }
                };
                c.killAt = killAt;
                if (token->stop) {   // stopped while it waited its turn
                    done->result.cancelled = true;
                    done->result.status = Status::good();
                    return;
                }
                done->result = exportDrive(dev, dest, eo, c);
            },
            &failure);
        done->failure = QString::fromStdString(failure);
        if (done->task == TaskResult::Done) note(true);
        self->post([self, done] { self->deliver(done, done->task, done->failure); });
    });
    return {true, {}};
}

void ExportModel::deliver(const std::shared_ptr<Done> &done, TaskResult t, const QString &failure)
{
    setRunning(false);
    m_token.reset();
    if (t == TaskResult::NotRun) {
        Q_EMIT refused(tr("JeffDrive is not running right now, so nothing can be exported. Start JeffDrive and try again."));
        return;
    }
    if (t == TaskResult::Failed) {
        const QString base = tr("JeffDrive ran into a problem and could not finish the export.");
        Q_EMIT refused(failure.isEmpty() ? base : base + QLatin1Char(' ') + tr("Details: %1").arg(failure));
        return;
    }
    const ExportSummary s = summaryOf(done->result);
    if (!s.stopReason.isEmpty() && s.written + s.alreadyThere + s.failed == 0) {
        Q_EMIT refused(s.stopReason);
        return;
    }
    Q_EMIT finished(s);
}

}   // namespace jd
