#include "secretstore.h"

#include <QMutexLocker>

namespace jd {

SecretRead MemorySecretStore::read(const QString &name)
{
    QMutexLocker lock(&m_lock);
    SecretRead r;
    if (m_failure != SecretError::None) {
        r.error = m_failure;
        return r;
    }
    const auto it = m_values.constFind(name);
    if (it != m_values.constEnd()) {
        r.found = true;
        r.value = *it;
    }
    return r;
}

SecretError MemorySecretStore::write(const QString &name, const QString &value)
{
    QMutexLocker lock(&m_lock);
    if (m_failure != SecretError::None) return m_failure;
    m_values.insert(name, value);
    return SecretError::None;
}

SecretError MemorySecretStore::remove(const QString &name)
{
    QMutexLocker lock(&m_lock);
    if (m_failure != SecretError::None) return m_failure;
    m_values.remove(name);
    return SecretError::None;
}

void MemorySecretStore::failWith(SecretError error)
{
    QMutexLocker lock(&m_lock);
    m_failure = error;
}

QStringList MemorySecretStore::names() const
{
    QMutexLocker lock(&m_lock);
    QStringList out = m_values.keys();
    out.sort();
    return out;
}

QString MemorySecretStore::value(const QString &name) const
{
    QMutexLocker lock(&m_lock);
    return m_values.value(name);
}

} // namespace jd
