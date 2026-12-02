#include "storagepresets.h"

#include <QCoreApplication>
#include <QRegularExpression>
#include <QUrl>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::Storage", text); }

bool matches(const char *pattern, const QString &s) { return QRegularExpression(QString::fromLatin1(pattern)).match(s).hasMatch(); }

QString lowerNoScheme(QString s)
{
    s = s.trimmed().toLower();
    for (const char *scheme : {"https://", "http://"})
        if (s.startsWith(QLatin1String(scheme))) s = s.mid(int(qstrlen(scheme)));
    while (s.endsWith(QLatin1Char('/'))) s.chop(1);
    return s;
}

QString dropSuffix(QString s, const QString &suffix)
{
    if (s.endsWith(suffix)) s.chop(suffix.size());
    return s;
}

bool isLoopbackHost(const QString &host)
{
    if (host == QLatin1String("localhost") || host == QLatin1String("[::1]")) return true;
    static const QRegularExpression quad(QStringLiteral("^127\\.(\\d{1,3})\\.(\\d{1,3})\\.(\\d{1,3})$"));
    const QRegularExpressionMatch m = quad.match(host);
    if (!m.hasMatch()) return false;
    for (int i = 1; i <= 3; ++i)
        if (m.captured(i).toInt() > 255) return false;
    return true;
}

bool isRegion(const QString &s) { return s.size() <= 30 && matches("^[a-z0-9]+(-[a-z0-9]+)*$", s); }

bool strictBucket(const QString &s) { return matches("^[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]$", s); }

enum class KeyShape { Unknown, R2, Aws, B2 };

bool looksLikeId(KeyShape k, const QString &s)
{
    switch (k) {
    case KeyShape::R2: return matches("^[0-9a-f]{32}$", s);
    case KeyShape::Aws: return matches("^[A-Z0-9]{20}$", s);
    case KeyShape::B2: return matches("^[0-9a-f]{25}$", s);
    default: return false;
    }
}

bool looksLikeSecret(KeyShape k, const QString &s)
{
    switch (k) {
    case KeyShape::R2: return matches("^[0-9a-f]{64}$", s);
    case KeyShape::Aws: return matches("^[A-Za-z0-9/+=]{40}$", s);
    case KeyShape::B2: return matches("^K[A-Za-z0-9+/_-]{30}$", s);
    default: return false;
    }
}

struct Parsed {
    QString endpoint;
    QString message;   // when the address cannot be used
};

// The address of a server of your own, as typed.
Parsed parseAddress(const QString &typed)
{
    Parsed p;
    QString s = typed.trimmed();
    if (s.isEmpty()) {
        p.message = say("Enter the address of your server.");
        return p;
    }
    QString scheme;
    const QRegularExpressionMatch m = QRegularExpression(QStringLiteral("^([A-Za-z][A-Za-z0-9+.-]*)://(.*)$")).match(s);
    if (m.hasMatch()) {
        scheme = m.captured(1).toLower();
        s = m.captured(2);
    }
    if (!scheme.isEmpty() && scheme != QLatin1String("http") && scheme != QLatin1String("https")) {
        p.message = say("That does not look like a server address.");
        return p;
    }
    while (s.endsWith(QLatin1Char('/'))) s.chop(1);
    if (s.contains(QLatin1Char('/')) || s.contains(QLatin1Char('?')) || s.contains(QLatin1Char('#'))) {
        p.message = say("Enter only the server's address, with nothing after it.");
        return p;
    }
    s = s.toLower();
    QString host = s, port;
    if (s.startsWith(QLatin1Char('['))) {
        const int close = int(s.indexOf(QLatin1Char(']')));
        if (close < 0) host.clear();
        else {
            host = s.left(close + 1);
            port = s.mid(close + 1);
        }
        if (!port.isEmpty() && !port.startsWith(QLatin1Char(':'))) host.clear();
        if (!matches("^\\[[0-9a-f:.]+\\]$", host)) host.clear();
    } else {
        const int colon = int(s.lastIndexOf(QLatin1Char(':')));
        if (colon >= 0) {
            host = s.left(colon);
            port = s.mid(colon);
        }
        if (!matches("^[a-z0-9]([a-z0-9.-]*[a-z0-9])?$", host)) host.clear();
    }
    if (!port.isEmpty() && (!matches("^:[0-9]{1,5}$", port) || port.mid(1).toInt() < 1 || port.mid(1).toInt() > 65535)) host.clear();
    if (host.isEmpty()) {
        p.message = say("That does not look like a server address.");
        return p;
    }
    const bool local = isLoopbackHost(host);
    if (scheme.isEmpty()) scheme = local ? QStringLiteral("http") : QStringLiteral("https");
    if (scheme == QLatin1String("http") && !local) {
        p.message = say("JeffDrive connects to other computers only over a secure connection. Start the address with https://.");
        return p;
    }
    p.endpoint = scheme + QStringLiteral("://") + host + port;
    return p;
}

