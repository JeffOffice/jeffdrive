// The workers that carry the packs. A device owns one pool; every worker makes
// one store request at a time. A job is plain work (no result of its own): the
// caller keeps what it needs in a shared box and waits for the ticket.
//
// Two pools exist. The thread pool runs jobs on its own threads. The deferred
// pool runs nothing until somebody waits, and then runs the queued jobs on the
// waiting thread in the order they were submitted: no threads, so a test or the
// simulation replays exactly, and a power cut thrown from a request comes out of
// wait() where the program stands.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>

namespace jd {

class TransferPool {
public:
    using Ticket = uint64_t;
    virtual ~TransferPool() = default;
    // How many jobs may be running at once; callers keep that many in flight and no more.
    virtual size_t workers() const = 0;
    virtual Ticket submit(std::function<void()> job) = 0;
    // Returns when the job has finished. Once per ticket.
    virtual void wait(Ticket t) = 0;
    // The caller no longer wants the job: one not started is dropped, one running is waited for.
    virtual void discard(Ticket t) = 0;
};

constexpr int kMinTransfers = 1;
constexpr int kMaxTransfers = 16;
constexpr int kDefaultTransfers = 4;

// `workers` is kept between kMinTransfers and kMaxTransfers.
std::shared_ptr<TransferPool> makeThreadPool(int workers);
std::shared_ptr<TransferPool> makeDeferredPool(int workers);

}  // namespace jd
