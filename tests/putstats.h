// Per-put records of drivebucket --speed and the arithmetic of their summary (no network, no clock here:
// the records carry their own times, so the summary can be tested with made-up ones).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace jdspeed {

struct PutRecord {
    std::string key;
    uint64_t conn = 0;          // the connection (libcurl's id, else the handle) the put went over
    bool fresh = false;         // it opened a new connection
    double readyS = 0;          // when its bytes were ready to send (0: unknown, taken as ready when the connection came free)
    double callS = 0;           // when the store's put was called (0: unknown)
    double startS = 0, endS = 0;  // around the network call
    double connectS = 0, pretransferS = 0, startTransferS = 0, totalS = 0, firstReadS = -1;
    uint64_t bytes = 0;
    double mbPerS() const { return totalS > 0 ? double(bytes) / 1048576.0 / totalS : 0.0; }
};

struct PutSummary {
    size_t puts = 0, connections = 0, newConnections = 0;
    size_t withIdle = 0;  // puts that followed another on their connection: the ones an idle time exists for
    double idleMedianS = 0, idleWorstS = 0;
    size_t quickN = 0, slowN = 0, longN = 0;  // idle under the threshold, at or over it, and at or over longIdleS
    double quickMbps = 0, slowMbps = 0, longMbps = 0;  // medians
    double firstReadMedianS = 0, pretransferMedianS = 0, startTransferMedianS = 0, callToStartMedianS = 0;
    double idleReadyS = 0, idleNoPackS = 0;  // connection seconds idle with a pack ready, and with none
    double wallS = 0;                        // first start to last end
    double medianMbps = 0;
    double mb = 0;
};

inline double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

// `quickIdleS`: puts that began after less idle than this count as quick. `longIdleS`: about where a resting
// connection's congestion window is reset (a retransmission timeout, 0.2 s at the least).
inline PutSummary summarize(const std::vector<PutRecord> &in, double quickIdleS = 0.05, double longIdleS = 0.2) {
    PutSummary s;
    s.puts = in.size();
    if (in.empty()) return s;
    std::map<uint64_t, std::vector<const PutRecord *>> byConn;
    double first = in[0].startS, last = in[0].endS;
    std::vector<double> firstRead, pre, startT, callStart, mbps, idles, quick, slow, lng;
    for (const PutRecord &r : in) {
        byConn[r.conn].push_back(&r);
        if (r.fresh) ++s.newConnections;
        first = std::min(first, r.startS);
        last = std::max(last, r.endS);
        s.mb += double(r.bytes) / 1048576.0;
        if (r.firstReadS >= 0) firstRead.push_back(r.firstReadS);
        pre.push_back(r.pretransferS);
        startT.push_back(r.startTransferS);
        if (r.callS > 0) callStart.push_back(r.startS - r.callS);
        mbps.push_back(r.mbPerS());
    }
    s.connections = byConn.size();
    for (auto &kv : byConn) {
        auto &v = kv.second;
        std::sort(v.begin(), v.end(), [](const PutRecord *a, const PutRecord *b) { return a->startS < b->startS; });
        for (size_t i = 1; i < v.size(); ++i) {
            const double gapStart = v[i - 1]->endS, gapEnd = v[i]->startS;
            if (v[i]->fresh) continue;  // a new connection did not rest
            const double idle = std::max(0.0, gapEnd - gapStart);
            idles.push_back(idle);
            // Idle with the pack ready from the moment it was ready (or, unknown, from the start of the gap).
            const double ready = v[i]->readyS > 0 ? std::min(gapEnd, std::max(gapStart, v[i]->readyS)) : gapStart;
            s.idleNoPackS += ready - gapStart;
            s.idleReadyS += gapEnd - ready;
            const double rate = v[i]->mbPerS();
            (idle < quickIdleS ? quick : slow).push_back(rate);
            if (idle >= longIdleS) lng.push_back(rate);
        }
    }
    s.withIdle = idles.size();
    s.idleMedianS = median(idles);
    for (double d : idles) s.idleWorstS = std::max(s.idleWorstS, d);
    s.quickN = quick.size();
    s.slowN = slow.size();
    s.longN = lng.size();
    s.quickMbps = median(quick);
    s.slowMbps = median(slow);
    s.longMbps = median(lng);
    s.firstReadMedianS = median(firstRead);
    s.pretransferMedianS = median(pre);
    s.startTransferMedianS = median(startT);
    s.callToStartMedianS = median(callStart);
    s.medianMbps = median(mbps);
    s.wallS = last - first;
    return s;
}

