#include "look.h"

#include "app/icons.h"
#include "core/appinfo.h"

#include <QCoreApplication>
#include <QFont>
#include <QPainter>
#include <QWidget>

namespace jd {

void setUpLook()
{
    jp::AppInfo info;
    info.name = QStringLiteral("JeffDrive");
    info.fileName = QStringLiteral("jeffdrive");
    info.organization = QStringLiteral("JeffOffice");   // settings: JeffOffice/JeffDrive, apart from each JeffOffice app's
    info.repository = QStringLiteral("JeffOffice/jeffdrive");
    info.accent = QColor(0x3A, 0x3D, 0x42);          // graphite
    info.accentDark = QColor(0xC9, 0xCD, 0xD4);      // the light gray that shows on a dark window
    info.badge = QStringLiteral("J");
    info.highlight = QColor(0x2F, 0x6B, 0xC8);       // a gray selection would not show: the family's blue
    info.link = QColor(0x7F, 0xB2, 0xFF);
    info.online = false;                              // no statistics (the update check is app/updatecheck.cpp)
    jp::setAppInfo(info);
    QCoreApplication::setApplicationName(info.name);
    QCoreApplication::setOrganizationName(info.organization);
}

QPixmap badgePixmap(const QWidget *on, int size, int pixelSize, qreal radius)
{
    const qreal dpr = on->devicePixelRatioF();
    QPixmap pm(QSize(size, size) * dpr);
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);
    const QColor accent = jp::uiAccent();
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(accent);
    p.drawRoundedRect(QRectF(0, 0, size, size), radius, radius);
    QFont f = on->font();
    f.setBold(true);
    f.setPixelSize(pixelSize);
    p.setFont(f);
    p.setPen(accent.lightness() > 128 ? QColor(0x17, 0x1A, 0x1F) : QColor(Qt::white));
    p.drawText(QRectF(0, 0, size, size), Qt::AlignCenter, jp::appInfo().badge);
    return pm;
}

} // namespace jd
