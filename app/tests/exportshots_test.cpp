#include "testmain.h"

#include "exportmodel.h"
#include "exportpage.h"
#include "historyrig.h"
#include "mainwindow.h"

#include "app/theme.h"

#include <QCheckBox>
#include <QDateEdit>
#include <QDir>
#include <QImage>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>
#include <QTest>
#include <QThread>

#include <atomic>

using namespace jdtest;
using namespace histrig;
using jd::ExportModel;
using jd::ExportPage;
using jd::ExportSummary;

// Pictures of the Export page for people to look at: runs only when JD_EXPORT_SHOT_DIR names a folder (applyUiTheme changes the whole
// program's style). Each is taken in the light and the dark theme, in the main window.
class ExportShotTests : public QObject {
    Q_OBJECT
    QString m_dir;
    int m_n = 0;
    QTemporaryDir m_tmp;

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
    static void click(QWidget &w, const char *name) { QTest::mouseClick(w.findChild<QPushButton *>(QLatin1String(name)), Qt::LeftButton); }

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_EXPORT_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_EXPORT_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }

    void screens()
    {
        const QString root = m_tmp.filePath("drive");
        Comp desk(root, "Desktop", m_tmp.filePath("bucket")), laptop(root, "Laptop", m_tmp.filePath("bucket"));
        const char *names[] = {"Finance/Budget 2027.xlsx", "Finance/Invoice 0412.pdf", "Letters/Zoning appeal.docx", "Trip photos/IMG_0412.jpg",
                               "Trip photos/IMG_0413.jpg", "Notes.txt", "Letters/Reply to the county clerk, with the signed exhibits attached, final.docx",
                               "Finance/Old budget.xlsx"};
        unsigned seed = 1;
        for (const char *f : names) put(desk, laptop, f, randomBytes(30000 + int(seed) * 4000, seed++));

        ExportModel::Options mo;
        mo.engine.filesPerRound = 1;
        mo.progressGapMs = 0;
        std::atomic<int> slow{0};
        mo.killAt = [&slow](const std::string &point, const std::string &) {
            if (point == "placed" && slow.load() > 0) QThread::msleep(unsigned(slow.load()));
            return false;
        };
        ExportModel m(desk.runner(), mo);
        const QString longDest = QStringLiteral("/home/alex/Documents/Exports/JeffDrive export of November 2026, kept for the audit, copy 2");

        auto window = [&](jd::SyncController &c) {
            auto w = std::make_unique<jd::MainWindow>(&c, true);
            w->setExportModel(&m);
            w->showPage("export");
            return w;
        };

        eachTheme("form-empty", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            auto w = window(c);
            QVERIFY(grab(*w, name, theme));
        });

        eachTheme("form-filled", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            auto w = window(c);
            auto *page = w->findChild<ExportPage *>();
            page->setToday(QDate(2026, 11, 30));
            page->findChild<QRadioButton *>("asOfDay")->click();
            page->findChild<QDateEdit *>("dayPicker")->setDate(QDate(2026, 11, 12));
            page->findChild<QCheckBox *>("onlyFolder")->click();
            page->chooseOnlyFolder = [&] { return desk.folder + "/Finance"; };
            click(*page, "onlyFolderChoose");
            page->chooseDestination = [&] { return longDest; };
            click(*page, "chooseDestination");
            QVERIFY(grab(*w, name, theme));
        });

        eachTheme("in-progress", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            auto w = window(c);
            auto *page = w->findChild<ExportPage *>();
            const QString dest = m_tmp.filePath(QString("progress%1").arg(theme));
            page->chooseDestination = [&] { return dest; };
            click(*page, "chooseDestination");
            slow = 400;
            click(*page, "exportButton");
            QTRY_VERIFY_WITH_TIMEOUT(page->findChild<QLabel *>("exportHeadline")->text().startsWith("3 of 8"), kWait);
            QVERIFY(grab(*w, name, theme));
            slow = 0;
            click(*page, "cancelExport");
            QTRY_VERIFY_WITH_TIMEOUT(!m.running(), kWait);
        });

        eachTheme("finished-clean", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            auto w = window(c);
            auto *page = w->findChild<ExportPage *>();
            const QString dest = m_tmp.filePath(QString("clean%1").arg(theme));
            page->chooseDestination = [&] { return dest; };
            click(*page, "chooseDestination");
            click(*page, "exportButton");
            QTRY_COMPARE_WITH_TIMEOUT(page->step(), ExportPage::Step::Finished, kWait);
            QVERIFY(grab(*w, name, theme));
        });

        eachTheme("finished-problems", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            auto w = window(c);
            auto *page = w->findChild<ExportPage *>();
            ExportSummary s;
            s.written = 1204;
            s.alreadyThere = 16;
            s.failed = 63;
            s.filesTotal = 1283;
            for (int i = 0; i < 50; ++i) {
                s.failedPaths << (i % 7 == 0 ? QStringLiteral("Trip photos/IMG_%1.jpg").arg(400 + i)
                                             : QStringLiteral("Letters/Zoning appeal, with the signed exhibits attached, final %1.docx").arg(i));
                s.failedReasons << (i % 3 == 0 ? QStringLiteral("a piece of the file could not be fetched") : QStringLiteral("the piece did not match its fingerprint"));
            }
            s.incomplete = true;
            s.incompleteReason = QStringLiteral("2 record objects of the drive could not be read, so files recorded after them are missing.");
            page->chooseDestination = [&] { return longDest; };
            click(*page, "chooseDestination");
            page->showSummary(s);
            QVERIFY(grab(*w, name, theme));
        });

        eachTheme("refused", [&](const QString &name, int theme) -> void {
            jd::SyncController c;
            c.setFolder(desk.folder);
            auto w = window(c);
            auto *page = w->findChild<ExportPage *>();
            const QString full = m_tmp.filePath(QString("full%1").arg(theme));
            writeFile(full + "/Taxes 2025.pdf", "mine");
            page->chooseDestination = [&] { return full; };
            click(*page, "chooseDestination");
            click(*page, "exportButton");
            QTRY_VERIFY_WITH_TIMEOUT(page->findChild<QLabel *>("destinationProblem")->isVisibleTo(page), kWait);
            QVERIFY(grab(*w, name, theme));
        });
    }
};

JD_TEST(ExportShotTests);
#include "exportshots_test.moc"
