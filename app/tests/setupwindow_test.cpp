// The setup window, driven the way a person drives it: whole setups, every problem state, and the keyboard. Over the model's own
// test doubles (the password store in memory, a bucket that is a folder), with the screen's dialogs and printer replaced.
#include "testmain.h"

#include "setupwindow_rig.h"

#include "appshell.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QAction>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QMenu>
#include <QPointer>
#include <QSignalSpy>
#include <QThread>
#include <QFile>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include "app/theme.h"

#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <mutex>

using namespace jdtest;
using namespace jdwin;

class SetupWindowTests : public QObject {
    Q_OBJECT

private Q_SLOTS:
    // The window's size follows the style sheet, which a bare program has not applied yet: the light theme is the known state to start from
    // (before, a class that ran earlier happened to apply it).
    void initTestCase() { jp::applyUiTheme(1); }
    void aNewEncryptedDriveThroughTheWholeWindow()
    {
        WinRig r;
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        QCOMPARE(w.size(), SetupWindow::designSize());
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        QVERIFY(shown(&w, "testTitle"));
        QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
        QCOMPARE(textOf(&w, "testTitle"), QString("This bucket works with JeffDrive"));
        QCOMPARE(textOf(&w, "testSummary"), w.model()->testSummary());
        QVERIFY(!w.model()->testSummary().isEmpty());
        QCOMPARE(w.findChildren<QWidget *>("row").size(), 4);   // three checks, and the bucket's own row
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        QVERIFY(!enabled(&w, "continue"));
        typeInto(&w, "passphrase", kPassphrase);
        typeInto(&w, "passphraseAgain", kPassphrase);
        QVERIFY(enabled(&w, "continue"));
        STEP(continueFollowsTheModel(w));
        click(&w, "continue");
        goTo(w, Step::RecoveryKey);
        QCOMPARE(textOf(&w, "recoveryKey"), w.model()->recoveryKeyLines().join("\n"));
        QVERIFY(!enabled(&w, "continue"));
        click(&w, "kept");
        QVERIFY(!enabled(&w, "continue"));   // ticked, but not printed, saved, or copied
        click(&w, "copy");
        QCOMPARE(d.copiedTexts, QStringList{w.model()->recoveryKey()});
        QVERIFY(enabled(&w, "continue"));
        STEP(continueFollowsTheModel(w));
        click(&w, "continue");
        STEP(chooseFolderAndFinish(w, r));
        QVERIFY(shown(&w, "doneTitle"));
        QCOMPARE(textOf(&w, "doneTitle"), QString("JeffDrive is running"));
        QCOMPARE(r.started.load(), 1);
        QCOMPARE(r.settings->value("drive/bucket").toString(), QString("jeff-drive"));
        QVERIFY(r.secrets->names().contains("drive/secretKey"));
        QVERIFY(!r.bucketFiles().isEmpty());
        QCOMPARE(w.findChild<QPushButton *>("continue")->text(), QString("Close"));
        QVERIFY(!shown(&w, "back") && !shown(&w, "cancel"));
        click(&w, "openFolder");
        QCOMPARE(d.openedFolders, QStringList{r.homeDir() + "/JeffDrive"});
        QSignalSpy closed(&w, &SetupWindow::doneClosed);
        click(&w, "continue");
        QCOMPARE(closed.count(), 1);
        QVERIFY(!w.isVisible());
    }
    void addingThisComputerWithThePassphrase()
    {
        WinRig r;
        r.sharedBucket = r.dir.filePath("shared");
        QDir().mkpath(r.sharedBucket);
        otherComputerMakesDrive(r.sharedBucket, "Other");
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(chooseIntent(w, false));
        STEP(fillStorage(w));
        QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
        QVERIFY(w.model()->joiningExisting());
        QCOMPARE(textOf(&w, "testNotice"), w.model()->notice());
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        QVERIFY(shown(&w, "passphrase"));
        QVERIFY(!shown(&w, "passphraseAgain"));   // one box: the drive's own passphrase
        QCOMPARE(w.findChild<QLabel *>("encryptionTitle")->text(), QString("Enter your passphrase"));
        typeInto(&w, "passphrase", "not the right words");
        click(&w, "continue");
        QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
        QCOMPARE(w.model()->problem(), QString("That passphrase does not open this drive. Check it for typing mistakes, or use your recovery key."));
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QCOMPARE(w.model()->step(), Step::Encryption);
        typeInto(&w, "passphrase", kPassphrase);
        QVERIFY(textOf(&w, "problem").isEmpty());
        STEP(continueFollowsTheModel(w));
        click(&w, "continue");
        STEP(chooseFolderAndFinish(w, r));
        QCOMPARE(r.started.load(), 1);
        QVERIFY(r.settings->value("drive/encrypted").toBool());
    }
    void addingThisComputerWithTheRecoveryKey()
    {
        WinRig r;
        r.sharedBucket = r.dir.filePath("shared");
        QDir().mkpath(r.sharedBucket);
        const QString key = otherComputerMakesDrive(r.sharedBucket, "Other");
        QVERIFY(!key.isEmpty());
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(chooseIntent(w, false));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        QVERIFY(shown(&w, "useRecoveryKey"));
        QCOMPARE(w.findChild<QPushButton *>("useRecoveryKey")->text(), QString("I forgot it; use my recovery key"));
        click(&w, "useRecoveryKey");
        QVERIFY(shown(&w, "recoveryEntry"));
        QVERIFY(!shown(&w, "passphrase"));
        QVERIFY(!enabled(&w, "continue"));
        typeInto(&w, "recoveryEntry", "AAAA-BBBB");
        click(&w, "continue");
        QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QVERIFY(textOf(&w, "problem").contains("recovery key"));
        typeInto(&w, "recoveryEntry", key);
        STEP(continueFollowsTheModel(w));
        click(&w, "continue");
        STEP(chooseFolderAndFinish(w, r));
        QCOMPARE(r.started.load(), 1);
    }
    void passwordStoreStatesOnTheFirstScreen()
    {
        {   // none
            WinRig r;
            r.secrets->failWith(jd::SecretError::NoStoreAvailable);
            SetupWindow w(r.services());
            w.show();
            QTRY_VERIFY_WITH_TIMEOUT(!textOf(&w, "problem").isEmpty(), kWait);
            QCOMPARE(textOf(&w, "problem"), w.model()->problem());
            QVERIFY(textOf(&w, "problem").startsWith("This computer has no password store"));
            QVERIFY(shown(&w, "storeRetry"));
            click(&w, "intentNew");
            QVERIFY(!enabled(&w, "continue"));
            r.secrets->failWith(jd::SecretError::None);
            click(&w, "storeRetry");   // Try Again
            QTRY_VERIFY_WITH_TIMEOUT(textOf(&w, "problem").isEmpty(), kWait);
            QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
            QVERIFY(!shown(&w, "storeRetry"));
        }
        {   // refused
            WinRig r;
            r.secrets->failWith(jd::SecretError::Other);
            SetupWindow w(r.services());
            w.show();
            QTRY_VERIFY_WITH_TIMEOUT(!textOf(&w, "problem").isEmpty(), kWait);
            QCOMPARE(textOf(&w, "problem"), QString("JeffDrive could not use this computer's password store."));
            QVERIFY(shown(&w, "storeRetry"));
        }
        {   // a drive is here already: no Try Again, no way on
            WinRig r;
            r.settings->setValue("drive/folder", "/home/alex/JeffDrive");
            SetupWindow w(r.services());
            w.show();
            QTRY_VERIFY_WITH_TIMEOUT(!textOf(&w, "problem").isEmpty(), kWait);
            QCOMPARE(textOf(&w, "problem"), QString("This computer already has a drive, so JeffDrive cannot set up another one here."));
            QVERIFY(!shown(&w, "storeRetry"));
            click(&w, "intentNew");
            QVERIFY(!enabled(&w, "continue"));
        }
    }
    void storageProblemsShowTheirSentencesAndHoldContinue()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        click(&w, "service0");
        QVERIFY(!shown(&w, "field_Region"));
        QVERIFY(shown(&w, "field_AccountId"));
        click(&w, "service1");   // Amazon S3: a region, no account id
        QVERIFY(shown(&w, "field_Region"));
        QVERIFY(!shown(&w, "field_AccountId"));
        click(&w, "serviceOther");
        QVERIFY(shown(&w, "field_Address"));
        QCOMPARE(r.settings->allKeys().size(), 0);
        click(&w, "service0");
        typeInto(&w, "field_Bucket", "Not A Bucket");
        typeInto(&w, "field_AccessKey", kAccess32);
        typeInto(&w, "field_SecretKey", kSecret64);
        typeInto(&w, "field_AccountId", kId32);
        QVERIFY(!enabled(&w, "continue"));
        const auto problems = w.model()->storageCheck().problems;
        QVERIFY(!problems.isEmpty());
        for (const auto &p : problems) QVERIFY2(textOf(&w, "storageProblems").contains(p.message), qPrintable(p.message));
        // never a key in the sentence, and the keys are never a plain box
        QVERIFY(!textOf(&w, "storageProblems").contains(kSecret64));
        typeInto(&w, "field_Bucket", "jeff-drive");
        QVERIFY(enabled(&w, "continue"));
        QVERIFY(textOf(&w, "storageProblems").isEmpty());
    }
    void aBucketThatCannotBeUsedShowsItsHeadlineWhatToDoAndEachProblemRow()
    {
        WinRig r;
        r.check = [](const jd::BucketRequest &, const std::function<void(int, int)> &, const std::atomic<bool> &) {
            jd::BucketOutcome o;
            o.headline = "This bucket cannot be used yet";
            o.whatToDo = "Check the access key and the secret key.";
            jd::BucketRow bad;
            bad.kind = jd::BucketRow::Kind::Problem;
            bad.text = "The keys are not accepted";
            bad.whatToDo = "Make a new key pair in your storage account.";
            o.groups << bad;
            jd::BucketRow later;
            later.kind = jd::BucketRow::Kind::NotRun;
            later.text = "Files can be written, read back, and deleted";
            o.groups << later;
            o.all = o.groups;
            return o;
        };
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
        QCOMPARE(textOf(&w, "testTitle"), QString("This bucket cannot be used yet"));
        QVERIFY(!shown(&w, "testSummary"));
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QVERIFY(!shown(&w, "problem"));   // the failed row says it; the bottom line does not say it again
        QVERIFY(!enabled(&w, "continue"));
        QVERIFY(shown(&w, "testRetry"));
        QStringList todo;
        for (QLabel *l : w.findChildren<QLabel *>("rowWhatToDo")) todo << l->text();
        QVERIFY(todo.contains("Make a new key pair in your storage account."));
        QVERIFY(shown(&w, "showAll"));
        QCOMPARE(w.findChild<QPushButton *>("showAll")->text(), QString("Show all 2 checks"));
        click(&w, "back");
        QCOMPARE(w.model()->step(), Step::Storage);
    }
    void whileTheBucketIsCheckedTheWindowShowsProgressAndCancelAsksFirst()
    {
        WinRig r;
        std::atomic<bool> release{false}, inCheck{false};
        r.check = [&](const jd::BucketRequest &, const std::function<void(int, int)> &progress, const std::atomic<bool> &cancelled) {
            progress(1, 4);
            inCheck = true;
            while (!release.load() && !cancelled.load()) QThread::msleep(2);
            return WinRig::usable();
        };
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        QTRY_VERIFY_WITH_TIMEOUT(inCheck.load(), kWait);
        auto *bar = w.findChild<QProgressBar *>("testProgress");
        QVERIFY(bar && bar->isVisibleTo(&w));
        QTRY_COMPARE_WITH_TIMEOUT(bar->value(), 1, kWait);
        QCOMPARE(bar->maximum(), 4);
        QVERIFY(!enabled(&w, "continue"));
        STEP(continueFollowsTheModel(w));
        // Cancel after typing asks first
        QSignalSpy cancelled(&w, &SetupWindow::setupCancelled);
        click(&w, "cancel");
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(), kWait);
        QCOMPARE(cancelled.count(), 0);
        QVERIFY(!w.model()->cancelled());
        box->button(QMessageBox::Cancel)->click();   // Keep Going
        QTRY_VERIFY_WITH_TIMEOUT(!box->isVisible(), kWait);
        QVERIFY(!w.model()->cancelled());
        QVERIFY(w.isVisible());
        click(&w, "cancel");
        QTRY_VERIFY_WITH_TIMEOUT((box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(), kWait);
        box->button(QMessageBox::Yes)->click();   // Stop Setup
        QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
        QVERIFY(w.model()->cancelled());
        QVERIFY(!w.isVisible());
        release = true;
        r.expectNothingWritten();
    }
    void escapeCancelsAtOnceWhenNothingWasTypedAndAsksWhenSomethingWas()
    {
        {
            WinRig r;
            SetupWindow w(r.services());
            w.show();
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            QSignalSpy cancelled(&w, &SetupWindow::setupCancelled);
            QTest::keyClick(&w, Qt::Key_Escape);
            QCOMPARE(cancelled.count(), 1);
            QVERIFY(!w.isVisible());
        }
        {
            WinRig r;
            SetupWindow w(r.services());
            w.show();
            STEP(chooseIntent(w, true));
            click(&w, "service0");
            typeInto(&w, "field_Bucket", "my-drive-bucket");
            QVERIFY(w.typedAnything());
            QSignalSpy cancelled(&w, &SetupWindow::setupCancelled);
            QTest::keyClick(&w, Qt::Key_Escape);
            QMessageBox *box = nullptr;
            QTRY_VERIFY_WITH_TIMEOUT((box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(), kWait);
            QCOMPARE(cancelled.count(), 0);
            box->button(QMessageBox::Yes)->click();
            QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
        }
    }
    void enterPressesContinueOnlyWhenItIsEnabled()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        QTRY_VERIFY_WITH_TIMEOUT(shown(&w, "intentNew"), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(w.model()->passwordStore() == jd::PasswordStore::Ready, kWait);
        QTest::keyClick(&w, Qt::Key_Return);
        QCOMPARE(w.model()->step(), Step::Start);   // nothing chosen: Continue is off
        click(&w, "intentNew");
        QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
        QTest::keyClick(named(&w, "intentNew"), Qt::Key_Return);
        QCOMPARE(w.model()->step(), Step::Storage);
        click(&w, "service0");
        typeInto(&w, "field_AccountId", kId32);
        QTest::keyClick(lineOf(named(&w, "field_AccountId")), Qt::Key_Return);   // the form is not finished: no step
        QCOMPARE(w.model()->step(), Step::Storage);
        typeInto(&w, "field_Bucket", "jeff-drive");
        typeInto(&w, "field_AccessKey", kAccess32);
        typeInto(&w, "field_SecretKey", kSecret64);
        QTest::keyClick(lineOf(named(&w, "field_SecretKey")), Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Test, kWait);
    }
    void tabOrderRunsTopToBottomAndEveryFieldHasALabelAndAName()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        click(&w, "service0");
        QStringList order;
        QWidget *first = lineOf(named(&w, "field_AccountId"));
        QWidget *p = first;
        for (int i = 0; i < 400; ++i) {
            if (p->isVisibleTo(&w) && p->isEnabled() && p->focusPolicy() != Qt::NoFocus && !p->objectName().isEmpty()) order << p->objectName();
            p = p->nextInFocusChain();
            if (p == first) break;
        }
        const QString seen = order.join(",");
        QVERIFY2(order.value(0) == "field_AccountId" && order.value(1) == "field_Bucket" && order.value(2) == "line", qPrintable(seen));
        QVERIFY2(order.indexOf("back") > order.lastIndexOf("line"), qPrintable(seen));
        QVERIFY2(order.indexOf("cancel") == order.indexOf("back") + 1, qPrintable(seen));
        // every box has a label that points at it, and a name for a screen reader
        QSet<QWidget *> buddies;
        for (QLabel *l : w.findChildren<QLabel *>())
            if (l->buddy()) buddies.insert(l->buddy());
        const char *boxes[] = {"field_AccountId", "field_Region", "field_Address", "field_Bucket", "field_AccessKey", "field_SecretKey",
                               "passphrase", "passphraseAgain", "recoveryEntry", "folder", "computerName"};
        for (const char *b : boxes) {
            QWidget *box = named(&w, b);
            QVERIFY2(box, b);
            QVERIFY2(buddies.contains(box), b);
            QVERIFY2(!box->accessibleName().isEmpty(), b);
            if (auto *s = qobject_cast<jd::SecretEdit *>(box)) QVERIFY2(!s->lineEdit()->accessibleName().isEmpty(), b);
        }
        for (const char *b : {"intentNew", "intentExisting", "kept"}) QVERIFY2(named(&w, b) && !qobject_cast<QAbstractButton *>(named(&w, b))->text().isEmpty(), b);
    }
    void secretBoxesHideWhatIsTypedCanShowItAndAreNeverLogged()
    {
        static QStringList logged;
        static QtMessageHandler old;
        logged.clear();
        old = qInstallMessageHandler([](QtMsgType t, const QMessageLogContext &c, const QString &m) {
            logged << m;
            old(t, c, m);
        });
        {
            WinRig r;
            SetupWindow w(r.services());
            w.show();
            STEP(chooseIntent(w, true));
            click(&w, "service0");
            typeInto(&w, "field_SecretKey", kSecret64);
            typeInto(&w, "field_AccessKey", kAccess32);
            auto *secret = qobject_cast<jd::SecretEdit *>(named(&w, "field_SecretKey"));
            QVERIFY(secret);
            QCOMPARE(secret->lineEdit()->echoMode(), QLineEdit::Password);
            QVERIFY(qobject_cast<QAbstractButton *>(secret->findChild<QWidget *>("show")));
            QCOMPARE(qobject_cast<QAbstractButton *>(secret->findChild<QWidget *>("show"))->text(), QString("Show"));
            secret->findChild<QAbstractButton *>("show")->click();
            QCOMPARE(secret->lineEdit()->echoMode(), QLineEdit::Normal);
            QCOMPARE(secret->findChild<QAbstractButton *>("show")->text(), QString("Hide"));
            secret->findChild<QAbstractButton *>("show")->click();
            QCOMPARE(secret->lineEdit()->echoMode(), QLineEdit::Password);
            QCOMPARE(lineOf(named(&w, "field_AccountId"))->echoMode(), QLineEdit::Normal);   // the account id is not a secret
            QCOMPARE(lineOf(named(&w, "field_Bucket"))->echoMode(), QLineEdit::Normal);
            QCOMPARE(lineOf(named(&w, "field_AccessKey"))->echoMode(), QLineEdit::Password);
            w.model()->cancel();
        }
        qInstallMessageHandler(old);
        for (const QString &m : logged) {
            QVERIFY2(!m.contains(kSecret64) && !m.contains(kAccess32) && !m.contains(kPassphrase), qPrintable(m));
        }
    }
    void closingTheWindowClearsEverySecretBoxAndTheModelsCopies()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        click(&w, "service0");
        typeInto(&w, "field_SecretKey", kSecret64);
        typeInto(&w, "field_AccessKey", kAccess32);
        typeInto(&w, "passphrase", kPassphrase);
        typeInto(&w, "passphraseAgain", kPassphrase);
        typeInto(&w, "recoveryEntry", "AAAA-BBBB");
        QCOMPARE(w.model()->input().secretKey, kSecret64);
        QSignalSpy cancelled(&w, &SetupWindow::setupCancelled);
        w.close();   // the close box asks first
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(), kWait);
        box->button(QMessageBox::Yes)->click();
        QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
        for (const char *b : {"field_AccessKey", "field_SecretKey", "passphrase", "passphraseAgain", "recoveryEntry"}) {
            QVERIFY2(lineOf(named(&w, b))->text().isEmpty(), b);
            QCOMPARE(lineOf(named(&w, b))->echoMode(), QLineEdit::Password);
        }
        QVERIFY(w.model()->input().secretKey.isEmpty());
        QVERIFY(w.model()->passphrase().isEmpty());
        r.expectNothingWritten();
    }
    void passphraseStrengthMismatchAndNoEncryptionAreShown()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        QVERIFY(textOf(&w, "strength").isEmpty());
        typeInto(&w, "passphrase", "abc");
        QCOMPARE(textOf(&w, "strength"), w.model()->passphraseCheck().hint);
        QVERIFY(textOf(&w, "strength").startsWith("Too short"));
        typeInto(&w, "passphrase", kPassphrase);
        QCOMPARE(textOf(&w, "strength"), w.model()->passphraseCheck().hint);
        typeInto(&w, "passphraseAgain", "correct horse");
        QCOMPARE(textOf(&w, "mismatch"), QString("The two passphrases do not match."));
        QVERIFY(!enabled(&w, "continue"));
        QVERIFY(shown(&w, "encryptionWarning"));
        QCOMPARE(textOf(&w, "encryptionWarning"), QString("If you lose both this passphrase and the recovery key from the next step, no one can recover your files. Not you, not the storage company, and not us."));
        STEP(continueFollowsTheModel(w));
        // without encryption: the model's own warning, no boxes, and Continue
        QCOMPARE(w.findChild<QPushButton *>("encryptionToggle")->text(), QString("Set up without encryption"));
        click(&w, "encryptionToggle");
        QCOMPARE(textOf(&w, "encryptionWarning"), jd::SetupModel::noEncryptionWarning());
        QVERIFY(!shown(&w, "passphrase"));
        QVERIFY(enabled(&w, "continue"));
        QCOMPARE(w.findChild<QPushButton *>("encryptionToggle")->text(), QString("Use encryption"));
        click(&w, "continue");
        QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Folder, kWait);   // no recovery key page for a drive with no encryption
    }
    void theRecoveryKeyPageSavesPrintsCopiesAndSaysWhySavingFailed()
    {
        WinRig r;
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        typeInto(&w, "passphrase", kPassphrase);
        typeInto(&w, "passphraseAgain", kPassphrase);
        click(&w, "continue");
        goTo(w, Step::RecoveryKey);
        click(&w, "kept");
        // inside the drive folder: refused with the model's sentence
        d.savePath = r.homeDir() + "/JeffDrive/key.txt";
        QDir().mkpath(r.homeDir() + "/JeffDrive");
        click(&w, "save");
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QVERIFY(textOf(&w, "problem").startsWith("That folder is where your drive's files are kept"));
        QVERIFY(!QFile::exists(d.savePath));
        QVERIFY(!enabled(&w, "continue"));
        // a place that does not exist
        d.savePath = r.dir.filePath("no such folder/key.txt");
        click(&w, "save");
        QCOMPARE(textOf(&w, "problem"), QString("JeffDrive could not save the recovery key there. Choose another place."));
        // a file that is there: replace? no, and then yes
        d.savePath = r.dir.filePath("key.txt");
        QFile f(d.savePath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("mine");
        f.close();
        d.replace = false;
        click(&w, "save");
        QVERIFY(!enabled(&w, "continue"));
        QCOMPARE(QFile(d.savePath).size(), qint64(4));
        d.replace = true;
        click(&w, "save");
        QVERIFY(QFile(d.savePath).size() > 4);
        QVERIFY(textOf(&w, "problem").isEmpty());
        QVERIFY(enabled(&w, "continue"));
        // cancelling the file dialog changes nothing
        d.savePath.clear();
        click(&w, "save");
        QVERIFY(enabled(&w, "continue"));
        // print: a printer that does not print does not count
        WinRig r2;
        SetupWindow w2(r2.services());
        Dialogs d2;
        d2.install(w2);
        w2.show();
        STEP(chooseIntent(w2, true));
        STEP(fillStorage(w2));
        STEP(passTest(w2));
        goTo(w2, Step::Encryption);
        typeInto(&w2, "passphrase", kPassphrase);
        typeInto(&w2, "passphraseAgain", kPassphrase);
        click(&w2, "continue");
        goTo(w2, Step::RecoveryKey);
        click(&w2, "kept");
        d2.printed = false;
        click(&w2, "print");
        QCOMPARE(d2.printedDocs, QStringList{w2.model()->recoveryKeyDocument()});
        QVERIFY(!enabled(&w2, "continue"));
        d2.printed = true;
        click(&w2, "print");
        QVERIFY(enabled(&w2, "continue"));
    }
    void folderProblemsTheMergeNoteAndFinishingWithCancelTakenBack()
    {
        WinRig r;
        auto hold = std::make_shared<HoldingSecrets>(r.secrets);
        r.front = hold;
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        click(&w, "encryptionToggle");
        click(&w, "continue");
        goTo(w, Step::Folder);
        // the home folder is no place for a drive
        typeInto(&w, "folder", r.homeDir());
        QVERIFY(!enabled(&w, "continue"));
        QCOMPARE(textOf(&w, "folderProblem"), w.model()->folderCheck().problem);
        QCOMPARE(textOf(&w, "folderProblem"), QString("That is your home folder. Choose a folder inside it, or make a new one."));
        STEP(continueFollowsTheModel(w));
        // a folder that has files: the merge note
        QDir().mkpath(r.homeDir() + "/Old");
        QFile f(r.homeDir() + "/Old/a.txt");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        typeInto(&w, "folder", r.homeDir() + "/Old");
        QVERIFY(textOf(&w, "folderProblem").isEmpty());
        QCOMPARE(textOf(&w, "folderNote"), w.model()->folderCheck().note);
        QVERIFY(textOf(&w, "folderNote").startsWith("This folder already has files in it."));
        QVERIFY(enabled(&w, "continue"));
        // Choose... fills the box from the dialog
        d.chosenFolder = r.homeDir() + "/Chosen";
        click(&w, "chooseFolder");
        QCOMPARE(lineOf(named(&w, "folder"))->text(), r.homeDir() + "/Chosen");
        QCOMPARE(w.model()->folder(), r.homeDir() + "/Chosen");
        // finishing, held at the password store: busy, boxes off, Back off, Cancel on; Cancel takes everything back
        hold->hold = true;
        click(&w, "continue");
        QTRY_VERIFY_WITH_TIMEOUT(hold->held.load() > 0, kWait);
        QVERIFY(shown(&w, "folderBusy"));
        QVERIFY(!enabled(&w, "continue"));
        QVERIFY(!enabled(&w, "back"));
        QVERIFY(enabled(&w, "cancel"));
        QVERIFY(!lineOf(named(&w, "folder"))->isEnabled());
        QSignalSpy cancelled(&w, &SetupWindow::setupCancelled);
        click(&w, "cancel");
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(), kWait);
        box->button(QMessageBox::Yes)->click();
        hold->release = true;
        QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
        QVERIFY(w.model()->cancelled());
        r.expectNothingWritten();
        QVERIFY(!QFileInfo::exists(r.homeDir() + "/Chosen"));
        QCOMPARE(r.started.load(), 0);
    }
    void aStoreThatRefusesWhileFinishingSaysSoAndFinishCanBePressedAgain()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        click(&w, "encryptionToggle");
        click(&w, "continue");
        goTo(w, Step::Folder);
        r.secrets->failWith(jd::SecretError::Denied);
        click(&w, "continue");
        QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty() && !w.model()->busy(), kWait);
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QVERIFY(textOf(&w, "problem").contains("password store"));
        QVERIFY(enabled(&w, "continue"));
        QVERIFY(!shown(&w, "folderBusy"));
        r.secrets->failWith(jd::SecretError::None);
        click(&w, "continue");
        QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Done, kWait);
    }
    void anotherComputerMakingTheDriveFirstOffersToJoinIt()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        typeInto(&w, "passphrase", kPassphrase);
        typeInto(&w, "passphraseAgain", kPassphrase);
        click(&w, "continue");
        goTo(w, Step::RecoveryKey);
        click(&w, "kept");
        click(&w, "copy");
        click(&w, "continue");
        goTo(w, Step::Folder);
        QVERIFY(!shown(&w, "joinInstead"));
        r.rival->store(true);
        click(&w, "continue");
        QTRY_VERIFY_WITH_TIMEOUT(w.model()->canJoinInstead(), kWait);
        QVERIFY(shown(&w, "joinInstead"));
        QCOMPARE(w.findChild<QPushButton *>("joinInstead")->text(), QString("Join It Instead"));
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QVERIFY(textOf(&w, "problem").startsWith("Another computer was setting up this drive"));
        click(&w, "joinInstead");
        QCOMPARE(w.model()->step(), Step::Test);
        QVERIFY(!shown(&w, "joinInstead"));
    }
    void aTestThatFindsNoDriveForAnExistingOneSaysSoAndOffersTryAgain()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, false));
        STEP(fillStorage(w));
        QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
        QCOMPARE(textOf(&w, "problem"), w.model()->problem());
        QVERIFY(textOf(&w, "problem").startsWith("There is no JeffDrive drive in this bucket yet."));
        QVERIFY(!enabled(&w, "continue"));
        QVERIFY(shown(&w, "testRetry"));
    }
    void theWindowKeepsTheDesignsSizeWhateverIsShownInIt()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        QCOMPARE(w.size(), SetupWindow::designSize());
        QCOMPARE(SetupWindow::designSize().width(), 600);
        QVERIFY(w.layout()->minimumSize().height() <= SetupWindow::designSize().height());
        // the longest sentence the program says, on the last step where a sentence of that kind can show, still fits (the window never grows)
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        click(&w, "encryptionToggle");
        click(&w, "continue");
        goTo(w, Step::Folder);
        QLabel *problem = w.findChild<QLabel *>("problem");
        problem->setText("Setup did not finish, and JeffDrive could not take back everything it had started. Still in place: the folder you chose, the drive's key in your bucket, and keys in your password store.");
        problem->show();
        QVERIFY2(w.layout()->minimumSize().height() <= SetupWindow::designSize().height(), qPrintable(QString::number(w.layout()->minimumSize().height())));
        QCOMPARE(w.size(), SetupWindow::designSize());
    }
};

