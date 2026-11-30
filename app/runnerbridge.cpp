#include "runnerbridge.h"

#include "drivestore.h"
#include "synccontroller.h"

#include "drivekey.h"
#include "driveconfig.h"

#include <QMetaObject>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace jd {

namespace {

std::filesystem::path pathOf(const QString &p) { return std::filesystem::u8path(p.toStdString()); }

// What only the person can fix (the runner's own list: a retry, a wait, or a note is not one).
bool needsThePerson(ProblemKind k)
{
    return k == ProblemKind::AccessDenied || k == ProblemKind::DiskFull || k == ProblemKind::DamagedPiece ||
           k == ProblemKind::NameNotAllowedHere || k == ProblemKind::FolderMissing || k == ProblemKind::Other;
}

} // namespace

SyncStatus RunnerBridge::toStatus(const RunnerStatus &st, qint64 runnerNowMs, const QDateTime &now)
{
    using State = SyncStatus::State;
    SyncStatus s;
    s.setUp = true;
    switch (st.state) {
    case RunState::Starting:
    case RunState::Syncing: s.state = State::Syncing; break;
    case RunState::UpToDate: s.state = State::UpToDate; break;
    case RunState::Paused: s.state = State::Paused; break;
    case RunState::NotConnected: s.state = State::NotConnected; break;
    case RunState::NeedsAttention: s.state = State::NeedsYou; break;
    }
    s.fileCount = qint64(st.filesKnown);
    s.filesLeft = qint64(st.filesLeft);
    s.bytesLeft = qint64(st.bytesLeft);
    s.leftIsEstimate = st.leftIsEstimate;
    s.secondsLeft = st.secondsLeft < 0 ? -1 : qint64(std::llround(st.secondsLeft));
    s.problemCount = int(std::count_if(st.problems.begin(), st.problems.end(), [](const Problem &p) { return needsThePerson(p.kind); }));
    if (s.state == State::Paused && st.pausedByUser && st.pausedUntilMs > 0 && now.isValid())
        s.pausedUntil = now.addMSecs(st.pausedUntilMs - runnerNowMs);
    return s;
}

RunnerBridge::RunnerBridge(SyncController *controller, Setup setup, QObject *parent)
    : QObject(parent), m_controller(controller), m_folder(setup.folder)
{
    m_store = std::move(setup.store);
    m_clock = setup.runner.clock ? setup.runner.clock : realRunnerClock();
    setup.device.displayName = setup.computerName.toStdString();
    auto device = std::make_unique<Device>(*m_store, pathOf(setup.folder), pathOf(setup.stateFolder), setup.device);
    RunnerOptions opt = std::move(setup.runner);
    opt.folder = pathOf(setup.folder);
    opt.stateFolder = pathOf(setup.stateFolder);
    opt.clock = m_clock;
    // The runner calls this on its own thread: the status is copied by value and handled on this object's thread.
    opt.onStatus = [this](const RunnerStatus &st) {
        QMetaObject::invokeMethod(this, [this, st] { apply(st); }, Qt::QueuedConnection);
    };
    m_runner = std::make_unique<SyncRunner>(std::move(device), std::move(opt));

    controller->setDriven(true);
    controller->setFolder(setup.folder);
    controller->setStatus(toStatus(RunnerStatus(), 0, QDateTime()));
    connect(controller, &SyncController::pauseRequested, this, [this](const QDateTime &until) {
        qint64 ms = 0;
        if (until.isValid()) ms = m_clock->nowMs() + std::max<qint64>(1, m_controller->now().msecsTo(until));
        m_runner->pause(ms);
        apply(m_runner->status());   // (pausing again while paused changes the end time but sends no status)
    });
    connect(controller, &SyncController::resumeRequested, this, [this] { m_runner->resume(); });
}

RunnerBridge::~RunnerBridge()
{
    quit();
}

void RunnerBridge::start()
{
    m_runner->start();
}

void RunnerBridge::quit()
{
    m_runner->stop();
}

void RunnerBridge::apply(const RunnerStatus &st)
{
    QStringList recent;
    for (const RecentChange &c : st.recent) {
        if (recent.size() >= 10) break;
        recent << m_folder + QLatin1Char('/') + QString::fromStdString(c.path);
    }
    if (recent != m_controller->recentFiles()) m_controller->setRecentFiles(recent);
    m_controller->setStatus(toStatus(st, m_clock->nowMs(), m_controller->now()));
}

std::unique_ptr<RunnerBridge> RunnerBridge::open(SyncController *controller, const DriveConfig &config, const QString &stateFolder)
{
    auto fail = [&](SyncStatus::State state) -> std::unique_ptr<RunnerBridge> {
        SyncStatus s;
        s.setUp = true;
        s.state = state;
        s.problemCount = state == SyncStatus::State::NeedsYou ? 1 : 0;
        controller->setStatus(s);
        return nullptr;
    };
    if (config.secretError != SecretError::None || config.secretKey.isEmpty() || config.accessKey.isEmpty()) return fail(SyncStatus::State::NeedsYou);
    if (config.locked()) return fail(SyncStatus::State::NeedsYou);
    QString error;
    std::unique_ptr<ObjectStore> store = makeStore(config, &error);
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
        if (!k.ok()) return fail(k.error == KeyError::Store ? SyncStatus::State::NotConnected : SyncStatus::State::NeedsYou);
        setup.device.crypto = OwnedCrypto::make(k.drive.key, k.drive.sequence);
    }
    setup.store = std::move(store);
    setup.folder = config.folder;
    setup.stateFolder = stateFolder;
    setup.computerName = config.computerName;
    return std::make_unique<RunnerBridge>(controller, std::move(setup));
}

} // namespace jd
