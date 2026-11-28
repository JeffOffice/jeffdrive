#include "buckettest.h"
#include <sodium/randombytes.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "partupload.h"
#include "sigv4.h"

namespace jd {

namespace {

struct Spec { const char *id; bool required; };
const Spec kSpecs[] = {{"connect", true},           {"store", true},         {"fetch", true},         {"part", true},
                       {"list", true},              {"delete", true},        {"parts_upload", false}, {"link", false},
                       {"read_after_write", false}, {"list_after_write", false}, {"suffix_range", false},
                       {"conditional_put", false},  {"clock", false},        {"missing_key", false},  {"cleanup", false}};

constexpr uint64_t kBigSize = uint64_t(10) << 20;  // two parts of 5 MiB
constexpr int kPartsBoxMs = 25000;
constexpr int64_t kClockOkSeconds = 300;

struct Outcome {
    CheckState state = CheckState::Passed;
    std::string sentence;
};
Outcome passed(const std::string &s) { return {CheckState::Passed, s}; }
Outcome failed(const std::string &s) { return {CheckState::Failed, s}; }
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
    case Problem::NotS3:
        return "The address answered with a web page, or with something that is not an S3 service. Check the address.";
    case Problem::BadAccessKey:
        return "The service does not know this access key. Check that the access key ID was copied exactly.";
    case Problem::BadSecret:
        return "The service refused the secret key. Check that it was copied exactly, with no extra spaces.";
    case Problem::NoBucket:
        return "The bucket was not found. Check the bucket name, and that the address and region are the ones for that bucket.";
    case Problem::NoListPermission:
        return "This key is not allowed to list the files in the bucket. JeffDrive needs permission to list, read, write, and delete files.";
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

uint8_t patternByte(uint64_t i) { return uint8_t(((i * 2654435761ULL) >> 13) ^ (i >> 7)); }
Bytes patternRange(uint64_t offset, size_t n) {
    Bytes b(n);
    for (size_t i = 0; i < n; ++i) b[i] = patternByte(offset + i);
    return b;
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

    // The leftovers of an earlier run that stopped half way: its files and unfinished uploads, under the test's own name only.
    void clearLeftovers() {
        auto open = store->listUnfinished("jeffdrive-test-", 1000);
        if (open.ok())
            for (const auto &u : open.value) store->abortUpload(u.key, u.uploadId);
        auto old = store->list("jeffdrive-test-", "", 1000);
        if (old.ok())
            for (const auto &k : old.value) store->remove(k);
    }

    Outcome cleanup() {
        if (written.empty()) return skipped("Nothing was written, so there was nothing to remove.");
        bool clean = true, slowOnes = false;
        for (auto it = written.rbegin(); it != written.rend(); ++it) {
            Status s = store->remove(*it);
            if (!s.ok()) { clean = false; slowOnes = slowOnes || isTimeout(s); }
        }
        auto open = store->listUnfinished(prefix, 100);
        if (open.ok()) {
            for (const auto &u : open.value) {
                Status s = store->abortUpload(u.key, u.uploadId);
                if (!s.ok()) clean = false;
            }
        } else if (startedUpload) { clean = false; slowOnes = slowOnes || isTimeout(open.status); }
        auto left = store->list(prefix, "", 5);
        auto leftUploads = store->listUnfinished(prefix, 5);
        if (!left.ok() || !left.value.empty() || (startedUpload && (!leftUploads.ok() || !leftUploads.value.empty()))) {
            clean = false;
            slowOnes = slowOnes || isTimeout(left.status) || isTimeout(leftUploads.status);
        }
        if (clean) return passed("Removed every file the test wrote.");
        if (slowOnes) return {CheckState::TooSlow, "The service was too slow to finish removing the test's files. Files whose names start with jeffdrive-test- in the bucket can be deleted by hand."};
        return failed("The test could not remove everything it wrote. Files whose names start with jeffdrive-test- in the bucket can be deleted by hand.");
    }

    Outcome partsUpload() {
        const std::string fail = "This service cannot upload a large file in parts, so large shared files will not upload. Everything else will work.";
        const std::string key = prefix + "big";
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
        size_t notPassed = 0;
        for (const CheckResult &c : rep.checks) {
            if (c.state != CheckState::Passed && c.state != CheckState::Skipped) ++notPassed;
            if (c.required && c.state != CheckState::Passed) {
                allRequired = false;
                if (c.state == CheckState::TooSlow) anySlowRequired = true;
                if (!firstBad || (firstBad->state == CheckState::TooSlow && c.state == CheckState::Failed)) firstBad = &c;
            }
        }
        rep.usable = allRequired;
        if (allRequired && notPassed == 0) rep.summary = "This bucket works with JeffDrive.";
        else if (allRequired) rep.summary = "This bucket can be used with JeffDrive, but some things will not work. The lines below say which.";
        else if (anySlowRequired && firstBad && firstBad->state == CheckState::TooSlow)
            rep.summary = "This bucket could not be fully tested in time, because the service was too slow. Try again.";
        else rep.summary = "This bucket cannot be used with JeffDrive yet. " + (firstBad ? firstBad->sentence : std::string());
        auto state = [&](const char *id) { const CheckResult *c = rep.find(id); return c ? c->state : CheckState::Skipped; };
        rep.canShareLinks = state("link") == CheckState::Passed;
        rep.canUploadInParts = state("parts_upload") == CheckState::Passed;
        rep.honorsConditionalPut = state("conditional_put") == CheckState::Passed;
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

    uint8_t rnd[6];
    randombytes_buf(rnd, sizeof rnd);
    run.prefix = "jeffdrive-test-" + hexOf(rnd, sizeof rnd) + "/";
    run.clearLeftovers();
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
        if (!run.put("late/x", patternRange(8, 10)).ok()) return skipped(noStore);
        auto got = st.list(P + "late/", "", 5);
        if (got.ok() && got.value == std::vector<std::string>{P + "late/x"}) return passed("Lists a new file right after it is stored.");
        return run.fromStatus(got.status, "This service does not always list a new file right away, so a new file can reach another computer later than it should. Everything else will work.", false);
    });
    run.check("suffix_range", false, [&] {
        const Bytes data = patternRange(9, 1000);
        if (!run.put("suffix", data).ok()) return skipped(noStore);
        auto got = st.getTail(P + "suffix", 100);
        if (got.ok() && got.value.objectSize == 1000 && got.value.bytes == Bytes(data.end() - 100, data.end())) return passed("Fetches the end of a file directly.");
        return run.fromStatus(got.status, "This service cannot fetch the end of a file directly. JeffDrive may be slower to open some files.", false);
    });
    run.check("conditional_put", false, [&] {
        run.written.push_back(P + "cond");
        Status first = st.putIfAbsent(P + "cond", Bytes{'a'});
        if (!first.ok()) return run.fromStatus(first, "This service did not accept a conditional write, so JeffDrive will look first and then write. Everything else will work.", false);
        Status second = st.putIfAbsent(P + "cond", Bytes{'b'});
        if (second.code == Status::Exists) return passed("Honors \"only if absent\" writes.");
        return run.fromStatus(second, "This service ignores \"only if absent\" writes, so two computers writing at the same moment could replace each other's files. JeffDrive will look first and then write, which is safe except in a rare race. Everything else will work.", false);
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

    // Whatever happened above, what was written is removed.
    {
        const int64_t t0 = run.steady();
        run.record("cleanup", false, t0, run.cleanup());
    }
    finish();
    return rep;
}

std::vector<std::string> reportLines(const BucketReport &r) {
    std::vector<std::string> lines;
    lines.push_back(r.summary);
    for (const CheckResult &c : r.checks) {
        const char *tag = c.state == CheckState::Passed ? "ok" : c.state == CheckState::Failed ? "FAILED"
                          : c.state == CheckState::Skipped ? "skipped" : "too slow";
        char secs[32];
        std::snprintf(secs, sizeof secs, "%.1f", double(c.ms) / 1000.0);
        lines.push_back(std::string("[") + tag + "] " + c.id + (c.required ? " (required, " : " (") + secs + " s): " + c.sentence);
    }
    return lines;
}

}  // namespace jd
