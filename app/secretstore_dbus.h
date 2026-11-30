#pragma once
// The Secret Service's replies, as far as a test can feed them without a person at a prompt (Linux only).

#include <QDBusVariant>
#include <QString>

namespace jd {

// The path of the collection that CreateCollection made. With no prompt, the call itself names it; when it needed a prompt it
// answered "/" and the path comes in the prompt's Completed result. Empty: there is none.
QString collectionAfterCreate(const QString &created, const QDBusVariant &promptResult);

} // namespace jd
