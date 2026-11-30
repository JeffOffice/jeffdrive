#pragma once
// The tray icon and the small state marks: the "J" tile with a round mark at
// its corner. The marks differ in shape as well as color (a check, two
// arrows in a circle, two bars, an exclamation point), so they read without
// color vision. Everything is drawn here, at whatever size is asked.

#include "syncstatus.h"

#include <QIcon>
#include <QPixmap>

namespace jd {

enum class TrayMark { None, Check, Arrows, Pause, Exclamation };

// None while no drive is set up; NotConnected looks paused.
TrayMark markFor(const SyncStatus &status);

// The tile and its mark, `size` device pixels square.
QPixmap trayPixmap(TrayMark mark, int size);
// The same as an icon that draws itself at each size the system asks for.
QIcon trayIcon(TrayMark mark);
// The mark alone, in its disc (None: an empty ring), `size` logical pixels
// and `dpr` device pixels to each; for the menu and the Status page.
QPixmap markPixmap(TrayMark mark, int size, qreal dpr = 1);
QColor markColor(TrayMark mark);

} // namespace jd
