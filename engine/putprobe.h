// Two stamps for the speed tool's per-put records (measurement only; nothing decides anything from them).
// Each is set by the thread that is about to put, and read in the network layer under the same call, so a
// pack's job and a raw put can say when their bytes became ready and when the store was called.
#pragma once
#include <chrono>

namespace jd {

// Seconds on the steady clock (HttpTiming's startS and endS, and the stamps below).
inline double steadySeconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// steadySeconds() when the pack (or raw object) being put became ready to send; 0 when nobody said.
inline thread_local double gPutReadyS = 0;
// steadySeconds() when the store's put was entered (the tool's store sets it); 0 when nobody said.
inline thread_local double gPutCallS = 0;

}  // namespace jd
