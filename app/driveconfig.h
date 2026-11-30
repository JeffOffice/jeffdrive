#pragma once
// Which drive this computer syncs, as the settings file and the environment
// say it. Plain data and one loader: no widgets, no network.

#include <QProcessEnvironment>
#include <QSettings>
#include <QString>
#include <functional>
#include <optional>

namespace jd {

struct DriveConfig {
    QString folder;         // the JeffDrive folder on this computer
    QString endpoint;       // the storage service's address ("file://" and a folder: the engine's on-disk store, for tests)
    QString region;
    QString bucket;
    QString prefix;         // the drive's own area of the bucket ("" for none)
    bool pathStyle = true;
    QString accessKey;
    QString computerName;   // what the drive's other computers call this one
    // Never in the settings file; read from the environment.
    QString secretKey;
    QString passphrase;     // empty: a drive with no encryption

    // Where this computer keeps its record of the drive (never inside the folder).
    static QString defaultStateFolder();
};

// Reads the keys under "drive/" and the secrets from JD_SECRET_KEY and JD_PASSPHRASE.
// Nothing when the folder, endpoint, bucket, access key, or secret key is missing.
using SettingsReader = std::function<QVariant(const QString &key, const QVariant &fallback)>;
std::optional<DriveConfig> loadDriveConfig(const SettingsReader &read, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment());
std::optional<DriveConfig> loadDriveConfig(const QSettings &settings, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment());

} // namespace jd
