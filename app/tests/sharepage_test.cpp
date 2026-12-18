// The Share Links page over the Share Link model over a pretend S3 service (no network, no keyring, no desktop windows, no file dialog).
#include "testmain.h"

#include "fakehttp.h"
#include "mainwindow.h"
#include "pagekit.h"
#include "s3store.h"
#include "sharemodel.h"
#include "sharepage.h"
#include "synccontroller.h"
#include "traymenu.h"

#include "app/filescreen.h"

#include <QClipboard>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <thread>

using jdtest::FakeS3;
using jd::ShareModel;
using jd::SharePage;
using Kind = jd::ShareProblemKind;
using Step = jd::SharePage::Step;

namespace {

constexpr int kWait = 30000;
constexpr int64_t kNow = 1369353600;
const char kId[] = "0123456789abcdef0123456789abcdef";

QString keyAt(int64_t expiry, const QString &name, const QString &id)
{
    return QString("shared/%1-%2/%3").arg(expiry, 10, 10, QLatin1Char('0')).arg(id, name);
}

struct Rig {
    QTemporaryDir dir;
    QString folder, outside;
    FakeS3 fake;
    std::atomic<int64_t> t{kNow};

    Rig()
    {
        folder = dir.filePath("JeffDrive");
        outside = dir.filePath("elsewhere");
        QDir().mkpath(folder);
        QDir().mkpath(outside);
    }
    QString put(const QString &rel, const QByteArray &bytes)
    {
        const QString p = QFileInfo(rel).isAbsolute() ? rel : folder + "/" + rel;
        QDir().mkpath(QFileInfo(p).absolutePath());
        QFile f(p);
        if (!f.open(QIODevice::WriteOnly)) return QString();
        f.write(bytes);
        return p;
    }
    ShareModel::Options opts()
    {
        ShareModel::Options o;
        o.config.folder = folder;
        o.openStore = [this](QString *) -> std::unique_ptr<jd::S3Store> {
            jd::S3Settings s;
            s.endpoint = "https://s3.example.com";
            s.region = "us-east-1";
            s.bucket = "bkt";
            s.accessKeyId = jd::SecretText("AKIAIOSFODNN7EXAMPLE");
            s.secretKey = jd::SecretText("wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY");
            jd::S3Options so;
            so.sleep = [](int) {};
            so.now = [] { return kNow; };
            auto opened = jd::S3Store::open(std::move(s), fake.ref(), so);
            return opened.ok() ? std::move(opened.value) : nullptr;
        };
        o.now = [this] { return t.load(); };
        o.progressGapMs = 0;
        o.firstSweepMs = 10;
        o.tickMs = 3600 * 1000;
        o.locale = QLocale::c();
        return o;
    }
    void putShare(int64_t expiry, const QString &name, const QString &id = QString::fromLatin1(kId))
    {
        fake.putObject(keyAt(expiry, name, id).toStdString(), jd::Bytes{'x'});
    }
    QStringList sharedNames()
    {
        QStringList out;
        for (const auto &key : fake.objectKeys())
            if (key.compare(0, 7, "shared/") == 0) out << QString::fromStdString(key).section('/', -1);
        out.sort();
        return out;
    }
};

QPushButton *button(QWidget &w, const char *name) { return w.findChild<QPushButton *>(QLatin1String(name)); }
QLabel *label(QWidget &w, const char *name) { return w.findChild<QLabel *>(QLatin1String(name)); }
void click(QWidget &w, const char *name)
{
    QPushButton *b = button(w, name);
    QVERIFY2(b, name);
    QVERIFY2(b->isEnabled(), name);
    QTest::mouseClick(b, Qt::LeftButton);
}
QList<QWidget *> rowsOf(QWidget &w)
{
    QList<QWidget *> out;
    for (QWidget *r : w.findChildren<QWidget *>("shareRow"))
        if (r->isVisibleTo(&w)) out << r;
    return out;
}
// The page that is showing (a page that was left is deleted later, so it can still be found for a moment).
SharePage *pageOf(QWidget &w)
{
    for (SharePage *p : w.findChildren<SharePage *>())
        if (p->isVisibleTo(&w)) return p;
    return nullptr;
}
QString nameOfRow(QWidget *row) { return row->findChild<QLabel *>("rowName")->text(); }
// For a wait: a rebuilt list shows its new rows a moment after the model has them (Qt shows a new child on a later turn of the event
// loop), so until then there is no row to read. Indexing the empty list would crash; this answers an empty name instead.
QString nameOfRowAt(QWidget &w, int i)
{
    const QList<QWidget *> rows = rowsOf(w);
    return i < rows.size() ? nameOfRow(rows.at(i)) : QString();
}

// What a person sees must not be cut off: a wrapped label has the height its text needs, a plain one its whole width, a button its
// whole text. (A file's name is shown cut short in the middle on purpose, with the whole name in the tip.)
void verifyNothingCut(QWidget &page, const QString &where)
{
    for (QLabel *l : page.findChildren<QLabel *>()) {
        if (!l->isVisibleTo(&page) || dynamic_cast<jd::ElidedLabel *>(l) || l->text().isEmpty()) continue;
        if (l->wordWrap()) {
            QVERIFY2(l->height() >= l->heightForWidth(l->width()), qPrintable(QString("%1: label %2 is clipped: %3").arg(where, l->objectName(), l->text())));
        } else {
            QVERIFY2(l->sizeHint().width() <= l->width(), qPrintable(QString("%1: label %2 is cut: %3").arg(where, l->objectName(), l->text())));
        }
    }
    for (QPushButton *b : page.findChildren<QPushButton *>()) {
        if (!b->isVisibleTo(&page)) continue;
        QVERIFY2(b->width() >= b->sizeHint().width() && b->height() >= b->minimumSizeHint().height(),
                 qPrintable(QString("%1: button %2 is cut: %3").arg(where, b->objectName(), b->text())));
    }
}

// A file going up that waits at its first part until released, and then (if asked) fails every part.
struct Hold {
    std::atomic<bool> atPart{false}, release{false}, fail{false};
    void install(Rig &r)
    {
        r.fake.setIntercept([this](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.url.find("partNumber=") == std::string::npos) return std::nullopt;
            if (!atPart.exchange(true))
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (fail) return jdtest::reply(503);
            return std::nullopt;
        });
    }
};

// The main window with the page in it (made new each time it is shown) over one model.
struct Win {
    Rig r;
    std::unique_ptr<ShareModel> m;
    jd::SyncController c;
    jd::MainWindow w;
    QString choice;
    Win() : w(&c, true)
    {
        m = std::make_unique<ShareModel>(r.opts());
        w.shareFileChooser = [this](const QString &) { return choice; };
        w.setShareModel(m.get());
        w.resize(900, 700);
        w.show();
        w.showPage("share");
    }
    ~Win() { w.setShareModel(nullptr); }
    SharePage *page() { return pageOf(w); }
    // Reads the list again (the page read it once when it was made, before the test put its shares in the bucket).
    void waitLoaded()
    {
        QTRY_VERIFY_WITH_TIMEOUT(!m->loading(), kWait);
        m->refresh();
        QTRY_VERIFY_WITH_TIMEOUT(m->loaded() && !m->loading(), kWait);
    }
};

}   // namespace

