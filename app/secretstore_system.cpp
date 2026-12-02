// The system password stores. Written against each system's own plain interface, with no library in between:
//   Linux    the Secret Service on the session bus (GNOME Keyring, KDE Wallet, KeePassXC), over Qt's D-Bus.
//   Windows  the Credential Manager (CredWrite, CredRead, CredDelete).
//   macOS    the Keychain (SecItemAdd, SecItemCopyMatching, SecItemDelete).
// Only the Linux one is run by the tests here; the Windows and macOS ones are compiled and tried only on those systems.
// Nothing here ever writes a secret anywhere else: with no store, every call says NoStoreAvailable.
#include "secretstore.h"

#include <QByteArray>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincred.h>
#elif defined(Q_OS_MACOS)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#elif defined(JD_HAVE_DBUS)
#include "secretstore_dbus.h"

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusVariant>
#include <QEventLoop>
#include <QMap>
#include <QTimer>
#include <atomic>
#include <mutex>
#endif

namespace jd {

namespace {
const char kService[] = "JeffDrive";
}

#if defined(Q_OS_WIN)

namespace {

class CredentialStore : public SecretStore {
public:
    SecretRead read(const QString &name) override
    {
        SecretRead r;
        PCREDENTIALW cred = nullptr;
        if (!CredReadW(reinterpret_cast<LPCWSTR>(target(name).utf16()), CRED_TYPE_GENERIC, 0, &cred)) {
            const DWORD e = GetLastError();
            if (e == ERROR_NOT_FOUND) return r;
            r.error = error(e);
            return r;
        }
        r.found = true;
        r.value = QString::fromUtf8(reinterpret_cast<const char *>(cred->CredentialBlob), int(cred->CredentialBlobSize));
        SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
        CredFree(cred);
        return r;
    }
    SecretError write(const QString &name, const QString &value) override
    {
        // The Credential Manager keeps at most 2,560 bytes in one entry (more than a key or a passphrase needs).
        QByteArray bytes = value.toUtf8();
        if (bytes.size() > 2560) return SecretError::Other;
        const QString t = target(name);
        CREDENTIALW c = {};
        c.Type = CRED_TYPE_GENERIC;
        c.TargetName = const_cast<LPWSTR>(reinterpret_cast<LPCWSTR>(t.utf16()));
        c.CredentialBlobSize = DWORD(bytes.size());
        c.CredentialBlob = reinterpret_cast<LPBYTE>(bytes.data());
        c.Persist = CRED_PERSIST_LOCAL_MACHINE;
        const BOOL ok = CredWriteW(&c, 0);
        const DWORD e = ok ? 0 : GetLastError();
        SecureZeroMemory(bytes.data(), size_t(bytes.size()));
        return ok ? SecretError::None : error(e);
    }
    SecretError remove(const QString &name) override
    {
        if (CredDeleteW(reinterpret_cast<LPCWSTR>(target(name).utf16()), CRED_TYPE_GENERIC, 0)) return SecretError::None;
        const DWORD e = GetLastError();
        return e == ERROR_NOT_FOUND ? SecretError::None : error(e);
    }

private:
    static QString target(const QString &name) { return QStringLiteral("%1/%2").arg(QLatin1String(kService), name); }
    static SecretError error(DWORD e)
    {
        if (e == ERROR_NO_SUCH_LOGON_SESSION || e == ERROR_SERVICE_DOES_NOT_EXIST) return SecretError::NoStoreAvailable;
        if (e == ERROR_ACCESS_DENIED) return SecretError::Denied;
        return SecretError::Other;
    }
};

} // namespace

std::unique_ptr<SecretStore> makeSystemSecretStore(const QString &)
{
    return std::make_unique<CredentialStore>();
}

#elif defined(Q_OS_MACOS)

namespace {

class CFRef {
public:
    explicit CFRef(CFTypeRef r = nullptr) : m_ref(r) {}
    ~CFRef() { if (m_ref) CFRelease(m_ref); }
    CFRef(const CFRef &) = delete;
    CFRef &operator=(const CFRef &) = delete;
    CFTypeRef get() const { return m_ref; }
private:
    CFTypeRef m_ref;
};

// Clears bytes in a way the compiler may not drop.
void clearBytes(UInt8 *p, size_t n)
{
    volatile UInt8 *v = p;
    while (n--) *v++ = 0;
}

class KeychainStore : public SecretStore {
public:
    SecretRead read(const QString &name) override
    {
        SecretRead r;
        CFRef query(makeQuery(name, true));
        CFTypeRef found = nullptr;
        const OSStatus st = SecItemCopyMatching(static_cast<CFDictionaryRef>(query.get()), &found);
        CFRef holder(found);
        if (st == errSecItemNotFound) return r;
        if (st != errSecSuccess) {
            r.error = error(st);
            return r;
        }
        CFDataRef data = static_cast<CFDataRef>(found);
        r.found = true;
        r.value = QString::fromUtf8(reinterpret_cast<const char *>(CFDataGetBytePtr(data)), int(CFDataGetLength(data)));
        // (the copy the Keychain made for this call is ours: its bytes are cleared before it is let go)
        if (const CFIndex n = CFDataGetLength(data); n > 0) clearBytes(const_cast<UInt8 *>(CFDataGetBytePtr(data)), size_t(n));
        return r;
    }
    SecretError write(const QString &name, const QString &value) override
    {
        // Replaces in place: the old secret is never removed first, so a failed write leaves it as it was.
        QByteArray bytes = value.toUtf8();
        CFMutableDataRef raw = CFDataCreateMutable(kCFAllocatorDefault, CFIndex(bytes.size()));
        CFDataAppendBytes(raw, reinterpret_cast<const UInt8 *>(bytes.constData()), CFIndex(bytes.size()));
        CFRef data(raw);
        CFRef query(makeQuery(name, false));
        CFMutableDictionaryRef change = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(change, kSecValueData, data.get());
        OSStatus st = SecItemUpdate(static_cast<CFDictionaryRef>(query.get()), change);
        CFRelease(change);
        if (st == errSecItemNotFound) {
            CFMutableDictionaryRef add = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, static_cast<CFDictionaryRef>(query.get()));
            CFDictionarySetValue(add, kSecValueData, data.get());
            st = SecItemAdd(add, nullptr);
            CFRelease(add);
        }
        if (CFDataGetLength(raw) > 0) clearBytes(CFDataGetMutableBytePtr(raw), size_t(CFDataGetLength(raw)));   // (the copy made here)
        bytes.fill('\0');
        return st == errSecSuccess ? SecretError::None : error(st);
    }
    // Looks without asking the person anything: a locked Keychain answers "interaction not allowed" instead of showing a prompt.
    StoreProbe probe() override
    {
        CFMutableDictionaryRef q = static_cast<CFMutableDictionaryRef>(const_cast<void *>(makeQuery(QStringLiteral("drive/probe"), true)));
        CFRef query(q);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CFDictionarySetValue(q, kSecUseAuthenticationUI, kSecUseAuthenticationUIFail);
#pragma clang diagnostic pop
        CFTypeRef found = nullptr;
        const OSStatus st = SecItemCopyMatching(q, &found);
        if (found) CFRelease(found);
        if (st == errSecSuccess || st == errSecItemNotFound) return StoreProbe::Available;
        if (st == errSecInteractionNotAllowed || st == errSecAuthFailed || st == errSecUserCanceled) return StoreProbe::Locked;
        if (st == errSecNotAvailable || st == errSecNoSuchKeychain) return StoreProbe::None;
        return StoreProbe::Unknown;
    }
    SecretError remove(const QString &name) override
    {
        CFRef query(makeQuery(name, false));
        const OSStatus st = SecItemDelete(static_cast<CFDictionaryRef>(query.get()));
        return (st == errSecSuccess || st == errSecItemNotFound) ? SecretError::None : error(st);
    }

private:
    static CFStringRef text(const QString &s)
    {
        const QByteArray u = s.toUtf8();
        return CFStringCreateWithBytes(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(u.constData()), CFIndex(u.size()), kCFStringEncodingUTF8, false);
    }
    static CFTypeRef makeQuery(const QString &name, bool wantData)
    {
        CFMutableDictionaryRef q = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRef service(text(QLatin1String(kService)));
        CFRef account(text(name));
        CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
        CFDictionarySetValue(q, kSecAttrService, service.get());
        CFDictionarySetValue(q, kSecAttrAccount, account.get());
        if (wantData) {
            CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
            CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
        }
        return q;
    }
    static SecretError error(OSStatus st)
    {
        switch (st) {
        case errSecNotAvailable:
        case errSecNoSuchKeychain: return SecretError::NoStoreAvailable;
        case errSecInteractionNotAllowed:   // locked, and no prompt may be shown (or the person could not be asked): the store is there
        case errSecUserCanceled:
        case errSecAuthFailed:
        case errSecMissingEntitlement: return SecretError::Denied;
        default: return SecretError::Other;
        }
    }
};

} // namespace

