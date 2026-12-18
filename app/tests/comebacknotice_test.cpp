#include "testmain.h"

#include "comebackmodel.h"
#include "comebacknotice.h"

#include <QKeyEvent>
#include <QLabel>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>

using jd::ComebackNotice;

namespace {
class Recorder : public jd::ComebackBackend {
public:
    jd::ChoiceAnswer deleteHere(const QStringList &p) override { calls << "delete:" + p.join("|"); return {p, {}, true}; }
    jd::ChoiceAnswer keepAsCopies(const QStringList &p) override { calls << "keep:" + p.join("|"); return {p, {}, true}; }
    QStringList calls;
};
const QLocale en(QLocale::English, QLocale::UnitedStates);

QStringList names(int n)
{
    QStringList out;
    for (int i = 1; i <= n; ++i) out << QStringLiteral("Letters/Letter %1.docx").arg(i);
    return out;
}
} // namespace

class ComebackNoticeTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theWordsAreTheSpecsAndTheButtonsAreNamedForWhatTheyDo()
    {
        ComebackNotice n;
        n.setPaths(names(3));
        QCOMPARE(n.findChild<QLabel *>("comebackText")->text(),
                 QString("Some files on this computer were deleted from the drive earlier. This computer had lost track of the folder, so it still has copies. Delete them here too, or keep them as copies in the drive?"));
        QCOMPARE(n.findChild<QPushButton *>("comebackDelete")->text(), QString("Delete Here"));
        QCOMPARE(n.findChild<QPushButton *>("comebackKeep")->text(), QString("Keep as Copies"));
        QVERIFY(!n.windowTitle().isEmpty());
        QCOMPARE(n.findChild<QLabel *>("comebackFiles")->textFormat(), Qt::PlainText);   // (names come from the drive: never markup)
        n.setPaths(names(1));
        QCOMPARE(n.findChild<QLabel *>("comebackText")->text(),
                 QString("A file on this computer was deleted from the drive earlier. This computer had lost track of the folder, so it still has a copy. Delete it here too, or keep it as a copy in the drive?"));
    }
    void everyFileIsListedUpToTheFirstFewThenAndNMore()
    {
        QCOMPARE(ComebackNotice::listText(names(2), en), QString("Letters/Letter 1.docx\nLetters/Letter 2.docx"));
        QCOMPARE(ComebackNotice::listText(names(5), en).count('\n'), 4);   // (exactly the shown number: no "and 0 more")
        QVERIFY(!ComebackNotice::listText(names(5), en).contains("more"));
        const QString six = ComebackNotice::listText(names(6), en);
        QCOMPARE(six, QString("Letters/Letter 1.docx\nLetters/Letter 2.docx\nLetters/Letter 3.docx\nLetters/Letter 4.docx\nLetters/Letter 5.docx\nand 1 more"));
        QVERIFY(ComebackNotice::listText(names(1200), en).endsWith("and 1,195 more"));
        ComebackNotice n;
        n.setPaths(names(12));
        QCOMPARE(n.findChild<QLabel *>("comebackFiles")->text().count('\n'), 5);
        QCOMPARE(n.paths().size(), 12);   // (the choice is for all of them, not for the ones shown)
    }
    void neitherButtonIsTheDefaultAndEnterDoesNothing()
    {
        ComebackNotice n;
        n.setPaths(names(2));
        n.show();
        QVERIFY(QTest::qWaitForWindowExposed(&n));
        for (QPushButton *b : n.findChildren<QPushButton *>()) {
            QVERIFY(!b->isDefault());
            QVERIFY(!b->autoDefault());
        }
        QSignalSpy del(&n, &ComebackNotice::deleteHereChosen), keep(&n, &ComebackNotice::keepChosen), later(&n, &ComebackNotice::decideLater);
        for (QPushButton *b : n.findChildren<QPushButton *>()) {   // (Enter with the focus on each button, and on none)
            b->setFocus();
            QTest::keyClick(&n, Qt::Key_Return);
            QTest::keyClick(&n, Qt::Key_Enter);
        }
        QVERIFY(n.isVisible());
        QCOMPARE(del.count() + keep.count() + later.count(), 0);
    }
    void escapeDecidesLaterAndTheNoticeCanComeBack()
    {
        ComebackNotice n;
        n.setPaths(names(2));
        n.show();
        QVERIFY(QTest::qWaitForWindowExposed(&n));
        QSignalSpy del(&n, &ComebackNotice::deleteHereChosen), keep(&n, &ComebackNotice::keepChosen), later(&n, &ComebackNotice::decideLater);
        QTest::keyClick(&n, Qt::Key_Escape);
        QCOMPARE(later.count(), 1);
        QVERIFY(!n.isVisible());
        QCOMPARE(del.count() + keep.count(), 0);
        n.show();   // (the same window again: the Status card's button)
        QVERIFY(n.isVisible());
        n.close();   // (the window's own close is the same answer)
        QCOMPARE(later.count(), 2);
    }
    void eachButtonIsOneAnswerAndClosesTheNotice()
    {
        ComebackNotice n;
        n.setPaths(names(2));
        n.show();
        QSignalSpy del(&n, &ComebackNotice::deleteHereChosen), keep(&n, &ComebackNotice::keepChosen), later(&n, &ComebackNotice::decideLater);
        QTest::mouseClick(n.findChild<QPushButton *>("comebackDelete"), Qt::LeftButton);
        QCOMPARE(del.count(), 1);
        QVERIFY(!n.isVisible());
        n.show();
        QTest::mouseClick(n.findChild<QPushButton *>("comebackKeep"), Qt::LeftButton);
        QCOMPARE(keep.count(), 1);
        QCOMPARE(del.count(), 1);
        QCOMPARE(later.count(), 0);   // (a choice is not "later")
    }
    void theNoticeComesWhenFilesWaitComesBackAfterEscapeAndGoesWhenNoneWait()
    {
        Recorder b;
        jd::ComebackModel m(&b);
        jd::ComebackNoticeHost host(&m);
        ComebackNotice *n = host.notice();
        m.setAwaiting(names(2));
        QVERIFY(n->isVisible());
        QCOMPARE(n->paths(), names(2));
        QTest::keyClick(n, Qt::Key_Escape);   // decide later: nothing is answered, the files stay
        QVERIFY(!n->isVisible());
        QVERIFY(b.calls.isEmpty());
        m.reopen();   // the Status card's button
        QVERIFY(n->isVisible());
        m.setAwaiting(names(3));   // (a new file while it is open: the list follows)
        QCOMPARE(n->paths(), names(3));
        m.setAwaiting({});
        QVERIFY(!n->isVisible());
    }
    void aChoiceInTheNoticeIsOneAnswerForEveryFileNotJustTheOnesShown()
    {
        Recorder b;
        jd::ComebackModel m(&b);
        jd::ComebackNoticeHost host(&m);
        m.setAwaiting(names(9));
        QTest::mouseClick(host.notice()->findChild<QPushButton *>("comebackDelete"), Qt::LeftButton);
        QTRY_COMPARE(b.calls.size(), 1);
        QCOMPARE(b.calls.first(), "delete:" + names(9).join("|"));
        QTRY_VERIFY(!m.busy());
        m.setAwaiting({});
        m.setAwaiting(names(2));
        QTest::mouseClick(host.notice()->findChild<QPushButton *>("comebackKeep"), Qt::LeftButton);
        QTRY_COMPARE(b.calls.size(), 2);
        QCOMPARE(b.calls.last(), "keep:" + names(2).join("|"));
    }
};

JD_TEST(ComebackNoticeTests);

#include "comebacknotice_test.moc"
