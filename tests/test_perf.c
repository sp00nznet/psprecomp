/* The performance log's per-second line, driven with a synthetic clock. */
#include "psprecomp/hle.h"
#include "psprecomp/perf.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, message) do { if (!(c)) { \
    printf("FAIL line %d: %s\n", __LINE__, message); failures++; } } while (0)

int main(void) {
    if (psp_mem_init() != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();
    char line[256];
    uint64_t t = 5000000;
    CHECK(!psp_perf_sample(t, line, sizeof line), "the first frame only sets the baseline");
    int got = 0;
    for (int i = 1; i <= 60; i++) {
        psp_hle_call(0xDEADBEEFu);             /* one firmware call per frame */
        got = psp_perf_sample(t + (uint64_t)i * 16667u, line, sizeof line);
        CHECK(got == (i == 60), "a line appears once a second has passed, and only then");
    }
    CHECK(strstr(line, "perf[1]:") && strstr(line, "vblank/s=60.0") && strstr(line, "calls/s=60 "),
          "60 frames and 60 calls in a second");
    printf("perf: %d failures\n", failures);
    psp_mem_free();
    return failures ? 1 : 0;
}
