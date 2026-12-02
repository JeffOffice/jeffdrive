// Two stamps for the speed tool's per-put records (measurement only; nothing decides anything from them).
// Each is set by the thread that is about to put, and read in the network layer under the same call, so a
// pack's job and a raw put can say when their bytes became ready and when the store was called.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>

namespace jd {

// Seconds on the steady clock (HttpTiming's startS and endS, and the stamps below).
inline double steadySeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// steadySeconds() when the pack (or raw object) being put became ready to send; 0 when nobody said.
inline thread_local double gPutReadyS = 0;
// steadySeconds() when the store's put was entered (the tool's store sets it); 0 when nobody said.
inline thread_local double gPutCallS = 0;

// For the speed tool's per-get records (measurement only). steadySeconds() when the fetch thread began the fetch
// it is about to ask for (so a pack read waiting for a slot shows as idle with work waiting); 0 when nobody said.
inline thread_local double gGetReadyS = 0;
// Seconds this thread spent opening and writing replies itself (no other thread does) since its last request began;
// the tool reads and clears it, so a request's record says how much of the idle before it was that.
inline thread_local double gGetInlineProcS = 0;

// Response body bytes that have reached this process, all downloads together, counted as each piece arrives (the
// body callback adds). The pull's connection tuner takes spans of it against the engine clock.
inline std::atomic<uint64_t> gBodyBytesArrived{0};

// Experiment switches of the speed tool; the engine's own behaviour is unchanged unless they are set.
// A pack that is wanted in one stretch is read with a plain whole-object GET, not a Range GET.
inline std::atomic<bool> gPullWholeObjects{false};
// libcurl's receive buffer in bytes (CURLOPT_BUFFERSIZE) for every request; 0: libcurl's own (16 KB).
inline std::atomic<long> gRecvBufferBytes{0};

}  // namespace jd
