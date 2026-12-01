#include "testmain.h"

#include "historyrig.h"
#include "historyscreens.h"
#include "mainwindow.h"

#include "app/theme.h"

#include <QDir>
#include <QImage>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QTableView>
#include <QPushButton>
#include <QTest>
#include <QSignalSpy>
#include <QThread>

#include <atomic>

using namespace jdtest;
using namespace histrig;
using jd::DayPreview;
using jd::HistoryModel;

// Pictures of the three history screens for people to look at: runs only when JD_HISTORY_SHOT_DIR names a folder (applyUiTheme changes
// the whole program's style). Each is taken in the light and the dark theme, in the main window, from a real drive in a folder.
class HistoryShotTests : public QObject {
    Q_OBJECT
    QString m_dir;
    int m_n = 0;
    QTemporaryDir m_tmp;
    int m_drive = 0;

    HistoryModel::Options options(int pageSize = 50) const
    {
        HistoryModel::Options o = opts(pageSize);
        o.now = [] { return QDateTime::currentDateTime(); };
        o.zone = QTimeZone::LocalTime;
        return o;
    }
    bool grab(jd::MainWindow &w, const QString &name, int theme)
    {
        w.resize(960, 680);
        w.show();
        if (!QTest::qWaitForWindowExposed(&w)) return false;
        QCoreApplication::processEvents();
        return w.grab().save(QStringLiteral("%1/%2-%3-%4.png").arg(m_dir).arg(m_n, 2, 10, QLatin1Char('0')).arg(name, theme == 1 ? "light" : "dark"));
    }
    template <class F> void eachTheme(const QString &name, F &&build)
    {
        ++m_n;
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            build(name, theme);
            if (QTest::currentTestFailed()) return;
        }
    }

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_HISTORY_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_HISTORY_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }

    void screens()
    {
        const QString root = m_tmp.filePath("drive");
        // (the drive's own clock, set back for the four versions so that the list shows four different times; it never goes backward)
        std::atomic<qint64> ago{0};
        Comp desk(root, "Desktop", m_tmp.filePath("bucket"), false), laptop(root, "Laptop", m_tmp.filePath("bucket"), false);
        for (Comp *c : {&desk, &laptop}) {
            c->runner()->device().hooks.clock = [&ago] { return QDateTime::currentMSecsSinceEpoch() - ago.load(); };
            c->bridge->start();
        }
        constexpr qint64 kHour = 3600 * 1000, kDay = 24 * kHour;
        // a file with four versions, written from both computers; and files that were deleted from several folders
        ago = 9 * kDay + 3 * kHour;
        put(desk, laptop, "Finance/Budget 2027.xlsx", randomBytes(371 * 1024, 1));
        ago = 4 * kDay + 5 * kHour;
        put(laptop, desk, "Finance/Budget 2027.xlsx", randomBytes(388 * 1024, 2));
        ago = 1 * kDay + 2 * kHour;
        put(desk, laptop, "Finance/Budget 2027.xlsx", randomBytes(409 * 1024, 3));
        ago = 40 * 60 * 1000;
        put(laptop, desk, "Finance/Budget 2027.xlsx", randomBytes(412 * 1024, 4));
        ago = 0;
        const char *gone_[] = {"Finance/Old budget.xlsx", "Finance/Invoice 0412.pdf", "Letters/Zoning appeal.docx", "Trip photos/IMG_0412.jpg", "Notes.txt"};
        int seed = 10;
        for (const char *f : gone_) put(desk, laptop, f, randomBytes(20000 + seed * 3000, unsigned(++seed)));
        put(desk, laptop, "A very long file name that goes on and on, with the date, the client, and the matter number 2026-11-30 final v7.docx", randomBytes(5000, 99));
        put(laptop, desk, "Trip photos/IMG_0413.jpg", randomBytes(900 * 1024, 77));
        for (const char *f : gone_) gone(desk, laptop, f);
        gone(desk, laptop, "A very long file name that goes on and on, with the date, the client, and the matter number 2026-11-30 final v7.docx");
        gone(laptop, desk, "Trip photos/IMG_0413.jpg");

        HistoryModel m(desk.runner(), options());
        const QString budget = desk.file("Finance/Budget 2027.xlsx");

        eachTheme("version-history", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&m);
            w.showVersionHistory(budget);
            auto *page = w.findChild<jd::VersionHistoryPage *>();
            auto *t = page->findChild<QTableView *>("versionList");
            QTRY_COMPARE_WITH_TIMEOUT(t->model()->rowCount(), 4, kWait);
            t->selectRow(1);
            QVERIFY(grab(w, name, theme));
        });

        eachTheme("deleted-files", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&m);
            w.showPage("deleted");
            auto *page = w.findChild<jd::DeletedFilesPage *>();
            auto *t = page->findChild<QTableView *>("deletedList");
            QTRY_COMPARE_WITH_TIMEOUT(t->model()->rowCount(), 7, kWait);
            t->selectRow(2);
            QVERIFY(grab(w, name, theme));
        });

        eachTheme("day-picker", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&m);
            w.showPage("restore");
            QVERIFY(grab(w, name, theme));
        });

        eachTheme("confirm-with-bold-line", [&](const QString &name, int theme) -> void {
            HistoryModel none(nullptr, options());
            jd::SyncController c;
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&none);
            w.showPage("restore");
            DayPreview p;
            p.valid = true;
            p.momentText = QStringLiteral("November 26 at 11:59 PM");
            p.goBackFiles = 1204;
            p.bringBackFiles = 37;
            p.newerFiles = 12;
            p.downloadBytes = 412 * 1024 * 1024;
            p.canApply = true;
            p.explanation = HistoryModel::previewLines(p, 1204, 37, 12, 0, 0, true, us());
            for (const jd::PreviewLine &l : p.explanation) p.lines << l.text;
            w.findChild<jd::RestoreDayPage *>()->showPreview(p);
            QVERIFY(grab(w, name, theme));
        });

        eachTheme("confirm-nothing-changes", [&](const QString &name, int theme) -> void {
            HistoryModel none(nullptr, options());
            jd::SyncController c;
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&none);
            w.showPage("restore");
            DayPreview p;
            p.valid = true;
            p.momentText = QStringLiteral("November 26 at 11:59 PM");
            p.nothingToDo = true;
            p.explanation = HistoryModel::previewLines(p, 0, 0, 0, 0, 0, true, us());
            for (const jd::PreviewLine &l : p.explanation) p.lines << l.text;
            w.findChild<jd::RestoreDayPage *>()->showPreview(p);
            QVERIFY(grab(w, name, theme));
        });

        // A real restore of a day, slowed so that it can be seen part way, then done.
        ++m_n;
        const int progressNumber = m_n;
        ++m_n;
        const int finishedNumber = m_n;
        m_n = progressNumber - 1;
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            const QString tag = QString::number(theme);
            Comp d2(m_tmp.filePath("drive2-" + tag), "Desktop", m_tmp.filePath("bucket2-" + tag)), l2(m_tmp.filePath("drive2-" + tag), "Laptop", m_tmp.filePath("bucket2-" + tag));
            for (int i = 1; i <= 6; ++i) put(d2, l2, QString("Trip photos/IMG_04%1.jpg").arg(i, 2, 10, QLatin1Char('0')), randomBytes(60000, unsigned(i)));
            QThread::msleep(700);
            const QDateTime then = QDateTime::currentDateTimeUtc().addMSecs(-300);
            for (int i = 1; i <= 6; ++i) put(l2, d2, QString("Trip photos/IMG_04%1.jpg").arg(i, 2, 10, QLatin1Char('0')), randomBytes(70000, unsigned(i + 50)));
            HistoryModel m2(d2.runner(), options());
            QSignalSpy ready(&m2, &HistoryModel::previewReady);
            QVERIFY(m2.previewDay(then).ok);
            QTRY_VERIFY_WITH_TIMEOUT(ready.count() == 1, kWait);
            const DayPreview plan = qvariant_cast<DayPreview>(ready.takeFirst().at(0));
            QVERIFY(plan.canApply);
            jd::SyncController c;
            c.setFolder(d2.folder);
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&m2);
            w.showPage("restore");
            auto *page = w.findChild<jd::RestoreDayPage *>();
            page->showPreview(plan);
            d2.getDelay->store(250);
            QTest::mouseClick(page->findChild<QPushButton *>("restoreDay"), Qt::LeftButton);
            QTRY_VERIFY_WITH_TIMEOUT(page->restoreStatus()->findChild<QLabel *>("restoreCurrent")->isVisibleTo(page), kWait);
            m_n = progressNumber;
            QVERIFY(grab(w, "restore-in-progress", theme));
            d2.getDelay->store(0);
            QTRY_COMPARE_WITH_TIMEOUT(page->step(), jd::RestoreDayPage::Step::Finished, kWait);
            m_n = finishedNumber;
            QVERIFY(grab(w, "restore-finished", theme));
        }

        // The question Restore All Deleted Files asks (a window of its own, drawn over the page here).
        eachTheme("restore-all-confirm", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            jd::MainWindow w(&c, true);
            w.setHistoryModel(&m);
            w.showPage("deleted");
            auto *page = w.findChild<jd::DeletedFilesPage *>();
            auto *t = page->findChild<QTableView *>("deletedList");
            w.resize(960, 680);
            w.show();
            QVERIFY(QTest::qWaitForWindowExposed(&w));
            QTRY_COMPARE_WITH_TIMEOUT(t->model()->rowCount(), 7, kWait);
            QTRY_VERIFY(page->findChild<QPushButton *>("restoreFolder")->isEnabled());
            QTest::mouseClick(page->findChild<QPushButton *>("restoreFolder"), Qt::LeftButton);
            auto *box = page->findChild<QMessageBox *>("confirmRestoreAll");
            QVERIFY(box && box->isVisible());
            QCoreApplication::processEvents();
            QImage shot = w.grab().toImage();
            const QImage boxShot = box->grab().toImage();
            QPainter p(&shot);
            p.fillRect(shot.rect(), QColor(0, 0, 0, 90));
            p.drawImage((shot.width() - boxShot.width()) / 2, (shot.height() - boxShot.height()) / 2, boxShot);
            p.end();
            QVERIFY(shot.save(QStringLiteral("%1/%2-%3-%4.png").arg(m_dir).arg(m_n, 2, 10, QLatin1Char('0')).arg(name, theme == 1 ? "light" : "dark")));
            box->button(QMessageBox::Cancel)->click();
        });
    }
};

JD_TEST(HistoryShotTests);
#include "historyshots_test.moc"
