#pragma once
// The seven kinds of storage service the setup offers: which boxes each one shows, how the address of the service is
// formed from them, and what is said about a box that cannot be right. No widgets, no network.

#include <QList>
#include <QString>

namespace jd {

enum class Service { CloudflareR2, AmazonS3, BackblazeB2, Wasabi, MinIO, Garage, Other };
enum class FieldId { AccountId, Region, Address, Bucket, AccessKey, SecretKey };

struct FieldSpec {
    FieldId id;
    QString label;
    QString hint;           // the grey line under or inside the box ("" for none)
    bool required = true;
};

struct Preset {
    Service service;
    QString name;                // as the list shows it
    QList<FieldSpec> fields;     // only the boxes this service needs, in the order they are shown
    QString helpLine;            // the link under the boxes ("" for a server of your own)
    QString advice;              // a thing worth knowing about this service, shown after the test ("" for none)
};

struct StorageInput {
    QString accountId, region, address, bucket, accessKey, secretKey;
};

// What the engine's store is opened with, cleaned up.
struct StorageSettings {
    QString endpoint;
    QString region;
    QString bucket;
    bool pathStyle = true;
    bool allowInsecure = false;   // always false: plain http is accepted only for this computer's own address, which needs no flag
    QString accessKey;
    QString secretKey;
};

struct StorageProblem {
    FieldId field;
    QString message;   // never holds anything the person typed into a key box
};

struct StorageCheck {
    QList<StorageProblem> problems;   // in the order of the boxes; empty when the boxes can work
    StorageSettings settings;         // meaningful when ok()
    bool ok() const { return problems.isEmpty(); }
};

QList<Preset> presets();
// What to call the service an address belongs to: a preset's name when the address is one of that service's, else the address's host
// (the whole address when it has none). No widgets, no network.
QString serviceNameForEndpoint(const QString &endpoint);
const Preset &preset(Service service);

// Spaces around anything are dropped, a pasted "https://" or a closing "/" is accepted, a pasted address stands in for
// an account id or a region where the service's address holds it, and two keys that look swapped are caught where the
// service's keys have a known shape.
StorageCheck checkStorage(Service service, const StorageInput &input);

} // namespace jd