class SharePageTests : public QObject {
    Q_OBJECT
    struct Fix {
        Rig r;
        std::unique_ptr<ShareModel> m;
        SharePage page;
        QString startedIn;
        QString choice;
        explicit Fix(ShareModel::Options extra = ShareModel::Options(), bool custom = false)
        {
            m = std::make_unique<ShareModel>(custom ? extra : r.opts());
            page.setDriveFolder(r.folder);
            page.chooseFile = [this](const QString &start) {
                startedIn = start;
                return choice;
            };
            page.setModel(m.get());
            page.resize(760, 900);
            page.show();
        }
        void shareFile(const QString &path)
        {
            choice = path;
            click(page, "shareFile");
        }
        // Reads the list again (the page read it once when it was made, before the test put its shares in the bucket).
        void waitLoaded()
        {
            QTRY_VERIFY_WITH_TIMEOUT(!m->loading(), kWait);
            m->refresh();
            QTRY_VERIFY_WITH_TIMEOUT(m->loaded() && !m->loading(), kWait);
        }
    };

private Q_SLOTS:
    void init() { qRegisterMetaType<jd::ShareReady>(); qRegisterMetaType<jd::ShareProblem>(); qRegisterMetaType<jd::ShareProgress>(); }

    void theCreatePanelShowsTheWarningAndTheFourLifetimes()
    {
        Fix f;
        const QString path = f.r.put("Letters/Zoning appeal.docx", "hello");
        f.shareFile(path);
        QCOMPARE(f.startedIn, f.r.folder);
        QCOMPARE(f.page.step(), Step::Create);
        QCOMPARE(label(f.page, "shareWarning")->text(),
                 QString("Anyone who has the link can open this file until the link expires. The shared copy is not encrypted. Your other files stay encrypted."));
        QVERIFY(label(f.page, "shareWarning")->isVisible());
        QCOMPARE(f.page.findChild<QLabel *>("createFileName")->text(), QString("Zoning appeal.docx"));
        auto *box = f.page.findChild<QComboBox *>("lifetimeBox");
        QStringList items;
        for (int i = 0; i < box->count(); ++i) items << box->itemText(i);
        QCOMPARE(items, QStringList({"1 hour", "1 day", "3 days", "7 days"}));
        QCOMPARE(box->currentText(), QString("7 days"));
        QVERIFY(button(f.page, "createLink")->isVisible());
        QVERIFY(button(f.page, "cancelCreate")->isVisible());
        // nothing was sent
        QCOMPARE(f.r.sharedNames().size(), 0);
        // no file chosen: the page stays as it was
        f.page.chooseFile = [](const QString &) { return QString(); };
        click(f.page, "cancelCreate");
        QCOMPARE(f.page.step(), Step::Idle);
        click(f.page, "shareFile");
        QCOMPARE(f.page.step(), Step::Idle);
    }

    void cancelOnThePanelSendsNothingAndTheNextFileStartsAtSevenDaysAgain()
    {
        Fix f;
        f.shareFile(f.r.put("a.txt", "x"));
        auto *box = f.page.findChild<QComboBox *>("lifetimeBox");
        box->setCurrentIndex(0);
        click(f.page, "cancelCreate");
        QCOMPARE(f.page.step(), Step::Idle);
        QVERIFY(!f.page.findChild<QWidget *>("createCard")->isVisible());
        QCOMPARE(f.r.sharedNames().size(), 0);
        f.shareFile(f.r.put("b.txt", "y"));
        QCOMPARE(box->currentText(), QString("7 days"));
    }

    void aFileIsSharedFromStartToLinkAndTheListGainsTheRow()
    {
        Fix f;
        f.waitLoaded();
        QVERIFY(label(f.page, "emptyList")->isVisible());
        f.shareFile(f.r.put("Trip/Notes.txt", "hello there"));
        f.page.findChild<QComboBox *>("lifetimeBox")->setCurrentIndex(1);   // 1 day
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        auto *field = f.page.findChild<QLineEdit *>("shareLink");
        QVERIFY(field->isReadOnly());
        QVERIFY2(field->text().startsWith("https://"), qPrintable(field->text()));
        QVERIFY(field->text().contains("Notes.txt"));
        QCOMPARE(label(f.page, "readyExpires")->text(), QString("expires in 1 day"));
        QCOMPARE(f.page.findChild<QLabel *>("readyFileName")->text(), QString("Notes.txt"));
        QCOMPARE(f.r.sharedNames(), QStringList({"Notes.txt"}));
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QCOMPARE(nameOfRow(rowsOf(f.page).first()), QString("Notes.txt"));
        QVERIFY(!label(f.page, "emptyList")->isVisible());
        QCOMPARE(f.m->rowCount(), 1);
        QCOMPARE(f.m->rows().first().expiry, QDateTime::fromSecsSinceEpoch(kNow + 86400));   // the lifetime that was chosen
        // Copy Link puts the model's link on the clipboard and says so
        QGuiApplication::clipboard()->clear();
        click(f.page, "copyReadyLink");
        QCOMPARE(QGuiApplication::clipboard()->text(), field->text());
        QCOMPARE(label(f.page, "readyCopied")->text(), QString("Link copied to the clipboard."));
        QVERIFY(label(f.page, "readyCopied")->isVisible());
        // Done forgets the link
        click(f.page, "doneShare");
        QCOMPARE(f.page.step(), Step::Idle);
        QVERIFY(field->text().isEmpty());
    }

    void theSevenDayDefaultIsWhatIsSent()
    {
        Fix f;
        f.shareFile(f.r.put("a.txt", "x"));
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        QTRY_COMPARE_WITH_TIMEOUT(f.m->rowCount(), 1, kWait);   // (the new row joins the list when the list that is still loading arrives)
        QCOMPARE(f.m->rows().first().expiry, QDateTime::fromSecsSinceEpoch(kNow + 7 * 86400));
    }

