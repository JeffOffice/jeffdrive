#include "appsettings.h"

#include "leaveout.h"
#include "transferpool.h"

#include "app/theme.h"

#include <QCoreApplication>
#include <QLocale>
#include <QMetaObject>
#include <QNetworkProxyFactory>
#include <QRegularExpression>
#include <QUrl>

#include <mutex>
#include <optional>
#include <thread>

namespace jd {

namespace {

constexpr char kTheme[] = "ui/theme";
constexpr char kNotice[] = "notices/conflictKept";
constexpr char kUpload[] = "sync/uploadBytesPerSecond";
constexpr char kDownload[] = "sync/downloadBytesPerSecond";
constexpr char kHalf[] = "sync/halfProcessor";
constexpr char kProxyMode[] = "net/proxyMode";
constexpr char kProxyHost[] = "net/proxyHost";
constexpr char kProxyPort[] = "net/proxyPort";
constexpr char kProxyUser[] = "net/proxyUser";
constexpr char kProxyHasPassword[] = "net/proxyHasPassword";
constexpr char kLeaveOutEdited[] = "leaveOut/edited";
constexpr char kLeaveOutNames[] = "leaveOut/names";

QString say(const char *text) { return QCoreApplication::translate("jd::AppSettings", text); }

quint64 readLimit(const SettingsStore &s, const char *key)
{
    const quint64 v = s.value(QLatin1String(key), 0).toULongLong();
    return v == 0 || (v >= AppSettings::kMinLimit && v <= AppSettings::kMaxLimit) ? v : 0;   // (a damaged file means no limit)
}

// The host without the brackets an address may be written in.
QString bareHost(const QString &host)
{
    const QString h = host.trimmed();
    return h.size() > 2 && h.startsWith(QLatin1Char('[')) && h.endsWith(QLatin1Char(']')) ? h.mid(1, h.size() - 2) : h;
}

bool validName(const QString &host)
{
    if (host.isEmpty() || host.size() > 253) return false;
    static const QRegularExpression label(QStringLiteral("^[A-Za-z0-9_]([A-Za-z0-9_-]{0,61}[A-Za-z0-9_])?$"));
    bool allNumbers = true;
    for (const QString &l : host.split(QLatin1Char('.'))) {
        if (!label.match(l).hasMatch()) return false;
        static const QRegularExpression digits(QStringLiteral("^[0-9]+$"));
        allNumbers = allNumbers && digits.match(l).hasMatch();
    }
    if (allNumbers) {   // (it must then be an address of four numbers)
        QHostAddress a;
        return a.setAddress(host) && a.protocol() == QAbstractSocket::IPv4Protocol;
    }
    return true;
}

bool validHost(const QString &host)
{
    const QString h = bareHost(host);
    if (h.contains(QLatin1Char(':'))) {
        QHostAddress a;
        return a.setAddress(h) && a.protocol() == QAbstractSocket::IPv6Protocol;
    }
    return validName(h);
}

QString secretReason(SecretError e)
{
    switch (e) {
    case SecretError::Denied: return say("The password store is locked, so the password was not saved.");
    case SecretError::NoStoreAvailable: return say("This computer's password store is not available, so the password was not saved.");
    default: return say("The password could not be saved in the password store.");
    }
}

std::string proxyUrlFor(const QString &host, int port)
{
    const QString h = bareHost(host);
    return QStringLiteral("http://%1:%2").arg(h.contains(QLatin1Char(':')) ? QLatin1Char('[') + h + QLatin1Char(']') : h).arg(port).toStdString();
}

} // namespace

class QSettingsStore : public SettingsStore {
public:
    explicit QSettingsStore(QSettings *s) : m_s(s) {}
    QVariant value(const QString &key, const QVariant &fallback) const override { return m_s->value(key, fallback); }
    void setValue(const QString &key, const QVariant &v) override { m_s->setValue(key, v); }
    void sync() override { m_s->sync(); }

private:
    QSettings *m_s;
};

// Writes the proxy password to the secret store on a thread of its own, one write at a time and only the newest wanted one (typing a
// second password while the first waits on a locked store replaces it).
struct AppSettings::PasswordWriter {
    std::mutex m;
    AppSettings *owner = nullptr;
    std::shared_ptr<SecretStore> secrets;
    std::optional<QString> pending;
    bool running = false;

