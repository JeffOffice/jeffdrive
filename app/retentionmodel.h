#pragma once
// How long the drive keeps old versions and deleted files (engine/policy.h), as the Drives tab sees it. Every request runs on the
// sync runner's own thread (a request to the bucket never blocks the window) and its answer comes back on the window's thread. Nothing here
// removes anything from the bucket.

#include "policy.h"
#include "syncrunner.h"

#include <QDateTime>
#include <QObject>
#include <QString>

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace jd {

struct RetentionView {
    bool known = false;               // false: the drive could not be asked (not connected, no answer)
    quint64 chosenDays = 0;           // what was chosen last (kForeverDays: Forever)
    quint64 effectiveDays = 0;        // what the drive keeps by now (never shorter than chosen)
    bool pending = false;             // a shorter choice is waiting its 7 days
    QDateTime takesEffect;            // when it takes effect (the computer's time zone); valid only while pending
    bool canUndo = false;
    quint64 previousDays = 0;
};

class RetentionModel : public QObject {
    Q_OBJECT
public:
    // `runner` is not owned and must outlive the model (null: every request says "not connected").
    explicit RetentionModel(SyncRunner *runner, QObject *parent = nullptr);
    ~RetentionModel() override;

    // Asks the drive what it keeps by; answers with changed().
    void refresh();
    // Writes a new choice (days; kForeverDays for Forever); answers with changed(), or failed().
    void choose(quint64 days);
    // Writes the setting before the newest one again; answers like choose().
    void undo();

Q_SIGNALS:
    void changed(const jd::RetentionView &view);
    void failed(const QString &why);

private:
    enum class Op { Read, Set, Undo };
    void start(Op op, quint64 days);
    SyncRunner *m_runner;
    std::shared_ptr<bool> m_alive;
    std::mutex m_mutex;
    std::vector<std::pair<std::thread, std::shared_ptr<std::atomic<bool>>>> m_threads;
    // One request at a time, in the order asked: a later choice never lands before an earlier one.
    std::mutex m_serial;
};

} // namespace jd

Q_DECLARE_METATYPE(jd::RetentionView)
