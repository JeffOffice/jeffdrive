#include "bucketcheck.h"
#include "bucketcheck_hooks.h"

#include "buckettest.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QRegularExpression>
#include <chrono>

#include <algorithm>
#include <mutex>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::BucketCheck", text); }

// The checks in the order the engine runs them (engine/buckettest.cpp), and the first name each one's requests carry.
struct Step { const char *id; const char *marker; };
const Step kSteps[] = {{"connect", nullptr}, {"store", "store"}, {"fetch", "fetch"}, {"part", "part"}, {"list", "list/"},
                       {"delete", "delete"}, {"suffix_range", "suffix"}, {"record_write", "record"}, {"parts_upload", "big"},
                       {"link", "link"}, {"read_after_write", "raw"}, {"list_after_write", "late/"}, {"conditional_put", "cond"},
                       {"clock", nullptr}, {"missing_key", "missing"}, {"last_modified", "lm/"}, {"copy_object", "copy-"},
                       {"versioning", nullptr}, {"lifecycle", nullptr}, {"cleanup", nullptr}};
constexpr int kStepCount = int(sizeof kSteps / sizeof kSteps[0]);
constexpr int kLastMarked = 16;   // "copy_object": the last check whose requests carry a name of their own

// What the requests seen so far say about the run, shared between the client that watches them and the caller.
struct Watch {
    std::mutex m;
    std::string runName;      // "jeffdrive-test-<stamp>-<hex>/"
    int step = 0;             // the highest check seen starting
    int firstWriteStatus = 0; // the answer to the first file the test stored
    std::function<void(int, int)> progress;
    const std::atomic<bool> *cancelled = nullptr;
};

class WatchingClient : public HttpClient {
public:
    WatchingClient(std::unique_ptr<HttpClient> inner, std::shared_ptr<Watch> w) : m_inner(std::move(inner)), m_w(std::move(w)) {}
    HttpResult perform(const HttpRequest &req) override
    {
        notice(req);
        if (m_w->cancelled && m_w->cancelled->load()) {
            HttpResult r;
            r.error = HttpError::Other;
            r.message = "cancelled";
            return r;
        }
        HttpResult res = m_inner->perform(req);
        if (res.error == HttpError::None && req.method == "PUT" && isFirstWrite(req)) {
            std::lock_guard<std::mutex> lock(m_w->m);
            if (m_w->firstWriteStatus == 0) m_w->firstWriteStatus = res.response.status;
        }
        return res;
    }
    bool downloadLimited() const override { return m_inner->downloadLimited(); }
    bool uploadLimited() const override { return m_inner->uploadLimited(); }

private:
    // The part of the key after the run's name, "" when the request has none.
    static std::string relative(const std::string &url, std::string *run)
    {
        static const QRegularExpression re(QStringLiteral("jeffdrive-test-[0-9]{8}T[0-9]{6}Z-[0-9a-f]{16}(?:/|%2F)"));
        const QString u = QString::fromStdString(url);
        const QRegularExpressionMatch m = re.match(u);
        if (!m.hasMatch()) return {};
        if (run) {
            QString name = m.captured(0);
            name.chop(name.endsWith(QLatin1Char('/')) ? 1 : 3);
            *run = (name + QLatin1Char('/')).toStdString();
        }
        QString rest = u.mid(int(m.capturedEnd(0)));
        const int q = int(rest.indexOf(QLatin1Char('?')));
        if (q >= 0) rest = rest.left(q);
        const int amp = int(rest.indexOf(QLatin1Char('&')));
        if (amp >= 0) rest = rest.left(amp);
        rest.replace(QStringLiteral("%2F"), QStringLiteral("/"));
        return rest.toStdString();
    }
    static bool isFirstWrite(const HttpRequest &req)
    {
        const std::string rel = relative(req.url, nullptr);
        return rel.compare(0, 5, "store") == 0;
    }
    void notice(const HttpRequest &req)
    {
        std::string run;
        const std::string rel = relative(req.url, &run);
        if (run.empty()) return;
        int idx = 0;
        for (int i = 1; i < kStepCount && idx == 0; ++i)
            if (kSteps[i].marker && rel.compare(0, std::char_traits<char>::length(kSteps[i].marker), kSteps[i].marker) == 0) idx = i;
        int report = -1;
        {
            std::lock_guard<std::mutex> lock(m_w->m);
            m_w->runName = run;
            // The clean-up is the removals that come after the last check that has a name of its own (the checks remove files too:
            // "delete" removes its own).
            if (req.method == "DELETE" && !rel.empty() && m_w->step >= kLastMarked) idx = kStepCount - 1;
            if (idx > m_w->step) {
                m_w->step = idx;
                report = idx;
            }
        }
        if (report >= 0 && m_w->progress) m_w->progress(report, kStepCount);
    }
    std::unique_ptr<HttpClient> m_inner;
    std::shared_ptr<Watch> m_w;
};