QList<Preset> makePresets()
{
    const FieldSpec bucket{FieldId::Bucket, say("Bucket"), QString(), true};
    const FieldSpec access{FieldId::AccessKey, say("Access key"), QString(), true};
    const FieldSpec secret{FieldId::SecretKey, say("Secret key"), QString(), true};
    auto region = [](const char *hint, bool required) { return FieldSpec{FieldId::Region, say("Region"), say(hint), required}; };
    const FieldSpec address{FieldId::Address, say("Address"), say("For example https://minio.example.com"), true};
    QList<Preset> out;
    out.append({Service::CloudflareR2, say("Cloudflare R2"),
                {{FieldId::AccountId, say("Account ID"), say("From your Cloudflare dashboard"), true}, bucket, access, secret},
                say("How to make a bucket and keys at Cloudflare"), QString()});
    out.append({Service::AmazonS3, say("Amazon S3"), {region("For example us-east-1", true), bucket, access, secret},
                say("How to make a bucket and keys at Amazon"), QString()});
    out.append({Service::BackblazeB2, say("Backblaze B2"), {region("For example us-west-004", true), bucket, access, secret},
                say("How to make a bucket and keys at Backblaze"),
                say("In Backblaze, set the bucket's Lifecycle Settings to \"Keep only the last version of the file.\" Otherwise every old version of every file is kept, and billed.")});
    out.append({Service::Wasabi, say("Wasabi"), {region("For example us-east-1", true), bucket, access, secret},
                say("How to make a bucket and keys at Wasabi"),
                say("Wasabi charges for every file for at least 90 days, even after it is deleted or replaced. JeffDrive replaces small files as it works, so expect a little more than the size of your files.")});
    const char *ownHint = "Leave empty unless your server asks for one";
    out.append({Service::MinIO, say("MinIO (your own server)"), {address, region(ownHint, false), bucket, access, secret}, QString(), QString()});
    out.append({Service::Garage, say("Garage (your own server)"), {address, region(ownHint, false), bucket, access, secret}, QString(), QString()});
    out.append({Service::Other, say("Another S3 service"), {address, region(ownHint, false), bucket, access, secret}, QString(), QString()});
    return out;
}

} // namespace

QList<Preset> presets()
{
    return makePresets();
}

QString serviceNameForEndpoint(const QString &endpoint)
{
    const QString host = QUrl(endpoint.trimmed()).host().toLower();
    if (host.isEmpty()) return endpoint;
    auto under = [&host](const char *domain) { return host.endsWith(QLatin1Char('.') + QLatin1String(domain)); };
    if (under("r2.cloudflarestorage.com")) return preset(Service::CloudflareR2).name;
    if (under("amazonaws.com") || under("amazonaws.com.cn")) return preset(Service::AmazonS3).name;
    if (under("backblazeb2.com")) return preset(Service::BackblazeB2).name;
    if (under("wasabisys.com")) return preset(Service::Wasabi).name;
    return host;
}

const Preset &preset(Service service)
{
    static const QList<Preset> all = makePresets();
    return all[int(service)];
}

