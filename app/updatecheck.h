#pragma once
// JeffDrive's use of the JeffOffice update check (jp::Updater, compiled unchanged from the pinned JeffOffice source): when it starts,
// and what the About page's button does. The one thing decided here is the .deb install: the JeffOffice check recognizes a program
// updated by apt only under /opt/jeffoffice/ and /usr/, and JeffDrive's .deb installs under /opt/jeffdrive/, so a copy there is
// kept out of the check by this file (apt updates it).

#include <QCoreApplication>
#include <QString>

class QWidget;

namespace jd {

// True for a program installed by JeffDrive's .deb: its files are under /opt/jeffdrive/.
bool installedByPackage(const QString &exePath);

// The check each time the program starts, unless the person turned it off or apt updates this copy. True when one was scheduled.
bool startUpdateChecks(QWidget *window, const QString &exePath = QCoreApplication::applicationFilePath());

// The About page's Check for Updates button: the same check, with an answer either way. For an apt copy the answer is the one the
// JeffOffice check gives its own apt copies.
void checkForUpdatesNow(QWidget *window, const QString &exePath = QCoreApplication::applicationFilePath());

} // namespace jd
