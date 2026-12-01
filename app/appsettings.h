#pragma once
// The program's own settings: the one place that knows their keys, defaults, bounds, and rules. The Settings page and the shell talk to
// this object, never to QSettings. Every change is saved at once, announced by a signal, and (where it can be) applied to the running
// program at once; there is no Save.
//
// Every key, in one table (the file is the program's own settings file; "secret store" is the computer's password store):
//
//   key                        kind    default   what it is
//   ui/theme                   int     0         0 use the system setting, 1 light, 2 dark (what jp::applyUiTheme takes)
//   notices/conflictKept       bool    true      show a notice when a file is kept twice
//   sync/uploadBytesPerSecond  uint    0         upload limit in bytes a second; 0 is no limit; else 16 KB/s to 1 GB/s
//   sync/downloadBytesPerSecond uint   0         the same for downloads
//   sync/halfProcessor         bool    true      use no more than half the processor while syncing (false: the engine's most workers)
//   net/proxyMode              string  "system"  "system", "none", or "manual"
//   net/proxyHost              string  ""        manual proxy: a host name or an address
//   net/proxyPort              int     0         manual proxy: 1 to 65535
//   net/proxyUser              string  ""        manual proxy: the user name, if it asks for one (not a secret)
//   net/proxyHasPassword       bool    false     a password for the proxy is in the secret store (the password itself never is here)
//   leaveOut/edited            bool    false     the list below has been edited (false: the list is the defaults of engine/leaveout.h)
//   leaveOut/names             strings (none)    the names this computer does not sync (one name or pattern each); only read when edited
//   secret store: "proxy/password"               the manual proxy's password, written there and nowhere else
//
// "Start JeffDrive when I sign in" is not a key: the autostart entry's presence on disk is the truth (see autostart.h).

#include "secretstore.h"
#include "storetuning.h"

#include <QHostAddress>
#include <QNetworkProxy>
#include <QObject>
#include <QSettings>
#include <QString>
#include <functional>
#include <memory>
#include <vector>

namespace jd {

// Where the keys are kept: a QSettings, or another program-wide store of the same shape (main() hands in the suite's own).
class SettingsStore {
public:
    virtual ~SettingsStore() = default;
    virtual QVariant value(const QString &key, const QVariant &fallback) const = 0;
    virtual void setValue(const QString &key, const QVariant &value) = 0;
    virtual void sync() = 0;   // writes what is pending
};

class AppSettings : public QObject {
    Q_OBJECT
public:
    enum class ProxyMode { System, None, Manual };
    struct Proxy {
        ProxyMode mode = ProxyMode::System;
        QString host;
        int port = 0;
        QString user;
        bool operator==(const Proxy &o) const { return mode == o.mode && host == o.host && port == o.port && user == o.user; }
    };
    static constexpr quint64 kMinLimit = 16 * 1024;           // bytes a second
    static constexpr quint64 kMaxLimit = quint64(1) << 30;
    static constexpr char kProxyPasswordName[] = "proxy/password";
    // Ask the system which proxy serves a request (tests give their own; the default asks QNetworkProxyFactory::systemProxyForQuery).
    using SystemProxyLookup = std::function<QList<QNetworkProxy>(const QNetworkProxyQuery &)>;

    // `store` is the settings file (not owned; it must outlive this). `secrets` holds the proxy password (null: no store).
    AppSettings(QSettings *store, std::shared_ptr<SecretStore> secrets, QObject *parent = nullptr);
    AppSettings(std::unique_ptr<SettingsStore> store, std::shared_ptr<SecretStore> secrets, QObject *parent = nullptr);
    ~AppSettings() override;

    // Theme: 0 use the system setting, 1 light, 2 dark. A choice is applied to every open window at once. Anything else is refused.
    int theme() const;
    bool setTheme(int choice);

    // The notice when a file is kept twice.
    bool conflictNotice() const;
    void setConflictNotice(bool on);

    // Speed limits, bytes a second (0: no limit). A limit below kMinLimit or above kMaxLimit is refused, with the reason in `reason`,
    // and nothing changes. The limits object is the live one the running sync reads: a change reaches it at once.
    quint64 uploadLimit() const;
    quint64 downloadLimit() const;
    bool setUploadLimit(quint64 bytesPerSecond, QString *reason = nullptr);
    bool setDownloadLimit(quint64 bytesPerSecond, QString *reason = nullptr);
    std::shared_ptr<TransferLimits> limits() const { return m_limits; }
    // The slowest and fastest limit said in words ("16 KB/s").
    static QString limitBounds();

    // The proxy. Manual is checked (validateProxy) and refused, with the reason, when it cannot work; the other two save the mode only
    // and keep what was typed for a manual proxy.
    Proxy proxy() const;
    bool setProxy(const Proxy &proxy, QString *reason = nullptr);
    // The reason a manual proxy cannot work, or an empty string.
    static QString validateProxy(const Proxy &proxy);
    // The password goes to the secret store on a thread of its own (an empty one removes it) and nowhere else; proxyPasswordSaved says
    // how it went. proxyPasswordSet() is whether the store holds one (as of the last write).
    void setProxyPassword(const QString &password);
    bool proxyPasswordSet() const;

    // The processor rule: true (the default) keeps the engine's own rule of half the processor; false allows its most workers.
    bool halfProcessor() const;
    void setHalfProcessor(bool on);

    // The Leave Out list: names (and patterns with * and ?) this computer does not sync, one name each. It belongs to this computer
    // (it is never stored in the drive) and leaving a name out deletes nothing. Until it is edited it is the engine's defaults.
    // addLeaveOut() refuses a name with the reason in `reason` (already there, too many, or a rule of engine/leaveout.h) and changes
    // nothing. A change reaches the running sync through leaveOutChanged(), and a drive that starts later through tuningPlan().
    QStringList leaveOutNames() const;
    bool addLeaveOut(const QString &name, QString *reason = nullptr);
    bool removeLeaveOut(const QString &name);
    void restoreLeaveOutDefaults();
    bool leaveOutIsDefault() const;
    // The words for a name that cannot be added, or an empty string. `current` is the list it would join.
    static QString leaveOutReason(const QString &name, const QStringList &current);

    // What a drive that starts now is told. plan() is read on the program's thread; resolveTuning() may run on any thread (it asks the
    // password store, and the system for its proxy), and gives the engine the proxy, the workers, and the live limits.
    struct TuningPlan {
        Proxy proxy;
        bool hasPassword = false;
        int transfers = 0;
        std::shared_ptr<TransferLimits> limits;
        std::vector<std::string> leaveOut;
    };
    TuningPlan tuningPlan() const;
    static StoreTuning resolveTuning(const TuningPlan &plan, const QString &endpoint, SecretStore *secrets, const SystemProxyLookup &lookup = nullptr);

Q_SIGNALS:
    void themeChanged(int choice);
    void conflictNoticeChanged(bool on);
    void limitChanged();
    void proxyChanged();
    void processorChanged(bool half);
    void proxyPasswordSaved(bool ok, const QString &reason);
    void leaveOutChanged();

private:
    struct PasswordWriter;
    void finishPassword(bool ok, bool has, const QString &reason);
    std::unique_ptr<SettingsStore> m_store;
    std::shared_ptr<SecretStore> m_secrets;
    std::shared_ptr<TransferLimits> m_limits;
    std::shared_ptr<PasswordWriter> m_writer;
};

} // namespace jd
