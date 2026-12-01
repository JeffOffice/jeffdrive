#pragma once
// Lets at most a few status messages a second through: the first one at once, then no more than one every `minGapMs`, and
// the newest one waiting is never lost. Pure: the time is handed in (milliseconds on any steady clock).

#include <cstdint>
#include <optional>
#include <utility>

namespace jd {

template <class T>
class Coalescer {
public:
    explicit Coalescer(int64_t minGapMs = 200) : m_gap(minGapMs) {}

    // Returns the message if it may be delivered now; otherwise keeps it (replacing an older one waiting). An urgent one (the
    // state changed, say) always goes at once: only a stream of the same news is thinned out.
    std::optional<T> offer(T value, int64_t nowMs, bool urgent = false)
    {
        if (m_any && !urgent && nowMs - m_last < m_gap) {
            m_pending = std::move(value);
            return std::nullopt;
        }
        m_any = true;
        m_last = nowMs;
        m_pending.reset();
        return value;
    }
    // The message waiting, once its time has come.
    std::optional<T> take(int64_t nowMs)
    {
        if (!m_pending || nowMs - m_last < m_gap) return std::nullopt;
        m_last = nowMs;
        std::optional<T> out = std::move(m_pending);
        m_pending.reset();
        return out;
    }
    // Forgets the message waiting (something newer went another way).
    void clear() { m_pending.reset(); }
    bool waiting() const { return m_pending.has_value(); }
    // Milliseconds until the waiting message may go (0 when it may now or none waits).
    int64_t msUntilDue(int64_t nowMs) const
    {
        if (!m_pending) return 0;
        const int64_t left = m_gap - (nowMs - m_last);
        return left > 0 ? left : 0;
    }

private:
    int64_t m_gap;
    bool m_any = false;
    int64_t m_last = 0;
    std::optional<T> m_pending;
};

} // namespace jd
