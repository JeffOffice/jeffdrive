// Speed measurements against a real bucket (not part of the conformance run): drivebucket --speed
// and drivebucket --limit-check. Everything is made from a fixed seed, so two runs move the same bytes.
#pragma once
#include <string>

namespace jdspeed {

struct Target {
    std::string endpoint, region, bucket, access, secret, tmp;
    bool pathStyle = true, insecure = false;
};

// A single-stream put and get of `rawMb` MB through S3Store (short, so it may burst; shown, not used for a
// percent), then `totalMb` MB of files (2,000 small ones and a few large, incompressible) published from one
// device and pulled on another with `workers` transfers. The line is measured over the same `totalMb` MB, in
// objects of the pack size with as many requests in flight as the engine uses: raw put right before the publish,
// raw get right before the pull; publish and pull are given as a percent of those. `workers` 0: leave the
// device's default (and, in an engine that has no such option, the only way there is). With
// `requestDelayMs` every request waits that long before it starts (the engine's and the line's alike). Prints one line per phase, and for the raw put and the publish a summary of every put (which connection, idle time before it, speed);
// `verbose`: one line per put too. `packAhead` > 0: publish hands over that many packs per worker before it waits (the engine's own is 2). `pullWhole`: pull reads whole packs with a plain GET (an experiment). `recvBufferKb` > 0: libcurl's receive buffer for every request. Returns 0 when the pulled folder matches.
int runSpeed(const Target &t, int workers, int totalMb, int rawMb, int requestDelayMs = 0, int fetchConnections = 0, int packMb = 16, int putMbps = 0, bool verbose = false, int packAhead = 0, bool pullWhole = false, int recvBufferKb = 0);

// Holds the whole device to `bytesPerSecond` both ways for `seconds` with four threads, and prints the
// rate each way. Returns 0 when both are within 10% of the limit.
int runLimitCheck(const Target &t, unsigned long long bytesPerSecond, int seconds);

}  // namespace jdspeed
