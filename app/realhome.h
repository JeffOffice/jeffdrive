#pragma once
// The person's own home folder. Inside a strict snap, HOME is the snap's private data folder (~/snap/jeffdrive/<revision>), and snapd
// names the real home in SNAP_REAL_HOME; everything that means "the person's home" (the default sync folder, the guard against syncing
// the whole home, where a folder chooser starts, what makes one person's single-instance name) asks here and never QDir::homePath().

#include <QString>

namespace jd {

// SNAP_REAL_HOME when SNAP is set and the variable is an absolute path to a folder that exists; otherwise QDir::homePath().
QString realHomeFolder();

} // namespace jd
