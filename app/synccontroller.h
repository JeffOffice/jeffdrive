#pragma once
// The one place the app keeps what JeffDrive is doing: the status the tray
// and the window show, the pause choices, and the list of recent files. The
// real sync runner will feed it later; until then only a developer switch
// does (applyDemoState).

#include "syncstatus.h"

#include <QDateTime>
#include <QObject>
#include <QStringList>
#include <functional>

class QTimer;

namespace jd {

class SyncController : public QObject {
    Q_OBJECT
public:
    using Clock = std::function<QDateTime()>;
    enum class PauseChoice { OneHour, UntilTomorrow, UntilResumed };

    // `clock` says what time it is (null: the system's); tests hand in their own.
    explicit SyncController(Clock clock = nullptr, QObject *parent = nullptr);

    const SyncStatus &status() const { return m_status; }
    void setStatus(const SyncStatus &status);
    QDateTime now() const { return m_clock(); }

    // The JeffDrive folder (empty: none set up) and the last files changed in it, newest first.
    QString folder() const { return m_folder; }
    void setFolder(const QString &folder);
    QStringList recentFiles() const { return m_recent; }
    void setRecentFiles(const QStringList &files);

    // Does nothing unless a drive is set up. The paused look is kept until
    // resume() or the time is up (checkPauseExpired).
    void pause(PauseChoice choice);
    void resume();
    // Ends a timed pause whose time has come; the timer calls it, and so do tests.
    void checkPauseExpired();

    // True once a runner feeds this controller: the status then comes only from setStatus(), and pause() and
    // resume() are sent out as requests (pauseRequested, resumeRequested) instead of changing it.
    void setDriven(bool driven) { m_driven = driven; }
    bool driven() const { return m_driven; }

    // JD_DEMO_STATE: "uptodate", "syncing", "paused", "needsyou", "notconnected".
    // Returns false for any other name and changes nothing.
    bool applyDemoState(const QString &name);

Q_SIGNALS:
    void changed();
    // Driven mode: the person chose to pause (until when; invalid: until resumed), or to resume.
    void pauseRequested(const QDateTime &until);
    void resumeRequested();

private:
    Clock m_clock;
    SyncStatus m_status;
    SyncStatus m_beforePause;   // what resume() goes back to
    QString m_folder;
    QStringList m_recent;
    QTimer *m_timer;
    bool m_driven = false;
};

} // namespace jd
