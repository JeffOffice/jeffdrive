#include "testmain.h"

#include "driveconfig.h"
#include "runnerbridge.h"
#include "statusmodel.h"
#include "synccontroller.h"
#include "teststore.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using jd::SyncController;
using namespace jdtest;

namespace {
// One computer of a drive that lives in a folder on disk (the engine's own "file://" store), with its own state.
struct Computer {
    SyncController controller;
    std::unique_ptr<jd::RunnerBridge> bridge;
    QString folder;
    std::vector<S> states;
    bool sawUpload = false, sawDownload = false;

    Computer(const QString &root, const QString &name, const QString &bucket) : folder(root + "/" + name + "/folder")
    {
        QDir().mkpath(folder);
        jd::DriveConfig cfg;
        cfg.folder = folder;
        cfg.endpoint = "file://" + bucket;
        cfg.accessKey = "TESTACCESSKEY";
        cfg.secretKey = "TESTSECRETKEY";
        cfg.computerName = name;
        QObject::connect(&controller, &SyncController::changed, &controller, [this] {
            const jd::SyncStatus &s = controller.status();
            if (states.empty() || states.back() != s.state) states.push_back(s.state);
            if (s.state == S::Syncing && s.uploading) sawUpload = true;
            if (s.state == S::Syncing && !s.uploading) sawDownload = true;
        });
        bridge = jd::RunnerBridge::open(&controller, cfg, root + "/" + name + "/state");
        bridge->start();
    }
    bool recentHas(const QString &rel) const
    {
        for (const jd::RecentEntry &e : controller.status().recent)
            if (e.path == rel) return true;
        return false;
    }
    jd::StatusView view() const { return jd::StatusModel::view(controller.status(), controller.now(), folder, QLocale(QLocale::English, QLocale::UnitedStates)); }
    bool saw(S first, S then) const
    {
        const auto a = std::find(states.begin(), states.end(), first);
        return a != states.end() && std::find(a, states.end(), then) != states.end();
    }
};
}

class StatusRealTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void anUploadAndADownloadOverAnOnDiskStoreShowSyncingThenUpToDateAndRecent()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString bucket = dir.filePath("bucket");
        QVERIFY(QDir().mkpath(bucket));
        Computer a(dir.path(), "Desk", bucket);
        QTRY_VERIFY_WITH_TIMEOUT(a.controller.status().state == S::UpToDate, kWait);
        writeFile(nameOf(a.folder, "Budget 2026.xlsx"), randomBytes(200000, 1));
        writeFile(nameOf(a.folder, "Trip photos/IMG_0412.jpg"), randomBytes(300000, 2));
        QTRY_VERIFY_WITH_TIMEOUT(a.recentHas("Budget 2026.xlsx") && a.recentHas("Trip photos/IMG_0412.jpg") && a.controller.status().state == S::UpToDate, kWait);
        QVERIFY(a.saw(S::Syncing, S::UpToDate));
        QVERIFY(a.sawUpload);
        jd::StatusView v = a.view();
        QCOMPARE(v.headline, QString("Everything is up to date"));
        QVERIFY2(!v.recent.empty(), "Recent has the files");
        bool found = false;
        for (const jd::RecentRow &r : v.recent)
            if (r.name == "Budget 2026.xlsx") {
                found = true;
                QCOMPARE(r.what, QString("Added here"));
                QCOMPARE(r.path, a.folder + "/Budget 2026.xlsx");
            }
        QVERIFY(found);
        QVERIFY(v.problems.empty());
        QVERIFY(a.controller.status().lastChecked.isValid());

        // the second computer fetches them
        Computer b(dir.path(), "Laptop", bucket);
        QTRY_VERIFY_WITH_TIMEOUT(b.recentHas("Budget 2026.xlsx") && b.recentHas("Trip photos/IMG_0412.jpg") && b.controller.status().state == S::UpToDate, kWait);
        QVERIFY(b.saw(S::Syncing, S::UpToDate));
        QVERIFY(b.sawDownload);
        QFile f(nameOf(b.folder, "Trip photos/IMG_0412.jpg"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), randomBytes(300000, 2));
        v = b.view();
        bool seen = false;
        for (const jd::RecentRow &r : v.recent)
            if (r.name == "Budget 2026.xlsx") {
                seen = true;
                QCOMPARE(r.what, QString("Added on Desk"));
            }
        QVERIFY(seen);
        a.bridge->quit();
        b.bridge->quit();
    }
};

JD_TEST(StatusRealTests);
#include "statusreal_test.moc"
