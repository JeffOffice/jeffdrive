#include "conflictnotice.h"

#include <QCoreApplication>
#include <QLocale>
#include <QTimer>
#include <utility>

namespace jd {

ConflictNotice::ConflictNotice(int quietMs, QObject *parent) : QObject(parent), m_timer(new QTimer(this))
{
    m_timer->setSingleShot(true);
    m_timer->setInterval(quietMs);
    connect(m_timer, &QTimer::timeout, this, &ConflictNotice::fire);
}

void ConflictNotice::add(const QList<ConflictCopy> &copies)
{
    if (!m_enabled) return;
    for (const ConflictCopy &c : copies)
        if (!m_pending.contains(c)) m_pending << c;
    if (!m_pending.isEmpty()) m_timer->start();   // (again: the notice goes when no new copy has come for the quiet time)
}

void ConflictNotice::setEnabled(bool on)
{
    m_enabled = on;
    if (!on) {   // what was waiting is not said later
        m_pending.clear();
        m_timer->stop();
    }
}

void ConflictNotice::setQuietMs(int ms) { m_timer->setInterval(ms); }

QString ConflictNotice::title(const QList<ConflictCopy> &copies)
{
    return copies.size() == 1 ? QCoreApplication::translate("jd::ConflictNotice", "A file was kept twice")
                              : QCoreApplication::translate("jd::ConflictNotice", "Files were kept twice");
}

QString ConflictNotice::text(const QList<ConflictCopy> &copies)
{
    if (copies.size() == 1)
        return QCoreApplication::translate("jd::ConflictNotice", "Two versions of %1 were kept. The other one is saved as %2.").arg(copies.first().original, copies.first().copy);
    return QCoreApplication::translate("jd::ConflictNotice", "%1 files were changed in two places. Both versions of each were kept.").arg(QLocale().toString(qint64(copies.size())));
}

void ConflictNotice::fire()
{
    if (m_pending.isEmpty() || !m_enabled) return;
    const QList<ConflictCopy> copies = std::move(m_pending);
    m_pending.clear();
    Q_EMIT noticeReady(title(copies), text(copies));
}

} // namespace jd
