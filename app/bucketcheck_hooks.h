#pragma once
// What a test may replace in a bucket check: the network and the clock. The defaults are the real ones.

#include "http.h"
#include "s3store.h"

#include <cstdint>
#include <functional>
#include <memory>

namespace jd {

struct BucketHooks {
    std::function<std::unique_ptr<HttpClient>()> makeHttp;
    std::function<int64_t()> steadyMs;
    S3Options s3;
};

} // namespace jd