    void cancelWhileTheFileGoesUpLeavesNothing()
    {
        Fix f;
        const QString path = f.r.put("big.bin", QByteArray(12 << 20, 'z'));
        std::atomic<bool> atPart{false}, release{false};
        f.r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.url.find("partNumber=") != std::string::npos && !atPart.exchange(true)) {
                for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return std::nullopt;
        });
        f.shareFile(path);
        click(f.page, "createLink");
        QTRY_VERIFY_WITH_TIMEOUT(atPart.load(), kWait);
        QCOMPARE(f.page.step(), Step::Sending);
        QVERIFY(f.page.findChild<QProgressBar *>("shareProgress")->isVisible());
        QCOMPARE(f.page.findChild<QLabel *>("sendFileName")->text(), QString("big.bin"));
        QVERIFY(!button(f.page, "shareFile")->isEnabled());   // (one file at a time)
        click(f.page, "cancelShare");
        release = true;
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Idle, kWait);
        QCOMPARE(label(f.page, "listMessage")->text(), QString("Canceled. No link was generated, and nothing was shared."));
        QCOMPARE(f.r.sharedNames().size(), 0);
        QCOMPARE(f.r.fake.uploadCount(), size_t(0));
        QTRY_VERIFY(button(f.page, "shareFile")->isEnabled());
        QCOMPARE(f.page.findChildren<QLineEdit *>("shareLink").first()->text(), QString());
    }

    void aRefusedFileShowsTheModelsSentenceOnThePanel()
    {
        Fix f;
        f.shareFile(f.r.put(f.r.outside + "/away.txt", "x"));
        click(f.page, "createLink");
        QCOMPARE(f.page.step(), Step::Create);
        QLabel *p = label(f.page, "createProblem");
        QVERIFY(p->isVisible());
        QCOMPARE(p->text(), ShareModel::problemSentence(Kind::OutsideFolder));
        QCOMPARE(p->textFormat(), Qt::PlainText);
        QVERIFY(button(f.page, "createLink")->isVisible());   // (the panel stays: another file can be chosen)
        // a file that is gone
        f.shareFile(f.r.folder + "/gone.txt");
        click(f.page, "createLink");
        QCOMPARE(label(f.page, "createProblem")->text(), ShareModel::problemSentence(Kind::Missing));
        // a new file clears the old sentence
        f.shareFile(f.r.put("ok.txt", "x"));
        QVERIFY(!label(f.page, "createProblem")->isVisible());
    }

    void aSendThatFailsShowsTheModelsSentenceNotTheEnginesText()
    {
        Fix f;
        f.r.fake.setIntercept([](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
            if (req.method == "PUT") return jdtest::reply(503);
            return std::nullopt;
        });
        f.shareFile(f.r.put("a.txt", "x"));
        click(f.page, "createLink");
        QTRY_VERIFY_WITH_TIMEOUT(label(f.page, "createProblem")->isVisible(), kWait);
        QCOMPARE(label(f.page, "createProblem")->text(), ShareModel::problemSentence(Kind::Unreachable));
        QCOMPARE(f.page.step(), Step::Create);
        QVERIFY(!label(f.page, "createProblem")->text().contains("503"));
        QVERIFY(button(f.page, "createLink")->isEnabled());
    }

    void theListShowsEachShareWithItsWordsAndTheRightButtons()
    {
        Fix f;
        f.r.putShare(kNow + 5 * 3600, "b-live.txt", "22222222222222222222222222222222");
        f.r.putShare(kNow - 100, "a-old.txt", "11111111111111111111111111111111");
        f.r.putShare(kNow + 2 * 86400, "c-live.pdf", "33333333333333333333333333333333");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 3, kWait);
        const QList<QWidget *> rows = rowsOf(f.page);
        QCOMPARE(nameOfRow(rows[0]), QString("a-old.txt"));
        QCOMPARE(rows[0]->findChild<QLabel *>("rowExpires")->text(), f.m->rows()[0].expiresText);
        QCOMPARE(rows[0]->findChild<QLabel *>("rowExpires")->text(), QString("expired"));
        // an expired row can only be removed
        QVERIFY(!rows[0]->findChild<QPushButton *>("copyLink")->isVisibleTo(rows[0]));
        QVERIFY(rows[0]->findChild<QPushButton *>("stopSharing")->isVisibleTo(rows[0]));
        for (int i : {1, 2}) {
            QVERIFY(rows[i]->findChild<QPushButton *>("copyLink")->isVisibleTo(rows[i]));
            QVERIFY(rows[i]->findChild<QPushButton *>("stopSharing")->isVisibleTo(rows[i]));
            QVERIFY(rows[i]->findChild<QLabel *>("rowExpires")->text().startsWith("expires in"));
            QCOMPARE(rows[i]->findChild<QLabel *>("rowExpires")->text(), f.m->rows()[i].expiresText);
        }
        QCOMPARE(rows[1]->findChild<QPushButton *>("copyLink")->accessibleName(), QString("Copy Link, b-live.txt"));   // (begins with the visible text, for voice control)
        QCOMPARE(rows[1]->findChild<QPushButton *>("stopSharing")->accessibleName(), QString("Stop Sharing, b-live.txt"));
        QCOMPARE(rows[1]->findChild<QPushButton *>("copyLink")->text(), QString("Copy Link"));
        QVERIFY(!label(f.page, "emptyList")->isVisible());
    }

    void anEmptyListSaysSo()
    {
        Fix f;
        f.waitLoaded();
        QTRY_VERIFY(label(f.page, "emptyList")->isVisible());
        QCOMPARE(label(f.page, "emptyList")->text(), QString("You are not sharing any files."));
        QVERIFY(!label(f.page, "loadingList")->isVisible());
        QVERIFY(!f.page.findChild<QWidget *>("rowsCard")->isVisible());
        QVERIFY(!label(f.page, "listNote")->isVisible());
    }

    void refreshReadsTheListAgain()
    {
        Fix f;
        f.waitLoaded();
        QCOMPARE(rowsOf(f.page).size(), 0);
        f.r.putShare(kNow + 3600, "late.txt");
        click(f.page, "refreshShares");
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
    }

    void aCutShortListAndLeftAloneKeysGetOneQuietLine()
    {
        ShareModel::Options o;
        Rig r;
        o = r.opts();
        o.maxShares = 2;
        for (int i = 0; i < 4; ++i) r.putShare(kNow + 1000 + i, "f.txt", QString("%1").arg(i, 32, 10, QLatin1Char('0')));
        r.fake.putObject("shared/-not-a-share", jd::Bytes{'x'});
        auto m = std::make_unique<ShareModel>(o);
        SharePage page;
        page.setModel(m.get());
        page.show();
        QTRY_VERIFY_WITH_TIMEOUT(m->loaded() && !m->loading(), kWait);
        QTRY_VERIFY(label(page, "listNote")->isVisible());
        QVERIFY(m->truncated());
        QCOMPARE(label(page, "listNote")->text(), QString("Only the first 2 links are shown. Some other files in the shared area were left alone."));
        QCOMPARE(rowsOf(page).size(), 2);
    }

    void copyLinkOnARowPutsTheModelsLinkOnTheClipboard()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "memo.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QSignalSpy ready(f.m.get(), &ShareModel::linkReady);
        QGuiApplication::clipboard()->clear();
        QTest::mouseClick(rowsOf(f.page)[0]->findChild<QPushButton *>("copyLink"), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
        const QString link = qvariant_cast<jd::ShareReady>(ready.at(0).at(0)).link;
        QVERIFY(link.startsWith("https://"));
        QTRY_COMPARE(QGuiApplication::clipboard()->text(), link);
        QCOMPARE(label(f.page, "listMessage")->text(), QString("Link copied to the clipboard."));
        QVERIFY(label(f.page, "listMessage")->isVisible());
    }

    void aRowActionThatFailsShowsTheSentenceNearTheList()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "memo.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        f.r.fake.clearObjects();   // (another computer stopped it)
        f.r.fake.setIntercept([](const jd::HttpRequest &) -> std::optional<jd::HttpResult> { return jdtest::reply(500); });
        QTest::mouseClick(rowsOf(f.page)[0]->findChild<QPushButton *>("copyLink"), Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(label(f.page, "listProblem")->isVisible(), kWait);
        const QString s = label(f.page, "listProblem")->text();
        QVERIFY(!s.isEmpty());
        QVERIFY(!s.contains("500"));
        QCOMPARE(label(f.page, "listProblem")->textFormat(), Qt::PlainText);
    }

    void stopSharingAsksAndStopsTheShareThatWasChosenEvenIfTheRowsReorderMeanwhile()
    {
        Fix f;
        f.r.putShare(kNow + 5 * 3600, "chosen.txt", "22222222222222222222222222222222");
        f.r.putShare(kNow + 10 * 3600, "other.txt", "33333333333333333333333333333333");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 2, kWait);
        QCOMPARE(nameOfRow(rowsOf(f.page)[0]), QString("chosen.txt"));
        QTest::mouseClick(rowsOf(f.page)[0]->findChild<QPushButton *>("stopSharing"), Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = f.page.findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        QVERIFY(box->text().contains("chosen.txt"));
        QCOMPARE(box->textFormat(), Qt::PlainText);
        QCOMPARE(box->defaultButton()->text(), QString("Cancel"));
        QCOMPARE(f.r.sharedNames().size(), 2);   // (asking is not stopping)
        // while the question is open, an earlier share appears: "chosen.txt" is no longer the first row
        f.r.putShare(kNow + 3600, "newcomer.txt", "11111111111111111111111111111111");
        f.m->refresh();
        QTRY_COMPARE_WITH_TIMEOUT(f.m->rowCount(), 3, kWait);
        QTRY_COMPARE_WITH_TIMEOUT(nameOfRowAt(f.page, 0), QString("newcomer.txt"), kWait);
        QSignalSpy stopped(f.m.get(), &ShareModel::stopped);
        box->findChild<QPushButton *>("stopConfirm")->click();
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QCOMPARE(stopped.at(0).at(0).toString(), QString("chosen.txt"));
        QCOMPARE(f.r.sharedNames(), QStringList({"newcomer.txt", "other.txt"}));
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 2, kWait);
        QCOMPARE(label(f.page, "listMessage")->text(), QString::fromUtf8("Stopped sharing “chosen.txt”. Its link no longer works."));
    }

    void cancelingTheStopQuestionStopsNothing()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "keep.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QTest::mouseClick(rowsOf(f.page)[0]->findChild<QPushButton *>("stopSharing"), Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = f.page.findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        box->findChild<QPushButton *>("stopCancel")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!f.page.findChild<QMessageBox *>("stopQuestion"), kWait);
        // (any stop would have been asked of the store before a list read made now is answered: the model's other thread keeps its order)
        const int before = f.r.fake.requestCount();
        f.m->refresh();
        QTRY_VERIFY_WITH_TIMEOUT(f.r.fake.requestCount() > before && f.m->loaded() && !f.m->loading(), kWait);
        for (const std::string &m : f.r.fake.methodsSnapshot()) QVERIFY2(m.compare(0, 6, "DELETE") != 0, m.c_str());
        QCOMPARE(f.r.sharedNames(), QStringList({"keep.txt"}));
        QCOMPARE(rowsOf(f.page).size(), 1);
    }

    void anExpiredRowIsRemovedWithStopSharingToo()
    {
        Fix f;
        f.r.putShare(kNow - 500, "old.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QTest::mouseClick(rowsOf(f.page)[0]->findChild<QPushButton *>("stopSharing"), Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = f.page.findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        box->findChild<QPushButton *>("stopConfirm")->click();
        QTRY_COMPARE_WITH_TIMEOUT(f.r.sharedNames().size(), 0, kWait);
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 0, kWait);
        QTRY_VERIFY(label(f.page, "emptyList")->isVisible());
    }

    void withNoDriveThePageSaysSoAndTheButtonIsOff()
    {
        SharePage page;
        page.chooseFile = [](const QString &) -> QString { return "/never/asked"; };
        page.show();
        QVERIFY(label(page, "notConnected")->isVisible());
        QCOMPARE(label(page, "notConnected")->text(), ShareModel::problemSentence(Kind::NotConnected));
        QVERIFY(!button(page, "shareFile")->isEnabled());
        QVERIFY(!button(page, "refreshShares")->isVisible());
        QVERIFY(!label(page, "emptyList")->isVisible());
        QVERIFY(!label(page, "loadingList")->isVisible());
        page.startShare();   // (no panel)
        QCOMPARE(page.step(), Step::Idle);
        // with a drive the sentence goes and the button comes on
        Rig r;
        ShareModel m(r.opts());
        page.setModel(&m);
        QVERIFY(!label(page, "notConnected")->isVisible());
        QVERIFY(button(page, "shareFile")->isEnabled());
        // and the drive going away takes the page back
        page.setModel(nullptr);
        QVERIFY(label(page, "notConnected")->isVisible());
        QVERIFY(!button(page, "shareFile")->isEnabled());
    }

    void aNewModelResetsThePage()
    {
        Rig r;
        auto m1 = std::make_unique<ShareModel>(r.opts());
        SharePage page;
        page.chooseFile = [&](const QString &) { return r.put("a.txt", "x"); };
        page.setModel(m1.get());
        page.show();
        click(page, "shareFile");
        QCOMPARE(page.step(), Step::Create);
        m1.reset();
        page.setModel(nullptr);
        QCOMPARE(page.step(), Step::Idle);
        ShareModel m2(r.opts());
        page.setModel(&m2);
        QCOMPARE(page.step(), Step::Idle);
        QVERIFY(!page.findChild<QWidget *>("createCard")->isVisible());
    }

    void aFileNameThatLooksLikeMarkupIsShownAsPlainTextInEveryPlace()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "&lt;b&gt;bold.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        auto *name = rowsOf(f.page)[0]->findChild<QLabel *>("rowName");
        QCOMPARE(name->text(), QString("&lt;b&gt;bold.txt"));
        QCOMPARE(name->textFormat(), Qt::PlainText);
        QCOMPARE(label(f.page, "shareWarning")->textFormat(), Qt::PlainText);
        // the panel, the progress card, and the ready card name the file the same way
        f.shareFile(f.r.put("&lt;i&gt;it.txt", "x"));
        for (const char *n : {"createFileName", "sendFileName", "readyFileName"}) {
            auto *l = f.page.findChild<QLabel *>(n);
            QVERIFY2(l, n);
            QCOMPARE(l->textFormat(), Qt::PlainText);
        }
        QCOMPARE(f.page.findChild<QLabel *>("createFileName")->text(), QString("&lt;i&gt;it.txt"));
        for (const char *n : {"createProblem", "listProblem", "listMessage", "readyCopied", "readyExpires", "listNote"}) QCOMPARE(label(f.page, n)->textFormat(), Qt::PlainText);
    }

    void theLinkFieldHoldsTheLinkAsPlainTextThatCannotBeEditedOrReadAsMarkup()
    {
        Fix f;
        f.shareFile(f.r.put("&lt;b&gt;x.txt", "x"));
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        auto *field = f.page.findChild<QLineEdit *>("shareLink");
        QVERIFY(field);   // (a line edit shows its text as it is: it has no rich text)
        QVERIFY(field->isReadOnly());
        QVERIFY(field->text().startsWith("https://"));
        QVERIFY2(!field->text().contains('<') && !field->text().contains('>') && !field->text().contains(' '), qPrintable(field->text()));
                QGuiApplication::clipboard()->clear();
        click(f.page, "copyReadyLink");
        QCOMPARE(QGuiApplication::clipboard()->text(), field->text());   // (the text pasted is the text shown)
        QCOMPARE(label(f.page, "readyCopied")->textFormat(), Qt::PlainText);
    }

    void theFlowIsReachableByKeyboard()
    {
        Fix f;
        f.shareFile(f.r.put("a.txt", "x"));
        QVERIFY(button(f.page, "createLink")->isDefault());
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "createLink")));
        QVERIFY(!button(f.page, "createLink")->accessibleName().isEmpty());
        for (const char *n : {"shareFile", "refreshShares", "cancelCreate", "createLink"}) QVERIFY2(!button(f.page, n)->accessibleName().isEmpty(), n);
        QVERIFY(!f.page.findChild<QComboBox *>("lifetimeBox")->accessibleName().isEmpty());
        QCOMPARE(f.page.findChild<QPushButton *>("createLink")->focusPolicy() != Qt::NoFocus, true);
        QTest::keyClick(&f.page, Qt::Key_Escape);   // Escape leaves the panel
        QCOMPARE(f.page.step(), Step::Idle);
    }

    void aRowsButtonsAreReachedWithTabAndPressedWithTheSpaceKey()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "memo.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QPushButton *copy = rowsOf(f.page)[0]->findChild<QPushButton *>("copyLink");
        QPushButton *stop = rowsOf(f.page)[0]->findChild<QPushButton *>("stopSharing");
        QVERIFY(copy->focusPolicy() & Qt::TabFocus);
        QVERIFY(stop->focusPolicy() & Qt::TabFocus);
        button(f.page, "shareFile")->setFocus();
        QVERIFY(f.page.focusWidget());
        QWidget *seen = nullptr;
        for (int i = 0; i < 12 && f.page.focusWidget() != copy; ++i) {
            QTest::keyClick(f.page.focusWidget(), Qt::Key_Tab);
            seen = f.page.focusWidget();
        }
        QVERIFY2(f.page.focusWidget() == copy, seen ? qPrintable(seen->objectName()) : "no focus");
        QSignalSpy ready(f.m.get(), &ShareModel::linkReady);
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(copy, Qt::Key_Space);
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
        QTRY_COMPARE_WITH_TIMEOUT(QGuiApplication::clipboard()->text(), qvariant_cast<jd::ShareReady>(ready.at(0).at(0)).link, kWait);
        // one more Tab reaches Stop Sharing, and Space asks the question
        QTest::keyClick(f.page.focusWidget(), Qt::Key_Tab);
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(stop));
        QTest::keyClick(stop, Qt::Key_Space);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = f.page.findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        box->findChild<QPushButton *>("stopCancel")->click();
    }

    void aFileWithANonLatinNameIsSharedAndShownWhole()
    {
        Fix f;
        const QString name = QString::fromUtf8("履歴書 Résumé Ωmega.txt");
        f.shareFile(f.r.put(name, "x"));
        QCOMPARE(f.page.findChild<QLabel *>("createFileName")->text(), name);
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        // macOS hands file names back decomposed, so compare the names that went through the disk as NFC
        const auto nfc = [](const QString &s) { return s.normalized(QString::NormalizationForm_C); };
        QCOMPARE(nfc(f.page.findChild<QLabel *>("readyFileName")->text()), nfc(name));
        QVERIFY(f.page.findChild<QLineEdit *>("shareLink")->text().startsWith("https://"));
        QCOMPARE(f.r.sharedNames().size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QCOMPARE(nfc(nameOfRow(rowsOf(f.page).first())), nfc(name));
    }

    // ---- a page that is made again keeps the flow
    void aPageMadeAgainDuringTheSendShowsTheFileAndStillEndsReady()
    {
        Hold h;
        Win x;
        x.choice = x.r.put("big.bin", QByteArray(12 << 20, 'z'));
        h.install(x.r);
        x.w.startShare();
        const QPointer<SharePage> first = x.page();
        QVERIFY(first);
        QCOMPARE(first->step(), Step::Create);
        click(*first, "createLink");
        QTRY_VERIFY_WITH_TIMEOUT(h.atPart.load(), kWait);
        x.w.showPage("share");   // (the File screen makes the page new each time it is shown)
        SharePage *second = x.page();
        QVERIFY(second);
        QVERIFY(second != first.data());
        QCOMPARE(second->step(), Step::Sending);
        QCOMPARE(second->findChild<QLabel *>("sendFileName")->text(), QString("big.bin"));
        QVERIFY(!button(*second, "shareFile")->isEnabled());
        h.release = true;
        QTRY_COMPARE_WITH_TIMEOUT(second->step(), Step::Ready, kWait);
        QCOMPARE(second->findChild<QLabel *>("readyFileName")->text(), QString("big.bin"));
        QVERIFY(second->findChild<QLineEdit *>("shareLink")->text().startsWith("https://"));
    }

    void aLinkThatIsReadyWhileNoPageIsShowingIsThereWhenThePageComesBack()
    {
        Hold h;
        Win x;
        x.choice = x.r.put("big.bin", QByteArray(12 << 20, 'z'));
        h.install(x.r);
        x.w.startShare();
        click(*x.page(), "createLink");
        QTRY_VERIFY_WITH_TIMEOUT(h.atPart.load(), kWait);
        x.w.showPage("status");   // (the Share Links page is left, and the file goes on up)
        h.release = true;
        QTRY_VERIFY_WITH_TIMEOUT(!x.m->sharing(), kWait);
        x.w.showPage("share");
        QCOMPARE(x.page()->step(), Step::Ready);
        QVERIFY(x.page()->findChild<QLineEdit *>("shareLink")->text().startsWith("https://"));
    }

    void aPageMadeAgainWhileTheLinkIsReadyShowsItWithItsOwnExpiry()
    {
        Win x;
        x.choice = x.r.put("Memo.txt", "hello");
        x.w.startShare();
        x.page()->findChild<QComboBox *>("lifetimeBox")->setCurrentIndex(0);   // 1 hour
        click(*x.page(), "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(x.page()->step(), Step::Ready, kWait);
        QCOMPARE(label(*x.page(), "readyExpires")->text(), QString("expires in 1 hour"));
        const QString link = x.page()->findChild<QLineEdit *>("shareLink")->text();
        QVERIFY(link.startsWith("https://"));
        x.w.showPage("share");
        SharePage *page = x.page();
        QCOMPARE(page->step(), Step::Ready);
        QCOMPARE(page->findChild<QLineEdit *>("shareLink")->text(), link);
        QCOMPARE(page->findChild<QLabel *>("readyFileName")->text(), QString("Memo.txt"));
        QCOMPARE(label(*page, "readyExpires")->text(), QString("expires in 1 hour"));   // (not the 7 days of a page that never saw the choice)
        QCOMPARE(page->window()->focusWidget(), static_cast<QWidget *>(button(*page, "copyReadyLink")));
        QVERIFY(label(*page, "readyCopied") && !label(*page, "readyCopied")->isVisible());
        click(*page, "copyReadyLink");
        x.w.showPage("share");
        QVERIFY(label(*x.page(), "readyCopied")->isVisible());   // (and that it was copied)
    }

    void aPageMadeAgainKeepsTheChosenFileAndLifetimeOnThePanel()
    {
        Win x;
        x.choice = x.r.put("Letters/Zoning appeal.docx", "hello");
        x.w.startShare();
        x.page()->findChild<QComboBox *>("lifetimeBox")->setCurrentIndex(2);   // 3 days
        x.w.showPage("share");
        SharePage *page = x.page();
        QCOMPARE(page->step(), Step::Create);
        QCOMPARE(page->findChild<QLabel *>("createFileName")->text(), QString("Zoning appeal.docx"));
        QCOMPARE(page->findChild<QComboBox *>("lifetimeBox")->currentText(), QString("3 days"));
        click(*page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(page->step(), Step::Ready, kWait);
        QCOMPARE(x.m->rows().isEmpty() ? QDateTime::fromSecsSinceEpoch(kNow + 3 * 86400) : x.m->rows().first().expiry, QDateTime::fromSecsSinceEpoch(kNow + 3 * 86400));
        QCOMPARE(label(*page, "readyExpires")->text(), QString("expires in 3 days"));
    }

    void aPageMadeAgainKeepsTheMessageAndAnOpenStopQuestion()
    {
        Win x;
        x.r.putShare(kNow + 3600, "keep.txt");
        x.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(*x.page()).size(), 1, kWait);
        QSignalSpy ready(x.m.get(), &ShareModel::linkReady);
        QTest::mouseClick(rowsOf(*x.page())[0]->findChild<QPushButton *>("copyLink"), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, kWait);
        QTRY_VERIFY(label(*x.page(), "listMessage")->isVisible());
        QTest::mouseClick(rowsOf(*x.page())[0]->findChild<QPushButton *>("stopSharing"), Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = x.page()->findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        x.w.showPage("share");
        SharePage *page = x.page();
        QTRY_VERIFY_WITH_TIMEOUT((box = page->findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        QVERIFY(box->text().contains("keep.txt"));
        QCOMPARE(label(*page, "listMessage")->text(), QString("Link copied to the clipboard."));
        // the answer is the same, and a question that was answered is not asked again
        box->findChild<QPushButton *>("stopCancel")->click();
        QTRY_VERIFY_WITH_TIMEOUT(!page->findChild<QMessageBox *>("stopQuestion"), kWait);
        x.w.showPage("share");
        QVERIFY(!x.page()->findChild<QMessageBox *>("stopQuestion"));
        QCOMPARE(x.r.sharedNames(), QStringList({"keep.txt"}));
    }

    void aNewModelForgetsTheLinkTheFileTheMessageAndTheQuestion()
    {
        Win x;
        x.r.putShare(kNow + 7200, "listed.txt");
        x.waitLoaded();
        x.choice = x.r.put("Memo.txt", "hello");
        x.w.startShare();
        click(*x.page(), "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(x.page()->step(), Step::Ready, kWait);
        QVERIFY(!x.page()->findChild<QLineEdit *>("shareLink")->text().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(rowsOf(*x.page()).size() == 2, kWait);
        QTest::mouseClick(rowsOf(*x.page())[1]->findChild<QPushButton *>("stopSharing"), Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = x.page()->findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        const QPointer<QMessageBox> asked = box;
        auto m2 = std::make_unique<ShareModel>(x.r.opts());
        x.w.setShareModel(m2.get());
        SharePage *page = x.page();
        QCOMPARE(page->step(), Step::Idle);
        QVERIFY(page->findChild<QLineEdit *>("shareLink")->text().isEmpty());
        QVERIFY(!page->findChild<QWidget *>("readyCard")->isVisible());
        QVERIFY(!label(*page, "listMessage")->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!asked, kWait);   // (the question was about a row of the old drive)
        x.w.showPage("share");   // and a page made again has nothing of it
        QCOMPARE(x.page()->step(), Step::Idle);
        QVERIFY(x.page()->findChild<QLineEdit *>("shareLink")->text().isEmpty());
        QVERIFY(!x.page()->findChild<QMessageBox *>("stopQuestion"));
        // the drive going away forgets as well
        x.choice = x.r.put("Again.txt", "x");
        x.w.startShare();
        QCOMPARE(x.page()->step(), Step::Create);
        x.w.setShareModel(nullptr);
        x.w.showPage("share");
        QCOMPARE(x.page()->step(), Step::Idle);
        QVERIFY(label(*x.page(), "notConnected")->isVisible());
        x.w.setShareModel(m2.get());
        x.w.showPage("share");
        QCOMPARE(x.page()->step(), Step::Idle);
        x.w.setShareModel(nullptr);
    }

    void shareAFileFromTheTrayDoesNotMakeThePageThatIsShowingAgain()
    {
        Win x;
        x.choice = x.r.put("Memo.txt", "hello");
        const QPointer<SharePage> showing = x.page();
        QVERIFY(showing);
        x.w.startShare();
        QCOMPARE(x.page(), showing.data());
        QCOMPARE(showing->step(), Step::Create);
        // a lifetime chosen on the panel stays when the tray entry is used again with no file chosen
        showing->findChild<QComboBox *>("lifetimeBox")->setCurrentIndex(1);
        x.choice.clear();
        x.w.startShare();
        QCOMPARE(x.page(), showing.data());
        QCOMPARE(showing->step(), Step::Create);
        QCOMPARE(showing->findChild<QComboBox *>("lifetimeBox")->currentText(), QString("1 day"));
        QCOMPARE(showing->findChild<QLabel *>("createFileName")->text(), QString("Memo.txt"));
    }

    // ---- a failure on a page made again, and a file picked in a loop of its own
    void aSendThatFailsOnAPageMadeAgainStillNamesTheFile()
    {
        Hold h;
        Win x;
        x.choice = x.r.put("big.bin", QByteArray(12 << 20, 'z'));
        h.fail = true;
        h.install(x.r);
        x.w.startShare();
        click(*x.page(), "createLink");
        QTRY_VERIFY_WITH_TIMEOUT(h.atPart.load(), kWait);
        x.w.showPage("share");
        h.release = true;
        SharePage *page = x.page();
        QTRY_COMPARE_WITH_TIMEOUT(page->step(), Step::Create, kWait);
        QCOMPARE(page->findChild<QLabel *>("createFileName")->text(), QString("big.bin"));
        QCOMPARE(label(*page, "createProblem")->text(), ShareModel::problemSentence(Kind::Unreachable));
        QVERIFY(button(*page, "createLink")->isEnabled());
    }

    void createLinkIsOffWhenNoFileIsChosen()
    {
        Fix f;
        Q_EMIT f.m->shareFailed(jd::ShareProblem{Kind::Failed, ShareModel::problemSentence(Kind::Failed)});   // (an answer that finds no file)
        QCOMPARE(f.page.step(), Step::Create);
        QVERIFY(f.page.findChild<QLabel *>("createFileName")->text().isEmpty());
        QVERIFY(!button(f.page, "createLink")->isEnabled());
        QCOMPARE(label(f.page, "createProblem")->text(), ShareModel::problemSentence(Kind::Failed));
        const int before = f.r.fake.requestCount();
        QTest::keyClick(button(f.page, "createLink"), Qt::Key_Space);
        QVERIFY(!f.m->sharing());
        QCOMPARE(f.page.step(), Step::Create);
        QCOMPARE(f.r.fake.requestCount(), before);
        QVERIFY(f.r.sharedNames().isEmpty());
    }

    void aFileChosenWhileThePageIsMadeAgainIsNotLost()
    {
        Win x;
        const QString path = x.r.put("Picked.txt", "hello");
        x.w.shareFileChooser = [&](const QString &) {
            x.w.showPage("share");   // (the picker is a loop of its own: the page is made again while it is open)
            return path;
        };
        x.w.showPage("share");
        x.w.startShare();
        SharePage *page = x.page();
        QVERIFY(page);
        QCOMPARE(page->step(), Step::Create);
        QCOMPARE(page->findChild<QLabel *>("createFileName")->text(), QString("Picked.txt"));
    }

    void aFileChosenWhileTheDriveIsReplacedIsDropped()
    {
        Win x;
        const QString path = x.r.put("Picked.txt", "hello");
        auto m2 = std::make_unique<ShareModel>(x.r.opts());
        x.w.shareFileChooser = [&](const QString &) {
            x.w.setShareModel(m2.get());   // (the drive was connected again while the picker was open)
            return path;
        };
        x.w.showPage("share");
        x.w.startShare();
        QCOMPARE(x.page()->step(), Step::Idle);
        QVERIFY(!x.page()->findChild<QWidget *>("createCard")->isVisible());
        x.w.setShareModel(nullptr);
        // and one that is dropped while no model is left at all
        auto m3 = std::make_unique<ShareModel>(x.r.opts());
        SharePage page;
        page.setModel(m3.get());
        page.chooseFile = [&](const QString &) {
            page.setModel(nullptr);
            m3.reset();
            return path;
        };
        page.startShare();
        QCOMPARE(page.step(), Step::Idle);
    }

    // ---- where the keyboard focus goes
    void focusGoesToShareAFileWhenTheCreateStepOrTheLinkStepEnds()
    {
        Fix f;
        f.shareFile(f.r.put("a.txt", "x"));
        click(f.page, "cancelCreate");
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "shareFile")));
        f.shareFile(f.r.put("b.txt", "y"));
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "copyReadyLink")));
        click(f.page, "doneShare");
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "shareFile")));
        // Escape on the link step is Done
        f.shareFile(f.r.put("c.txt", "z"));
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        QTest::keyClick(f.page.focusWidget(), Qt::Key_Escape);
        QCOMPARE(f.page.step(), Step::Idle);
        QVERIFY(f.page.findChild<QLineEdit *>("shareLink")->text().isEmpty());
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "shareFile")));
    }

    void focusGoesToShareAFileWhenASendIsCanceled()
    {
        Hold h;
        Fix f;
        f.shareFile(f.r.put("big.bin", QByteArray(12 << 20, 'z')));
        h.install(f.r);
        click(f.page, "createLink");
        QTRY_VERIFY_WITH_TIMEOUT(h.atPart.load(), kWait);
        QCOMPARE(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "cancelShare")));
        click(f.page, "cancelShare");
        h.release = true;
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Idle, kWait);
        QTRY_COMPARE_WITH_TIMEOUT(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "shareFile")), kWait);
    }

    void focusGoesBackToTheRowsButtonWhenTheStopQuestionCloses()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "one.txt", "11111111111111111111111111111111");
        f.r.putShare(kNow + 7200, "two.txt", "22222222222222222222222222222222");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 2, kWait);
        QPushButton *stop = rowsOf(f.page)[1]->findChild<QPushButton *>("stopSharing");
        QTest::mouseClick(stop, Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = f.page.findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        button(f.page, "shareFile")->setFocus();   // (the dialog took the focus away from the page)
        box->findChild<QPushButton *>("stopCancel")->click();
        QTRY_COMPARE_WITH_TIMEOUT(f.page.focusWidget(), static_cast<QWidget *>(stop), kWait);
    }

    void aRowsRebuildKeepsTheFocusOnTheSameSharesButtonOrMovesItToShareAFile()
    {
        Fix f;
        f.r.putShare(kNow + 3600, "one.txt", "11111111111111111111111111111111");
        f.r.putShare(kNow + 7200, "two.txt", "22222222222222222222222222222222");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 2, kWait);
        rowsOf(f.page)[1]->findChild<QPushButton *>("copyLink")->setFocus();
        QCOMPARE(f.page.focusWidget()->objectName(), QString("copyLink"));
        // a share comes in before the two: the rows are made again, and the focus is on "two.txt"'s Copy Link still
        f.r.putShare(kNow + 1800, "new.txt", "00000000000000000000000000000000");
        f.m->refresh();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 3, kWait);
        QWidget *now = f.page.focusWidget();
        QVERIFY(now);
        QCOMPARE(now->objectName(), QString("copyLink"));
        QCOMPARE(nameOfRow(qobject_cast<QWidget *>(now->parent())), QString("two.txt"));
        // that share is stopped elsewhere: its button is gone, and the focus goes to Share a File
        f.r.fake.eraseObject(keyAt(kNow + 7200, "two.txt", "22222222222222222222222222222222").toStdString());
        f.m->refresh();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 2, kWait);
        QTRY_COMPARE_WITH_TIMEOUT(f.page.focusWidget(), static_cast<QWidget *>(button(f.page, "shareFile")), kWait);
    }

    // ---- the approved sentences
    void everyPageSentenceIsTheApprovedOne()
    {
        Fix f;
        QVERIFY(jd::SharePage::kMaxRows == 200);
        // the page's name, the intro, the labels, and the buttons
        bool titled = false;
        for (QLabel *l : f.page.findChildren<QLabel *>()) titled = titled || l->text() == "Share Links";
        QVERIFY(titled);
        const QString dots = QString::fromUtf8("…");
        const QList<QPair<const char *, QString>> labels = {
            {"shareIntro", "Send someone a link to a file in your JeffDrive folder."},
            {"lifetimeLabel", "Link expires in"},
            {"shareWarning", "Anyone who has the link can open this file until the link expires. The shared copy is not encrypted. Your other files stay encrypted."},
            {"shareHeadline", "Generating the link" + dots},
            {"readyHeadline", "Your link is ready."},
            {"linksHeading", "Shared files"},
            {"loadingList", "Loading your shared files" + dots},
            {"emptyList", "You are not sharing any files."},
            {"notConnected", ShareModel::problemSentence(Kind::NotConnected)},
        };
        for (const auto &p : labels) {
            QLabel *l = label(f.page, p.first);
            QVERIFY2(l, p.first);
            QCOMPARE(l->text(), p.second);
        }
        QCOMPARE(f.page.findChild<QProgressBar *>("shareProgress")->accessibleName(), QString("Generating the link" + dots));
        const QList<QPair<const char *, QString>> buttons = {
            {"shareFile", "Share a File"}, {"refreshShares", "Refresh"}, {"createLink", "Create Link"}, {"cancelCreate", "Cancel"},
            {"cancelShare", "Cancel"}, {"copyReadyLink", "Copy Link"}, {"doneShare", "Done"},
        };
        for (const auto &p : buttons) {
            QVERIFY2(button(f.page, p.first), p.first);
            QCOMPARE(button(f.page, p.first)->text(), p.second);
        }
        QCOMPARE(jd::SharePage::pickerTitle(), QString("Choose a File to Share"));
        // a link was copied from the ready step, and a row's
        f.r.putShare(kNow + 3600, "memo.txt");
        f.waitLoaded();
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(f.page).size(), 1, kWait);
        QCOMPARE(rowsOf(f.page)[0]->findChild<QPushButton *>("copyLink")->text(), QString("Copy Link"));
        QCOMPARE(rowsOf(f.page)[0]->findChild<QPushButton *>("stopSharing")->text(), QString("Stop Sharing"));
        QTest::mouseClick(rowsOf(f.page)[0]->findChild<QPushButton *>("stopSharing"), Qt::LeftButton);
        QMessageBox *box = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((box = f.page.findChild<QMessageBox *>("stopQuestion")) != nullptr, kWait);
        QCOMPARE(box->text(), QString::fromUtf8("Stop sharing “memo.txt”? Its link will stop working right away. The file in your JeffDrive folder is not changed."));
        QSignalSpy stopped(f.m.get(), &ShareModel::stopped);
        box->findChild<QPushButton *>("stopConfirm")->click();
        QTRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, kWait);
        QCOMPARE(label(f.page, "listMessage")->text(), QString::fromUtf8("Stopped sharing “memo.txt”. Its link no longer works."));
        f.shareFile(f.r.put("x.txt", "x"));
        click(f.page, "createLink");
        QTRY_COMPARE_WITH_TIMEOUT(f.page.step(), Step::Ready, kWait);
        click(f.page, "copyReadyLink");
        QCOMPARE(label(f.page, "readyCopied")->text(), QString("Link copied to the clipboard."));
    }

    void moreSharesThanTheCapGetTheApprovedLineWithTheRealCap()
    {
        Rig r;
        for (int i = 0; i < jd::SharePage::kMaxRows + 1; ++i) r.putShare(kNow + 1000 + i, "f.txt", QString("%1").arg(i, 32, 10, QLatin1Char('0')));
        auto m = std::make_unique<ShareModel>(r.opts());
        SharePage page;
        page.setModel(m.get());
        page.show();
        QTRY_VERIFY_WITH_TIMEOUT(m->loaded() && !m->loading(), kWait);
        QTRY_VERIFY(label(page, "listNote")->isVisible());
        QCOMPARE(label(page, "listNote")->text(), QString("Only the first 200 links are shown."));
        QCOMPARE(rowsOf(page).size(), 200);
    }

    void nothingIsCutOffAtTheWindowsSmallestSize()
    {
        Rig r;
        const QString longName = "A very long file name for the quarterly report of the county clerk, with the signed exhibits attached, final version.docx";
        r.putShare(kNow - 500, longName, "11111111111111111111111111111111");
        r.putShare(kNow + 3600, longName, "22222222222222222222222222222222");
        r.putShare(kNow + 86400 * 3, "Short.txt", "33333333333333333333333333333333");
        auto m = std::make_unique<ShareModel>(r.opts());
        jd::SyncController c;
        jd::MainWindow w(&c, true);
        QString chosen = r.put(longName, "x");
        w.shareFileChooser = [&](const QString &) { return chosen; };
        w.setShareModel(m.get());
        w.show();
        w.resize(w.minimumSizeHint());
        w.showPage("share");
        auto *page = pageOf(w);
        QVERIFY(page);
        QTRY_VERIFY_WITH_TIMEOUT(m->loaded() && !m->loading(), kWait);
        QTRY_COMPARE_WITH_TIMEOUT(rowsOf(*page).size(), 3, kWait);
        w.resize(w.minimumSizeHint());
        QCoreApplication::processEvents();
        QVERIFY2(page->minimumSizeHint().width() <= page->width(), qPrintable(QString("page needs %1, has %2").arg(page->minimumSizeHint().width()).arg(page->width())));
        verifyNothingCut(*page, "list");
        if (QTest::currentTestFailed()) return;
        // the panel, with a problem under it
        w.startShare();
        page = pageOf(w);
        QCOMPARE(page->step(), Step::Create);
        label(*page, "createProblem")->setText(ShareModel::problemSentence(Kind::NotAFile));
        label(*page, "createProblem")->show();
        QCoreApplication::processEvents();
        verifyNothingCut(*page, "panel");
        if (QTest::currentTestFailed()) return;
        // sending, and the link
        QTest::mouseClick(button(*page, "createLink"), Qt::LeftButton);
        QTRY_COMPARE_WITH_TIMEOUT(page->step(), Step::Ready, kWait);
        label(*page, "readyCopied")->setText("Link copied to the clipboard.");
        label(*page, "readyCopied")->show();
        label(*page, "listProblem")->setText(ShareModel::problemSentence(Kind::Gone));
        label(*page, "listProblem")->show();
        QCoreApplication::processEvents();
        verifyNothingCut(*page, "link");
    }

    // ---- the tray and the window
    void theTrayEntryStartsTheSameFlowWithTheModel()
    {
        Rig r;
        auto m = std::make_unique<ShareModel>(r.opts());
        jd::SyncController c;
        jd::MainWindow w(&c, true);
        w.setShareModel(m.get());
        const QString path = r.put("Memo.txt", "hello");
        w.shareFileChooser = [&](const QString &) { return path; };
        w.show();
        w.startShare();
        auto *page = pageOf(w);
        QVERIFY(page);
        QCOMPARE(w.screen()->currentPage(), QString("share"));
        QCOMPARE(page->step(), Step::Create);
        QCOMPARE(page->findChild<QLabel *>("createFileName")->text(), QString("Memo.txt"));
        // the model going away takes the page back to "not set up"
        w.setShareModel(nullptr);
        QVERIFY(label(*page, "notConnected")->isVisible());
        QCOMPARE(page->step(), Step::Idle);
    }
};

JD_TEST(SharePageTests);

#include "sharepage_test.moc"
