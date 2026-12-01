#pragma once
// What the settings change in the way a drive talks to its storage: the live speed limits, a proxy, and the worker count. Plain data,
// so the code that makes the store needs nothing of the settings page.

#include "connection.h"
#include "ratelimit.h"

#include <memory>
#include <string>
#include <vector>

namespace jd {

struct StoreTuning {
    std::shared_ptr<TransferLimits> limits;   // the limiters the settings change while a sync runs (null: no limits)
    std::string proxyUrl;                     // "http://host:port"; empty for no proxy
    std::string proxyUser, proxyPassword;     // empty for none
    std::shared_ptr<ConnectionRecord> connection;   // where each connection says how it is protected (null: not kept)
    int transfers = 0;                        // workers; 0 is the engine's own rule (half the processor)
    std::vector<std::string> leaveOut;        // this computer's Leave Out list (engine/leaveout.h): names it does not sync
};

} // namespace jd