std::unique_ptr<SecretStore> makeSystemSecretStore(const QString &)
{
    return std::make_unique<KeychainStore>();
}

#elif defined(JD_HAVE_DBUS)

struct DbusSecret {
    QDBusObjectPath session;
    QByteArray parameters;
    QByteArray value;
    QString contentType;
};

} // namespace jd
Q_DECLARE_METATYPE(jd::DbusSecret)
namespace jd {

QDBusArgument &operator<<(QDBusArgument &a, const DbusSecret &s)
{
    a.beginStructure();
    a << s.session << s.parameters << s.value << s.contentType;
    a.endStructure();
    return a;
}
const QDBusArgument &operator>>(const QDBusArgument &a, DbusSecret &s)
{
    a.beginStructure();
    a >> s.session >> s.parameters >> s.value >> s.contentType;
    a.endStructure();
    return a;
}

QString collectionAfterCreate(const QString &created, const QDBusVariant &promptResult)
{
    auto usable = [](const QString &p) { return !p.isEmpty() && p != QLatin1String("/"); };
    if (usable(created)) return created;
    const QVariant v = promptResult.variant();
    const QString made = v.value<QDBusObjectPath>().path();   // (the prompt's answer is an object path)
    return usable(made) ? made : QString();
}

namespace {

using Attributes = QMap<QString, QString>;

const char kBus[] = "org.freedesktop.secrets";
const char kServicePath[] = "/org/freedesktop/secrets";
const char kServiceIface[] = "org.freedesktop.Secret.Service";
const char kCollectionIface[] = "org.freedesktop.Secret.Collection";
const char kItemIface[] = "org.freedesktop.Secret.Item";
const char kPromptIface[] = "org.freedesktop.Secret.Prompt";
const int kCallMs = 20000;
const int kPromptMs = 180000;   // the person may have to type the keyring's password

void registerTypes()
{
    static std::once_flag once;
    std::call_once(once, [] {
        qDBusRegisterMetaType<DbusSecret>();
        qDBusRegisterMetaType<Attributes>();
    });
}

class PromptWaiter : public QObject {
    Q_OBJECT
public:
    bool dismissed = true;
    QDBusVariant result;   // what the prompt made (a collection's path, for the prompt of CreateCollection)
    QEventLoop loop;
public Q_SLOTS:
    void completed(bool wasDismissed, const QDBusVariant &made)
    {
        dismissed = wasDismissed;
        result = made;
        loop.quit();
    }
};

// One conversation with the service: its own connection to the bus, an open session, the default collection.
class Conversation {
public:
    explicit Conversation(const QString &busAddress)
    {
        registerTypes();
        static std::atomic<int> counter{0};
        m_name = QStringLiteral("jd-secret-%1").arg(++counter);
        m_bus = busAddress.isEmpty() ? QDBusConnection::connectToBus(QDBusConnection::SessionBus, m_name)
                                     : QDBusConnection::connectToBus(busAddress, m_name);
    }
    ~Conversation()
    {
        if (m_bus.isConnected() && !m_session.isEmpty()) {
            QDBusMessage close = QDBusMessage::createMethodCall(QLatin1String(kBus), m_session, QStringLiteral("org.freedesktop.Secret.Session"), QStringLiteral("Close"));
            m_bus.call(close, QDBus::Block, 2000);
        }
        m_bus = QDBusConnection(QString());
        QDBusConnection::disconnectFromBus(m_name);
    }

