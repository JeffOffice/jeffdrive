#include "setupmodel.h"

#include "bucketcheck.h"
#include "bucketcheck_hooks.h"
#include "listproven.h"
#include "drivekey.h"
#include "drivestore.h"
#include "journal.h"
#include "policy.h"
#include "realhome.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QRegularExpression>
#include <QSysInfo>
#include <cstddef>
#include <type_traits>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <map>
#include <set>

namespace jd {

namespace {

QString say(const char *text) { return QCoreApplication::translate("jd::SetupModel", text); }

constexpr int kMinPassphrase = 8;
constexpr int kMaxComputerName = 64;
const char kOwnFolder[] = "jeffdrive/";   // where the drive lives in a bucket that already holds other files

// A bucket in memory, for the drive's key object while the person reads the recovery key (nothing is in the real
// bucket until the last step).
class StagingStore : public ObjectStore {
public:
    Status put(const std::string &key, const Bytes &data) override
    {
        std::lock_guard<std::mutex> g(m_);
        objects_[key] = data;
        return Status::good();
    }
    Status putIfAbsent(const std::string &key, const Bytes &data) override
    {
        std::lock_guard<std::mutex> g(m_);
        if (objects_.count(key)) return Status::error(Status::Exists, "object exists");
        objects_[key] = data;
        return Status::good();
    }
    Result<Bytes> get(const std::string &key) override
    {
        std::lock_guard<std::mutex> g(m_);
        Result<Bytes> r;
        auto it = objects_.find(key);
        if (it == objects_.end()) r.status = Status::error(Status::NotFound, "no such object");
        else r.value = it->second;
        return r;
    }
    Result<Bytes> getRange(const std::string &key, uint64_t offset, uint64_t length) override
    {
        Result<Bytes> r = get(key);
        if (!r.ok()) return r;
        const uint64_t size = r.value.size();
        const uint64_t from = std::min(offset, size);
        const uint64_t to = std::min(size, from + length);
        r.value = Bytes(r.value.begin() + std::ptrdiff_t(from), r.value.begin() + std::ptrdiff_t(to));
        return r;
    }
    Result<Tail> getTail(const std::string &key, uint64_t length) override
    {
        Result<Bytes> all = get(key);
        Result<Tail> r;
        r.status = all.status;
        if (!all.ok()) return r;
        r.value.objectSize = all.value.size();
        const size_t n = size_t(std::min<uint64_t>(length, all.value.size()));
        r.value.bytes = Bytes(all.value.end() - std::ptrdiff_t(n), all.value.end());
        return r;
    }
    Result<bool> exists(const std::string &key) override
    {
        std::lock_guard<std::mutex> g(m_);
        Result<bool> r;
        r.value = objects_.count(key) != 0;
        return r;
    }
    Result<std::vector<std::string>> list(const std::string &prefix, const std::string &startAfter, size_t limit) override
    {
        std::lock_guard<std::mutex> g(m_);
        Result<std::vector<std::string>> r;
        for (const auto &kv : objects_) {
            if (r.value.size() >= limit) break;
            if (kv.first.compare(0, prefix.size(), prefix) != 0) continue;
            if (!startAfter.empty() && kv.first <= startAfter) continue;
            r.value.push_back(kv.first);
        }
        return r;
    }
    Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t limit) override
    {
        std::lock_guard<std::mutex> g(m_);
        std::vector<std::string> keys;
        for (const auto &kv : objects_) keys.push_back(kv.first);
        Result<std::vector<std::string>> r;
        r.value = foldersIn(prefix, keys, limit);
        return r;
    }
    Status remove(const std::string &key) override
    {
        std::lock_guard<std::mutex> g(m_);
        objects_.erase(key);
        return Status::good();
    }

private:
    std::mutex m_;
    std::map<std::string, Bytes> objects_;
};

// What a drive of this setup keeps in memory between steps: the made (or unlocked) drive, and where it was made.
struct Hold {
    StagingStore staging;      // a new encrypted drive's key object, until the last step
    KeyResult key;             // the made or unlocked drive
    bool encrypted = false;
    ~Hold()
    {
        std::fill(key.recoveryText.begin(), key.recoveryText.end(), '\0');   // (the drive key wipes itself)
    }
};

QString storeProblemSentence(SecretError e)
{
    switch (e) {
    case SecretError::NoStoreAvailable:
        return say("This computer has no password store, so JeffDrive has nowhere safe to keep your keys. "
                   "On Linux, start a password manager service for your desktop (most Linux desktops include one), and then open JeffDrive again.");
    case SecretError::Denied: return say("The password store would not let JeffDrive keep keys. Allow it when it asks, and try again.");
    default: return say("JeffDrive could not use this computer's password store.");
    }
}

QString company(Service s)
{
    switch (s) {
    case Service::CloudflareR2: return QStringLiteral("Cloudflare");
    case Service::AmazonS3: return QStringLiteral("Amazon");
    case Service::BackblazeB2: return QStringLiteral("Backblaze");
    case Service::Wasabi: return QStringLiteral("Wasabi");
    default: return QString();
    }
}

bool sameOrInside(const QString &path, const QString &folder, Qt::CaseSensitivity cs)
{
    if (path.compare(folder, cs) == 0) return true;
    const QString base = folder.endsWith(QLatin1Char('/')) ? folder : folder + QLatin1Char('/');
    return path.startsWith(base, cs);
}

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
constexpr Qt::CaseSensitivity kPathCase = Qt::CaseInsensitive;   // (the usual disks of both ignore case)
#else
constexpr Qt::CaseSensitivity kPathCase = Qt::CaseSensitive;
#endif

} // namespace

