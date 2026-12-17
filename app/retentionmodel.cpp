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
    return v;
}

} // namespace

RetentionModel::RetentionModel(SyncRunner *runner, QObject *parent) : QObject(parent), m_runner(runner), m_alive(std::make_shared<bool>(true))
{
    qRegisterMetaType<jd::RetentionView>();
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

void RetentionModel::refresh() { start(Op::Read, 0); }
void RetentionModel::choose(quint64 days) { start(Op::Set, days); }
void RetentionModel::undo() { start(Op::Undo, 0); }

void RetentionModel::start(Op op, quint64 days)
{
    if (!m_runner) {
        Q_EMIT failed(say("JeffDrive is not connected to a drive."));
        return;
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread th([this, op, days, done, alive = m_alive] {
        struct Answer {
            RetentionView view;
            QString problem;
        };
        auto answer = std::make_shared<Answer>();
        {
            std::lock_guard<std::mutex> serial(m_serial);
            std::string failure;
            const TaskResult t = m_runner->runTask(
                [&](Device &dev) {
                    if (op == Op::Set) {
                        Status s = dev.setRetention(days);
                        if (!s.ok()) {
                            answer->problem = say("The new setting could not be saved to your drive. Try again.");
                            return;
                        }
                    } else if (op == Op::Undo) {
                        Status s = dev.undoRetention();
                        if (!s.ok()) {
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
                app, [this, alive, answer] {
                    if (!*alive) return;
                    if (!answer->problem.isEmpty()) Q_EMIT failed(answer->problem);
                    if (answer->view.known) Q_EMIT changed(answer->view);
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
