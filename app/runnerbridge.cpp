#include "runnerbridge.h"

#include "drivestore.h"
#include "synccontroller.h"

#include "drivekey.h"
#include "driveconfig.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QtGlobal>

#include <algorithm>
#include <optional>
#include <cmath>
#include <filesystem>

namespace jd {

namespace {

std::filesystem::path pathOf(const QString &p) { return std::filesystem::u8path(p.toStdString()); }

// What only the person can fix (the runner's own list: a retry, a wait, or a note is not one).
bool needsThePerson(ProblemKind k)
{
    return k == ProblemKind::AccessDenied || k == ProblemKind::DiskFull || k == ProblemKind::DamagedPiece ||
           k == ProblemKind::NameNotAllowedHere || k == ProblemKind::FolderMissing || k == ProblemKind::FolderEmpty || k == ProblemKind::DriveTooNew || k == ProblemKind::Other || k == ProblemKind::FileNoPermission ||
           k == ProblemKind::BucketGone || k == ProblemKind::StorageFull;
}

// The person's answer, carried out on the runner's own thread between passes (the one thread that may call the device's answers).
class RunnerChoices : public ComebackBackend {
public:
    explicit RunnerChoices(SyncRunner *runner) : m_runner(runner) {}
    ChoiceAnswer deleteHere(const QStringList &paths) override
    {
        Device::ChoiceResult res;
        const bool ran = run([&](Device &d) { res = d.deleteHere(toStd(paths)); }, paths);
        ChoiceAnswer a = ran ? answerOf(res) : notRun(paths);
        return a;
    }
    ChoiceAnswer keepAsCopies(const QStringList &paths) override
    {
        // The engine says how many it took, not which: the waiting set before and after says which (it skips a file the bucket cannot vouch for).
        std::set<std::string> before, after;
        // (the copies are journaled by the publish that follows; while syncing is paused or held, the runner's own publish after it goes on does that)
        const bool ran = run([&](Device &d) {
            for (const std::string &p : d.awaitingChoicePaths()) before.insert(p);
            d.keepAsCopies(toStd(paths));
            for (const std::string &p : d.awaitingChoicePaths()) after.insert(p);
            if (m_runner->status().state != RunState::Paused) d.publish();
        }, paths);
        if (!ran) return notRun(paths);
        ChoiceAnswer a;
        for (const QString &p : paths) {
            const std::string name = p.toStdString();
            if (before.count(name) && !after.count(name)) a.done << p;
            else if (before.count(name))
                a.failed.push_back({p, QCoreApplication::translate("jd::RunnerBridge", "JeffDrive could not check with the drive about this file just now, so it was left as it is.")});
            else
                a.failed.push_back({p, QCoreApplication::translate("jd::RunnerBridge", "This file is not waiting for an answer any more, so nothing was done.")});
        }
        return a;
    }

private:
    static std::vector<std::string> toStd(const QStringList &paths)
    {
        std::vector<std::string> out;
        for (const QString &p : paths) out.push_back(p.toStdString());
        return out;
    }
    static ChoiceAnswer answerOf(const Device::ChoiceResult &res)
    {
        ChoiceAnswer a;
        for (const std::string &p : res.done) a.done << QString::fromStdString(p);
        for (const auto &f : res.failed) a.failed.push_back({QString::fromStdString(f.first), QString::fromStdString(f.second)});
        return a;
    }
    static ChoiceAnswer notRun(const QStringList &paths)
    {
        ChoiceAnswer a;
        a.ran = false;
        for (const QString &p : paths)
            a.failed.push_back({p, QCoreApplication::translate("jd::RunnerBridge", "JeffDrive is not syncing right now. Try again in a moment.")});
        return a;
    }
    bool run(const std::function<void(Device &)> &task, const QStringList &)
    {
        return m_runner->runTask(task) == TaskResult::Done;
    }
    SyncRunner *m_runner;
};

} // namespace

SyncStatus RunnerBridge::toStatus(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now)
{
    using State = SyncStatus::State;
    SyncStatus s;
    s.setUp = true;
    switch (st.state) {
    case RunState::Starting: s.state = State::Starting; break;
    case RunState::Syncing: case RunState::Restoring: s.state = State::Syncing; break;
    case RunState::UpToDate: s.state = State::UpToDate; break;
    case RunState::Paused: s.state = State::Paused; break;
    case RunState::NotConnected: s.state = State::NotConnected; break;
    case RunState::NeedsAttention: s.state = State::NeedsYou; break;
    }
    s.restoring = st.state == RunState::Restoring;
    s.fileCount = qint64(st.filesKnown);
    s.filesLeft = qint64(st.filesLeft);
    s.bytesLeft = qint64(st.bytesLeft);
    s.leftIsEstimate = st.leftIsEstimate;
    s.secondsLeft = st.secondsLeft < 0 ? -1 : qint64(std::llround(st.secondsLeft));
    s.problemCount = int(std::count_if(st.problems.begin(), st.problems.end(), [](const Problem &p) { return needsThePerson(p.kind); }));
    s.heldByApp = s.state == State::Paused && st.heldByApp && !st.pausedByUser;
    if (s.state == State::Paused && st.pausedByUser && st.pausedUntilMs > 0 && now.isValid())
        s.pausedUntil = now.addMSecs(st.pausedUntilMs - runnerNowMs);
    return s;
}

RunnerBridge::RunnerBridge(SyncController *controller, Setup setup, QObject *parent)
    : QObject(parent), m_controller(controller), m_folder(setup.folder), m_comeback(nullptr)
{
    m_store = std::move(setup.store);
    m_clock = setup.runner.clock ? setup.runner.clock : realRunnerClock();
    setup.device.displayName = setup.computerName.toStdString();
    auto device = std::make_unique<Device>(*m_store, pathOf(setup.folder), pathOf(setup.stateFolder), setup.device);
    // Delete Here moves a file to the system's Trash; without this function the engine leaves every file and says so.
    device->trashFunction = setup.trash ? std::move(setup.trash) : std::function<bool(const std::filesystem::path &)>(moveFileToTrash);
    RunnerOptions opt = std::move(setup.runner);
    opt.folder = pathOf(setup.folder);
    opt.stateFolder = pathOf(setup.stateFolder);
    opt.clock = m_clock;
    // The runner calls this on its own thread: the status is copied by value and handled on this object's thread.
    opt.onStatus = [this](const RunnerStatus &st) {
        QMetaObject::invokeMethod(this, [this, st] { offer(st); }, Qt::QueuedConnection);
    };
    m_runner = std::make_unique<SyncRunner>(std::move(device), std::move(opt));

    // The engine tells the files that wait and the files held back on the runner's thread; the model lives on this one.
    m_choiceBackend = std::make_unique<RunnerChoices>(m_runner.get());
    m_comeback.setBackend(m_choiceBackend.get());
    auto listOf = [](const std::vector<std::string> &paths) {
        QStringList out;
        for (const std::string &p : paths) out << QString::fromStdString(p);
        return out;
    };
    m_runner->device().observer.awaitingChoice = [this, listOf](const std::vector<std::string> &paths) {
        QMetaObject::invokeMethod(this, [this, list = listOf(paths)] { m_comeback.setAwaiting(list); }, Qt::QueuedConnection);
    };
    m_runner->device().observer.notBackedUp = [this, listOf](const std::vector<std::string> &paths, const std::string &reason) {
        QMetaObject::invokeMethod(this, [this, list = listOf(paths), why = QString::fromStdString(reason)] { m_comeback.setNotBackedUp(list, why); }, Qt::QueuedConnection);
    };
    connect(&m_comeback, &ComebackModel::issuesChanged, this, [this] {   // (the cards change now, not at the next status)
        if (m_quit) return;
        m_coalescer.clear();
        deliver(m_runner->status());
    });

    m_elapsed.start();
    m_flush.setSingleShot(true);
    connect(&m_flush, &QTimer::timeout, this, &RunnerBridge::flush);
    // What shows the time ("checked 5 minutes ago") and what the runner does without saying so (a quiet poll) is looked at
    // every few seconds; the page and the controller change nothing when it says the same.
    m_refresh.setInterval(5000);
    connect(&m_refresh, &QTimer::timeout, this, [this] { offer(m_runner->status()); });

    controller->setDriven(true);
    controller->setFolder(setup.folder);
    controller->setStatus(toStatus(RunnerStatus(), 0, QDateTime()));
    connect(controller, &SyncController::pauseRequested, this, [this](const QDateTime &until) {
        qint64 ms = 0;
        if (until.isValid()) ms = m_clock->nowMs() + std::max<qint64>(1, m_controller->now().msecsTo(until));
        m_runner->pause(ms);
        // (pausing again while paused changes the end time but sends no status.) It goes out at once and anything that waited for its
        // turn is dropped: an older "syncing" must not arrive after "paused".
        m_coalescer.clear();
        deliver(m_runner->status());
    });
    connect(controller, &SyncController::resumeRequested, this, [this] { m_runner->resume(); });
}

RunnerBridge::~RunnerBridge()
{
    quit();
}

void RunnerBridge::start()
{
    m_quit = false;
    m_refresh.start();
    m_runner->start();
}

void RunnerBridge::deleteAll(qint64 shown)
{
    m_runner->deleteAll(uint64_t(shown));
}

void RunnerBridge::dismissKeptCopies()
{
    m_runner->clearKeptCopies();
    offer(m_runner->status());   // (the card goes now, not at the next status)
}

void RunnerBridge::tryAgain()
{
    m_runner->networkBack();
    m_runner->recheck();
}

bool RunnerBridge::isUrgent(const RunnerStatus &a, const RunnerStatus &b)
{
    return a.state != b.state || a.leftIsEstimate != b.leftIsEstimate || a.problems != b.problems || a.uploading != b.uploading || a.pausedByUser != b.pausedByUser ||
           a.pausedUntilMs != b.pausedUntilMs || a.heldByApp != b.heldByApp || a.retryAtMs != b.retryAtMs || a.ranOutOfWatches != b.ranOutOfWatches ||
           a.scanningWatcher != b.scanningWatcher;
}

void RunnerBridge::quit()
{
    m_quit = true;
    m_refresh.stop();
    m_flush.stop();
    if (m_marks) m_marks->stop(m_marks->removeOnQuit());   // (first: they come off on their own thread while the runner ends)
    m_runner->stop();
}

void RunnerBridge::enableMarks(const QString &stateFolder, const std::vector<std::string> &leaveOut)
{
    if (m_marks || qEnvironmentVariableIsSet("JD_NO_FILE_MARKS")) return;
    SyncRunner *runner = m_runner.get();
    const MarkSettings settings;
    m_marks = FileMarks::forDrive(m_folder.toStdString(), stateFolder.toStdString(), leaveOut,
                                  [runner, max = settings.snapshotMax] { return runner->markSnapshot(max); }, settings);
    if (m_marks) {
        m_marks->start();
        m_marks->poke();
    }
}

void RunnerBridge::stopMarks(bool remove)
{
    if (m_marks) m_marks->stop(remove);
}

void RunnerBridge::setMarksLeaveOut(const std::vector<std::string> &leaveOut)
{
    if (m_marks) m_marks->setLeaveOut(leaveOut);
}

void RunnerBridge::waitMarksStopped()
{
    if (m_marks) m_marks->waitStopped(MarkSettings().quitDeadlineMs + 500);
}

void RunnerBridge::offer(const RunnerStatus &st)
{
    if (m_quit) return;
    const qint64 t = m_elapsed.elapsed();
    const bool urgent = !m_haveDelivered || isUrgent(m_delivered, st);
    if (std::optional<RunnerStatus> now = m_coalescer.offer(st, t, urgent)) {
        deliver(*now);
    } else if (!m_flush.isActive()) {
        m_flush.start(int(m_coalescer.msUntilDue(t)) + 1);
    }
}

void RunnerBridge::flush()
{
    const qint64 t = m_elapsed.elapsed();
    if (std::optional<RunnerStatus> st = m_coalescer.take(t)) deliver(*st);
    if (m_coalescer.waiting()) m_flush.start(int(m_coalescer.msUntilDue(t)) + 1);
}

void RunnerBridge::deliver(const RunnerStatus &st)
{
    m_delivered = st;
    m_haveDelivered = true;
    apply(st);
}

void RunnerBridge::apply(const RunnerStatus &st)
{
    // A conflict copy the runner lists that was not listed before is new; the runner keeps only the newest few, so the ones it has let go
    // of are forgotten here too (a list never grows without end).
    QList<ConflictCopy> fresh;
    std::set<std::pair<std::string, std::string>> listed;
    for (const Problem &p : st.problems) {
        if (p.kind != ProblemKind::ConflictKept) continue;
        const auto key = std::make_pair(p.path, p.otherPath);
        listed.insert(key);
        if (m_seenConflicts.count(key)) continue;
        const QString copy = QString::fromStdString(p.path).section(QLatin1Char('/'), -1);
        const QString original = QString::fromStdString(p.otherPath.empty() ? p.path : p.otherPath).section(QLatin1Char('/'), -1);
        fresh.push_back({copy, original});
    }
    m_seenConflicts = std::move(listed);
    QStringList recent;
    for (const RecentChange &c : st.recent) {
        if (recent.size() >= 10) break;
        recent << m_folder + QLatin1Char('/') + QString::fromStdString(c.path);
    }
    if (recent != m_controller->recentFiles()) m_controller->setRecentFiles(recent);
    if (m_marks) m_marks->poke();
    SyncStatus status = m_tracker.update(st, m_clock->nowMs(), m_controller->now());
    status.exporting = m_exporting && status.restoring;
    for (Issue &i : m_comeback.issues()) status.issues.push_back(std::move(i));   // (files that wait for a choice, are held back, or stayed)
    if (status != m_controller->status()) m_controller->setStatus(status);
    if (!fresh.isEmpty()) Q_EMIT conflictCopiesKept(fresh);
}

std::unique_ptr<RunnerBridge> RunnerBridge::open(SyncController *controller, const DriveConfig &config, const QString &stateFolder,
                                                   const StoreTuning &tuning)
{
    auto fail = [&](SyncStatus::State state, IssueKind why = IssueKind::Other) -> std::unique_ptr<RunnerBridge> {
        SyncStatus s;
        s.setUp = true;
        s.state = state;
        s.problemCount = state == SyncStatus::State::NeedsYou ? 1 : 0;
        if (state == SyncStatus::State::NeedsYou) {
            Issue issue;   // (kind Other unless told: the page says something is stopping it)
            issue.kind = why;
            s.issues.push_back(issue);
        }
        controller->setStatus(s);
        return nullptr;
    };
    if (config.secretError != SecretError::None || config.secretKey.isEmpty() || config.accessKey.isEmpty()) return fail(SyncStatus::State::NeedsYou);
    if (config.locked()) return fail(SyncStatus::State::NeedsYou);
    QString error;
    std::unique_ptr<ObjectStore> store = makeStore(config, &error, tuning);
    if (!store) {
        qWarning("JeffDrive: the storage settings cannot be used: %s", qPrintable(error));
        return fail(SyncStatus::State::NeedsYou);
    }
    Setup setup;
    if (!config.driveKey.isEmpty()) {
        DriveKey key;
        uint64_t sequence = 0;
        if (!unpackDriveKey(config.driveKey, key, sequence)) return fail(SyncStatus::State::NeedsYou);
        setup.device.crypto = OwnedCrypto::make(key, sequence);
    } else if (!config.passphrase.isEmpty()) {
        // (This asks the bucket on the calling thread; the setup slice moves it off.)
        const KeyResult k = openWithPassphrase(*store, config.passphrase.toStdString());
        if (k.error == KeyError::Unsupported) return fail(SyncStatus::State::NeedsYou, IssueKind::DriveTooNew);
        if (!k.ok()) return fail(k.error == KeyError::Store ? SyncStatus::State::NotConnected : SyncStatus::State::NeedsYou);
        setup.device.crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
    }
    setup.store = std::move(store);
    setup.device.upgradeKeyObject = true;   // the first open by this build brings the key object up to date (docs/format.md)
    setup.device.transfers = tuning.transfers;
    setup.device.leaveOut = tuning.leaveOut;
    setup.folder = config.folder;
    setup.stateFolder = stateFolder;
    setup.computerName = config.computerName;
    return std::make_unique<RunnerBridge>(controller, std::move(setup));
}

} // namespace jd
