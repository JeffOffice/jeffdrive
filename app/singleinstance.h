#pragma once
// One JeffDrive per person: a second start asks the first to show its window
// and ends. The two talk over a local socket named from `key`.

#include <QLocalServer>
#include <QObject>

namespace jd {

class SingleInstance : public QObject {
    Q_OBJECT
public:
    // `key` names the socket; the program uses one per user (defaultKey).
    explicit SingleInstance(const QString &key, QObject *parent = nullptr);
    // True when this is the first JeffDrive and now listens. False when another
    // one answered; it has been asked to show its window.
    bool start();
    static QString defaultKey();
    // After start() returned false: true when the first copy said it heard the request. False when it did not answer in time (it may be
    // hung); this copy still ends then.
    bool answered() const { return m_answered; }
    // How long start() waits for that answer, in milliseconds (2000 unless changed; the tests make it short).
    void setAnswerWait(int ms) { m_answerWait = ms; }

Q_SIGNALS:
    void showRequested();

private:
    QString m_name;
    bool m_answered = false;
    int m_answerWait = 2000;
    QLocalServer m_server;
};

} // namespace jd
