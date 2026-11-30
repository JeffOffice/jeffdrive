#include "setupmodel.h"

#include "bucketcheck.h"
#include "bucketcheck_hooks.h"
#include "drivekey.h"
#include "drivestore.h"
#include "journal.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QRegularExpression>
#include <QSysInfo>

#include <algorithm>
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
        r.value = Bytes(r.value.begin() + long(from), r.value.begin() + long(to));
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
        r.value.bytes = Bytes(all.value.end() - long(n), all.value.end());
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
};

QString storeProblemSentence(SecretError e)
{
    switch (e) {
    case SecretError::NoStoreAvailable:
        return say("This computer has no password store, so JeffDrive has nowhere safe to keep your keys. "
                   "On Linux, start a Secret Service program such as GNOME Keyring, KWallet, or KeePassXC, and then open JeffDrive again.");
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

bool isSystemFolder(const QString &path)
{
#ifdef Q_OS_WIN
    const Qt::CaseSensitivity cs = Qt::CaseInsensitive;
    static const QRegularExpression roots(QStringLiteral("^[A-Za-z]:/?$"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression trees(QStringLiteral("^[A-Za-z]:/(windows|program files|program files \\(x86\\)|programdata)(/|$)"), QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression users(QStringLiteral("^[A-Za-z]:/users/?$"), QRegularExpression::CaseInsensitiveOption);
    return roots.match(path).hasMatch() || trees.match(path).hasMatch() || users.match(path).hasMatch();
#else
    const Qt::CaseSensitivity cs = Qt::CaseSensitive;
    static const char *const exact[] = {"/", "/home", "/Users", "/mnt", "/media", "/Volumes", "/opt", "/srv", "/root", "/tmp", "/run", "/var", "/private"};
    static const char *const trees[] = {"/bin", "/boot", "/dev", "/etc", "/lib", "/lib32", "/lib64", "/libx32", "/proc", "/sbin", "/sys", "/usr",
                                        "/System", "/Library", "/Applications"};
    for (const char *e : exact)
        if (path.compare(QLatin1String(e), cs) == 0) return true;
    for (const char *t : trees)
        if (sameOrInside(path, QLatin1String(t), cs)) return true;
    return false;
#endif
}

#ifdef Q_OS_WIN
constexpr Qt::CaseSensitivity kPathCase = Qt::CaseInsensitive;
#else
constexpr Qt::CaseSensitivity kPathCase = Qt::CaseSensitive;
#endif

QString cleaned(const QString &p) { return QDir::cleanPath(p.trimmed()); }

QString lineOf(const QStringList &groups, int from, int to)
{
    return groups.mid(from, to - from).join(QLatin1Char('-'));
}

} // namespace

// ------------------------------------------------------------------------------------------------ the model

SetupModel::SetupModel(Services services, QObject *parent) : QObject(parent), m_s(std::move(services))
{
    if (!m_s.makeStore) m_s.makeStore = [](const DriveConfig &c, QString *error) { return jd::makeStore(c, error); };
    if (!m_s.check)
        m_s.check = [](const BucketRequest &r, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            return BucketCheck::run(r, BucketHooks(), progress, cancelled);
        };
    if (m_s.stateFolder.isEmpty()) m_s.stateFolder = DriveConfig::defaultStateFolder();
    if (m_s.homeFolder.isEmpty()) m_s.homeFolder = QDir::homePath();
    if (m_s.hostName.isEmpty()) m_s.hostName = QSysInfo::machineHostName();
    m_folder = defaultFolder();
    m_computerName = defaultComputerName(m_s.hostName);
    checkPasswordStore();
}

SetupModel::~SetupModel()
{
    m_cancelFlag = true;
    if (m_testFlag) m_testFlag->store(true);
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> g(m_threadsLock);
        threads.swap(m_threads);
    }
    for (std::thread &t : threads)
        if (t.joinable()) t.join();
}

void SetupModel::run(std::function<void()> work)
{
    std::lock_guard<std::mutex> g(m_threadsLock);
    m_threads.emplace_back(std::move(work));
}

void SetupModel::post(std::function<void()> deliver)
{
    QMetaObject::invokeMethod(this, [this, deliver = std::move(deliver)] {
        if (!m_cancelled) deliver();
    }, Qt::QueuedConnection);
}

QList<SetupStep> SetupModel::allSteps()
{
    return {SetupStep::Start, SetupStep::Storage, SetupStep::Test, SetupStep::Encryption, SetupStep::RecoveryKey, SetupStep::Folder, SetupStep::Done};
}

bool SetupModel::stepApplies(SetupStep s) const
{
    if (s == SetupStep::RecoveryKey) return !m_joining && m_encryptionOn;
    if (s == SetupStep::Encryption) return !(m_joining && m_holds == BucketHolds::PlainDrive);
    return true;
}

QString SetupModel::problem() const
{
    if (m_step == SetupStep::Start && (m_passwordStore == PasswordStore::NoStore || m_passwordStore == PasswordStore::Denied || m_passwordStore == PasswordStore::Other))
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
    if (m_cancelled || m_done || m_step == SetupStep::Start || m_step == SetupStep::Done) return false;
    if (m_step == SetupStep::Test) return true;   // (going back from a test that is running cancels it)
    return m_busy == 0;
}

bool SetupModel::canContinue() const
{
    if (m_cancelled || m_done) return false;
    switch (m_step) {
    case SetupStep::Start: return m_intent != SetupIntent::None && m_passwordStore == PasswordStore::Ready;
    case SetupStep::Storage: return storageCheck().ok();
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
    }
    if (m_step == SetupStep::RecoveryKey || m_step == SetupStep::Folder) {
        // the made key is dropped; a new one is made if the person comes forward again
        if (m_step == SetupStep::RecoveryKey) {
            m_secretHold.reset();
            m_recoveryText.clear();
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
    case SetupStep::Test: goTo(stepApplies(SetupStep::Encryption) ? SetupStep::Encryption : SetupStep::Folder); break;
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
    m_cancelled = true;
    m_cancelFlag = true;
    if (m_testFlag) m_testFlag->store(true);
    m_testRunning = false;
    m_secretHold.reset();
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

void SetupModel::checkPasswordStore()
{
    if (!m_s.secrets) {
        m_passwordStore = PasswordStore::Other;
        return;
    }
    run([this] {
        if (m_s.trace) m_s.trace("store");
        const SecretRead r = m_s.secrets->read(QStringLiteral("drive/probe"));
        post([this, e = r.error] {
            m_passwordStore = e == SecretError::None ? PasswordStore::Ready
                              : e == SecretError::NoStoreAvailable ? PasswordStore::NoStore
                              : e == SecretError::Denied ? PasswordStore::Denied : PasswordStore::Other;
            Q_EMIT changed();
        });
    });
}

// ---- Storage

void SetupModel::setService(Service service)
{
    if (m_service == service) return;
    m_service = service;
    m_testValid = false;
    Q_EMIT changed();
}

void SetupModel::setInput(const StorageInput &input)
{
    const StorageInput &o = m_input;
    if (o.accountId == input.accountId && o.region == input.region && o.address == input.address && o.bucket == input.bucket &&
        o.accessKey == input.accessKey && o.secretKey == input.secretKey)
        return;
    m_input = input;
    m_testValid = false;
    Q_EMIT changed();
}

StorageCheck SetupModel::storageCheck() const
{
    return checkStorage(m_service, m_input);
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
    c.prefix = m_prefix;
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

void SetupModel::startTest()
{
    const int generation = ++m_testGeneration;
    auto flag = std::make_shared<std::atomic<bool>>(false);
    m_testFlag = flag;
    m_testRunning = true;
    m_testDone = false;
    m_testValid = false;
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

    run([this, generation, flag, request, config] {
        if (m_s.trace) m_s.trace("check");
        BucketOutcome outcome = m_s.check(request,
                                          [this, generation, flag](int done, int total) {
                                              post([this, generation, flag, done, total] {
                                                  if (generation == m_testGeneration && !flag->load()) Q_EMIT testProgress(done, total);
                                              });
                                          },
                                          *flag);
        if (outcome.cancelled || flag->load() || !outcome.usable) {
            post([this, generation, flag, outcome] {
                if (generation != m_testGeneration || flag->load()) return;
                m_testRunning = false;
                if (!outcome.cancelled) {
                    m_outcome = outcome;
                    m_testDone = true;
                    const BucketRow *bad = nullptr;
                    for (const BucketRow &r : outcome.groups)
                        if (r.kind == BucketRow::Kind::Problem) { bad = &r; break; }
                    const QString todo = outcome.whatToDo.isEmpty() && bad ? bad->whatToDo : outcome.whatToDo;
                    m_problem = bad ? (bad->text + (todo.isEmpty() ? QString() : QLatin1Char(' ') + todo)) : outcome.headline;
                }
                Q_EMIT changed();
            });
            return;
        }
        // The test passed: what does the bucket hold? (the drive's own area first, then a folder of its own)
        if (m_s.trace) m_s.trace("probe");
        BucketHolds holds = BucketHolds::Unknown;
        QString prefix;
        QString error;
        auto classify = [&](const QString &pfx) -> BucketHolds {
            DriveConfig c = config;
            c.prefix = pfx;
            QString e;
            std::unique_ptr<ObjectStore> store = m_s.makeStore(c, &e);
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
        holds = classify(QString());
        if (holds == BucketHolds::OtherFiles) {
            const BucketHolds inside = classify(QString::fromLatin1(kOwnFolder));
            if (inside == BucketHolds::Unknown) holds = BucketHolds::Unknown;
            else if (inside != BucketHolds::Nothing) holds = inside;
            prefix = QString::fromLatin1(kOwnFolder);
        }
        post([this, generation, flag, outcome, holds, prefix, error] {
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
            if (m_intent == SetupIntent::ExistingDrive && holds != BucketHolds::Unknown && !m_joining)
                m_problem = say("There is no JeffDrive drive in this bucket yet. Go back and choose \"Set up a new drive,\" or check the bucket name.");
            Q_EMIT changed();
        });
    });
}

QList<BucketRow> SetupModel::testRows() const
{
    QList<BucketRow> rows = m_outcome.groups;
    if (!m_testDone || m_holds == BucketHolds::Unknown) return rows;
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
    m_passphrase = p;
    m_problem.clear();
    Q_EMIT changed();
}

void SetupModel::setPassphraseAgain(const QString &p)
{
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
    ++m_busy;
    const std::string passphrase = m_passphrase.toStdString();
    const PassphraseParams params = m_s.passphraseParams;
    Q_EMIT changed();
    run([this, passphrase, params] {
        if (m_s.trace) m_s.trace("derive");
        auto hold = std::make_shared<Hold>();
        hold->encrypted = true;
        hold->key = createEncryptedDrive(hold->staging, passphrase, params);
        post([this, hold] {
            --m_busy;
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
    ++m_busy;
    const bool recovery = m_useRecovery;
    const std::string secret = (recovery ? m_recoveryEntry : m_passphrase).toStdString();
    DriveConfig config = draftConfig();
    Q_EMIT changed();
    run([this, recovery, secret, config] {
        if (m_s.trace) m_s.trace("unlock");
        QString error;
        std::unique_ptr<ObjectStore> store = m_s.makeStore(config, &error);
        auto hold = std::make_shared<Hold>();
        hold->encrypted = true;
        if (store) hold->key = recovery ? openWithRecoveryKey(*store, secret) : openWithPassphrase(*store, secret);
        post([this, hold, recovery, haveStore = bool(store)] {
            --m_busy;
            if (!haveStore || hold->key.error == KeyError::Store) {
                setProblem(say("JeffDrive could not reach the bucket. Check the connection and try again."));
                return;
            }
            switch (hold->key.error) {
            case KeyError::None:
                m_secretHold = hold;
                goTo(SetupStep::Folder);
                return;
            case KeyError::WrongSecret:
                setProblem(recovery ? say("That recovery key does not open this drive.")
                                    : say("That passphrase does not open this drive. Check it for typing mistakes, or use your recovery key."));
                return;
            case KeyError::BadRecoveryText:
                setProblem(say("That recovery key has a mistake in it. Check each character against the one you saved."));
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

bool SetupModel::saveRecoveryKeyTo(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const QByteArray bytes = recoveryKeyDocument().toUtf8();
    const bool ok = f.write(bytes) == bytes.size() && f.flush();
    f.close();
    if (!ok) return false;
    markRecoveryKeyUsed();
    return true;
}

void SetupModel::markRecoveryKeyUsed()
{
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
    const QString f = cleaned(raw);
    const QString home = cleaned(m_s.homeFolder);
    if (f.compare(home, kPathCase) == 0) {
        c.problem = say("That is your home folder. Choose a folder inside it, or make a new one.");
        return c;
    }
    if (!sameOrInside(f, home, kPathCase) && isSystemFolder(f)) {
        c.problem = say("That is a folder your computer needs for itself. Choose a folder of your own.");
        return c;
    }
    for (const QString &other : m_s.otherDriveFolders) {
        const QString o = cleaned(other);
        if (o.isEmpty()) continue;
        if (sameOrInside(f, o, kPathCase) || sameOrInside(o, f, kPathCase)) {
            c.problem = say("That folder belongs to another JeffDrive drive on this computer, or is inside or around it. Choose a folder apart from it.");
            return c;
        }
    }
    const QString state = cleaned(m_s.stateFolder);
    if (!state.isEmpty() && (sameOrInside(f, state, kPathCase) || sameOrInside(state, f, kPathCase))) {
        c.problem = say("That folder is where JeffDrive keeps its own records. Choose another one.");
        return c;
    }
    // what is there now (looking changes nothing)
    QFileInfo info(f);
    if (info.exists()) {
        if (!info.isDir()) {
            c.problem = say("There is a file, not a folder, with that name. Choose another name.");
            return c;
        }
        if (!info.isWritable()) {
            c.problem = say("JeffDrive cannot save files in that folder. Choose one you can save files in.");
            return c;
        }
        if (!QDir(f).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty())
            c.note = say("This folder already has files in it. JeffDrive will add them to your drive. If a file with the same name is already in the drive, both versions are kept.");
        c.ok = true;
        return c;
    }
    QString up = f;
    QFileInfo above;
    do {
        up = QFileInfo(up).absolutePath();
        above = QFileInfo(up);
    } while (!above.exists() && up != QFileInfo(up).absolutePath());
    if (!above.exists() || !above.isDir()) {
        c.problem = above.exists() ? say("There is a file, not a folder, with that name. Choose another name.")
                                   : say("JeffDrive cannot make that folder. Choose one you can save files in.");
        return c;
    }
    if (!above.isWritable()) {
        c.problem = say("JeffDrive cannot make that folder. Choose one you can save files in.");
        return c;
    }
    c.ok = true;
    return c;
}

// ---- finish

void SetupModel::startFinish()
{
    ++m_busy;
    DriveConfig config = draftConfig();
    const std::shared_ptr<void> held = m_secretHold;
    const auto hold = std::static_pointer_cast<Hold>(held);
    const bool joining = m_joining;
    const bool encrypted = config.encrypted;
    Q_EMIT changed();
    run([this, config, hold, joining, encrypted]() mutable {
        if (m_s.trace) m_s.trace("finish");
        struct Outcome {
            bool ok = false;
            QString problem;
            QByteArray driveKey;
        };
        Outcome out;
        std::vector<QString> secretsWritten;
        std::vector<std::string> keysWritten;
        std::unique_ptr<ObjectStore> store;
        auto rollback = [&] {
            for (const std::string &k : keysWritten)
                if (store) store->remove(k);
            for (const QString &n : secretsWritten) m_s.secrets->remove(n);
        };
        auto fail = [&](const QString &why) {
            rollback();
            out.problem = why;
        };
        auto secretFailure = [](SecretError e) {
            return e == SecretError::NoStoreAvailable
                       ? say("This computer's password store is not there any more, so JeffDrive could not keep your keys. Nothing was set up.")
                       : storeProblemSentence(e);
        };
        do {
            if (encrypted && hold) out.driveKey = packDriveKey(hold->key.drive.key, hold->key.drive.sequence);
            // 1. the keys, into the password store (a store that fails here costs nothing: nothing else is written yet)
            struct Item { const char *name; QString value; };
            std::vector<Item> items = {{secretnames::kAccessKey, config.accessKey}, {secretnames::kSecretKey, config.secretKey}};
            if (!out.driveKey.isEmpty()) items.push_back({secretnames::kDriveKey, QString::fromLatin1(out.driveKey.toBase64())});
            bool stored = true;
            for (const Item &it : items) {
                const SecretError e = m_s.secrets->write(QLatin1String(it.name), it.value);
                if (e != SecretError::None) {
                    fail(secretFailure(e));
                    stored = false;
                    break;
                }
                secretsWritten.push_back(QLatin1String(it.name));
            }
            if (!stored) break;
            // 2. the drive's key object, into the bucket (a new drive only)
            QString error;
            store = m_s.makeStore(config, &error);
            if (!store) {
                fail(say("JeffDrive could not open the bucket. Check the connection and try again."));
                break;
            }
            if (!joining) {
                auto existing = store->list("keys/", "", 1);
                auto journal = store->list(kJournalPrefix, "", 1);
                if (!existing.ok() || !journal.ok()) {
                    fail(say("JeffDrive could not reach the bucket. Check the connection and try again."));
                    break;
                }
                if (!existing.value.empty() || !journal.value.empty()) {
                    fail(say("A JeffDrive drive appeared in this bucket while you were setting up. Start again and add this computer to it."));
                    break;
                }
                if (encrypted) {
                    auto staged = hold->staging.list("keys/", "", 10);
                    bool copied = staged.ok() && !staged.value.empty();
                    for (const std::string &k : staged.value) {
                        auto bytes = hold->staging.get(k);
                        if (!bytes.ok() || !store->putIfAbsent(k, bytes.value).ok()) {
                            copied = false;
                            break;
                        }
                        keysWritten.push_back(k);
                    }
                    if (copied) copied = openWithRecoveryKey(*store, hold->key.recoveryText).ok();
                    if (!copied) {
                        fail(say("JeffDrive could not save the drive's key to the bucket. Nothing was set up."));
                        break;
                    }
                } else {
                    const KeyResult made = createUnencryptedDrive(*store);
                    if (!made.ok()) {
                        fail(say("JeffDrive could not save the drive to the bucket. Nothing was set up."));
                        break;
                    }
                    for (const std::string &k : store->list("keys/", "", 10).value) keysWritten.push_back(k);
                }
            }
            // 3. the folder
            if (!QDir().mkpath(config.folder)) {
                fail(say("JeffDrive could not make that folder. Choose another one."));
                break;
            }
            out.ok = true;
        } while (false);
        // (an unreadable plain-drive copy of the passphrase never leaves this function: only the drive's key is kept)
        post([this, out, config, rollbackKeys = keysWritten, secretsWritten]() mutable {
            --m_busy;
            if (!out.ok) {
                setProblem(out.problem);
                return;
            }
            if (!writeSettings(config)) {
                // the settings file could not be written: take everything back
                std::unique_ptr<ObjectStore> store = m_s.makeStore(config, nullptr);
                for (const std::string &k : rollbackKeys)
                    if (store) store->remove(k);
                for (const QString &n : secretsWritten) m_s.secrets->remove(n);
                setProblem(say("JeffDrive could not save its settings. Nothing was set up."));
                return;
            }
            config.driveKey = out.driveKey;
            m_result = config;
            m_done = true;
            m_secretHold.reset();
            goTo(SetupStep::Done);
            Q_EMIT finished(config);
            if (m_s.startDrive) m_s.startDrive(config);
        });
    });
}

bool SetupModel::writeSettings(const DriveConfig &c)
{
    QSettings *s = m_s.settings;
    if (!s) return false;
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
    return s->status() == QSettings::NoError;
}

} // namespace jd
