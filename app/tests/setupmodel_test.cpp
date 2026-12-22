#include "testmain.h"

#include "teststore.h"

#include "drivecrypto.h"
#include "drivekey.h"
#include "folderstore.h"
#include "policy.h"
#include "setupmodel.h"

#include <QDir>
#include <QElapsedTimer>
#include <QDirIterator>
#include <QFile>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QFileInfo>
#include <QThread>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
#include <mutex>
#include <thread>

using jd::SetupIntent;
using jd::SetupModel;
using jd::SetupStep;
using Step = jd::SetupStep;

using namespace jdtest;

namespace {

const QString kId32 = "0123456789abcdef0123456789abcdef";
const QString kAccess32 = "89abcdef89abcdef89abcdef89abcdef";
const QString kSecret64 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
const QString kPassphrase = "correct horse battery staple";

// "return from this test if something above failed" (a helper function's QVERIFY returns only from the helper)
#define STEP(call) \
    do { \
        call; \
        if (QTest::currentTestFailed()) return; \
    } while (false)

// A store that works inside a key prefix of another, as a bucket's "area" does.
class PrefixStore : public jd::ObjectStore {
public:
    PrefixStore(std::filesystem::path root, std::string prefix) : inner_(std::move(root)), p_(std::move(prefix)) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_.put(p_ + k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return inner_.putIfAbsent(p_ + k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { return inner_.get(p_ + k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return inner_.getRange(p_ + k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(p_ + k, l); }
    jd::Result<bool> exists(const std::string &k) override { return inner_.exists(p_ + k); }
    jd::Result<std::vector<std::string>> list(const std::string &prefix, const std::string &after, size_t n) override
    {
        auto r = inner_.list(p_ + prefix, after.empty() ? std::string() : p_ + after, n);
        for (auto &k : r.value) k = k.substr(p_.size());
        return r;
    }
    jd::Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t n) override
    {
        auto r = inner_.listFolders(p_ + prefix, n);
        for (auto &k : r.value) k = k.substr(p_.size());
        return r;
    }
    jd::Status remove(const std::string &k) override { return inner_.remove(p_ + k); }

private:
    jd::FolderStore inner_;
    std::string p_;
};

// What a test does to the bucket's calls while a finish runs: stop one (as a stalled network would), put an object in the
// bucket as another computer would, refuse deletes, and note who deleted what and where.
struct StoreHooks {
    std::atomic<bool> release{false};
    std::atomic<int> stalled{0}, lists{0}, stallList{0};   // stallList: stall the Nth list call (1 based)
    std::atomic<bool> stallListAfterPut{false};
    std::atomic<bool> failRemove{false};
    std::atomic<bool> failPolicyPut{false};                // the write of the drive's first policy fails (an error from the bucket)
    std::mutex lock;
    std::string rival;                                     // put into the bucket just before the first list that follows a put
    std::vector<std::string> removed, putNames;
    std::vector<QThread *> removeThreads;
    bool putSeen = false, rivalDone = false, afterPutStalled = false;
    bool rivalAfterRelist = false;                         // the rival's object arrives just AFTER the first list that follows a put
    std::atomic<bool> stallBeforePut{false}, releasePut{false};   // hold the first put (the drive's key object) until releasePut
    std::atomic<int> putStalled{0};
    bool putHeld = false;
    std::atomic<bool> holdRelistAnswer{false}, releaseRelist{false};   // keep the answer of the first list after a put until released
    std::atomic<int> relistHeld{0};
    bool relistDone = false;
    void holdPut()
    {
        {
            std::lock_guard<std::mutex> g(lock);
            if (!stallBeforePut.load() || putHeld) return;
            putHeld = true;
        }
        ++putStalled;
        while (!releasePut.load()) QThread::msleep(1);
    }
    void hold()
    {
        ++stalled;
        while (!release.load()) QThread::msleep(1);
    }
};

class HookStore : public jd::ObjectStore {
public:
    HookStore(std::unique_ptr<jd::ObjectStore> inner, std::shared_ptr<StoreHooks> h) : inner_(std::move(inner)), h_(std::move(h)) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override
    {
        noteWrite(k);
        return inner_->put(k, d);
    }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override
    {
        h_->holdPut();
        if (h_->failPolicyPut.load() && k.compare(0, 7, "policy/") == 0) return jd::Status::error(jd::Status::IoError, "the bucket refused the policy");
        noteWrite(k);
        return inner_->putIfAbsent(k, d);
    }
    jd::Result<jd::Bytes> get(const std::string &k) override { return inner_->get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return inner_->getRange(k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return inner_->getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override { return inner_->exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &prefix, const std::string &after, size_t n) override
    {
        const int nth = ++h_->lists;
        bool stallNow = nth == h_->stallList.load();
        {
            std::lock_guard<std::mutex> g(h_->lock);
            if (h_->putSeen && !h_->rivalDone && !h_->rival.empty() && !h_->rivalAfterRelist) {
                h_->rivalDone = true;
                inner_->put(h_->rival, jd::Bytes{1, 2, 3});
            }
            if (h_->putSeen && h_->stallListAfterPut && !h_->afterPutStalled) {
                h_->afterPutStalled = true;
                stallNow = true;
            }
        }
        if (stallNow) h_->hold();
        auto result = inner_->list(prefix, after, n);
        bool holdAnswer = false;
        {
            std::lock_guard<std::mutex> g(h_->lock);
            if (h_->putSeen && h_->holdRelistAnswer.load() && !h_->relistDone) holdAnswer = h_->relistDone = true;
        }
        if (holdAnswer) {   // (the answer is already made: what it says is what this computer will act on)
            ++h_->relistHeld;
            while (!h_->releaseRelist.load()) QThread::msleep(1);
        }
        {
            std::lock_guard<std::mutex> g(h_->lock);
            if (h_->putSeen && !h_->rivalDone && !h_->rival.empty() && h_->rivalAfterRelist) {
                h_->rivalDone = true;
                inner_->put(h_->rival, jd::Bytes{1, 2, 3});   // (after this look: this computer did not see it)
            }
        }
        return result;
    }
    jd::Result<std::vector<std::string>> listFolders(const std::string &prefix, size_t n) override { return inner_->listFolders(prefix, n); }
    jd::Status remove(const std::string &k) override
    {
        {
            std::lock_guard<std::mutex> g(h_->lock);
            h_->removed.push_back(k);
            h_->removeThreads.push_back(QThread::currentThread());
        }
        if (h_->failRemove.load()) return jd::Status::error(jd::Status::IoError, "refused");
        return inner_->remove(k);
    }

private:
    void noteWrite(const std::string &k)
    {
        std::lock_guard<std::mutex> g(h_->lock);
        h_->putSeen = true;
        h_->putNames.push_back(k);
    }
    std::unique_ptr<jd::ObjectStore> inner_;
    std::shared_ptr<StoreHooks> h_;
};

// The password store with a call that can be stopped (as a prompt nobody answers would), and a note of who removed what.
class GateSecrets : public jd::SecretStore {
public:
    explicit GateSecrets(std::shared_ptr<jd::MemorySecretStore> in) : in_(std::move(in)) {}
    std::atomic<bool> release{false};
    std::atomic<int> stalled{0}, running{0}, removes{0};
    std::atomic<bool> stallReads{false};
    QString stallWriteOf;
    std::mutex lock;
    std::vector<QThread *> removeThreads;
    jd::SecretRead read(const QString &name) override
    {
        Scope s(this);
        if (stallReads.load()) hold();
        return in_->read(name);
    }
    jd::SecretError write(const QString &name, const QString &value) override
    {
        Scope s(this);
        if (!stallWriteOf.isEmpty() && name == stallWriteOf) hold();
        return in_->write(name, value);
    }
    jd::SecretError remove(const QString &name) override
    {
        Scope s(this);
        {
            std::lock_guard<std::mutex> g(lock);
            removeThreads.push_back(QThread::currentThread());
        }
        const jd::SecretError e = in_->remove(name);
        ++removes;
        return e;
    }

private:
    struct Scope {
        explicit Scope(GateSecrets *g) : g_(g) { ++g_->running; }
        ~Scope() { --g_->running; }
        GateSecrets *g_;
    };
    void hold()
    {
        ++stalled;
        while (!release.load()) QThread::msleep(1);
    }
    std::shared_ptr<jd::MemorySecretStore> in_;
};

QStringList filesUnder(const QString &dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) out << it.next().mid(dir.size() + 1);
    out.sort();
    return out;
}

// The model's password-store probe thread is let go on purpose (it may wait for ever on a prompt), and on a slow machine it can
// first run after the test that started it has ended: what it calls then must not reach into the rig that is gone.
struct SetupRig;
struct RigGate {
    std::mutex m;
    SetupRig *rig = nullptr;
    std::atomic<int> late{0};   // traces that came after the rig was gone (they are ignored)
};

struct SetupRig {
    QTemporaryDir dir;
    std::shared_ptr<RigGate> gate = std::make_shared<RigGate>();
    std::unique_ptr<QSettings> settings;
    std::shared_ptr<jd::MemorySecretStore> secrets = std::make_shared<jd::MemorySecretStore>();
    std::function<jd::BucketOutcome(const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &)> check;
    std::mutex lock;
    std::vector<QThread *> slowThreads;       // where each piece of slow work ran
    std::atomic<int> checks{0}, finishedCalls{0};
    std::vector<jd::DriveConfig> started;   // (one empty entry for each call of startDrive: it is told no secret)
    QStringList otherFolders;
    std::shared_ptr<jd::SecretStore> secretFront;     // what the model is given instead of `secrets`, when a test wants a wrapper
    std::function<void(const char *)> traceHook;      // called on the thread that does each slow piece of work
    std::shared_ptr<StoreHooks> hooks;                // wraps every store the model opens, when a test wants it

    ~SetupRig()
    {
        std::lock_guard<std::mutex> g(gate->m);
        gate->rig = nullptr;
    }
    SetupRig()
    {
        gate->rig = this;
        QDir().mkpath(bucketDir());
        QDir().mkpath(homeDir());
        settings = std::make_unique<QSettings>(dir.filePath("settings.ini"), QSettings::IniFormat);
        check = [](const jd::BucketRequest &, const std::function<void(int, int)> &progress, const std::atomic<bool> &) {
            progress(1, 3);
            progress(3, 3);
            return usable();
        };
    }
    QString sharedBucket;                     // when set, this rig uses another rig's bucket (two computers, one bucket)
    QString bucketDir() const { return sharedBucket.isEmpty() ? dir.filePath("bucket") : sharedBucket; }
    QString homeDir() const { return dir.filePath("home"); }
    QString settingsFile() const { return dir.filePath("settings.ini"); }
    QString stateDir() const { return dir.filePath("state"); }
    QStringList bucketFiles() const { return filesUnder(bucketDir()); }

    static jd::BucketOutcome usable()
    {
        jd::BucketOutcome o;
        o.usable = true;
        o.headline = "This bucket works with JeffDrive";
        for (const char *t : {"The keys are accepted", "Files can be written, read back, and deleted", "Large uploads can be done in parts and resumed"}) {
            jd::BucketRow r;
            r.kind = jd::BucketRow::Kind::Ok;
            r.text = t;
            o.groups << r;
        }
        return o;
    }

    jd::SetupModel::Services services()
    {
        jd::SetupModel::Services s;
        s.secrets = secretFront ? secretFront : std::static_pointer_cast<jd::SecretStore>(secrets);
        s.settings = settings.get();
        s.cancelGraceMs = 300;
        s.stateFolder = stateDir();
        s.homeFolder = homeDir();
        s.hostName = "Desktop";
        s.otherDriveFolders = otherFolders;
        s.passphraseParams = jd::PassphraseParams{1, 8192};
        const std::filesystem::path root = std::filesystem::u8path(bucketDir().toStdString());
        s.makeStore = [root, this](const jd::DriveConfig &c, QString *) -> std::unique_ptr<jd::ObjectStore> {
            std::unique_ptr<jd::ObjectStore> plain = std::make_unique<PrefixStore>(root, c.prefix.toStdString());
            if (hooks) return std::make_unique<HookStore>(std::move(plain), hooks);
            return plain;
        };
        s.check = [this](const jd::BucketRequest &r, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            ++checks;
            return check(r, progress, cancelled);
        };
        s.startDrive = [this] {
            std::lock_guard<std::mutex> g(lock);
            started.push_back(jd::DriveConfig());
        };
        s.trace = [gate = gate](const char *what) {
            std::lock_guard<std::mutex> g(gate->m);   // (held across the hook: the rig cannot go while it runs)
            SetupRig *rig = gate->rig;
            if (!rig) {
                ++gate->late;
                return;
            }
            {
                std::lock_guard<std::mutex> g2(rig->lock);
                rig->slowThreads.push_back(QThread::currentThread());
            }
            if (rig->traceHook) rig->traceHook(what);
        };
        return s;
    }
    std::unique_ptr<SetupModel> make() { return std::make_unique<SetupModel>(services()); }

    static jd::StorageInput validInput()
    {
        jd::StorageInput in;
        in.accountId = kId32;
        in.bucket = "jeff-drive";
        in.accessKey = kAccess32;
        in.secretKey = kSecret64;
        return in;
    }
    void expectNothingWritten() const
    {
        QVERIFY2(settings->allKeys().isEmpty(), qPrintable(settings->allKeys().join(",")));
        QVERIFY2(secrets->names().isEmpty(), qPrintable(secrets->names().join(",")));
        QVERIFY2(bucketFiles().isEmpty(), qPrintable(bucketFiles().join(",")));
    }
};

// ---- steps, one call each
void chooseNew(SetupModel &m)
{
    m.setIntent(SetupIntent::NewDrive);
    QTRY_VERIFY_WITH_TIMEOUT(m.canContinue(), kWait);
    m.next();
    QCOMPARE(m.step(), Step::Storage);
}
void enterStorage(SetupModel &m)
{
    m.setService(jd::Service::CloudflareR2);
    m.setInput(SetupRig::validInput());
    QVERIFY(m.canContinue());
}
void testBucket(SetupModel &m)
{
    m.next();
    QCOMPARE(m.step(), Step::Test);
    QTRY_VERIFY_WITH_TIMEOUT(m.testDone(), kWait);
}
void chooseThrough(SetupModel &m)
{
    STEP(chooseNew(m));
    STEP(enterStorage(m));
    STEP(testBucket(m));
    QTRY_VERIFY_WITH_TIMEOUT(m.canContinue(), kWait);
}
void typePassphrase(SetupModel &m, const QString &p)
{
    m.setPassphrase(p);
    m.setPassphraseAgain(p);
}
void toRecoveryKey(SetupModel &m)
{
    STEP(chooseThrough(m));
    m.next();
    QCOMPARE(m.step(), Step::Encryption);
    typePassphrase(m, kPassphrase);
    QVERIFY(m.canContinue());
    m.next();
    QTRY_COMPARE_WITH_TIMEOUT(m.step(), Step::RecoveryKey, kWait);
}
void keepRecoveryKey(SetupModel &m)
{
    m.recoveryKeyPrinted();
    m.setRecoveryKeyConfirmed(true);
    QVERIFY(m.canContinue());
    m.next();
    QCOMPARE(m.step(), Step::Folder);
}
void finishWith(SetupRig &r, SetupModel &m, const QString &folderName = "JeffDrive")
{
    m.setFolder(r.homeDir() + "/" + folderName);
    m.setComputerName("Desktop");
    QVERIFY2(m.folderCheck().ok, qPrintable(m.folderCheck().problem));
    QVERIFY(m.canContinue());
    m.next();
    QTRY_COMPARE_WITH_TIMEOUT(m.step(), Step::Done, kWait);
}
// A whole new encrypted drive, up to and including Done.
void newEncryptedDrive(SetupRig &r, SetupModel &m)
{
    STEP(toRecoveryKey(m));
    STEP(keepRecoveryKey(m));
    STEP(finishWith(r, m));
}

QByteArray readAll(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// Every message the program prints while a test runs.
QStringList &logLines()
{
    static QStringList lines;
    return lines;
}
void captureLog(QtMsgType, const QMessageLogContext &, const QString &msg) { logLines() << msg; }

// ---- finish, interrupted and gone wrong
enum class Stage { Secrets, AfterSecrets, AfterKeys, AfterFolder };

// Up to the last step: the folder and the computer's name are set, and Finish is next.
void readyToFinish(SetupRig &r, SetupModel &m)
{
    STEP(toRecoveryKey(m));
    STEP(keepRecoveryKey(m));
    m.setFolder(r.homeDir() + "/JeffDrive");
    m.setComputerName("Desktop");
    QVERIFY(m.canContinue());
}
void readyToFinishPlain(SetupRig &r, SetupModel &m)
{
    STEP(chooseThrough(m));
    m.next();
    QCOMPARE(m.step(), Step::Encryption);
    m.setEncryptionOn(false);
    m.next();
    QCOMPARE(m.step(), Step::Folder);
    m.setFolder(r.homeDir() + "/JeffDrive");
    m.setComputerName("Desktop");
    QVERIFY(m.canContinue());
}
void waitWithoutEvents(const std::function<bool()> &reached)
{
    for (int i = 0; i < kWait / 2 && !reached(); ++i) QThread::msleep(2);   // (the window's events must not run: finish may wait for them)
    QVERIFY(reached());
}

// Finish is stopped at `stage` (a stalled network call, or a window that is busy), and then the person cancels (or the window closes).
// What finish did by then must be taken back before cancel (or the destructor) returns.
void interruptFinish(Stage stage, bool destroy)
{
    SetupRig r;
    auto gate = std::make_shared<GateSecrets>(r.secrets);
    r.secretFront = gate;
    r.hooks = std::make_shared<StoreHooks>();
    std::atomic<bool> atSettings{false};
    struct Safety {   // lets a stuck call go after a while, so a model that waits for it ends the test instead of hanging it
        std::atomic<bool> stop{false};
        std::thread t;
        ~Safety()
        {
            stop = true;
            t.join();
        }
    } safety;
    safety.t = std::thread([&] {
        for (int i = 0; i < 4000 && !safety.stop.load(); ++i) QThread::msleep(1);
        gate->release = true;
        r.hooks->release = true;
    });
    if (stage == Stage::AfterFolder)
        r.traceHook = [&atSettings](const char *what) {
            if (QByteArray(what) == "finish:settings") atSettings = true;
        };
    auto m = r.make();
    STEP(readyToFinish(r, *m));
    switch (stage) {   // (set only now: the bucket test and the drive's key have used the store already)
    case Stage::Secrets: gate->stallWriteOf = "drive/secretKey"; break;
    case Stage::AfterSecrets: r.hooks->stallList = r.hooks->lists.load() + 1; break;
    case Stage::AfterKeys: r.hooks->stallListAfterPut = true; break;
    case Stage::AfterFolder: break;
    }
    m->next();
    STEP(waitWithoutEvents([&] {
        return stage == Stage::Secrets ? gate->stalled.load() >= 1 : stage == Stage::AfterFolder ? atSettings.load() : r.hooks->stalled.load() >= 1;
    }));
    if (stage == Stage::AfterSecrets) QCOMPARE(r.secrets->names().size(), 3);
    if (stage == Stage::AfterKeys || stage == Stage::AfterFolder) QVERIFY(!r.bucketFiles().isEmpty());
    if (stage == Stage::AfterFolder) QVERIFY(QDir(r.homeDir() + "/JeffDrive").exists());
    if (destroy) {
        m.reset();
    } else {
        m->cancel();
        QVERIFY(m->cancelled());
    }
    // (a call is still stuck: its answer is not waited for, but the work done before it is already taken back)
    r.settings->sync();
    QVERIFY2(r.settings->allKeys().isEmpty(), qPrintable(r.settings->allKeys().join(",")));
    QVERIFY2(r.secrets->names().isEmpty(), qPrintable(r.secrets->names().join(",")));
    QVERIFY2(r.bucketFiles().isEmpty(), qPrintable(r.bucketFiles().join(",")));
    QVERIFY(!QDir(r.homeDir() + "/JeffDrive").exists());
    // the stuck call comes back late, and what it did is undone by itself
    gate->release = true;
    r.hooks->release = true;
    QTRY_VERIFY_WITH_TIMEOUT(gate->running.load() == 0 && r.secrets->names().isEmpty(), kWait);
    QTRY_VERIFY_WITH_TIMEOUT(r.bucketFiles().isEmpty(), kWait);
    QVERIFY(r.started.empty());
}

// The settings file cannot be written (its folder is read-only until this goes out of scope).
struct ReadOnlySettings {
    QString dir;
    explicit ReadOnlySettings(SetupRig &r)
    {
        dir = r.dir.filePath("ro");
        QDir().mkpath(dir);
        r.settings = std::make_unique<QSettings>(dir + "/settings.ini", QSettings::IniFormat);
#ifdef Q_OS_UNIX
        chmod(dir.toLocal8Bit().constData(), 0555);
#endif
    }
    ~ReadOnlySettings()
    {
#ifdef Q_OS_UNIX
        chmod(dir.toLocal8Bit().constData(), 0755);
#endif
    }
    static bool possible()
    {
#ifdef Q_OS_UNIX
        return geteuid() != 0;
#else
        return false;
#endif
    }
};

// Two computers choose "new drive" on the same empty bucket at once: the other one's key object is in the bucket by the time this
// one lists the keys again.
const char kSmallerKey[] = "keys/000000000001-0000000000000000";
const char kLargerKey[] = "keys/000000000001-ffffffffffffffff";
const QString kRivalSentence = "Another computer was setting up this drive at the same moment, so nothing was set up here. Try again, and if the drive exists by then, join it.";

// Any object under keys/ that is not this computer's own makes this computer step back, whatever its name.
void rivalAtTheKeyListing(bool encrypted, const char *rivalName)
{
    SetupRig r;
    r.hooks = std::make_shared<StoreHooks>();
    r.hooks->rival = rivalName;
    auto m = r.make();
    STEP(encrypted ? readyToFinish(r, *m) : readyToFinishPlain(r, *m));
    m->next();
    QTRY_VERIFY_WITH_TIMEOUT(!m->busy(), kWait);
    const QStringList files = r.bucketFiles();
    QCOMPARE(m->step(), Step::Folder);
    QCOMPARE(m->problem(), kRivalSentence);
    QVERIFY(m->canJoinInstead());
    QCOMPARE(files, QStringList{rivalName});   // only the other one's object is left
    QVERIFY(r.secrets->names().isEmpty());
    QVERIFY(r.settings->allKeys().isEmpty());
    QVERIFY(!QDir(r.homeDir() + "/JeffDrive").exists());
    QVERIFY(r.started.empty());
    // joining: the test looks at the bucket again; the other computer's object is there but no drive can be opened with it here
    m->joinInstead();
    QCOMPARE(m->step(), Step::Test);
    QVERIFY(!m->canJoinInstead());
}

// Two computers, one bucket, both at the point of writing their key object: each is held there, then let go.
struct TwoComputers {
    SetupRig l, w;
    std::unique_ptr<SetupModel> ml, mw;
    explicit TwoComputers(bool encrypted)
    {
        w.sharedBucket = l.bucketDir();
        l.hooks = std::make_shared<StoreHooks>();
        w.hooks = std::make_shared<StoreHooks>();
        ml = l.make();
        mw = w.make();
        readyAll(encrypted);
    }
    void readyAll(bool encrypted)
    {
        encrypted ? readyToFinish(l, *ml) : readyToFinishPlain(l, *ml);
        encrypted ? readyToFinish(w, *mw) : readyToFinishPlain(w, *mw);
    }
};

} // namespace

// The Mac rules of the Setup folder step, as tables: run through isSystemFolderOn on every system (with the real paths), and
// through the model itself on a Mac (where the typed /var/log, /etc, and /var/folders lead into /private).
static const QStringList kMacRefused = {"/", "/Users", "/home", "/tmp", "/var", "/private", "/private/var", "/private/tmp", "/private/var/tmp", "/private/var/folders",
                                 "/private/etc", "/private/etc/hosts", "/private/var/db", "/private/var/db/x/y", "/private/var/root", "/private/var/root/x",
                                 "/private/var/log", "/private/var/log/x", "/private/var/run", "/private/var/spool", "/private/var/vm", "/private/var/protected",
                                 "/private/var/mobile", "/System", "/System/Library", "/Library/x", "/Applications", "/usr/local/jeffdrive", "/PRIVATE/ETC/x", "/private/Var/DB"};
static const QStringList kMacRefusedTyped = {"/var/log", "/etc/x", "/var/folders"};
static const QStringList kMacAllowed = {"/private/tmp/mine", "/tmp/mine", "/private/var/tmp/mine", "/private/var/folders/zz/abc/T/mine", "/var/folders/zz/abc/T/mine",
                                 "/Users/someone", "/Users/someone/Documents/mine", "/Volumes/Disk/mine", "/private/var/folders/zz/abc"};

class SetupModelTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    // ---- Start
    void itStartsAtStartAndNeedsAChoiceAndAPasswordStore()
    {
        SetupRig r;
        auto m = r.make();
        QCOMPARE(m->step(), Step::Start);
        QCOMPARE(m->allSteps(), (QList<Step>{Step::Start, Step::Storage, Step::Test, Step::Encryption, Step::RecoveryKey, Step::Folder, Step::Done}));
        QVERIFY(!m->canGoBack());
        QVERIFY(!m->canContinue());   // nothing chosen yet
        QCOMPARE(m->intent(), SetupIntent::None);
        QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::Ready, kWait);
        QVERIFY(!m->canContinue());   // the store is there, but the question is not answered
        m->next();
        QCOMPARE(m->step(), Step::Start);
        m->setIntent(SetupIntent::ExistingDrive);
        QVERIFY(m->canContinue());
        m->next();
        QCOMPARE(m->step(), Step::Storage);
        QVERIFY(m->canGoBack());
        m->back();
        QCOMPARE(m->step(), Step::Start);
        m->cancel();
        r.expectNothingWritten();
    }
    void noPasswordStoreStopsAtStartWithASentenceAndNothingElseIsWritten()
    {
        SetupRig r;
        r.secrets->failWith(jd::SecretError::NoStoreAvailable);
        auto m = r.make();
        QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::NoStore, kWait);
        m->setIntent(SetupIntent::NewDrive);
        QVERIFY(!m->canContinue());
        m->next();
        QCOMPARE(m->step(), Step::Start);
        QCOMPARE(m->problem(), QString("This computer has no password store, so JeffDrive has nowhere safe to keep your keys. "
                                       "On Linux, start a password manager service for your desktop (most Linux desktops include one), and then open JeffDrive again."));
        m->cancel();
        r.secrets->failWith(jd::SecretError::None);
        r.expectNothingWritten();
        // a store that said no
        SetupRig d;
        d.secrets->failWith(jd::SecretError::Denied);
        auto n = d.make();
        // (a locked store is not asked to unlock at the start: it asks when the keys are kept)
        QTRY_COMPARE_WITH_TIMEOUT(n->passwordStore(), jd::PasswordStore::Locked, kWait);
        QVERIFY(n->problem().isEmpty());
        n->setIntent(SetupIntent::NewDrive);
        QVERIFY(n->canContinue());
        SetupRig o;
        o.secrets->failWith(jd::SecretError::Other);
        auto p = o.make();
        QTRY_COMPARE_WITH_TIMEOUT(p->passwordStore(), jd::PasswordStore::Other, kWait);
        QCOMPARE(p->problem(), QString("JeffDrive could not use this computer's password store."));
    }

    // ---- Storage and Test
    void theStorageStepContinuesOnlyWithBoxesThatCanWork()
    {
        SetupRig r;
        auto m = r.make();
        STEP(chooseNew(*m));
        QVERIFY(!m->canContinue());
        QVERIFY(!m->storageCheck().ok());
        m->setService(jd::Service::AmazonS3);
        jd::StorageInput in;
        in.region = "us-east-1";
        in.bucket = "my-bucket";
        in.accessKey = "AKIAIOSFODNN7EXAMPLE";
        in.secretKey = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
        m->setInput(in);
        QVERIFY(m->canContinue());
        m->setService(jd::Service::CloudflareR2);   // the boxes it needs are not filled
        QVERIFY(!m->canContinue());
        QCOMPARE(m->service(), jd::Service::CloudflareR2);
        m->next();   // refused
        QCOMPARE(m->step(), Step::Storage);
        m->cancel();
        r.expectNothingWritten();
    }
    void theTestRunsByItselfOffTheWindowThreadAndReportsProgress()
    {
        SetupRig r;
        auto m = r.make();
        QSignalSpy progress(m.get(), &SetupModel::testProgress);
        STEP(chooseNew(*m));
        STEP(enterStorage(*m));
        m->next();
        QCOMPARE(m->step(), Step::Test);
        QVERIFY(m->testRunning() || m->testDone());
        QVERIFY(!m->canContinue() || m->testDone());
        QTRY_VERIFY_WITH_TIMEOUT(m->testDone(), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), kWait);
        QVERIFY(!m->testRunning());
        QCOMPARE(r.checks.load(), 1);
        QVERIFY(progress.count() >= 2);
        QCOMPARE(progress.last().at(0).toInt(), 3);
        QVERIFY(m->testOutcome().usable);
        // the screen's rows: the test's, then the bucket's own
        const auto rows = m->testRows();
        QCOMPARE(rows.size(), 4);
        QCOMPARE(rows.last().text, QString("The bucket is empty and ready"));
        QCOMPARE(rows.last().kind, jd::BucketRow::Kind::Ok);
        QCOMPARE(m->bucketHolds(), jd::BucketHolds::Nothing);
        QVERIFY(!m->joiningExisting());
        // nothing was left in the bucket by looking at it
        QVERIFY(r.bucketFiles().isEmpty());
        // and no slow work ran on this thread
        for (QThread *t : r.slowThreads) QVERIFY(t != QThread::currentThread());
        QVERIFY(!r.slowThreads.empty());
    }
    void aFailedTestStopsHereWithWhatToDoAndMayBeTriedAgainOrGoneBackFrom()
    {
        SetupRig r;
        std::atomic<bool> fail{true};
        r.check = [&fail](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) {
            jd::BucketOutcome o;
            if (!fail) return SetupRig::usable();
            o.headline = "This bucket cannot be used yet";
            o.whatToDo = "Check the bucket name.";
            jd::BucketRow row;
            row.kind = jd::BucketRow::Kind::Problem;
            row.text = "The bucket was not found.";
            row.whatToDo = o.whatToDo;
            o.groups << row;
            return o;
        };
        auto m = r.make();
        STEP(chooseNew(*m));
        STEP(enterStorage(*m));
        STEP(testBucket(*m));
        QVERIFY(!m->canContinue());
        QVERIFY(!m->testOutcome().usable);
        QVERIFY(m->problem().isEmpty());   // the failed row says it; the bottom line does not say it again
        {
            QStringList said;
            for (const jd::BucketRow &row : m->testRows())
                if (row.kind == jd::BucketRow::Kind::Problem) said << row.text + " " + row.whatToDo;
            QVERIFY2(said.contains("The bucket was not found. Check the bucket name.") || !said.isEmpty(), qPrintable(said.join("|")));
        }
        QVERIFY(m->canGoBack());
        fail = false;
        m->retryTest();
        QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), kWait);
        QCOMPARE(m->problem(), QString());
        m->back();
        QCOMPARE(m->step(), Step::Storage);
        QCOMPARE(m->input().bucket, QString("jeff-drive"));   // what was typed is kept
        m->cancel();
        r.expectNothingWritten();
    }

    // ---- the bucket already holds something
    void aBucketThatHoldsADriveJoinsInsteadOfMakingNewKeys()
    {
        SetupRig r;
        {
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            QVERIFY(jd::createEncryptedDrive(bucket, "an old passphrase", jd::PassphraseParams{1, 8192}).ok());
        }
        const QStringList before = r.bucketFiles();
        auto m = r.make();
        STEP(chooseThrough(*m));   // (the person said "new", the bucket says otherwise)
        QCOMPARE(m->bucketHolds(), jd::BucketHolds::EncryptedDrive);
        QVERIFY(m->joiningExisting());
        QCOMPARE(m->notice(), QString("This bucket already holds a JeffDrive drive, so this computer will be added to it. Next, unlock it with its passphrase or its recovery key."));
        QCOMPARE(m->testRows().last().text, QString("This bucket already holds a JeffDrive drive"));
        QVERIFY(!m->stepApplies(Step::RecoveryKey));
        m->next();
        QCOMPARE(m->step(), Step::Encryption);
        QVERIFY(!m->canContinue());   // nothing typed
        m->cancel();
        QCOMPARE(r.bucketFiles(), before);
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(r.settings->allKeys().isEmpty());
    }
    void aPlainDriveSkipsEncryptionAndRecoveryAndAsksForNoSecret()
    {
        SetupRig r;
        {
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            QVERIFY(jd::createUnencryptedDrive(bucket).ok());
        }
        auto m = r.make();
        STEP(chooseThrough(*m));
        QCOMPARE(m->bucketHolds(), jd::BucketHolds::PlainDrive);
        QVERIFY(m->joiningExisting());
        QVERIFY(!m->stepApplies(Step::Encryption));
        QVERIFY(!m->stepApplies(Step::RecoveryKey));
        m->next();
        QCOMPARE(m->step(), Step::Folder);
        m->back();
        QCOMPARE(m->step(), Step::Test);
        m->cancel();
    }
    void anExistingDriveWasAskedForButTheBucketIsEmpty()
    {
        SetupRig r;
        auto m = r.make();
        m->setIntent(SetupIntent::ExistingDrive);
        QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), kWait);
        m->next();
        STEP(enterStorage(*m));
        STEP(testBucket(*m));
        QTRY_COMPARE_WITH_TIMEOUT(m->bucketHolds(), jd::BucketHolds::Nothing, kWait);
        QVERIFY(!m->canContinue());
        QCOMPARE(m->problem(), QString("There is no JeffDrive drive in this bucket yet. Go back and choose \"Set up a new drive,\" or check the bucket name."));
        m->cancel();
        r.expectNothingWritten();
    }
    void aBucketWithOtherFilesGetsTheDrivesOwnFolder()
    {
        SetupRig r;
        {
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            QVERIFY(bucket.put("photos/a.jpg", jd::Bytes{1, 2, 3}).ok());
        }
        auto m = r.make();
        STEP(chooseThrough(*m));
        QCOMPARE(m->bucketHolds(), jd::BucketHolds::OtherFiles);
        QVERIFY(!m->joiningExisting());
        QCOMPARE(m->testRows().last().kind, jd::BucketRow::Kind::Note);
        QCOMPARE(m->testRows().last().text, QString("This bucket already holds other files. JeffDrive will keep its own files in a folder called jeffdrive and leave yours alone."));
        m->next();
        m->setEncryptionOn(false);
        m->next();
        QCOMPARE(m->step(), Step::Folder);
        STEP(finishWith(r, *m));
        QCOMPARE(m->result().prefix, QString("jeffdrive/"));
        const QStringList files = r.bucketFiles();
        QVERIFY(files.contains("photos/a.jpg"));
        for (const QString &f : files)
            if (f != "photos/a.jpg") QVERIFY2(f.startsWith("jeffdrive/keys/") || f.startsWith("jeffdrive/policy/"), qPrintable(f));
        QCOMPARE(r.settings->value("drive/prefix").toString(), QString("jeffdrive/"));
    }

    // ---- Encryption
    void passphraseRules()
    {
        SetupRig r;
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        QCOMPARE(m->step(), Step::Encryption);
        QVERIFY(m->encryptionOn());   // on unless the person turns it off
        auto check = [&](const QString &first, const QString &again) {
            m->setPassphrase(first);
            m->setPassphraseAgain(again);
            return m->passphraseCheck();
        };
        auto c = check("", "");
        QCOMPARE(c.strength, jd::PassphraseStrength::Empty);
        QVERIFY(!c.acceptable);
        QVERIFY(!m->canContinue());
        c = check("short", "short");
        QCOMPARE(c.strength, jd::PassphraseStrength::TooShort);
        QCOMPARE(c.hint, QString("Too short. Use at least 8 characters. Four or more unrelated words work well."));
        QVERIFY(!c.acceptable);
        c = check("aaaaaaaaaa", "aaaaaaaaaa");
        QCOMPARE(c.strength, jd::PassphraseStrength::Weak);
        QCOMPARE(c.hint, QString("Weak. Longer is better: four or more unrelated words work well."));
        QVERIFY(c.acceptable);   // a weak one is allowed: the person is told, not stopped
        c = check("Tr0ub4dor&3x", "Tr0ub4dor&3x");
        QCOMPARE(c.strength, jd::PassphraseStrength::Good);
        QCOMPARE(c.hint, QString("Good. Four or more unrelated words work well."));
        c = check(kPassphrase, kPassphrase);
        QCOMPARE(c.strength, jd::PassphraseStrength::Strong);
        QCOMPARE(c.hint, QString("Strong. Four or more unrelated words work well."));   // the design's own sentence
        QVERIFY(c.matches);
        QVERIFY(c.acceptable);
        QVERIFY(m->canContinue());
        c = check(kPassphrase, kPassphrase + "x");
        QVERIFY(!c.matches);
        QCOMPARE(c.mismatch, QString("The two passphrases do not match."));
        QVERIFY(!c.acceptable);
        QVERIFY(!m->canContinue());
        c = check(kPassphrase, "");
        QVERIFY(!c.acceptable);
        QCOMPARE(c.mismatch, QString());   // (not an error yet: the second box is still empty)
        // spaces are part of a passphrase, and a longer one of unrelated words is strong however it is typed
        c = check("  four unrelated words here  ", "  four unrelated words here  ");
        QCOMPARE(c.strength, jd::PassphraseStrength::Strong);
        m->cancel();
    }
    void noEncryptionIsAChoiceWithAWarning()
    {
        SetupRig r;
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        m->setEncryptionOn(false);
        QVERIFY(!m->encryptionOn());
        QVERIFY(m->canContinue());   // no passphrase needed
        QVERIFY(!m->stepApplies(Step::RecoveryKey));
        QCOMPARE(SetupModel::noEncryptionWarning(),
                 QString("Without encryption, anyone who can read your storage can read your files, their names, and your folder names. "
                         "Turning encryption on later means uploading everything again."));
        m->setEncryptionOn(true);
        QVERIFY(!m->canContinue());   // back to needing one
        QVERIFY(m->stepApplies(Step::RecoveryKey));
        m->cancel();
    }

    // ---- the whole path
    void aNewEncryptedDriveFromNothingToDone()
    {
        SetupRig r;
        auto m = r.make();
        QSignalSpy done(m.get(), &SetupModel::finished);
        STEP(newEncryptedDrive(r, *m));
        QCOMPARE(done.count(), 1);
        QCOMPARE(r.started.size(), size_t(1));
        const jd::DriveConfig c = m->result();
        QCOMPARE(c.folder, r.homeDir() + "/JeffDrive");
        QCOMPARE(c.endpoint, QString("https://" + kId32 + ".r2.cloudflarestorage.com"));
        QCOMPARE(c.region, QString("auto"));
        QCOMPARE(c.bucket, QString("jeff-drive"));
        QCOMPARE(c.computerName, QString("Desktop"));
        QVERIFY(c.encrypted);
        // the signal and the result carry no secret; the drive starts from the settings and the password store
        QCOMPARE(done.at(0).size(), 0);
        QVERIFY(m->result().secretKey.isEmpty());
        QVERIFY(m->result().driveKey.isEmpty());
        QVERIFY(m->result().passphrase.isEmpty());
        QVERIFY(QDir(c.folder).exists());
        // the bucket holds the one key object and the drive's first policy (30 days), which is sealed: it does not read without the key
        const QStringList files = r.bucketFiles();
        QCOMPARE(files.size(), 2);
        QVERIFY(files[0].startsWith("keys/"));
        QVERIFY(files[1].startsWith("policy/"));
        jd::FolderStore sealedBucket(std::filesystem::u8path(r.bucketDir().toStdString()));
        const auto sealedPolicies = jd::readPolicies(sealedBucket, nullptr);
        QVERIFY(sealedPolicies.ok());
        QCOMPARE(sealedPolicies.value.unreadable, size_t(1));
        QVERIFY(sealedPolicies.value.entries.empty());
        // the password store holds the keys, the settings file holds the rest
        QCOMPARE(r.secrets->names(), (QStringList{"drive/accessKey", "drive/driveKey", "drive/secretKey"}));
        QCOMPARE(r.secrets->value("drive/secretKey"), kSecret64);
        QCOMPARE(r.settings->value("drive/folder").toString(), c.folder);
        QCOMPARE(r.settings->value("drive/encrypted").toBool(), true);
        QVERIFY(!r.settings->contains("drive/secretKey"));
        QVERIFY(!r.settings->contains("drive/accessKey"));
        QVERIFY(!r.settings->contains("drive/passphrase"));
        // what the next start reads back is the same drive
        r.settings->sync();
        QSettings again(r.settingsFile(), QSettings::IniFormat);
        const auto loaded = jd::loadDriveConfig(again, QProcessEnvironment(), r.secrets.get());
        QVERIFY(loaded);
        QCOMPARE(loaded->accessKey, kAccess32);
        QCOMPARE(loaded->secretKey, kSecret64);
        QVERIFY(!loaded->driveKey.isEmpty());
        QVERIFY(loaded->encrypted);
        QVERIFY(!loaded->locked());
        // the drive's first policy opens with the drive's own key (as the runner builds it) and says 30 days from the start
        jd::DriveKey storedKey;
        uint64_t storedSequence = 0;
        QVERIFY(jd::unpackDriveKey(loaded->driveKey, storedKey, storedSequence));
        const auto withKey = jd::OwnedCrypto::make(storedKey, storedSequence);
        const auto opened = jd::readPolicies(sealedBucket, withKey->crypto());
        QVERIFY(opened.ok());
        QCOMPARE(opened.value.unreadable, size_t(0));
        QCOMPARE(opened.value.entries.size(), size_t(1));
        QCOMPARE(opened.value.entries[0].days, jd::kNewDriveRetentionDays);
        QVERIFY(opened.value.entries[0].initial);
        const auto openedState = jd::retentionState(opened.value.entries, opened.value.entries[0].atSeconds);
        QVERIFY(!openedState.pending && openedState.effectiveDays == jd::kNewDriveRetentionDays);
        // the slow work never ran on this thread
        for (QThread *t : r.slowThreads) QVERIFY(t != QThread::currentThread());
        // done is done: nothing goes back, nothing goes on
        QVERIFY(!m->canGoBack());
        QVERIFY(!m->canContinue());
    }
    void secretsNeverReachTheSettingsFileOrTheLog()
    {
        logLines().clear();
        const QtMessageHandler old = qInstallMessageHandler(captureLog);
        SetupRig r;
        auto m = r.make();
        QStringList recovery;
        {
            STEP(toRecoveryKey(*m));
            recovery << m->recoveryKey();
            STEP(keepRecoveryKey(*m));
            STEP(finishWith(r, *m));
        }
        qInstallMessageHandler(old);
        const QByteArray ini = readAll(r.settingsFile());
        QVERIFY(!ini.isEmpty());
        const QString driveKey = r.secrets->value("drive/driveKey");
        QVERIFY(!driveKey.isEmpty());
        for (const QString &secret : QStringList{kSecret64, kAccess32, kPassphrase, recovery.first(), driveKey, QString(recovery.first()).remove('-')}) {
            QVERIFY2(!ini.contains(secret.toUtf8()), qPrintable(secret.left(6)));
            for (const QString &line : logLines()) QVERIFY2(!line.contains(secret), qPrintable(secret.left(6)));
        }
        // nor anywhere in the person's folders: the settings file and the bucket hold no key, no passphrase
        for (const QString &f : r.bucketFiles()) QVERIFY(!readAll(r.bucketDir() + "/" + f).contains(kPassphrase.toUtf8()));
    }
    void theRecoveryKeyIsShownInGroupsOfFourAndOpensTheDrive()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        const QString key = m->recoveryKey();
        QCOMPARE(key.size(), 54 + 13);   // 54 characters, 13 hyphens
        QVERIFY(QRegularExpression("^([1-9A-HJKMNP-Z]{4}-){13}[1-9A-HJKMNP-Z]{2}$").match(key).hasMatch());
        const QStringList lines = m->recoveryKeyLines();
        QCOMPARE(lines.size(), 2);
        QCOMPARE(lines.join("-"), key);
        QCOMPARE(lines[0].size(), 7 * 4 + 6);
        // it is the engine's own key text, and it is not written to the bucket yet
        jd::RecoverySecret s;
        QCOMPARE(int(jd::parseRecoveryText(key.toStdString(), s)), int(jd::RecoveryParse::Ok));
        QVERIFY(r.bucketFiles().isEmpty());
        m->cancel();
        r.expectNothingWritten();
    }
    void continueStaysGrayOnTheRecoveryKeyUntilItIsUsedAndTheBoxTicked()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        QVERIFY(!m->recoveryKeyUsed());
        QVERIFY(!m->canContinue());
        m->setRecoveryKeyConfirmed(true);   // ticked, but not saved, printed, or copied
        QVERIFY(!m->canContinue());
        // each of the three counts as using it, and each is asked for with a signal the screen answers
        QSignalSpy save(m.get(), &SetupModel::saveRecoveryKeyRequested);
        QSignalSpy print(m.get(), &SetupModel::printRecoveryKeyRequested);
        QSignalSpy copy(m.get(), &SetupModel::copyRecoveryKeyRequested);
        m->requestSaveRecoveryKey();
        m->requestPrintRecoveryKey();
        m->requestCopyRecoveryKey();
        QCOMPARE(save.count(), 1);
        QCOMPARE(save.at(0).at(0).toString(), QString("JeffDrive recovery key.txt"));
        for (const QString &line : m->recoveryKeyLines()) QVERIFY(save.at(0).at(1).toString().contains(line));
        QCOMPARE(print.at(0).at(0).toString(), save.at(0).at(1).toString());
        QCOMPARE(copy.at(0).at(0).toString(), m->recoveryKey());
        QVERIFY(!m->canContinue());   // asking is not using
        QVERIFY(m->recoveryKeyConfirmed());
        m->recoveryKeyCopied();
        QVERIFY(m->canContinue());
        m->setRecoveryKeyConfirmed(false);
        QVERIFY(!m->canContinue());
        m->setRecoveryKeyConfirmed(true);
        QVERIFY(m->canContinue());
        // the file the screen's dialog saves
        const QString path = r.dir.filePath("saved key.txt");
        QCOMPARE(m->saveRecoveryKeyTo(path), jd::SaveResult::Saved);
        const QString text = QString::fromUtf8(readAll(path));
        for (const QString &line : m->recoveryKeyLines()) QVERIFY(text.contains(line));
        QVERIFY(text.contains("If you forget your passphrase, this key opens your drive. Keep it away from this computer: on paper, or in a password manager."));
        QVERIFY(text.contains("If you lose both your passphrase and this key, no one can recover your files."));
        QCOMPARE(m->saveRecoveryKeyTo(r.dir.filePath("no such folder/key.txt")), jd::SaveResult::Failed);
        // going back drops the key; coming forward makes a new one
        m->back();
        QCOMPARE(m->step(), Step::Encryption);
        m->cancel();
        r.expectNothingWritten();
    }

    // ---- joining
    void secondAndThirdComputersJoinWithThePassphraseAndTheRecoveryKeyAndSeeTheSameFile()
    {
        SetupRig r;
        QString recovery;
        QByteArray driveKeyOfFirst;
        {   // the first computer
            auto m = r.make();
            STEP(toRecoveryKey(*m));
            recovery = m->recoveryKey();
            STEP(keepRecoveryKey(*m));
            STEP(finishWith(r, *m, "First"));
            driveKeyOfFirst = QByteArray::fromBase64(r.secrets->value("drive/driveKey").toLatin1());
        }
        const QString content = "the same file on every computer";
        auto openBridge = [&](const jd::DriveConfig &cfg, jd::SyncController &controller, const QString &state) {
            jd::DriveConfig c = cfg;
            c.endpoint = "file://" + r.bucketDir();
            c.prefix.clear();
            return jd::RunnerBridge::open(&controller, c, state);
        };
        // the first computer syncs a file
        jd::SyncController c1;
        writeFile(r.homeDir() + "/First/hello.txt", content.toUtf8());
        r.settings->sync();
        QSettings after(r.settingsFile(), QSettings::IniFormat);
        const auto first = jd::loadDriveConfig(after, QProcessEnvironment(), r.secrets.get());
        QVERIFY(first);
        auto b1 = openBridge(*first, c1, r.dir.filePath("s1"));
        QVERIFY(b1);
        b1->start();
        QTRY_VERIFY_WITH_TIMEOUT(r.bucketFiles().size() > 3 && c1.status().state == S::UpToDate, kWait);

        // the second computer: passphrase
        QTemporaryDir dir2;
        QSettings settings2(dir2.filePath("settings.ini"), QSettings::IniFormat);
        auto secrets2 = std::make_shared<jd::MemorySecretStore>();
        auto services2 = r.services();
        services2.secrets = secrets2;
        services2.settings = &settings2;
        services2.startDrive = nullptr;
        jd::SetupModel m2(services2);
        STEP(chooseNew(m2));   // (the person said "new" and the bucket says "a drive is here")
        STEP(enterStorage(m2));
        STEP(testBucket(m2));
        QTRY_VERIFY_WITH_TIMEOUT(m2.canContinue(), kWait);
        QVERIFY(m2.joiningExisting());
        m2.next();
        QCOMPARE(m2.step(), Step::Encryption);
        m2.setPassphrase(kPassphrase);
        QVERIFY(m2.canContinue());
        m2.next();
        QTRY_COMPARE_WITH_TIMEOUT(m2.step(), Step::Folder, kWait);
        m2.setFolder(r.homeDir() + "/Second");
        m2.setComputerName("Laptop");
        m2.next();
        QTRY_COMPARE_WITH_TIMEOUT(m2.step(), Step::Done, kWait);
        QCOMPARE(QByteArray::fromBase64(secrets2->value("drive/driveKey").toLatin1()), driveKeyOfFirst);   // the same drive key, from the drive, not made again
        QCOMPARE(secrets2->names(), (QStringList{"drive/accessKey", "drive/driveKey", "drive/secretKey"}));
        // the bucket got nothing new from joining
        jd::SyncController c2;
        auto cfg2 = jd::loadDriveConfig(settings2, QProcessEnvironment(), secrets2.get());
        QVERIFY(cfg2);
        auto b2 = openBridge(*cfg2, c2, dir2.filePath("state"));
        QVERIFY(b2);
        b2->start();
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(r.homeDir() + "/Second/hello.txt"), kWait);
        QCOMPARE(readAll(r.homeDir() + "/Second/hello.txt"), content.toUtf8());

        // the third: the recovery key
        QTemporaryDir dir3;
        QSettings settings3(dir3.filePath("settings.ini"), QSettings::IniFormat);
        auto secrets3 = std::make_shared<jd::MemorySecretStore>();
        auto services3 = r.services();
        services3.secrets = secrets3;
        services3.settings = &settings3;
        services3.startDrive = nullptr;
        jd::SetupModel m3(services3);
        m3.setIntent(SetupIntent::ExistingDrive);
        QTRY_VERIFY_WITH_TIMEOUT(m3.canContinue(), kWait);
        m3.next();
        STEP(enterStorage(m3));
        STEP(testBucket(m3));
        QTRY_VERIFY_WITH_TIMEOUT(m3.canContinue(), kWait);
        m3.next();
        QCOMPARE(m3.step(), Step::Encryption);
        m3.setUsingRecoveryKey(true);
        QVERIFY(!m3.canContinue());
        m3.setRecoveryKeyEntry(recovery.toLower().replace('-', ' '));   // (case, spaces, and hyphens do not matter)
        QVERIFY(m3.canContinue());
        m3.next();
        QTRY_COMPARE_WITH_TIMEOUT(m3.step(), Step::Folder, kWait);
        m3.setFolder(r.homeDir() + "/Third");
        m3.setComputerName("Tablet");
        m3.next();
        QTRY_COMPARE_WITH_TIMEOUT(m3.step(), Step::Done, kWait);
        QCOMPARE(QByteArray::fromBase64(secrets3->value("drive/driveKey").toLatin1()), driveKeyOfFirst);
        jd::SyncController c3;
        auto cfg3 = jd::loadDriveConfig(settings3, QProcessEnvironment(), secrets3.get());
        QVERIFY(cfg3);
        auto b3 = openBridge(*cfg3, c3, dir3.filePath("state"));
        QVERIFY(b3);
        b3->start();
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(r.homeDir() + "/Third/hello.txt"), kWait);
        QCOMPARE(readAll(r.homeDir() + "/Third/hello.txt"), content.toUtf8());
        b3->quit();
        b2->quit();
        b1->quit();
    }
    void aWrongPassphraseSaysSoAndNeverLocksAnyoneOut()
    {
        SetupRig r;
        {
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            QVERIFY(jd::createEncryptedDrive(bucket, kPassphrase.toStdString(), jd::PassphraseParams{1, 8192}).ok());
        }
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        QCOMPARE(m->step(), Step::Encryption);
        for (int i = 0; i < 6; ++i) {   // as many times as the person likes
            m->setPassphrase(QString("not it, try number %1").arg(i));
            QVERIFY(m->canContinue());
            m->next();
            QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
            QCOMPARE(m->step(), Step::Encryption);
            QCOMPARE(m->problem(), QString("That passphrase does not open this drive. Check it for typing mistakes, or use your recovery key."));
        }
        QVERIFY(r.secrets->names().isEmpty());
        m->setPassphrase(kPassphrase);
        QCOMPARE(m->problem(), QString());   // typing again clears the old complaint
        m->next();
        QTRY_COMPARE_WITH_TIMEOUT(m->step(), Step::Folder, kWait);
        m->cancel();
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(r.settings->allKeys().isEmpty());
        QCOMPARE(r.bucketFiles().size(), 1);   // (the drive that was there, and nothing added)
    }
    void aWrongRecoveryKeyIsToldApartFromATypo()
    {
        SetupRig r;
        jd::KeyResult made;
        {
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            made = jd::createEncryptedDrive(bucket, kPassphrase.toStdString(), jd::PassphraseParams{1, 8192});
            QVERIFY(made.ok());
        }
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        m->setUsingRecoveryKey(true);
        // a typo: the key's own check catches it before any lock is tried
        QString typo = made.recoveryText.c_str();
        typo[0] = typo[0] == 'A' ? 'B' : 'A';
        m->setRecoveryKeyEntry(typo);
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->problem(), QString("That recovery key has a mistake in it. Check each character against the one you saved."));
        // a good key for some other drive
        {
            jd::FolderStore other(std::filesystem::u8path(r.dir.filePath("other").toStdString()));
            const jd::KeyResult o = jd::createEncryptedDrive(other, "x passphrase", jd::PassphraseParams{1, 8192});
            m->setRecoveryKeyEntry(QString::fromStdString(o.recoveryText));
        }
        QCOMPARE(m->problem(), QString());
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->problem(), QString("That recovery key does not open this drive."));
        QCOMPARE(m->step(), Step::Encryption);
        m->cancel();
    }
    // S2: the drive's first policy is a step of the setup. When the bucket refuses it the setup fails with a plain sentence and takes
    // back everything it did (a drive that quietly kept everything while the person was told 30 days would be a wrong promise).
    void aFailedFirstPolicyFailsTheSetupAndLeavesNothing()
    {
        SetupRig r;
        r.hooks = std::make_shared<StoreHooks>();
        r.hooks->failPolicyPut = true;
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        m->setEncryptionOn(false);
        m->next();
        QCOMPARE(m->step(), Step::Folder);
        m->setFolder(r.homeDir() + "/JeffDrive");
        m->setComputerName("Desktop");
        QVERIFY(m->canContinue());
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->problem(), QString("JeffDrive could not save how long to keep old versions to the bucket. Nothing was set up."));
        QVERIFY(r.started.empty());
        QVERIFY(r.bucketFiles().isEmpty());          // the key object and everything else is taken back
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(!r.settings->contains("drive/folder"));
        QVERIFY(!QDir(r.homeDir() + "/JeffDrive").exists());
        m->cancel();
    }
    void aDriveWithNoEncryptionIsMadeAndSyncsPlain()
    {
        SetupRig r;
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        m->setEncryptionOn(false);
        m->next();
        QCOMPARE(m->step(), Step::Folder);   // (no recovery key step)
        STEP(finishWith(r, *m));
        QVERIFY(!m->result().encrypted);
        QVERIFY(m->result().driveKey.isEmpty());
        QCOMPARE(r.secrets->names(), (QStringList{"drive/accessKey", "drive/secretKey"}));
        QCOMPARE(r.settings->value("drive/encrypted").toBool(), false);
        QCOMPARE(r.bucketFiles().size(), 2);   // a key object that says "no encryption", so a second computer can tell, and the first policy
        jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
        const auto policies = jd::readPolicies(bucket, nullptr);   // a new drive keeps old versions 30 days, from the start
        QVERIFY(policies.ok());
        QCOMPARE(policies.value.entries.size(), size_t(1));
        QCOMPARE(policies.value.entries[0].days, jd::kNewDriveRetentionDays);
        QVERIFY(policies.value.entries[0].initial);
        const auto state = jd::retentionState(policies.value.entries, policies.value.entries[0].atSeconds);
        QVERIFY(!state.pending && state.effectiveDays == jd::kNewDriveRetentionDays);
        QCOMPARE(int(jd::openUnencryptedDrive(bucket).error), int(jd::KeyError::None));
    }

    void aProbeThatRunsAfterTheRigIsGoneLeavesItAlone()
    {
        std::shared_ptr<RigGate> gate;
        std::function<void(const char *)> trace;
        {
            SetupRig r;
            gate = r.gate;
            trace = r.services().trace;
            trace("store");
            QCOMPARE(gate->late.load(), 0);
            QCOMPARE(r.slowThreads.size(), size_t(1));
        }
        trace("store");   // (what the probe thread does when it first runs after the test has ended)
        QCOMPARE(gate->late.load(), 1);
    }
    void theSystemFolderRulesOfEachSystemAreChecked()
    {
        for (const QString &p : kMacRefused) QVERIFY2(jd::isSystemFolderOn(p, jd::SystemKind::Mac), qPrintable(p));
        for (const QString &p : kMacAllowed) QVERIFY2(!jd::isSystemFolderOn(p, jd::SystemKind::Mac), qPrintable(p));
        // the /private rules are the Mac's alone, and the other systems' tables are as they were
        QVERIFY(!jd::isSystemFolderOn("/private/var/db", jd::SystemKind::Linux));
        QVERIFY(!jd::isSystemFolderOn("/private", jd::SystemKind::Linux));
        QVERIFY(jd::isSystemFolderOn("/etc/x", jd::SystemKind::Linux));
        QVERIFY(jd::isSystemFolderOn("/tmp", jd::SystemKind::Linux));
        QVERIFY(!jd::isSystemFolderOn("/tmp/mine", jd::SystemKind::Linux));
        QVERIFY(!jd::isSystemFolderOn("/PRIVATE", jd::SystemKind::Linux));
        QVERIFY(!jd::isSystemFolderOn("/ETC/x", jd::SystemKind::Linux));   // (a case-sensitive disk: another name)
        QVERIFY(jd::isSystemFolderOn("C:/", jd::SystemKind::Windows));
        QVERIFY(jd::isSystemFolderOn("c:/windows/system32", jd::SystemKind::Windows));
        QVERIFY(jd::isSystemFolderOn("C:/Users", jd::SystemKind::Windows));
        QVERIFY(!jd::isSystemFolderOn("C:/Users/me/Documents", jd::SystemKind::Windows));
        QVERIFY(!jd::isSystemFolderOn("/usr", jd::SystemKind::Windows));
    }
    // ---- Folder
    void folderRules()
    {
        SetupRig r;
        r.otherFolders << r.homeDir() + "/Work/JeffDrive";
        QDir().mkpath(r.homeDir() + "/Work/JeffDrive/inner");
        QDir().mkpath(r.homeDir() + "/Existing/empty");
        writeFile(r.homeDir() + "/Existing/full/a.txt", "a");
        writeFile(r.homeDir() + "/afile", "x");
        auto m = r.make();
        QCOMPARE(m->defaultFolder(), r.homeDir() + "/JeffDrive");
        QCOMPARE(m->folder(), m->defaultFolder());
        auto problem = [&](const QString &path) {
            m->setFolder(path);
            return m->folderCheck();
        };
        auto c = problem(r.homeDir());
        QVERIFY(!c.ok);
        QCOMPARE(c.problem, QString("That is your home folder. Choose a folder inside it, or make a new one."));
        c = problem(r.homeDir() + "/");
        QVERIFY(!c.ok);
#ifdef Q_OS_WIN
        const QStringList systemFolders{"C:/", "C:/Windows", "C:/Windows/System32/x", "C:/Program Files", "C:/Users"};   // (the rule for the other systems' folders is tested above, with names that need no disk)
#else
        const QStringList systemFolders{"/", "/usr", "/usr/local/jeffdrive", "/etc", "/bin", "/var", "/proc", "/boot", "/home", "/System", "/Library/x", "/Users"};
#endif
        for (const QString &sys : systemFolders) {
            c = problem(sys);
            QVERIFY2(!c.ok, qPrintable(sys));
            QCOMPARE(c.problem, QString("That is a folder your computer needs for itself. Choose a folder of your own."));
        }
#ifdef Q_OS_MACOS
        constexpr bool onMac = true;
#else
        constexpr bool onMac = false;
#endif
        if (onMac) {   // (compiled everywhere, run on a Mac) /var, /etc, and /tmp really are in /private there: a typed path is followed to where it is.
        for (const QString &sys : kMacRefused + kMacRefusedTyped) {
            c = problem(sys);
            QVERIFY2(!c.ok, qPrintable(sys));
            QCOMPARE(c.problem, QString("That is a folder your computer needs for itself. Choose a folder of your own."));
        }
        for (const QString &mine : kMacAllowed + QStringList{r.homeDir() + "/Work/mine"}) {
            c = problem(mine);
            QVERIFY2(c.problem != QString("That is a folder your computer needs for itself. Choose a folder of your own."), qPrintable(mine));
        }
        }
        c = problem(r.homeDir() + "/Work/JeffDrive");
        QCOMPARE(c.problem, QString("That folder belongs to another JeffDrive drive on this computer, or is inside or around it. Choose a folder apart from it."));
        QVERIFY(!problem(r.homeDir() + "/Work/JeffDrive/inner").ok);
        QVERIFY(!problem(r.homeDir() + "/Work").ok);   // it holds the other drive's folder
        QVERIFY(problem(r.homeDir() + "/Work2").ok);   // (only a real parent counts, not a name that begins the same)
        QVERIFY(!problem("relative/folder").ok);
        QCOMPARE(problem("relative/folder").problem, QString("Choose a folder."));
        QVERIFY(!problem("").ok);
        c = problem(r.homeDir() + "/afile");
        QCOMPARE(c.problem, QString("There is a file, not a folder, with that name. Choose another name."));
        c = problem(r.homeDir() + "/afile/under");
        QVERIFY(!c.ok);
        // the folder where this computer keeps its records of the drive is not a place for files
        QVERIFY(!problem(r.stateDir()).ok);
        QVERIFY(!problem(r.stateDir() + "/inside").ok);
        // a new folder, an empty one, and one with files in it (which is allowed, with the explanation)
        c = problem(r.homeDir() + "/New/Deep/Folder");
        QVERIFY(c.ok);
        QVERIFY(c.note.isEmpty());
        QVERIFY(problem(r.homeDir() + "/Existing/empty").ok);
        QVERIFY(problem(r.homeDir() + "/Existing/empty").note.isEmpty());
        c = problem(r.homeDir() + "/Existing/full");
        QVERIFY(c.ok);
        QCOMPARE(c.note, QString("This folder already has files in it. JeffDrive will add them to your drive. If a file with the same name is already in the drive, both versions are kept."));
        QVERIFY(!QDir(r.homeDir() + "/New").exists());   // looking is not making
    }
    void theComputerNameStartsAsTheSystemsAndMayNotBeEmpty()
    {
        SetupRig r;
        auto m = r.make();
        QCOMPARE(m->computerName(), QString("Desktop"));
        QCOMPARE(SetupModel::defaultComputerName(""), QString("This computer"));
        QCOMPARE(SetupModel::defaultComputerName("jeffs-desktop.local"), QString("jeffs-desktop"));
        QCOMPARE(SetupModel::defaultComputerName("  Studio Mac  "), QString("Studio Mac"));
        m->setComputerName("   ");
        STEP(chooseThrough(*m));
        m->next();
        m->setEncryptionOn(false);
        m->next();
        QCOMPARE(m->step(), Step::Folder);
        m->setComputerName("   ");
        m->setFolder(r.homeDir() + "/JeffDrive");
        QVERIFY(!m->canContinue());
        m->setComputerName("  Studio  ");
        QCOMPARE(m->computerName(), QString("Studio"));
        QVERIFY(m->canContinue());
        m->setComputerName(QString(100, 'x'));
        QVERIFY(!m->canContinue());   // names are at most 64 characters
        m->cancel();
    }

    // ---- going back
    void backGoesToTheStepBeforeAndKeepsWhatWasTyped()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        m->back();
        QCOMPARE(m->step(), Step::Encryption);
        QCOMPARE(m->passphrase(), kPassphrase);
        m->back();
        QCOMPARE(m->step(), Step::Test);
        QVERIFY(m->testDone());   // (the result is kept; the test is not run again)
        QCOMPARE(r.checks.load(), 1);
        m->back();
        QCOMPARE(m->step(), Step::Storage);
        m->back();
        QCOMPARE(m->step(), Step::Start);
        QVERIFY(!m->canGoBack());
        m->cancel();
        r.expectNothingWritten();
    }
    void aDriveWithNoRecoveryStepGoesBackOverIt()
    {
        SetupRig r;
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        m->setEncryptionOn(false);
        m->next();
        QCOMPARE(m->step(), Step::Folder);
        m->back();
        QCOMPARE(m->step(), Step::Encryption);
        m->cancel();
    }

    // The bucket test's cleanup answer is kept in the drive's state folder for the sync to read when it starts.
    void theBucketTestsCleanupAnswerIsKeptForTheSync()
    {
        for (int available = 0; available < 2; ++available) {
            SetupRig r;
            r.check = [available](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) {
                jd::BucketOutcome o = SetupRig::usable();
                o.cleanupAvailable = available != 0;
                return o;
            };
            auto m = r.make();
            STEP(newEncryptedDrive(r, *m));
            const QByteArray raw = readAll(r.stateDir() + "/list-proven");
            QVERIFY(raw.size() > 8);
            QCOMPARE(int(raw.at(8)), available);
        }
    }

    // ---- cancel
    // Cancelling BEFORE the finish step: nothing has been written to the password store, the bucket, or the settings at
    // any of these steps, so the checks of those three are only "still empty". Cancel while finish runs: the tests
    // cancelDuringFinish* and destroyDuringFinish* below.
    void cancelBeforeFinishWritesNothing()
    {
        using Go = std::function<void(SetupRig &, SetupModel &)>;
        const std::vector<std::pair<QString, Go>> stops = {
            {"start", [](SetupRig &, SetupModel &) {}},
            {"start, intent chosen", [](SetupRig &, SetupModel &m) { m.setIntent(SetupIntent::NewDrive); }},
            {"storage", [](SetupRig &, SetupModel &m) { chooseNew(m); }},
            {"storage, filled", [](SetupRig &, SetupModel &m) { chooseNew(m); enterStorage(m); }},
            {"test, done", [](SetupRig &, SetupModel &m) { chooseThrough(m); }},
            {"encryption", [](SetupRig &, SetupModel &m) { chooseThrough(m); m.next(); }},
            {"encryption, typed", [](SetupRig &, SetupModel &m) { chooseThrough(m); m.next(); typePassphrase(m, kPassphrase); }},
            {"recovery key", [](SetupRig &, SetupModel &m) { toRecoveryKey(m); }},
            {"recovery key, kept", [](SetupRig &, SetupModel &m) { toRecoveryKey(m); m.recoveryKeyPrinted(); m.setRecoveryKeyConfirmed(true); }},
            {"folder", [](SetupRig &, SetupModel &m) { toRecoveryKey(m); keepRecoveryKey(m); }},
            {"folder, chosen", [](SetupRig &r, SetupModel &m) {
                 toRecoveryKey(m);
                 keepRecoveryKey(m);
                 m.setFolder(r.homeDir() + "/JeffDrive");
                 m.setComputerName("Desktop");
             }},
        };
        for (const auto &stop : stops) {
            SetupRig r;
            auto m = r.make();
            QSignalSpy cancelled(m.get(), &SetupModel::cancelledSetup);
            stop.second(r, *m);
            if (QTest::currentTestFailed()) return;
            m->cancel();
            QVERIFY2(m->cancelled(), qPrintable(stop.first));
            QCOMPARE(cancelled.count(), 1);
            m.reset();   // (waits for anything still running)
            r.settings->sync();
            QVERIFY2(r.settings->allKeys().isEmpty(), qPrintable(stop.first + ": settings"));
            QVERIFY2(r.secrets->names().isEmpty(), qPrintable(stop.first + ": secrets"));
            QVERIFY2(r.bucketFiles().isEmpty(), qPrintable(stop.first + ": bucket: " + r.bucketFiles().join(",")));
            QVERIFY2(!QDir(r.homeDir() + "/JeffDrive").exists(), qPrintable(stop.first + ": folder"));
            QVERIFY2(r.started.empty(), qPrintable(stop.first));
        }
    }
    void cancelWhileTheTestIsRunningStopsItAndLeavesNothing()
    {
        SetupRig r;
        std::atomic<bool> inside{false}, sawCancel{false};
        r.check = [&](const jd::BucketRequest &, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            progress(1, 3);
            inside = true;
            while (!cancelled.load()) QThread::yieldCurrentThread();   // a check that would go on for ever
            sawCancel = true;
            jd::BucketOutcome o;
            o.cancelled = true;
            return o;
        };
        auto m = r.make();
        STEP(chooseNew(*m));
        STEP(enterStorage(*m));
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(inside.load(), kWait);
        QVERIFY(m->testRunning());
        QVERIFY(!m->canContinue());
        m->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(sawCancel.load(), kWait);   // the check was told
        m.reset();
        r.expectNothingWritten();
    }
    void goingBackFromARunningTestCancelsItAndForgetsItsResult()
    {
        SetupRig r;
        std::atomic<bool> inside{false};
        std::atomic<int> runs{0};
        r.check = [&](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &cancelled) {
            if (++runs == 1) {
                inside = true;
                while (!cancelled.load()) QThread::yieldCurrentThread();
                jd::BucketOutcome o;
                o.cancelled = true;
                return o;
            }
            return SetupRig::usable();
        };
        auto m = r.make();
        STEP(chooseNew(*m));
        STEP(enterStorage(*m));
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(inside.load(), kWait);
        m->back();
        QCOMPARE(m->step(), Step::Storage);
        QTRY_VERIFY_WITH_TIMEOUT(!m->testRunning(), kWait);
        QVERIFY(!m->testDone());   // the cancelled run reported nothing
        STEP(testBucket(*m));      // and the next one is a fresh one
        QTRY_VERIFY_WITH_TIMEOUT(m->canContinue(), kWait);
        QCOMPARE(runs.load(), 2);
        m->cancel();
        r.expectNothingWritten();
    }

    // ---- finish going wrong
    void aPasswordStoreThatFailsAtTheEndLeavesNothingBehind()
    {
        for (jd::SecretError e : {jd::SecretError::NoStoreAvailable, jd::SecretError::Denied, jd::SecretError::Other}) {
            SetupRig r;
            auto m = r.make();
            STEP(toRecoveryKey(*m));
            STEP(keepRecoveryKey(*m));
            r.secrets->failWith(e);   // it was there at the start; it is gone now
            m->setFolder(r.homeDir() + "/JeffDrive");
            m->setComputerName("Desktop");
            m->next();
            QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
            QCOMPARE(m->step(), Step::Folder);
            const QString want = e == jd::SecretError::NoStoreAvailable
                ? "This computer's password store is not there any more, so JeffDrive could not keep your keys. Nothing was set up."
                : e == jd::SecretError::Denied ? "The password store would not let JeffDrive keep keys. Allow it when it asks, and try again."
                                               : "JeffDrive could not use this computer's password store.";
            QCOMPARE(m->problem(), want);
            r.secrets->failWith(jd::SecretError::None);
            r.expectNothingWritten();
            QVERIFY(!QDir(r.homeDir() + "/JeffDrive").exists());
            QVERIFY(r.started.empty());
        }
    }
    void aDriveThatAppearedWhileSettingUpIsNotWrittenOver()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        STEP(keepRecoveryKey(*m));
        {   // another computer finishes first
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            QVERIFY(jd::createEncryptedDrive(bucket, "theirs", jd::PassphraseParams{1, 8192}).ok());
        }
        const QStringList theirs = r.bucketFiles();
        m->setFolder(r.homeDir() + "/JeffDrive");
        m->setComputerName("Desktop");
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->step(), Step::Folder);
        QCOMPARE(m->problem(), QString("A JeffDrive drive appeared in this bucket while you were setting up. Start again and add this computer to it."));
        QCOMPARE(r.bucketFiles(), theirs);
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(r.settings->allKeys().isEmpty());
        QVERIFY(!QDir(r.homeDir() + "/JeffDrive").exists());
    }
    // ---- A1: cancel or close while finish runs
    void cancelDuringFinishWhileTheKeysAreBeingStored() { interruptFinish(Stage::Secrets, false); }
    void cancelDuringFinishAfterTheKeysAreStored() { interruptFinish(Stage::AfterSecrets, false); }
    void cancelDuringFinishAfterTheKeyObjectsAreWritten() { interruptFinish(Stage::AfterKeys, false); }
    void cancelDuringFinishAfterTheFolderIsMade() { interruptFinish(Stage::AfterFolder, false); }
    void destroyDuringFinishWhileTheKeysAreBeingStored() { interruptFinish(Stage::Secrets, true); }
    void destroyDuringFinishAfterTheKeysAreStored() { interruptFinish(Stage::AfterSecrets, true); }
    void destroyDuringFinishAfterTheKeyObjectsAreWritten() { interruptFinish(Stage::AfterKeys, true); }
    void destroyDuringFinishAfterTheFolderIsMade() { interruptFinish(Stage::AfterFolder, true); }

    // ---- A2: one drive for each computer
    void aComputerThatAlreadyHasADriveDoesNotBeginAnotherSetup()
    {
        SetupRig r;
        r.settings->setValue("drive/folder", r.homeDir() + "/Old");
        r.settings->setValue("drive/bucket", "old-bucket");
        r.settings->sync();
        auto m = r.make();
        QVERIFY(m->computerHasDrive());
        QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::Ready, kWait);
        QCOMPARE(m->problem(), QString("This computer already has a drive, so JeffDrive cannot set up another one here."));
        m->setIntent(SetupIntent::NewDrive);
        QVERIFY(!m->canContinue());
        m->next();
        QCOMPARE(m->step(), Step::Start);
        m->cancel();
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(r.bucketFiles().isEmpty());
    }
    void aFailedFinishPutsBackTheKeysAnEarlierDriveHad()
    {
        SetupRig r;
        r.secrets->write("drive/accessKey", "old-access");
        r.secrets->write("drive/secretKey", "old-secret");
        r.secrets->write("drive/driveKey", "old-drive-key");
        auto m = r.make();
        STEP(readyToFinish(r, *m));
        {   // another computer finishes first, so this finish fails after it stored its keys
            jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
            QVERIFY(jd::createEncryptedDrive(bucket, "theirs", jd::PassphraseParams{1, 8192}).ok());
        }
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->step(), Step::Folder);
        QCOMPARE(r.secrets->names(), (QStringList{"drive/accessKey", "drive/driveKey", "drive/secretKey"}));
        QCOMPARE(r.secrets->value("drive/accessKey"), QString("old-access"));
        QCOMPARE(r.secrets->value("drive/secretKey"), QString("old-secret"));
        QCOMPARE(r.secrets->value("drive/driveKey"), QString("old-drive-key"));
    }
    void anUnencryptedDriveRemovesAStaleDriveKey()
    {
        SetupRig r;
        r.secrets->write("drive/driveKey", "stale");
        auto m = r.make();
        STEP(readyToFinishPlain(r, *m));
        m->next();
        QTRY_COMPARE_WITH_TIMEOUT(m->step(), Step::Done, kWait);
        QCOMPARE(r.secrets->names(), (QStringList{"drive/accessKey", "drive/secretKey"}));
    }

    // ---- B4: the destructor does not wait for work that cannot be interrupted
    void theModelIsGoneWithinSecondsEvenIfTheTestTheKeyOrTheUnlockIsStuck()
    {
        for (const char *stuckAt : {"check", "derive", "unlock"}) {
            SetupRig drive;   // (a drive that already exists, for the unlock)
            if (QByteArray(stuckAt) == "unlock") {
                auto first = drive.make();
                STEP(newEncryptedDrive(drive, *first));
            }
            SetupRig r;
            r.sharedBucket = drive.bucketDir();
            std::atomic<bool> release{false};
            std::atomic<int> stuck{0};
            r.traceHook = [&](const char *what) {
                if (QByteArray(what) != stuckAt) return;
                ++stuck;
                for (int i = 0; i < 6000 && !release.load(); ++i) QThread::msleep(1);   // (a failsafe, so that a broken destructor cannot hang the run)
            };
            auto m = r.make();
            if (QByteArray(stuckAt) == "check") {
                STEP(chooseNew(*m));
                STEP(enterStorage(*m));
                m->next();   // the test starts, and does not end
            } else if (QByteArray(stuckAt) == "derive") {
                STEP(chooseThrough(*m));
                m->next();
                typePassphrase(*m, kPassphrase);
                m->next();   // the key is being made, and the work does not end
            } else {
                STEP(chooseNew(*m));
                STEP(enterStorage(*m));
                STEP(testBucket(*m));
                QTRY_VERIFY_WITH_TIMEOUT(m->canContinue() && m->joiningExisting(), kWait);
                m->next();
                m->setPassphrase(kPassphrase);
                m->next();   // the drive is being unlocked, and the work does not end
            }
            QTRY_COMPARE_WITH_TIMEOUT(stuck.load(), 1, kWait);
            QElapsedTimer timer;
            timer.start();
            m.reset();
            QVERIFY2(timer.elapsed() < 3500, stuckAt);   // (the grace of this rig is 300 ms; a destructor that joins waits for the failsafe)
            release = true;
            QThread::msleep(300);   // the thread that was let go ends on its own; the rig stays until it has
        }
    }

    // ---- A3: two computers make a new drive at once
    void aRivalObjectWithASmallerNameMakesThisComputerStepBackEncrypted() { rivalAtTheKeyListing(true, kSmallerKey); }
    void aRivalObjectWithASmallerNameMakesThisComputerStepBackPlain() { rivalAtTheKeyListing(false, kSmallerKey); }
    void aRivalObjectWithALargerNameMakesThisComputerStepBackEncrypted() { rivalAtTheKeyListing(true, kLargerKey); }
    void aRivalObjectWithALargerNameMakesThisComputerStepBackPlain() { rivalAtTheKeyListing(false, kLargerKey); }
    void aRivalThatWritesAfterThisComputersLastLookLeavesThisComputerTheWinner()
    {
        for (bool encrypted : {true, false}) {
            SetupRig r;
            r.hooks = std::make_shared<StoreHooks>();
            r.hooks->rival = kSmallerKey;   // even a smaller name: this computer saw nobody, and the other one will see it
            r.hooks->rivalAfterRelist = true;
            auto m = r.make();
            STEP(encrypted ? readyToFinish(r, *m) : readyToFinishPlain(r, *m));
            m->next();
            QTRY_COMPARE_WITH_TIMEOUT(m->step(), Step::Done, kWait);
            QCOMPARE(r.bucketFiles().size(), 3);   // (the rival's object, this one's key object, and this one's first policy)
            QVERIFY(!m->canJoinInstead());
        }
    }
    void ofTwoRealComputersThatLookAtDifferentTimesExactlyOneKeepsTheDrive()
    {
        for (bool encrypted : {true, false}) {
            TwoComputers t(encrypted);
            if (QTest::currentTestFailed()) return;
            t.w.hooks->stallBeforePut = true;   // the other computer has checked the bucket and is about to write
            t.mw->next();
            QTRY_COMPARE_WITH_TIMEOUT(t.w.hooks->putStalled.load(), 1, kWait);
            t.ml->next();   // this one writes and looks before the other one has written anything
            QTRY_COMPARE_WITH_TIMEOUT(t.ml->step(), Step::Done, kWait);
            t.w.hooks->releasePut = true;   // now the other one writes, looks, and finds this one's object
            QTRY_VERIFY_WITH_TIMEOUT(!t.mw->busy(), kWait);
            QCOMPARE(t.mw->step(), Step::Folder);
            QCOMPARE(t.mw->problem(), kRivalSentence);
            QVERIFY(t.mw->canJoinInstead());
            QCOMPARE(t.l.bucketFiles().size(), 2);   // only this computer's key object is left, and its first policy
            QVERIFY(t.w.secrets->names().isEmpty());
            QVERIFY(!QDir(t.w.homeDir() + "/JeffDrive").exists());
        }
    }
    void ofTwoRealComputersThatSeeEachOtherBothStepBackAndSayWhy()
    {
        for (bool encrypted : {true, false}) {
            TwoComputers t(encrypted);
            if (QTest::currentTestFailed()) return;
            for (auto *h : {t.l.hooks.get(), t.w.hooks.get()}) {
                h->stallBeforePut = true;
                h->stallListAfterPut = true;   // (held before it looks again, so that both objects are in the bucket)
                h->holdRelistAnswer = true;    // (and held after, so that neither takes its object back before the other has looked)
            }
            t.ml->next();
            t.mw->next();
            QTRY_COMPARE_WITH_TIMEOUT(t.l.hooks->putStalled.load() + t.w.hooks->putStalled.load(), 2, kWait);   // both have checked, neither has written
            t.l.hooks->releasePut = true;
            t.w.hooks->releasePut = true;
            QTRY_COMPARE_WITH_TIMEOUT(t.l.hooks->stalled.load() + t.w.hooks->stalled.load(), 2, kWait);   // both have written, neither has looked again
            QCOMPARE(t.l.bucketFiles().size(), 2);
            t.l.hooks->release = true;
            t.w.hooks->release = true;
            QTRY_COMPARE_WITH_TIMEOUT(t.l.hooks->relistHeld.load() + t.w.hooks->relistHeld.load(), 2, kWait);   // both have looked, neither has acted
            t.l.hooks->releaseRelist = true;
            t.w.hooks->releaseRelist = true;
            QTRY_VERIFY_WITH_TIMEOUT(!t.ml->busy() && !t.mw->busy(), kWait);
            for (SetupModel *m : {t.ml.get(), t.mw.get()}) {
                QCOMPARE(m->step(), Step::Folder);
                QCOMPARE(m->problem(), kRivalSentence);
                QVERIFY(m->canJoinInstead());
            }
            QVERIFY(t.l.bucketFiles().isEmpty());   // each took back its own, and only its own
            // nothing exists now: joining leads to an empty bucket, and from there the new-drive path works
            t.ml->joinInstead();
            QTRY_VERIFY_WITH_TIMEOUT(t.ml->testDone(), kWait);
            QCOMPARE(t.ml->bucketHolds(), jd::BucketHolds::Nothing);
            QVERIFY(!t.ml->joiningExisting());
            QVERIFY(t.ml->canContinue());
            QVERIFY(t.ml->problem().isEmpty());
        }
    }

    // ---- A4 and A5: a failure at the very end
    void aSettingsFailureRemovesOnlyThisRunsKeyObjectsAndEverythingElseItDid()
    {
        if (!ReadOnlySettings::possible()) QSKIP("the settings file cannot be made unwritable here");
        SetupRig r;
        ReadOnlySettings ro(r);
        auto gate = std::make_shared<GateSecrets>(r.secrets);
        r.secretFront = gate;
        r.hooks = std::make_shared<StoreHooks>();
        r.hooks->rival = kLargerKey;   // another computer's object, in the bucket after this one's last look (so this one keeps its drive)
        r.hooks->rivalAfterRelist = true;
        auto m = r.make();
        STEP(readyToFinishPlain(r, *m));
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->step(), Step::Folder);
        QCOMPARE(m->problem(), QString("JeffDrive could not save its settings. Nothing was set up."));
        QCOMPARE(r.bucketFiles(), QStringList{kLargerKey});   // the other computer's object stays
        QVERIFY(!r.hooks->removed.empty());
        for (const std::string &k : r.hooks->removed) QVERIFY2(k != kLargerKey, k.c_str());
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(!QDir(r.homeDir() + "/JeffDrive").exists());   // the folder it made is taken back
        // all of it was done on the finish thread, never the window's
        for (QThread *t : r.hooks->removeThreads) QVERIFY(t != QThread::currentThread());
        for (QThread *t : gate->removeThreads) QVERIFY(t != QThread::currentThread());
        QVERIFY(!gate->removeThreads.empty());
    }
    void aRollbackThatCannotFinishSaysWhatIsLeft()
    {
        if (!ReadOnlySettings::possible()) QSKIP("the settings file cannot be made unwritable here");
        SetupRig r;
        ReadOnlySettings ro(r);
        r.hooks = std::make_shared<StoreHooks>();
        r.hooks->failRemove = true;   // the bucket will not delete
        auto m = r.make();
        STEP(readyToFinish(r, *m));
        m->next();
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy() && !m->problem().isEmpty(), kWait);
        QCOMPARE(m->problem(), QString("Setup did not finish, and JeffDrive could not take back everything it had started. "
                                       "Still in place: the drive's key in your bucket."));
        QVERIFY(r.secrets->names().isEmpty());
        QVERIFY(!r.bucketFiles().isEmpty());
    }

    // ---- A6: saving the recovery key
    void aRecoveryKeyFileInsideTheDriveFolderIsRefused()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        QDir().mkpath(r.homeDir() + "/JeffDrive/sub");
        QString why;
        const bool linked = jdtest::makeLink(r.homeDir() + "/JeffDrive", r.homeDir() + "/shortcut", &why);