    // None when the session and the collection are ready.
    SecretError begin()
    {
        if (!m_bus.isConnected()) return SecretError::NoStoreAvailable;
        // The "plain" algorithm: the secrets cross the per-user session bus unencrypted. Only processes of the same user can listen
        // there, which is the reach the password store itself already has. Negotiating an encrypted session is a planned follow-up.
        QDBusMessage reply = call(QLatin1String(kServicePath), kServiceIface, "OpenSession", {QStringLiteral("plain"), QVariant::fromValue(QDBusVariant(QString()))});
        if (SecretError e = failure(reply); e != SecretError::None) return e;
        if (reply.arguments().size() < 2) return SecretError::Other;
        m_session = reply.arguments().at(1).value<QDBusObjectPath>().path();
        reply = call(QLatin1String(kServicePath), kServiceIface, "ReadAlias", {QStringLiteral("default")});
        if (SecretError e = failure(reply); e != SecretError::None) return e;
        m_collection = reply.arguments().value(0).value<QDBusObjectPath>().path();
        if (m_collection.isEmpty() || m_collection == QLatin1String("/")) {
            QVariantMap props;
            props.insert(QStringLiteral("org.freedesktop.Secret.Collection.Label"), QStringLiteral("JeffDrive"));
            reply = call(QLatin1String(kServicePath), kServiceIface, "CreateCollection", {props, QStringLiteral("default")});
            if (SecretError e = failure(reply); e != SecretError::None) return e;
            const QString created = reply.arguments().value(0).value<QDBusObjectPath>().path();
            QDBusVariant made;
            if (SecretError e = prompt(reply.arguments().value(1).value<QDBusObjectPath>().path(), &made); e != SecretError::None) return e;
            m_collection = collectionAfterCreate(created, made);   // with a prompt, the path comes in the prompt's answer
            if (m_collection.isEmpty()) return SecretError::NoStoreAvailable;
        }
        return unlock(m_collection);
    }

