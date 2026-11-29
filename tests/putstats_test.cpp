// The summary arithmetic of the speed tool's per-put records, from made-up records (no clock, no network).
#include "check.h"
#include "putstats.h"

using namespace jdspeed;

namespace {

const uint64_t kMb16 = 16ull << 20;

PutRecord rec(uint64_t conn, bool fresh, double start, double end, double total, double ready = 0, double call = 0, double firstRead = -1, double pre = 0.125) {
    PutRecord r;
    r.conn = conn;
    r.fresh = fresh;
    r.startS = start;
    r.endS = end;
    r.totalS = total;
    r.readyS = ready;
    r.callS = call;
    r.firstReadS = firstRead;
    r.pretransferS = pre;
    r.startTransferS = 1;
    r.bytes = kMb16;
    return r;
}

}  // namespace

TEST(putstats_idle_speed_and_lost_seconds_from_made_up_records) {
    std::vector<PutRecord> v;
    v.push_back(rec(1, true, 0, 2, 2, 0, 0, 0.5, 0.5));
    v.push_back(rec(1, false, 2.25, 4.25, 2, 1, 2.125, 0.25));      // gap 2..2.25, ready at 1: all of it with a pack ready
    v.push_back(rec(1, false, 4.5, 6.5, 2, 4.375, 4.25, 0.25));     // gap 4.25..4.5, ready halfway
    v.push_back(rec(2, true, 0.5, 2.5, 2, 0, 0, 0.5, 0.5));
    v.push_back(rec(2, false, 2.5, 4.5, 1));                         // no gap, ready unknown
    v.push_back(rec(2, false, 6, 8, 2, 7, 0, 0.25));                 // gap 4.5..6, ready at 7: after the gap, none ready
    const PutSummary s = summarize(v);
    CHECK_EQ(s.puts, size_t(6));
    CHECK_EQ(s.connections, size_t(2));
    CHECK_EQ(s.newConnections, size_t(2));
    CHECK_EQ(s.withIdle, size_t(4));
    CHECK_EQ(s.idleMedianS, 0.25);
    CHECK_EQ(s.idleWorstS, 1.5);
    CHECK_EQ(s.quickN, size_t(1));
    CHECK_EQ(s.quickMbps, 16.0);
    CHECK_EQ(s.slowN, size_t(3));
    CHECK_EQ(s.slowMbps, 8.0);
    CHECK_EQ(s.longN, size_t(3));
    CHECK_EQ(s.idleReadyS, 0.375);
    CHECK_EQ(s.idleNoPackS, 1.625);
    CHECK_EQ(s.idleReadyS + s.idleNoPackS, 2.0);  // the four gaps: 0.25 + 0.25 + 0 + 1.5
    CHECK_EQ(s.wallS, 8.0);
    CHECK_EQ(s.medianMbps, 8.0);
    CHECK_EQ(s.mb, 96.0);
    CHECK_EQ(s.firstReadMedianS, 0.25);
    CHECK_EQ(s.pretransferMedianS, 0.125);
    CHECK_EQ(s.startTransferMedianS, 1.0);
    CHECK_EQ(s.callToStartMedianS, 0.1875);  // 0.125 and 0.25 (the others did not say)
}

TEST(putstats_a_put_on_a_new_connection_has_no_idle_and_the_threshold_moves_the_split) {
    std::vector<PutRecord> v;
    v.push_back(rec(7, true, 0, 1, 1));
    v.push_back(rec(7, true, 5, 6, 1));      // the connection was replaced: it did not rest
    v.push_back(rec(7, false, 6.125, 7, 1));  // 0.125 idle
    PutSummary s = summarize(v);
    CHECK_EQ(s.withIdle, size_t(1));
    CHECK_EQ(s.newConnections, size_t(2));
    CHECK_EQ(s.slowN, size_t(1));
    CHECK_EQ(s.quickN, size_t(0));
    s = summarize(v, 0.25);
    CHECK_EQ(s.quickN, size_t(1));
    CHECK_EQ(s.slowN, size_t(0));
}

TEST(putstats_no_records_and_the_printed_lines) {
    CHECK_EQ(summarize({}).puts, size_t(0));
    std::vector<PutRecord> v;
    v.push_back(rec(1, true, 0, 2, 2));
    v.push_back(rec(1, false, 2.5, 4.5, 2, 2));
    const std::string text = formatSummary(summarize(v), "  ");
    size_t lines = 0;
    for (char c : text) lines += c == '\n';
    CHECK_EQ(lines, size_t(4));
    CHECK(text.find("puts 2 (32 MB) over 1 connections, 1 new") != std::string::npos);
    const std::string each = formatPuts(v, 0, "");
    lines = 0;
    for (char c : each) lines += c == '\n';
    CHECK_EQ(lines, size_t(3));  // a header and one line per put
}
