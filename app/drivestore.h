#pragma once
// The store a drive config names. (Kept apart from the runner's code: the engine's s3store.h and syncrunner.h both
// declare a "Problem" and cannot be included together.)

#include "driveconfig.h"
#include "store.h"

#include <memory>

namespace jd {

// The S3 store, or (for an endpoint that starts with "file://") the engine's on-disk store, for tests and trials.
// Null, with the reason in `error`, when the settings cannot work.
std::unique_ptr<ObjectStore> makeStore(const DriveConfig &config, QString *error);

} // namespace jd
