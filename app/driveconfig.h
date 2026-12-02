#pragma once
// Which drive this computer syncs, as the settings file and the environment
// say it. Plain data and one loader: no widgets, no network.

#include "secretstore.h"

#include <QByteArray>
#include <QProcessEnvironment>
#include <QSettings>
#include <QString>
#include <cstdint>
#include <functional>
#include <optional>

namespace jd {

struct DriveKey;

// The names the password store knows the drive's secrets by.
namespace secretnames {
constexpr char kAccessKey[] = "drive/accessKey";
constexpr char kSecretKey[] = "drive/secretKey";
constexpr char kDriveKey[] = "drive/driveKey";   // the encrypted drive's key (packed; see packDriveKey)
} // namespace secretnames

struct DriveConfig {
    QString folder;         // the JeffDrive folder on this computer
    QString endpoint;       // the storage service's address ("file://" and a folder: the engine's on-disk store, for tests)
    QString region;
    QString bucket;
    QString prefix;         // the drive's own area of the bucket ("" for none)
    bool pathStyle = true;
    QString accessKey;
    QString computerName;   // what the drive's other computers call this one
    bool encrypted = false;     // the settings say the drive is encrypted (or a passphrase or drive key is present)
    // Never in the settings file: from the password store (the environment variables below are a developer override).
    QString secretKey;
    QByteArray driveKey;        // an encrypted drive's key, packed (empty: none stored)
    QString passphrase;         // developer override only (JD_PASSPHRASE); setup stores the drive key, not the passphrase
    SecretError secretError = SecretError::None;   // the store could not be asked (secretKey and driveKey are then empty)
    // An encrypted drive with nothing to open it with (the store lost it, or cannot be asked): the person must unlock it.
    bool locked() const { return encrypted && driveKey.isEmpty() && passphrase.isEmpty(); }

    // Where this computer keeps its record of the drive (never inside the folder).
    static QString defaultStateFolder();
};

// An encrypted drive's key as the password store keeps it (key, number, drive id, and the key object's sequence).
QByteArray packDriveKey(const DriveKey &key, uint64_t sequence);
bool unpackDriveKey(const QByteArray &packed, DriveKey &key, uint64_t &sequence);

using SettingsReader = std::function<QVariant(const QString &key, const QVariant &fallback)>;

// The loader in three parts, so a program can read the settings on its own thread and ask the password store on another:
// the settings and the environment only; the store, all in ONE conversation (a locked store that is not unlocked answers
// Denied for the whole batch at once, and secretError says so); and the rule that decides whether a drive is set up.
DriveConfig loadDriveSettings(const SettingsReader &read, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment());
bool driveIsPlaced(const DriveConfig &c);   // the settings name a folder, an endpoint, and a bucket
void addStoreSecrets(DriveConfig &c, SecretStore *secrets);
std::optional<DriveConfig> completeDriveConfig(DriveConfig c);

// Reads the keys under "drive/", and the access key, the secret key, and the drive key from `secrets` (null: no store).
// Developer override, the one place it is written down: JD_SECRET_KEY and JD_PASSPHRASE in the environment are used
// when set, instead of the store, so a program can be run with no password store; people never need them.
// Nothing when the folder, endpoint, bucket, access key, or secret key is missing, unless the store could not be
// asked (then the config comes back with secretError set, for the program to say the drive is locked).
std::optional<DriveConfig> loadDriveConfig(const SettingsReader &read, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment(),
                                           SecretStore *secrets = nullptr);
std::optional<DriveConfig> loadDriveConfig(const QSettings &settings, const QProcessEnvironment &env = QProcessEnvironment::systemEnvironment(),
                                           SecretStore *secrets = nullptr);

} // namespace jd