S3Settings s3SettingsFor(const BucketRequest &r)
{
    S3Settings s;
    s.endpoint = r.settings.endpoint.toStdString();
    s.region = r.settings.region.toStdString();
    s.bucket = r.settings.bucket.toStdString();
    s.keyPrefix = r.prefix.toStdString();
    s.pathStyle = r.settings.pathStyle;
    s.allowInsecure = r.settings.allowInsecure;
    s.accessKeyId = SecretText(r.settings.accessKey.toStdString());
    s.secretKey = SecretText(r.settings.secretKey.toStdString());
    return s;
}

// What a run may have left (cancelled, ended in an error, or unable to remove its own files): its own files and its unfinished
// upload, found by the run's name. Says whether the bucket is clean now: false when anything could not be asked or removed.
// `cancelledAtStart`: the person had already cancelled, so the pauses between tries are short; otherwise a cancel ends them.
bool sweep(const BucketRequest &request, const BucketHooks &hooks, const std::string &runName, const std::atomic<bool> &cancelled, bool cancelledAtStart)
{
    if (runName.empty()) return true;   // the run never wrote anything under a name
    S3Options s3 = hooks.s3;
    s3.maxAttempts = std::min(s3.maxAttempts, 3);
    if (!s3.sleep) {
        s3.sleep = [&cancelled, cancelledAtStart](int ms) {
            if (cancelledAtStart) ms = std::min(ms, 200);
            for (int waited = 0; waited < ms && (cancelledAtStart || !cancelled.load()); waited += 20) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        };
    }
    auto opened = S3Store::open(s3SettingsFor(request), hooks.makeHttp ? hooks.makeHttp() : makeCurlClient(), s3);
    if (!opened.ok()) return false;
    S3Store &store = *opened.value;
    bool clean = false;
    for (int round = 0; round < 3 && !clean; ++round) {   // (a listing shows 1,000 at most; the test writes about 12)
        auto keys = store.list(runName, "", 1000);
        if (!keys.ok()) return false;
        if (keys.value.empty()) clean = true;
        for (const std::string &k : keys.value) store.remove(k);
    }
    if (!clean) {   // the last round's removals: did they work?
        auto keys = store.list(runName, "", 1);
        if (!keys.ok() || !keys.value.empty()) return false;
    }
    for (const std::string &name : {runName, runName + "big"}) {
        auto open = store.listUnfinished(name, 100);
        if (!open.ok()) return false;
        for (const auto &u : open.value)
            if (!store.abortUpload(u.key, u.uploadId).ok()) return false;
    }
    return true;
}

// The plain sentence for a sweep that could not finish: what may be left, and the folder it is in.
QString leftoverSentence(const std::string &runName)
{
    QString folder = QString::fromStdString(runName);
    if (folder.endsWith(QLatin1Char('/'))) folder.chop(1);
    return QCoreApplication::translate("jd::BucketCheck",
                                       "JeffDrive could not remove everything its test made. Some test files, and perhaps an unfinished upload, may still be in your bucket, in the folder named %1. You can delete that folder yourself.")
        .arg(folder);
}

QString where(const QString &company) { return company.isEmpty() ? say("your storage service") : company; }

