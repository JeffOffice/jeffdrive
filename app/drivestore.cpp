#include "drivestore.h"

#include "folderstore.h"
#include "http.h"
#include "s3store.h"

#include <filesystem>

namespace jd {

std::unique_ptr<ObjectStore> makeStore(const DriveConfig &config, QString *error, const StoreTuning &tuning)
{
    if (config.endpoint.startsWith(QLatin1String("file://")))
        return std::make_unique<FolderStore>(std::filesystem::u8path(config.endpoint.mid(7).toStdString()));
    S3Settings s;
    s.endpoint = config.endpoint.toStdString();
    s.region = config.region.toStdString();
    s.bucket = config.bucket.toStdString();
    s.keyPrefix = config.prefix.toStdString();
    s.pathStyle = config.pathStyle;
    s.accessKeyId = SecretText(config.accessKey.toStdString());
    s.secretKey = SecretText(config.secretKey.toStdString());
    S3Options options;
    options.proxyUrl = tuning.proxyUrl;   // (the engine reads no proxy variable of its own)
    if (!tuning.proxyUser.empty()) options.proxyUser = std::make_shared<const SecretText>(tuning.proxyUser);
    if (!tuning.proxyPassword.empty()) options.proxyPassword = std::make_shared<const SecretText>(tuning.proxyPassword);
    auto opened = S3Store::open(std::move(s), makeCurlClient(tuning.limits, tuning.connection), std::move(options));
    if (!opened.ok()) {
        if (error) *error = QString::fromStdString(opened.status.message);
        return nullptr;
    }
    return std::move(opened.value);
}

} // namespace jd
