#include "look.h"

#include "core/appinfo.h"

#include <QCoreApplication>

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
    info.online = false;                              // no updates and no statistics yet
    jp::setAppInfo(info);
    QCoreApplication::setApplicationName(info.name);
    QCoreApplication::setOrganizationName(info.organization);
}

} // namespace jd