struct Said {
    QString text;
    QString whatToDo;
};

Said saidFor(Problem p, const Diagnosis &d, const QString &company)
{
    const QString at = where(company);
    switch (p) {
    case Problem::CannotReach: return {say("JeffDrive could not reach the service."), say("Check the address, and that this computer is online.")};
    case Problem::TooSlow: return {say("The service took too long to answer."), say("Try again. If it keeps happening, check this computer's internet connection.")};
    case Problem::Certificate: return {say("The service's security certificate could not be verified."), say("Check the address, and that this computer's date and time are right.")};
    case Problem::SecureFailed: return {say("A secure connection to the service could not be made."), say("Check the address, and that this computer's date and time are right.")};
    case Problem::UseHttps: return {say("The service only takes secure connections."), say("Start the address with https://, not http://.")};
    case Problem::NotS3: return {say("The address answered with a web page, or with something that is not a storage service."), say("Check the address.")};
    case Problem::BadAccessKey:
        return {say("Your storage service turned down JeffDrive's access keys."),
                QCoreApplication::translate("jd::BucketCheck", "Check the access key and the secret key, or make a new pair at %1 and enter them again.").arg(at)};
    case Problem::BadSecret:
        return {say("Your storage service turned down JeffDrive's access keys."),
                QCoreApplication::translate("jd::BucketCheck", "Check that the secret key was copied exactly, with no extra spaces, or make a new pair at %1.").arg(at)};
    case Problem::NoBucket:
        return {say("The bucket was not found."), say("Check the bucket name, and that the address and region are the ones the service shows for that bucket.")};
    case Problem::NoListPermission:
        return {say("These keys are not allowed to list the files in this bucket."),
                QCoreApplication::translate("jd::BucketCheck",
                                            "At %1, give the keys permission to read, write, list, and delete files in this bucket. A bucket name that is not quite right can look like this too.").arg(at)};
    case Problem::WrongRegion:
        return {say("The region does not match this bucket."),
                d.regionHint.empty() ? say("Check the region the service shows for this bucket.")
                                     : QCoreApplication::translate("jd::BucketCheck", "Change the region to \"%1\".").arg(QString::fromStdString(d.regionHint))};
    case Problem::ClockOff:
        return {say("This computer's clock is too far from the service's clock."), say("Set the date and time on this computer to the right time, and try again.")};
    case Problem::None:
    case Problem::Other: break;
    }
    return {say("The service answered with an error."), say("Try again in a few minutes, and check the address.")};
}

bool isRequiredGroupTwo(const std::string &id)
{
    return id == "store" || id == "fetch" || id == "part" || id == "list" || id == "delete" || id == "suffix_range" || id == "record_write";
}

