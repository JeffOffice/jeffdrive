#include "retentionmodel.h"

#include "policy.h"

#include <QCoreApplication>
#include <QMetaObject>

#include <algorithm>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::RetentionModel", text); }

RetentionView viewOf(const RetentionState &s)
{
    RetentionView v;
    v.known = true;
    v.chosenDays = s.chosenDays;
    v.effectiveDays = s.effectiveDays;
    v.pending = s.pending;
    if (s.pending && s.takesEffectAt > 0) v.takesEffect = QDateTime::fromSecsSinceEpoch(s.takesEffectAt);
    v.canUndo = s.canUndo;
    v.previousDays = s.previousDays;
    v.newestDevice = QByteArray(reinterpret_cast<const char *>(s.newestDevice.data()), int(s.newestDevice.size()));
    v.newestNumber = s.newestNumber;
    v.now = QDateTime::fromSecsSinceEpoch(s.nowSeconds);
    v.unreadable = s.unreadable;
    return v;
}

} // namespace

RetentionModel::RetentionModel(SyncRunner *runner, QObject *parent) : QObject(parent), m_runner(runner), m_alive(std::make_shared<bool>(true))
{
    qRegisterMetaType<jd::RetentionView>();
    qRegisterMetaType<jd::CleanupView>();
}

RetentionModel::~RetentionModel()
{
    *m_alive = false;
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> threads;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        threads.swap(m_threads);
    }
    for (auto &t : threads)
        if (t.first.joinable()) t.first.join();   // (a request that finds the runner stopped returns at once)
}

void RetentionModel::refresh() { start(Op::Read, 0, 0, QByteArray(), 0); }
void RetentionModel::choose(quint64 days, quint64 seenDays)
{
    if (m_writing) return;
    start(Op::Set, days, seenDays, QByteArray(), 0);
}
void RetentionModel::undo(const QByteArray &newestDevice, quint64 newestNumber)
{
    if (m_writing) return;
    start(Op::Undo, 0, 0, newestDevice, newestNumber);
}

void RetentionModel::checkCleanup() { start(Op::Cleanup, 0, 0, QByteArray(), 0); }
void RetentionModel::retireComputer(const QByteArray &device)
{
    if (m_writing) return;
    start(Op::Retire, 0, 0, device, 0);
}

