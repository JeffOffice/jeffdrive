#include "singleinstance.h"

#include "realhome.h"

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
            // The request may arrive on readyRead, in more than one piece, or already be there (or come with the end of the connection):
            // take it from any of them, once. The bytes read so far are kept for as long as they are the start of the request and short;
            // anything else ends the connection: the first copy keeps no socket for a client that sends junk, and a client that says
            // nothing (or never finishes) is closed by the timer.
            auto heard = [this, s] {
                if (s->property("heard").toBool() || s->property("dropped").toBool()) return;
                QByteArray got = s->property("got").toByteArray();
                got += s->readAll();
                if (got.isEmpty()) return;
                static const QByteArray request("show");
                const bool prefix = got.size() < request.size() ? request.startsWith(got) : got.startsWith(request);
                if (got.size() > 64 || !prefix) {
                    s->setProperty("dropped", true);
                    s->abort();
                    s->deleteLater();
                    return;
                }
                if (got.size() < request.size()) {
                    s->setProperty("got", got);
                    return;
                }
                s->setProperty("heard", true);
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
            connect(limit, &QTimer::timeout, s, [heard, s] {
                // A request that is already waiting (the loop was busy) is heard before the connection is given up on.
                const bool before = s->property("heard").toBool();
                heard();
                if (!before && s->property("heard").toBool() && s->state() == QLocalSocket::ConnectedState) {
                    s->disconnectFromServer();
                    return;
                }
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
    const QByteArray id = QCryptographicHash::hash(realHomeFolder().toUtf8(), QCryptographicHash::Sha256).toHex().left(12);
    return QStringLiteral("jeffdrive-") + QString::fromLatin1(id);
}

QString SingleInstance::notRespondingText()
{
    return tr("JeffDrive is already running but is not responding. Close it or restart your computer, and then start JeffDrive again.");
}

bool SingleInstance::start() { return run() == BecameFirst; }

SingleInstance::Outcome SingleInstance::run()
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
        return m_answered ? HandedOff : FirstNotAnswering;
    }
    QLocalServer::removeServer(m_name);   // (a socket file left by a program that crashed)
    return m_server.listen(m_name) ? BecameFirst : FirstNotAnswering;   // (a name that is still held, but takes no connection, is a first copy that is stuck)
}

} // namespace jd
