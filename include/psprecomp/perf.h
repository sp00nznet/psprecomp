/* psprecomp -- performance log (PSPRECOMP_PERF=1).
 *
 * One line per second on stderr, written from the guest's vblank wait, for
 * diagnosing a slow run on a machine nobody can attach a debugger to:
 *
 *   perf[3]: vblank/s=59.9 calls/s=18234 switches/s=121 parks/s=130
 *
 * No thread, nothing when off (one flag test per vblank). Requested lines go to
 * stderr whether or not psp_log is enabled (log.h). */
#ifndef PSPRECOMP_PERF_H
#define PSPRECOMP_PERF_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Turn the log on (also done by PSPRECOMP_PERF=1, read at the first vblank). */
void psp_perf_enable(int on);

/* Called once per guest vblank. */
void psp_perf_frame(void);

/* The same step with the clock given, so a test can drive it: counts one frame
 * at now_us and, when a second has passed since the last line, writes the line
 * into out and returns 1. */
int psp_perf_sample(uint64_t now_us, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
