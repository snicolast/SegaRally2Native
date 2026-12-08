// Seconds from a fixed origin (QueryPerformanceCounter): one clock for the
// game thread, the window and the presenter, so their times can be compared
// (the frame log mixes them)
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>

inline double qpc_seconds() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) / double(freq.QuadPart);
}

// A [boot] sub-step (the launch's timing log): its time since `from`, which
// moves on to now
inline void boot_step(const char* what, double& from) {
    double now = qpc_seconds();
    printf("[boot]   - %-24s %6.0f ms\n", what, (now - from) * 1000);
    from = now;
}
