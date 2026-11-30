#pragma once
// JeffDrive takes the JeffOffice look (the `jdlook` library): its name, its
// graphite accent (light on a dark window), and its own settings.

#include <QPixmap>

class QWidget;

namespace jd {

// Tells the JeffOffice code who the program is. Call before the first window.
void setUpLook();
// The sidebar's rounded "J", drawn so that the letter shows on the accent color of either theme (the JeffOffice one
// paints a white letter, which cannot be read on the light accent of the dark theme).
QPixmap badgePixmap(const QWidget *on, int size, int pixelSize, qreal radius);

} // namespace jd