    SecretError write(const QString &name, const QString &value)
    {
        QVariantMap props;
        props.insert(QStringLiteral("org.freedesktop.Secret.Item.Label"), QStringLiteral("JeffDrive: %1").arg(name));
        props.insert(QStringLiteral("org.freedesktop.Secret.Item.Attributes"), QVariant::fromValue(attributes(name)));
        DbusSecret secret{QDBusObjectPath(m_session), QByteArray(), value.toUtf8(), QStringLiteral("text/plain; charset=utf8")};
        QDBusMessage reply = call(m_collection, kCollectionIface, "CreateItem", {props, QVariant::fromValue(secret), true});
        if (SecretError e = failure(reply); e != SecretError::None) return e;
        return prompt(reply.arguments().value(1).value<QDBusObjectPath>().path());
    }

    SecretRead read(const QString &name)
    {
        SecretRead r;
        QStringList items;
        if (SecretError e = find(name, items); e != SecretError::None) {
            r.error = e;
            return r;
        }
        if (items.isEmpty()) return r;
        QDBusMessage reply = call(items.first(), kItemIface, "GetSecret", {QVariant::fromValue(QDBusObjectPath(m_session))});
        if (SecretError e = failure(reply); e != SecretError::None) {
            r.error = e;
            return r;
        }
        DbusSecret s = qdbus_cast<DbusSecret>(reply.arguments().value(0));
        r.found = true;
        r.value = QString::fromUtf8(s.value);
        s.value.fill('\0');
        return r;
    }

    // Several names, one session: the first answer that says the store as a whole refused or is gone is the answer for all.
    std::vector<SecretRead> readMany(const QStringList &names)
    {
        std::vector<SecretRead> out;
        for (const QString &n : names) {
            SecretRead r = read(n);
            if (r.error == SecretError::NoStoreAvailable || r.error == SecretError::Denied) {
                out.assign(size_t(names.size()), SecretRead());
                for (SecretRead &x : out) x.error = r.error;
                return out;
            }
            out.push_back(std::move(r));
        }
        return out;
    }

