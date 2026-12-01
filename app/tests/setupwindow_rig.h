#pragma once
// What the setup window's tests and pictures share: a rig of test doubles (the password store in memory, a bucket that is a folder),
// the window's dialogs replaced, and one call for each thing a person does.

#include "teststore.h"

#include "folderstore.h"
#include "secretedit.h"
#include "setupwindow.h"

#include <QAbstractButton>
#include <QAction>
#include <QCheckBox>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>

namespace jdwin {

using jd::SetupStep;
using jd::SetupWindow;
using Step = jd::SetupStep;
using jdtest::kWait;

const QString kId32 = "0123456789abcdef0123456789abcdef";
const QString kAccess32 = "89abcdef89abcdef89abcdef89abcdef";
const QString kSecret64 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
const QString kPassphrase = "correct horse battery staple";

class PrefixStore : public jd::ObjectStore {
public:
    PrefixStore(std::filesystem::path root, std::string prefix, std::shared_ptr<std::atomic<bool>> rival = nullptr)
        : inner_(std::move(root)), p_(std::move(prefix)), rival_(std::move(rival)) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_.put(p_ + k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override
    {
        wrote_ = true;
        return inner_.putIfAbsent(p_ + k, d);
    }
    jd::Result<jd::Bytes> get(const std::string &k) override { return inner_.get(p_ + k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return inner_.getRange(p_ + k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return inner_.getTail(p_ + k, l); }
    jd::Result<bool> exists(const std::string &k) override { return inner_.exists(p_ + k); }
    jd::Result<std::vector<std::string>> list(const std::string &prefix, const std::string &after, size_t n) override
    {
        if (wrote_ && rival_ && rival_->load() && !injected_) {   // another computer makes its drive just after this one's key object
            injected_ = true;
            inner_.put(p_ + "keys/zzz-other-computer", jd::Bytes{1, 2, 3});
        }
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
    std::shared_ptr<std::atomic<bool>> rival_;
    bool wrote_ = false, injected_ = false;
};

// The password store with a write that can be held (as a prompt nobody answers would).
class HoldingSecrets : public jd::SecretStore {
public:
    explicit HoldingSecrets(std::shared_ptr<jd::MemorySecretStore> in) : in_(std::move(in)) {}
    std::atomic<bool> hold{false}, release{false};
    std::atomic<int> held{0};
    jd::SecretRead read(const QString &name) override { return in_->read(name); }
    jd::SecretError write(const QString &name, const QString &value) override
    {
        if (hold.load()) {
            ++held;
            while (!release.load()) QThread::msleep(1);
        }
        return in_->write(name, value);
    }
    jd::SecretError remove(const QString &name) override { return in_->remove(name); }
    jd::StoreProbe probe() override { return in_->probe(); }

private:
    std::shared_ptr<jd::MemorySecretStore> in_;
};

struct WinRig {
    QTemporaryDir dir;
    std::unique_ptr<QSettings> settings;
    std::shared_ptr<jd::MemorySecretStore> secrets = std::make_shared<jd::MemorySecretStore>();
    std::shared_ptr<jd::SecretStore> front;
    std::function<jd::BucketOutcome(const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &)> check;
    std::shared_ptr<std::atomic<bool>> rival = std::make_shared<std::atomic<bool>>(false);
    std::atomic<int> started{0};
    QString sharedBucket;
    std::function<void(const char *)> trace;   // called on the thread that does each slow piece of work
    std::function<std::unique_ptr<jd::ObjectStore>(std::unique_ptr<jd::ObjectStore>)> wrapStore;   // what a test does to every store the model opens

    // (the model's password-store probe is a detached thread: it may report after the rig is gone, and then finds this flag false)
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    ~WinRig() { alive->store(false); }
    WinRig()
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
    QString bucketDir() const { return sharedBucket.isEmpty() ? dir.filePath("bucket") : sharedBucket; }
    QString homeDir() const { return dir.filePath("home/alex"); }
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
        s.secrets = front ? front : std::static_pointer_cast<jd::SecretStore>(secrets);
        s.settings = settings.get();
        s.cancelGraceMs = 300;
        s.stateFolder = dir.filePath("state");
        s.homeFolder = homeDir();
        s.hostName = "Desktop";
        s.passphraseParams = jd::PassphraseParams{1, 8192};
        const std::filesystem::path root = std::filesystem::u8path(bucketDir().toStdString());
        auto rv = rival;
        s.makeStore = [root, rv, this](const jd::DriveConfig &c, QString *) -> std::unique_ptr<jd::ObjectStore> {
            std::unique_ptr<jd::ObjectStore> plain = std::make_unique<PrefixStore>(root, c.prefix.toStdString(), rv);
            return wrapStore ? wrapStore(std::move(plain)) : std::move(plain);
        };
        s.trace = [this, alive = alive](const char *what) {
            if (alive->load() && trace) trace(what);
        };
        s.check = [this](const jd::BucketRequest &r, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) { return check(r, progress, cancelled); };
        s.startDrive = [this] { ++started; };
        return s;
    }
    QStringList bucketFiles() const
    {
        QStringList out;
        QDirIterator it(bucketDir(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
        while (it.hasNext()) out << it.next();
        return out;
    }
    void expectNothingWritten() const
    {
        QVERIFY2(settings->allKeys().isEmpty(), qPrintable(settings->allKeys().join(",")));
        QVERIFY2(secrets->names().isEmpty(), qPrintable(secrets->names().join(",")));
        QVERIFY2(bucketFiles().isEmpty(), qPrintable(bucketFiles().join(",")));
    }
};

// What the window does with its dialogs in a test: nothing real.
struct Dialogs {
    QString savePath;
    bool replace = true, printed = true, copied = true;
    QString chosenFolder;
    QStringList printedDocs, copiedTexts, openedFolders;
    void install(SetupWindow &w)
    {
        w.hooks().chooseSaveFile = [this](const QString &) { return savePath; };
        w.hooks().confirmReplace = [this](const QString &) { return replace; };
        w.hooks().print = [this](const QString &d) {
            printedDocs << d;
            return printed;
        };
        w.hooks().copy = [this](const QString &t) {
            copiedTexts << t;
            return copied;
        };
        w.hooks().chooseFolder = [this](const QString &) { return chosenFolder; };
        w.hooks().openFolder = [this](const QString &f) { openedFolders << f; };
    }
};

inline QWidget *named(QWidget *root, const char *name)
{
    return root->findChild<QWidget *>(QString::fromLatin1(name));
}
inline QLineEdit *lineOf(QWidget *w)
{
    if (auto *s = qobject_cast<jd::SecretEdit *>(w)) return s->lineEdit();
    return qobject_cast<QLineEdit *>(w);
}
inline bool shown(QWidget *root, const char *name)
{
    QWidget *w = named(root, name);
    return w && w->isVisibleTo(root);
}
inline QString textOf(QWidget *root, const char *name)
{
    auto *l = qobject_cast<QLabel *>(named(root, name));
    return l ? l->text() : QString("<no label ") + name + ">";
}
inline void typeInto(QWidget *root, const char *name, const QString &text)
{
    QLineEdit *e = lineOf(named(root, name));
    QVERIFY2(e, name);
    e->selectAll();
    if (!e->text().isEmpty()) QTest::keyClick(e, Qt::Key_Delete);
    QTest::keyClicks(e, text);
    if (qobject_cast<jd::SecretEdit *>(e->parentWidget())) {   // the person goes on to the next box: this one shows its start again
        QFocusEvent leave(QEvent::FocusOut);
        QCoreApplication::sendEvent(e, &leave);
    }
}
inline void click(QWidget *root, const char *name)
{
    auto *b = qobject_cast<QAbstractButton *>(named(root, name));
    QVERIFY2(b, name);
    QVERIFY2(b->isEnabled(), name);
    b->click();
}
inline bool enabled(QWidget *root, const char *name)
{
    auto *b = qobject_cast<QAbstractButton *>(named(root, name));
    return b && b->isEnabled();
}

#define STEP(call) \
    do { \
        call; \
        if (QTest::currentTestFailed()) return; \
    } while (false)

// Continue is enabled exactly when the model says (Done has its own Close).
inline void continueFollowsTheModel(SetupWindow &w)
{
    if (w.model()->step() == Step::Done) {
        QVERIFY(enabled(&w, "continue"));
        return;
    }
    QCOMPARE(enabled(&w, "continue"), w.model()->canContinue());
    QCOMPARE(enabled(&w, "back"), w.model()->canGoBack());
}

inline void goTo(SetupWindow &w, Step s)
{
    QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), s, kWait);
    QVERIFY(shown(&w, "continue"));
}

inline void chooseIntent(SetupWindow &w, bool newDrive)
{
    QTRY_VERIFY_WITH_TIMEOUT(shown(&w, newDrive ? "intentNew" : "intentExisting"), kWait);
    QVERIFY(!enabled(&w, "continue"));   // nothing chosen, store not asked yet or not chosen
    click(&w, newDrive ? "intentNew" : "intentExisting");
    QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
    STEP(continueFollowsTheModel(w));
    click(&w, "continue");
    goTo(w, Step::Storage);
}
inline void fillStorage(SetupWindow &w, const QString &bucket = "jeff-drive")
{
    QVERIFY(!enabled(&w, "continue"));
    click(&w, "service0");
    typeInto(&w, "field_AccountId", kId32);
    typeInto(&w, "field_Bucket", bucket);
    typeInto(&w, "field_AccessKey", kAccess32);
    QVERIFY(!enabled(&w, "continue"));   // the secret key is missing
    typeInto(&w, "field_SecretKey", kSecret64);
    QVERIFY(enabled(&w, "continue"));
    QCOMPARE(w.findChild<QPushButton *>("continue")->text(), QString("Test This Bucket"));
    STEP(continueFollowsTheModel(w));
    click(&w, "continue");
    goTo(w, Step::Test);
}
inline void passTest(SetupWindow &w)
{
    QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
    QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
    STEP(continueFollowsTheModel(w));
    click(&w, "continue");
}
inline void chooseFolderAndFinish(SetupWindow &w, WinRig &r)
{
    QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Folder, kWait);
    QCOMPARE(lineOf(named(&w, "folder"))->text(), r.homeDir() + "/JeffDrive");
    QCOMPARE(lineOf(named(&w, "computerName"))->text(), QString("Desktop"));
    QCOMPARE(w.findChild<QPushButton *>("continue")->text(), QString("Finish"));
    STEP(continueFollowsTheModel(w));
    click(&w, "continue");
    QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Done, kWait);
}

inline bool waitFor(const std::function<bool()> &done)
{
    QElapsedTimer t;
    t.start();
    while (!done()) {
        if (t.elapsed() > kWait) return false;
        QTest::qWait(5);
    }
    return true;
}

// Another computer's setup, through the model alone: a new encrypted drive in `bucket`, and its recovery key.
inline QString otherComputerMakesDrive(const QString &bucket, const QString &folderName)
{
    WinRig other;
    other.sharedBucket = bucket;
    jd::SetupModel m(other.services());
    m.setIntent(jd::SetupIntent::NewDrive);
    if (!waitFor([&] { return m.canContinue(); })) return QString();
    m.next();
    m.setService(jd::Service::CloudflareR2);
    jd::StorageInput in;
    in.accountId = kId32;
    in.bucket = "jeff-drive";
    in.accessKey = kAccess32;
    in.secretKey = kSecret64;
    m.setInput(in);
    m.next();
    if (!waitFor([&] { return m.testDone() && m.canContinue(); })) return QString();
    m.next();
    m.setPassphrase(kPassphrase);
    m.setPassphraseAgain(kPassphrase);
    m.next();
    if (!waitFor([&] { return m.step() == Step::RecoveryKey; })) return QString();
    m.recoveryKeyPrinted();
    m.setRecoveryKeyConfirmed(true);
    const QString key = m.recoveryKey();
    m.next();
    m.setFolder(other.homeDir() + "/" + folderName);
    m.next();
    if (!waitFor([&] { return m.step() == Step::Done; })) return QString();
    return key;
}


} // namespace jdwin
