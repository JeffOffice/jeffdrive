#include "driveconfig.h"

#include <QStandardPaths>

namespace jd {

QString DriveConfig::defaultStateFolder()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/drive");
}

std::optional<DriveConfig> loadDriveConfig(const QSettings &settings, const QProcessEnvironment &env)
{
    return loadDriveConfig([&settings](const QString &key, const QVariant &fallback) { return settings.value(key, fallback); }, env);
}

std::optional<DriveConfig> loadDriveConfig(const SettingsReader &read, const QProcessEnvironment &env)
{
    auto text = [&read](const char *key) { return read(QStringLiteral("drive/") + QLatin1String(key), QVariant()).toString(); };
    DriveConfig c;
    c.folder = text("folder");
    c.endpoint = text("endpoint");
    c.region = text("region");
    c.bucket = text("bucket");
    c.prefix = text("prefix");
    c.pathStyle = read(QStringLiteral("drive/pathStyle"), true).toBool();
    c.accessKey = text("accessKey");
    c.computerName = text("computerName");
    // For now the secrets come from the environment only; the password store and the setup screens come in the next slice.
    c.secretKey = env.value(QStringLiteral("JD_SECRET_KEY"));
    c.passphrase = env.value(QStringLiteral("JD_PASSPHRASE"));
    if (c.folder.isEmpty() || c.endpoint.isEmpty() || c.bucket.isEmpty() || c.accessKey.isEmpty() || c.secretKey.isEmpty()) return std::nullopt;
    if (c.computerName.isEmpty()) c.computerName = QStringLiteral("This computer");
    return c;
}

} // namespace jd