    // Asks nothing of the person and makes nothing: is there a default collection, and is it locked?
    StoreProbe probe()
    {
        if (!m_bus.isConnected()) return StoreProbe::None;
        QDBusMessage reply = call(QLatin1String(kServicePath), kServiceIface, "ReadAlias", {QStringLiteral("default")});
        if (const SecretError e = failure(reply); e != SecretError::None)
            return e == SecretError::NoStoreAvailable ? StoreProbe::None : e == SecretError::Denied ? StoreProbe::Locked : StoreProbe::Unknown;
        const QString path = reply.arguments().value(0).value<QDBusObjectPath>().path();
        if (path.isEmpty() || path == QLatin1String("/")) return StoreProbe::Locked;   // none yet: the first use asks for a password to make one
        QDBusMessage props = QDBusMessage::createMethodCall(QLatin1String(kBus), path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
        props.setArguments({QLatin1String(kCollectionIface), QStringLiteral("Locked")});
        const QDBusMessage locked = m_bus.call(props, QDBus::Block, kCallMs);
        if (locked.type() == QDBusMessage::ErrorMessage) return StoreProbe::Unknown;
        return locked.arguments().value(0).value<QDBusVariant>().variant().toBool() ? StoreProbe::Locked : StoreProbe::Available;
    }

    SecretError remove(const QString &name)
    {
        QStringList items;
        if (SecretError e = find(name, items); e != SecretError::None) return e;
        for (const QString &item : items) {
            QDBusMessage reply = call(item, kItemIface, "Delete", {});
            if (SecretError e = failure(reply); e != SecretError::None) return e;
            if (SecretError e = prompt(reply.arguments().value(0).value<QDBusObjectPath>().path()); e != SecretError::None) return e;
        }
        return SecretError::None;
    }

private:
    static Attributes attributes(const QString &name)
    {
        Attributes a;
        a.insert(QStringLiteral("application"), QLatin1String(kService));
        a.insert(QStringLiteral("name"), name);
        return a;
    }

    QDBusMessage call(const QString &path, const char *iface, const char *method, const QVariantList &args, int timeoutMs = kCallMs)
    {
        QDBusMessage m = QDBusMessage::createMethodCall(QLatin1String(kBus), path, QLatin1String(iface), QLatin1String(method));
        m.setArguments(args);
        return m_bus.call(m, QDBus::Block, timeoutMs);
    }

    static SecretError failure(const QDBusMessage &reply)
    {
        if (reply.type() != QDBusMessage::ErrorMessage) return SecretError::None;
        const QString n = reply.errorName();
        if (n == QLatin1String("org.freedesktop.Secret.Error.IsLocked") || n == QLatin1String("org.freedesktop.DBus.Error.AccessDenied"))
            return SecretError::Denied;
        if (n.startsWith(QLatin1String("org.freedesktop.DBus.Error.ServiceUnknown")) || n.startsWith(QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner")) ||
            n.startsWith(QLatin1String("org.freedesktop.DBus.Error.NoReply")) || n.startsWith(QLatin1String("org.freedesktop.DBus.Error.Spawn")) ||
            n.startsWith(QLatin1String("org.freedesktop.DBus.Error.Disconnected")) || n.startsWith(QLatin1String("org.freedesktop.DBus.Error.TimedOut")) ||
            n.startsWith(QLatin1String("org.freedesktop.DBus.Error.NotSupported")) || n.startsWith(QLatin1String("org.freedesktop.DBus.Error.UnknownObject")))
            return SecretError::NoStoreAvailable;
        return SecretError::Other;
    }

    // "/" is "no prompt needed".
    SecretError prompt(const QString &path, QDBusVariant *result = nullptr)
    {
        if (path.isEmpty() || path == QLatin1String("/")) return SecretError::None;
        PromptWaiter waiter;
        if (!m_bus.connect(QLatin1String(kBus), path, QLatin1String(kPromptIface), QStringLiteral("Completed"), &waiter, SLOT(completed(bool, QDBusVariant))))
            return SecretError::Other;
        QDBusMessage reply = call(path, kPromptIface, "Prompt", {QString()});
        if (SecretError e = failure(reply); e != SecretError::None) return e == SecretError::NoStoreAvailable ? e : SecretError::Denied;
        QTimer::singleShot(kPromptMs, &waiter.loop, &QEventLoop::quit);
        waiter.loop.exec();
        if (result) *result = waiter.result;
        return waiter.dismissed ? SecretError::Denied : SecretError::None;
    }

    SecretError unlock(const QString &path)
    {
        QDBusMessage reply = call(QLatin1String(kServicePath), kServiceIface, "Unlock", {QVariant::fromValue(QList<QDBusObjectPath>{QDBusObjectPath(path)})});
        if (SecretError e = failure(reply); e != SecretError::None) return e;
        const QDBusObjectPath p = reply.arguments().value(1).value<QDBusObjectPath>();
        if (SecretError e = prompt(p.path()); e != SecretError::None) return e;
        // locked still?
        QDBusMessage props = QDBusMessage::createMethodCall(QLatin1String(kBus), path, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
        props.setArguments({QLatin1String(kCollectionIface), QStringLiteral("Locked")});
        QDBusMessage locked = m_bus.call(props, QDBus::Block, kCallMs);
        if (locked.type() == QDBusMessage::ErrorMessage) return SecretError::None;   // (cannot tell: the next call will say)
        return locked.arguments().value(0).value<QDBusVariant>().variant().toBool() ? SecretError::Denied : SecretError::None;
    }

    SecretError find(const QString &name, QStringList &items)
    {
        QDBusMessage reply = call(QLatin1String(kServicePath), kServiceIface, "SearchItems", {QVariant::fromValue(attributes(name))});
        if (SecretError e = failure(reply); e != SecretError::None) return e;
        QList<QDBusObjectPath> unlocked = qdbus_cast<QList<QDBusObjectPath>>(reply.arguments().value(0));
        const QList<QDBusObjectPath> locked = qdbus_cast<QList<QDBusObjectPath>>(reply.arguments().value(1));
        for (const auto &p : unlocked) items << p.path();
        for (const auto &p : locked) {
            if (SecretError e = unlock(p.path()); e != SecretError::None) return e;
            items << p.path();
        }
        return SecretError::None;
    }

    QString m_name;
    QDBusConnection m_bus{QString()};
    QString m_session, m_collection;
};

class SecretServiceStore : public SecretStore {
public:
    explicit SecretServiceStore(QString busAddress) : m_bus(std::move(busAddress)) {}
    SecretRead read(const QString &name) override
    {
        Conversation c(m_bus);
        if (SecretError e = c.begin(); e != SecretError::None) {
            SecretRead r;
            r.error = e;
            return r;
        }
        return c.read(name);
    }
    std::vector<SecretRead> readMany(const QStringList &names) override
    {
        Conversation c(m_bus);
        if (SecretError e = c.begin(); e != SecretError::None) {
            std::vector<SecretRead> out(size_t(names.size()));
            for (SecretRead &r : out) r.error = e;
            return out;
        }
        return c.readMany(names);
    }
    StoreProbe probe() override
    {
        Conversation c(m_bus);
        return c.probe();
    }
    SecretError write(const QString &name, const QString &value) override
    {
        Conversation c(m_bus);
        if (SecretError e = c.begin(); e != SecretError::None) return e;
        return c.write(name, value);
    }
    SecretError remove(const QString &name) override
    {
        Conversation c(m_bus);
        if (SecretError e = c.begin(); e != SecretError::None) return e;
        return c.remove(name);
    }

private:
    QString m_bus;
};

} // namespace

std::unique_ptr<SecretStore> makeSystemSecretStore(const QString &busAddress)
{
    return std::make_unique<SecretServiceStore>(busAddress);
}

#else

namespace {
class NoStore : public SecretStore {
public:
    SecretRead read(const QString &) override { SecretRead r; r.error = SecretError::NoStoreAvailable; return r; }
    SecretError write(const QString &, const QString &) override { return SecretError::NoStoreAvailable; }
    SecretError remove(const QString &) override { return SecretError::NoStoreAvailable; }
};
} // namespace

std::unique_ptr<SecretStore> makeSystemSecretStore(const QString &)
{
    return std::make_unique<NoStore>();
}

#endif

} // namespace jd

#if defined(JD_HAVE_DBUS) && !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
#include "secretstore_system.moc"
#endif
