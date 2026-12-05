// JeffOffice's updater (compiled unchanged) asks the program's windows to agree to a quit before it hands over to an installer.
// JeffDrive has none of those windows (it lives in the tray, and its own windows are not JeffOffice's AppWindow), so the question
// is answered here: there are none, and none says to stay. This stands in for appwindow.cpp, which would pull in the ribbon and
// most of the JeffOffice shell for these two answers.
#include "app/appwindow.h"

namespace jp {

QList<AppWindow *> AppWindow::windows() { return {}; }

bool AppWindow::hiddenWindowsReadyToQuit() { return true; }

} // namespace jp
