#include "testmain.h"

#include "driveconfig.h"
#include "drivestore.h"
#include "folderstore.h"
#include "policy.h"
#include "historymodel.h"
#include "runnerbridge.h"
#include "synccontroller.h"
#include "teststore.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <stdexcept>

#include <algorithm>
#include <atomic>
#include <chrono>

using jd::HistoryModel;
using jd::RestoreReport;
using jd::SyncController;
using namespace jdtest;

namespace {

// The engine's on-disk store, with every download slowed on request (so a restore stays "running" long enough to be seen).
class SlowGets : public jd::ObjectStore {
public:
    SlowGets(std::unique_ptr<jd::ObjectStore> inner, std::shared_ptr<std::atomic<int>> delay) : inner_(std::move(inner)), delay_(std::move(delay)) {}
    jd::Status put(const std::string &k, const jd::Bytes &d) override { return inner_->put(k, d); }
    jd::Status putIfAbsent(const std::string &k, const jd::Bytes &d) override { return inner_->putIfAbsent(k, d); }
    jd::Result<jd::Bytes> get(const std::string &k) override { slow(); return inner_->get(k); }
    jd::Result<jd::Bytes> getRange(const std::string &k, uint64_t o, uint64_t l) override { slow(); return inner_->getRange(k, o, l); }
    jd::Result<jd::Tail> getTail(const std::string &k, uint64_t l) override { return inner_->getTail(k, l); }
    jd::Result<bool> exists(const std::string &k) override { return inner_->exists(k); }
    jd::Result<std::vector<std::string>> list(const std::string &p, const std::string &a, size_t n) override { return inner_->list(p, a, n); }
    jd::Result<std::vector<std::string>> listFolders(const std::string &p, size_t n) override { return inner_->listFolders(p, n); }
    jd::Status remove(const std::string &k) override { return inner_->remove(k); }

private:
    void slow() const
    {
        if (const int ms = *delay_) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }
    std::unique_ptr<jd::ObjectStore> inner_;
    std::shared_ptr<std::atomic<int>> delay_;
};

// The runner's clock, run fast (polls every 30 s become one every 0.6 s), so two computers see each other's changes at once.
class FastClock : public jd::RunnerClock {
public:
    static constexpr int64_t kScale = 50;
    int64_t nowMs() override { return realMs() * kScale; }
    void waitUntil(int64_t deadlineMs, jd::FolderWatcher &watcher) override
    {
        const int64_t rem = deadlineMs - nowMs();
        if (rem <= 0) return;
        watcher.wait(std::min<int64_t>(std::max<int64_t>(rem / kScale, 1), 3600 * 1000));
    }
    void kick(jd::FolderWatcher &watcher) override { watcher.wake(); }

private:
    static int64_t realMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
};

// One computer of a drive that lives in a folder on disk, with its own state, run by a real runner.
struct Comp {
    SyncController controller;
    std::shared_ptr<std::atomic<int>> getDelay = std::make_shared<std::atomic<int>>(0);
    std::unique_ptr<jd::RunnerBridge> bridge;
    QString folder;
    QString bucket, name;

    Comp(const QString &root, const QString &name, const QString &bucket, bool start = true, int64_t settleMs = 2000) : folder(root + "/" + name + "/folder"), bucket(bucket), name(name)
    {
        QDir().mkpath(folder);
        jd::DriveConfig cfg;
        cfg.folder = folder;
        cfg.endpoint = "file://" + bucket;
        cfg.accessKey = "TESTACCESSKEY";
        cfg.secretKey = "TESTSECRETKEY";
        cfg.computerName = name;
        QString error;
        std::unique_ptr<jd::ObjectStore> inner = jd::makeStore(cfg, &error);
        jd::RunnerBridge::Setup setup;
        setup.store = std::make_unique<SlowGets>(std::move(inner), getDelay);
        setup.folder = folder;
        setup.stateFolder = root + "/" + name + "/state";
        setup.computerName = name;
        setup.runner.clock = std::make_shared<FastClock>();
        setup.runner.settleMs = settleMs;
        setup.runner.backoffStartMs = 2000;
        setup.runner.backoffMaxMs = 10000;
        bridge = std::make_unique<jd::RunnerBridge>(&controller, std::move(setup));
        if (start) bridge->start();
    }
    jd::SyncRunner *runner() { return &bridge->runner(); }
    QString file(const QString &rel) const { return folder + "/" + rel; }
    QByteArray read(const QString &rel) const
    {
        QFile f(file(rel));
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
    }
    bool has(const QString &rel, const QByteArray &bytes) const { return read(rel) == bytes; }
};

QDateTime fixedNow() { return QDateTime(QDate(2026, 11, 30), QTime(14, 20), QTimeZone::UTC); }
QLocale us() { return QLocale(QLocale::English, QLocale::UnitedStates); }

HistoryModel::Options opts(int pageSize = 3)
{
    HistoryModel::Options o;
    o.now = fixedNow;
    o.locale = us();
    o.zone = QTimeZone::UTC;
    o.pageSize = pageSize;
    o.watchMs = 40;
    return o;
}

QByteArray data(int n, unsigned seed) { return randomBytes(n, seed); }

} // namespace

class HistoryModelTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    int m_n = 0;

    QString bucket()
    {
        const QString b = m_dir.filePath(QString("bucket%1").arg(m_n));
        QDir().mkpath(b);
        return b;
    }
    QString root() { return m_dir.filePath(QString("r%1").arg(m_n)); }

    // Waits until the computer's first full sync is done and its runner is idle. A file made
    // earlier is published by that first sync, and a pass still running when a test goes on (the tail of a pull, a retry
    // after a failed one that reads the whole drive again, as a restart does) would move the drive's generation in the
    // quarter second a test then watches for quiet. A wait that runs out prints what both computers were doing, returns
    // false, and the test goes on (its later check decides).
    static bool idle(Comp &c, Comp &other)
    {
        QElapsedTimer t;
        t.start();
        for (;;) {
            const jd::RunnerStatus st = c.runner()->status();
            if (st.pullPasses > 0 && st.state == jd::RunState::UpToDate) return true;
            if (t.elapsed() >= kWait) break;
            QTest::qWait(10);
        }
        jdtest::reportWait("idle", QString(), t.elapsed(), false, c, other);
        return false;
    }

    // Writes `bytes` to `rel` on `from` and waits until `to` has them (so they are published, and one version).
    void put(Comp &from, Comp &to, const QString &rel, const QByteArray &bytes)
    {
        bool gaveUp = !idle(from, to);
        gaveUp = !idle(to, from) || gaveUp;
        writeFile(from.file(rel), bytes);
        QVERIFY(jdtest::waitDiag([&] { return to.has(rel, bytes); }, "file to arrive", rel, gaveUp, from, to));
        idle(to, from);
    }
    void gone(Comp &from, Comp &to, const QString &rel)
    {
        QVERIFY(QFile::remove(from.file(rel)));
        QVERIFY(jdtest::waitDiag([&] { return !QFile::exists(to.file(rel)); }, "file to leave", rel, false, from, to));
    }
    static void loaded(HistoryModel &m, int rows)
    {
        QTRY_VERIFY2_WITH_TIMEOUT(!m.versionsLoading() && int(m.versions().size()) == rows,
                                  qPrintable(QString("loading %1, rows %2 of %3, wanted %4, problem: %5").arg(m.versionsLoading()).arg(m.versions().size()).arg(m.versionsTotal()).arg(rows).arg(m.problem().sentence)),
                                  kWait);
    }
    static int rowOfSize(const HistoryModel &m, qint64 size)
    {
        for (size_t i = 0; i < m.versions().size(); ++i)
            if (m.versions()[i].size == size) return int(i);
        return -1;
    }
    static int deletedRow(const HistoryModel &m, const QString &path)
    {
        for (size_t i = 0; i < m.deleted().size(); ++i)
            if (m.deleted()[i].path == path) return int(i);
        return -1;
    }
    static RestoreReport finished(QSignalSpy &spy)
    {
        if (spy.isEmpty() && !spy.wait(kWait)) return {};
        return qvariant_cast<RestoreReport>(spy.takeFirst().at(0));
    }

