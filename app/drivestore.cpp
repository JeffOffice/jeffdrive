#include "drivestore.h"

#include "folderstore.h"
#include "http.h"
#include "s3store.h"

#include <filesystem>

namespace jd {

std::unique_ptr<ObjectStore> makeStore(const DriveConfig &config, QString *error)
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
    auto opened = S3Store::open(std::move(s), makeCurlClient());
    if (!opened.ok()) {
        if (error) *error = QString::fromStdString(opened.status.message);
        return nullptr;
    }
    return std::move(opened.value);
}

} // namespace jd