BucketOutcome describe(const BucketReport &rep, const BucketRequest &request, const BucketHooks &hooks, const Watch &watch)
{
    using Kind = BucketRow::Kind;
    BucketOutcome o;
    o.usable = rep.usable;
    o.conditionalWritesHonored = rep.honorsConditionalPut;
    o.cleanupAvailable = rep.cleanupAvailable;
    for (const std::string &line : reportLines(rep)) o.reportLines << QString::fromStdString(line);
    const QString at = where(request.company);

    // ---- what went wrong with the connection, in words of the design's
    Said connectSaid;
    const CheckResult *connect = rep.find("connect");
    if (connect && connect->state != CheckState::Passed) {
        Diagnosis d;
        Problem p = Problem::Other;
        if (connect->state == CheckState::TooSlow) {
            p = Problem::TooSlow;
        } else {
            auto opened = S3Store::open(s3SettingsFor(request), hooks.makeHttp ? hooks.makeHttp() : makeCurlClient(), hooks.s3);
            if (opened.ok()) {
                d = opened.value->diagnose();
                p = d.problem;
            } else {
                connectSaid = {say("The address, region, or bucket name cannot be used."), say("Check the address, the region, and the bucket name.")};
            }
        }
        if (connectSaid.text.isEmpty()) connectSaid = saidFor(p, d, request.company);
    }

    // ---- the rows of the Test screen
    BucketRow keys, files, parts;
    keys.text = say("The keys are accepted");
    files.text = say("Files can be written, read back, and deleted");
    parts.text = say("Large uploads can be done in parts and resumed");
    if (connect && connect->state == CheckState::Passed) keys.kind = Kind::Ok;
    else {
        keys.kind = Kind::Problem;
        keys.text = connectSaid.text;
        keys.whatToDo = connectSaid.whatToDo;
        keys.detail = connect ? QString::fromStdString(connect->sentence) : QString();
    }
    const CheckResult *firstBad = nullptr;
    bool anyRun = false;
    for (const CheckResult &c : rep.checks) {
        if (!isRequiredGroupTwo(c.id)) continue;
        if (c.state != CheckState::Skipped) anyRun = true;
        if ((c.state == CheckState::Failed || c.state == CheckState::TooSlow) && !firstBad) firstBad = &c;
    }
    if (firstBad) {
        files.kind = Kind::Problem;
        files.detail = QString::fromStdString(firstBad->sentence);
        if (firstBad->state == CheckState::TooSlow) {
            files.text = say("The service answered too slowly to be sure it works.");
            files.whatToDo = say("Try again.");
        } else if (firstBad->id == "store" && (watch.firstWriteStatus == 403 || watch.firstWriteStatus == 401)) {
            files.text = say("These keys can look at the bucket, but not change it.");
            files.whatToDo = QCoreApplication::translate("jd::BucketCheck", "At %1, give the keys permission to write and delete files, not only to read them.").arg(at);
        } else {
            files.text = say("This service did not do something JeffDrive needs.");
            files.whatToDo = say("Try again. If it keeps happening, this service cannot be used with JeffDrive, so choose another one.");
        }
    } else if (anyRun) {
        files.kind = Kind::Ok;
    }
    if (const CheckResult *pu = rep.find("parts_upload")) {
        if (pu->state == CheckState::Passed) parts.kind = Kind::Ok;
        else if (pu->state != CheckState::Skipped) {
            parts.kind = Kind::Note;
            parts.detail = QString::fromStdString(pu->sentence);
            parts.text = say("This service cannot do large uploads in parts, so sharing very large files will not work. Everything else will.");
            parts.whatToDo = say("Nothing is needed to sync. To share very large files, choose a service that takes uploads in parts.");
        }
    }
    o.groups << keys << files << parts;
    if (const CheckResult *cp = rep.find("conditional_put"); cp && cp->state == CheckState::Note) {
        BucketRow n;
        n.kind = Kind::Note;
        n.text = say("One thing works differently here: this service does not offer \"write only if new,\" so JeffDrive checks first and then writes. Nothing stops working.");
        n.detail = QString::fromStdString(cp->sentence);
        o.groups << n;
    }

    // ---- every check
    for (const CheckResult &c : rep.checks) {
        BucketRow r;
        r.id = QString::fromStdString(c.id);
        r.detail = QString::fromStdString(c.sentence);
        r.text = r.detail;
        switch (c.state) {
        case CheckState::Passed: r.kind = Kind::Ok; break;
        case CheckState::Skipped: r.kind = Kind::NotRun; break;
        case CheckState::Note: r.kind = Kind::Note; break;
        case CheckState::Failed:
        case CheckState::TooSlow: r.kind = c.required ? Kind::Problem : Kind::Note; break;
        }
        if (c.id == "connect" && r.kind == Kind::Problem) {
            r.text = keys.text;
            r.whatToDo = keys.whatToDo;
        } else if (isRequiredGroupTwo(c.id) && r.kind == Kind::Problem) {
            r.whatToDo = files.whatToDo;
        }
        o.all << r;
    }

    // ---- the whole
    for (const CheckResult &c : rep.checks)
        if (c.state == CheckState::Note || c.state == CheckState::Failed || c.state == CheckState::TooSlow) o.warning = rep.usable;
    if (rep.usable) {
        o.headline = say("This bucket works with JeffDrive");
    } else {
        o.headline = say("This bucket cannot be used yet");
        o.whatToDo = keys.kind == Kind::Problem ? keys.whatToDo : files.whatToDo;
    }
    if (const CheckResult *cl = rep.find("cleanup")) o.leftBehind = cl->state == CheckState::Failed || cl->state == CheckState::TooSlow;
    return o;
}

} // namespace

