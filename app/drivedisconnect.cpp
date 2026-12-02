#include "drivedisconnect.h"

#include "driveconfig.h"

#include <QCoreApplication>
#include <QMap>
#include <QVariant>

namespace jd {

bool removeDriveSettings(QSettings &settings, QString *error)
{
    settings.sync();
    QMap<QString, QVariant> saved;
    for (const QString &key : settings.allKeys())
        if (key.startsWith(QLatin1String("drive/"))) saved.insert(key, settings.value(key));
    settings.remove(QStringLiteral("drive"));
    settings.sync();
    if (settings.status() == QSettings::NoError) return true;
    for (auto it = saved.cbegin(); it != saved.cend(); ++it) settings.setValue(it.key(), it.value());   // (nothing is left half removed)
    settings.sync();
    if (error) *error = QCoreApplication::translate("jd::DriveDisconnect", "JeffDrive could not save its settings.");
    return false;
}

QStringList removeDriveSecrets(SecretStore &secrets)
{
    QStringList left;
    for (const char *name : {secretnames::kAccessKey, secretnames::kSecretKey, secretnames::kDriveKey})
        if (secrets.remove(QLatin1String(name)) != SecretError::None) left << QLatin1String(name);
    return left;
}

QString secretNameForPeople(const QString &name)
{
    if (name == QLatin1String(secretnames::kAccessKey)) return QCoreApplication::translate("jd::DriveDisconnect", "access key");
    if (name == QLatin1String(secretnames::kSecretKey)) return QCoreApplication::translate("jd::DriveDisconnect", "secret key");
    if (name == QLatin1String(secretnames::kDriveKey)) return QCoreApplication::translate("jd::DriveDisconnect", "drive key");
    return QCoreApplication::translate("jd::DriveDisconnect", "key");
}

} // namespace jd
