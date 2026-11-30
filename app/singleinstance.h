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

Q_SIGNALS:
    void showRequested();

private:
    QString m_name;
    QLocalServer m_server;
};

} // namespace jd
