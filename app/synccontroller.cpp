#include "synccontroller.h"

#include "realhome.h"

#include <QDir>
#include <QTime>
#include <QTimer>

namespace jd {

SyncController::SyncController(Clock clock, QObject *parent)
    : QObject(parent), m_clock(clock ? clock : Clock([] { return QDateTime::currentDateTime(); })), m_timer(new QTimer(this))
{
    m_timer->setInterval(15000);
    connect(m_timer, &QTimer::timeout, this, &SyncController::checkPauseExpired);
}

void SyncController::setStatus(const SyncStatus &status)
{
    m_status = status;
    if (m_status.state == SyncStatus::State::Paused && m_status.pausedUntil.isValid()) m_timer->start();
    else m_timer->stop();
    Q_EMIT changed();
}

void SyncController::setFolder(const QString &folder)
{
    m_folder = folder;
    Q_EMIT changed();
}

void SyncController::setRecentFiles(const QStringList &files)
{
    m_recent = files;
    Q_EMIT changed();
}

void SyncController::pause(PauseChoice choice)
{
    if (!m_status.setUp || m_status.state == SyncStatus::State::Starting || m_status.state == SyncStatus::State::CannotStart) return;
    QDateTime until;
    const QDateTime t = now();
    switch (choice) {
    case PauseChoice::OneHour: until = t.addSecs(3600); break;
    case PauseChoice::UntilTomorrow: until = QDateTime(t.date().addDays(1), QTime(6, 0)); break;
    case PauseChoice::UntilResumed: break;
    }
    if (m_driven) {   // the runner pauses, and says so in the next status
        Q_EMIT pauseRequested(until);
        return;
    }
    if (m_status.state != SyncStatus::State::Paused) m_beforePause = m_status;
    SyncStatus s = m_status;
    s.state = SyncStatus::State::Paused;
    s.pausedUntil = until;
    setStatus(s);
}

void SyncController::resume()
{
    if (m_driven) {
        Q_EMIT resumeRequested();
        return;
    }
    if (m_status.state != SyncStatus::State::Paused) return;
    SyncStatus s = m_beforePause;
    s.setUp = m_status.setUp;
    s.pausedUntil = QDateTime();
    if (s.state == SyncStatus::State::Paused) s.state = SyncStatus::State::UpToDate;
    setStatus(s);
}

void SyncController::checkPauseExpired()
{
    if (m_driven) return;   // the runner ends a timed pause itself
    if (m_status.state == SyncStatus::State::Paused && m_status.pausedUntil.isValid() && now() >= m_status.pausedUntil) resume();
}

bool SyncController::applyDemoState(const QString &name)
{
    using State = SyncStatus::State;
    if (m_driven) return false;   // a real drive is running
    SyncStatus s;
    s.setUp = true;
    if (name == QLatin1String("uptodate")) { s.state = State::UpToDate; s.fileCount = 12480; }
    else if (name == QLatin1String("syncing")) { s.state = State::Syncing; s.fileCount = 12480; s.filesLeft = 214; s.secondsLeft = 360; }
    else if (name == QLatin1String("paused")) { s.state = State::Paused; s.fileCount = 12480; }
    else if (name == QLatin1String("needsyou")) { s.state = State::NeedsYou; s.fileCount = 12480; s.problemCount = 1; }
    else if (name == QLatin1String("notconnected")) { s.state = State::NotConnected; s.fileCount = 12480; }
    else return false;
    m_beforePause = s;
    if (s.state == State::Paused) m_beforePause.state = State::UpToDate;
    m_folder = realHomeFolder() + QStringLiteral("/JeffDrive");
    setStatus(s);
    return true;
}

} // namespace jd