void RetentionModel::start(Op op, quint64 days, quint64 seenDays, const QByteArray &device, quint64 number)
{
    if (!m_runner) {
        Q_EMIT failed(say("JeffDrive is not connected to a drive."));
        return;
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    if (op != Op::Read && op != Op::Cleanup) m_writing = true;
    std::thread th([this, op, days, seenDays, device, number, done, alive = m_alive] {
        struct Answer {
            RetentionView view;
            CleanupView cleanup;
            QString problem;
        };
        auto answer = std::make_shared<Answer>();
        {
            std::lock_guard<std::mutex> serial(m_serial);
            std::string failure;
            const TaskResult t = m_runner->runTask(
                [&](Device &dev) {
                    if (op == Op::Cleanup || op == Op::Retire) {
                        if (op == Op::Retire) {
                            DeviceId other{};
                            if (device.size() != int(other.size())) return;
                            std::copy(device.begin(), device.end(), other.begin());
                            if (!dev.retireComputer(other).ok()) {
                                answer->problem = say("The computer could not be marked as gone. Try again.");
                                return;
                            }
                        }
                        auto rep = dev.cleanupReport();
                        if (!rep.ok()) {
                            answer->problem = say("JeffDrive could not check what could be freed. Try again.");
                            return;
                        }
                        CleanupView &c = answer->cleanup;
                        c.known = true;
                        c.figuresKnown = rep.value.figures.known;
                        c.freeableBytes = rep.value.figures.freeableBytes;
                        c.heldBytes = rep.value.figures.heldBytes;
                        c.refused = rep.value.refused;
                        c.listProven = rep.value.listProven;
                        c.listAnswered = rep.value.listAnswered;
                        c.lastReason = QString::fromStdString(rep.value.lastRefusal.reason);
                        c.aboutThisComputer = rep.value.aboutThisComputer;
                        if (rep.value.lastRunAt != 0) c.lastRun = QDateTime::fromSecsSinceEpoch(rep.value.lastRunAt);
                        c.lastMoved = rep.value.lastMoved;
                        c.lastEmptied = rep.value.lastEmptied;
                        c.lastPolicyWait = rep.value.lastPolicyWait;
                        c.lastRestored = rep.value.lastRestored;
                        c.lastOutcome = static_cast<CleanupView::LastRun>(int(rep.value.lastOutcome));
                        c.lastUnchanged = rep.value.lastUnchanged;
                        if (rep.value.lastCheckedAt != 0) c.lastChecked = QDateTime::fromSecsSinceEpoch(rep.value.lastCheckedAt);
                        if (c.refused) {
                            const Refused &x = rep.value.refusal;
                            c.why = int(x.why);
                            c.paused = x.paused;
                            c.canRetire = x.canRetire;
                            c.reason = QString::fromStdString(x.reason);
                            c.computer = QString::fromStdString(x.computer);
                            if (x.hasDevice) c.device = QByteArray(reinterpret_cast<const char *>(x.device.data()), int(x.device.size()));
                            if (x.since != kNoTime) c.since = QDateTime::fromSecsSinceEpoch(x.since);
                        }
                        return;
                    }
                    bool changedElsewhere = false;
                    if (op == Op::Set) {
                        Status s = dev.setRetention(days, seenDays, &changedElsewhere);
                        if (changedElsewhere) answer->problem = say("The setting was changed on another computer.");   // (the answer below shows what it is now)
                        else if (!s.ok()) {
                            answer->problem = say("The new setting could not be saved to your drive. Try again.");
                            return;
                        }
                    } else if (op == Op::Undo) {
                        DeviceId newest{};
                        if (device.size() == int(newest.size())) std::copy(device.begin(), device.end(), newest.begin());
                        Status s = dev.undoRetention(newest, number, &changedElsewhere);
                        if (changedElsewhere) answer->problem = say("The setting was changed on another computer.");
                        else if (s.code == Status::BadArgument) {}   // nothing waits any more (it was undone already): the answer below shows it
                        else if (!s.ok()) {
                            answer->problem = say("The change could not be undone. Try again.");
                            return;
                        }
                    }
                    Result<RetentionState> r = dev.retention();
                    if (r.ok()) answer->view = viewOf(r.value);
                    else if (op == Op::Read) answer->problem = say("JeffDrive could not read how long your drive keeps old versions.");
                },
                &failure);
            if (t != TaskResult::Done && answer->problem.isEmpty()) answer->problem = say("JeffDrive is not running right now. Start JeffDrive and try again.");
        }
        QCoreApplication *app = QCoreApplication::instance();
        if (app) {
            QMetaObject::invokeMethod(
                app, [this, alive, answer, op] {
                    if (!*alive) return;
                    if (op != Op::Read && op != Op::Cleanup) m_writing = false;
                    if (!answer->problem.isEmpty()) Q_EMIT failed(answer->problem);
                    if (answer->view.known) Q_EMIT changed(answer->view);
                    if (answer->cleanup.known) Q_EMIT cleanupChanged(answer->cleanup);
                },
                Qt::QueuedConnection);
        }
        done->store(true);
    });
    std::lock_guard<std::mutex> lock(m_mutex);
    // finished requests are collected now
    for (auto it = m_threads.begin(); it != m_threads.end();) {
        if (it->second->load()) {
            if (it->first.joinable()) it->first.join();
            it = m_threads.erase(it);
        } else {
            ++it;
        }
    }
    m_threads.emplace_back(std::move(th), done);
}

} // namespace jd
