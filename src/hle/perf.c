/* psprecomp -- performance log. See include/psprecomp/perf.h. */
#include "psprecomp/perf.h"
#include "psprecomp/hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

static int      g_init, g_on;
static int      g_lines;
static uint64_t g_last_us, g_frames, g_calls, g_switches, g_parks;

static uint64_t now_us(void) {
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e6 / (double)f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
#endif
}

void psp_perf_enable(int on) { g_init = 1; g_on = on; }

int psp_perf_sample(uint64_t t, char *out, size_t cap) {
    if (!g_last_us) {               /* the first frame only sets the baseline */
        g_last_us = t;
        g_calls = psp_hle_calls_total();
        g_switches = psp_threadman_switches();
        g_parks = psp_threadman_parks();
        return 0;
    }
    g_frames++;
    if (t - g_last_us < 1000000u) return 0;
    double sec = (double)(t - g_last_us) / 1e6;
    uint64_t calls = psp_hle_calls_total(), sw = psp_threadman_switches(), pk = psp_threadman_parks();
    snprintf(out, cap, "perf[%d]: vblank/s=%.1f calls/s=%.0f switches/s=%.0f parks/s=%.0f\n",
             ++g_lines, (double)g_frames / sec, (double)(calls - g_calls) / sec,
             (double)(sw - g_switches) / sec, (double)(pk - g_parks) / sec);
    g_last_us = t; g_frames = 0; g_calls = calls; g_switches = sw; g_parks = pk;
    return 1;
}

void psp_perf_frame(void) {
    if (!g_init) { const char *e = getenv("PSPRECOMP_PERF"); psp_perf_enable(e && *e && strcmp(e, "0")); }
    if (!g_on) return;
    char line[256];
    if (psp_perf_sample(now_us(), line, sizeof line)) { fputs(line, stderr); fflush(stderr); }
}
