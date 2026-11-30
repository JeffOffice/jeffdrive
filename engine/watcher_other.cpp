// Systems with no native watcher yet (Windows, macOS): the scanning one. A native watcher for each goes beside
// watcher_linux.cpp, in its own file, and replaces this one in CMakeLists.txt.
#include "watcher.h"

namespace jd {

std::unique_ptr<FolderWatcher> makeFolderWatcher(const WatchOptions &options) { return makeScanningWatcher(options); }

}  // namespace jd