// A few lines for one phase, each starting with `indent`.
inline std::string formatSummary(const PutSummary &s, const std::string &indent, double quickIdleS = 0.05, double longIdleS = 0.2) {
    char b[600];
    std::string out;
    std::snprintf(b, sizeof b, "%sputs %zu (%.0f MB) over %zu connections, %zu new; median %.1f MB/s per put; idle before a put (%zu of them): median %.3f s, worst %.3f s\n", indent.c_str(), s.puts, s.mb,
                  s.connections, s.newConnections, s.medianMbps, s.withIdle, s.idleMedianS, s.idleWorstS);
    out += b;
    std::snprintf(b, sizeof b, "%sper-put MB/s by idle before it: under %.0f ms %.1f (%zu puts), %.0f ms or more %.1f (%zu puts), %.0f ms or more %.1f (%zu puts)\n", indent.c_str(), quickIdleS * 1000,
                  s.quickMbps, s.quickN, quickIdleS * 1000, s.slowMbps, s.slowN, longIdleS * 1000, s.longMbps, s.longN);
    out += b;
    std::snprintf(b, sizeof b, "%smedian seconds from start: first body byte asked for %.3f, request ready (pretransfer) %.3f, first reply byte %.3f; store call to start %.3f\n", indent.c_str(),
                  s.firstReadMedianS, s.pretransferMedianS, s.startTransferMedianS, s.callToStartMedianS);
    out += b;
    const double conn = s.connections ? s.wallS * double(s.connections) : 0.0;
    std::snprintf(b, sizeof b, "%sconnection seconds idle: %.1f with a pack ready, %.1f with none ready (of %.1f = %.1f s x %zu connections)\n", indent.c_str(), s.idleReadyS, s.idleNoPackS, conn,
                  s.wallS, s.connections);
    out += b;
    return out;
}

// One line per put, in the order they began (`zero`: the time counted from).
inline std::string formatPuts(std::vector<PutRecord> v, double zero, const std::string &indent) {
    std::sort(v.begin(), v.end(), [](const PutRecord &a, const PutRecord &b) { return a.startS < b.startS; });
    std::map<uint64_t, double> lastEnd;
    std::map<uint64_t, int> number;
    std::string out = indent + "  n  conn new  start_s  idle_s  ready_s  call>start_s  connect_s  pretrans_s  firstread_s  firstbyte_s  total_s     MB  MB/s\n";
    char b[300];
    int n = 0;
    for (const PutRecord &r : v) {
        const bool seen = lastEnd.count(r.conn) != 0;
        const double idle = seen && !r.fresh ? std::max(0.0, r.startS - lastEnd[r.conn]) : -1;
        lastEnd[r.conn] = r.endS;
        if (!number.count(r.conn)) { const int k = int(number.size()); number[r.conn] = k; }
        std::snprintf(b, sizeof b, "%s%3d  %4d  %c  %7.3f  %6.3f  %7.3f  %12.3f  %9.3f  %10.3f  %11.3f  %11.3f  %7.3f  %5.1f  %5.1f\n", indent.c_str(), ++n, number[r.conn], r.fresh ? 'y' : '-',
                      r.startS - zero, idle, r.readyS > 0 ? r.readyS - zero : -1.0, r.callS > 0 ? r.startS - r.callS : -1.0, r.connectS, r.pretransferS, r.firstReadS, r.startTransferS, r.totalS,
                      double(r.bytes) / 1048576.0, r.mbPerS());
        out += b;
    }
    return out;
}

}  // namespace jdspeed