bool isSystemFolderOn(const QString &path, SystemKind kind)
{
    if (kind == SystemKind::Windows) {
        static const QRegularExpression roots(QStringLiteral("^[A-Za-z]:/?$"), QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression trees(QStringLiteral("^[A-Za-z]:/(windows|program files|program files \\(x86\\)|programdata)(/|$)"), QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression users(QStringLiteral("^[A-Za-z]:/users/?$"), QRegularExpression::CaseInsensitiveOption);
        return roots.match(path).hasMatch() || trees.match(path).hasMatch() || users.match(path).hasMatch();
    }
    const bool mac = kind == SystemKind::Mac;
    const Qt::CaseSensitivity cs = mac ? Qt::CaseInsensitive : Qt::CaseSensitive;
    static const char *const exact[] = {"/", "/home", "/Users", "/mnt", "/media", "/Volumes", "/opt", "/srv", "/root", "/tmp", "/run", "/var"};
    // /var, /etc, and /tmp are links into /private on a Mac, and the rules are applied to where a folder really is.
    // As on other systems, the folders themselves are refused and what is made inside /tmp, /var/tmp, and the
    // per-user folders of /var/folders (where the temporary folders live) is not.
    static const char *const macExact[] = {"/private", "/private/var", "/private/tmp", "/private/var/tmp", "/private/var/folders"};
    static const char *const trees[] = {"/bin", "/boot", "/dev", "/etc", "/lib", "/lib32", "/lib64", "/libx32", "/proc", "/sbin", "/sys", "/usr",
                                        "/System", "/Library", "/Applications"};
    static const char *const macTrees[] = {"/private/etc", "/private/var/log", "/private/var/db", "/private/var/root", "/private/var/run",
                                           "/private/var/spool", "/private/var/vm", "/private/var/protected", "/private/var/mobile"};
    for (const char *e : exact)
        if (path.compare(QLatin1String(e), cs) == 0) return true;
    for (const char *t : trees)
        if (sameOrInside(path, QLatin1String(t), cs)) return true;
    if (mac) {
        for (const char *e : macExact)
            if (path.compare(QLatin1String(e), cs) == 0) return true;
        for (const char *t : macTrees)
            if (sameOrInside(path, QLatin1String(t), cs)) return true;
    }
    return false;
}

namespace {

#if defined(Q_OS_WIN)
constexpr SystemKind kThisSystem = SystemKind::Windows;
#elif defined(Q_OS_MACOS)
constexpr SystemKind kThisSystem = SystemKind::Mac;
#else
constexpr SystemKind kThisSystem = SystemKind::Linux;
#endif

bool isSystemFolder(const QString &path) { return isSystemFolderOn(path, kThisSystem); }

QString cleaned(const QString &p) { return QDir::cleanPath(p.trimmed()); }

QString lineOf(const QStringList &groups, int from, int to)
{
    return groups.mid(from, to - from).join(QLatin1Char('-'));
}

// Overwrites a secret in memory before it is let go (what the container allows: a string another copy shares is copied first).
void wipe(QString &s)
{
    s.fill(QChar(0));
    s.clear();
}
void wipe(QByteArray &b)
{
    b.fill(0);
    b.clear();
}

// Where a typed path really is: symlinks followed as far as the path exists (the canonical path of its longest existing
// ancestor), and the rest of the names as typed.
struct RealPath {
    QString path;
    QString existing;        // the longest existing ancestor (canonical), or the path itself when it exists
    bool exists = false;
    bool dangling = false;   // a link that points nowhere, or a path that cannot be read
};
RealPath realPath(const QString &typed)
{
    RealPath r;
    QString p = cleaned(typed);
    QStringList rest;
    for (;;) {
        const QFileInfo fi(p);
        if (fi.exists()) {
            r.existing = fi.canonicalFilePath();
            r.exists = rest.isEmpty();
            break;
        }
        if (fi.isSymLink()) {
            r.dangling = true;
            r.existing = p;
            break;
        }
        const QString up = QDir::cleanPath(fi.absolutePath());
        if (up == p || fi.fileName().isEmpty()) {
            r.existing = p;
            break;
        }
        rest.prepend(fi.fileName());
        p = up;
    }
    if (r.existing.isEmpty()) r.dangling = true;
    r.path = rest.isEmpty() ? r.existing : QDir::cleanPath(r.existing + QLatin1Char('/') + rest.join(QLatin1Char('/')));
    return r;
}

QString oxfordList(const QStringList &parts)
{
    if (parts.size() <= 1) return parts.join(QString());
    if (parts.size() == 2) return parts.join(QStringLiteral(" and "));
    return parts.mid(0, parts.size() - 1).join(QStringLiteral(", ")) + QStringLiteral(", and ") + parts.last();
}

// ---- calls that may stall
using Clock = std::chrono::steady_clock;

template <class R>
struct Pending {
    std::mutex m;
    std::condition_variable cv;
    bool done = false, abandoned = false;
    R value{};
};

// One call to the password store or the bucket, on a thread of its own, so the caller can give up on it: neither can be
// interrupted from outside, and either may wait on a prompt or a dead network. Gives up (false) after `limitMs`, or `graceMs`
// after `cancel` goes true. A call given up on is not stopped; when it returns, `late` (if any) gets its answer, on that thread, to
// undo what it did. The thread holds only what `fn` and `late` capture, never the model.
template <class R>
bool callWithLimit(std::function<R()> fn, R &out, const std::atomic<bool> &cancel, int limitMs, int graceMs, std::function<void(const R &)> late)
{
    auto p = std::make_shared<Pending<R>>();
    std::thread([p, fn = std::move(fn), late = std::move(late)] {
        R v = fn();
        bool abandoned = false;
        {
            std::lock_guard<std::mutex> g(p->m);
            p->value = v;
            p->done = true;
            abandoned = p->abandoned;
        }
        p->cv.notify_all();
        if (abandoned && late) late(v);
    }).detach();
    auto deadline = Clock::now() + std::chrono::milliseconds(limitMs);
    bool sawCancel = false;
    std::unique_lock<std::mutex> lk(p->m);
    while (!p->done) {
        if (!sawCancel && cancel.load()) {
            sawCancel = true;
            deadline = std::min(deadline, Clock::now() + std::chrono::milliseconds(graceMs));
        }
        if (Clock::now() >= deadline) {
            p->abandoned = true;
            return false;
        }
        p->cv.wait_for(lk, std::chrono::milliseconds(5));
    }
    out = p->value;
    return true;
}

// This computer's record of the drive (the engine keeps it in the state folder): "plain", or "encrypted" and the drive's id.
struct Pin {
    bool found = false, encrypted = false;
    QString id;
};

Pin readPin(const QString &stateFolder)
{
    QFile f(stateFolder + QStringLiteral("/pin"));
    if (!f.open(QIODevice::ReadOnly)) return Pin();
    const QList<QByteArray> lines = f.read(4096).split('\n');
    if (lines.size() < 2 || (lines.at(0) != "JDPIN 1" && lines.at(0) != "JDPIN 2")) return Pin();
    Pin p;
    p.found = true;
    const QString kind = QString::fromLatin1(lines.at(1));
    if (kind.startsWith(QLatin1String("encrypted "))) {
        p.encrypted = true;
        p.id = kind.mid(10).trimmed();
    }
    return p;
}

QString differentDrive() { return say("This bucket holds a different drive than the one this computer syncs. Check that these keys belong to the bucket JeffDrive uses."); }

// The window thread's part of the last step (the settings file is written there), asked for by the finish thread.
struct SettingsAsk {
    std::mutex m;
    std::condition_variable cv;
    int state = 0;   // 0 asked, 1 running, 2 done, 3 given up on
    bool ok = false;
};

} // namespace

struct SetupModel::Alive {
    std::mutex m;
    SetupModel *model = nullptr;
};

// ------------------------------------------------------------------------------------------------ the model

SetupModel::SetupModel(Services services, QObject *parent) : QObject(parent), m_s(std::move(services))
{
    if (!m_s.makeStore) m_s.makeStore = [](const DriveConfig &c, QString *error) { return jd::makeStore(c, error); };
    if (!m_s.check)
        m_s.check = [](const BucketRequest &r, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            return BucketCheck::run(r, BucketHooks(), progress, cancelled);
        };
    if (m_s.stateFolder.isEmpty()) m_s.stateFolder = DriveConfig::defaultStateFolder();
    if (m_s.homeFolder.isEmpty()) m_s.homeFolder = realHomeFolder();
    if (m_s.hostName.isEmpty()) m_s.hostName = QSysInfo::machineHostName();
    m_folder = defaultFolder();
    m_computerName = defaultComputerName(m_s.hostName);
    if (m_s.settings) {   // one drive for each computer
        QSettings &st = *m_s.settings;
        m_hasDrive = st.contains(QStringLiteral("drive/folder")) || st.contains(QStringLiteral("drive/endpoint")) || st.contains(QStringLiteral("drive/bucket"));
    }
    if (m_s.reenterKeys && m_s.settings) {   // the drive this computer already has, whose keys are gone from the password store
        QSettings &st = *m_s.settings;
        const DriveConfig existing = loadDriveSettings([&st](const QString &k, const QVariant &f) { return st.value(k, f); }, QProcessEnvironment());
        if (driveIsPlaced(existing)) {
            m_reenter = true;
            m_existing = existing;
            m_hasDrive = false;
            m_step = SetupStep::Storage;
            m_intent = SetupIntent::ExistingDrive;
            m_service = Service::Other;
            m_input.address = existing.endpoint;
            m_input.region = existing.region;
            m_input.bucket = existing.bucket;
            m_folder = existing.folder;
            m_computerName = existing.computerName.isEmpty() ? m_computerName : existing.computerName;
            m_folderSet = m_nameSet = true;
        }
    }
    m_shared = std::make_shared<const Services>(m_s);
    m_alive = std::make_shared<Alive>();
    m_alive->model = this;
    probePasswordStore();
}

SetupModel::~SetupModel()
{
    {   // the store's probe may be stuck on a prompt: it is let go, and finds nobody here when it comes back
        std::lock_guard<std::mutex> g(m_alive->m);
        m_alive->model = nullptr;
    }
    m_cancelFlag = true;
    m_cancelled = true;
    if (m_testFlag) m_testFlag->store(true);
    if (m_finishThread.joinable()) m_finishThread.join();   // takes its work back first (each call it waits for is time-bounded)
    std::vector<Worker> threads;
    {
        std::lock_guard<std::mutex> g(m_threadsLock);
        threads.swap(m_threads);
    }
    // The test, the key derivation, and the unlock cannot be interrupted (a dead network, a deliberately slow key). They are waited
    // for a few seconds, and one that is still not done is let go: it holds nothing of this object and finds nobody when it ends.
    const auto until = Clock::now() + std::chrono::milliseconds(std::max(0, m_s.cancelGraceMs));
    for (Worker &w : threads) {
        while (!w.done->load() && Clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!w.thread.joinable()) continue;
        if (w.done->load()) w.thread.join();
        else w.thread.detach();
    }
    clearSecrets();
}

void SetupModel::clearSecrets()
{
    wipe(m_passphrase);
    wipe(m_passphraseAgain);
    wipe(m_recoveryEntry);
    wipe(m_recoveryText);
    wipe(m_input.secretKey);
    wipe(m_result.secretKey);
    wipe(m_result.driveKey);
    wipe(m_result.passphrase);
    m_secretHold.reset();
}

// A thread of the model's own: it holds no pointer to the model that it uses (it reaches it only through postVia, which finds nobody
// once the model is gone), so the destructor can give up on one that is stuck.
void SetupModel::run(std::function<void()> work)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> g(m_threadsLock);
    m_threads.push_back({std::thread([work = std::move(work), done] {
                             work();
                             done->store(true);
                         }),
                         done});
}

void SetupModel::postVia(const std::shared_ptr<Alive> &alive, std::function<void()> deliver)
{
    std::lock_guard<std::mutex> g(alive->m);
    SetupModel *model = alive->model;
    if (!model) return;
    QMetaObject::invokeMethod(model, [model, deliver = std::move(deliver)] {
        if (!model->m_cancelled) deliver();
    }, Qt::QueuedConnection);
}

void SetupModel::post(std::function<void()> deliver)
{
    postVia(m_alive, std::move(deliver));
}

QList<SetupStep> SetupModel::allSteps()
{
    return {SetupStep::Start, SetupStep::Storage, SetupStep::Test, SetupStep::Encryption, SetupStep::RecoveryKey, SetupStep::Folder, SetupStep::Done};
}

bool SetupModel::stepApplies(SetupStep s) const
{
    if (m_reenter && (s == SetupStep::Start || s == SetupStep::RecoveryKey || s == SetupStep::Folder)) return false;
    if (s == SetupStep::RecoveryKey) return !m_joining && m_encryptionOn;
    if (s == SetupStep::Encryption) return !(m_joining && m_holds == BucketHolds::PlainDrive);
    return true;
}

QString SetupModel::keysMissingSentence() { return say("JeffDrive cannot find this drive's keys in this computer's password store."); }

// The Continue button finishes the setup here when the keys are being entered again and nothing more is asked after this step
// (a plain drive after its test, an encrypted one after its passphrase or recovery key).
bool SetupModel::continueFinishes() const
{
    if (!m_reenter) return m_step == SetupStep::Folder;
    if (m_step == SetupStep::Test) return !stepApplies(SetupStep::Encryption);
    return m_step == SetupStep::Encryption;
}

QStringList SetupModel::storageProblemLines() const
{
    // a sentence for a box only once something is typed in it (an empty box only keeps Continue off)
    const QHash<FieldId, QString> typed = {{FieldId::AccountId, m_input.accountId}, {FieldId::Region, m_input.region}, {FieldId::Address, m_input.address},
                                           {FieldId::Bucket, m_input.bucket}, {FieldId::AccessKey, m_input.accessKey}, {FieldId::SecretKey, m_input.secretKey}};
    QStringList said;
    for (const StorageProblem &sp : storageCheck().problems)
        if (!typed.value(sp.field).trimmed().isEmpty()) said << sp.message;
    return said;
}

bool SetupModel::canRetryTest() const { return m_step == SetupStep::Test && m_testDone && !m_testRunning && !canContinue(); }

QString SetupModel::testAdvice() const
{
    if (!m_testDone || m_testRunning || !m_outcome.usable) return QString();
    return preset(m_service).advice;
}

QString SetupModel::closingSentence() const
{
    if (m_reenter) return m_s.trayAvailable ? say("JeffDrive has its keys again and is syncing. Look for the J in your tray.") : say("JeffDrive has its keys again and is syncing.");
    return m_s.trayAvailable ? say("Look for the J in your tray.") : say("JeffDrive keeps your folder in step with your drive. Open JeffDrive again to see how it is doing.");
}

QString SetupModel::problem() const
{
    if (m_step == SetupStep::Start && m_hasDrive) return say("This computer already has a drive, so JeffDrive cannot set up another one here.");
    if ((m_step == SetupStep::Start || (m_reenter && m_step == SetupStep::Storage)) && (m_passwordStore == PasswordStore::NoStore || m_passwordStore == PasswordStore::Denied || m_passwordStore == PasswordStore::Other))
        return storeProblemSentence(m_passwordStore == PasswordStore::NoStore ? SecretError::NoStoreAvailable
                                    : m_passwordStore == PasswordStore::Denied ? SecretError::Denied : SecretError::Other);
    return m_problem;
}

void SetupModel::setProblem(const QString &p)
{
    m_problem = p;
    Q_EMIT changed();
}

void SetupModel::goTo(SetupStep s)
{
    m_step = s;
    m_problem.clear();
    m_joinOffered = false;
    Q_EMIT stepChanged(s);
    Q_EMIT changed();
}

SetupStep SetupModel::previousStep() const
{
    switch (m_step) {
    case SetupStep::Storage: return SetupStep::Start;
    case SetupStep::Test: return SetupStep::Storage;
    case SetupStep::Encryption: return SetupStep::Test;
    case SetupStep::RecoveryKey: return SetupStep::Encryption;
    case SetupStep::Folder:
        if (stepApplies(SetupStep::RecoveryKey)) return SetupStep::RecoveryKey;
        return stepApplies(SetupStep::Encryption) ? SetupStep::Encryption : SetupStep::Test;
    default: return m_step;
    }
}

bool SetupModel::canGoBack() const
{
    if (m_cancelled || m_done || m_finishing || m_step == SetupStep::Start || m_step == SetupStep::Done) return false;
    if (m_reenter && m_step == SetupStep::Storage) return false;
    if (m_step == SetupStep::Test) return true;   // (going back from a test that is running cancels it)
    return m_busy == 0;
}

bool SetupModel::canContinue() const
{
    if (m_cancelled || m_done || m_finishing) return false;
    switch (m_step) {
    case SetupStep::Start: return !m_hasDrive && m_intent != SetupIntent::None && (m_passwordStore == PasswordStore::Ready || m_passwordStore == PasswordStore::Locked);
    case SetupStep::Storage: return storageCheck().ok() && (!m_reenter || m_passwordStore == PasswordStore::Ready || m_passwordStore == PasswordStore::Locked);
    case SetupStep::Test: return m_testDone && !m_testRunning && m_outcome.usable && m_holds != BucketHolds::Unknown && !(m_intent == SetupIntent::ExistingDrive && !m_joining);
    case SetupStep::Encryption:
        if (m_busy) return false;
        if (m_joining) return m_useRecovery ? !m_recoveryEntry.trimmed().isEmpty() : !m_passphrase.isEmpty();
        return m_encryptionOn ? passphraseCheck().acceptable : true;
    case SetupStep::RecoveryKey: return !m_busy && m_recoveryUsed && m_recoveryConfirmed;
    case SetupStep::Folder: return !m_busy && folderCheck().ok && !m_computerName.isEmpty() && m_computerName.size() <= kMaxComputerName;
    case SetupStep::Done: return false;
    }
    return false;
}

void SetupModel::back()
{
    if (!canGoBack()) return;
    if (m_step == SetupStep::Test && m_testRunning) {   // the test is told to stop and its answer is not wanted
        if (m_testFlag) m_testFlag->store(true);
        ++m_testGeneration;
        m_testRunning = false;
        m_testDone = false;
        m_testValid = false;
        m_wrongDrive = false;
    }
    if (m_step == SetupStep::RecoveryKey || m_step == SetupStep::Folder) {
        // the made key is dropped; a new one is made if the person comes forward again
        if (m_step == SetupStep::RecoveryKey) {
            m_secretHold.reset();
            wipe(m_recoveryText);
            m_recoveryUsed = m_recoveryConfirmed = false;
        }
    }
    goTo(previousStep());
}

void SetupModel::next()
{
    if (!canContinue()) return;
    switch (m_step) {
    case SetupStep::Start: goTo(SetupStep::Storage); break;
    case SetupStep::Storage:
        goTo(SetupStep::Test);
        if (!m_testValid) startTest();
        break;
    case SetupStep::Test:
        if (m_reenter && !stepApplies(SetupStep::Encryption)) startFinish();
        else goTo(stepApplies(SetupStep::Encryption) ? SetupStep::Encryption : SetupStep::Folder);
        break;
    case SetupStep::Encryption:
        if (m_joining) startUnlock();
        else if (m_encryptionOn) startDerive();
        else {
            auto hold = std::make_shared<Hold>();
            m_secretHold = hold;
            goTo(SetupStep::Folder);
        }
        break;
    case SetupStep::RecoveryKey: goTo(SetupStep::Folder); break;
    case SetupStep::Folder: startFinish(); break;
    case SetupStep::Done: break;
    }
}

void SetupModel::cancel()
{
    if (m_cancelled || m_done) return;
    m_cancelFlag = true;   // (before m_cancelled: whoever sees one finds the other)
    m_cancelled = true;
    if (m_testFlag) m_testFlag->store(true);
    m_testRunning = false;
    // a finish under way takes back what it did, and is waited for; every call it waits on is time-bounded
    if (m_finishThread.joinable()) m_finishThread.join();
    clearSecrets();
    Q_EMIT changed();
    Q_EMIT cancelledSetup();
}

// ---- Start

void SetupModel::setIntent(SetupIntent intent)
{
    if (m_intent == intent) return;
    m_intent = intent;
    Q_EMIT changed();
}

void SetupModel::probePasswordStore()
{
    if (!m_s.secrets) {
        m_passwordStore = PasswordStore::Other;
        return;
    }
    // The probe may wait for ever on a prompt nobody answers, so it is not one of the threads the destructor joins: it holds
    // the store itself and finds the model by the token, which the destructor takes away.
    const int generation = ++m_probeGeneration;
    m_passwordStore = PasswordStore::Checking;
    std::thread([secrets = m_s.secrets, trace = m_s.trace, alive = m_alive, generation] {
        if (trace) trace("store");
        const StoreProbe probed = secrets->probe();   // no prompt, and no collection made
        std::lock_guard<std::mutex> g(alive->m);
        SetupModel *model = alive->model;
        if (!model) return;
        QMetaObject::invokeMethod(model, [model, generation, probed] {
            if (generation != model->m_probeGeneration || model->m_cancelled) return;
            model->m_passwordStore = probed == StoreProbe::Available ? PasswordStore::Ready
                                     : probed == StoreProbe::Locked ? PasswordStore::Locked
                                     : probed == StoreProbe::None ? PasswordStore::NoStore : PasswordStore::Other;
            Q_EMIT model->passwordStoreChecked(model->m_passwordStore);
            Q_EMIT model->changed();
        }, Qt::QueuedConnection);
    }).detach();
}

void SetupModel::recheckPasswordStore()
{
    if (m_cancelled || m_done || m_passwordStore == PasswordStore::Checking) return;
    probePasswordStore();
    Q_EMIT changed();
}

// ---- Storage

// The answers of a test and the keys made after it belong to the storage typed then: a change throws them away, and the person
// is taken back to the storage step.
void SetupModel::invalidateCheck()
{
    ++m_inputGeneration;
    if (m_testFlag) m_testFlag->store(true);
    ++m_testGeneration;
    m_testRunning = false;
    m_testDone = false;
    m_testValid = false;
    m_wrongDrive = false;
    m_outcome = BucketOutcome();
    m_holds = BucketHolds::Unknown;
    m_joining = false;
    m_notice.clear();
    m_prefix.clear();
    m_secretHold.reset();
    wipe(m_recoveryText);
    m_recoveryUsed = m_recoveryConfirmed = false;
    if (m_step != SetupStep::Start && m_step != SetupStep::Storage) goTo(SetupStep::Storage);
    else {
        m_problem.clear();
        m_joinOffered = false;
    }
}

void SetupModel::setService(Service service)
{
    if (m_service == service || m_finishing || m_done || m_reenter) return;
    m_service = service;
    invalidateCheck();
    Q_EMIT changed();
}

void SetupModel::setInput(const StorageInput &input)
{
    const StorageInput &o = m_input;
    if (m_finishing || m_done) return;
    if (o.accountId == input.accountId && o.region == input.region && o.address == input.address && o.bucket == input.bucket &&
        o.accessKey == input.accessKey && o.secretKey == input.secretKey)
        return;
    m_input = input;
    invalidateCheck();
    Q_EMIT changed();
}

StorageCheck SetupModel::storageCheck() const
{
    if (!m_reenter) return checkStorage(m_service, m_input);
    // Entering the keys again: where the drive is comes from the settings and cannot be changed; only the two keys are asked for.
    StorageInput in = m_input;
    in.address = m_existing.endpoint;
    in.region = m_existing.region;
    in.bucket = m_existing.bucket;
    StorageCheck c = checkStorage(Service::Other, in);
    for (int i = int(c.problems.size()) - 1; i >= 0; --i)
        if (c.problems.at(i).field != FieldId::AccessKey && c.problems.at(i).field != FieldId::SecretKey) c.problems.removeAt(i);
    c.settings.endpoint = m_existing.endpoint;
    c.settings.region = m_existing.region;
    c.settings.bucket = m_existing.bucket;
    c.settings.pathStyle = m_existing.pathStyle;
    return c;
}

// ---- Test

DriveConfig SetupModel::draftConfig() const
{
    DriveConfig c;
    const StorageSettings s = storageCheck().settings;
    c.endpoint = s.endpoint;
    c.region = s.region;
    c.bucket = s.bucket;
    c.pathStyle = s.pathStyle;
    c.accessKey = s.accessKey;
    c.secretKey = s.secretKey;
    c.prefix = m_reenter ? m_existing.prefix : m_prefix;
    c.folder = cleaned(m_folder);
    c.computerName = m_computerName;
    c.encrypted = m_joining ? m_holds == BucketHolds::EncryptedDrive : m_encryptionOn;
    return c;
}

void SetupModel::retryTest()
{
    if (m_step != SetupStep::Test || m_testRunning) return;
    startTest();
}

void SetupModel::joinInstead()
{
    if (!m_joinOffered || m_finishing || m_cancelled || m_done) return;
    m_testValid = false;
    m_wrongDrive = false;
    goTo(SetupStep::Test);   // the test finds the other computer's drive, and this computer is added to it; if there is none (both
                             // stepped back), it finds an empty bucket and the person goes on with a new drive
    startTest();
}

void SetupModel::startTest()
{
    const int generation = ++m_testGeneration;
    auto flag = std::make_shared<std::atomic<bool>>(false);
    m_testFlag = flag;
    m_testRunning = true;
    m_testDone = false;
    m_testValid = false;
    m_wrongDrive = false;
    m_outcome = BucketOutcome();
    m_holds = BucketHolds::Unknown;
    m_joining = false;
    m_notice.clear();
    m_prefix.clear();
    m_problem.clear();
    BucketRequest request;
    request.settings = storageCheck().settings;
    request.company = company(m_service);
    DriveConfig config = draftConfig();
    config.prefix.clear();
    Q_EMIT changed();

    const bool reenter = m_reenter;
    const QString savedPrefix = m_existing.prefix;
    const bool savedEncrypted = m_existing.encrypted;
    const QString stateFolder = m_s.stateFolder;
    run([this, sv = m_shared, alive = m_alive, generation, flag, request, config, reenter, savedPrefix, savedEncrypted, stateFolder] {
        if (sv->trace) sv->trace("check");
        BucketOutcome outcome = sv->check(request,
                                          [this, alive, generation, flag](int done, int total) {
                                              postVia(alive, [this, generation, flag, done, total] {
                                                  if (generation == m_testGeneration && !flag->load()) Q_EMIT testProgress(done, total);
                                              });
                                          },
                                          *flag);
        if (outcome.cancelled || flag->load() || !outcome.usable) {
            postVia(alive, [this, generation, flag, outcome] {
                if (generation != m_testGeneration || flag->load()) return;
                m_testRunning = false;
                if (!outcome.cancelled) {
                    m_outcome = outcome;
                    m_testDone = true;
                    const BucketRow *bad = nullptr;
                    for (const BucketRow &r : outcome.groups)
                        if (r.kind == BucketRow::Kind::Problem) { bad = &r; break; }
                    const QString todo = outcome.whatToDo.isEmpty() && bad ? bad->whatToDo : outcome.whatToDo;
                    // a problem the list shows in a row is not said again at the bottom; the bottom line is for what has no row
                    m_problem = bad ? QString() : todo;
                }
                Q_EMIT changed();
            });
            return;
        }
        // The test passed: what does the bucket hold? (the drive's own area first, then a folder of its own)
        if (sv->trace) sv->trace("probe");
        BucketHolds holds = BucketHolds::Unknown;
        QString prefix;
        QString error;
        auto classify = [&](const QString &pfx) -> BucketHolds {
            DriveConfig c = config;
            c.prefix = pfx;
            QString e;
            std::unique_ptr<ObjectStore> store = sv->makeStore(c, &e);
            if (!store) {
                error = say("JeffDrive could not look inside the bucket. Check the connection and try again.");
                return BucketHolds::Unknown;
            }
            const KeyResult k = openUnencryptedDrive(*store);
            if (k.ok()) return BucketHolds::PlainDrive;
            if (k.error == KeyError::IsEncrypted) return BucketHolds::EncryptedDrive;
            if (k.error == KeyError::Store) {
                error = say("JeffDrive could not look inside the bucket. Check the connection and try again.");
                return BucketHolds::Unknown;
            }
            if (k.error == KeyError::Unsupported) {
                error = say("This drive was set up by a newer JeffDrive. Update JeffDrive to open it.");
                return BucketHolds::Unknown;
            }
            if (k.error != KeyError::NoKeyObject) {
                error = say("This bucket holds a JeffDrive drive that this version of JeffDrive cannot read.");
                return BucketHolds::Unknown;
            }
            auto journal = store->list(kJournalPrefix, "", 1);   // a drive made before key objects were written for plain drives
            if (!journal.ok()) {
                error = say("JeffDrive could not look inside the bucket. Check the connection and try again.");
                return BucketHolds::Unknown;
            }
            if (!journal.value.empty()) return BucketHolds::PlainDrive;
            auto any = store->list("", "", 1);
            if (!any.ok()) {
                error = say("JeffDrive could not look inside the bucket. Check the connection and try again.");
                return BucketHolds::Unknown;
            }
            return any.value.empty() ? BucketHolds::Nothing : BucketHolds::OtherFiles;
        };
        const Pin pin = reenter ? readPin(stateFolder) : Pin();
        holds = classify(reenter ? savedPrefix : QString());
        if (reenter) {
            prefix = savedPrefix;
        } else if (holds == BucketHolds::OtherFiles) {
            const BucketHolds inside = classify(QString::fromLatin1(kOwnFolder));
            if (inside == BucketHolds::Unknown) holds = BucketHolds::Unknown;
            else if (inside != BucketHolds::Nothing) holds = inside;
            prefix = QString::fromLatin1(kOwnFolder);
        }
        postVia(alive, [this, generation, flag, outcome, holds, prefix, error, pin, savedEncrypted] {
            if (generation != m_testGeneration || flag->load()) return;
            m_outcome = outcome;
            m_testRunning = false;
            m_testDone = true;
            m_holds = holds;
            m_prefix = holds == BucketHolds::Unknown ? QString() : prefix;
            m_joining = holds == BucketHolds::PlainDrive || holds == BucketHolds::EncryptedDrive;
            m_testValid = holds != BucketHolds::Unknown;
            if (holds == BucketHolds::Unknown) m_problem = error;
            else if (m_joining)
                m_notice = holds == BucketHolds::EncryptedDrive
                               ? say("This bucket already holds a JeffDrive drive, so this computer will be added to it. Next, unlock it with its passphrase or its recovery key.")
                               : say("This bucket already holds a JeffDrive drive, so this computer will be added to it.");
            if (m_reenter && holds != BucketHolds::Unknown) {   // only the drive this computer has: never another, never a new one
                const bool encrypted = holds == BucketHolds::EncryptedDrive;
                if (!m_joining) {
                    m_testValid = false;
                    m_wrongDrive = true;
                    m_problem = say("There is no JeffDrive drive in this bucket, so there are no keys to enter again. Check that these keys belong to the bucket JeffDrive uses.");
                } else if (encrypted != savedEncrypted || (pin.found && pin.encrypted != encrypted)) {
                    m_joining = false;
                    m_testValid = false;
                    m_wrongDrive = true;
                    m_notice.clear();
                    m_problem = differentDrive();
                }
            } else if (m_intent == SetupIntent::ExistingDrive && holds != BucketHolds::Unknown && !m_joining)
                m_problem = say("There is no JeffDrive drive in this bucket yet. Go back and choose \"Set up a new drive,\" or check the bucket name.");
            Q_EMIT changed();
        });
    });
}

QList<BucketRow> SetupModel::testRows() const
{
    QList<BucketRow> rows = m_outcome.groups;
    if (!m_testDone || m_holds == BucketHolds::Unknown) return rows;
    if (m_reenter && !m_joining) return rows;   // (a bucket that holds no such drive is refused in words, not praised as ready)
    BucketRow r;
    switch (m_holds) {
    case BucketHolds::Nothing:
        r.kind = BucketRow::Kind::Ok;
        r.text = say("The bucket is empty and ready");
        break;
    case BucketHolds::OtherFiles:
        r.kind = BucketRow::Kind::Note;
        r.text = say("This bucket already holds other files. JeffDrive will keep its own files in a folder called jeffdrive and leave yours alone.");
        break;
    default:
        r.kind = BucketRow::Kind::Note;
        r.text = say("This bucket already holds a JeffDrive drive");
        break;
    }
    rows << r;
    return rows;
}

QString SetupModel::testHeading() const
{
    if (!m_testDone) return QString();
    if (m_wrongDrive) return say("This bucket cannot be used for this drive");
    return m_outcome.headline;
}

QString SetupModel::testSummary() const
{
    if (!m_testDone || m_testRunning || m_outcome.cancelled) return QString();
    if (!m_outcome.usable) return QString();   // (problem() says what stopped it, and the rows say which check)
    if (m_outcome.leftBehind) return QString();   // (the row about what is left says it)
    return say("JeffDrive wrote, read, listed, and deleted small test files. Nothing was left behind.");
}

// ---- Encryption

void SetupModel::setEncryptionOn(bool on)
{
    if (m_encryptionOn == on) return;
    m_encryptionOn = on;
    m_problem.clear();
    Q_EMIT changed();
}

QString SetupModel::noEncryptionWarning()
{
    return say("Without encryption, anyone who can read your storage can read your files, their names, and your folder names. "
               "Turning encryption on later means uploading everything again.");
}

void SetupModel::setPassphrase(const QString &p)
{
    wipe(m_passphrase);
    m_passphrase = p;
    m_problem.clear();
    Q_EMIT changed();
}

void SetupModel::setPassphraseAgain(const QString &p)
{
    wipe(m_passphraseAgain);
    m_passphraseAgain = p;
    m_problem.clear();
    Q_EMIT changed();
}

void SetupModel::setUsingRecoveryKey(bool on)
{
    if (m_useRecovery == on) return;
    m_useRecovery = on;
    m_problem.clear();
    Q_EMIT changed();
}

void SetupModel::setRecoveryKeyEntry(const QString &text)
{
    wipe(m_recoveryEntry);
    m_recoveryEntry = text;
    m_problem.clear();
    Q_EMIT changed();
}

PassphraseCheck SetupModel::passphraseCheck() const
{
    PassphraseCheck c;
    const QList<uint> chars = m_passphrase.toUcs4();
    const int length = int(chars.size());
    std::set<uint> distinct(chars.begin(), chars.end());
    bool lower = false, upper = false, digit = false, other = false;
    for (uint ch : chars) {
        const QChar q = ch < 0x10000 ? QChar(ushort(ch)) : QChar(0xFFFD);
        if (q.isLower()) lower = true;
        else if (q.isUpper()) upper = true;
        else if (q.isDigit()) digit = true;
        else other = true;
    }
    const int classes = int(lower) + int(upper) + int(digit) + int(other);
    if (length == 0) c.strength = PassphraseStrength::Empty;
    else if (length < kMinPassphrase) c.strength = PassphraseStrength::TooShort;
    else if (distinct.size() < 5) c.strength = PassphraseStrength::Weak;
    else if (length >= 16) c.strength = PassphraseStrength::Strong;
    else if (length >= 12) c.strength = classes >= 2 ? PassphraseStrength::Good : PassphraseStrength::Weak;
    else c.strength = classes >= 3 ? PassphraseStrength::Good : PassphraseStrength::Weak;
    switch (c.strength) {
    case PassphraseStrength::Empty: break;
    case PassphraseStrength::TooShort: c.hint = say("Too short. Use at least 8 characters. Four or more unrelated words work well."); break;
    case PassphraseStrength::Weak: c.hint = say("Weak. Longer is better: four or more unrelated words work well."); break;
    case PassphraseStrength::Good: c.hint = say("Good. Four or more unrelated words work well."); break;
    case PassphraseStrength::Strong: c.hint = say("Strong. Four or more unrelated words work well."); break;
    }
    c.matches = !m_passphrase.isEmpty() && m_passphrase == m_passphraseAgain;
    if (!m_passphraseAgain.isEmpty() && m_passphrase != m_passphraseAgain) c.mismatch = say("The two passphrases do not match.");
    c.acceptable = length >= kMinPassphrase && c.matches;
    return c;
}

void SetupModel::startDerive()
{
    m_problem.clear();   // (the sentence of the last try goes when the next one starts)
    ++m_busy;
    const int generation = m_inputGeneration;
    std::string passphrase = m_passphrase.toStdString();
    const PassphraseParams params = m_s.passphraseParams;
    Q_EMIT changed();
    run([this, sv = m_shared, alive = m_alive, generation, passphrase = std::move(passphrase), params]() mutable {
        if (sv->trace) sv->trace("derive");
        auto hold = std::make_shared<Hold>();
        hold->encrypted = true;
        hold->key = createEncryptedDrive(hold->staging, passphrase, params);
        std::fill(passphrase.begin(), passphrase.end(), '\0');
        postVia(alive, [this, hold, generation] {
            --m_busy;
            if (generation != m_inputGeneration) return;   // the storage changed meanwhile: this key was made for the old one
            if (!hold->key.ok()) {
                setProblem(say("JeffDrive could not make the drive's key. Try again."));
                return;
            }
            m_secretHold = hold;
            m_recoveryText = QString::fromStdString(hold->key.recoveryText);
            m_recoveryUsed = m_recoveryConfirmed = false;
            goTo(SetupStep::RecoveryKey);
        });
    });
}

void SetupModel::startUnlock()
{
    m_problem.clear();
    ++m_busy;
    const int generation = m_inputGeneration;
    const bool recovery = m_useRecovery;
    std::string secret = (recovery ? m_recoveryEntry : m_passphrase).toStdString();
    DriveConfig config = draftConfig();
    const QString stateFolder = m_s.stateFolder;
    const bool reenter = m_reenter;
    Q_EMIT changed();
    run([this, sv = m_shared, alive = m_alive, generation, recovery, secret = std::move(secret), config, stateFolder, reenter]() mutable {
        if (sv->trace) sv->trace("unlock");
        QString error;
        std::unique_ptr<ObjectStore> store = sv->makeStore(config, &error);
        auto hold = std::make_shared<Hold>();
        hold->encrypted = true;
        if (store) hold->key = recovery ? openWithRecoveryKey(*store, secret) : openWithPassphrase(*store, secret);
        std::fill(secret.begin(), secret.end(), '\0');
        const Pin pin = reenter ? readPin(stateFolder) : Pin();
        postVia(alive, [this, hold, generation, recovery, haveStore = bool(store), pin] {
            --m_busy;
            if (generation != m_inputGeneration) return;
            if (!haveStore || hold->key.error == KeyError::Store) {
                setProblem(say("JeffDrive could not reach the bucket. Check the connection and try again."));
                return;
            }
            switch (hold->key.error) {
            case KeyError::None:
                if (m_reenter && pin.found && pin.encrypted && pin.id != QString::fromStdString(toHex(hold->key.drive.driveId))) {
                    setProblem(differentDrive());   // it opens, but it is not the drive this computer syncs
                    return;
                }
                m_secretHold = hold;
                if (m_reenter) startFinish();
                else goTo(SetupStep::Folder);
                return;
            case KeyError::WrongSecret:
                setProblem(recovery ? say("That recovery key does not open this drive.")
                                    : say("That passphrase does not open this drive. Check it for typing mistakes, or use your recovery key."));
                return;
            case KeyError::BadRecoveryText:
                setProblem(say("That recovery key has a mistake in it. Check each character against the one you saved."));
                return;
            case KeyError::Unsupported:
                setProblem(say("This drive was set up by a newer JeffDrive. Update JeffDrive to open it."));
                return;
            default:
                setProblem(say("This drive's key could not be read. It may be damaged, or made by a newer JeffDrive."));
                return;
            }
        });
    });
}

// ---- Recovery key

QStringList SetupModel::recoveryKeyLines() const
{
    const QStringList groups = m_recoveryText.split(QLatin1Char('-'), Qt::SkipEmptyParts);
    const int half = int((groups.size() + 1) / 2);
    return {lineOf(groups, 0, half), lineOf(groups, half, int(groups.size()))};
}

QString SetupModel::recoveryKeyDocument() const
{
    const QStringList lines = recoveryKeyLines();
    return say("JeffDrive recovery key") + QStringLiteral("\n\n") + lines.join(QLatin1Char('\n')) + QStringLiteral("\n\n") +
           say("If you forget your passphrase, this key opens your drive. Keep it away from this computer: on paper, or in a password manager.") +
           QLatin1Char('\n') + say("If you lose both your passphrase and this key, no one can recover your files.") + QLatin1Char('\n');
}

namespace {

enum class WriteOutcome { Done, Exists, Failed };

// Makes the file, owner-only from its first moment (the mode is given to the call that creates it, never set afterwards).
// Without `replace` an existing file is left alone; with it the new file is made beside the old and takes its place.
WriteOutcome writePrivateFile(const QString &path, const QByteArray &bytes, bool replace)
{
#ifdef Q_OS_UNIX
    auto writeAll = [&](int fd) {
        qsizetype done = 0;
        while (done < bytes.size()) {
            const ssize_t n = ::write(fd, bytes.constData() + done, size_t(bytes.size() - done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            done += n;
        }
        return ::fsync(fd) == 0;
    };
    if (!replace) {
        const QByteArray name = QFile::encodeName(path);
        const int fd = ::open(name.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return errno == EEXIST ? WriteOutcome::Exists : WriteOutcome::Failed;
        const bool ok = writeAll(fd);
        ::close(fd);
        if (!ok) {
            ::unlink(name.constData());
            return WriteOutcome::Failed;
        }
        return WriteOutcome::Done;
    }
    QByteArray temp = QFile::encodeName(path + QStringLiteral(".XXXXXX"));   // (mkstemp makes it with mode 0600)
    const int fd = ::mkstemp(temp.data());
    if (fd < 0) return WriteOutcome::Failed;
    bool ok = writeAll(fd);
    ::close(fd);
    ok = ok && ::rename(temp.constData(), QFile::encodeName(path).constData()) == 0;
    if (!ok) {
        ::unlink(temp.constData());
        return WriteOutcome::Failed;
    }
    return WriteOutcome::Done;
#else
    QFile f(path);
    if (!f.open(replace ? QIODevice::WriteOnly | QIODevice::Truncate : QIODevice::WriteOnly | QIODevice::NewOnly)) return !replace && f.exists() ? WriteOutcome::Exists : WriteOutcome::Failed;
    const bool ok = f.write(bytes) == bytes.size() && f.flush();   // (a file in the person's own folders is theirs alone by the system's rules)
    f.close();
    if (!ok) f.remove();
    return ok ? WriteOutcome::Done : WriteOutcome::Failed;
#endif
}

} // namespace

SaveResult SetupModel::saveRecoveryKeyTo(const QString &path, bool replace)
{
    const QString cannotSave = say("JeffDrive could not save the recovery key there. Choose another place.");
    const RealPath target = realPath(path);
    if (target.dangling) {
        setProblem(cannotSave);
        return SaveResult::Failed;
    }
    const QString folder = m_folder.trimmed();
    if (QDir::isAbsolutePath(folder)) {   // a file in the drive's folder would be copied into the bucket
        const RealPath drive = realPath(folder);
        if (!drive.dangling && sameOrInside(target.path, drive.path, kPathCase)) {
            setProblem(say("That folder is where your drive's files are kept, and they are copied to your storage. Save the recovery key somewhere else."));
            return SaveResult::InsideDriveFolder;
        }
    }
    QByteArray bytes = recoveryKeyDocument().toUtf8();
    const WriteOutcome w = writePrivateFile(path, bytes, replace);
    wipe(bytes);
    if (w == WriteOutcome::Exists) return SaveResult::Exists;
    if (w != WriteOutcome::Done) {
        setProblem(cannotSave);
        return SaveResult::Failed;
    }
    m_recoveryPath = realPath(path).path;
    setProblem(QString());
    markRecoveryKeyUsed();
    return SaveResult::Saved;
}

void SetupModel::markRecoveryKeyUsed()
{
    if (!m_problem.isEmpty()) {   // what went wrong with the last try is not true any more
        m_problem.clear();
        Q_EMIT changed();
    }
    if (m_recoveryUsed) return;
    m_recoveryUsed = true;
    Q_EMIT changed();
}

void SetupModel::setRecoveryKeyConfirmed(bool kept)
{
    if (m_recoveryConfirmed == kept) return;
    m_recoveryConfirmed = kept;
    Q_EMIT changed();
}

// ---- Folder

QString SetupModel::defaultFolder() const
{
    return cleaned(m_s.homeFolder) + QStringLiteral("/JeffDrive");
}

void SetupModel::setFolder(const QString &folder)
{
    m_folder = folder;
    m_folderSet = true;
    Q_EMIT changed();
}

void SetupModel::setComputerName(const QString &name)
{
    m_computerName = name.trimmed();
    m_nameSet = true;
    Q_EMIT changed();
}

QString SetupModel::defaultComputerName(const QString &hostName)
{
    QString n = hostName.trimmed();
    const int dot = int(n.indexOf(QLatin1Char('.')));
    if (dot > 0) n = n.left(dot);
    return n.isEmpty() ? say("This computer") : n;
}

FolderCheck SetupModel::folderCheck() const
{
    FolderCheck c;
    const QString raw = m_folder.trimmed();
    if (raw.isEmpty() || !QDir::isAbsolutePath(raw)) {
        c.problem = say("Choose a folder.");
        return c;
    }
    // Every rule is applied to where the folder really is: a link that leads into another folder is that folder.
    const RealPath target = realPath(raw);
    if (target.dangling) {
        c.problem = say("That is a link to a place that does not exist. Choose another folder.");
        return c;
    }
    const QString f = target.path;
    const QString home = realPath(m_s.homeFolder).path;
    if (f.compare(home, kPathCase) == 0) {
        c.problem = say("That is your home folder. Choose a folder inside it, or make a new one.");
        return c;
    }
    if (!sameOrInside(f, home, kPathCase) && isSystemFolder(f)) {
        c.problem = say("That is a folder your computer needs for itself. Choose a folder of your own.");
        return c;
    }
    if (sameOrInside(home, f, kPathCase)) {
        c.problem = say("That folder holds your home folder, and everything in it. Choose a folder inside your home folder.");
        return c;
    }
    for (const QString &other : m_s.otherDriveFolders) {
        if (cleaned(other).isEmpty()) continue;
        const QString o = realPath(other).path;
        if (sameOrInside(f, o, kPathCase) || sameOrInside(o, f, kPathCase)) {
            c.problem = say("That folder belongs to another JeffDrive drive on this computer, or is inside or around it. Choose a folder apart from it.");
            return c;
        }
    }
    if (!cleaned(m_s.stateFolder).isEmpty()) {
        const QString state = realPath(m_s.stateFolder).path;
        if (sameOrInside(f, state, kPathCase) || sameOrInside(state, f, kPathCase)) {
            c.problem = say("That folder is where JeffDrive keeps its own records. Choose another one.");
            return c;
        }
    }
    if (!m_recoveryPath.isEmpty() && sameOrInside(m_recoveryPath, f, kPathCase)) {
        c.problem = say("Your recovery key is saved in that folder, and the folder's files are copied to your storage. Choose another folder, or save the recovery key somewhere else.");
        return c;
    }
    // what is there now (looking changes nothing)
    const QFileInfo ancestor(target.existing);
    if (target.exists) {
        if (!ancestor.isDir()) {
            c.problem = say("There is a file, not a folder, with that name. Choose another name.");
            return c;
        }
        if (!ancestor.isWritable()) {
            c.problem = say("JeffDrive cannot save files in that folder. Choose one you can save files in.");
            return c;
        }
        if (!QDir(f).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty())
            c.note = say("This folder already has files in it. JeffDrive will add them to your drive. If a file with the same name is already in the drive, both versions are kept.");
        c.ok = true;
        return c;
    }
    // a folder to be made: the nearest folder that exists must be one files can be made in
    if (!ancestor.isDir()) {
        c.problem = say("There is a file, not a folder, with that name. Choose another name.");
        return c;
    }
    if (!ancestor.isWritable()) {
        c.problem = say("JeffDrive cannot make that folder. Choose one you can save files in.");
        return c;
    }
    c.ok = true;
    return c;
}

// ---- finish

void SetupModel::startFinish()
{
    if (m_finishThread.joinable()) m_finishThread.join();   // (an earlier try that failed is over)
    ++m_busy;
    m_finishing = true;
    m_problem.clear();
    const bool reenter = m_reenter;
    DriveConfig config = draftConfig();
    const auto hold = std::static_pointer_cast<Hold>(m_secretHold);
    const bool joining = m_joining;
    const bool encrypted = config.encrypted;
    const bool cleanupAvailable = m_outcome.cleanupAvailable;   // what the bucket test showed
    Q_EMIT changed();
    // Its own thread, not one of the others: cancel and the destructor wait for it, because it takes back what it did. Every
    // call it waits for is time-bounded (callWithLimit), so that wait ends.
    m_finishThread = std::thread([this, config, hold, joining, encrypted, reenter, cleanupAvailable]() mutable {
        if (m_s.trace) m_s.trace("finish");
        const std::atomic<bool> &cancel = m_cancelFlag;
        const std::shared_ptr<SecretStore> secrets = m_s.secrets;
        const int limitMs = m_s.callLimitMs, graceMs = m_s.cancelGraceMs;
        struct Outcome {
            bool ok = false, cancelled = false, joinOffered = false;
            QString problem;
            QByteArray driveKey;
        } out;
        // what the password store held under each name before, and whether this run changed it
        struct Note {
            QString name;
            bool had = false, touched = false;
            QString value;
        };
        std::vector<Note> notes;
        std::vector<std::string> ownKeys;   // the key objects this run made (recorded before each is written), never anyone else's
        QStringList createdFolders;         // leaf first
        std::shared_ptr<ObjectStore> store;

        auto call = [&](auto fn, auto &result, auto late) {
            using R = std::decay_t<decltype(result)>;
            return callWithLimit<R>(std::function<R()>(std::move(fn)), result, cancel, limitMs, graceMs, std::function<void(const R &)>(std::move(late)));
        };
        auto fail = [&](const QString &why) {
            out.problem = why;
            return false;
        };
        auto stopped = [&] {
            if (!cancel.load()) return false;
            out.cancelled = true;
            return true;
        };
        auto secretFailure = [](SecretError e) {
            return e == SecretError::NoStoreAvailable
                       ? say("This computer's password store is not there any more, so JeffDrive could not keep your keys. Nothing was set up.")
                       : storeProblemSentence(e);
        };
        const QString stuckStore = say("The password store did not answer, so JeffDrive could not keep your keys. Nothing was set up.");
        const QString noBucket = say("JeffDrive could not reach the bucket. Check the connection and try again.");
        auto undoSecret = [secrets](const Note &n) { return n.had ? secrets->write(n.name, n.value) : secrets->remove(n.name); };

        auto work = [&]() -> bool {
            if (encrypted && hold) out.driveKey = packDriveKey(hold->key.drive.key, hold->key.drive.sequence);
            if (stopped()) return false;
            // 1. what the password store holds now under the names this will use (a failed or cancelled setup puts it back)
            {   // (one conversation with the store for the three names: one unlock, at most one prompt)
                const QStringList names = {QLatin1String(secretnames::kAccessKey), QLatin1String(secretnames::kSecretKey), QLatin1String(secretnames::kDriveKey)};
                std::vector<SecretRead> reads;
                if (!call([secrets, names] { return secrets->readMany(names); }, reads, nullptr)) return stopped() ? false : fail(stuckStore);
                if (reads.size() != size_t(names.size())) return fail(secretFailure(SecretError::Other));
                for (int i = 0; i < names.size(); ++i) {
                    const SecretRead &read = reads[size_t(i)];
                    if (read.error != SecretError::None) return fail(secretFailure(read.error));
                    Note note;
                    note.name = names.at(i);
                    note.had = read.found;
                    note.value = read.value;
                    notes.push_back(note);
                }
                if (stopped()) return false;
            }
            // 2. the keys, into the password store (a store that fails here costs nothing: nothing else is written yet)
            struct Item { int note; QString value; bool remove; };
            std::vector<Item> items = {{0, config.accessKey, false}, {1, config.secretKey, false}};
            if (!out.driveKey.isEmpty()) items.push_back({2, QString::fromLatin1(out.driveKey.toBase64()), false});
            else if (notes[2].had) items.push_back({2, QString(), true});   // an unencrypted drive keeps no drive key: a stale one goes
            for (const Item &it : items) {
                Note &n = notes[size_t(it.note)];
                n.touched = true;   // (before the call: one that is given up on is undone too)
                SecretError e = SecretError::Other;
                const Note snapshot = n;
                const bool answered = call([secrets, name = n.name, value = it.value, remove = it.remove] { return remove ? secrets->remove(name) : secrets->write(name, value); }, e,
                                           [undoSecret, snapshot](const SecretError &r) {
                                               if (r == SecretError::None) undoSecret(snapshot);   // it came back late: what it did is undone
                                           });
                if (!answered) return stopped() ? false : fail(stuckStore);
                if (e != SecretError::None) return fail(secretFailure(e));
                if (stopped()) return false;
            }
            // 3. the drive's key object, into the bucket (a new drive only)
            if (!joining) {
                QString error;
                store = m_s.makeStore(config, &error);
                if (!store) return fail(say("JeffDrive could not open the bucket. Check the connection and try again."));
                auto listKeys = [&](const std::string &prefix, size_t n, Result<std::vector<std::string>> &r) {
                    return call([store = store, prefix, n] { return store->list(prefix, "", n); }, r, nullptr);
                };
                Result<std::vector<std::string>> existing, journal;
                if (!listKeys("keys/", 1, existing) || !listKeys(kJournalPrefix, 1, journal)) return stopped() ? false : fail(noBucket);
                if (!existing.ok() || !journal.ok()) return fail(noBucket);
                if (stopped()) return false;
                if (!existing.value.empty() || !journal.value.empty())
                    return fail(say("A JeffDrive drive appeared in this bucket while you were setting up. Start again and add this computer to it."));
                // what is to be written: the made key object, from memory
                StagingStore plain;
                StagingStore *source = &plain;
                if (encrypted) {
                    source = &hold->staging;
                } else {
                    const KeyResult made = createUnencryptedDrive(plain);
                    if (!made.ok()) return fail(say("JeffDrive could not save the drive to the bucket. Nothing was set up."));
                }
                const auto staged = source->list("keys/", "", 10);
                if (!staged.ok() || staged.value.empty()) return fail(say("JeffDrive could not save the drive's key to the bucket. Nothing was set up."));
                const QString saveFailed = say("JeffDrive could not save the drive's key to the bucket. Nothing was set up.");
                for (const std::string &k : staged.value) {
                    const Bytes bytes = source->get(k).value;
                    ownKeys.push_back(k);
                    Status st;
                    if (!call([store = store, k, bytes] { return store->putIfAbsent(k, bytes); }, st, nullptr)) return stopped() ? false : fail(noBucket);
                    if (!st.ok()) return fail(saveFailed);
                    if (stopped()) return false;
                    Result<Bytes> back;   // the bucket gives back what was written
                    if (!call([store = store, k] { return store->get(k); }, back, nullptr)) return stopped() ? false : fail(noBucket);
                    if (!back.ok() || back.value != bytes) return fail(saveFailed);
                    if (stopped()) return false;
                }
                // Another computer may be making a drive at the same moment, with a key object of its own. Both write, and then both
                // look at the keys again, and the rule is the same for both: an object that is not mine means I step back. If I
                // looked before the other one wrote, the other one writes after my object is there and so sees it and steps
                // back, which leaves one drive; if each sees the other, both step back, and the person is told to try again.
                Result<std::vector<std::string>> again;
                if (!listKeys("keys/", 100, again)) return stopped() ? false : fail(noBucket);
                if (!again.ok()) return fail(noBucket);
                if (stopped()) return false;
                const bool rival = std::any_of(again.value.begin(), again.value.end(), [&](const std::string &k) { return std::find(ownKeys.begin(), ownKeys.end(), k) == ownKeys.end(); });
                if (rival) {
                    out.joinOffered = true;
                    return fail(say("Another computer was setting up this drive at the same moment, so nothing was set up here. Try again, and if the drive exists by then, join it."));
                }
                // The drive's first setting: keep old versions and deleted files 30 days (policy.h; a drive without one keeps everything).
                // It is a computer's own row of the policy objects, and this drive has no computer yet, so it gets an id of its own. Its key
                // is recorded before it is written, so a setup that is taken back after this removes it too. A write that fails fails the
                // setup like any other step: a drive that quietly kept everything while the person was told 30 days would be a wrong promise.
                {
                    const DeviceId policyOwner = randomDeviceId();
                    ownKeys.push_back(policyKey(policyOwner, 1));
                    const std::shared_ptr<const OwnedCrypto> sealed = encrypted && hold ? OwnedCrypto::make(hold->key.drive.key, hold->key.drive.sequence) : nullptr;
                    Result<PolicyEntry> written;
                    if (!call([store = store, sealed, policyOwner] { return writePolicy(*store, sealed ? sealed->crypto() : nullptr, policyOwner, kNewDriveRetentionDays, true); }, written, nullptr))
                        return stopped() ? false : fail(noBucket);
                    if (!written.ok()) return fail(say("JeffDrive could not save how long to keep old versions to the bucket. Nothing was set up."));
                    if (stopped()) return false;
                }
            }
            // 4. the folder (the ones made here are remembered, to be taken back); entering the keys again leaves the folder alone
            for (QString p = cleaned(config.folder); !reenter && !QFileInfo::exists(p);) {
                createdFolders << p;
                const QString up = QFileInfo(p).path();
                if (up == p) break;
                p = up;
            }
            if (!reenter && !QDir().mkpath(config.folder)) return fail(say("JeffDrive could not make that folder. Choose another one."));
            if (stopped()) return false;
            // 5. the settings: written on the window's thread, which is asked and waited for; a cancel (or the window closing)
            // ends the wait, and the request is then not carried out
            if (m_s.trace) m_s.trace("finish:settings");
            auto ask = std::make_shared<SettingsAsk>();
            QMetaObject::invokeMethod(this, [this, ask, config, reenter] {
                {
                    std::lock_guard<std::mutex> g(ask->m);
                    if (ask->state == 3) return;
                    if (m_cancelFlag.load()) {
                        ask->state = 3;
                        ask->cv.notify_all();
                        return;
                    }
                    ask->state = 1;
                }
                const bool ok = reenter ? true : writeSettings(config);   // (the settings are what they were)
                if (ok) m_done = true;   // from here setup is complete: a cancel no longer takes anything back
                std::lock_guard<std::mutex> g(ask->m);
                ask->ok = ok;
                ask->state = 2;
                ask->cv.notify_all();
            }, Qt::QueuedConnection);
            std::unique_lock<std::mutex> lk(ask->m);
            while (ask->state < 2) {
                if (ask->state == 0 && cancel.load()) ask->state = 3;
                if (ask->state == 3) break;
                ask->cv.wait_for(lk, std::chrono::milliseconds(5));
            }
            if (ask->state == 3) {
                out.cancelled = true;
                return false;
            }
            if (!ask->ok) return fail(say("JeffDrive could not save its settings. Nothing was set up."));
            // The drive's cleanup of old versions runs only where the bucket test showed it may; the sync reads this when it starts.
            saveListAfterWriteProven(m_s.stateFolder.toStdString(), cleanupAvailable);
            return true;
        };
        out.ok = work();

        QStringList left;   // what the take-back could not remove
        if (!out.ok) {
            // everything this run did, undone here, newest first; the calls to the store and the bucket are time-bounded too
            const auto budgetEnd = Clock::now() + std::chrono::milliseconds(2 * graceMs);
            auto undoCall = [&](auto fn, auto &result) {
                using R = std::decay_t<decltype(result)>;
                const int ms = int(std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(budgetEnd - Clock::now()).count()));
                static const std::atomic<bool> never{false};
                return callWithLimit<R>(std::function<R()>(std::move(fn)), result, never, std::min(graceMs, ms), graceMs, nullptr);
            };
            bool folderLeft = false;
            for (const QString &p : createdFolders) {   // a folder made here, if it is still empty (anything in it is not this run's)
                if (!QFileInfo::exists(p)) continue;
                if (!QDir().rmdir(p)) {
                    folderLeft = QDir(p).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty();   // empty and still not removed
                    break;
                }
            }
            if (folderLeft && !createdFolders.isEmpty()) left << say("the folder you chose");
            bool bucketLeft = false;
            for (auto it = ownKeys.rbegin(); it != ownKeys.rend(); ++it) {
                Status st;
                if (!undoCall([store = store, k = *it] { return store->remove(k); }, st) || !st.ok()) bucketLeft = true;
            }
            if (bucketLeft) left << say("the drive's key in your bucket");
            bool secretsLeft = false;
            for (auto it = notes.rbegin(); it != notes.rend(); ++it) {
                if (!it->touched) continue;
                SecretError e = SecretError::Other;
                if (!undoCall([undoSecret, n = *it] { return undoSecret(n); }, e) || e != SecretError::None) secretsLeft = true;
            }
            if (secretsLeft) left << say("keys in your password store");
        }
        for (Note &n : notes) wipe(n.value);
        wipe(config.secretKey);
        if (out.cancelled) return;   // (nobody is waiting for an answer)
        if (!out.ok && !left.isEmpty())
            out.problem = say("Setup did not finish, and JeffDrive could not take back everything it had started. Still in place: %1.").arg(oxfordList(left));
        QByteArray driveKey = out.driveKey;
        post([this, ok = out.ok, joinOffered = out.joinOffered, problem = out.problem, driveKey, hold]() mutable {
            --m_busy;
            m_finishing = false;
            if (!ok) {
                m_joinOffered = joinOffered;
                setProblem(problem);
                return;
            }
            m_result = draftConfig();   // (no secret goes on: the drive starts from the settings and the password store)
            wipe(m_result.secretKey);
            wipe(m_result.passphrase);
            m_done = true;
            m_secretHold.reset();
            wipe(driveKey);
            clearSecrets();
            goTo(SetupStep::Done);
            Q_EMIT finished();
            if (m_s.startDrive) m_s.startDrive();
        });
    });
}

bool SetupModel::writeSettings(const DriveConfig &c)
{
    QSettings *s = m_s.settings;
    if (!s) return false;
    static const char *const keys[] = {"drive/folder", "drive/endpoint", "drive/region", "drive/bucket", "drive/prefix",
                                       "drive/pathStyle", "drive/computerName", "drive/encrypted"};
    s->setValue(QStringLiteral("drive/folder"), c.folder);
    s->setValue(QStringLiteral("drive/endpoint"), c.endpoint);
    s->setValue(QStringLiteral("drive/region"), c.region);
    s->setValue(QStringLiteral("drive/bucket"), c.bucket);
    s->setValue(QStringLiteral("drive/prefix"), c.prefix);
    s->setValue(QStringLiteral("drive/pathStyle"), c.pathStyle);
    s->setValue(QStringLiteral("drive/computerName"), c.computerName);
    s->setValue(QStringLiteral("drive/encrypted"), c.encrypted);
    s->remove(QStringLiteral("drive/accessKey"));
    s->sync();
    if (s->status() == QSettings::NoError) return true;
    for (const char *k : keys) s->remove(QLatin1String(k));   // a failed write leaves no half of a drive
    s->sync();
    return false;
}

} // namespace jd
