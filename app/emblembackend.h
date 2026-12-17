#pragma once
// The one thing that puts a mark on a file: set an emblem on a path, or take ours off. Called only from the marks' worker thread.
// On Linux the system's own (GIO's `metadata::emblems`, gioemblems.cpp); other systems have none, so no mark is ever written there.

#include <memory>
#include <string>
#include <vector>

namespace jd {

class EmblemBackend {
public:
    enum class Result { Wrote, Unchanged, Failed };
    virtual ~EmblemBackend() = default;
    // Makes `emblem` the one of ours on `path` (an absolute path); an empty `emblem` takes ours off. Emblems the person put there are kept.
    // Unchanged: it was so already, nothing was written.
    virtual Result apply(const std::string &path, const std::string &emblem) = 0;
    // From another thread: makes the call that is running now end early (it answers Failed). Does nothing when none runs, and never affects a later call
    // by itself; the worker's watchdog calls it for a call that takes too long (MarkSettings::callTimeoutMs).
    virtual void cancel() {}
};

// The system's backend; null when there is none (not Linux, or GIO's library is not on this computer).
// `ours`: every emblem name this program ever sets, so that an old one of ours is replaced, never kept next to the new one.
std::unique_ptr<EmblemBackend> makeSystemEmblemBackend(const std::vector<std::string> &ours);

}  // namespace jd
