#pragma once
// Where JeffDrive keeps the keys and the drive's key: the computer's own password store, and nothing else. There is
// no fallback to a file; a computer with no store gets NoStoreAvailable and the caller says so.

#include <QHash>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <memory>
#include <vector>

namespace jd {

// NoStoreAvailable: there is no password store to ask (a Linux session with no Secret Service, a locked-down
// system). Denied: there is one and it refused (the person said no, or it is locked and stayed locked).
enum class SecretError { None, NoStoreAvailable, Denied, Other };

// What a look at the store, with no prompt and nothing created, found. Available: it can be used now. Locked: it is there
// and a use may ask the person to unlock it (or to make its first password). None: there is none to ask. Unknown: it
// could not be told.
enum class StoreProbe { Available, Locked, None, Unknown };

struct SecretRead {
    SecretError error = SecretError::None;
    bool found = false;   // with no error: whether the name is there
    QString value;
};

// Names look like "drive/secretKey". Every call may take a moment (the store may ask the person to unlock it),
// so callers keep them off the window's thread. Safe to call from several threads.
class SecretStore {
public:
    virtual ~SecretStore() = default;
    virtual SecretRead read(const QString &name) = 0;
    virtual SecretError write(const QString &name, const QString &value) = 0;   // replaces
    virtual SecretError remove(const QString &name) = 0;                        // a name that is not there is not an error
    // Several names in ONE conversation with the store: one session, one unlock, at most one prompt for the whole batch. The
    // answer has one entry for each name, in order; a store that fails or is refused fails them all the same way, at once.
    // (The default asks one name at a time and stops at the first store-level failure; the system stores do better.)
    virtual std::vector<SecretRead> readMany(const QStringList &names);
    // Looks at the store without creating anything and without asking the person anything.
    virtual StoreProbe probe();
};

// For tests (and for a program that is run with no store on purpose): everything in memory, gone with the object.
class MemorySecretStore : public SecretStore {
public:
    SecretRead read(const QString &name) override;
    SecretError write(const QString &name, const QString &value) override;
    SecretError remove(const QString &name) override;
    StoreProbe probe() override;
    // Every call answers `error` from now on, and changes nothing, until it is set to None again.
    void failWith(SecretError error);
    QStringList names() const;
    QString value(const QString &name) const;

private:
    mutable QMutex m_lock;
    QHash<QString, QString> m_values;
    SecretError m_failure = SecretError::None;
};

// The system's own: the Credential Manager on Windows, the Keychain on macOS, the Secret Service on Linux (GNOME
// Keyring, KDE Wallet, KeePassXC). `busAddress` (Linux only) names the message bus to ask instead of the session's
// own; tests give theirs.
std::unique_ptr<SecretStore> makeSystemSecretStore(const QString &busAddress = QString());

} // namespace jd
