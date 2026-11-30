// Per-get records of drivebucket --speed (raw get and pull) and the arithmetic of their summary (no network, no
// clock here: the records carry their own times, so the summary can be tested with made-up ones).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
#include "putstats.h"

namespace jdspeed {

struct GetRecord {
    std::string key;
    uint64_t conn = 0;          // the connection (libcurl's id, else the handle) the get went over
    bool fresh = false;         // it opened a new connection
    bool ranged = false;        // a Range request
    double readyS = 0;          // when the fetch was dispatched to its thread (0: unknown, taken as the start of the gap)
    double startS = 0, endS = 0;  // around the network call
    double connectS = 0, pretransferS = 0, startTransferS = 0, totalS = 0;
    double bodyCallbackS = 0;   // seconds inside the body callback (not reading the socket)
    double inlineProcS = 0;     // seconds this thread spent opening and writing earlier replies since its last get
    uint64_t bytes = 0;
    uint64_t bytesFirst2S = 0;  // of them, those that arrived in the first 2 s
    double mbPerS() const { return totalS > 0 ? double(bytes) / 1048576.0 / totalS : 0.0; }
    // MB/s over the first 2 s of the request, and over the rest; -1 when the get ended before 2 s (no "rest").
    double firstMbPerS() const { return totalS > 2.0 ? double(bytesFirst2S) / 1048576.0 / 2.0 : -1.0; }
    double restMbPerS() const { return totalS > 2.0 ? double(bytes - bytesFirst2S) / 1048576.0 / (totalS - 2.0) : -1.0; }
};

struct GetSummary {
    size_t gets = 0, connections = 0, newConnections = 0, ranged = 0;
    size_t withIdle = 0;
    double medianMbps = 0, worstMbps = 0, bestMbps = 0;
    double firstByteMedianS = 0, pretransferMedianS = 0;
    size_t splitN = 0;  // gets long enough to have a "first 2 s" and a "rest"
    double firstMedianMbps = 0, restMedianMbps = 0;
    double bodyCallbackS = 0, totalGetS = 0;  // seconds inside the callback, and the gets' own seconds
    double idleReadyS = 0, idleNoneS = 0, idleProcS = 0;  // connection seconds idle with work waiting / none / (inside the none) opening replies
    double idleMedianS = 0, idleWorstS = 0;  // idle before a get that followed another on its connection
    double wallS = 0;
    double mb = 0;
};

inline GetSummary summarizeGets(const std::vector<GetRecord> &in) {
    GetSummary s;
    s.gets = in.size();
    if (in.empty()) return s;
    std::map<uint64_t, std::vector<const GetRecord *>> byConn;
    double first = in[0].startS, last = in[0].endS;
    std::vector<double> mbps, fb, pre, f2, rest, idles;
    s.worstMbps = in[0].mbPerS();
    for (const GetRecord &r : in) {
        byConn[r.conn].push_back(&r);
        if (r.fresh) ++s.newConnections;
        if (r.ranged) ++s.ranged;
        first = std::min(first, r.startS);
        last = std::max(last, r.endS);
        s.mb += double(r.bytes) / 1048576.0;
        mbps.push_back(r.mbPerS());
        s.worstMbps = std::min(s.worstMbps, r.mbPerS());
        s.bestMbps = std::max(s.bestMbps, r.mbPerS());
        fb.push_back(r.startTransferS);
        pre.push_back(r.pretransferS);
        s.bodyCallbackS += r.bodyCallbackS;
        s.totalGetS += r.totalS;
        if (r.totalS > 2.0) {
            f2.push_back(r.firstMbPerS());
            rest.push_back(r.restMbPerS());
        }
    }
    s.connections = byConn.size();
    for (auto &kv : byConn) {
        auto &v = kv.second;
        std::sort(v.begin(), v.end(), [](const GetRecord *a, const GetRecord *b) { return a->startS < b->startS; });
        for (size_t i = 1; i < v.size(); ++i) {
            if (v[i]->fresh) continue;  // a new connection did not rest
            const double gapStart = v[i - 1]->endS, gapEnd = v[i]->startS;
            ++s.withIdle;
            idles.push_back(std::max(0.0, gapEnd - gapStart));
            const double ready = v[i]->readyS > 0 ? std::min(gapEnd, std::max(gapStart, v[i]->readyS)) : gapStart;
            s.idleNoneS += ready - gapStart;
            s.idleReadyS += gapEnd - ready;
            s.idleProcS += std::min(v[i]->inlineProcS, std::max(0.0, ready - gapStart));
        }
    }
    s.idleMedianS = median(idles);
    for (double d : idles) s.idleWorstS = std::max(s.idleWorstS, d);
    s.splitN = f2.size();
    s.firstMedianMbps = median(f2);
    s.restMedianMbps = median(rest);
    s.medianMbps = median(mbps);
    s.firstByteMedianS = median(fb);
    s.pretransferMedianS = median(pre);
    s.wallS = last - first;
    return s;
}

// A few lines for one phase, each starting with `indent`.
inline std::string formatGetSummary(const GetSummary &s, const std::string &indent) {
    char b[600];
    std::string out;
    std::snprintf(b, sizeof b, "%sgets %zu (%.0f MB, %zu ranged) over %zu connections, %zu new; per get MB/s: median %.1f, worst %.1f, best %.1f\n", indent.c_str(), s.gets, s.mb, s.ranged,
                  s.connections, s.newConnections, s.medianMbps, s.worstMbps, s.bestMbps);
    out += b;
    std::snprintf(b, sizeof b, "%smedian seconds from start: request ready (pretransfer) %.3f, first reply byte %.3f; MB/s of the first 2 s %.1f vs the rest %.1f (median of the %zu gets longer than 2 s)\n",
                  indent.c_str(), s.pretransferMedianS, s.firstByteMedianS, s.firstMedianMbps, s.restMedianMbps, s.splitN);
    out += b;
    std::snprintf(b, sizeof b, "%sseconds inside the body callback: %.2f of %.1f get seconds (%.1f%%)\n", indent.c_str(), s.bodyCallbackS, s.totalGetS, s.totalGetS > 0 ? 100.0 * s.bodyCallbackS / s.totalGetS : 0.0);
    out += b;
    const double conn = s.connections ? s.wallS * double(s.connections) : 0.0;
    std::snprintf(b, sizeof b, "%sidle before a get (%zu of them followed another on their connection): median %.3f s, worst %.3f s\n", indent.c_str(), s.withIdle, s.idleMedianS, s.idleWorstS);
    out += b;
    std::snprintf(b, sizeof b, "%sconnection seconds idle: %.1f with work waiting, %.1f with none (of which %.1f this thread opening replies itself) (of %.1f = %.1f s x %zu connections)\n", indent.c_str(),
                  s.idleReadyS, s.idleNoneS, s.idleProcS, conn, s.wallS, s.connections);
    out += b;
    return out;
}

// One line per get, in the order they began (`zero`: the time counted from).
inline std::string formatGets(std::vector<GetRecord> v, double zero, const std::string &indent) {
    std::sort(v.begin(), v.end(), [](const GetRecord &a, const GetRecord &b) { return a.startS < b.startS; });
    std::map<uint64_t, double> lastEnd;
    std::map<uint64_t, int> number;
    std::string out = indent + "  n  conn new rng  start_s  idle_s  ready_s  inproc_s  pretrans_s  firstbyte_s  total_s  bodycb_s     MB  MB/s  first2s  rest\n";
    char b[300];
    int n = 0;
    for (const GetRecord &r : v) {
        const bool seen = lastEnd.count(r.conn) != 0;
        const double idle = seen && !r.fresh ? std::max(0.0, r.startS - lastEnd[r.conn]) : -1;
        lastEnd[r.conn] = r.endS;
        if (!number.count(r.conn)) { const int k = int(number.size()); number[r.conn] = k; }
        std::snprintf(b, sizeof b, "%s%3d  %4d  %c   %c  %7.3f  %6.3f  %7.3f  %8.3f  %9.3f  %11.3f  %7.3f  %8.3f  %5.1f  %5.1f  %7.1f  %5.1f\n", indent.c_str(), ++n, number[r.conn], r.fresh ? 'y' : '-',
                      r.ranged ? 'y' : '-', r.startS - zero, idle, r.readyS > 0 ? r.readyS - zero : -1.0, r.inlineProcS, r.pretransferS, r.startTransferS, r.totalS, r.bodyCallbackS,
                      double(r.bytes) / 1048576.0, r.mbPerS(), r.firstMbPerS(), r.restMbPerS());
        out += b;
    }
    return out;
}

}  // namespace jdspeed
