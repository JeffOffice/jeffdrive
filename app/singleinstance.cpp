#include "singleinstance.h"

#include <QCryptographicHash>
#include <QDir>
#include <QLocalSocket>

namespace jd {

SingleInstance::SingleInstance(const QString &key, QObject *parent) : QObject(parent), m_name(key)
{
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *s = m_server.nextPendingConnection()) {
            connect(s, &QLocalSocket::readyRead, this, [this, s] {
                if (s->readAll().contains("show")) Q_EMIT showRequested();
                s->disconnectFromServer();
            });
            connect(s, &QLocalSocket::disconnected, s, &QObject::deleteLater);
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
        probe.disconnectFromServer();
        return false;
    }
    QLocalServer::removeServer(m_name);   // (a socket file left by a program that crashed)
    return m_server.listen(m_name);
}

} // namespace jd