BucketOutcome BucketCheck::run(const BucketRequest &request, const BucketHooks &hooks, const std::function<void(int, int)> &progress,
                               const std::atomic<bool> &cancelled)
{
    auto watch = std::make_shared<Watch>();
    watch->progress = progress;
    watch->cancelled = &cancelled;

    BucketTestOptions options;
    options.settings = s3SettingsFor(request);
    options.s3 = hooks.s3;
    options.steadyMs = hooks.steadyMs;
    if (!options.s3.sleep) {
        // (a cancelled run does not wait out the pauses between its tries)
        options.s3.sleep = [&cancelled](int ms) {
            for (int waited = 0; waited < ms && !cancelled.load(); waited += 20) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        };
    }
    auto inner = hooks.makeHttp;
    options.makeHttp = [inner, watch]() -> std::unique_ptr<HttpClient> {
        return std::make_unique<WatchingClient>(inner ? inner() : makeCurlClient(), watch);
    };
    const BucketReport report = testBucket(std::move(options));

    std::string runName;
    int firstWrite = 0;
    {
        std::lock_guard<std::mutex> lock(watch->m);
        runName = watch->runName;
        firstWrite = watch->firstWriteStatus;
    }
    const bool wasCancelled = cancelled.load();
    // The engine cleans up after itself; this goes behind it when the run was cancelled, ended in an error, or could not remove
    // everything it wrote.
    const CheckResult *cleanup = report.find("cleanup");
    const bool engineClean = cleanup && cleanup->state == CheckState::Passed;
    const bool sweepNeeded = wasCancelled || !report.usable || !engineClean;
    const bool clean = sweepNeeded ? sweep(request, hooks, runName, cancelled, wasCancelled) : true;
    if (wasCancelled) {
        BucketOutcome o;
        o.cancelled = true;
        if (!clean) {
            o.leftBehind = true;
            o.leftover = leftoverSentence(runName);
        }
        return o;
    }
    Watch seen;
    seen.firstWriteStatus = firstWrite;
    BucketOutcome o = describe(report, request, hooks, seen);
    if (sweepNeeded) {
        o.leftBehind = !clean;
        if (!clean) {
            o.leftover = leftoverSentence(runName);
            BucketRow note;
            note.kind = BucketRow::Kind::Note;
            note.text = o.leftover;
            o.groups << note;
            if (o.usable) o.warning = true;
        }
    }
    if (progress) progress(kStepCount, kStepCount);
    return o;
}

BucketCheck::BucketCheck(const BucketHooks &hooks, QObject *parent) : QObject(parent), m_hooks(std::make_shared<const BucketHooks>(hooks)) {}
BucketCheck::BucketCheck(QObject *parent) : BucketCheck(BucketHooks(), parent) {}

BucketCheck::~BucketCheck()
{
    m_cancel = true;
    if (m_thread.joinable()) m_thread.join();
}

void BucketCheck::cancel()
{
    m_cancel = true;
}

void BucketCheck::start(const StorageSettings &settings, const QString &prefix, const QString &company)
{
    if (m_running) return;
    if (m_thread.joinable()) m_thread.join();
    m_cancel = false;
    m_running = true;
    BucketRequest request;
    request.settings = settings;
    request.prefix = prefix;
    request.company = company;
    m_thread = std::thread([this, request] {
        BucketOutcome o = run(request, *m_hooks,
                              [this](int done, int total) { QMetaObject::invokeMethod(this, [this, done, total] { Q_EMIT progress(done, total); }, Qt::QueuedConnection); },
                              m_cancel);
        QMetaObject::invokeMethod(this, [this, o] {
            m_running = false;
            Q_EMIT finished(o);
        }, Qt::QueuedConnection);
    });
}

} // namespace jd
