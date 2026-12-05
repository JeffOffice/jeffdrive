#include "updatecheck.h"

#include "app/plaintext.h"
#include "app/updater.h"
#include "core/appinfo.h"

namespace jd {

bool installedByPackage(const QString &exePath) { return exePath.startsWith(QLatin1String("/opt/jeffdrive/")); }

bool startUpdateChecks(QWidget *window, const QString &exePath)
{
    if (installedByPackage(exePath)) return false;   // (apt updates it; nothing is asked of GitHub)
    if (!jp::updater()) jp::setUpdater(new jp::Updater(window));
    jp::updater()->checkOnStartup();
    return jp::Updater::checksOnStartup();
}

void checkForUpdatesNow(QWidget *window, const QString &exePath)
{
    if (installedByPackage(exePath)) {
        // The words the JeffOffice check uses for a copy installed with apt.
        jp::plainInformation(window, QCoreApplication::translate("jp::Updater", "Check for Updates"),
                             QCoreApplication::translate("jp::Updater", "This copy of %1 was installed with apt. It is updated with your system's software updates, so there is nothing to download here.")
                                 .arg(jp::appInfo().name));
        return;
    }
    if (!jp::updater()) jp::setUpdater(new jp::Updater(window));
    jp::updater()->check(true);
}

} // namespace jd
