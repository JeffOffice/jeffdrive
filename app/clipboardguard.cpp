#include "clipboardguard.h"

#include <QClipboard>
#include <QGuiApplication>

namespace jd {

ClipboardGuard::ClipboardGuard(QObject *parent) : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] { clearIfHolds(); });
}

ClipboardGuard::~ClipboardGuard()
{
    clearIfHolds();
}

void ClipboardGuard::copied(const QString &text)
{
    m_text = text;
    m_timer.start(m_lifetimeMs);
}

bool ClipboardGuard::clearIfHolds()
{
    m_timer.stop();
    bool cleared = false;
    if (!m_text.isEmpty()) {
        QClipboard *c = QGuiApplication::clipboard();
        if (c && c->text() == m_text) {
            c->clear();
            cleared = true;
        }
    }
    m_text.clear();
    return cleared;
}

} // namespace jd
