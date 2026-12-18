#pragma once
// Files this computer still holds that the drive deleted earlier, after it lost its records: the engine holds them and asks (Device::
// observer.awaitingChoice). This is the app's side of the question: which files wait, the person's answer ("Delete Here" or "Keep as
// Copies"), what could not be done, and the files held back as "not backed up yet". The answer runs on a thread of its own through a
// backend (the runner's thread in the program): nothing here waits for the engine on the window's thread.

#include "syncstatus.h"

#include <QList>
#include <QMetaType>
#include <QObject>
#include <QString>
#include <QStringList>

#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace jd {

// A file that stayed where it is, and why (a sentence for the person).
struct ChoiceFailure {
    QString path, sentence;
    bool operator==(const ChoiceFailure &o) const { return path == o.path && sentence == o.sentence; }
};

// What an answer did.
struct ChoiceAnswer {
    QStringList done;                 // the paths that were answered
    QList<ChoiceFailure> failed;      // the paths that stay as they are
    bool ran = true;                  // false: nothing could be asked (the drive is not running)
};

// Carries the person's answer to the engine. Both calls block until the engine is done; the model calls them off the window's thread.
class ComebackBackend {
public:
    virtual ~ComebackBackend() = default;
    virtual ChoiceAnswer deleteHere(const QStringList &paths) = 0;
    virtual ChoiceAnswer keepAsCopies(const QStringList &paths) = 0;
};

// Moves one file to the system's Trash or Recycle Bin (QFile::moveToTrash: Linux, Windows, and macOS). False, with the file left, when the
// system refuses. Never deletes for good.
bool moveFileToTrash(const std::filesystem::path &file);

class ComebackModel : public QObject {
    Q_OBJECT
public:
    // `backend` is not owned and must outlive the model (null: an answer says the drive is not running).
    explicit ComebackModel(ComebackBackend *backend = nullptr, QObject *parent = nullptr);
    ~ComebackModel() override;   // waits for an answer under way
    void setBackend(ComebackBackend *backend) { m_backend = backend; }

    // The engine's list of waiting files, as of its last walk (empty: none wait). The notice is asked for (noticeWanted) when a file that was
    // not waiting before is on it; the same files again, or fewer, ask for nothing.
    void setAwaiting(const QStringList &paths);
    // Files held back, not backed up yet, and why (empty: over).
    void setNotBackedUp(const QStringList &paths, const QString &reason);

    QStringList awaiting() const { return m_awaiting; }
    bool busy() const { return m_busy; }
    // What the last answer could not do (until the next answer or dismissFailures()), for Delete Here and for Keep as Copies.
    QList<ChoiceFailure> failures() const { return m_failures; }
    // What Status shows: one issue for each waiting file, each file that could not be answered (otherPath: the sentence; stillWaits says whether the engine still
    // asks about it, as of now), and each file held
    // back (otherPath: the reason).
    std::vector<Issue> issues() const;

    // The person's answers: for every file that waits now. Return at once; answered() says how it ended. Nothing waits: ignored.
    void deleteHere();
    void keepAsCopies();
    // The person chose to decide later and now wants the notice again (the card's button).
    void reopen();
    void dismissFailures();

Q_SIGNALS:
    void noticeWanted();
    void busyChanged();           // an answer began or ended (busy())
    void awaitingChanged();       // the list of waiting files changed (an empty list: the notice is over)
    void issuesChanged();         // what Status shows changed
    void answered(const jd::ChoiceAnswer &answer);

private:
    void answer(bool keep);
    ComebackBackend *m_backend;
    QStringList m_awaiting;
    QStringList m_unsure;
    QString m_unsureReason;
    QList<ChoiceFailure> m_failures;
    bool m_failuresAreKeep = false;
    bool m_busy = false;
    std::mutex m_mutex;
    std::thread m_thread;
};

} // namespace jd

Q_DECLARE_METATYPE(jd::ChoiceAnswer)
