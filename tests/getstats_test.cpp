// The summary arithmetic of the speed tool's per-get records, from made-up records (no clock, no network).
#include "check.h"
#include "getstats.h"

using namespace jdspeed;

namespace {

const uint64_t kMb16 = 16ull << 20;

GetRecord rec(uint64_t conn, bool fresh, double start, double end, double total, double ready = 0, double inlineProc = 0, bool ranged = true, double firstByte = 0.5) {
    GetRecord r;
    r.conn = conn;
    r.fresh = fresh;
    r.ranged = ranged;
    r.startS = start;
    r.endS = end;
    r.totalS = total;
    r.readyS = ready;
    r.inlineProcS = inlineProc;
    r.pretransferS = 0.125;
    r.startTransferS = firstByte;
    r.bodyCallbackS = 0.25;
    r.bytes = kMb16;
    r.bytesFirst2S = 4ull << 20;  // 2 MB/s over the first 2 s
    return r;
}

}  // namespace

TEST(getstats_speed_idle_and_callback_seconds_from_made_up_records) {
    std::vector<GetRecord> v;
    v.push_back(rec(1, true, 0, 4, 4));
    v.push_back(rec(1, false, 4.5, 8.5, 4, 4.25));      // gap 4..4.5: none ready for 0.25 of it (0.125 of that opening a reply), then work waiting for 0.25
    v.push_back(rec(1, false, 9, 11, 2, 0, 0, false));  // gap 8.5..9, ready unknown: taken as ready from the start of the gap, all of it work waiting
    v.push_back(rec(2, true, 0, 8, 8, 0, 0, true, 1));
    v.push_back(rec(2, false, 8.25, 9.25, 1, 8, 0.5));  // gap 8..8.25, ready at 8: all of it with work waiting
    v[1].inlineProcS = 0.125;
    const GetSummary s = summarizeGets(v);
    CHECK_EQ(s.gets, size_t(5));
    CHECK_EQ(s.connections, size_t(2));
    CHECK_EQ(s.newConnections, size_t(2));
    CHECK_EQ(s.ranged, size_t(4));
    CHECK_EQ(s.withIdle, size_t(3));
    CHECK_EQ(s.idleNoneS, 0.25);
    CHECK_EQ(s.idleReadyS, 0.25 + 0.5 + 0.25);
    CHECK_EQ(s.idleProcS, 0.125);
    CHECK_EQ(s.idleMedianS, 0.5);  // the three gaps: 0.5, 0.5, 0.25
    CHECK_EQ(s.idleWorstS, 0.5);
    CHECK_EQ(s.wallS, 11.0);
    CHECK_EQ(s.mb, 80.0);
    CHECK_EQ(s.medianMbps, 4.0);  // 4, 4, 8, 2, 16
    CHECK_EQ(s.worstMbps, 2.0);
    CHECK_EQ(s.bestMbps, 16.0);
    CHECK_EQ(s.firstByteMedianS, 0.5);
    CHECK_EQ(s.pretransferMedianS, 0.125);
    CHECK_EQ(s.bodyCallbackS, 1.25);
    CHECK_EQ(s.totalGetS, 19.0);
    CHECK_EQ(s.splitN, size_t(3));  // the gets over 2 s long: 4, 4, 8 (the 2 s one is not over)
    CHECK_EQ(s.firstMedianMbps, 2.0);
    CHECK_EQ(s.restMedianMbps, 6.0);  // 12 MB after the first 2 s: over 2 s = 6, over 2 s = 6, over 6 s = 2
}

TEST(getstats_a_get_on_a_new_connection_has_no_idle_and_a_short_get_has_no_split) {
    std::vector<GetRecord> v;
    v.push_back(rec(7, true, 0, 1, 1));
    v.push_back(rec(7, true, 5, 6, 1));
    const GetSummary s = summarizeGets(v);
    CHECK_EQ(s.withIdle, size_t(0));
    CHECK_EQ(s.newConnections, size_t(2));
    CHECK_EQ(s.splitN, size_t(0));
    CHECK_EQ(v[0].firstMbPerS(), -1.0);
    CHECK_EQ(summarizeGets({}).gets, size_t(0));
}

TEST(getstats_the_printed_lines) {
    std::vector<GetRecord> v;
    v.push_back(rec(1, true, 0, 4, 4));
    v.push_back(rec(1, false, 4.5, 8.5, 4, 4.25));
    const std::string text = formatGetSummary(summarizeGets(v), "  ");
    size_t lines = 0;
    for (char c : text) lines += c == '\n';
    CHECK_EQ(lines, size_t(5));
    CHECK(text.find("gets 2 (32 MB, 2 ranged) over 1 connections, 1 new") != std::string::npos);
    const std::string each = formatGets(v, 0, "");
    lines = 0;
    for (char c : each) lines += c == '\n';
    CHECK_EQ(lines, size_t(3));
}
