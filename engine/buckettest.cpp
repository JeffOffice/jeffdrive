#include "buckettest.h"
#include <sodium/randombytes.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include "partupload.h"
#include "portable.h"
#include "sigv4.h"

namespace jd {

namespace {

struct Spec { const char *id; bool required; };
const Spec kSpecs[] = {{"connect", true},           {"store", true},         {"fetch", true},         {"part", true},
                       {"list", true},              {"delete", true},        {"suffix_range", true},  {"record_write", true}, {"parts_upload", false},
                       {"link", false},             {"read_after_write", false}, {"list_after_write", false},
                       {"conditional_put", false},  {"clock", false},        {"missing_key", false},  {"last_modified", false},
                       {"copy_object", false},      {"versioning", false},   {"lifecycle", false},    {"cleanup", false}};

constexpr uint64_t kBigSize = uint64_t(10) << 20;  // two parts of 5 MiB
constexpr int kPartsBoxMs = 25000;
constexpr int64_t kClockOkSeconds = 300;
constexpr int64_t kLastModifiedOkSeconds = 3600;  // a file's LastModified must be this close to the service's own Date
constexpr int kListRounds = 10;                   // list-after-write is tried this many times in a row

struct Outcome {
    CheckState state = CheckState::Passed;
    std::string sentence;
};
Outcome passed(const std::string &s) { return {CheckState::Passed, s}; }
Outcome failed(const std::string &s) { return {CheckState::Failed, s}; }
Outcome note(const std::string &s) { return {CheckState::Note, s}; }
Outcome skipped(const std::string &s) { return {CheckState::Skipped, s}; }
Outcome slow(bool required) {
    return {CheckState::TooSlow, required ? "The service answered too slowly for this check to finish in time, so it is not known whether this service can be used. Try again."
                                          : "The service answered too slowly for this check to finish in time, so it is not known whether this works. Everything else will work."};
}

std::string minutesText(int64_t seconds) {
    int64_t m = (std::llabs(seconds) + 30) / 60;
    return std::to_string(m) + (m == 1 ? " minute" : " minutes");
}

std::string setupSentence(const Diagnosis &d) {
    switch (d.problem) {
    case Problem::CannotReach:
        return "Cannot reach the service. Check that the address is spelled correctly and that this computer is online.";
    case Problem::TooSlow:
        return "The service took too long to answer, so it could not be tested. Try again, and check that this computer's connection is working.";
    case Problem::Certificate:
        return "The service's security certificate could not be verified. Check the address, and that this computer's date and time are right.";
    case Problem::SecureFailed:
        return "A secure connection to the service could not be made. Check that the address is spelled right, and that this computer's date and time are right.";
    case Problem::UseHttps:
        return "The service only takes secure connections. Use an address that begins with \"https\", not \"http\".";
    case Problem::NotS3:
        return "The address answered with a web page, or with something that is not an S3 service. Check the address.";
    case Problem::BadAccessKey:
        return "The service does not know this access key. Check that the access key ID was copied exactly.";
    case Problem::BadSecret:
        return "The service refused the secret key. Check that it was copied exactly, with no extra spaces.";
    case Problem::NoBucket:
        return "The bucket was not found. Check the bucket name, and that the address and region are the ones for that bucket.";
    case Problem::NoListPermission:
        return "This key is not allowed to list the files in the bucket, or the bucket name is not right (some services answer a missing bucket this way). JeffDrive needs permission to list, read, write, and delete files.";
    case Problem::WrongRegion:
        if (!d.regionHint.empty())
            return "The region looks wrong. The service says this bucket is in the region \"" + d.regionHint + "\".";
        return "The region looks wrong for this bucket. Check the region the service shows for it.";
    case Problem::ClockOff:
        if (d.haveServiceTime)
            return "The service refused the request because this computer's clock differs from the service's clock by about " +
                   minutesText(d.serviceMinusLocal) + ". Set the date and time on this computer to the right time and try again.";
        return "The service refused the request because this computer's clock is too far from the service's clock. Set the date and time on this computer to the right time and try again.";
    case Problem::None:
        return "Reached the service and listed the bucket.";
    case Problem::Other:
        break;
    }
    if (d.httpStatus >= 300 && d.httpStatus < 400)
        return "The address sent us to another place, which JeffDrive does not follow. Check the address and the region.";
    if (d.httpStatus == 401 || d.httpStatus == 403)
        return "The service refused the request. Check the access key, the secret key, and that the key may use this bucket.";
    return "The service answered with an error. Try again in a few minutes, and check the address.";
}

constexpr size_t kLeftoverLimit = 1000;
constexpr int64_t kLeftoverAgeSeconds = 24 * 3600;
const std::string kTestName = "jeffdrive-test-";
const std::string kUploadName = "big";  // the one name the test starts an upload under, inside its run prefix

int64_t daysFromCivil(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

std::string stampOf(int64_t t) {
    std::time_t tt = std::time_t(t);
    std::tm tm{};
    utcTm(tt, tm);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d%02d%02dT%02d%02d%02dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

// The run name at the start of a key, "jeffdrive-test-<yyyymmddThhmmssZ>-<16 lowercase hex>/", and its time in
// seconds. Anything that does not match exactly is not a run of ours.
bool parseRunName(const std::string &key, std::string &name, int64_t &when) {
    const size_t stampLen = 16, hexLen = 16, total = kTestName.size() + stampLen + 1 + hexLen + 1;
    if (key.size() < total || key.compare(0, kTestName.size(), kTestName) != 0) return false;
    const char *p = key.c_str() + kTestName.size();
    auto digits = [&](size_t at, size_t n) {
        for (size_t i = 0; i < n; ++i) if (p[at + i] < '0' || p[at + i] > '9') return false;
        return true;
    };
    if (!digits(0, 8) || p[8] != 'T' || !digits(9, 6) || p[15] != 'Z' || p[16] != '-') return false;
    for (size_t i = 0; i < hexLen; ++i) {
        const char c = p[17 + i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    if (p[33] != '/') return false;
    auto num = [&](size_t at, size_t n) { int v = 0; for (size_t i = 0; i < n; ++i) v = v * 10 + (p[at + i] - '0'); return v; };
    const int y = num(0, 4), mo = num(4, 2), d = num(6, 2), h = num(9, 2), mi = num(11, 2), se = num(13, 2);
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) return false;
    when = daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se;
    name = key.substr(0, total);
    return true;
}

uint8_t patternByte(uint64_t i) { return uint8_t(((i * 2654435761ULL) >> 13) ^ (i >> 7)); }
Bytes patternRange(uint64_t offset, size_t n) {
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = patternByte(offset + i);
    return b;
}


// list-after-write: ten times, store a file, list at once, and every file stored so far must be in the list. The keys written are added to `written`.
struct ListRounds {
    enum End { Held, Lagged, NoStore, Failed } end = Held;   // Lagged: the listing answered and missed a file; Failed: a request did not
    int round = 0;
    Status status;   // the failed list request, when end is Failed
};
ListRounds listAfterWriteRounds(ObjectStore &st, const std::string &P, std::vector<std::string> &written) {
    ListRounds r;
    std::vector<std::string> want;
    for (int round = 0; round < kListRounds; ++round) {
        const std::string name = "late/x" + std::to_string(round);
        written.push_back(P + name);
        if (!st.put(P + name, patternRange(uint64_t(8 + round), 10)).ok()) { r.end = ListRounds::NoStore; return r; }
        want.push_back(P + name);
        auto got = st.list(P + "late/", "", 50);
        if (got.ok() && got.value == want) continue;
        r.round = round;
        r.status = got.status;
        r.end = got.ok() ? ListRounds::Lagged : ListRounds::Failed;
        return r;
    }
    return r;
}

struct Run {
    BucketTestOptions &o;
    std::unique_ptr<S3Store> store;
    std::function<int64_t()> steady;
    int64_t startMs = 0;
    std::string prefix;
    std::vector<std::string> written;  // keys under the test's own prefix
    bool startedUpload = false;        // an upload in parts was started, so the service must be able to list them
    BucketReport rep;
    Diagnosis diag;
    bool moreLeftovers = false;  // the bucket holds more test names than one run looks through

    int64_t elapsed() { return steady() - startMs; }
    bool outOfTime() { return elapsed() >= int64_t(o.totalSeconds) * 1000; }

    Status put(const std::string &rel, const Bytes &b) {
        written.push_back(prefix + rel);
        return store->put(prefix + rel, b);
    }

    void record(const char *id, bool required, int64_t t0, Outcome out) {
        CheckResult c;
        c.id = id;
        c.required = required;
        c.state = out.state;
        c.sentence = std::move(out.sentence);
        c.ms = int(std::max<int64_t>(0, steady() - t0));
        rep.checks.push_back(std::move(c));
    }

    template <class F>
    void check(const char *id, bool required, F body) {
        const int64_t t0 = steady();
        if (outOfTime()) {
            record(id, required, t0, {CheckState::TooSlow, "The test ran out of time before it reached this check, so it was not run."});
            return;
        }
        record(id, required, t0, body());
    }

    Outcome fromStatus(const Status &s, const std::string &failSentence, bool required) {
        if (isTimeout(s)) return slow(required);
        return failed(failSentence);
    }

    // The leftovers of an earlier run that stopped half way: its files and unfinished uploads. Only a name that is
    // exactly one of ours, and more than 24 hours older than the service's clock, is touched. At most 1,000 keys
    // are looked at per run.
    // Some services (MinIO) list an unfinished upload only when the prefix is its whole name, so the test also asks
    // for the one whole name it uses, besides the prefix.
    Result<std::vector<UnfinishedUpload>> unfinishedIn(const std::string &runPrefix, size_t limit) {
        auto byPrefix = store->listUnfinished(runPrefix, limit);
        if (!byPrefix.ok()) return byPrefix;
        auto byName = store->listUnfinished(runPrefix + kUploadName, limit);
        if (byName.ok())
            for (const auto &u : byName.value) {
                bool known = false;
                for (const auto &v : byPrefix.value) known = known || (v.key == u.key && v.uploadId == u.uploadId);
                if (!known) byPrefix.value.push_back(u);
            }
        return byPrefix;
    }

    void clearLeftovers(int64_t serviceNow) {
        size_t budget = kLeftoverLimit;
        auto old = [&](const std::string &key) {
            std::string name;
            int64_t when = 0;
            return key.compare(0, prefix.size(), prefix) != 0 && parseRunName(key, name, when) && serviceNow - when > kLeftoverAgeSeconds;
        };
        auto open = store->listUnfinished(kTestName, kLeftoverLimit);
        if (open.ok()) {
            if (open.value.size() >= kLeftoverLimit) moreLeftovers = true;
            for (const auto &u : open.value) {
                if (budget == 0) { moreLeftovers = true; break; }
                --budget;
                if (old(u.key)) store->abortUpload(u.key, u.uploadId);
            }
        }
        auto keys = store->list(kTestName, "", kLeftoverLimit);
        if (keys.ok()) {
            if (keys.value.size() >= kLeftoverLimit) moreLeftovers = true;
            for (const auto &k : keys.value) {
                if (budget == 0) { moreLeftovers = true; break; }
                --budget;
                if (old(k)) store->remove(k);
            }
            // an old run's unfinished upload, on a service that lists them only by whole name: ask run by run
            std::vector<std::string> runs;
            for (const auto &k : keys.value) {
                const size_t slash = k.find('/');
                if (slash == std::string::npos || !old(k)) continue;
                const std::string run = k.substr(0, slash + 1);
                if (std::find(runs.begin(), runs.end(), run) == runs.end()) runs.push_back(run);
            }
            for (const auto &run : runs) {
                if (budget == 0) { moreLeftovers = true; break; }
                --budget;
                auto named = store->listUnfinished(run + kUploadName, 10);
                if (named.ok())
                    for (const auto &u : named.value) store->abortUpload(u.key, u.uploadId);
            }
        }
    }

    Outcome cleanup() {
        if (written.empty()) return skipped("Nothing was written, so there was nothing to remove.");
        bool clean = true, slowOnes = false;
        for (auto it = written.rbegin(); it != written.rend(); ++it) {
            Status s = store->remove(*it);
            if (!s.ok()) { clean = false; slowOnes = slowOnes || isTimeout(s); }
        }
        auto open = unfinishedIn(prefix, 100);
        if (open.ok()) {
            for (const auto &u : open.value) {
                Status s = store->abortUpload(u.key, u.uploadId);
                if (!s.ok()) clean = false;
            }
        } else if (startedUpload) { clean = false; slowOnes = slowOnes || isTimeout(open.status); }
        auto left = store->list(prefix, "", 5);
        auto leftUploads = unfinishedIn(prefix, 5);
        if (!left.ok() || !left.value.empty() || (startedUpload && (!leftUploads.ok() || !leftUploads.value.empty()))) {
            clean = false;
            slowOnes = slowOnes || isTimeout(left.status) || isTimeout(leftUploads.status);
        }
        if (clean) return passed("Removed every file the test wrote.");
        if (slowOnes) return {CheckState::TooSlow, "The service was too slow to finish removing the test's files. Files in the bucket whose names start with jeffdrive-test- and then a date can be deleted by hand."};
        return failed("The test could not remove everything it wrote. Files in the bucket whose names start with jeffdrive-test- and then a date can be deleted by hand.");
    }

    Outcome partsUpload() {
        const std::string fail = "This service cannot upload a large file in parts, so large shared files will not upload. Everything else will work.";
        const std::string key = prefix + kUploadName;
        written.push_back(key);
        PartSource src;
        src.size = kBigSize;
        src.read = [](uint64_t offset, size_t length, Bytes &out) {
            out = patternRange(offset, length);
            return Status::good();
        };
        const int64_t t0 = steady();
        UploadHooks hooks;
        hooks.stop = [&] { return steady() - t0 > kPartsBoxMs || outOfTime(); };
        ResumeRecord rec;
        auto up = uploadInParts(*store, key, src, rec, hooks);
        startedUpload = !rec.uploadId.empty();
        auto abort = [&] { if (!rec.uploadId.empty()) store->abortUpload(key, rec.uploadId); };
        if (!up.ok()) {
            abort();
            return fromStatus(up.status, fail, false);
        }
        if (up.value == UploadEnd::Stopped) {
            abort();
            return slow(false);
        }
        auto tail = store->getRange(key, kBigSize - 16, 16);
        auto mid = store->getRange(key, 5 * (uint64_t(1) << 20) - 8, 16);
        if (isTimeout(tail.status) || isTimeout(mid.status)) return slow(false);
        if (!tail.ok() || !mid.ok() || tail.value != patternRange(kBigSize - 16, 16) ||
            mid.value != patternRange(5 * (uint64_t(1) << 20) - 8, 16))
            return failed(fail);
        return passed("Uploads large files in parts.");
    }

    Outcome link() {
        const std::string fail = "This service cannot make time-limited links, so Share Link will not be available. Everything else will work.";
        const Bytes data = patternRange(77, 300);
        if (!put("link", data).ok()) return skipped("Not checked, because the test could not store a file first.");
        auto url = store->presignGet(prefix + "link", 60);
        if (!url.ok()) return failed(fail);
        std::unique_ptr<HttpClient> plain = o.makeHttp ? o.makeHttp() : makeCurlClient();
        HttpRequest req;
        req.method = "GET";
        req.url = url.value;  // no signing headers: the link alone must be enough
        req.maxBody = 4096;
        req.connectTimeoutSec = o.s3.connectTimeoutSec;
        req.stallTimeoutSec = o.s3.stallTimeoutSec;
        req.proxyUrl = o.s3.proxyUrl;
        HttpResult res = plain->perform(req);
        if (res.error == HttpError::Timeout) return slow(false);
        if (res.error != HttpError::None || res.response.status != 200 || res.response.truncated || res.response.body != data) return failed(fail);
        return passed("Makes time-limited links.");
    }
};

}  // namespace

const CheckResult *BucketReport::find(const std::string &id) const {
    for (const CheckResult &c : checks) if (c.id == id) return &c;
    return nullptr;
}

BucketReport testBucket(BucketTestOptions options) {
    Run run{options, nullptr, options.steadyMs, 0, "", {}, false, {}, {}};
    if (!run.steady)
        run.steady = [] {
            return int64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        };
    run.startMs = run.steady();
    BucketReport &rep = run.rep;

    // Short waits and few tries, so that a line that does not answer ends the test in time.
    S3Options s3 = options.s3;
    s3.maxAttempts = std::min(s3.maxAttempts, 2);
    s3.connectTimeoutSec = std::min(s3.connectTimeoutSec, 8);
    s3.stallTimeoutSec = std::min(s3.stallTimeoutSec, 12);
    s3.baseDelayMs = std::min(s3.baseDelayMs, 100);
    s3.maxDelayMs = std::min(s3.maxDelayMs, 500);
    s3.trustConditionalPut = true;

    auto skipFrom = [&](size_t from, const std::string &why) {
        for (size_t i = from; i < sizeof kSpecs / sizeof kSpecs[0]; ++i) {
            CheckResult c;
            c.id = kSpecs[i].id;
            c.required = kSpecs[i].required;
            c.state = CheckState::Skipped;
            c.sentence = why;
            rep.checks.push_back(c);
        }
    };
    auto finish = [&] {
        rep.totalMs = int(run.steady() - run.startMs);
        bool allRequired = true, anySlowRequired = false;
        const CheckResult *firstBad = nullptr;
        size_t notPassed = 0, notes = 0;
        for (const CheckResult &c : rep.checks) {
            if (c.state == CheckState::Note) ++notes;
            else if (c.state != CheckState::Passed && c.state != CheckState::Skipped) ++notPassed;
            if (c.required && c.state != CheckState::Passed) {
                allRequired = false;
                if (c.state == CheckState::TooSlow) anySlowRequired = true;
                if (!firstBad || (firstBad->state == CheckState::TooSlow && c.state == CheckState::Failed)) firstBad = &c;
            }
        }
        rep.usable = allRequired;
        if (allRequired && notPassed == 0)
            rep.summary = notes == 0 ? "This bucket works with JeffDrive."
                          : notes == 1 ? "This bucket works with JeffDrive. One thing works differently here; the line marked [note] says what."
                                       : "This bucket works with JeffDrive. Some things work differently here; the lines marked [note] say what.";
        else if (allRequired) rep.summary = "This bucket can be used with JeffDrive, but some things will not work. The lines below say which.";
        else if (anySlowRequired && firstBad && firstBad->state == CheckState::TooSlow)
            rep.summary = "This bucket could not be fully tested in time, because the service was too slow. Try again.";
        else rep.summary = "This bucket cannot be used with JeffDrive yet. " + (firstBad ? firstBad->sentence : std::string());
        auto state = [&](const char *id) { const CheckResult *c = rep.find(id); return c ? c->state : CheckState::Skipped; };
        rep.canShareLinks = state("link") == CheckState::Passed;
        rep.canUploadInParts = state("parts_upload") == CheckState::Passed;
        rep.honorsConditionalPut = state("conditional_put") == CheckState::Passed;
        // Cleanup needs all three proven: the service's own last-changed times, a list that shows what was just written,
        // and a copy inside the bucket. Anything short of a pass (a failure, a skip, too slow) leaves it off.
        rep.cleanupAvailable = rep.usable && state("last_modified") == CheckState::Passed && state("list_after_write") == CheckState::Passed &&
                               state("copy_object") == CheckState::Passed;
    };

    // ---- connect
    {
        const int64_t t0 = run.steady();
        auto opened = S3Store::open(std::move(options.settings), options.makeHttp ? options.makeHttp() : makeCurlClient(), s3);
        Outcome out;
        if (!opened.ok()) {
            out = failed("The address, region, or bucket name cannot be used: " + opened.status.message);
        } else {
            run.store = std::move(opened.value);
            run.diag = run.store->diagnose();
            if (run.diag.haveServiceTime) {
                rep.clockKnown = true;
                rep.clockOffsetSeconds = run.diag.serviceMinusLocal;
            }
            if (run.diag.problem == Problem::None) out = passed("Reached the service and listed the bucket.");
            else if (run.diag.problem == Problem::TooSlow) out = {CheckState::TooSlow, setupSentence(run.diag)};
            else out = failed(setupSentence(run.diag));
        }
        run.record("connect", true, t0, out);
        if (out.state != CheckState::Passed) {
            skipFrom(1, "Not checked, because the connection check did not pass.");
            finish();
            return rep;
        }
    }

    const int64_t localNow = options.s3.now ? options.s3.now() : int64_t(std::time(nullptr));
    uint8_t rnd[8];
    randombytes_buf(rnd, sizeof rnd);
    run.prefix = kTestName + stampOf(localNow) + "-" + hexOf(rnd, sizeof rnd) + "/";
    run.clearLeftovers(localNow + (rep.clockKnown ? rep.clockOffsetSeconds : 0));
    const std::string noStore = "Not checked, because the test could not store a file first.";
    S3Store &st = *run.store;
    const std::string P = run.prefix;

    run.check("store", true, [&] {
        Status s = run.put("store", patternRange(1, 1024));
        if (s.ok()) return passed("Stores files.");
        return run.fromStatus(s, "This service did not accept a file we tried to store, so it cannot be used for JeffDrive.", true);
    });
    run.check("fetch", true, [&] {
        const Bytes data = patternRange(2, 2000);
        if (!run.put("fetch", data).ok()) return skipped(noStore);
        auto got = st.get(P + "fetch");
        if (got.ok() && got.value == data) return passed("Fetches files.");
        return run.fromStatus(got.status, "This service did not let us fetch a file we had stored, or gave back different bytes, so it cannot be used for JeffDrive.", true);
    });
    run.check("part", true, [&] {
        const Bytes data = patternRange(3, 4096);
        if (!run.put("part", data).ok()) return skipped(noStore);
        auto got = st.getRange(P + "part", 1000, 100);
        if (got.ok() && got.value == Bytes(data.begin() + 1000, data.begin() + 1100)) return passed("Fetches part of a file.");
        return run.fromStatus(got.status, "This service cannot fetch part of a file, so it cannot be used for JeffDrive.", true);
    });
    run.check("list", true, [&] {
        for (const char *n : {"a", "b", "c"})
            if (!run.put(std::string("list/") + n, patternRange(4, 10)).ok()) return skipped(noStore);
        auto all = st.list(P + "list/", "", 10);
        auto after = st.list(P + "list/", P + "list/a", 1);
        const std::vector<std::string> want = {P + "list/a", P + "list/b", P + "list/c"};
        if (all.ok() && after.ok() && all.value == want && after.value == std::vector<std::string>{P + "list/b"}) return passed("Lists files by name.");
        return run.fromStatus(all.ok() ? after.status : all.status, "This service cannot list files by name, so it cannot be used for JeffDrive.", true);
    });
    run.check("delete", true, [&] {
        if (!run.put("delete", patternRange(5, 10)).ok()) return skipped(noStore);
        Status r = st.remove(P + "delete");
        auto left = st.list(P + "delete", "", 5);
        if (r.ok() && left.ok() && left.value.empty()) return passed("Deletes files.");
        return run.fromStatus(r.ok() ? left.status : r, "This service did not delete a file we asked it to delete, so it cannot be used for JeffDrive.", true);
    });
    run.check("suffix_range", true, [&] {
        const Bytes data = patternRange(9, 1000);
        if (!run.put("suffix", data).ok()) return skipped(noStore);
        auto got = st.getTail(P + "suffix", 100);
        if (got.ok() && got.value.objectSize == 1000 && got.value.bytes == Bytes(data.end() - 100, data.end())) return passed("Fetches the end of a file.");
        return run.fromStatus(got.status, "This service cannot fetch the end of a file, so it cannot be used for JeffDrive.", true);
    });
    run.check("record_write", true, [&] {
        // The write sync uses for a computer's record of changes: stored only if absent, then read back.
        const Bytes record = patternRange(11, 300);
        run.written.push_back(P + "record");
        Status s = st.putIfAbsent(P + "record", record);
        if (!s.ok()) return run.fromStatus(s, "This service did not accept the kind of write JeffDrive uses to save each computer's record of changes, so it cannot be used for JeffDrive.", true);
        auto got = st.get(P + "record");
        if (got.ok() && got.value == record) return passed("Saves a computer's record of changes and reads it back.");
        return run.fromStatus(got.status, "This service did not give back a computer's record of changes the way it was saved, so it cannot be used for JeffDrive.", true);
    });
    run.check("parts_upload", false, [&] { return run.partsUpload(); });
    run.check("link", false, [&] { return run.link(); });
    run.check("read_after_write", false, [&] {
        const Bytes second = patternRange(7, 500);
        if (!run.put("raw", patternRange(6, 400)).ok() || !run.put("raw", second).ok()) return skipped(noStore);
        auto got = st.get(P + "raw");
        if (got.ok() && got.value == second) return passed("Shows a file's new contents right after it changes.");
        return run.fromStatus(got.status, "This service may show old data right after a file changes, so a change on one computer can reach another computer later than it should. Everything else will work.", false);
    });
    run.check("list_after_write", false, [&] {
        const ListRounds lr = listAfterWriteRounds(st, P, run.written);
        if (lr.end == ListRounds::Held) return passed("Lists a new file right after it is stored, " + std::to_string(kListRounds) + " times in a row.");
        if (lr.end == ListRounds::NoStore) return skipped(noStore);
        return run.fromStatus(lr.status, "This service does not always list a new file right away (it missed one in round " + std::to_string(lr.round + 1) +
                              " of " + std::to_string(kListRounds) + "), so a new file can reach another computer later than it should, and JeffDrive's cleanup will not run on this bucket. Everything else will work.", false);
    });
    run.check("conditional_put", false, [&] {
        run.written.push_back(P + "cond");
        Status first = st.putIfAbsent(P + "cond", Bytes{'a'});
        if (!first.ok()) return run.fromStatus(first, "This service did not accept a conditional write, so it is not known how it answers them. JeffDrive does not depend on them for its own records. If saving records works above, sync works too.", false);
        if (st.conditionalRefused()) {
            rep.conditionalPut = ConditionalPut::Refused;
            return note("This service refuses \"only if absent\" writes, so JeffDrive checks for a file first and then writes it. Nothing is lost and sync works.");
        }
        Status second = st.putIfAbsent(P + "cond", Bytes{'b'});
        if (second.code == Status::Exists) { rep.conditionalPut = ConditionalPut::Honored; return passed("Honors \"only if absent\" writes."); }
        if (second.ok()) rep.conditionalPut = ConditionalPut::Ignored;
        if (second.ok()) return note("This service ignores \"only if absent\" writes, so JeffDrive does not rely on them. Nothing is lost and sync works.");
        return run.fromStatus(second, "This service gave an odd answer to a second \"only if absent\" write, so it is not known how it handles them. If saving records works above, sync works too.", false);
    });
    run.check("clock", false, [&] {
        if (!rep.clockKnown) return skipped("The service did not tell us the time, so the two clocks were not compared.");
        const int64_t d = rep.clockOffsetSeconds;
        if (std::llabs(d) <= kClockOkSeconds) return passed("This computer's clock agrees with the service's clock.");
        return failed("The service's clock is " + minutesText(d) + (d > 0 ? " ahead of" : " behind") +
                      " this computer's clock. The service refuses requests when the difference passes about 15 minutes, so set the date and time on this computer to the right time. Everything else will work for now.");
    });
    run.check("missing_key", false, [&] {
        auto got = st.get(P + "missing");
        if (got.status.code == Status::NotFound) { rep.missingKeyAnswer = "404"; return passed("A file that is not there is reported as not found."); }
        if (got.status.code == Status::AccessRefused) {
            rep.missingKeyAnswer = "403";
            return passed("This service says \"not allowed\" instead of \"not found\" for a file that is not there. JeffDrive copes with this, and nothing stops working.");
        }
        return run.fromStatus(got.status, "This service gave an odd answer for a file that is not there. Everything else will work, but some sync problems could be harder to tell apart.", false);
    });

    run.check("last_modified", false, [&] {
        const std::string fail = "This service does not give each file a last-changed time within an hour of its own clock, so JeffDrive cannot tell how old files are, and its cleanup will not run on this bucket. Everything else will work.";
        for (const char *n : {"lm/a", "lm/b"})
            if (!run.put(n, patternRange(20, 10)).ok()) return skipped(noStore);
        auto got = st.listTimed(P + "lm/", "", 10);
        if (!got.ok()) return run.fromStatus(got.status, fail, false);
        if (got.value.size() != 2) return failed(fail);
        for (const ListedObject &o : got.value)
            if (o.modified == kNoTime) return failed("This service does not say when a file was last changed, so JeffDrive cannot tell how old files are, and its cleanup will not run on this bucket. Everything else will work.");
        auto now = st.serviceTime();
        if (!now.ok()) return skipped("The service did not give its own time, so the last-changed times could not be compared with it. JeffDrive's cleanup will not run on this bucket.");
        for (const ListedObject &o : got.value)
            if (std::llabs(o.modified - now.value) > kLastModifiedOkSeconds) return failed(fail);
        return passed("Gives each file a last-changed time that agrees with the service's clock.");
    });
    run.check("copy_object", false, [&] {
        const std::string fail = "This service cannot copy a file inside the bucket, so JeffDrive's cleanup will not run on this bucket. Everything else will work.";
        const Bytes data = patternRange(21, 700);
        if (!run.put("copy-src", data).ok()) return skipped(noStore);
        run.written.push_back(P + "copy-dst");
        Status c = st.copy(P + "copy-src", P + "copy-dst");
        if (!c.ok()) return run.fromStatus(c, fail, false);
        auto dst = st.get(P + "copy-dst");
        auto src = st.get(P + "copy-src");
        if (dst.ok() && src.ok() && dst.value == data && src.value == data) return passed("Copies a file inside the bucket.");
        return run.fromStatus(dst.ok() ? src.status : dst.status, fail, false);
    });
    run.check("versioning", false, [&] {
        // Only asked, never changed. Object lock needs versioning on, so this one question covers both.
        auto v = st.getVersioning();
        if (isTimeout(v.status)) return slow(false);
        if (!v.ok()) return skipped("Could not check whether this bucket keeps old copies of deleted files. If it does, JeffDrive's cleanup will not free space here.");
        if (v.value == Versioning::Off) return passed("This bucket does not keep old copies of deleted files (versioning is off).");
        rep.keepsDeletedFiles = true;
        if (v.value == Versioning::Enabled) return note("This bucket keeps every deleted file (versioning is on). JeffDrive's cleanup will not free space here.");
        return note("Versioning is paused on this bucket, but it still keeps the files it saved while it was on. JeffDrive's cleanup will not free the space those take.");
    });
    run.check("lifecycle", false, [&] {
        auto l = st.getLifecycle();
        if (isTimeout(l.status)) return slow(false);
        if (!l.ok()) return skipped("Could not check whether this bucket has a rule that deletes files by age. If it does, JeffDrive cannot protect them from that rule.");
        if (l.value.expires) {
            rep.deletesByAge = true;
            return note("This bucket deletes files by age by itself. JeffDrive cannot protect them from that rule.");
        }
        if (l.value.hasRules) return passed("This bucket has lifecycle rules, but none of them deletes files by age.");
        return passed("This bucket has no rule that deletes files by age.");
    });

    // Whatever happened above, what was written is removed.
    {
        const int64_t t0 = run.steady();
        Outcome out = run.cleanup();
        if (run.moreLeftovers)
            out.sentence += " The bucket holds more than 1,000 files whose names start with jeffdrive-test-, so older leftovers past the first 1,000 were not looked at.";
        run.record("cleanup", false, t0, out);
    }
    finish();
    return rep;
}

ListProbe probeListAfterWrite(ObjectStore &store, int64_t nowSeconds) {
    uint8_t rnd[8];
    randombytes_buf(rnd, sizeof rnd);
    const std::string P = kTestName + stampOf(nowSeconds) + "-" + hexOf(rnd, sizeof rnd) + "/";
    std::vector<std::string> written;
    const ListRounds lr = listAfterWriteRounds(store, P, written);
    for (auto it = written.rbegin(); it != written.rend(); ++it) (void)store.remove(*it);
    switch (lr.end) {
    case ListRounds::Held: return ListProbe::Proven;
    case ListRounds::Lagged: return ListProbe::NotProven;
    default: return ListProbe::Unknown;
    }
}

std::vector<std::string> reportLines(const BucketReport &r) {
    std::vector<std::string> lines;
    lines.push_back(r.summary);
    for (const CheckResult &c : r.checks) {
        const char *tag = c.state == CheckState::Passed ? "ok" : c.state == CheckState::Failed ? "FAILED"
                          : c.state == CheckState::Skipped ? "skipped" : c.state == CheckState::Note ? "note" : "too slow";
        char secs[32];
        std::snprintf(secs, sizeof secs, "%.1f", double(c.ms) / 1000.0);
        lines.push_back(std::string("[") + tag + "] " + c.id + (c.required ? " (required, " : " (") + secs + " s): " + c.sentence);
    }
    return lines;
}

}  // namespace jd
