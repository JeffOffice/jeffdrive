#include "testmain.h"

#include "setupwindow_rig.h"
#include "teststore.h"
#include "appshell.h"
#include "mainwindow.h"
#include "synccontroller.h"
#include "traymenu.h"
#include "trayicons.h"

#include "app/theme.h"
#include "app/icons.h"

#include <QDir>
#include <QApplication>
#include <QLabel>
#include <QLayout>
#include <QMenu>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QTimer>
#include <QPainter>
#include <QTest>

using jd::SyncController;
using namespace jdwin;

// Pictures for people to look at: runs only when JD_SHOT_DIR names a folder. applyUiTheme changes the whole program's
// style, which is why this is kept out of an ordinary run.
class ShotTests : public QObject {
    Q_OBJECT
    QString m_dir;

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }
    void mainWindows()
    {
        const QList<QPair<QString, QString>> states = {{"uptodate", "up-to-date"}, {"syncing", "syncing"}, {"needsyou", "needs-you"}, {"", "not-set-up"}};
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            for (const auto &s : states) {
                SyncController c;
                if (!s.first.isEmpty()) QVERIFY(c.applyDemoState(s.first));
                jd::MainWindow w(&c, true);
                w.resize(900, 620);
                w.show();
                QVERIFY(QTest::qWaitForWindowExposed(&w));
                QVERIFY(w.grab().save(QStringLiteral("%1/main-%2-%3.png").arg(m_dir, s.second, theme == 1 ? "light" : "dark")));
            }
        }
    }
    void trayMenus()
    {
        const QList<QPair<QString, QString>> states = {{"uptodate", "up-to-date"}, {"syncing", "syncing"}, {"paused", "paused"}, {"needsyou", "needs-you"}};
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            for (const auto &s : states) {
                SyncController c;
                QVERIFY(c.applyDemoState(s.first));
                jd::TrayMenu m(&c);
                QMenu *menu = m.menu();
                menu->ensurePolished();
                menu->resize(menu->sizeHint());
                QVERIFY(menu->grab().save(QStringLiteral("%1/tray-menu-%2-%3.png").arg(m_dir, s.second, theme == 1 ? "light" : "dark")));
            }
        }
    }
    // The Status page and the tray menu in states a real runner is in (over a bucket in memory), not made-up ones.
    void realStates()
    {
        using namespace jdtest;
        const QString names[] = {"uptodate", "syncing", "paused", "notconnected", "needsyou"};
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            for (const QString &name : names) {
                Rig r;
                QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::UpToDate, kWait);
                writeFile(nameOf(r.folder(), "Letters/Zoning appeal.docx"), randomBytes(5000, 1));
                writeFile(nameOf(r.folder(), "Budget 2027.xlsx"), randomBytes(5000, 2));
                QTRY_VERIFY_WITH_TIMEOUT(r.recentHas("Budget 2027.xlsx") && r.recentHas("Letters/Zoning appeal.docx") && r.state() == S::UpToDate, kWait);
                if (name == "syncing") {
                    r.flags->putDelayMs = 300;
                    for (int i = 0; i < 40; ++i) writeFile(nameOf(r.folder(), QString("Photos/IMG_%1.jpg").arg(2200 + i)), randomBytes(4000, unsigned(10 + i)));
                    QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::Syncing && r.controller.status().filesLeft > 0, kWait);
                } else if (name == "paused") {
                    r.controller.pause(SyncController::PauseChoice::OneHour);
                    QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::Paused, kWait);
                } else if (name == "notconnected") {
                    r.flags->down = true;
                    writeFile(nameOf(r.folder(), "again.txt"), "x");
                    QTRY_VERIFY_WITH_TIMEOUT(r.state() == S::NotConnected, kWait);
                } else if (name == "needsyou") {
                    QVERIFY(QDir(r.folder()).removeRecursively());
                    QTRY_VERIFY_WITH_TIMEOUT((r.bridge->runner().recheck(), r.state() == S::NeedsYou), kWait);
                }
                const QString tail = QStringLiteral("%1-%2.png").arg(name, theme == 1 ? "light" : "dark");
                {
                    jd::MainWindow w(&r.controller, true);
                    w.resize(900, 620);
                    w.show();
                    QVERIFY(QTest::qWaitForWindowExposed(&w));
                    QVERIFY(w.grab().save(m_dir + "/real-status-" + tail));
                }
                {
                    jd::TrayMenu m(&r.controller);
                    QMenu *menu = m.menu();
                    menu->ensurePolished();
                    menu->resize(menu->sizeHint());
                    QVERIFY(menu->grab().save(m_dir + "/real-tray-" + tail));
                }
                r.bridge->quit();
            }
        }
    }
    void trayIcons()
    {
        const jd::TrayMark marks[] = {jd::TrayMark::Check, jd::TrayMark::Arrows, jd::TrayMark::Pause, jd::TrayMark::Exclamation};
        const int sizes[] = {16, 22, 32, 64};
        // one row per size, the four states side by side, on light and on dark
        for (const int zoom : {1, 5}) {
            const int cell = 76 * zoom;
            QImage im(2 * 4 * cell, (zoom == 1 ? 4 : 3) * cell, QImage::Format_ARGB32);
            QPainter p(&im);
            p.fillRect(QRect(0, 0, im.width() / 2, im.height()), QColor(0xF1, 0xF2, 0xF5));
            p.fillRect(QRect(im.width() / 2, 0, im.width() / 2, im.height()), QColor(0x17, 0x1A, 0x1F));
            for (int half = 0; half < 2; ++half)
                for (int col = 0; col < 4; ++col)
                    for (int row = 0; row < (zoom == 1 ? 4 : 3); ++row) {
                        const int px = sizes[row] * zoom;
                        const QPixmap pm = jd::trayPixmap(marks[col], px);
                        p.drawPixmap(half * im.width() / 2 + col * cell + (cell - px) / 2, row * cell + (cell - px) / 2, pm);
                    }
            p.end();
            QVERIFY(im.save(QStringLiteral("%1/tray-icons%2.png").arg(m_dir, zoom == 1 ? "" : "-zoom")));
        }
    }
};

