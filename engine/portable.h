// Small wrappers for the C library calls that are spelled one way on Linux and macOS and another on Windows (MinGW has no
// gmtime_r or setenv). Behavior on Linux is exactly the plain POSIX call.
#pragma once
#include <cstdlib>
#include <ctime>

namespace jd {

// `t` (seconds since 1970 UTC) broken down in UTC. False if the time cannot be represented.
inline bool utcTm(std::time_t t, std::tm &out) {
#ifdef _WIN32
    return gmtime_s(&out, &t) == 0;
#else
    return gmtime_r(&t, &out) != nullptr;
#endif
}

// Sets (or, with a null value, removes) an environment variable of this process.
inline void setEnv(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");   // an empty value removes the variable
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

}  // namespace jd
