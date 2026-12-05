#pragma once
// A stand-in for api.github.com, for the update check's tests. Nothing here reaches a real host: the program's proxy is set to this
// server, which answers the proxy's CONNECT, then speaks TLS with a throwaway certificate for api.github.com (made only for these
// tests, good for 100 years, trusted only inside the test program), and answers the one request with what the test chose. It keeps
// the request exactly as it arrived, so a test can read what the program sent.

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QNetworkProxy>
#include <QPointer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>

namespace jdtest {

class FakeGitHub : public QTcpServer {
public:
    struct Reply {
        int status = 200;
        QByteArray body;
        bool hangUp = false;   // close the connection without answering
    };

    FakeGitHub()
    {
        // (the key and certificate of the throwaway pair)
        m_key = QSslKey(QByteArray(kKey), QSsl::Rsa, QSsl::Pem);
        m_cert = QSslCertificate(QByteArray(kCert), QSsl::Pem);
    }
    ~FakeGitHub() override { leave(); }

    // True when this system's TLS can serve (the test skips otherwise: only the OpenSSL backend is used for it).
    bool usable() const { return QSslSocket::supportsSsl() && QSslSocket::activeBackend() == QLatin1String("openssl") && !m_key.isNull() && !m_cert.isNull(); }

    // Starts listening, makes the program's connections go through this server, and trusts its certificate.
    bool enter()
    {
        if (!listen(QHostAddress::LocalHost, 0)) return false;
        m_oldProxy = QNetworkProxy::applicationProxy();
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), serverPort()));
        QSslConfiguration cfg = QSslConfiguration::defaultConfiguration();
        m_oldConfig = cfg;
        QList<QSslCertificate> ca = cfg.caCertificates();
        ca << m_cert;
        cfg.setCaCertificates(ca);
        QSslConfiguration::setDefaultConfiguration(cfg);
        m_in = true;
        return true;
    }
    void leave()
    {
        if (!m_in) return;
        m_in = false;
        QNetworkProxy::setApplicationProxy(m_oldProxy);
        QSslConfiguration::setDefaultConfiguration(m_oldConfig);
        close();
    }

    void setReply(const Reply &r) { m_reply = r; }
    // What the proxy was asked to connect to ("api.github.com:443"), one entry for each connection.
    QStringList connects() const { return m_connects; }
    // Every request that came through, from its request line to the blank line, as received.
    QList<QByteArray> requests() const { return m_requests; }
    int answered() const { return m_answered; }

protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto *s = new QSslSocket(this);
        s->setSocketDescriptor(descriptor);
        QObject::connect(s, &QSslSocket::disconnected, s, &QObject::deleteLater);
        auto *stage = new int(0);
        QObject::connect(s, &QObject::destroyed, [stage] { delete stage; });
        QObject::connect(s, &QSslSocket::readyRead, s, [this, s, stage] {
            if (*stage == 0 && s->bytesAvailable() > 0) {
                m_buffer[s] += s->readAll();
                const int end = m_buffer[s].indexOf("\r\n\r\n");
                if (end < 0) return;
                const QByteArray line = m_buffer[s].left(m_buffer[s].indexOf("\r\n"));   // "CONNECT api.github.com:443 HTTP/1.1"
                m_connects << QString::fromLatin1(line.split(' ').value(1));
                m_buffer.remove(s);
                *stage = 1;
                s->write("HTTP/1.1 200 Connection established\r\n\r\n");
                s->flush();
                s->setLocalCertificate(m_cert);
                s->setPrivateKey(m_key);
                s->startServerEncryption();
            } else if (*stage == 1 && s->bytesAvailable() > 0) {
                m_buffer[s] += s->readAll();
                const int end = m_buffer[s].indexOf("\r\n\r\n");
                if (end < 0) return;
                m_requests << m_buffer[s].left(end);
                m_buffer.remove(s);
                *stage = 2;
                if (m_reply.hangUp) {
                    s->abort();
                } else {
                    const QByteArray head = "HTTP/1.1 " + QByteArray::number(m_reply.status) + " X\r\nContent-Type: application/json\r\nContent-Length: " +
                                            QByteArray::number(m_reply.body.size()) + "\r\nConnection: close\r\n\r\n";
                    s->write(head + m_reply.body);
                    s->flush();
                    s->disconnectFromHost();
                }
                ++m_answered;
            }
        });
    }

private:
    static constexpr const char *kKey = R"PEM(
