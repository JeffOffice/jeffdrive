#include "testmain.h"

#include "teststore.h"

#include "drivekey.h"
#include "folderstore.h"
#include "setupmodel.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <mutex>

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

QStringList filesUnder(const QString &dir)
{
    QStringList out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) out << it.next().mid(dir.size() + 1);
    out.sort();
    return out;
}

struct SetupRig {
    QTemporaryDir dir;
    std::unique_ptr<QSettings> settings;
    std::shared_ptr<jd::MemorySecretStore> secrets = std::make_shared<jd::MemorySecretStore>();
    std::function<jd::BucketOutcome(const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &)> check;
    std::mutex lock;
    std::vector<QThread *> slowThreads;       // where each piece of slow work ran
    std::atomic<int> checks{0}, finishedCalls{0};
    std::vector<jd::DriveConfig> started;
    QStringList otherFolders;

    SetupRig()
    {
        QDir().mkpath(bucketDir());
        QDir().mkpath(homeDir());
        settings = std::make_unique<QSettings>(dir.filePath("settings.ini"), QSettings::IniFormat);
        check = [](const jd::BucketRequest &, const std::function<void(int, int)> &progress, const std::atomic<bool> &) {
            progress(1, 3);
            progress(3, 3);
            return usable();
        };
    }
    QString bucketDir() const { return dir.filePath("bucket"); }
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
        s.secrets = secrets;
        s.settings = settings.get();
        s.stateFolder = stateDir();
        s.homeFolder = homeDir();
        s.hostName = "Desktop";
        s.otherDriveFolders = otherFolders;
        s.passphraseParams = jd::PassphraseParams{1, 8192};
        const std::filesystem::path root = std::filesystem::u8path(bucketDir().toStdString());
        s.makeStore = [root](const jd::DriveConfig &c, QString *) -> std::unique_ptr<jd::ObjectStore> {
            return std::make_unique<PrefixStore>(root, c.prefix.toStdString());
        };
        s.check = [this](const jd::BucketRequest &r, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            ++checks;
            return check(r, progress, cancelled);
        };
        s.startDrive = [this](const jd::DriveConfig &c) {
            std::lock_guard<std::mutex> g(lock);
            started.push_back(c);
        };
        s.trace = [this](const char *) {
            std::lock_guard<std::mutex> g(lock);
            slowThreads.push_back(QThread::currentThread());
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

} // namespace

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
                                       "On Linux, start a Secret Service program such as GNOME Keyring, KWallet, or KeePassXC, and then open JeffDrive again."));
        m->cancel();
        r.secrets->failWith(jd::SecretError::None);
        r.expectNothingWritten();
        // a store that said no
        SetupRig d;
        d.secrets->failWith(jd::SecretError::Denied);
        auto n = d.make();
        QTRY_COMPARE_WITH_TIMEOUT(n->passwordStore(), jd::PasswordStore::Denied, kWait);
        QCOMPARE(n->problem(), QString("The password store would not let JeffDrive keep keys. Allow it when it asks, and try again."));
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
        QCOMPARE(m->problem(), QString("The bucket was not found. Check the bucket name."));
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
            if (f != "photos/a.jpg") QVERIFY2(f.startsWith("jeffdrive/keys/"), qPrintable(f));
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
        QVERIFY(!c.driveKey.isEmpty());
        QVERIFY(QDir(c.folder).exists());
        // the bucket holds exactly the one key object
        const QStringList files = r.bucketFiles();
        QCOMPARE(files.size(), 1);
        QVERIFY(files[0].startsWith("keys/"));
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
        QCOMPARE(loaded->driveKey, c.driveKey);
        QVERIFY(loaded->encrypted);
        QVERIFY(!loaded->locked());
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
        QVERIFY(m->saveRecoveryKeyTo(path));
        const QString text = QString::fromUtf8(readAll(path));
        for (const QString &line : m->recoveryKeyLines()) QVERIFY(text.contains(line));
        QVERIFY(text.contains("If you forget your passphrase, this key opens your drive. Keep it away from this computer: on paper, or in a password manager."));
        QVERIFY(text.contains("If you lose both your passphrase and this key, no one can recover your files."));
        QVERIFY(!m->saveRecoveryKeyTo(r.dir.filePath("no such folder/key.txt")));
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
            driveKeyOfFirst = m->result().driveKey;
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
        auto b1 = openBridge(jd::DriveConfig(r.started.at(0)), c1, r.dir.filePath("s1"));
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
        QCOMPARE(m2.result().driveKey, driveKeyOfFirst);   // the same drive key, from the drive, not made again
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
        QCOMPARE(m3.result().driveKey, driveKeyOfFirst);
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
        QCOMPARE(r.bucketFiles().size(), 1);   // a key object that says "no encryption", so a second computer can tell
        jd::FolderStore bucket(std::filesystem::u8path(r.bucketDir().toStdString()));
        QCOMPARE(int(jd::openUnencryptedDrive(bucket).error), int(jd::KeyError::None));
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
        for (const QString &sys : {"/", "/usr", "/usr/local/jeffdrive", "/etc", "/bin", "/var", "/proc", "/boot", "/home", "/System", "/Library/x", "/Users"}) {
            c = problem(sys);
            QVERIFY2(!c.ok, qPrintable(sys));
            QCOMPARE(c.problem, QString("That is a folder your computer needs for itself. Choose a folder of your own."));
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

    // ---- cancel
    void cancelAtEveryStepLeavesNothing()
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
