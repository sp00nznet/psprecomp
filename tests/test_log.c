/* Diagnostics are quiet by default and reach a host's line hook either way. */
#include "psprecomp/hle.h"
#include "psprecomp/log.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, message) do { if (!(c)) { \
    printf("FAIL line %d: %s\n", __LINE__, message); failures++; } } while (0)

static char lines[8][256];
static int nlines;
static void hook(const char *s, size_t n) {
    if (nlines < 8 && n < sizeof lines[0]) { memcpy(lines[nlines], s, n); lines[nlines++][n] = 0; }
}

static uint32_t hooked_nid;
static const char *hooked_name;
static int hooked;
static void trace_hook(uint32_t nid, const char *name) { hooked_nid = nid; hooked_name = name; hooked++; }

int main(void) {
    CHECK(!psp_log_enabled(), "logging is off unless PSPRECOMP_LOG or a PSPRECOMP_TRACE_* asks for it");
    CHECK(psp_log_stream() != stderr, "dump functions get a stream that discards");

    psp_log_set_line_hook(hook);
    psp_log("a %d\nb", 1);
    CHECK(nlines == 1 && !strcmp(lines[0], "a 1"), "a complete line reaches the hook, a partial one waits");
    psp_log("\n");
    CHECK(nlines == 2 && !strcmp(lines[1], "b"), "the partial line completes");

    /* The runtime reports through psp_log, not straight to stderr. */
    if (psp_mem_init() != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();
    nlines = 0;
    psp_hle_call(0xDEADBEEFu);
    CHECK(nlines >= 1 && strstr(lines[0], "unimplemented firmware call"),
          "an unimplemented firmware call is logged through the hook");

    /* A host can observe every firmware call (name is NULL when unimplemented). */
    psp_hle_trace_hook = trace_hook;
    psp_hle_call(0xDEADBEEFu);
    CHECK(hooked == 1 && hooked_nid == 0xDEADBEEFu && !hooked_name, "the hook sees an unimplemented call by NID");
    psp_hle_call(0x293B45B8u);
    CHECK(hooked == 2 && hooked_name && !strcmp(hooked_name, "sceKernelGetThreadId"),
          "and an implemented one by name");
    psp_hle_trace_hook = NULL;
    psp_mem_free();

    psp_log_enable(1);
    CHECK(psp_log_enabled() && psp_log_stream() == stderr, "psp_log_enable(1) turns it on");
    psp_log_enable(0);
    CHECK(!psp_log_enabled(), "and off");
    printf("log: %d failures\n", failures);
    return failures ? 1 : 0;
}
