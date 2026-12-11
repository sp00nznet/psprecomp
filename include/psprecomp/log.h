/* psprecomp -- diagnostic output.
 *
 * Nothing the runtime prints for diagnosis reaches the terminal by default; only
 * psp_fatal() does. Logging is switched on with PSPRECOMP_LOG=1, by a host calling
 * psp_log_enable(1), or by any PSPRECOMP_TRACE_* variable (setting a trace asks to
 * see it).
 *
 * With logging off, complete lines are still handed to the line hook, so a host
 * can keep a "last log lines" ring for a crash report. With logging on they go to
 * stderr (stdout for psp_out). Output of other libraries is never touched. */
#ifndef PSPRECOMP_LOG_H
#define PSPRECOMP_LOG_H

#include <stddef.h>
#include <stdio.h>

#ifdef __GNUC__
#  define PSP_LOG_FMT(a, b) __attribute__((format(printf, a, b)))
#else
#  define PSP_LOG_FMT(a, b)
#endif

#ifdef __cplusplus
extern "C" {
#endif

int  psp_log_enabled(void);
void psp_log_enable(int on);
void psp_log_set_line_hook(void (*fn)(const char *line, size_t n));

void psp_log(const char *fmt, ...) PSP_LOG_FMT(1, 2);    /* diagnostics (what went to stderr) */
void psp_out(const char *fmt, ...) PSP_LOG_FMT(1, 2);    /* diagnostics (what went to stdout) */
void psp_fatal(const char *fmt, ...) PSP_LOG_FMT(1, 2);  /* always printed, to stderr */
void psp_log_putc(int c);
void psp_log_puts(const char *s);
FILE *psp_log_stream(void);   /* stderr when logging is on, else a stream that discards: for dump functions */

#ifdef __cplusplus
}
#endif
#endif