private Q_SLOTS:
    void init() { ++m_n; }

    // ---- words
    void whenAndCountWordsAreFixedByTheClockAndLocale()
    {
        const QDateTime now = fixedNow();
        auto t = [](int m, int d, int h, int mi, int y = 2026) { return QDateTime(QDate(y, m, d), QTime(h, mi), QTimeZone::UTC); };
        QCOMPARE(HistoryModel::whenText(t(11, 30, 14, 14), now, us()), QString("Today, 2:14 PM"));
        QCOMPARE(HistoryModel::whenText(t(11, 29, 16, 15), now, us()), QString("Yesterday, 4:15 PM"));
        QCOMPARE(HistoryModel::whenText(t(11, 26, 14, 14), now, us()), QString("November 26, 2:14 PM"));
        QCOMPARE(HistoryModel::whenText(t(11, 26, 14, 14, 2025), now, us()), QString("November 26, 2025, 2:14 PM"));
        QCOMPARE(HistoryModel::momentText(t(11, 26, 23, 59), now, us()), QString("November 26 at 11:59 PM"));
        QCOMPARE(HistoryModel::filesText(1, us()), QString("1 file"));
        QCOMPARE(HistoryModel::filesText(2, us()), QString("2 files"));
        QCOMPARE(HistoryModel::filesText(1204, us()), QString("1,204 files"));
    }

    void everyRestoreResultHasAPlainSentence()
    {
        using R = jd::RestoreResult;
        auto say = [](R r, const char *keptAs = "", const char *detail = "") {
            jd::RestoreOutcome o;
            o.result = r;
            o.path = "Budget 2027.xlsx";
            o.keptAs = keptAs;
            o.detail = detail;
            return HistoryModel::outcomeSentence(o);
        };
        QCOMPARE(say(R::Restored), QString("Restored “Budget 2027.xlsx”."));
        QCOMPARE(say(R::Restored, "Budget 2027 (kept copy).xlsx"),
                 QString("Restored “Budget 2027.xlsx”. Your changes to it had not been synced yet, so they were kept as “Budget 2027 (kept copy).xlsx”."));
        QCOMPARE(say(R::AlreadyThere), QString("“Budget 2027.xlsx” already has exactly this content, so nothing changed."));
        QCOMPARE(say(R::NoSuchVersion), QString("That version is no longer in the drive, so “Budget 2027.xlsx” was not restored."));
        QCOMPARE(say(R::MissingPiece), QString("Part of this version is missing from the drive, so “Budget 2027.xlsx” was not restored. The file on this computer was not changed."));
        QCOMPARE(say(R::NoSpace), QString("This computer does not have enough free space to restore “Budget 2027.xlsx”. Free some space and try again."));
        QCOMPARE(say(R::NameNotAllowed), QString("“Budget 2027.xlsx” has a name this drive does not allow, so it was not restored."));
        QCOMPARE(say(R::OutsideFolder), QString("“Budget 2027.xlsx” would land outside the JeffDrive folder, so it was not restored."));
        QCOMPARE(say(R::InTheWay), QString("Something is in the way of “Budget 2027.xlsx”: a file where a folder must go, or a folder where the file goes. Move it and try again."));
        {
            jd::RestoreOutcome o;   // the folder is in the drive, with files this computer leaves out: nothing to move here
            o.result = R::InTheWay;
            o.path = "Budget 2027.xlsx";
            o.driveFolder = true;
            QCOMPARE(HistoryModel::outcomeSentence(o), QString("The drive has a folder named “Budget 2027.xlsx” that holds files this computer leaves out, so the file was not restored."));
        }
        QCOMPARE(say(R::Failed, "", "the disk said no"), QString("“Budget 2027.xlsx” could not be restored: the disk said no"));
        QCOMPARE(say(R::Failed), QString("“Budget 2027.xlsx” could not be restored."));
        QCOMPARE(say(R::LeftOut), QString("This name is on this computer's Leave Out list. Remove it from the list in Settings to restore the file here."));
        QCOMPARE(say(R::FolderEmpty), QString("This folder is empty, so nothing can be restored into it. Reconnect the disk, or choose Delete All on the Drives page."));
        QCOMPARE(say(R::Cancelled), QString("Stopped before “Budget 2027.xlsx” was restored."));
        QCOMPARE(say(R::Killed), QString("Stopped before “Budget 2027.xlsx” was restored."));
        for (R r : {R::Restored, R::AlreadyThere, R::NoSuchVersion, R::MissingPiece, R::NoSpace, R::NameNotAllowed, R::OutsideFolder, R::InTheWay, R::Failed, R::FolderEmpty, R::Cancelled, R::Killed})
            QVERIFY(!say(r).contains("(s)") && !say(r).isEmpty());
    }

    void theDayPreviewAndResultWordsHandleCountsAndTheMoveToDeletedFiles()
    {
        jd::DayPreview p;
        p.momentText = "November 26 at 2:14 PM";
        p.downloadBytes = 0;
        p.goBackFiles = 2;
        auto all = [&](quint64 back, quint64 bring, quint64 newer, quint64 bad, bool moves = false, quint64 kept = 0) {
            return HistoryModel::previewLines(p, back, bring, newer, kept, bad, moves, us());
        };
        auto lines = [&](quint64 back, quint64 bring, quint64 newer, quint64 bad) {
            QStringList out;
            for (const jd::PreviewLine &l : all(back, bring, newer, bad)) out << l.text;
            return out;
        };
        QCOMPARE(lines(2, 3, 38, 1).mid(0, 5),
                 (QStringList{"Your JeffDrive folder will look the way it did on November 26 at 2:14 PM.", "2 files go back to older versions.", "3 deleted files come back.",
                              "38 files that did not exist then are left as they are.", "1 file cannot be restored because part of it is no longer in the drive."}));
        QCOMPARE(lines(1, 0, 0, 2).mid(1, 2), (QStringList{"1 file goes back to an older version.", "2 files cannot be restored because part of each is no longer in the drive."}));
        QCOMPARE(lines(1, 1, 1, 0).at(3), QString("1 file that did not exist then is left as it is."));
        QCOMPARE(lines(1, 0, 0, 0).last(), QString("Nothing is removed for good. Today's versions stay in Version History, so you can undo this."));
        p.folder = "Clients";
        QCOMPARE(lines(1, 0, 0, 0).first(), QString("The folder “Clients” will look the way it did on November 26 at 2:14 PM."));
        // the line about moving to Deleted Files is the one emphasized line, and is there whenever the count is above zero
        for (quint64 n : {quint64(1), quint64(38)}) {
            int emphasized = 0, moves = 0;
            for (const jd::PreviewLine &l : all(2, 3, n, 1, true, 2)) {
                emphasized += l.emphasized;
                moves += l.kind == jd::PreviewLine::MovesToDeleted;
                QCOMPARE(l.emphasized, l.kind == jd::PreviewLine::MovesToDeleted);
                QVERIFY(!l.text.contains('<') && !l.text.contains('*'));
            }
            QCOMPARE(emphasized, 1);
            QCOMPARE(moves, 1);
        }
        const std::vector<jd::PreviewLine> moved = all(1, 0, 38, 0, true, 2);
        QStringList movedTexts;
        for (const jd::PreviewLine &l : moved) movedTexts << l.text;
        QVERIFY(movedTexts.contains("38 files that did not exist then will move to Deleted Files. You can restore each of them from there."));
        QVERIFY(movedTexts.contains("2 newer files have changes that are not saved to the drive yet, so they stay in place."));
        QCOMPARE(all(1, 0, 1, 0, true).at(2).text, QString("1 file that did not exist then will move to Deleted Files. You can restore it from there."));
        int none = 0;
        for (const jd::PreviewLine &l : all(1, 0, 0, 0, true)) none += l.kind == jd::PreviewLine::MovesToDeleted;
        QCOMPARE(none, 0);
        for (const jd::PreviewLine &l : all(1, 0, 5, 0, false)) QVERIFY(!l.emphasized);   // (not claimed while the engine only leaves them)
        p.nothingToDo = true;
        QCOMPARE(lines(0, 0, 0, 0), (QStringList{"Nothing needs to change. Your files already match how they were on November 26 at 2:14 PM."}));
        // the sentences the engine's move will use (not claimed until the engine reports it)
        QCOMPARE(HistoryModel::movedSentence(1, us()), QString("1 newer file moved to Deleted Files."));
        QCOMPARE(HistoryModel::movedSentence(38, us()), QString("38 newer files moved to Deleted Files."));
        QCOMPARE(HistoryModel::newerKeptSentence(1, us()), QString("1 newer file has changes that are not saved to the drive yet, so it was left in place."));
        QCOMPARE(HistoryModel::newerKeptSentence(2, us()), QString("2 newer files have changes that are not saved to the drive yet, so they were left in place."));
        // files skipped for their names: a plain line (not emphasized) between the unavailable files and the download size
        p.nothingToDo = false;
        p.downloadBytes = 2048;
        for (const auto &c : {std::make_pair(quint64(1), QString("1 file on this computer's Leave Out list will be skipped.")),
                              std::make_pair(quint64(1204), QString("1,204 files on this computer's Leave Out list will be skipped."))}) {
            p.leftOutFiles = c.first;
            const std::vector<jd::PreviewLine> withLeftOut = all(1, 0, 0, 1);
            int found = 0;
            for (size_t i = 0; i < withLeftOut.size(); ++i) {
                if (withLeftOut[i].kind != jd::PreviewLine::LeftOut) continue;
                ++found;
                QCOMPARE(withLeftOut[i].text, c.second);
                QVERIFY(!withLeftOut[i].emphasized);
                QCOMPARE(withLeftOut[i - 1].kind, jd::PreviewLine::CannotRestore);
                QCOMPARE(withLeftOut[i + 1].kind, jd::PreviewLine::Download);
            }
            QCOMPARE(found, 1);
        }
        p.leftOutFiles = 0;
        for (const jd::PreviewLine &l : all(1, 0, 0, 1)) QVERIFY(l.kind != jd::PreviewLine::LeftOut);
        QCOMPARE(HistoryModel::leftOutSentence(1, us()), QString("1 file on the Leave Out list was skipped."));
        QCOMPARE(HistoryModel::leftOutSentence(2, us()), QString("2 files on the Leave Out list were skipped."));
        QCOMPARE(HistoryModel::leftOutSentence(1204, us()), QString("1,204 files on the Leave Out list were skipped."));
    }

    // ---- Version History
    void theVersionListPagesAcrossAPageBoundaryAndSaysWhichComputerAndWhichIsCurrent()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 5; ++i) put(a, b, "doc.txt", data(i * 100, unsigned(i)));
        put(b, a, "doc.txt", data(600, 6));
        HistoryModel m(a.runner(), opts(4));
        m.openVersions("doc.txt");
        loaded(m, 4);
        QCOMPARE(m.versionsTotal(), qint64(6));
        QVERIFY(m.versionsHaveMore());
        QCOMPARE(m.versions()[0].size, qint64(600));
        QCOMPARE(m.versions()[0].computer, QString("Laptop"));
        QVERIFY(m.versions()[0].current);
        QVERIFY(!m.versions()[1].current);
        QCOMPARE(m.versions()[1].computer, QString("Desk"));
        QCOMPARE(m.versions()[0].sizeText, us().formattedDataSize(600, 1, QLocale::DataSizeTraditionalFormat));
        QCOMPARE(m.versions()[0].whenText, HistoryModel::whenText(m.versions()[0].when, fixedNow(), us()));
        QVERIFY(m.versions()[0].when.isValid());
        QVERIFY(m.versions()[0].avail == jd::Avail::Available);
        QVERIFY(m.versions()[0].availText.isEmpty());
        m.moreVersions();
        loaded(m, 6);
        QVERIFY(!m.versionsHaveMore());
        QCOMPARE(m.versions()[5].size, qint64(100));
        QCOMPARE(m.versions()[4].size, qint64(200));
        QVERIFY(m.problem().sentence.isEmpty());
    }

    void anOldVersionIsNeverCalledMaybeUnavailableForItsAgeAlone()
    {
        // Nothing removes old pieces yet, so the bucket's answer is all there is: a version past any retention (here 1 ms) is shown as it is.
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "old.txt", data(i * 100, unsigned(i)));
        jd::HistoryModel::Options o = opts(10);
        o.engine.retentionMs = 1;
        o.drivePolicy = false;
        HistoryModel m(a.runner(), o);
        m.openVersions("old.txt");
        loaded(m, 3);
        for (const jd::VersionRow &v : m.versions()) {
            QVERIFY(v.avail == jd::Avail::Available);
            QVERIFY2(v.availText.isEmpty(), qPrintable(v.availText));
        }
    }

    void keptUntilIsShownOnlyWhereARetentionThatIsNotForeverApplies()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "kept.txt", data(i * 100, unsigned(i)));
        // a drive with no policy keeps everything: no version says "kept until", and none says anything about its age
        {
            HistoryModel m(a.runner(), opts(10));
            m.openVersions("kept.txt");
            loaded(m, 3);
            for (const jd::VersionRow &v : m.versions()) QVERIFY2(v.keptText.isEmpty() && v.availText.isEmpty(), qPrintable(v.keptText + v.availText));
        }
        // a drive set to 30 days from its start (a new drive): each replaced version is promised for 30 days from its replacement
        jd::FolderStore bucketStore(std::filesystem::u8path(bucket().toStdString()));
        jd::DeviceId who{};
        who[0] = 7;
        QVERIFY(jd::writePolicy(bucketStore, nullptr, who, 30, true).ok());
        HistoryModel m(a.runner(), opts(10));
        m.openVersions("kept.txt");
        loaded(m, 3);
        QVERIFY(m.versions()[0].keptText.isEmpty());   // (the current one has no end)
        for (int i = 1; i < 3; ++i) {
            const QDateTime replaced = m.versions()[size_t(i - 1)].when;   // (the next version's own time is when this one was replaced)
            const QDateTime until = replaced.addDays(30);
            const QString day = us().toString(until.date(), until.date().year() == fixedNow().date().year() ? QStringLiteral("MMMM d") : QStringLiteral("MMMM d, yyyy"));
            QCOMPARE(m.versions()[size_t(i)].keptText, QString("Kept until ") + day);
            QVERIFY(m.versions()[size_t(i)].avail == jd::Avail::Available && m.versions()[size_t(i)].availText.isEmpty());
        }
    }

    void restoringAVersionInPlaceReachesTheOtherComputer()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "doc.txt", data(i * 100, unsigned(i)));
        HistoryModel m(a.runner(), opts(10));
        m.openVersions("doc.txt");
        loaded(m, 3);
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        const jd::Started s = m.restoreVersion(rowOfSize(m, 100));
        QVERIFY(s.ok);
        QVERIFY(m.restoring());
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QCOMPARE(r.restored, quint64(1));
        QCOMPARE(r.headline, QString("Restored “doc.txt”."));
        QVERIFY(!m.restoring());
        QVERIFY(a.has("doc.txt", data(100, 1)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("doc.txt", data(100, 1)), kWait);
        // the list is not reloaded behind the screen's back; it says it may be out of date
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);
        m.openVersions("doc.txt");
        loaded(m, 4);
        QCOMPARE(m.versions()[0].size, qint64(100));
        QVERIFY(m.versions()[0].current);
    }

    void aVersionCanBeSavedAsACopyUnderAnotherName()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "doc.txt", data(i * 100, unsigned(i)));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 3);
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.saveVersionAs(rowOfSize(m, 200), "old/doc copy.txt").ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QVERIFY(r.kind == RestoreReport::Kind::Copy);
        QCOMPARE(r.headline, QString("Saved a copy as “old/doc copy.txt”."));
        QVERIFY(a.has("old/doc copy.txt", data(200, 2)));
        QVERIFY(a.has("doc.txt", data(300, 3)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("old/doc copy.txt", data(200, 2)), kWait);
        // a name outside the drive's folder is refused by the engine, and the sentence says so
        QVERIFY(m.saveVersionAs(rowOfSize(m, 200), "../outside.txt").ok);
        const RestoreReport bad = finished(done);
        QVERIFY(bad.state == RestoreReport::State::Done);   // (the engine answered: it refused this one file)
        QCOMPARE(bad.restored, quint64(0));
        QVERIFY(!bad.headline.isEmpty() && bad.headline != r.headline);
        QVERIFY(!QFile::exists(root() + "/../outside.txt"));
    }

    void aRestoreThatKeepsUnsavedChangesNamesTheKeptCopy()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        put(a, b, "doc.txt", data(300, 3));
        a.runner()->pause();
        QTRY_VERIFY_WITH_TIMEOUT(a.runner()->status().state == jd::RunState::Paused, kWait);
        writeFile(a.file("doc.txt"), data(777, 7));   // not published: syncing is paused
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 2);
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.restoreVersion(rowOfSize(m, 100)).ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QCOMPARE(r.keptCopies.size(), 1);
        const QString kept = r.keptCopies[0];
        QVERIFY(!kept.isEmpty() && kept != "doc.txt");
        QVERIFY(r.headline.contains(QString("“%1”").arg(kept)));
        QVERIFY(r.headline.contains("had not been synced yet, so they were kept as"));
        QVERIFY(a.has("doc.txt", data(100, 1)));
        QVERIFY(a.has(kept, data(777, 7)));
    }

    // ---- Deleted Files
    void deletedFilesListFilterAndComeBackOneAtATimeOrByFolder()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "d/a.txt", data(110, 1));
        put(a, b, QStringLiteral("zz-keep.txt"), QByteArray("keeps the folder from being emptied"));
        put(a, b, "d/b.txt", data(120, 2));
        put(a, b, "c.txt", data(130, 3));
        gone(a, b, "d/a.txt");
        gone(a, b, "d/b.txt");
        gone(a, b, "c.txt");
        HistoryModel m(a.runner(), opts(10));
        m.openDeleted();
        QTRY_VERIFY_WITH_TIMEOUT(!m.deletedLoading() && m.deleted().size() == 3, kWait);
        QCOMPARE(m.deletedTotal(), qint64(3));
        const int ra = deletedRow(m, "d/a.txt");
        QVERIFY(ra >= 0);
        QCOMPARE(m.deleted()[size_t(ra)].name, QString("a.txt"));
        QCOMPARE(m.deleted()[size_t(ra)].folder, QString("d"));
        QCOMPARE(m.deleted()[size_t(ra)].computer, QString("Desk"));
        QCOMPARE(m.deleted()[size_t(ra)].size, qint64(110));
        QCOMPARE(m.deleted()[size_t(ra)].whenText, HistoryModel::whenText(m.deleted()[size_t(ra)].when, fixedNow(), us()));
        QVERIFY(m.deleted()[size_t(ra)].avail == jd::Avail::Available);
        m.openDeleted("d");
        QTRY_VERIFY_WITH_TIMEOUT(!m.deletedLoading() && m.deleted().size() == 2, kWait);
        QCOMPARE(m.deletedTotal(), qint64(2));
        m.openDeleted();
        QTRY_VERIFY_WITH_TIMEOUT(!m.deletedLoading() && m.deleted().size() == 3, kWait);

        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.restoreDeleted(deletedRow(m, "c.txt")).ok);
        RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QCOMPARE(r.headline, QString("Restored “c.txt”."));
        QVERIFY(a.has("c.txt", data(130, 3)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("c.txt", data(130, 3)), kWait);

        QVERIFY(m.restoreDeletedFolder("d").ok);
        r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QVERIFY(r.kind == RestoreReport::Kind::DeletedFolder);
        QCOMPARE(r.restored, quint64(2));
        QCOMPARE(r.headline, QString("Restored 2 files."));
        QVERIFY(a.has("d/a.txt", data(110, 1)) && a.has("d/b.txt", data(120, 2)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("d/a.txt", data(110, 1)) && b.has("d/b.txt", data(120, 2)), kWait);
    }

    // ---- Restore to a Day
    void theDayPreviewTotalsAreWhatApplyThenDoes()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        const qint64 then = twoDays(a, b);
        HistoryModel m(a.runner(), opts());
        QSignalSpy ready(&m, &HistoryModel::previewReady);
        QVERIFY(m.previewDay(QDateTime::fromMSecsSinceEpoch(then, QTimeZone::UTC)).ok);
        QVERIFY(m.previewing());
        if (ready.isEmpty()) QVERIFY(ready.wait(kWait));
        const jd::DayPreview p = qvariant_cast<jd::DayPreview>(ready.takeFirst().at(0));
        QVERIFY(p.valid);
        QVERIFY(!m.previewing());
        QCOMPARE(p.goBackFiles, quint64(1));
        QCOMPARE(p.bringBackFiles, quint64(1));
        QCOMPARE(p.newerFiles, quint64(1));
        QCOMPARE(p.downloadBytes, quint64(5000 + 5100));
        QCOMPARE(p.unavailableFiles, quint64(0));
        QStringList want;
        want << QString("Your JeffDrive folder will look the way it did on %1.").arg(p.momentText);
        want << QString("1 file goes back to an older version.");
        want << QString("1 deleted file comes back.");
        want << QString("1 file that did not exist then will move to Deleted Files. You can restore it from there.");
        want << QString("%1 will be downloaded.").arg(us().formattedDataSize(10100, 1, QLocale::DataSizeTraditionalFormat));
        want << QString("Nothing is removed for good. Today's versions stay in Version History, so you can undo this.");
        QVERIFY(p.canApply);
        QCOMPARE(p.lines, want);

        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QCOMPARE(r.restored, p.goBackFiles + p.bringBackFiles);
        QCOMPARE(r.bytes, p.downloadBytes);
        QCOMPARE(r.headline, QString("Restored 2 files."));
        QVERIFY(a.has("d0/f0.bin", data(5000, 20)));
        QVERIFY(a.has("d1/f1.bin", data(5100, 21)));
        QVERIFY(!QFile::exists(a.file("d0/new.bin")));   // a newer file moves to Deleted Files
        QCOMPARE(r.details, QStringList{QString("1 newer file moved to Deleted Files.")});
        QTRY_VERIFY_WITH_TIMEOUT(b.has("d0/f0.bin", data(5000, 20)) && b.has("d1/f1.bin", data(5100, 21)), kWait);
    }

    // Two computers: the preview counts what moves and what stays (a change not saved to the drive), the result says what the engine did,
    // the other computer loses the files too, and Deleted Files lists them and brings one back on both.
    void newerFilesMoveToDeletedFilesAndOneWithUnsavedChangesStays()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        const qint64 then = twoDays(a, b);
        put(a, b, "n/x.bin", data(410, 71));
        put(a, b, "n/y.bin", data(420, 72));
        put(a, b, "d0/edited.bin", data(430, 73));
        a.runner()->pause();
        QTRY_VERIFY_WITH_TIMEOUT(a.runner()->status().state == jd::RunState::Paused, kWait);
        writeFile(a.file("d0/edited.bin"), data(321, 74));   // changed here, not saved to the drive
        HistoryModel m(a.runner(), opts());
        const jd::DayPreview p = preview(m, then);
        QVERIFY(p.valid);
        QCOMPARE(p.newerFiles, quint64(4));
        int moves = 0, kept = 0;
        for (const jd::PreviewLine &l : p.explanation) {
            if (l.kind == jd::PreviewLine::MovesToDeleted) {
                ++moves;
                QVERIFY(l.emphasized);
                QCOMPARE(l.text, QString("3 files that did not exist then will move to Deleted Files. You can restore each of them from there."));
            }
            if (l.kind == jd::PreviewLine::NewerKept) {
                ++kept;
                QVERIFY(!l.emphasized);
                QCOMPARE(l.text, QString("1 newer file has changes that are not saved to the drive yet, so it stays in place."));
            }
        }
        QCOMPARE(moves, 1);
        QCOMPARE(kept, 1);
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QCOMPARE(r.headline, QString("Restored 2 files."));
        QVERIFY(r.details.contains("3 newer files moved to Deleted Files."));
        QVERIFY(r.details.contains("1 newer file has changes that are not saved to the drive yet, so it was left in place."));
        for (const char *n : {"d0/new.bin", "n/x.bin", "n/y.bin"}) QVERIFY(!QFile::exists(a.file(n)));
        QVERIFY(a.has("d0/edited.bin", data(321, 74)));
        a.runner()->resume();
        for (const char *n : {"d0/new.bin", "n/x.bin", "n/y.bin"}) QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(b.file(n)), kWait);
        QTRY_VERIFY_WITH_TIMEOUT(b.has("d0/edited.bin", data(321, 74)), kWait);   // the unsaved change was kept and is now published
        m.openDeleted();
        QTRY_VERIFY_WITH_TIMEOUT(!m.deletedLoading() && m.deleted().size() == 3, kWait);
        QVERIFY(deletedRow(m, "d0/new.bin") >= 0 && deletedRow(m, "n/x.bin") >= 0 && deletedRow(m, "n/y.bin") >= 0);
        QVERIFY(m.restoreDeleted(deletedRow(m, "n/x.bin")).ok);
        QVERIFY(finished(done).state == RestoreReport::State::Done);
        QVERIFY(a.has("n/x.bin", data(410, 71)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("n/x.bin", data(410, 71)), kWait);
        QVERIFY(!QFile::exists(b.file("n/y.bin")));
    }

    // A real engine run: one file of the day has a name on this computer's Leave Out list. The preview counts it apart, the apply skips it,
    // and the result says so.
    void aFileWhoseNameIsLeftOutIsCountedAndSkippedByARestoreToADay()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        const qint64 then = twoDays(a, b);
        a.runner()->setLeaveOut({"f1.bin"});   // (d1/f1.bin was deleted since: it would have come back)
        QTRY_VERIFY_WITH_TIMEOUT(!a.runner()->device().leaveOut()->empty(), kWait);
        HistoryModel m(a.runner(), opts());
        const jd::DayPreview p = preview(m, then);
        QVERIFY(p.valid);
        QCOMPARE(p.leftOutFiles, quint64(1));
        QCOMPARE(p.bringBackFiles, quint64(0));
        QCOMPARE(p.goBackFiles, quint64(1));
        int found = 0;
        for (const jd::PreviewLine &l : p.explanation) {
            if (l.kind != jd::PreviewLine::LeftOut) continue;
            ++found;
            QVERIFY(!l.emphasized);
            QCOMPARE(l.text, QString("1 file on this computer's Leave Out list will be skipped."));
        }
        QCOMPARE(found, 1);
        QVERIFY(p.lines.contains("1 file on this computer's Leave Out list will be skipped."));
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Done);
        QCOMPARE(r.headline, QString("Restored 1 file."));
        QCOMPARE(r.notRestored, quint64(0));
        QVERIFY(r.details.contains("1 file on the Leave Out list was skipped."));
        QVERIFY(a.has("d0/f0.bin", data(5000, 20)));
        QVERIFY(!QFile::exists(a.file("d1/f1.bin")));
    }

    void applyWithAStalePreviewIsRefusedAndChangesNothing()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        const qint64 then = twoDays(a, b);
        HistoryModel m(a.runner(), opts());
        const jd::DayPreview p = preview(m, then);
        put(b, a, "z.txt", data(10, 5));   // the drive changed after the preview
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::Refused);
        QCOMPARE(r.restored, quint64(0));
        QCOMPARE(r.headline, QString("Your drive changed after the preview, so nothing was restored. Preview again, then restore."));
        QVERIFY(!a.has("d0/f0.bin", data(5000, 20)));
        QVERIFY(!QFile::exists(a.file("d1/f1.bin")));
        // a preview for another moment is not the one that was made either
        jd::DayPreview other = preview(m, then);
        other.stamp.asOfMs += 1000;
        QVERIFY(m.applyDay(other).ok);
        QVERIFY(finished(done).state == RestoreReport::State::Refused);
    }

    void cancelStopsAtTheNextFileAndRunningItAgainFinishes()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        QByteArray was[40];
        for (int i = 0; i < 40; ++i) {
            was[i] = data(3000 + i, unsigned(100 + i));
            writeFile(a.file(QString("many/f%1.bin").arg(i)), was[i]);
        }
        QTRY_VERIFY_WITH_TIMEOUT(b.has("many/f39.bin", was[39]), kWait);
        QThread::msleep(40);
        const qint64 then = QDateTime::currentMSecsSinceEpoch();
        QThread::msleep(40);
        for (int i = 0; i < 40; ++i) writeFile(a.file(QString("many/f%1.bin").arg(i)), data(3100 + i, unsigned(200 + i)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("many/f39.bin", data(3139, 239)), kWait);
        HistoryModel::Options o = opts();
        o.killAt = [](const std::string &point, const std::string &) {   // (each file takes a moment to put in place)
            if (point == "placed") std::this_thread::sleep_for(std::chrono::milliseconds(30));
            return false;
        };
        HistoryModel m(a.runner(), o);
        jd::DayPreview p = preview(m, then);
        QCOMPARE(p.goBackFiles, quint64(40));
        jd::RestoreProgress last;
        connect(&m, &HistoryModel::restoreProgress, this, [&](const jd::RestoreProgress &x) { last = x; });
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        QTRY_VERIFY_WITH_TIMEOUT(last.filesDone >= 3, kWait);
        m.cancelRestore();
        const RestoreReport first = finished(done);
        QVERIFY2(first.state == RestoreReport::State::Cancelled, qPrintable(QString("state %1, restored %2, notRestored %3: %4").arg(int(first.state)).arg(first.restored).arg(first.notRestored).arg(first.headline)));
        QVERIFY(first.restored >= 3 && first.restored < 40);
        QVERIFY(first.canContinue);
        QCOMPARE(first.headline, QString("Stopped after restoring %1 of 40 files. Run it again to continue.").arg(first.restored));
        RestoreReport r;
        for (int tries = 0; tries < 20; ++tries) {   // (the runner may have published the first part: then the plan is made again)
            QVERIFY(m.applyDay(p).ok);
            r = finished(done);
            if (r.state != RestoreReport::State::Refused) break;
            p = preview(m, then);
        }
        QVERIFY(r.state == RestoreReport::State::Done);
        for (int i = 0; i < 40; ++i) QVERIFY(a.has(QString("many/f%1.bin").arg(i), was[i]));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("many/f0.bin", was[0]) && b.has("many/f39.bin", was[39]), kWait);
    }

    void progressIsThinnedToAboutFiveAUpdateAndEndsComplete()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 0; i < 40; ++i) writeFile(a.file(QString("many/f%1.bin").arg(i)), data(3000 + i, unsigned(100 + i)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("many/f39.bin", data(3039, 139)), kWait);
        QThread::msleep(40);
        const qint64 then = QDateTime::currentMSecsSinceEpoch();
        QThread::msleep(40);
        for (int i = 0; i < 40; ++i) writeFile(a.file(QString("many/f%1.bin").arg(i)), data(3100 + i, unsigned(200 + i)));
        QTRY_VERIFY_WITH_TIMEOUT(b.has("many/f39.bin", data(3139, 239)), kWait);
        auto clock = std::make_shared<std::atomic<qint64>>(0);
        HistoryModel::Options o = opts();
        o.steadyMs = [clock] { return clock->fetch_add(10); };   // each file "takes" 10 ms
        HistoryModel m(a.runner(), o);
        const jd::DayPreview p = preview(m, then);
        std::vector<jd::RestoreProgress> seen;
        connect(&m, &HistoryModel::restoreProgress, this, [&](const jd::RestoreProgress &x) { seen.push_back(x); });
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        QVERIFY(finished(done).state == RestoreReport::State::Done);
        QVERIFY2(seen.size() >= 2 && seen.size() <= 6, qPrintable(QString::number(seen.size())));   // 400 ms at 200 ms: not 40
        QCOMPARE(seen.back().filesDone, quint64(40));
        QCOMPARE(seen.back().filesTotal, quint64(40));
        QCOMPARE(seen.back().bytesDone, p.downloadBytes);
        QCOMPARE(seen.back().bytesTotal, p.downloadBytes);
        QCOMPARE(seen.back().text, QString("Restoring 40 of 40 files"));
        for (size_t i = 1; i < seen.size(); ++i) QVERIFY(seen[i].filesDone >= seen[i - 1].filesDone);
        QVERIFY(!seen.back().current.isEmpty());
    }

    void aPreviewCanBeCancelledAndLetGoOf()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        const qint64 then = twoDays(a, b);
        auto hold = std::make_shared<std::atomic<bool>>(true);
        HistoryModel::Options o = opts();
        o.onTask = [hold] { while (*hold) std::this_thread::sleep_for(std::chrono::milliseconds(5)); };
        HistoryModel m(a.runner(), o);
        QSignalSpy ready(&m, &HistoryModel::previewReady), cancelled(&m, &HistoryModel::previewCancelled);
        QVERIFY(m.previewDay(QDateTime::fromMSecsSinceEpoch(then, QTimeZone::UTC)).ok);
        QVERIFY(m.previewing());
        m.cancelPreview();
        hold->store(false);
        QTRY_VERIFY_WITH_TIMEOUT(cancelled.count() == 1, kWait);
        QCOMPARE(ready.count(), 0);
        QVERIFY(!m.previewing());
        // a new preview works, may be let go of, and a restore after that still works (the engine builds its view again)
        const jd::DayPreview p = preview(m, then);
        m.dropPreview();
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.applyDay(p).ok);
        QVERIFY(finished(done).state == RestoreReport::State::Done);
    }

    // ---- One restore at a time
    void aSecondRestoreIsRefusedWhileOneRuns()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "doc.txt", data(i * 100, unsigned(i)));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 3);
        a.getDelay->store(80);
        QSignalSpy done(&m, &HistoryModel::restoreFinished);
        QVERIFY(m.restoreVersion(rowOfSize(m, 100)).ok);
        const jd::Started second = m.restoreVersion(rowOfSize(m, 200));
        QVERIFY(!second.ok);
        QCOMPARE(second.reason, QString("Another restore is still running. Wait for it to finish, or stop it first."));
        QVERIFY(!m.restoreDeletedFolder("").ok);
        QVERIFY(!m.saveVersionAs(rowOfSize(m, 200), "x.txt").ok);
        QVERIFY(!m.previewDay(QDateTime::currentDateTimeUtc()).ok);
        QVERIFY(finished(done).state == RestoreReport::State::Done);
        QCOMPARE(done.count(), 0);   // (the refused ones started nothing)
        a.getDelay->store(0);
        QVERIFY(m.restoreVersion(rowOfSize(m, 200)).ok);
        QVERIFY(finished(done).state == RestoreReport::State::Done);
        QVERIFY(a.has("doc.txt", data(200, 2)));
    }

    // ---- When things go wrong
    void aModelOverARunnerThatIsNotRunningOrNotThereSaysSo()
    {
        Comp a(root(), "Desk", bucket(), false);
        HistoryModel m(a.runner(), opts());
        QSignalSpy failed(&m, &HistoryModel::listFailed);
        m.openVersions("doc.txt");
        QTRY_VERIFY_WITH_TIMEOUT(failed.count() == 1, kWait);
        QCOMPARE(failed.at(0).at(0).toString(), QString("JeffDrive is not running right now, so history is not available. Start JeffDrive and try again."));
        QVERIFY(m.problem().fate == jd::Fate::NotRunning);
        QVERIFY(!m.versionsLoading());
        HistoryModel none(nullptr, opts());
        QSignalSpy failed2(&none, &HistoryModel::listFailed);
        none.openDeleted();
        QTRY_VERIFY_WITH_TIMEOUT(failed2.count() == 1, kWait);
        QCOMPARE(failed2.at(0).at(0).toString(), QString("JeffDrive is not connected to a drive, so history is not available."));
        QVERIFY(none.problem().fate == jd::Fate::NotConnected);
        QVERIFY(!none.deletedLoading());
        QSignalSpy done(&none, &HistoryModel::restoreFinished);
        QVERIFY(none.restoreDeletedFolder("").ok);
        const RestoreReport r = finished(done);
        QVERIFY(r.state == RestoreReport::State::NotConnected);
        QVERIFY(!none.restoring());
    }

    void aJobThatThrowsBecomesAFailedStateAndTheNextOneWorks()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        auto boom = std::make_shared<std::atomic<bool>>(true);
        HistoryModel::Options o = opts();
        o.onTask = [boom] { if (boom->exchange(false)) throw std::runtime_error("boom"); };
        HistoryModel m(a.runner(), o);
        QSignalSpy failed(&m, &HistoryModel::listFailed);
        m.openVersions("doc.txt");
        QTRY_VERIFY_WITH_TIMEOUT(failed.count() == 1, kWait);
        const QString s = failed.at(0).at(0).toString();
        QVERIFY(s.startsWith("JeffDrive ran into a problem and could not finish this."));
        QVERIFY(s.contains("boom"));
        QVERIFY(m.problem().fate == jd::Fate::Failed);
        QVERIFY(!m.versionsLoading());
        m.openVersions("doc.txt");
        loaded(m, 1);
        QVERIFY(m.problem().sentence.isEmpty());
    }

    void destroyingTheModelMidTaskReleasesEverythingWithoutASignal()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "doc.txt", data(i * 100, unsigned(i)));
        QObject sink;
        int signals = 0;
        {
            auto m = std::make_unique<HistoryModel>(a.runner(), opts());
            m->openVersions("doc.txt");
            loaded(*m, 3);
            connect(m.get(), &HistoryModel::restoreFinished, &sink, [&] { ++signals; });
            connect(m.get(), &HistoryModel::restoreProgress, &sink, [&] { ++signals; });
            connect(m.get(), &HistoryModel::versionsChanged, &sink, [&] { ++signals; });
            a.getDelay->store(150);
            QVERIFY(m->restoreVersion(rowOfSize(*m, 100)).ok);
            m->openVersions("doc.txt");   // (a list waiting behind the restore, too)
            QTRY_VERIFY_WITH_TIMEOUT(a.runner()->status().state == jd::RunState::Restoring, kWait);
            signals = 0;
            m.reset();   // gone while the task runs
        }
        QTest::qWait(300);   // (events the task posted before it noticed are dropped, not delivered to a dead model)
        QCOMPARE(signals, 0);
        a.getDelay->store(0);
        QTRY_VERIFY_WITH_TIMEOUT(a.runner()->status().state != jd::RunState::Restoring, kWait);
        HistoryModel again(a.runner(), opts());
        again.openVersions("doc.txt");
        QTRY_VERIFY_WITH_TIMEOUT(!again.versionsLoading() && again.versions().size() >= 3, kWait);
    }

    void aRunnerStoppedMidTaskEndsEveryRequestWithASentence()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        for (int i = 1; i <= 3; ++i) put(a, b, "doc.txt", data(i * 100, unsigned(i)));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 3);
        QSignalSpy done(&m, &HistoryModel::restoreFinished), failed(&m, &HistoryModel::listFailed);
        a.getDelay->store(150);
        QVERIFY(m.restoreVersion(rowOfSize(m, 100)).ok);
        m.openDeleted();   // waiting behind the restore
        QTRY_VERIFY_WITH_TIMEOUT(a.runner()->status().state == jd::RunState::Restoring, kWait);
        a.bridge->quit();
        const RestoreReport r = finished(done);
        QVERIFY(!r.headline.isEmpty());
        QVERIFY(!m.restoring());
        QTRY_VERIFY_WITH_TIMEOUT(failed.count() == 1 && !m.deletedLoading(), kWait);
        QVERIFY(m.problem().fate == jd::Fate::NotRunning);
        QCOMPARE(failed.at(0).at(0).toString(), jd::HistoryModel::fateSentence(jd::Fate::NotRunning));
    }

    // ---- The drive changes underneath
    void aPullMarksTheOpenListOutOfDateWithoutChangingIt()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        put(a, b, "doc.txt", data(200, 2));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 2);
        QSignalSpy changed(&m, &HistoryModel::outOfDateChanged);
        QThread::msleep(250);
        QCoreApplication::processEvents();
        QVERIFY(!m.outOfDate());
        QCOMPARE(changed.count(), 0);
        put(b, a, "doc.txt", data(300, 3));
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(m.versions().size(), size_t(2));   // the rows are not swapped for new ones behind the screen's back
        QCOMPARE(m.outOfDateText(), QString("The drive has changed since this list was read, so it may be out of date. Open it again to refresh it."));
        m.openVersions("doc.txt");
        loaded(m, 3);
        QVERIFY(!m.outOfDate());
        QCOMPARE(changed.count(), 2);
    }

    void aPassThatChangesNothingDoesNotMarkTheListOutOfDate()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 1);
        const uint64_t passes = a.runner()->status().publishPasses;
        jdtest::writeFile(a.file("doc.txt"), data(100, 1));   // saved again with the same bytes: a pass runs, nothing changes
        QTRY_VERIFY_WITH_TIMEOUT(a.runner()->status().publishPasses > passes, kWait);
        QThread::msleep(250);
        QCoreApplication::processEvents();
        QVERIFY(!m.outOfDate());
    }

    void thisComputersOwnNewEditMarksTheOpenListOutOfDate()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 1);
        QVERIFY(!m.outOfDate());
        put(a, b, "doc.txt", data(200, 2));
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);
        QCOMPARE(m.versions().size(), size_t(1));
    }

    void refreshingClearsTheNoticeAndTakesANewBaseline()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 1);
        put(b, a, "doc.txt", data(200, 2));
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);
        m.openVersions("doc.txt");
        loaded(m, 2);
        QVERIFY(!m.outOfDate());
        QThread::msleep(250);
        QCoreApplication::processEvents();
        QVERIFY(!m.outOfDate());   // what the pass just ended brought in is in the list: no second notice
        put(b, a, "doc.txt", data(300, 3));
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);   // and a change after the refresh is still told
    }

    void anotherComputersVersionThatIsSkippedHereStillMarksTheListOutOfDate()
    {
        // A has an edit of doc.txt that is not published (its runner waits a long time for a file to be still), so the pull
        // of B's new version writes nothing here: no file changes, but the drive's history gains a version.
        Comp b(root(), "Laptop", bucket());
        Comp a(root(), "Desk", bucket(), true, 3600 * 1000);
        put(b, a, "doc.txt", data(100, 1));
        writeFile(a.file("doc.txt"), data(150, 9));
        HistoryModel m(a.runner(), opts());
        m.openVersions("doc.txt");
        loaded(m, 1);
        QThread::msleep(250);
        QCoreApplication::processEvents();
        QVERIFY(!m.outOfDate());
        writeFile(b.file("doc.txt"), data(200, 2));
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);
        QVERIFY(a.has("doc.txt", data(150, 9)));   // the edit here was not touched
        QCOMPARE(m.versions().size(), size_t(1));
        m.openVersions("doc.txt");
        loaded(m, 2);
        QVERIFY(!m.outOfDate());
    }

    void restoreToADayOpenedFirstTakesItsOwnBaseline()
    {
        Comp a(root(), "Desk", bucket()), b(root(), "Laptop", bucket());
        put(a, b, "doc.txt", data(100, 1));
        QThread::msleep(40);
        const qint64 then = QDateTime::currentMSecsSinceEpoch();
        QThread::msleep(40);
        put(a, b, "doc.txt", data(200, 2));
        HistoryModel m(a.runner(), opts());
        QVERIFY(preview(m, then).valid);
        QVERIFY(!m.outOfDate());
        QThread::msleep(250);
        QCoreApplication::processEvents();
        QVERIFY(!m.outOfDate());
        put(b, a, "other.txt", data(300, 3));
        QTRY_VERIFY_WITH_TIMEOUT(m.outOfDate(), kWait);
    }

private:
    // Four files on A that B has, a moment, then one changed, one deleted, one added (all published). Returns the moment (ms).
    qint64 twoDays(Comp &a, Comp &b)
    {
        for (int i = 0; i < 4; ++i) put(a, b, QString("d%1/f%2.bin").arg(i % 2).arg(i), data(5000 + 100 * i, unsigned(20 + i)));
        QThread::msleep(40);
        const qint64 then = QDateTime::currentMSecsSinceEpoch();
        QThread::msleep(40);
        put(a, b, "d0/f0.bin", data(777, 60));
        gone(a, b, "d1/f1.bin");
        put(a, b, "d0/new.bin", data(500, 99));
        return then;
    }
    jd::DayPreview preview(HistoryModel &m, qint64 then)
    {
        QSignalSpy ready(&m, &HistoryModel::previewReady);
        if (!m.previewDay(QDateTime::fromMSecsSinceEpoch(then, QTimeZone::UTC)).ok) return {};
        if (ready.isEmpty() && !ready.wait(kWait)) return {};
        return qvariant_cast<jd::DayPreview>(ready.takeFirst().at(0));
    }
};

JD_TEST(HistoryModelTests);
#include "historymodel_test.moc"
