// Speed measurements against a real bucket (not part of the conformance run): drivebucket --speed
// and drivebucket --limit-check. Everything is made from a fixed seed, so two runs move the same bytes.
#pragma once
#include <string>

namespace jdspeed {

struct Target {
    std::string endpoint, region, bucket, access, secret, tmp;
    bool pathStyle = true, insecure = false;
};

// A plain single put and get of one `rawMb` MB object through S3Store (the line), then `totalMb` MB of
// files (2,000 small ones and a few large, incompressible) published from one device and pulled on another
// with `workers` transfers. `workers` 0: leave the device's default (and, in an engine that has no such
// option, the only way there is). The line is measured twice: one stream, and `workers` requests in flight
// (a parts upload, ranged gets); publish and pull are given as a percent of the parallel one. With
// `requestDelayMs` every request waits that long before it starts (the engine's and the line's alike). Prints one line per phase. Returns 0 when the pulled folder matches.
int runSpeed(const Target &t, int workers, int totalMb, int rawMb, int requestDelayMs = 0, int fetchConnections = 0, int packMb = 16);

// Holds the whole device to `bytesPerSecond` both ways for `seconds` with four threads, and prints the
// rate each way. Returns 0 when both are within 10% of the limit.
int runLimitCheck(const Target &t, unsigned long long bytesPerSecond, int seconds);

}  // namespace jdspeed
