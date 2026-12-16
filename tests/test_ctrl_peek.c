/* sceCtrlPeekBufferPositive: reads the pad without consuming the buffer. */
#include "psprecomp/hle.h"
#include "psprecomp/dispatch.h"
#include <stdio.h>

static int failures;
#define CHECK(c, s) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, s); failures++; } } while (0)
#define CROSS 0x4000u
#define BUF 0x08851004u
#define PEEK 0x3A622550u
#define READ 0x1F803938u

static uint32_t call2(uint32_t nid, uint32_t a0, uint32_t a1) {
    psp_cpu.r[PSP_REG_A0] = a0;
    psp_cpu.r[PSP_REG_A1] = a1;
    psp_hle_call(nid);
    return psp_cpu.r[PSP_REG_V0];
}

int main(void) {
    if (psp_mem_init() != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();
    psp_misc_reset();
    psp_ctrl_set(CROSS, 128, 128);

    /* Peek twice: the button is reported both times and the timestamp holds. */
    CHECK(call2(PEEK, BUF, 1) == 1, "peek returns the sample count");
    uint32_t s1 = psp_read32(BUF);
    CHECK(psp_read32(BUF + 4) == CROSS, "peek reports the held button");
    CHECK(call2(PEEK, BUF, 1) == 1, "peek again");
    CHECK(psp_read32(BUF + 4) == CROSS, "the sample was not consumed");
    CHECK(psp_read32(BUF) == s1, "peek does not advance the frame");

    /* Read consumes: the following sample carries a later timestamp. */
    CHECK(call2(READ, BUF, 1) == 1, "read returns the sample count");
    CHECK(call2(READ, BUF, 1) == 1, "read again");
    CHECK(psp_read32(BUF) != s1, "read advances the frame");

    if (failures) { printf("ctrl_peek: %d check(s) failed\n", failures); return 1; }
    printf("ctrl_peek: all checks passed\n");
    return 0;
}