StorageCheck checkStorage(Service service, const StorageInput &in)
{
    StorageCheck c;
    StorageSettings &s = c.settings;
    const Preset &pre = preset(service);
    const bool own = service == Service::MinIO || service == Service::Garage || service == Service::Other;
    const KeyShape shape = service == Service::CloudflareR2 ? KeyShape::R2
                           : (service == Service::AmazonS3 || service == Service::Wasabi) ? KeyShape::Aws
                           : service == Service::BackblazeB2 ? KeyShape::B2 : KeyShape::Unknown;
    const QString bucketIn = in.bucket.trimmed();
    const QString accessIn = in.accessKey.trimmed();
    const QString secretIn = in.secretKey.trimmed();
    auto problem = [&c](FieldId f, const QString &m) { c.problems.append({f, m}); };

    for (const FieldSpec &f : pre.fields) {
        switch (f.id) {
        case FieldId::AccountId: {
            QString id = lowerNoScheme(in.accountId);
            if (id.isEmpty()) {
                problem(f.id, say("Enter the account ID."));
                break;
            }
            // a pasted address: the id is its first label, and a jurisdiction (eu, fedramp) is kept
            QString jurisdiction;
            if (id.endsWith(QLatin1String(".r2.cloudflarestorage.com"))) {
                id = dropSuffix(id, QStringLiteral(".r2.cloudflarestorage.com"));
                const int dot = int(id.indexOf(QLatin1Char('.')));
                if (dot >= 0) {
                    jurisdiction = id.mid(dot + 1);
                    id = id.left(dot);
                }
            }
            if (!matches("^[0-9a-f]{32}$", id) || (!jurisdiction.isEmpty() && jurisdiction != QLatin1String("eu") && jurisdiction != QLatin1String("fedramp"))) {
                problem(f.id, say("The account ID is 32 letters and numbers. Copy it from your Cloudflare dashboard."));
                break;
            }
            s.endpoint = QStringLiteral("https://") + id + (jurisdiction.isEmpty() ? QString() : QLatin1Char('.') + jurisdiction) + QStringLiteral(".r2.cloudflarestorage.com");
            s.region = QStringLiteral("auto");
            s.pathStyle = true;
            break;
        }
        case FieldId::Region: {
            QString r = lowerNoScheme(in.region);
            if (service == Service::BackblazeB2 || service == Service::Wasabi) {
                if (r.startsWith(QLatin1String("s3."))) r = r.mid(3);
                r = dropSuffix(dropSuffix(r, QStringLiteral(".backblazeb2.com")), QStringLiteral(".wasabisys.com"));
            }
            if (service == Service::AmazonS3) {
                if (r.startsWith(QLatin1String("s3."))) r = r.mid(3);
                r = dropSuffix(dropSuffix(r, QStringLiteral(".amazonaws.com.cn")), QStringLiteral(".amazonaws.com"));
            }
            if (r.isEmpty()) {
                if (f.required) problem(f.id, say("Enter the region."));
                else s.region = service == Service::Garage ? QStringLiteral("garage") : QStringLiteral("us-east-1");
                break;
            }
            if (!isRegion(r)) {
                problem(f.id, say("A region is lowercase letters, numbers, and dashes, like us-east-1."));
                break;
            }
            s.region = r;
            if (service == Service::AmazonS3)
                s.endpoint = QStringLiteral("https://s3.%1.amazonaws.com%2").arg(r, r.startsWith(QLatin1String("cn-")) ? QStringLiteral(".cn") : QString());
            else if (service == Service::BackblazeB2) s.endpoint = QStringLiteral("https://s3.%1.backblazeb2.com").arg(r);
            else if (service == Service::Wasabi) s.endpoint = QStringLiteral("https://s3.%1.wasabisys.com").arg(r);
            break;
        }
        case FieldId::Address: {
            const Parsed p = parseAddress(in.address);
            if (!p.message.isEmpty()) problem(f.id, p.message);
            else s.endpoint = p.endpoint;
            break;
        }
        case FieldId::Bucket:
            if (bucketIn.isEmpty()) problem(f.id, say("Enter the bucket name."));
            else if (own ? !matches("^[A-Za-z0-9][A-Za-z0-9._-]{0,254}$", bucketIn) : !strictBucket(bucketIn))
                problem(f.id, own ? say("A bucket name has no spaces or slashes. Copy it exactly as your server shows it.")
                                  : say("A bucket name is 3 to 63 lowercase letters, numbers, and dashes. Copy it exactly as the service shows it."));
            else s.bucket = bucketIn;
            break;
        case FieldId::AccessKey:
            if (accessIn.isEmpty()) problem(f.id, say("Enter the access key."));
            else if (shape != KeyShape::Unknown && !secretIn.isEmpty() && looksLikeSecret(shape, accessIn) && looksLikeId(shape, secretIn))
                problem(f.id, say("The access key and the secret key look swapped. The shorter code is the access key."));
            else s.accessKey = accessIn;
            break;
        case FieldId::SecretKey:
            if (secretIn.isEmpty()) problem(f.id, say("Enter the secret key."));
            else s.secretKey = secretIn;
            break;
        }
    }
    if (service == Service::AmazonS3) s.pathStyle = bucketIn.contains(QLatin1Char('.'));   // the bucket-name form fails its certificate with dots
    else if (!own && service != Service::CloudflareR2) s.pathStyle = true;
    else if (own) s.pathStyle = true;
    return c;
}

} // namespace jd