-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQDorU/wq63fZNUX
RriwX2OuChCyq+ZRu4mOCf53cWsv+whXaeYl6C6k6u1r9eSWV2zr0giyMRZGjkCl
jDsnyjWOTyB7HoVlWBo/8jumh5BCyJ5V8enJPFo7/dedd81JoswKprI745tAC9lt
CReS0A43sWvoOdnVKcFfovSdynZlqyTxb81ME7FDtbjvSPnO3v7du0J5g30VIF4r
uDge6Ad2Ay/NzQySKyPeBMZWLy1bB1Tzs48hzun20/erO+zCsgS2jbUpFEbEv4xt
mTIvt6RShHsFagNgiDQiLgCwYcZGEzztZn6IDk0NuaXzssfK+4z9mx5TNXbg513G
k/kxTsH3AgMBAAECggEABWg5qlsjAEUEmrTfB+I/m8TKHIzYHmAgUzeyPS5aklPg
Hr/sREdABj8bY13kgQXpFxXbc+CmJt+Zav92RHdzhSoblCDicrd4bLIBZt5RoOuu
mkqz5yRK6If+ob8t+x8YZMr462Ffsz5TQDBs5tGE8xBhdJUbldORldpgmuYgmD41
lFxQN/eGz0a/wr10LAovu3tpT916OU65C3NP6pij/p3+K2s8elZf21KtmezyVc4F
aUWYTVUKuotSnD+cWl3YkN73kHIXr6eZIHFh6INJ/uUs/vx44xfDjEFZSpaFg4ZU
b0+Ci2dLlhphNcV6duHTCa5O58Vat1zXTpAOrE7tOQKBgQD97HB2UjWjul8PMpMY
q3EnSuRvJnLJvegjKPe/sRysfWmWHYy5DKvRybcL+cjEVGyL10SIs7u77kgkRvYM
FAx4jlZwuXfYI+v5GCdQudkfazcL7bX9rqJl7Sm+yF04RrQcFQqhU6WSNjWuejb4
XgJ0NUh+bEnrKe6V8SPdd7uDawKBgQDqlGVFyKj5Zh0rloSk4SRB3JswOzthWWns
/PoQOpoBgRcy6q2aBcY4v6owmCXR9I8msAPbEz+2l2nYgabDm0hv9zZajezBtPML
gr5NZC/J9Q6WOuxafCrzWgN+QtFFNQSz+9XAz+srOgWCy5BHC27F1F30xhlaLQt+
epvFmgqqpQKBgApLaK/TW2tc5fe2xDHu2XKPXb2H4IV/Vob+ZTT3WENB/mLgpdDm
y5yAwhQRN2uGRLRSsOud5dGTsocN/XG16l+E3cpKKqqvoiSCLy3dqwjUDvJD2+oC
B4F8YQHkG6tpamntDHZH7uGDox+Ewu/E1/KgKmU9vK11EMAxe5PCA+8rAoGAKufX
mir4lR1TSoyuWEYBzrYeAHVlCApFsJ4Y0u0VDB9jceGwvRI/TlPoOhkqGbvkjwv0
uJZNugT5zCryqKZ3WltaKrf4zPle1wUj753ai9LxxxKh9m7toDMfnnF0O3dWE+GF
GE4vUmm7Zk/7ZLM3oKGWSdYN/wtsJcchRMRHHS0CgYEAsN0/X8PJo9H06XR5h9mB
aJVSMqxg0rr6lAGI9TU3DgBmYlW5I7q6EZgDJfLdO+VoaVjIj+6kaITnCI36NrRf
+xo8JMRvsADzgxtXFlPp/owtkrOgODQ8PZfElJDDlrQn4UWzRIIBFgvb0gUZZHno
dd9c8dhH1blw2mkkj1YfjQY=
-----END PRIVATE KEY-----
)PEM";
    static constexpr const char *kCert = R"PEM(
-----BEGIN CERTIFICATE-----
MIIDMDCCAhigAwIBAgIUOwImdJfefHyxLuOHN2j55AS7XM0wDQYJKoZIhvcNAQEL
BQAwGTEXMBUGA1UEAwwOYXBpLmdpdGh1Yi5jb20wIBcNMjYxMjA1MTk0MTAyWhgP
MjEyNjExMTExOTQxMDJaMBkxFzAVBgNVBAMMDmFwaS5naXRodWIuY29tMIIBIjAN
BgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA6K1P8Kut32TVF0a4sF9jrgoQsqvm
UbuJjgn+d3FrL/sIV2nmJegupOrta/Xkllds69IIsjEWRo5ApYw7J8o1jk8gex6F
ZVgaP/I7poeQQsieVfHpyTxaO/3XnXfNSaLMCqayO+ObQAvZbQkXktAON7Fr6DnZ
1SnBX6L0ncp2Zask8W/NTBOxQ7W470j5zt7+3btCeYN9FSBeK7g4HugHdgMvzc0M
kisj3gTGVi8tWwdU87OPIc7p9tP3qzvswrIEto21KRRGxL+MbZkyL7ekUoR7BWoD
YIg0Ii4AsGHGRhM87WZ+iA5NDbml87LHyvuM/ZseUzV24OddxpP5MU7B9wIDAQAB
o24wbDAdBgNVHQ4EFgQU4rWte+qQ3Y841yh59yk6DMqxzlswHwYDVR0jBBgwFoAU
4rWte+qQ3Y841yh59yk6DMqxzlswGQYDVR0RBBIwEIIOYXBpLmdpdGh1Yi5jb20w
DwYDVR0TAQH/BAUwAwEB/zANBgkqhkiG9w0BAQsFAAOCAQEAH5pbK4Hp/fUsWP0K
aDvK83RA+NazVN8xlX4poiDeAPmzGnUvC8jNMqe5ItyCqpe4oLrA1OzWYSgEuEjI
vtKSQSiaAqmCfYqm1L4oiXbow0DAMcWM8t/2VTcNkvM1Km3iz5OTkyIeaSRXDKCZ
WIU2R0Ib8isFKwZi00zL6u7LjAErh1TD3x4NWbgjhoeb8ivsx/mQYZG+WhH3JC3h
M034RXtHDp8VN7/QzzqKUNAUMAiIRyNxOpeuPZlzz8tsgNAx8FiHxvK4uOzxlI/B
zQeWeMRWE0QbunQ0D9UtluM5osdPC71q+iS69QoCk00IY+YTyEXx4DWPi+EQoiu+
l+ko2g==
-----END CERTIFICATE-----
)PEM";
    QSslKey m_key;
    QSslCertificate m_cert;
    QNetworkProxy m_oldProxy;
    QSslConfiguration m_oldConfig;
    Reply m_reply;
    QStringList m_connects;
    QList<QByteArray> m_requests;
    QHash<QSslSocket *, QByteArray> m_buffer;
    int m_answered = 0;
    bool m_in = false;
};

} // namespace jdtest
