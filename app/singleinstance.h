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
    // one answered; it has been asked to show its window. A second copy waits at most about 4 s (connect, write, answer, disconnect), and
    // only when the first is hung; normally it takes milliseconds.
    bool start();
    // What start() decided: this copy is the first; the first copy answered (and was asked to show its window); or a first copy holds the
    // name but did not answer in time (it may be hung), and the program tells the person, then ends.
    enum Outcome { BecameFirst, HandedOff, FirstNotAnswering };
    Outcome run();
    // The sentence shown for FirstNotAnswering.
    static QString notRespondingText();
    static QString defaultKey();
    // After start() returned false: true when the first copy said it heard the request. False when it did not answer in time (it may be
    // hung); this copy still ends then.
    bool answered() const { return m_answered; }
    // How long start() waits for that answer, in milliseconds (2000 unless changed; the tests make it short).
    void setAnswerWait(int ms) { m_answerWait = ms; }
    // How long the first copy keeps a connection that has not sent the request (5000 unless changed; the tests make it short).
    void setConnectionTimeout(int ms) { m_connectionTimeout = ms; }

Q_SIGNALS:
    void showRequested();

private:
    QString m_name;
    bool m_answered = false;
    int m_answerWait = 2000;
    int m_connectionTimeout = 5000;
    QLocalServer m_server;
};

} // namespace jd
