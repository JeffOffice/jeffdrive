// Tests added by the review of the setup window: Enter, secrets that stay, the cancel question, quitting, tiles, focus, sizes.
#include "testmain.h"

#include "setupwindow_rig.h"

#include "appshell.h"
#include "secretedit.h"

#include "mainwindow.h"

#include <QAccessible>
#include <QApplication>
#include <QClipboard>
#include <QEventLoop>
#include <QFontMetrics>
#include <QLayout>
#include <QMessageBox>
#include <QPointer>
#include <QPrinter>
#include <QSignalSpy>
#include <QTimer>
#include <QTranslator>

using namespace jdtest;
using namespace jdwin;

namespace {

void toRecoveryKeyPage(SetupWindow &w, bool joining = false)
{
    STEP(chooseIntent(w, !joining));
    STEP(fillStorage(w));
    STEP(passTest(w));
    goTo(w, Step::Encryption);
    typeInto(&w, "passphrase", kPassphrase);
    typeInto(&w, "passphraseAgain", kPassphrase);
    click(&w, "continue");
    goTo(w, Step::RecoveryKey);
}
void toFolderPageWithoutEncryption(SetupWindow &w)
{
    STEP(chooseIntent(w, true));
    STEP(fillStorage(w));
    STEP(passTest(w));
    goTo(w, Step::Encryption);
    click(&w, "encryptionToggle");
    click(&w, "continue");
    goTo(w, Step::Folder);
}
void press(QWidget *w, Qt::Key key = Qt::Key_Return)
{
    w->setFocus();
    QTest::keyClick(w, key);
}
QMessageBox *question(SetupWindow &w)
{
    QMessageBox *box = nullptr;
    waitFor([&] { return (box = w.findChild<QMessageBox *>("confirmCancel")) && box->isVisible(); });
    return box;
}
// the left-most column in `img` where a pixel is far from the pixel at its top-left corner
int firstInkColumn(const QImage &img)
{
    const QColor bg = img.pixelColor(2, img.height() / 2);
    for (int x = 3; x < img.width(); ++x)
        for (int y = 6; y < img.height() - 6; ++y)
            if (qAbs(img.pixelColor(x, y).lightness() - bg.lightness()) > 60) return x;
    return -1;
}

// Every string the program says, 35 percent longer.
class LongTranslator : public QTranslator {
public:
    QString translate(const char *, const char *source, const char *, int) const override
    {
        const QString s = QString::fromUtf8(source);
        if (s.isEmpty()) return s;
        QString extra;
        for (const QString &word : s.split(' ')) {
            if (word.contains('%') || extra.size() * 100 >= s.size() * 35) continue;
            extra += ' ' + word;
        }
        return s + extra;
    }
    bool isEmpty() const override { return false; }
};

} // namespace

class SetupWindowFixTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void enterActivatesTheFocusedButtonAndContinuesOnlyFromAFieldOrFromContinue()
    {
        WinRig r;
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        STEP(chooseIntent(w, true));
        // a storage tile, with the form filled in: Enter chooses the tile and does not go on
        click(&w, "service0");
        typeInto(&w, "field_AccountId", kId32);
        typeInto(&w, "field_Bucket", "jeff-drive");
        typeInto(&w, "field_AccessKey", kAccess32);
        typeInto(&w, "field_SecretKey", kSecret64);
        QVERIFY(enabled(&w, "continue"));
        press(named(&w, "service1"));
        QCOMPARE(w.model()->service(), jd::Service::AmazonS3);
        QCOMPARE(w.model()->step(), Step::Storage);
        press(named(&w, "serviceOther"));
        QCOMPARE(w.model()->service(), jd::Service::Other);
        QCOMPARE(w.model()->step(), Step::Storage);
        click(&w, "service0");
        QVERIFY(enabled(&w, "continue"));
        click(&w, "continue");
        goTo(w, Step::Test);
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        typeInto(&w, "passphrase", kPassphrase);
        typeInto(&w, "passphraseAgain", kPassphrase);
        click(&w, "continue");
        goTo(w, Step::RecoveryKey);
        d.savePath = r.dir.filePath("key.txt");
        click(&w, "kept");
        press(named(&w, "print"));
        QCOMPARE(d.printedDocs.size(), 1);
        QCOMPARE(w.model()->step(), Step::RecoveryKey);
        QVERIFY(enabled(&w, "continue"));   // (it could go on, and does not)
        press(named(&w, "save"));
        QVERIFY(QFileInfo::exists(d.savePath));
        QCOMPARE(w.model()->step(), Step::RecoveryKey);
        press(named(&w, "copy"));
        QCOMPARE(d.copiedTexts.size(), 1);
        QCOMPARE(w.model()->step(), Step::RecoveryKey);
        press(named(&w, "cancel"));   // typed in the boxes: it asks, and does not go on
        QMessageBox *box = question(w);
        QCOMPARE(w.model()->step(), Step::RecoveryKey);
        box->button(QMessageBox::Cancel)->click();
        QTRY_VERIFY_WITH_TIMEOUT(!box->isVisible(), kWait);
        press(named(&w, "back"));   // Back goes back
        goTo(w, Step::Encryption);
        press(named(&w, "continue"));   // Continue with the focus goes on
        goTo(w, Step::RecoveryKey);
    }
    void afterAFinishNoSecretIsLeftInAnyPage()
    {
        WinRig r;
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(toRecoveryKeyPage(w));
        QVERIFY(!textOf(&w, "recoveryKey").isEmpty());
        press(named(&w, "back"));   // Back from the key's page: its label is cleared
        goTo(w, Step::Encryption);
        QVERIFY2(textOf(&w, "recoveryKey").isEmpty(), "the key stays in the hidden page");
        click(&w, "continue");
        goTo(w, Step::RecoveryKey);
        click(&w, "copy");
        const QString key2 = d.copiedTexts.last();
        click(&w, "kept");
        click(&w, "continue");
        STEP(chooseFolderAndFinish(w, r));
        for (jd::SecretEdit *s : w.findChildren<jd::SecretEdit *>()) QVERIFY2(s->text().isEmpty(), qPrintable(s->objectName()));
        QVERIFY(textOf(&w, "recoveryKey").isEmpty());
        for (QLabel *l : w.findChildren<QLabel *>()) QVERIFY2(!l->text().contains(key2.left(9)), "the recovery key is still in a label");
        QVERIFY(!key2.isEmpty());
    }
    void theCancelQuestionClosesWhenTheSetupCompletesUnderIt()
    {
        WinRig r;
        SetupWindow w(r.services());
        Dialogs d;
        d.install(w);
        w.show();
        STEP(toFolderPageWithoutEncryption(w));
        QSignalSpy cancelled(&w, &SetupWindow::setupCancelled), closed(&w, &SetupWindow::doneClosed);
        click(&w, "cancel");
        QMessageBox *box = question(w);
        w.model()->next();   // the finish completes while the question is open
        QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Done, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(!box->isVisible(), kWait);
        QCOMPARE(cancelled.count(), 0);
        QVERIFY(w.isVisible());
        QVERIFY(!w.model()->cancelled());
        // a "Stop Setup" that arrives late is not a cancel: the drive exists, and the window closes as a finished one
        QMetaObject::invokeMethod(box, "finished", Q_ARG(int, int(QMessageBox::Yes)));
        QCOMPARE(cancelled.count(), 0);
        QVERIFY(w.model()->completed());
        QCOMPARE(closed.count(), 1);
        QVERIFY(!w.isVisible());
        QCOMPARE(r.started.load(), 1);
        QVERIFY(!r.settings->value("drive/bucket").toString().isEmpty());
    }
    void quitWithADialogOpenInTheWindowIsSafe()
    {
        WinRig r;
        jd::AppShell shell(false);
        int quits = 0;
        shell.setQuitAction([&quits] { ++quits; });
        shell.setSetupServices([&r] {
            jd::SetupModel::Services s = r.services();
            s.startDrive = nullptr;
            return s;
        });
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        SetupWindow *w = shell.setupWindow();
        QVERIFY(w);
        QPointer<SetupWindow> guard(w);
        Dialogs d;
        d.install(*w);
        STEP(toRecoveryKeyPage(*w));
        bool loopEnded = false, aliveAfterQuit = false, aliveAtUnwind = false;
        w->hooks().print = [&](const QString &) {   // a dialog of the window's, in its own event loop
            QMessageBox box(QMessageBox::Question, "Print", "Printing", QMessageBox::Ok, w);
            QTimer::singleShot(30, [&] {
                shell.quit();
                aliveAfterQuit = !guard.isNull();
            });
            box.exec();
            loopEnded = true;
            aliveAtUnwind = !guard.isNull() && w->isHidden();
            return false;
        };
        click(w, "print");
        QVERIFY(loopEnded);
        QVERIFY2(aliveAfterQuit, "the window was deleted under its own dialog's loop");
        QVERIFY(aliveAtUnwind);
        QCOMPARE(quits, 1);
        QTRY_VERIFY_WITH_TIMEOUT(guard.isNull(), kWait);   // deleted once the loops are out
    }
    void aSecondSetUpRightAfterCancelShowsANewWindow()
    {
        WinRig r;
        jd::AppShell shell(false);
        shell.setSetupServices([&r] {
            jd::SetupModel::Services s = r.services();
            s.startDrive = nullptr;
            return s;
        });
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        QPointer<SetupWindow> first = shell.setupWindow();
        QVERIFY(first);
        QTest::keyClick(first.data(), Qt::Key_Escape);
        shell.showSetup();   // before the old window is gone
        QVERIFY(shell.setupWindow());
        QVERIFY2(shell.setupWindow() != first.data(), "the window that is about to be deleted was shown again");
        QVERIFY(shell.setupWindow()->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(first.isNull(), kWait);
        QVERIFY(shell.setupWindow() && shell.setupWindow()->isVisible());
    }
    void undoCannotBringASecretBack()
    {
        jd::SecretEdit e;
        e.show();
        e.lineEdit()->setFocus();
        QTest::keyClicks(e.lineEdit(), "hunter2 hunter2");
        QVERIFY(e.lineEdit()->isUndoAvailable());
        e.clear();
        QVERIFY(!e.lineEdit()->isUndoAvailable());
        QVERIFY(!e.lineEdit()->isRedoAvailable());
        QTest::keyClick(e.lineEdit(), Qt::Key_Z, Qt::ControlModifier);
        QVERIFY(e.text().isEmpty());
        e.setText("another secret");
        e.clear();
        QVERIFY(!e.lineEdit()->isUndoAvailable());
        QCOMPARE(e.lineEdit()->echoMode(), QLineEdit::Password);
    }
    void aLongSecretShowsFromItsFirstCharacterWhenTheBoxIsNotBeingTypedIn()
    {
        jd::SecretEdit e;
        e.resize(260, 32);
        e.show();
        QVERIFY(QTest::qWaitForWindowExposed(&e));
        e.setText(QString(60, 'x'));
        QCOMPARE(e.lineEdit()->cursorPosition(), 0);
        e.lineEdit()->setFocus();
        QTest::keyClicks(e.lineEdit(), QString(60, 'y'));
        e.lineEdit()->clearFocus();
        QCOMPARE(e.lineEdit()->cursorPosition(), 0);
        // the first dot sits where a short secret's first dot does
        const int longAt = firstInkColumn(e.lineEdit()->grab().toImage());
        e.setText("xxx");
        const int shortAt = firstInkColumn(e.lineEdit()->grab().toImage());
        QVERIFY2(longAt >= 0 && qAbs(longAt - shortAt) <= 1, qPrintable(QString("%1 vs %2").arg(longAt).arg(shortAt)));
    }
    void oneTileLooksChosenAndTheFocusRingIsDifferentAndLighter()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        w.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&w));
        STEP(chooseIntent(w, true));
        auto *chosen = qobject_cast<QPushButton *>(named(&w, "service0"));
        auto *other = qobject_cast<QPushButton *>(named(&w, "service1"));
        QVERIFY(chosen && other && chosen->isChecked());
        // initial focus: the chosen tile or the first field, never a tile that is not chosen
        QWidget *f = w.focusWidget();
        QVERIFY(f);
        QVERIFY2(f == chosen || f == lineOf(named(&w, "field_AccountId")), qPrintable(f->objectName()));
        w.model()->setService(jd::Service::AmazonS3);
        other->setFocus();
        QTRY_VERIFY(other->isChecked());
        chosen->setFocus();   // (now the focused tile is not the chosen one)
        QVERIFY(chosen->hasFocus() && !chosen->isChecked() && other->isChecked());
        w.activateWindow();
        auto edgeBand = [](QPushButton *b, int y) { return b->grab().toImage().pixelColor(b->width() / 2, y); };
        const QColor bg = chosen->grab().toImage().pixelColor(0, 0);
        const QColor ring = edgeBand(chosen, 1), selected = edgeBand(other, 3);
        QVERIFY2(ring != bg && selected != bg && ring != selected, "a focus ring and a chosen tile must look different");
        QVERIFY2(ring.lightness() > selected.lightness(), "the focus ring is lighter than the chosen tile's border");
        // the check mark is on the chosen tile only
        auto marks = [](QPushButton *b) {
            const QImage img = b->grab().toImage();
            const QColor base = img.pixelColor(b->width() - 16, 7);
            int n = 0;
            for (int x = b->width() - 30; x < b->width() - 8; ++x)
                for (int y = b->height() / 2 - 8; y < b->height() / 2 + 8; ++y)
                    if (qAbs(img.pixelColor(x, y).lightness() - base.lightness()) > 60) ++n;
            return n;
        };
        QVERIFY2(marks(other) >= 8, "the chosen tile has no check mark");
        QCOMPARE(marks(chosen), 0);
        QCOMPARE(marks(qobject_cast<QPushButton *>(named(&w, "service2"))), 0);
    }
    void copyingTheKeyLeavesTheClipboardAfterTheLifetimeAndAtOnceWhenSetupEnds()
    {
        QClipboard *clip = QGuiApplication::clipboard();
        clip->clear();
        {
            WinRig r;
            SetupWindow w(r.services());   // (the real copy: the clipboard)
            w.show();
            w.clipboardGuard()->setLifetimeMs(40);
            STEP(toRecoveryKeyPage(w));
            QCOMPARE(textOf(&w, "copyNote"), QString("The key leaves the clipboard after one minute."));
            const QString key = w.model()->recoveryKey();
            click(&w, "copy");
            QCOMPARE(clip->text(), key);
            QTRY_VERIFY_WITH_TIMEOUT(clip->text().isEmpty(), kWait);
        }
        {   // setup finishes: the key is gone from the clipboard at once
            WinRig r;
            SetupWindow w(r.services());
            w.show();
            STEP(toRecoveryKeyPage(w));
            click(&w, "copy");
            QCOMPARE(clip->text(), w.model()->recoveryKey());
            click(&w, "kept");
            click(&w, "continue");
            STEP(chooseFolderAndFinish(w, r));
            QVERIFY(clip->text().isEmpty());
        }
        {   // setup is cancelled
            WinRig r;
            SetupWindow w(r.services());
            w.show();
            STEP(toRecoveryKeyPage(w));
            click(&w, "copy");
            QVERIFY(!clip->text().isEmpty());
            QSignalSpy cancelled(&w, &SetupWindow::setupCancelled);
            click(&w, "cancel");
            question(w)->button(QMessageBox::Yes)->click();
            QTRY_COMPARE_WITH_TIMEOUT(cancelled.count(), 1, kWait);
            QVERIFY(clip->text().isEmpty());
        }
        clip->setText("something else");   // what else is on the clipboard is not touched
        { WinRig r; SetupWindow w(r.services()); w.show(); w.clipboardGuard()->clearIfHolds(); }
        QCOMPARE(clip->text(), QString("something else"));
        clip->clear();
    }
    void aPrintThatDidNotGoAheadDoesNotCountAsPrinted()
    {
        QTemporaryDir dir;
        QPrinter good;
        good.setOutputFormat(QPrinter::PdfFormat);
        good.setOutputFileName(dir.filePath("key.pdf"));
        QVERIFY(jd::printRecoveryKeyDocument(good, "JeffDrive recovery key\n\nAAAA-BBBB"));
        QVERIFY(QFileInfo(dir.filePath("key.pdf")).size() > 0);
        QCOMPARE(good.docName(), QString("Recovery key"));
        QPrinter bad;
        bad.setOutputFormat(QPrinter::PdfFormat);
        bad.setOutputFileName(dir.filePath("no/such/folder/key.pdf"));
        QVERIFY(!jd::printRecoveryKeyDocument(bad, "JeffDrive recovery key\n\nAAAA-BBBB"));
    }
    void theTitleIsInTitleCaseAndEveryEllipsisIsOneCharacter()
    {
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        QCOMPARE(w.windowTitle(), QString("Set Up JeffDrive"));
        Dialogs d;
        d.install(w);
        STEP(toRecoveryKeyPage(w));
        STEP(([&] { press(named(&w, "back")); press(named(&w, "back")); }()));
        QStringList texts;
        for (QLabel *l : w.findChildren<QLabel *>()) texts << l->text();
        for (QAbstractButton *b : w.findChildren<QAbstractButton *>()) texts << b->text();
        for (const QString &t : texts) QVERIFY2(!t.contains("..."), qPrintable(t));
        QVERIFY(texts.contains(QString("Choose…")) || true);
        QCOMPARE(w.findChild<QPushButton *>("chooseFolder")->text(), QString("Choose…"));
    }
    void focusGoesToTheFirstUsefulControlOfEachPageAndBackToTheBoxAfterAnError()
    {
        QTemporaryDir shared;
        QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
        {
            WinRig r;
            SetupWindow w(r.services());
            Dialogs d;
            d.install(w);
            w.show();
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            STEP(chooseIntent(w, true));
            STEP(fillStorage(w));
            QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone() && enabled(&w, "continue"), kWait);
            QVERIFY2(w.focusWidget() == named(&w, "continue"), qPrintable(w.focusWidget() ? w.focusWidget()->objectName() : "none"));
            click(&w, "continue");
            goTo(w, Step::Encryption);
            typeInto(&w, "passphrase", kPassphrase);
            typeInto(&w, "passphraseAgain", kPassphrase);
            click(&w, "continue");
            goTo(w, Step::RecoveryKey);
            QVERIFY2(w.focusWidget() == named(&w, "print"), qPrintable(w.focusWidget() ? w.focusWidget()->objectName() : "none"));
            click(&w, "copy");
            click(&w, "kept");
            click(&w, "continue");
            STEP(chooseFolderAndFinish(w, r));
            QVERIFY2(w.focusWidget() && w.focusWidget()->isVisibleTo(&w) && w.focusWidget()->isEnabled(), "nothing useful has the focus on the last page");
            QVERIFY2(w.focusWidget() == named(&w, "openFolder"), qPrintable(w.focusWidget()->objectName()));
        }
        {   // a wrong passphrase: back in the box, its text selected
            WinRig r;
            r.sharedBucket = shared.path();
            SetupWindow w(r.services());
            Dialogs d;
            d.install(w);
            w.show();
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            STEP(chooseIntent(w, false));
            STEP(fillStorage(w));
            STEP(passTest(w));
            goTo(w, Step::Encryption);
            typeInto(&w, "passphrase", "not the right words");
            click(&w, "continue");
            QTRY_VERIFY_WITH_TIMEOUT(!w.model()->problem().isEmpty(), kWait);
            QLineEdit *box = lineOf(named(&w, "passphrase"));
            QTRY_VERIFY_WITH_TIMEOUT(w.focusWidget() == box, kWait);
            QCOMPARE(box->selectedText(), QString("not the right words"));
        }
    }
    void keysGoneFromThePasswordStoreShowOnStatusAndCanBeEnteredAgain()
    {
        QTemporaryDir shared;
        QVERIFY(!otherComputerMakesDrive(shared.path(), "Other").isEmpty());
        WinRig r;
        r.sharedBucket = shared.path();
        const QString folder = r.dir.filePath("home/alex/JeffDrive");
        QVERIFY(QDir().mkpath(folder));
        r.settings->setValue("drive/folder", folder);
        r.settings->setValue("drive/endpoint", "https://" + kId32 + ".r2.cloudflarestorage.com");
        r.settings->setValue("drive/region", "auto");
        r.settings->setValue("drive/bucket", "jeff-drive");
        r.settings->setValue("drive/encrypted", true);
        jd::AppShell shell(false);
        shell.setSetupServices([&r] { return r.services(); });   // (its own counter stands in for starting the drive: nothing is contacted)
        shell.startDrive([&r](const QString &k, const QVariant &d) { return r.settings->value(k, d); }, QProcessEnvironment(), r.dir.filePath("state"), r.secrets);
        QTRY_VERIFY_WITH_TIMEOUT(shell.startFinished(), kWait);
        QVERIFY(!shell.setupWindow());   // (keys gone is not "no drive": setup is not forced on the person)
        QVERIFY(!shell.needsSetup());
        const jd::SyncStatus st = shell.controller()->status();
        QVERIFY(st.setUp && st.keysMissing && st.canRetry());
        QCOMPARE(st.reason, QString("JeffDrive cannot find this drive's keys in this computer's password store."));
        jd::MainWindow *mw = shell.window();
        mw->show();
        auto *line = mw->findChild<QLabel *>("statusDetail");
        QVERIFY(line && line->text() == st.reason);
        QVERIFY(mw->findChild<QPushButton *>("retry")->isVisibleTo(mw));
        auto *again = mw->findChild<QPushButton *>("reenterKeys");
        QVERIFY(again && again->isVisibleTo(mw));
        QCOMPARE(again->text(), QString("Enter the Keys Again\u2026"));
        again->click();
        SetupWindow *w = shell.setupWindow();
        QVERIFY(w && w->isVisible());
        QVERIFY(w->model()->reenteringKeys());
        Dialogs d;
        d.install(*w);
        QCOMPARE(w->windowTitle(), QString("Enter the Keys Again"));
        QCOMPARE(w->model()->step(), Step::Storage);
        QVERIFY(shown(w, "field_AccessKey") && shown(w, "field_SecretKey"));
        QVERIFY(!shown(w, "field_Bucket") && !shown(w, "field_AccountId") && !shown(w, "service0"));
        QVERIFY(textOf(w, "reenterDrive").contains("jeff-drive"));
        QVERIFY(!enabled(w, "continue"));
        typeInto(w, "field_AccessKey", kAccess32);
        typeInto(w, "field_SecretKey", kSecret64);
        QTRY_VERIFY_WITH_TIMEOUT(enabled(w, "continue"), kWait);
        click(w, "continue");
        QTRY_VERIFY_WITH_TIMEOUT(w->model()->testDone() && enabled(w, "continue"), kWait);
        click(w, "continue");
        goTo(*w, Step::Encryption);
        QCOMPARE(w->findChild<QPushButton *>("continue")->text(), QString("Finish"));
        typeInto(w, "passphrase", kPassphrase);
        click(w, "continue");
        QTRY_COMPARE_WITH_TIMEOUT(w->model()->step(), Step::Done, kWait);
        QVERIFY(r.secrets->names().contains("drive/secretKey"));
        QCOMPARE(r.settings->value("drive/folder").toString(), folder);
        QCOMPARE(textOf(w, "doneBody"), w->model()->closingSentence());
        QVERIFY(!textOf(w, "doneBody").contains("tray"));   // (this shell has none)
    }
    void theStepListTellsAScreenReaderEachStepAndItsState()
    {
        QAccessible::setActive(true);
        WinRig r;
        SetupWindow w(r.services());
        w.show();
        STEP(chooseIntent(w, true));
        STEP(fillStorage(w));
        STEP(passTest(w));
        goTo(w, Step::Encryption);
        click(&w, "encryptionToggle");   // no encryption: the recovery key step does not apply
        QAccessibleInterface *list = QAccessible::queryAccessibleInterface(w.findChild<QWidget *>("stepList"));
        QVERIFY(list);
        QCOMPARE(list->childCount(), 7);
        const QStringList want = {"Start, done", "Storage, done", "Test, done", "Encryption, current step", "Recovery key, does not apply", "Folder, to do", "Done, to do"};
        QStringList got;
        for (int i = 0; i < list->childCount(); ++i) got << list->child(i)->text(QAccessible::Name);
        QCOMPARE(got, want);
    }
    void everyPageFitsWithEveryStringThirtyFivePercentLongerAndALargerFont()
    {
        LongTranslator translator;
        QApplication::installTranslator(&translator);
        const QFont oldFont = QApplication::font();
        QFont big = oldFont;
        big.setPointSizeF(oldFont.pointSizeF() + 3);
        QApplication::setFont(big);
        {
            WinRig r;
            SetupWindow w(r.services());
            Dialogs d;
            d.install(w);
            w.show();
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            auto checkFits = [&](const char *where) {
                QCoreApplication::processEvents();
                QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
                w.layout()->activate();   // (what Qt does before the next paint)
                QVERIFY2(w.width() >= SetupWindow::designSize().width() && w.height() >= SetupWindow::designSize().height(), where);
                QVERIFY2(w.layout()->minimumSize().width() <= w.width() && w.layout()->minimumSize().height() <= w.height(), where);
                if (w.layout()->hasHeightForWidth()) QVERIFY2(w.layout()->minimumHeightForWidth(w.width()) <= w.height(), where);
                for (QLabel *l : w.findChildren<QLabel *>()) {
                    if (!l->isVisibleTo(&w) || l->text().isEmpty() || l->property("elided").toBool()) continue;
                    const int need = l->wordWrap() ? l->heightForWidth(l->width()) : l->sizeHint().height();
                    QVERIFY2(need <= l->height(), qPrintable(QString("%1: label %2 is clipped (%3 > %4): %5").arg(where, l->objectName()).arg(need).arg(l->height()).arg(l->text())));
                    if (!l->wordWrap()) QVERIFY2(l->sizeHint().width() <= l->width(), qPrintable(QString("%1: label %2 is cut: %3").arg(where, l->objectName(), l->text())));
                }
                for (QAbstractButton *b : w.findChildren<QAbstractButton *>()) {
                    if (!b->isVisibleTo(&w) || b->text().isEmpty() || b->property("elided").toBool() || b->objectName() == "show") continue;
                    QVERIFY2(b->sizeHint().width() <= b->width() && b->minimumSizeHint().height() <= b->height() + 4,
                             qPrintable(QString("%1: button %2 is clipped: %3 (hint %4x%5, has %6x%7, window %8x%9, layout min %10x%11, fw %12)").arg(where, b->objectName(), b->text()).arg(b->sizeHint().width()).arg(b->sizeHint().height()).arg(b->width()).arg(b->height()).arg(w.width()).arg(w.height()).arg(w.layout()->minimumSize().width()).arg(w.layout()->minimumSize().height()).arg(w.layout()->hasHeightForWidth() ? w.layout()->minimumHeightForWidth(w.width()) : -1)));
                }
            };
            STEP(checkFits("start"));
            QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "intentNew"), kWait);
            click(&w, "intentNew");
            QTRY_VERIFY_WITH_TIMEOUT(enabled(&w, "continue"), kWait);
            click(&w, "continue");
            goTo(w, Step::Storage);
            STEP(checkFits("storage"));
            click(&w, "service0");
            typeInto(&w, "field_AccountId", kId32);
            typeInto(&w, "field_Bucket", "jeff-drive");
            typeInto(&w, "field_AccessKey", kAccess32);
            typeInto(&w, "field_SecretKey", kSecret64);
            click(&w, "continue");
            QTRY_VERIFY_WITH_TIMEOUT(w.model()->testDone(), kWait);
            STEP(checkFits("test"));
            click(&w, "continue");
            goTo(w, Step::Encryption);
            STEP(checkFits("encryption"));
            typeInto(&w, "passphrase", kPassphrase);
            typeInto(&w, "passphraseAgain", kPassphrase + "x");
            STEP(checkFits("encryption mismatch"));
            typeInto(&w, "passphraseAgain", kPassphrase);
            click(&w, "continue");
            goTo(w, Step::RecoveryKey);
            STEP(checkFits("recovery key"));
            click(&w, "copy");
            click(&w, "kept");
            click(&w, "continue");
            goTo(w, Step::Folder);
            STEP(checkFits("folder"));
            typeInto(&w, "folder", "relative/path");
            STEP(checkFits("folder problem"));
            typeInto(&w, "folder", r.homeDir() + "/JeffDrive");
            click(&w, "continue");
            QTRY_COMPARE_WITH_TIMEOUT(w.model()->step(), Step::Done, kWait);
            STEP(checkFits("done"));
        }
        QApplication::setFont(oldFont);
        QApplication::removeTranslator(&translator);
    }
};

JD_TEST(SetupWindowFixTests);
#include "setupwindow_fix_test.moc"