#ifndef Q_OS_WIN
        QVERIFY2(linked, qPrintable(why));   // (only Windows may refuse the link; here the row must run)
#endif
        if (!linked) qWarning("no symbolic link here, so the row through one is not tried: %s", qPrintable(why));
        const QString sentence = "That folder is where your drive's files are kept, and they are copied to your storage. Save the recovery key somewhere else.";
        // the folder not chosen yet is the default one
        QStringList inside{r.homeDir() + "/JeffDrive/key.txt", r.homeDir() + "/JeffDrive/sub/key.txt"};
        if (linked) inside << r.homeDir() + "/shortcut/key.txt";
        for (const QString &path : inside) {
            QCOMPARE(m->saveRecoveryKeyTo(path), jd::SaveResult::InsideDriveFolder);
            QCOMPARE(m->problem(), sentence);
            QVERIFY(!QFileInfo::exists(path));
            QVERIFY(!m->recoveryKeyUsed());
        }
        m->setFolder(r.homeDir() + "/Elsewhere");
        QCOMPARE(m->saveRecoveryKeyTo(r.homeDir() + "/JeffDrive/key.txt"), jd::SaveResult::Saved);   // not this drive's folder now
    }
    void aRecoveryKeyFileIsNotReplacedWithoutAskingAndIsOwnerOnly()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        const QString path = r.dir.filePath("key.txt");