    void run()
    {
        for (;;) {
            QString password;
            {
                std::lock_guard<std::mutex> g(m);
                if (!pending) {
                    running = false;
                    return;
                }
                password = *pending;
                pending.reset();
            }
            SecretError e = SecretError::NoStoreAvailable;
            if (secrets) e = password.isEmpty() ? secrets->remove(QLatin1String(kProxyPasswordName)) : secrets->write(QLatin1String(kProxyPasswordName), password);
            const bool ok = e == SecretError::None;
            const bool has = !password.isEmpty();
            const QString reason = ok ? QString() : secretReason(e);
            std::lock_guard<std::mutex> g(m);
            if (owner) {
                AppSettings *o = owner;
                QMetaObject::invokeMethod(o, [o, ok, has, reason] { o->finishPassword(ok, has, reason); }, Qt::QueuedConnection);
            }
        }
    }
};

AppSettings::AppSettings(QSettings *store, std::shared_ptr<SecretStore> secrets, QObject *parent)
    : AppSettings(std::make_unique<QSettingsStore>(store), std::move(secrets), parent)
{
}

AppSettings::AppSettings(std::unique_ptr<SettingsStore> store, std::shared_ptr<SecretStore> secrets, QObject *parent)
    : QObject(parent), m_store(std::move(store)), m_secrets(secrets), m_limits(std::make_shared<TransferLimits>()), m_writer(std::make_shared<PasswordWriter>())
{
    m_writer->owner = this;
    m_writer->secrets = std::move(secrets);
    m_limits->upload.setRate(readLimit(*m_store, kUpload));
    m_limits->download.setRate(readLimit(*m_store, kDownload));
}

AppSettings::~AppSettings()
{
    std::lock_guard<std::mutex> g(m_writer->m);
    m_writer->owner = nullptr;
}

int AppSettings::theme() const
{
    const int v = m_store->value(QLatin1String(kTheme), 0).toInt();
    return v >= 0 && v <= 2 ? v : 0;
}

bool AppSettings::setTheme(int choice)
{
    if (choice < 0 || choice > 2) return false;
    const bool changed = choice != theme();
    m_store->setValue(QLatin1String(kTheme), choice);
    m_store->sync();
    jp::applyUiTheme(choice);   // every open window follows
    if (changed) Q_EMIT themeChanged(choice);
    return true;
}

bool AppSettings::conflictNotice() const { return m_store->value(QLatin1String(kNotice), true).toBool(); }

void AppSettings::setConflictNotice(bool on)
{
    if (on == conflictNotice()) return;
    m_store->setValue(QLatin1String(kNotice), on);
    m_store->sync();
    Q_EMIT conflictNoticeChanged(on);
}

quint64 AppSettings::uploadLimit() const { return readLimit(*m_store, kUpload); }
quint64 AppSettings::downloadLimit() const { return readLimit(*m_store, kDownload); }

QString AppSettings::limitBounds() { return QCoreApplication::translate("jd::AppSettings", "%1 KB/s").arg(kMinLimit / 1024); }

static bool setLimitOf(SettingsStore *store, RateLimiter &limiter, const char *key, quint64 bytes, QString *reason)
{
    if (bytes != 0 && bytes < AppSettings::kMinLimit) {
        if (reason) *reason = QCoreApplication::translate("jd::AppSettings", "The slowest limit is %1. To remove the limit, choose No limit.").arg(AppSettings::limitBounds());
        return false;
    }
    if (bytes > AppSettings::kMaxLimit) {
        if (reason) *reason = QCoreApplication::translate("jd::AppSettings", "The fastest limit is %1 KB/s.").arg(QLocale().toString(AppSettings::kMaxLimit / 1024));
        return false;
    }
    store->setValue(QLatin1String(key), bytes);
    store->sync();
    limiter.setRate(bytes);   // the running sync's own limiter: the next transfer keeps to it
    return true;
}

bool AppSettings::setUploadLimit(quint64 bytesPerSecond, QString *reason)
{
    const quint64 before = uploadLimit();
    if (!setLimitOf(m_store.get(), m_limits->upload, kUpload, bytesPerSecond, reason)) return false;
    if (before != bytesPerSecond) Q_EMIT limitChanged();
    return true;
}

bool AppSettings::setDownloadLimit(quint64 bytesPerSecond, QString *reason)
{
    const quint64 before = downloadLimit();
    if (!setLimitOf(m_store.get(), m_limits->download, kDownload, bytesPerSecond, reason)) return false;
    if (before != bytesPerSecond) Q_EMIT limitChanged();
    return true;
}

AppSettings::Proxy AppSettings::proxy() const
{
    Proxy p;
    const QString mode = m_store->value(QLatin1String(kProxyMode), QStringLiteral("system")).toString();
    p.mode = mode == QLatin1String("none") ? ProxyMode::None : mode == QLatin1String("manual") ? ProxyMode::Manual : ProxyMode::System;
    p.host = m_store->value(QLatin1String(kProxyHost), QString()).toString();
    p.port = m_store->value(QLatin1String(kProxyPort), 0).toInt();
    p.user = m_store->value(QLatin1String(kProxyUser), QString()).toString();
    return p;
}

QString AppSettings::validateProxy(const Proxy &proxy)
{
    if (proxy.mode != ProxyMode::Manual) return QString();
    if (proxy.host.trimmed().isEmpty()) return say("Enter the proxy's host name or address.");
    if (!validHost(proxy.host)) return say("That is not a valid host name or address. Use letters, numbers, dots, and hyphens, with no web address in front.");
    if (proxy.port < 1 || proxy.port > 65535) return say("Enter a port number from 1 to 65535.");
    return QString();
}

bool AppSettings::setProxy(const Proxy &proxy, QString *reason)
{
    const QString why = validateProxy(proxy);
    if (!why.isEmpty()) {
        if (reason) *reason = why;
        return false;
    }
    const Proxy before = this->proxy();
    m_store->setValue(QLatin1String(kProxyMode), proxy.mode == ProxyMode::None ? QStringLiteral("none") : proxy.mode == ProxyMode::Manual ? QStringLiteral("manual") : QStringLiteral("system"));
    if (proxy.mode == ProxyMode::Manual) {   // (the other two keep what was typed, for the next time Manual is chosen)
        m_store->setValue(QLatin1String(kProxyHost), proxy.host.trimmed());
        m_store->setValue(QLatin1String(kProxyPort), proxy.port);
        m_store->setValue(QLatin1String(kProxyUser), proxy.user);
    }
    m_store->sync();
    if (!(this->proxy() == before)) Q_EMIT proxyChanged();
    return true;
}

void AppSettings::setProxyPassword(const QString &password)
{
    std::lock_guard<std::mutex> g(m_writer->m);
    m_writer->pending = password;
    if (m_writer->running) return;
    m_writer->running = true;
    std::thread([w = m_writer] { w->run(); }).detach();
}

void AppSettings::finishPassword(bool ok, bool has, const QString &reason)
{
    if (ok) {
        m_store->setValue(QLatin1String(kProxyHasPassword), has);
        m_store->sync();
    }
    Q_EMIT proxyPasswordSaved(ok, reason);
}

bool AppSettings::proxyPasswordSet() const { return m_store->value(QLatin1String(kProxyHasPassword), false).toBool(); }

bool AppSettings::halfProcessor() const { return m_store->value(QLatin1String(kHalf), true).toBool(); }

void AppSettings::setHalfProcessor(bool on)
{
    if (on == halfProcessor()) return;
    m_store->setValue(QLatin1String(kHalf), on);
    m_store->sync();
    Q_EMIT processorChanged(on);
}

QStringList AppSettings::leaveOutNames() const
{
    QStringList out;
    if (!m_store->value(QLatin1String(kLeaveOutEdited), false).toBool()) {
        for (const std::string &d : LeaveOutList::defaults()) out << QString::fromStdString(d);
        return out;
    }
    for (const QString &n : m_store->value(QLatin1String(kLeaveOutNames), QStringList()).toStringList()) {   // (a damaged file may hold what is not allowed: that is dropped)
        if (out.size() >= int(kLeaveOutMaxPatterns)) break;
        if (LeaveOutList::check(n.toStdString()) == LeaveOutFault::None) out << n;
    }
    return out;
}

bool AppSettings::leaveOutIsDefault() const
{
    QStringList d;
    for (const std::string &x : LeaveOutList::defaults()) d << QString::fromStdString(x);
    return leaveOutNames() == d;
}

QString AppSettings::leaveOutReason(const QString &name, const QStringList &current)
{
    switch (LeaveOutList::check(name.toStdString())) {
    case LeaveOutFault::None: break;
    case LeaveOutFault::Empty: return tr("Type a name first.");
    case LeaveOutFault::TooLong: return tr("A name can be at most 100 bytes long.");
    case LeaveOutFault::HasSlash: return tr("A name has no slashes. It matches one file or folder name, not a path.");
    case LeaveOutFault::HasBackslash: return tr("A name has no backslashes. It matches one file or folder name, not a path.");
    case LeaveOutFault::HasControl: return tr("A name cannot contain control characters, such as a tab or a line break.");
    case LeaveOutFault::NotText: return tr("A name must be plain text.");
    case LeaveOutFault::OnlyWildcards: return tr("A name needs at least one character besides * and ?. Otherwise it would leave out everything.");
    }
    std::vector<std::string> have;
    for (const QString &c : current) have.push_back(c.toStdString());
    if (LeaveOutList::contains(have, name.toStdString())) return tr("That name is already on the list.");
    if (current.size() >= int(kLeaveOutMaxPatterns)) return tr("The list can hold at most 200 names.");
    return QString();
}

bool AppSettings::addLeaveOut(const QString &name, QString *reason)
{
    QStringList now = leaveOutNames();
    const QString why = leaveOutReason(name, now);
    if (reason) *reason = why;
    if (!why.isEmpty()) return false;
    now << name;
    m_store->setValue(QLatin1String(kLeaveOutEdited), true);
    m_store->setValue(QLatin1String(kLeaveOutNames), now);
    m_store->sync();
    Q_EMIT leaveOutChanged();
    return true;
}

bool AppSettings::removeLeaveOut(const QString &name)
{
    QStringList now = leaveOutNames();
    if (!now.removeOne(name)) return false;
    m_store->setValue(QLatin1String(kLeaveOutEdited), true);
    m_store->setValue(QLatin1String(kLeaveOutNames), now);
    m_store->sync();
    Q_EMIT leaveOutChanged();
    return true;
}

void AppSettings::restoreLeaveOutDefaults()
{
    if (leaveOutIsDefault() && !m_store->value(QLatin1String(kLeaveOutEdited), false).toBool()) return;
    m_store->setValue(QLatin1String(kLeaveOutEdited), false);
    m_store->setValue(QLatin1String(kLeaveOutNames), QStringList());
    m_store->sync();
    Q_EMIT leaveOutChanged();
}

AppSettings::TuningPlan AppSettings::tuningPlan() const
{
    TuningPlan p;
    p.proxy = proxy();
    p.hasPassword = proxyPasswordSet();
    p.transfers = halfProcessor() ? 0 : kMaxTransfers;
    p.limits = m_limits;
    for (const QString &n : leaveOutNames()) p.leaveOut.push_back(n.toStdString());
    return p;
}

StoreTuning AppSettings::resolveTuning(const TuningPlan &plan, const QString &endpoint, SecretStore *secrets, const SystemProxyLookup &lookup)
{
    StoreTuning t;
    t.limits = plan.limits;
    t.transfers = plan.transfers;
    t.leaveOut = plan.leaveOut;
    if (plan.proxy.mode == ProxyMode::Manual) {
        if (!validateProxy(plan.proxy).isEmpty()) return t;
        t.proxyUrl = proxyUrlFor(plan.proxy.host, plan.proxy.port);
        if (!plan.proxy.user.isEmpty()) {
            t.proxyUser = plan.proxy.user.toStdString();
            if (plan.hasPassword && secrets) {
                const SecretRead r = secrets->read(QLatin1String(kProxyPasswordName));
                if (r.error == SecretError::None && r.found) t.proxyPassword = r.value.toStdString();
            }
        }
    } else if (plan.proxy.mode == ProxyMode::System && !endpoint.startsWith(QLatin1String("file://"))) {
        // (the engine never reads the proxy variables itself: what the system says is asked here, for the drive's own address)
        const QNetworkProxyQuery query{QUrl(endpoint)};
        const QList<QNetworkProxy> answer = lookup ? lookup(query) : QNetworkProxyFactory::systemProxyForQuery(query);
        for (const QNetworkProxy &p : answer) {
            if (p.type() == QNetworkProxy::NoProxy) break;
            if ((p.type() == QNetworkProxy::HttpProxy || p.type() == QNetworkProxy::HttpCachingProxy) && !p.hostName().isEmpty() && p.port() > 0) {
                t.proxyUrl = proxyUrlFor(p.hostName(), p.port());
                t.proxyUser = p.user().toStdString();
                if (!t.proxyUser.empty()) t.proxyPassword = p.password().toStdString();
                break;
            }
        }
    }
    return t;
}

} // namespace jd
