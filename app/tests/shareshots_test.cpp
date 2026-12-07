// Pictures of the Share Links page for people to look at: runs only when JD_SHARE_SHOT_DIR names a folder (applyUiTheme changes the
// whole program's style). Light, and the list and the panel in dark, in the main window.
#include "testmain.h"

#include "fakehttp.h"
#include "mainwindow.h"
#include "s3store.h"
#include "sharemodel.h"
#include "sharepage.h"
#include "synccontroller.h"
#include "traymenu.h"

#include "app/theme.h"

#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <thread>

using jd::ShareModel;
using jd::SharePage;

namespace {
constexpr int64_t kNow = 1369353600;
constexpr int kWait = 30000;

struct ShotRig {
    QTemporaryDir dir;
    QString folder;
    jdtest::FakeS3 fake;
    ShotRig()
    {
        folder = dir.filePath("JeffDrive");
        QDir().mkpath(folder + "/Letters");
    }
    QString put(const QString &rel, qint64 size)
    {
        const QString p = folder + "/" + rel;
        QDir().mkpath(QFileInfo(p).absolutePath());
        QFile f(p);
        if (f.open(QIODevice::WriteOnly)) f.write(QByteArray(int(size), 'q'));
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
        o.now = [] { return kNow; };
        o.progressGapMs = 0;
        o.firstSweepMs = 3600 * 1000;
        o.tickMs = 3600 * 1000;
        o.locale = QLocale::c();
        return o;
    }
    void putShare(int64_t expiry, const QString &name, int n)
    {
        fake.putObject(QString("shared/%1-%2/%3").arg(expiry, 10, 10, QLatin1Char('0')).arg(n, 32, 10, QLatin1Char('0')).arg(name).toStdString(), jd::Bytes{'x'});
    }
};

SharePage *pageOf(QWidget &w)
{
    for (SharePage *p : w.findChildren<SharePage *>())
        if (p->isVisibleTo(&w)) return p;
    return nullptr;
}
}   // namespace

class ShareShotTests : public QObject {
    Q_OBJECT
    QString m_dir;

    static bool grab(jd::MainWindow &w, const QString &path)
    {
        w.resize(960, 700);
        w.show();
        if (!QTest::qWaitForWindowExposed(&w)) return false;
        QCoreApplication::processEvents();
        return w.grab().save(path);
    }
    QString out(int n, const char *name, int theme) const { return QStringLiteral("%1/share-%2-%3-%4.png").arg(m_dir).arg(n, 2, 10, QLatin1Char('0')).arg(name, theme == 1 ? "light" : "dark"); }

private Q_SLOTS:
    void initTestCase()
    {
        m_dir = qEnvironmentVariable("JD_SHARE_SHOT_DIR");
        if (m_dir.isEmpty()) QSKIP("JD_SHARE_SHOT_DIR is not set");
        QVERIFY(QDir().mkpath(m_dir));
        qRegisterMetaType<jd::ShareReady>();
        qRegisterMetaType<jd::ShareProblem>();
        qRegisterMetaType<jd::ShareProgress>();
    }
    void cleanupTestCase()
    {
        if (!m_dir.isEmpty()) jp::applyUiTheme(1);
    }

    void screens()
    {
        for (const int theme : {1, 2}) {
            jp::applyUiTheme(theme);
            ShotRig r;
            jd::SyncController c;
            c.setFolder(r.folder);
            jd::MainWindow w(&c, true);
            QString chosen;
            w.shareFileChooser = [&](const QString &) { return chosen; };
            auto m = std::make_unique<ShareModel>(r.opts());
            w.setShareModel(m.get());
            w.show();
            w.showPage("share");
            QTRY_VERIFY_WITH_TIMEOUT(m->loaded() && !m->loading(), kWait);
            auto *page = pageOf(w);
            QVERIFY(page);
            if (theme == 1) {
                QVERIFY(grab(w, out(1, "empty", theme)));
                // the panel
                chosen = r.put("Letters/Zoning appeal.docx", 4000);
                w.startShare();
                QVERIFY(grab(w, out(2, "create", theme)));
                // a refusal
                chosen = r.dir.filePath("Elsewhere.txt");
                QFile f(chosen);
                QVERIFY(f.open(QIODevice::WriteOnly));
                f.write("x");
                f.close();
                w.startShare();
                page = pageOf(w);
                QTest::mouseClick(page->findChild<QPushButton *>("createLink"), Qt::LeftButton);
                QVERIFY(grab(w, out(6, "problem", theme)));
                // upload in progress
                chosen = r.put("Letters/Board packet, final scan.pdf", 12 << 20);
                std::atomic<bool> held{false}, release{false};
                r.fake.setIntercept([&](const jd::HttpRequest &req) -> std::optional<jd::HttpResult> {
                    if (req.url.find("partNumber=") != std::string::npos && !held.exchange(true)) {
                        for (int i = 0; i < 3000 && !release; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    return std::nullopt;
                });
                w.startShare();
                page = pageOf(w);
                QTest::mouseClick(page->findChild<QPushButton *>("createLink"), Qt::LeftButton);
                QTRY_VERIFY_WITH_TIMEOUT(held.load(), kWait);
                Q_EMIT m->shareProgress(jd::ShareProgress{5 << 20, 12 << 20});
                QVERIFY(grab(w, out(3, "uploading", theme)));
                release = true;
                QTRY_COMPARE_WITH_TIMEOUT(page->step(), SharePage::Step::Ready, kWait);
                QVERIFY(grab(w, out(4, "link-ready", theme)));
            }
            // the list: three links, one of them expired
            ShotRig r2;
            r2.putShare(kNow - 7200, "Budget 2027.xlsx", 1);
            r2.putShare(kNow + 3 * 3600, "Zoning appeal.docx", 2);
            r2.putShare(kNow + 2 * 86400, "Reply to the county clerk, with the signed exhibits attached, final.docx", 3);
            r2.fake.putObject("shared/not-a-share", jd::Bytes{'x'});
            jd::SyncController c2;
            c2.setFolder(r2.folder);
            jd::MainWindow w2(&c2, true);
            auto m2 = std::make_unique<ShareModel>(r2.opts());
            w2.setShareModel(m2.get());
            w2.show();
            w2.showPage("share");
            QTRY_VERIFY_WITH_TIMEOUT(m2->loaded() && !m2->loading() && m2->rowCount() == 3, kWait);
            QVERIFY(grab(w2, out(5, "list", theme)));
            if (theme == 2) {
                QString chosen2 = r2.put("Notes.txt", 100);
                w2.shareFileChooser = [&](const QString &) { return chosen2; };
                w2.startShare();
                QVERIFY(grab(w2, out(2, "create", theme)));
            }
            if (theme == 1) {
                jd::SyncController c3;
                jd::SyncStatus s;
                s.setUp = true;
                s.state = jd::SyncStatus::State::UpToDate;
                s.fileCount = 12480;
                c3.setFolder(r2.folder);
                jd::TrayMenu tray(&c3);
                c3.setStatus(s);
                QMenu *menu = tray.menu();
                menu->show();
                QTest::qWaitForWindowExposed(menu);
                QVERIFY(menu->grab().save(out(7, "tray-menu", theme)));
                menu->hide();
            }
        }
    }
};

JD_TEST(ShareShotTests);

#include "shareshots_test.moc"
