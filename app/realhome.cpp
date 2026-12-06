#include "realhome.h"

#include <QDir>
#include <QFileInfo>

namespace jd {

QString realHomeFolder()
{
    if (qEnvironmentVariableIsSet("SNAP") && !qEnvironmentVariable("SNAP").isEmpty()) {
        const QString real = qEnvironmentVariable("SNAP_REAL_HOME");
        if (!real.isEmpty() && QDir::isAbsolutePath(real) && QFileInfo(real).isDir()) return QDir::cleanPath(real);
    }
    return QDir::homePath();
}

} // namespace jd
