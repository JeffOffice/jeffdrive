#include "driveconfig.h"

#include "crypto.h"

#include <QStandardPaths>
#include <algorithm>

namespace jd {

QString DriveConfig::defaultStateFolder()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) + QStringLiteral("/drive");
}

namespace {
constexpr int kPackedKeyBytes = 32 + 4 + 16 + 8;
}

QByteArray packDriveKey(const DriveKey &key, uint64_t sequence)
{
    QByteArray b;
    b.append(reinterpret_cast<const char *>(key.key.data()), 32);
    for (int i = 0; i < 4; ++i) b.append(char((key.number >> (8 * i)) & 0xff));
    b.append(reinterpret_cast<const char *>(key.driveId.data()), 16);
    for (int i = 0; i < 8; ++i) b.append(char((sequence >> (8 * i)) & 0xff));
    return b;
}

bool unpackDriveKey(const QByteArray &packed, DriveKey &key, uint64_t &sequence)
{
    if (packed.size() != kPackedKeyBytes) return false;
    const auto *p = reinterpret_cast<const uint8_t *>(packed.constData());
    std::copy(p, p + 32, key.key.data());
    key.number = 0;
    for (int i = 0; i < 4; ++i) key.number |= uint32_t(p[32 + i]) << (8 * i);
    std::copy(p + 36, p + 52, key.driveId.begin());
    sequence = 0;
    for (int i = 0; i < 8; ++i) sequence |= uint64_t(p[52 + i]) << (8 * i);
    return true;
}

std::optional<DriveConfig> loadDriveConfig(const QSettings &settings, const QProcessEnvironment &env, SecretStore *secrets)
{
    return loadDriveConfig([&settings](const QString &key, const QVariant &fallback) { return settings.value(key, fallback); }, env, secrets);
}

DriveConfig loadDriveSettings(const SettingsReader &read, const QProcessEnvironment &env)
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
    c.encrypted = read(QStringLiteral("drive/encrypted"), false).toBool();
    c.secretKey = env.value(QStringLiteral("JD_SECRET_KEY"));
    c.passphrase = env.value(QStringLiteral("JD_PASSPHRASE"));
    if (!c.passphrase.isEmpty()) c.encrypted = true;
    return c;
}

bool driveIsPlaced(const DriveConfig &c)
{
    return !c.folder.isEmpty() && !c.endpoint.isEmpty() && !c.bucket.isEmpty();
}

void addStoreSecrets(DriveConfig &c, SecretStore *secrets)
{
    if (!secrets) return;
    // Only what is still missing is asked for, and all of it in one conversation with the store: one unlock, at most one prompt.
    QStringList names;
    if (c.accessKey.isEmpty()) names << QLatin1String(secretnames::kAccessKey);
    if (c.secretKey.isEmpty()) names << QLatin1String(secretnames::kSecretKey);
    names << QLatin1String(secretnames::kDriveKey);
    const std::vector<SecretRead> got = secrets->readMany(names);
    QString packed;
    for (int i = 0; i < names.size() && size_t(i) < got.size(); ++i) {
        const SecretRead &r = got[size_t(i)];
        if (r.error != SecretError::None) {
            c.secretError = r.error;
            continue;
        }
        if (!r.found) continue;
        if (names.at(i) == QLatin1String(secretnames::kAccessKey)) c.accessKey = r.value;
        else if (names.at(i) == QLatin1String(secretnames::kSecretKey)) c.secretKey = r.value;
        else packed = r.value;
    }
    if (!packed.isEmpty()) {
        c.driveKey = QByteArray::fromBase64(packed.toLatin1());
        c.encrypted = true;
    }
}

std::optional<DriveConfig> completeDriveConfig(DriveConfig c)
{
    // (a store that could not be asked still gives a config, so the program can say "locked" rather than "not set up")
    const bool keysMissing = c.accessKey.isEmpty() || c.secretKey.isEmpty();
    if (!driveIsPlaced(c) || (keysMissing && c.secretError == SecretError::None)) return std::nullopt;
    if (c.computerName.isEmpty()) c.computerName = QStringLiteral("This computer");
    return c;
}

std::optional<DriveConfig> loadDriveConfig(const SettingsReader &read, const QProcessEnvironment &env, SecretStore *secrets)
{
    DriveConfig c = loadDriveSettings(read, env);
    addStoreSecrets(c, secrets);
    return completeDriveConfig(std::move(c));
}

} // namespace jd