class SetupLaunchTests : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void aLaunchWithNoDriveShowsSetupInsteadOfTheMainWindow()
    {
        WinRig r;
        jd::AppShell shell(false);
        shell.setSetupServices([&r] {
            jd::SetupModel::Services s = r.services();
            s.startDrive = nullptr;   // (the shell starts the drive itself)
            return s;
        });
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        QVERIFY(shell.needsSetup());
        QVERIFY(shell.setupWindow());
        QVERIFY(shell.setupWindow()->isVisible());
        QVERIFY(!shell.window()->isVisible());
        QVERIFY(!shell.bridge());
    }
    void aLaunchWithADriveDoesNotShowSetup()
    {
        WinRig r;
        r.settings->setValue("drive/folder", r.dir.filePath("f"));
        r.settings->setValue("drive/endpoint", "file://" + r.bucketDir());
        r.settings->setValue("drive/bucket", "b");
        jd::AppShell shell(false);
        shell.setSetupServices([&r] {
            jd::SetupModel::Services s = r.services();
            s.startDrive = nullptr;   // (the shell starts the drive itself)
            return s;
        });
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        QVERIFY(!shell.needsSetup());
        QVERIFY(!shell.setupWindow());
    }
    void cancelLeavesTheProgramRunningWithNoDrive()
    {
        WinRig r;
        jd::AppShell shell(false);
        shell.setSetupServices([&r] {
            jd::SetupModel::Services s = r.services();
            s.startDrive = nullptr;   // (the shell starts the drive itself)
            return s;
        });
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        QPointer<SetupWindow> w = shell.setupWindow();
        QVERIFY(w);
        QTest::keyClick(w.data(), Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!shell.setupWindow(), kWait);
        QVERIFY(shell.needsSetup());
        QVERIFY(!shell.controller()->status().setUp);
        QVERIFY(shell.window()->isVisible());   // (no tray here: the main window is where the program is)
        // the tray menu offers setup again
        QAction *again = nullptr;
        for (QAction *a : shell.trayMenu()->menu()->actions())
            if (a->text() == "Set Up JeffDrive…") again = a;
        QVERIFY(again);
        again->trigger();
        QVERIFY(shell.setupWindow() && shell.setupWindow()->isVisible());
    }
    void aFinishedSetupStartsTheDriveAndTheMainWindowShowsStatus()
    {
        WinRig r;
        jd::AppShell shell(false);
        shell.setSetupServices([&r] {
            jd::SetupModel::Services s = r.services();
            s.startDrive = nullptr;   // (the shell starts the drive itself)
            return s;
        });
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        SetupWindow *w = shell.setupWindow();
        QVERIFY(w);
        Dialogs d;
        d.install(*w);
        STEP(chooseIntent(*w, true));
        click(w, "serviceOther");
        typeInto(w, "field_Address", "http://127.0.0.1:9");   // this computer's own address: nothing is contacted
        typeInto(w, "field_Bucket", "jeff-drive");
        typeInto(w, "field_AccessKey", "AKIAIOSFODNN7EXAMPLE");
        typeInto(w, "field_SecretKey", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY");
        click(w, "continue");
        STEP(passTest(*w));
        goTo(*w, Step::Encryption);
        click(w, "encryptionToggle");
        click(w, "continue");
        STEP(chooseFolderAndFinish(*w, r));
        QTRY_VERIFY_WITH_TIMEOUT(shell.controller()->status().setUp, kWait);
        click(w, "continue");   // Close
        QTRY_VERIFY_WITH_TIMEOUT(!shell.setupWindow(), kWait);
        QVERIFY(shell.window()->isVisible());
        QVERIFY(!shell.needsSetup());
        QCOMPARE(shell.controller()->folder(), r.homeDir() + "/JeffDrive");
        QTRY_VERIFY_WITH_TIMEOUT(shell.bridge(), kWait);
        shell.bridge()->quit();
    }
};

JD_TEST(SetupWindowTests);
JD_TEST(SetupLaunchTests);
#include "setupwindow_test.moc"