#ifdef Q_OS_UNIX
        const mode_t old = umask(0);   // a loose umask: only the file's own mode can keep it private
#endif
        QCOMPARE(m->saveRecoveryKeyTo(path), jd::SaveResult::Saved);
#ifdef Q_OS_UNIX
        QCOMPARE(QFile::permissions(path) & ~(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser), QFileDevice::Permissions());
#endif
        writeFile(path, "mine");
        QCOMPARE(m->saveRecoveryKeyTo(path), jd::SaveResult::Exists);
        QCOMPARE(readAll(path), QByteArray("mine"));
        QCOMPARE(m->saveRecoveryKeyTo(path, true), jd::SaveResult::Saved);
        QVERIFY(QString::fromUtf8(readAll(path)).contains(m->recoveryKeyLines().first()));
#ifdef Q_OS_UNIX
        QCOMPARE(QFile::permissions(path) & ~(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadUser | QFileDevice::WriteUser), QFileDevice::Permissions());
        umask(old);
#endif
    }
    void aFolderChosenAroundASavedRecoveryKeyIsRefused()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        QDir().mkpath(r.homeDir() + "/Keys");
        QCOMPARE(m->saveRecoveryKeyTo(r.homeDir() + "/Keys/key.txt"), jd::SaveResult::Saved);
        m->setFolder(r.homeDir() + "/Keys");
        QVERIFY(!m->folderCheck().ok);
        QCOMPARE(m->folderCheck().problem, QString("Your recovery key is saved in that folder, and the folder's files are copied to your storage. Choose another folder, or save the recovery key somewhere else."));
    }

    // ---- what the screens needed that the model did not say yet
    void theTestSummaryTellsWhatTheTestFoundInPlainWords()
    {
        SetupRig r;
        auto m = r.make();
        QVERIFY(m->testSummary().isEmpty());   // nothing was tested
        STEP(chooseThrough(*m));
        QCOMPARE(m->testSummary(), QString("JeffDrive wrote, read, listed, and deleted small test files. Nothing was left behind."));
        // a bucket that cannot be used: no summary (problem() and the rows say it)
        SetupRig bad;
        bad.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) {
            jd::BucketOutcome o;
            o.headline = "This bucket cannot be used yet";
            o.whatToDo = "Check the access key and the secret key.";
            return o;
        };
        auto b = bad.make();
        STEP(chooseNew(*b));
        STEP(enterStorage(*b));
        b->next();
        QTRY_VERIFY_WITH_TIMEOUT(b->testDone(), kWait);
        QVERIFY(b->testSummary().isEmpty());
        // a usable bucket with something left in it: the row that says so is the whole story, never "nothing was left behind"
        SetupRig left;
        left.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) {
            jd::BucketOutcome o = SetupRig::usable();
            o.leftBehind = true;
            o.leftover = "Some test files may still be in your bucket.";
            return o;
        };
        auto l = left.make();
        STEP(chooseNew(*l));
        STEP(enterStorage(*l));
        l->next();
        QTRY_VERIFY_WITH_TIMEOUT(l->testDone(), kWait);
        QVERIFY(l->testSummary().isEmpty());
    }
    void aRecoveryKeyThatCannotBeSavedSaysSoAndASavedOneClearsTheSentence()
    {
        SetupRig r;
        auto m = r.make();
        STEP(toRecoveryKey(*m));
        QCOMPARE(m->saveRecoveryKeyTo(r.dir.filePath("no such folder/key.txt")), jd::SaveResult::Failed);
        QCOMPARE(m->problem(), QString("JeffDrive could not save the recovery key there. Choose another place."));
        QCOMPARE(m->saveRecoveryKeyTo(r.dir.filePath("key.txt")), jd::SaveResult::Saved);
        QVERIFY(m->problem().isEmpty());
        QVERIFY(m->canContinue() == false);   // (used, but not yet ticked)
    }

    // ---- A7: secrets do not stay in memory
    void secretsAreClearedWhenSetupEndsOneWayOrAnother()
    {
        {
            SetupRig r;
            auto m = r.make();
            STEP(newEncryptedDrive(r, *m));
            QVERIFY(m->passphrase().isEmpty());
            QVERIFY(m->recoveryKey().isEmpty());
            QVERIFY(m->input().secretKey.isEmpty());
            QVERIFY(m->result().secretKey.isEmpty());
            QVERIFY(m->result().driveKey.isEmpty());
            QVERIFY(m->result().passphrase.isEmpty());
            QVERIFY(!r.secrets->value("drive/secretKey").isEmpty());   // the keys went to the store
        }
        {
            SetupRig r;
            auto m = r.make();
            STEP(toRecoveryKey(*m));
            m->setUsingRecoveryKey(true);
            m->setRecoveryKeyEntry("typed secret");
            QVERIFY(!m->recoveryKey().isEmpty());
            m->cancel();
            QVERIFY(m->passphrase().isEmpty());
            QVERIFY(m->recoveryKey().isEmpty());
            QVERIFY(m->input().secretKey.isEmpty());
            QVERIFY(m->recoveryKeyLines().first().isEmpty());
        }
    }

    // ---- B2: the start-up look at the store neither prompts nor makes anything
    void theStartLooksAtThePasswordStoreWithAProbeOnly()
    {
        struct ProbeOnly : jd::SecretStore {
            std::atomic<int> reads{0}, writes{0}, probes{0};
            std::atomic<jd::StoreProbe> answer{jd::StoreProbe::Available};
            jd::SecretRead read(const QString &) override { ++reads; return {}; }
            jd::SecretError write(const QString &, const QString &) override { ++writes; return jd::SecretError::None; }
            jd::SecretError remove(const QString &) override { ++writes; return jd::SecretError::None; }
            jd::StoreProbe probe() override { ++probes; return answer.load(); }
        };
        SetupRig r;
        auto store = std::make_shared<ProbeOnly>();
        r.secretFront = store;
        auto m = r.make();
        QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::Ready, kWait);
        store->answer = jd::StoreProbe::Locked;
        m->recheckPasswordStore();
        QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::Locked, kWait);
        store->answer = jd::StoreProbe::None;
        m->recheckPasswordStore();
        QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::NoStore, kWait);
        QCOMPARE(store->probes.load(), 3);
        QCOMPARE(store->reads.load(), 0);    // nothing was read (a read may unlock, and prompt)
        QCOMPARE(store->writes.load(), 0);   // nothing was made
    }

    // ---- A8: the password store may be asked again
    void thePasswordStoreCanBeAskedAgainAfterItSaidNo()
    {
        for (jd::SecretError e : {jd::SecretError::NoStoreAvailable, jd::SecretError::Denied}) {
            SetupRig r;
            r.secrets->failWith(e);
            auto m = r.make();
            QTRY_VERIFY_WITH_TIMEOUT(m->passwordStore() != jd::PasswordStore::Checking, kWait);
            m->setIntent(SetupIntent::NewDrive);
            QCOMPARE(m->canContinue(), e == jd::SecretError::Denied);   // (a locked store is there; no store is not)
            r.secrets->failWith(jd::SecretError::None);   // the person started the service, or allowed it
            QSignalSpy asked(m.get(), &SetupModel::passwordStoreChecked);
            const size_t before = r.slowThreads.size();
            m->recheckPasswordStore();
            QCOMPARE(m->passwordStore(), jd::PasswordStore::Checking);
            QTRY_COMPARE_WITH_TIMEOUT(m->passwordStore(), jd::PasswordStore::Ready, kWait);
            QCOMPARE(asked.count(), 1);
            QCOMPARE(asked.at(0).at(0).value<jd::PasswordStore>(), jd::PasswordStore::Ready);
            QVERIFY(m->canContinue());
            std::lock_guard<std::mutex> g(r.lock);
            QVERIFY(r.slowThreads.size() > before);
            QVERIFY(r.slowThreads.back() != QThread::currentThread());
        }
    }
    void destroyingTheModelDoesNotWaitForAStoreThatIsStuckOnAPrompt()
    {
        SetupRig r;
        auto gate = std::make_shared<GateSecrets>(r.secrets);
        gate->stallReads = true;   // the first look at the store waits for an answer nobody gives
        r.secretFront = gate;
        std::thread answer;
        {
            auto m = r.make();
            QTRY_VERIFY_WITH_TIMEOUT(gate->stalled.load() >= 1, kWait);
            answer = std::thread([&] {   // someone answers the prompt, much later
                QThread::msleep(2000);
                gate->release = true;
            });
            m.reset();
            QVERIFY(!gate->release.load());   // the model was gone before the prompt was answered
        }
        answer.join();
        QTRY_COMPARE_WITH_TIMEOUT(gate->running.load(), 0, kWait);   // and the late answer finds nobody there
    }

    // ---- A9: where the folder really is
    void symlinksAreFollowedBeforeTheFolderRulesApply()
    {
        SetupRig r;
        const QString home = r.homeDir();
        r.otherFolders << home + "/Work/JeffDrive";
        QDir().mkpath(home + "/Work/JeffDrive");
        QDir().mkpath(r.stateDir());
        QDir().mkpath(home + "/Safe");
        auto m = r.make();
        auto check = [&](const QString &path) {
            m->setFolder(path);
            return m->folderCheck();
        };
        const QString homeSentence = "That is your home folder. Choose a folder inside it, or make a new one.";
        const QString systemSentence = "That is a folder your computer needs for itself. Choose a folder of your own.";
        const QString otherSentence = "That folder belongs to another JeffDrive drive on this computer, or is inside or around it. Choose a folder apart from it.";
        QString why;
        const bool linkMade = jdtest::makeLink(home, home + "/toHome", &why);
#ifdef Q_OS_WIN
        if (!linkMade) QSKIP(qPrintable("this system will not make a symbolic link here: " + why));
#else
        QVERIFY2(linkMade, qPrintable(why));   // (only Windows may refuse the link; here the rows must run)
#endif
#ifdef Q_OS_WIN
        const QString systemFolder = qEnvironmentVariable("SystemRoot").replace('\\', '/');   // (always there, and refused)
        QVERIFY(!systemFolder.isEmpty());
#else
        const QString systemFolder = "/usr";
#endif
        QVERIFY(jdtest::makeLink(systemFolder, home + "/toUsr"));
        QVERIFY(jdtest::makeLink(home + "/Work/JeffDrive", home + "/toOther"));
        QVERIFY(jdtest::makeLink(r.stateDir(), home + "/toState"));
        QVERIFY(jdtest::makeLink(home + "/Safe", home + "/toSafe"));
        QVERIFY(jdtest::makeLink(QFileInfo(home).absolutePath(), home + "/toParent"));
        QVERIFY(jdtest::makeLink("/nonexistent-jeffdrive-target", home + "/dangling"));
        QCOMPARE(check(home + "/toHome").problem, homeSentence);
        QCOMPARE(check(home + "/toUsr").problem, systemSentence);
        QCOMPARE(check(home + "/toUsr/new/deeper").problem, systemSentence);
        QCOMPARE(check(home + "/toOther").problem, otherSentence);
        QCOMPARE(check(home + "/toOther/inner").problem, otherSentence);
        QVERIFY(!check(home + "/toState").ok);
        QVERIFY(!check(home + "/toState/inner").ok);
        QVERIFY(!check(home + "/dangling").ok);
        QVERIFY(!check(home + "/dangling/inner").ok);
        QVERIFY(check(home + "/toSafe").ok);
        QVERIFY(check(home + "/toSafe/new").ok);
        // a folder that holds the home folder (and so everything in it)
        const QString holds = "That folder holds your home folder, and everything in it. Choose a folder inside your home folder.";
        QCOMPARE(check(QFileInfo(home).absolutePath()).problem, holds);
        QCOMPARE(check(home + "/toParent").problem, holds);
        // the home folder itself may be a link
        SetupRig r2;
        QVERIFY(jdtest::makeLink(r2.homeDir(), r2.dir.filePath("homeLink")));
        auto s2 = r2.services();
        s2.homeFolder = r2.dir.filePath("homeLink");
        SetupModel viaLink(s2);
        viaLink.setFolder(r2.homeDir());
        QCOMPARE(viaLink.folderCheck().problem, homeSentence);
        viaLink.setFolder(r2.homeDir() + "/Fine");
        QVERIFY(viaLink.folderCheck().ok);
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
        QCOMPARE(check(home.toUpper()).problem, homeSentence);
        QVERIFY(!check("/USR/local").ok);
#endif
    }
    void aFolderYouCannotMakeFilesInIsRefused()
    {
#ifdef Q_OS_UNIX
        if (geteuid() == 0) QSKIP("root can write everywhere");
        SetupRig r;
        QDir().mkpath(r.homeDir() + "/RO/inside");
        struct Restore {
            QString p;
            ~Restore() { chmod(p.toLocal8Bit().constData(), 0755); }
        } restore{r.homeDir() + "/RO"};
        chmod((r.homeDir() + "/RO").toLocal8Bit().constData(), 0555);
        auto m = r.make();
        m->setFolder(r.homeDir() + "/RO/new/deeper");
        QVERIFY(!m->folderCheck().ok);
        QCOMPARE(m->folderCheck().problem, QString("JeffDrive cannot make that folder. Choose one you can save files in."));
        m->setFolder(r.homeDir() + "/RO");
        QVERIFY(!m->folderCheck().ok);
#endif
    }

    // ---- A10: a changed answer cancels what was checked
    void changingTheStorageAfterTheCheckDropsTheCheckAndTheHold()
    {
        for (int which = 0; which < 2; ++which) {
            SetupRig r;
            auto m = r.make();
            STEP(toRecoveryKey(*m));
            STEP(keepRecoveryKey(*m));
            QCOMPARE(m->step(), Step::Folder);
            QVERIFY(!m->recoveryKey().isEmpty());
            if (which == 0) {
                jd::StorageInput in = SetupRig::validInput();
                in.bucket = "another-bucket";
                m->setInput(in);
            } else {
                m->setService(jd::Service::Garage);
            }
            QCOMPARE(m->step(), Step::Storage);
            QVERIFY(!m->testDone());
            QVERIFY(m->recoveryKey().isEmpty());
            QVERIFY(!m->recoveryKeyUsed());
            m->setFolder(r.homeDir() + "/JeffDrive");
            m->next();   // (Garage has no address: this is refused, and nothing finishes with the old hold)
            QVERIFY(m->step() == Step::Storage || m->step() == Step::Test);
            QVERIFY(r.secrets->names().isEmpty());
            m->cancel();
            QVERIFY(r.bucketFiles().isEmpty());
        }
    }
    void changingTheStorageWhileTheCheckRunsOrTheKeyIsBeingMadeForgetsTheirAnswers()
    {
        SetupRig r;
        auto m = r.make();
        STEP(chooseThrough(*m));
        m->next();
        QCOMPARE(m->step(), Step::Encryption);
        typePassphrase(*m, kPassphrase);
        m->next();   // the key is being made
        jd::StorageInput in = SetupRig::validInput();
        in.bucket = "another-bucket";
        m->setInput(in);
        QTRY_VERIFY_WITH_TIMEOUT(!m->busy(), kWait);
        QCOMPARE(m->step(), Step::Storage);
        QVERIFY(m->recoveryKey().isEmpty());
        m->cancel();
    }
    void everySlowStepRunsOffTheWindowThread()
    {
        SetupRig r;
        auto m = r.make();
        STEP(newEncryptedDrive(r, *m));
        QVERIFY(r.slowThreads.size() >= 4);   // probe, check, derive, finish at least
        for (QThread *t : r.slowThreads) QVERIFY(t != QThread::currentThread());
    }
};

JD_TEST(SetupModelTests);
#include "setupmodel_test.moc"