namespace {

// A store that refuses on purpose: reads, or deletes.
class FaultStore : public jd::ObjectStore {
public:
    FaultStore(std::unique_ptr<jd::ObjectStore> in, bool failReads, bool failRemove) : in_(std::move(in)), reads_(failReads), remove_(failRemove) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return in_->put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return in_->putIfAbsent(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { return reads_ ? bad<jd::Bytes>() : in_->get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { return reads_ ? bad<jd::Bytes>() : in_->getRange(k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return reads_ ? bad<jd::Tail>() : in_->getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override { return reads_ ? bad<bool>() : in_->exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override
    {
        return reads_ ? bad<std::vector<std::string>>() : in_->list(p, a, n);
    }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return reads_ ? bad<std::vector<std::string>>() : in_->listFolders(p, n); }
    jd::Status remove(const std::string &k) override { return remove_ ? jd::Status::error(jd::Status::IoError, "refused") : in_->remove(k); }

private:
    template <class T> static jd::Result<T> bad()
    {
        jd::Result<T> r;
        r.status = jd::Status::error(jd::Status::IoError, "no connection");
        return r;
    }
    std::unique_ptr<jd::ObjectStore> in_;
    bool reads_, remove_;
};

// The password store whose first look is held until released (as a slow store would hold it).
class SlowProbe : public jd::MemorySecretStore {
public:
    std::atomic<bool> release{false};
    jd::StoreProbe probe() override
    {
        while (!release.load()) QThread::msleep(2);
        return jd::MemorySecretStore::probe();
    }
};

const QString kAwsKey = "AKIAIOSFODNN7EXAMPLE";
const QString kAwsSecret = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";

} // namespace

// Pictures of every setup screen and every state of it, light and dark, at the design's window size. Runs only when
// JD_SETUP_SHOT_DIR names a folder. Every value in them is made up (the keys are the documented examples, the bucket is
// "my-drive-bucket", the folder is /home/alex/JeffDrive); the test's own temporary folder is cut out of every path shown.
class SetupShotTests : public QObject {
    Q_OBJECT
    QString m_dir;
    int m_n = 0;
    QString m_tone;
    using Check = std::function<jd::BucketOutcome(const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &)>;

    void snap(QWidget *w, const QString &name, const QString &tmpRoot = QString())
    {
        if (!tmpRoot.isEmpty()) {   // a path as the person would see it
            for (QLineEdit *e : w->findChildren<QLineEdit *>())
                if (e->text().contains(tmpRoot)) e->setText(QString(e->text()).replace(tmpRoot, QString()));
            for (QLabel *l : w->findChildren<QLabel *>())
                if (l->text().contains(tmpRoot)) l->setText(QString(l->text()).replace(tmpRoot, QString()));
        }
        QCoreApplication::processEvents();
        if (auto *sw = qobject_cast<SetupWindow *>(w))   // the window is at least what its page needs, so nothing here is cut off
            QVERIFY2(sw->layout()->minimumSize().height() <= sw->height(), qPrintable(name + ": " + QString::number(sw->layout()->minimumSize().height())));
        const QString file = QStringLiteral("%1/%2-%3-%4.png").arg(m_dir).arg(++m_n, 2, 10, QLatin1Char('0')).arg(name, m_tone);
        QVERIFY2(w->grab().save(file), qPrintable(file));
    }
    static void fillS3(SetupWindow &w)
    {
        click(&w, "service1");
        typeInto(&w, "field_Region", "us-east-1");
        typeInto(&w, "field_Bucket", "my-drive-bucket");
        typeInto(&w, "field_AccessKey", kAwsKey);
        typeInto(&w, "field_SecretKey", kAwsSecret);
    }
    static void toStorage(SetupWindow &w, bool newDrive = true)
    {
        chooseIntent(w, newDrive);
    }
    static void toTest(SetupWindow &w, bool newDrive = true)
    {
        chooseIntent(w, newDrive);
        fillS3(w);
        QVERIFY(enabled(&w, "continue"));
        click(&w, "continue");
        goTo(w, Step::Test);
    }
    static void toEncryption(SetupWindow &w, bool newDrive = true)
    {
        toTest(w, newDrive);
        if (QTest::currentTestFailed()) return;
        passTest(w);
        if (QTest::currentTestFailed()) return;
        goTo(w, Step::Encryption);
    }
    static void toRecoveryKey(SetupWindow &w)
    {
        toEncryption(w);
        if (QTest::currentTestFailed()) return;
        typeInto(&w, "passphrase", "maple orbit lantern velvet");
        typeInto(&w, "passphraseAgain", "maple orbit lantern velvet");
        click(&w, "continue");
        goTo(w, Step::RecoveryKey);
    }
    static void toFolder(SetupWindow &w)
    {
        toEncryption(w);
        if (QTest::currentTestFailed()) return;
        click(&w, "encryptionToggle");
        click(&w, "continue");
        goTo(w, Step::Folder);
    }
    static jd::BucketOutcome withChecks(bool usable, bool leftBehind = false)
    {
        jd::BucketOutcome o = WinRig::usable();
        auto row = [](jd::BucketRow::Kind k, const QString &t, const QString &todo = QString()) {
            jd::BucketRow r;
            r.kind = k;
            r.text = t;
            r.whatToDo = todo;
            return r;
        };
        using K = jd::BucketRow::Kind;
        if (!usable) {
            o = jd::BucketOutcome();
            o.headline = "This bucket cannot be used yet";
            o.whatToDo = "In your storage account, give this key read and write access to the bucket \"my-drive-bucket\".";
            o.groups << row(K::Ok, "The keys are accepted") << row(K::Problem, "Files cannot be written to this bucket",
                                                                    "In your storage account, give this key read and write access to the bucket \"my-drive-bucket\".")
                     << row(K::NotRun, "Large uploads can be done in parts and resumed");
            o.all = o.groups;
            return o;
        }
        o.all << row(K::Ok, "The keys are accepted") << row(K::Ok, "The bucket can be found") << row(K::Ok, "Files can be written") << row(K::Ok, "Files can be read back")
              << row(K::Ok, "Files can be listed") << row(K::Ok, "Files can be deleted") << row(K::Ok, "Large uploads can be done in parts and resumed");
        if (leftBehind) {
            o.leftBehind = true;
            o.leftover = "JeffDrive could not remove everything its test made. Some test files, and perhaps an unfinished upload, may still be in your bucket, in the folder named jeffdrive-test-2f9c1a. You can delete that folder yourself.";
            o.groups << row(K::Note, o.leftover);
        } else {
            o.groups[0].text = "The keys are accepted";
            o.groups << row(K::Note, "One thing works differently here: this service does not offer \"write only if new,\" so JeffDrive checks first and then writes. Nothing stops working.");
        }
        return o;
    }

    struct Scenario {
        QString name;
        std::function<void()> run;
    };

    void runAll()
    {
        const QList<Scenario> scenarios = {
            {"start", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 QVERIFY(QTest::qWaitForWindowExposed(&w));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->passwordStore() == jd::PasswordStore::Ready, kWait);
                 snap(&w, "start");
                 click(&w, "intentNew");
                 snap(&w, "start-chosen");
             }},
            {"start-checking", [this] {
                 WinRig r;
                 auto slow = std::make_shared<SlowProbe>();
                 r.front = slow;
                 SetupWindow w(r.services());
                 w.show();
                 QVERIFY(QTest::qWaitForWindowExposed(&w));
                 snap(&w, "start-checking-password-store");
                 slow->release = true;
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->passwordStore() == jd::PasswordStore::Ready, kWait);
             }},
            {"start-no-store", [this] {
                 WinRig r;
                 r.secrets->failWith(jd::SecretError::NoStoreAvailable);
                 SetupWindow w(r.services());
                 w.show();
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
                 snap(&w, "start-no-password-store");
             }},
            {"start-store-error", [this] {
                 WinRig r;
                 r.secrets->failWith(jd::SecretError::Other);
                 SetupWindow w(r.services());
                 w.show();
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
                 snap(&w, "start-password-store-error");
             }},
            {"start-has-drive", [this] {
                 WinRig r;
                 r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
                 SetupWindow w(r.services());
                 w.show();
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
                 click(&w, "intentNew");
                 snap(&w, "start-this-computer-has-a-drive");
             }},
            {"storage", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toStorage(w));
                 click(&w, "service0");
                 snap(&w, "storage-cloudflare-empty");
                 click(&w, "service1");
                 fillS3(w);
                 snap(&w, "storage-amazon-filled");
                 w.findChild<jd::SecretEdit *>("field_SecretKey")->findChild<QAbstractButton *>("show")->click();
                 snap(&w, "storage-amazon-secret-shown");
                 click(&w, "service4");
                 typeInto(&w, "field_Address", "https://minio.example.com");
                 typeInto(&w, "field_Bucket", "my-drive-bucket");
                 snap(&w, "storage-own-server");
             }},
            {"storage-problem", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toStorage(w));
                 click(&w, "service1");
                 typeInto(&w, "field_Region", "us-east-1");
                 typeInto(&w, "field_Bucket", "My Drive Bucket");
                 typeInto(&w, "field_AccessKey", kAwsSecret);
                 typeInto(&w, "field_SecretKey", kAwsKey);
                 snap(&w, "storage-problems");
             }},
            {"test-checking", [this] {
                 WinRig r;
                 std::atomic<bool> release{false};
                 std::atomic<bool> in{false};
                 r.check = [&](const jd::BucketRequest &, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
                     progress(5, 15);
                     in = true;
                     while (!release.load() && !cancelled.load()) QThread::msleep(2);
                     return WinRig::usable();
                 };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w));
                 QTRY_VERIFY_WITH_TIMEOUT(in.load(), kWait);
                 QTRY_COMPARE_WITH_TIMEOUT(w.findChild<QProgressBar *>("testProgress")->value(), 5, kWait);
                 snap(&w, "test-checking");
                 release = true;
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
             }},
            {"test-works", [this] {
                 WinRig r;
                 r.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) { return withChecks(true); };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-works");
                 click(&w, "showAll");
                 snap(&w, "test-all-checks");
             }},
            {"test-backblaze", [this] {
                 WinRig r;
                 r.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) { return WinRig::usable(); };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(chooseIntent(w, true));
                 click(&w, "service2");
                 typeInto(&w, "field_Region", "us-west-004");
                 typeInto(&w, "field_Bucket", "my-drive-bucket");
                 typeInto(&w, "field_AccessKey", "0123456789abcdef01234abcd");
                 typeInto(&w, "field_SecretKey", "K004AbCdEfGhIjKlMnOpQrStUvWxYz0");
                 click(&w, "continue");
                 STEP(goTo(w, Step::Test));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-works-with-advice");
             }},
            {"test-cannot-use", [this] {
                 WinRig r;
                 r.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) { return withChecks(false); };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-cannot-be-used");
             }},
            {"test-left-behind", [this] {
                 WinRig r;
                 r.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) { return withChecks(true, true); };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-test-files-left");
             }},
            {"test-cannot-look", [this] {
                 WinRig r;
                 r.wrapStore = [](std::unique_ptr<jd::ObjectStore> in) { return std::unique_ptr<jd::ObjectStore>(new FaultStore(std::move(in), true, false)); };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-could-not-look-inside");
             }},
            {"test-no-drive", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w, false));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-no-drive-in-this-bucket");
             }},
            {"test-other-files", [this] {
                 WinRig r;
                 QFile f(r.bucketDir() + "/holiday.jpg");
                 QVERIFY(f.open(QIODevice::WriteOnly));
                 f.write("x");
                 f.close();
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-bucket-has-other-files");
             }},
            {"test-existing-drive", [this] {
                 WinRig r;
                 r.sharedBucket = r.dir.filePath("shared");
                 QDir().mkpath(r.sharedBucket);
                 otherComputerMakesDrive(r.sharedBucket, "Other");
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toTest(w, false));
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "test-bucket-holds-a-drive");
             }},
            {"encryption", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toEncryption(w));
                 snap(&w, "encryption");
                 typeInto(&w, "passphrase", "abc");
                 snap(&w, "encryption-too-short");
                 typeInto(&w, "passphrase", "aaaaaaaabbbb");
                 snap(&w, "encryption-weak");
                 typeInto(&w, "passphrase", "maple orbit lantern velvet");
                 typeInto(&w, "passphraseAgain", "maple orbit");
                 snap(&w, "encryption-mismatch");
                 typeInto(&w, "passphraseAgain", "maple orbit lantern velvet");
                 snap(&w, "encryption-strong");
                 click(&w, "encryptionToggle");
                 snap(&w, "encryption-off");
             }},
            {"encryption-busy", [this] {
                 WinRig r;
                 std::atomic<bool> release{false}, in{false};
                 r.trace = [&](const char *what) {
                     if (QByteArray(what) != "derive") return;
                     in = true;
                     while (!release.load()) QThread::msleep(2);
                 };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toEncryption(w));
                 typeInto(&w, "passphrase", "maple orbit lantern velvet");
                 typeInto(&w, "passphraseAgain", "maple orbit lantern velvet");
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(in.load(), kWait);
                 snap(&w, "encryption-working");
                 release = true;
                 goTo(w, Step::RecoveryKey);
             }},
            {"join", [this] {
                 WinRig r;
                 r.sharedBucket = r.dir.filePath("shared");
                 QDir().mkpath(r.sharedBucket);
                 const QString key = otherComputerMakesDrive(r.sharedBucket, "Other");
                 QVERIFY(!key.isEmpty());
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toEncryption(w, false));
                 snap(&w, "join-passphrase");
                 typeInto(&w, "passphrase", "not the right words");
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
                 snap(&w, "join-wrong-passphrase");
                 click(&w, "useRecoveryKey");
                 snap(&w, "join-recovery-key");
                 typeInto(&w, "recoveryEntry", "AAAA-BBBB-CCCC-DDDD");
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
                 snap(&w, "join-wrong-recovery-key");
             }},
            {"join-busy", [this] {
                 WinRig r;
                 r.sharedBucket = r.dir.filePath("shared");
                 QDir().mkpath(r.sharedBucket);
                 otherComputerMakesDrive(r.sharedBucket, "Other");
                 std::atomic<bool> release{false}, in{false};
                 r.trace = [&](const char *what) {
                     if (QByteArray(what) != "unlock") return;
                     in = true;
                     while (!release.load()) QThread::msleep(2);
                 };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toEncryption(w, false));
                 typeInto(&w, "passphrase", "correct horse battery staple");
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(in.load(), kWait);
                 snap(&w, "join-checking-passphrase");
                 release = true;
                 goTo(w, Step::Folder);
             }},
            {"recovery-key", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 Dialogs d;
                 d.install(w);
                 w.show();
                 STEP(toRecoveryKey(w));
                 snap(&w, "recovery-key");
                 d.savePath = r.homeDir() + "/JeffDrive/key.txt";
                 QDir().mkpath(r.homeDir() + "/JeffDrive");
                 click(&w, "save");
                 snap(&w, "recovery-key-save-inside-drive-folder", r.dir.path());
                 d.savePath = r.dir.filePath("no such folder/key.txt");
                 click(&w, "save");
                 snap(&w, "recovery-key-cannot-save");
                 click(&w, "copy");
                 click(&w, "kept");
                 snap(&w, "recovery-key-ready");
             }},
            {"recovery-key-replace", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 const QString existing = r.dir.filePath("JeffDrive recovery key.txt");
                 w.hooks().chooseSaveFile = [existing](const QString &) { return existing; };
                 w.show();
                 STEP(toRecoveryKey(w));
                 QFile f(existing);
                 QVERIFY(f.open(QIODevice::WriteOnly));
                 f.write("old");
                 f.close();
                 // the real question, asked by the window as it asks it, and grabbed while it is up
                 QTimer poll;
                 poll.setInterval(20);
                 connect(&poll, &QTimer::timeout, this, [this, &poll] {
                     auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                     if (!box) return;
                     poll.stop();
                     snap(box, "recovery-key-replace-question");
                     box->reject();
                 });
                 poll.start();
                 click(&w, "save");
             }},
            {"folder", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toFolder(w));
                 snap(&w, "folder", r.dir.path());
                 typeInto(&w, "folder", r.homeDir());
                 snap(&w, "folder-home-folder", r.dir.path());
                 QDir().mkpath(r.homeDir() + "/Old");
                 QFile f(r.homeDir() + "/Old/notes.txt");
                 QVERIFY(f.open(QIODevice::WriteOnly));
                 f.close();
                 typeInto(&w, "folder", r.homeDir() + "/Old");
                 snap(&w, "folder-already-has-files", r.dir.path());
             }},
            {"folder-busy", [this] {
                 WinRig r;
                 auto hold = std::make_shared<HoldingSecrets>(r.secrets);
                 r.front = hold;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toFolder(w));
                 hold->hold = true;
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(hold->held.load() > 0, kWait);
                 snap(&w, "folder-finishing", r.dir.path());
                 hold->release = true;
                 QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Done, kWait);
                 snap(&w, "done", r.dir.path());
             }},
            {"folder-refused", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toFolder(w));
                 r.secrets->failWith(jd::SecretError::Denied);
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty() && !w.model()->busy(), kWait);
                 snap(&w, "folder-password-store-refused", r.dir.path());
             }},
            {"folder-rollback", [this] {
                 WinRig r;
                 r.wrapStore = [](std::unique_ptr<jd::ObjectStore> in) { return std::unique_ptr<jd::ObjectStore>(new FaultStore(std::move(in), false, true)); };
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toFolder(w));
                 // the settings cannot be saved, and the bucket will not let the drive's key go: setup cannot take everything back
                 QFile::setPermissions(r.dir.filePath("settings.ini"), QFileDevice::ReadOwner);
                 QDir(r.dir.path()).mkpath("x");
                 QFile::setPermissions(r.dir.path(), QFileDevice::ReadOwner | QFileDevice::ExeOwner);
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->busy(), kWait);
                 QFile::setPermissions(r.dir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
                 snap(&w, "folder-could-not-take-everything-back", r.dir.path());
             }},
            {"folder-join", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 Dialogs d;
                 d.install(w);
                 w.show();
                 STEP(toRecoveryKey(w));
                 click(&w, "kept");
                 click(&w, "copy");
                 click(&w, "continue");
                 goTo(w, Step::Folder);
                 r.rival->store(true);
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->canJoinInstead(), kWait);
                 snap(&w, "folder-another-computer-made-the-drive", r.dir.path());
             }},
            {"storage-tile-focus", [this] {   // the chosen tile (check mark) and a tile that only has the keyboard focus
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 w.activateWindow();
                 QTest::qWaitForWindowActive(&w);
                 STEP(toStorage(w));
                 click(&w, "service1");
                 named(&w, "service3")->setFocus();
                 snap(&w, "storage-chosen-and-focused-tiles");
             }},
            {"keys-missing-status", [this] {
                 WinRig r;
                 r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
                 r.settings->setValue("drive/endpoint", "https://s3.us-east-1.amazonaws.com");
                 r.settings->setValue("drive/region", "us-east-1");
                 r.settings->setValue("drive/bucket", "my-drive-bucket");
                 r.settings->setValue("drive/encrypted", true);
                 jd::AppShell shell(false);
                 shell.setSetupServices([&r] { return r.services(); });
                 shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
                 QTRY_VERIFY_WITH_TIMEOUT(shell.startFinished(), kWait);
                 shell.window()->resize(900, 620);
                 shell.window()->show();
                 QVERIFY(QTest::qWaitForWindowExposed(shell.window()));
                 snap(shell.window(), "keys-missing-status");
             }},
            {"reenter", [this] {
                 QTemporaryDir shared;
                 QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
                 WinRig r;
                 r.sharedBucket = shared.path();
                 r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
                 r.settings->setValue("drive/endpoint", "https://s3.us-east-1.amazonaws.com");
                 r.settings->setValue("drive/region", "us-east-1");
                 r.settings->setValue("drive/bucket", "my-drive-bucket");
                 r.settings->setValue("drive/encrypted", true);
                 jd::SetupModel::Services svc = r.services();
                 svc.reenterKeys = true;
                 SetupWindow w(svc);
                 Dialogs d;
                 d.install(w);
                 w.show();
                 QVERIFY(QTest::qWaitForWindowExposed(&w));
                 snap(&w, "reenter-storage");
                 typeInto(&w, "field_AccessKey", kAwsKey);
                 typeInto(&w, "field_SecretKey", kAwsSecret);
                 QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
                 snap(&w, "reenter-storage-keys-typed");
                 click(&w, "continue");
                 goTo(w, Step::Test);
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone() && enabled(&w, "continue"), kWait);
                 snap(&w, "reenter-test-works");
                 click(&w, "continue");
                 goTo(w, Step::Encryption);
                 snap(&w, "reenter-passphrase");
                 typeInto(&w, "passphrase", "maple orbit lantern velvet");
                 snap(&w, "reenter-passphrase-wrong-typed");
                 click(&w, "continue");
                 QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
                 snap(&w, "reenter-wrong-passphrase");
             }},
            {"reenter-refused", [this] {
                 WinRig r;   // an empty bucket: no drive here, so nothing is made
                 r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
                 r.settings->setValue("drive/endpoint", "https://s3.us-east-1.amazonaws.com");
                 r.settings->setValue("drive/region", "us-east-1");
                 r.settings->setValue("drive/bucket", "my-drive-bucket");
                 r.settings->setValue("drive/encrypted", false);
                 jd::SetupModel::Services svc = r.services();
                 svc.reenterKeys = true;
                 SetupWindow w(svc);
                 w.show();
                 typeInto(&w, "field_AccessKey", kAwsKey);
                 typeInto(&w, "field_SecretKey", kAwsSecret);
                 QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
                 click(&w, "continue");
                 goTo(w, Step::Test);
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "reenter-bucket-has-no-drive");
             }},
            {"reenter-other-drive", [this] {
                 QTemporaryDir shared;
                 QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
                 WinRig r;   // the settings say a drive that is not encrypted; the bucket holds an encrypted one
                 r.sharedBucket = shared.path();
                 r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
                 r.settings->setValue("drive/endpoint", "https://s3.us-east-1.amazonaws.com");
                 r.settings->setValue("drive/region", "us-east-1");
                 r.settings->setValue("drive/bucket", "my-drive-bucket");
                 r.settings->setValue("drive/encrypted", false);
                 jd::SetupModel::Services svc = r.services();
                 svc.reenterKeys = true;
                 SetupWindow w(svc);
                 w.show();
                 typeInto(&w, "field_AccessKey", kAwsKey);
                 typeInto(&w, "field_SecretKey", kAwsSecret);
                 QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
                 click(&w, "continue");
                 goTo(w, Step::Test);
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
                 snap(&w, "reenter-bucket-holds-a-different-drive");
             }},
            {"reenter-done", [this] {
                 QTemporaryDir shared;
                 const QString key = otherComputerMakesDrive(shared.path(), "Other");
                 QVERIFY(!key.isEmpty());
                 WinRig r;
                 r.sharedBucket = shared.path();
                 r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
                 r.settings->setValue("drive/endpoint", "https://s3.us-east-1.amazonaws.com");
                 r.settings->setValue("drive/region", "us-east-1");
                 r.settings->setValue("drive/bucket", "my-drive-bucket");
                 r.settings->setValue("drive/encrypted", true);
                 jd::SetupModel::Services svc = r.services();
                 svc.reenterKeys = true;
                 SetupWindow w(svc);
                 w.show();
                 typeInto(&w, "field_AccessKey", kAwsKey);
                 typeInto(&w, "field_SecretKey", kAwsSecret);
                 QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
                 click(&w, "continue");
                 goTo(w, Step::Test);
                 QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone() && enabled(&w, "continue"), kWait);
                 click(&w, "continue");
                 goTo(w, Step::Encryption);
                 typeInto(&w, "passphrase", kPassphrase);
                 snap(&w, "reenter-finish-ready");
                 click(&w, "continue");
                 QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Done, kWait);
                 snap(&w, "reenter-done");
             }},
            {"cancel-question", [this] {
                 WinRig r;
                 SetupWindow w(r.services());
                 w.show();
                 STEP(toStorage(w));
                 click(&w, "service0");
                 typeInto(&w, "field_Bucket", "my-drive-bucket");
                 click(&w, "cancel");
                 QMessageBox *box = nullptr;
                 QTRY_VERIFY_WITH_TIMEOUT((box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(), kWait);
                 QTest::qWaitForWindowExposed(box);
                 snap(box, "cancel-question");
                 box->button(QMessageBox::Cancel)->click();
             }},
        };
        for (const Scenario &s : scenarios) {
            qInfo("shot: %s", qPrintable(s.name));
            s.run();
            if (QTest::currentTestFailed()) return;
        }
    }

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_SETUP_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_SETUP_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }
    void everyScreenAndState()
    {
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            m_n = 0;
            m_tone = theme == 1 ? "light" : "dark";
            runAll();
            if (QTest::currentTestFailed()) return;
        }
    }
};

JD_TEST(ShotTests);
JD_TEST(SetupShotTests);
#include "shots_test.moc"
