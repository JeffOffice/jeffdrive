#include "singleinstance.h"

#include <QCryptographicHash>
#include <QDir>
#include <QLocalSocket>
#include <QTimer>

namespace jd {

SingleInstance::SingleInstance(const QString &key, QObject *parent) : QObject(parent), m_name(key)
{
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *s = m_server.nextPendingConnection()) {
            // The request may arrive on readyRead, or already be there (or come with the end of the connection): take it from either, once.
            // Whatever else arrives (or more than a short request) ends the connection: the first copy keeps no socket for a client that
            // sends junk, and a client that says nothing is closed by the timer.
            auto heard = [this, s] {
                if (s->property("heard").toBool() || s->bytesAvailable() <= 0) return;
                s->setProperty("heard", true);
                const QByteArray got = s->readAll();
                if (got.size() > 64 || !got.contains("show")) {
                    s->abort();
                    s->deleteLater();
                    return;
                }
                if (s->state() == QLocalSocket::ConnectedState) s->write("ok\n");   // (the second copy waits for this before it ends)
                Q_EMIT showRequested();
            };
            connect(s, &QLocalSocket::readyRead, this, [heard, s] {
                heard();
                if (s->property("heard").toBool() && s->state() == QLocalSocket::ConnectedState) s->disconnectFromServer();   // (it ends the connection once the answer is written)
            });
            connect(s, &QLocalSocket::disconnected, this, [heard, s] {
                heard();
                s->deleteLater();
            });
            QTimer *limit = new QTimer(s);   // (owned by the connection: it goes with it)
            limit->setSingleShot(true);
            connect(limit, &QTimer::timeout, s, [s] {
                s->abort();
                s->deleteLater();
            });
            limit->start(m_connectionTimeout);
        }
    });
}

QString SingleInstance::defaultKey()
{
    // one per user: the home folder tells users apart on a shared computer
    const QByteArray id = QCryptographicHash::hash(QDir::homePath().toUtf8(), QCryptographicHash::Sha1).toHex().left(12);
    return QStringLiteral("jeffdrive-") + QString::fromLatin1(id);
}

bool SingleInstance::start()
{
    QLocalSocket probe;
    probe.connectToServer(m_name);
    if (probe.waitForConnected(1000)) {
        probe.write("show\n");
        probe.waitForBytesWritten(1000);
        // Closing now could drop the bytes still in the pipe (on Windows the write is asynchronous): wait for the first copy's "ok".
        m_answered = probe.waitForReadyRead(m_answerWait) && probe.readAll().contains("ok");
        probe.disconnectFromServer();
        if (probe.state() != QLocalSocket::UnconnectedState) probe.waitForDisconnected(200);
        return false;
    }
    QLocalServer::removeServer(m_name);   // (a socket file left by a program that crashed)
    return m_server.listen(m_name);
}

} // namespace jd
