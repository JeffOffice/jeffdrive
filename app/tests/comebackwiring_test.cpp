#include "testmain.h"

#include "comebackmodel.h"
#include "drivekey.h"
#include "pack.h"
#include "statusmodel.h"
#include "teststore.h"

#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <mutex>

using jd::IssueKind;
using namespace jdtest;

namespace {

// A computer of the drive: its folder and its records, over the shared bucket.
struct Comp {
    QString folder, state;
    jdtest::MemStore &bucket;
    std::shared_ptr<Flags> flags = std::make_shared<Flags>();
    jd::SyncController controller{[] { return QDateTime::currentDateTime(); }};
    std::unique_ptr<jd::RunnerBridge> bridge;
    Comp(const QString &root, const QString &name, jdtest::MemStore &b) : folder(root + "/" + name), state(root + "/" + name + "-state"), bucket(b) { QDir().mkpath(folder); }
    void start(std::function<bool(const std::filesystem::path &)> trash = nullptr)
    {
        jd::RunnerBridge::Setup setup;
        setup.store = std::make_unique<TestStore>(bucket, flags);
        setup.folder = folder;
        setup.stateFolder = state;
        setup.computerName = QFileInfo(folder).fileName();
        setup.trash = std::move(trash);
        setup.runner.settleMs = 50;
        setup.runner.backoffStartMs = 50;
        setup.runner.backoffMaxMs = 200;
        bridge = std::make_unique<jd::RunnerBridge>(&controller, std::move(setup));
        bridge->start();
    }
    QString file(const QString &rel) const { return folder + "/" + rel; }
    bool has(const QString &rel) const { return QFileInfo::exists(file(rel)); }
    bool upToDate() const { return controller.status().state == S::UpToDate; }
    bool card(IssueKind k) const
    {
        for (const jd::Issue &i : controller.status().issues)
            if (i.kind == k) return true;
        return false;
    }
};

// The trash of these tests: moves the file into a folder beside the computers, and says what it was asked.
struct FakeTrash {
    QString dir;
    bool refuse = false;
    std::mutex m;
    QStringList asked;
    std::function<bool(const std::filesystem::path &)> fn()
    {
        return [this](const std::filesystem::path &p) {
            const QString from = QString::fromStdString(p.u8string());
            std::lock_guard<std::mutex> lock(m);
            asked << from;
            if (refuse) return false;
            QDir().mkpath(dir);
            return QFile::rename(from, dir + "/" + QString::number(asked.size()) + "-" + QFileInfo(from).fileName());
        };
    }
};

size_t bytesIn(jdtest::MemStore &bucket)
{
    size_t n = 0;
    for (const auto &kv : bucket.objects) n += kv.second.size() + 1;
    return n;
}

size_t packsIn(jdtest::MemStore &bucket)
{
    size_t n = 0;
    for (const auto &kv : bucket.objects) n += kv.first.rfind(jd::kPackPrefix, 0) == 0;
    return n;
}

// The computer "Desk" had f1.txt and lost its records (the snapshot); the drive deleted it meanwhile and the bytes are gone from the bucket.
// `desk` is started with `trash` at the end, and waits for the engine to ask.
struct Comeback {
    QTemporaryDir dir;
    jdtest::MemStore bucket;
    Comp desk{dir.path(), "Desk", bucket};
    Comp other{dir.path(), "Other", bucket};
    FakeTrash trash;
    bool ok = false;
    // `two`: a second file, f2.txt, made after the first was settled (so the drive holds it in a pack of its own).
    explicit Comeback(bool startDesk = true, bool two = false) { build(startDesk, two); }
    void build(bool startDesk, bool two)
    {
        trash.dir = dir.path() + "/trash";
        jd::createUnencryptedDrive(bucket);
        desk.start();
        other.start();
        writeFile(other.file("keep.txt"), randomBytes(20, 2020));   // (a folder that is emptied is held, and asks its own question)
        writeFile(other.file("f1.txt"), randomBytes(10, 1010));
        QTRY_VERIFY_WITH_TIMEOUT(desk.has("f1.txt") && desk.has("keep.txt"), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(desk.upToDate() && other.upToDate(), kWait);
        if (two) {
            writeFile(other.file("f2.txt"), randomBytes(10, 3030));
            QTRY_VERIFY_WITH_TIMEOUT(desk.has("f2.txt"), kWait);
            QTRY_VERIFY_WITH_TIMEOUT(desk.upToDate() && other.upToDate(), kWait);
        }
        desk.bridge->quit();
        desk.bridge.reset();
        QTest::qWait(1500);   // (the other computer has settled)
        QTRY_VERIFY_WITH_TIMEOUT(other.upToDate(), kWait);
        const size_t before = bytesIn(bucket);
        if (two) QVERIFY(QFile::remove(other.file("f2.txt")));
        QVERIFY(QFile::remove(other.file("f1.txt")));   // (Desk pulled the file Other made: the drive's record of it is Other's)
        QTRY_VERIFY_WITH_TIMEOUT(bytesIn(bucket) != before, kWait);   // (the delete is written)
        QTRY_VERIFY_WITH_TIMEOUT(other.upToDate(), kWait);
        for (auto it = bucket.objects.begin(); it != bucket.objects.end();) it = it->first.rfind(jd::kPackPrefix, 0) == 0 ? bucket.objects.erase(it) : std::next(it);
        QVERIFY(QFile::remove(desk.state + "/snapshot"));
        if (startDesk) desk.start(trash.fn());
        ok = true;
    }
};

} // namespace

class ComebackWiringTests : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theBridgeGivesTheEngineTheTrashFunctionItWasGiven()
    {
        Comeback c(false);
        QVERIFY(c.ok);
        c.desk.start(c.trash.fn());
        QVERIFY(bool(c.desk.bridge->runner().device().trashFunction));
        QVERIFY(!c.desk.bridge->runner().device().trashFunction("/no/such/file"));   // (it is the fake: it asked, and the file was not there)
        QCOMPARE(c.trash.asked, QStringList({"/no/such/file"}));
    }
    void aWaitingFileReachesTheModelAndStatusAndStaysWhereItIs()
    {
        Comeback c;
        QVERIFY(c.ok);
        jd::ComebackModel *m = c.desk.bridge->comeback();
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt"}), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(c.desk.card(IssueKind::AwaitingChoice), kWait);
        const size_t objects = c.bucket.objects.size();
        QTest::qWait(300);   // (more walks: nothing is sent, nothing removed)
        QCOMPARE(c.bucket.objects.size(), objects);
        QVERIFY(c.desk.has("f1.txt"));
        QCOMPARE(packsIn(c.bucket), size_t(0));
    }
    void deleteHereMovesTheFileThroughTheTrashFunctionAndTheDriveStaysAsItWas()
    {
        Comeback c;
        QVERIFY(c.ok);
        jd::ComebackModel *m = c.desk.bridge->comeback();
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt"}), kWait);
        const size_t objects = c.bucket.objects.size();
        QSignalSpy answered(m, &jd::ComebackModel::answered);
        m->deleteHere();
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(m->awaiting().isEmpty(), kWait);
        QCOMPARE(c.trash.asked, QStringList({c.desk.file("f1.txt")}));
        QVERIFY(!c.desk.has("f1.txt"));
        QVERIFY(QFileInfo::exists(c.trash.dir + "/1-f1.txt"));   // (moved, not deleted)
        QVERIFY(m->failures().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!c.desk.card(IssueKind::AwaitingChoice), kWait);
        QTest::qWait(300);
        QCOMPARE(c.bucket.objects.size(), objects);
        QVERIFY(!c.other.has("f1.txt"));
    }
    void keepAsCopiesPutsTheFileInTheDriveAsAKeptCopyAndStatusSaysSo()
    {
        Comeback c;
        QVERIFY(c.ok);
        jd::ComebackModel *m = c.desk.bridge->comeback();
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt"}), kWait);
        QSignalSpy answered(m, &jd::ComebackModel::answered);
        m->keepAsCopies();
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(m->awaiting().isEmpty(), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(c.other.has("f1 (kept copy 1).txt"), kWait);
        QCOMPARE(QFile(c.other.file("f1 (kept copy 1).txt")).size(), qint64(10));
        QVERIFY(c.trash.asked.isEmpty());
        QVERIFY(!c.other.has("f1.txt"));
        QTRY_VERIFY_WITH_TIMEOUT(c.desk.card(IssueKind::KeptCopy), kWait);
    }
    void keepAsCopiesWhenTheBucketCannotVouchForOneFileReportsThatOneAndKeepsTheOther()
    {
        Comeback c(true, true);
        QVERIFY(c.ok);
        jd::ComebackModel *m = c.desk.bridge->comeback();
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt", "f2.txt"}), kWait);
        c.desk.flags->existsFailures = 1;   // (the first file's pack cannot be asked about; the second's can)
        QSignalSpy answered(m, &jd::ComebackModel::answered);
        m->keepAsCopies();
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWait);
        const jd::ChoiceAnswer a = answered.first().first().value<jd::ChoiceAnswer>();
        QCOMPARE(a.done, QStringList({"f2.txt"}));   // (not "the first one": the one that was taken)
        QCOMPARE(a.failed.size(), 1);
        QCOMPARE(a.failed.first().path, QString("f1.txt"));
        QVERIFY(!a.failed.first().sentence.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt"}), kWait);
        QCOMPARE(m->failures().size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(c.desk.card(IssueKind::ChoiceFailed) && c.desk.card(IssueKind::AwaitingChoice), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(c.other.has("f2 (kept copy 1).txt"), kWait);
        QVERIFY(c.desk.has("f1.txt"));
        QVERIFY(!c.other.has("f1 (kept copy 1).txt"));
    }
    void keepAsCopiesWhileSyncingIsPausedUploadsNothingUntilItIsResumed()
    {
        Comeback c;
        QVERIFY(c.ok);
        jd::ComebackModel *m = c.desk.bridge->comeback();
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt"}), kWait);
        c.desk.bridge->runner().pause();
        QTRY_VERIFY_WITH_TIMEOUT(c.desk.controller.status().state == S::Paused, kWait);
        const size_t objects = c.bucket.objects.size();
        QSignalSpy answered(m, &jd::ComebackModel::answered);
        m->keepAsCopies();
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWait);
        QTRY_VERIFY_WITH_TIMEOUT(m->awaiting().isEmpty(), kWait);
        QTest::qWait(500);
        QCOMPARE(packsIn(c.bucket), size_t(0));   // (the person paused: nothing is sent)
        QCOMPARE(c.bucket.objects.size(), objects);
        QVERIFY(!c.other.has("f1 (kept copy 1).txt"));
        c.desk.bridge->runner().resume();   // (the runner's own publish after the resume sends the copy)
        QTRY_VERIFY_WITH_TIMEOUT(c.other.has("f1 (kept copy 1).txt"), kWait);
        QVERIFY(packsIn(c.bucket) > 0);
    }
    void aFileTheSystemWillNotTrashStaysAndStatusSaysWhy()
    {
        Comeback c;
        QVERIFY(c.ok);
        c.trash.refuse = true;
        jd::ComebackModel *m = c.desk.bridge->comeback();
        QTRY_COMPARE_WITH_TIMEOUT(m->awaiting(), QStringList({"f1.txt"}), kWait);
        QSignalSpy answered(m, &jd::ComebackModel::answered);
        m->deleteHere();
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWait);
        QCOMPARE(m->failures().size(), 1);
        QCOMPARE(m->failures().first().path, QString("f1.txt"));
        QVERIFY(!m->failures().first().sentence.isEmpty());
        QVERIFY(c.desk.has("f1.txt"));
        QCOMPARE(m->awaiting(), QStringList({"f1.txt"}));
        QTRY_VERIFY_WITH_TIMEOUT(c.desk.card(IssueKind::ChoiceFailed) && c.desk.card(IssueKind::AwaitingChoice), kWait);
    }
    void theRealTrashFunctionMovesAFileAndLeavesOneItCannotMove()
    {
        QTemporaryDir home;
        QVERIFY(home.isValid());
        QVERIFY(QDir().mkpath(home.filePath("data/Trash/files")));
        QVERIFY(QDir().mkpath(home.filePath("data/Trash/info")));
        const QByteArray was = qgetenv("XDG_DATA_HOME");
        qputenv("XDG_DATA_HOME", home.filePath("data").toUtf8());   // (the Trash of this test: nothing of the person's)
        const QString f = home.filePath("a.txt");
        writeFile(f, "x");
        const bool moved = jd::moveFileToTrash(std::filesystem::u8path(f.toStdString()));
        const bool missing = jd::moveFileToTrash(std::filesystem::u8path(home.filePath("missing.txt").toStdString()));
        if (was.isNull()) qunsetenv("XDG_DATA_HOME");
        else qputenv("XDG_DATA_HOME", was);
        if (!moved) QSKIP("this system would not make a Trash for the test folder");
        QVERIFY(!QFileInfo::exists(f));
        QVERIFY(!missing);
    }
};

JD_TEST(ComebackWiringTests);

#include "comebackwiring_test.moc"
