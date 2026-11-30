#pragma once
// "Test This Bucket": the engine's checks (engine/buckettest.h), run off the window's thread with progress and cancel,
// and told in the design's plain sentences. A run leaves nothing in the bucket, a cancelled one included.

#include "bucketoutcome.h"

#include <QObject>
#include <atomic>
#include <functional>
#include <memory>
#include <thread>

namespace jd {

struct BucketHooks;   // bucketcheck_hooks.h (it needs the engine's headers, which this one keeps out of the moc files)

class BucketCheck : public QObject {
    Q_OBJECT
public:
    BucketCheck(const BucketHooks &hooks, QObject *parent = nullptr);
    explicit BucketCheck(QObject *parent = nullptr);   // the real network and the real clock
    ~BucketCheck() override;   // cancels, and waits for the clean-up

    // Starts on a thread of its own; `progress` and `finished` come on this object's thread.
    void start(const StorageSettings &settings, const QString &prefix, const QString &company);
    void cancel();             // from any thread; the run stops at its next request and removes what it wrote
    bool running() const { return m_running; }

    // The same, on the calling thread. `progress(done, total)` is called on it too; cancelling from inside it is fine.
    static BucketOutcome run(const BucketRequest &request, const BucketHooks &hooks, const std::function<void(int, int)> &progress,
                             const std::atomic<bool> &cancelled);

Q_SIGNALS:
    void progress(int done, int total);
    void finished(const jd::BucketOutcome &outcome);

private:
    std::shared_ptr<const BucketHooks> m_hooks;
    std::thread m_thread;
    std::atomic<bool> m_cancel{false};
    bool m_running = false;
};

} // namespace jd
