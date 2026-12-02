#pragma once
// The two pieces of "Disconnect This Computer" that change what is stored: the drive's saved settings, and its keys in the password
// store. Nothing here touches the drive's folder, the bucket, or the state folder.

#include "secretstore.h"

#include <QSettings>
#include <QString>
#include <QStringList>

namespace jd {

// Removes everything saved under "drive/". Either all of it goes or none: when the file cannot be written, what was there is put
// back, and false comes back with the reason (never a value from the settings).
bool removeDriveSettings(QSettings &settings, QString *error = nullptr);

// Removes the access key, the secret key, and the drive key from the store, in that order. A failure does not stop the rest (a key
// left behind is worse than one more try). Returns the names that could not be removed, in order; empty when all are gone.
QStringList removeDriveSecrets(SecretStore &secrets);

// What the person calls a name from removeDriveSecrets ("secret key").
QString secretNameForPeople(const QString &name);

} // namespace jd
