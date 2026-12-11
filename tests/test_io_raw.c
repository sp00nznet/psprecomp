/* Raw UMD sectors served from an extracted container. Synthetic fixtures only. */
#include "psprecomp/hle.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, message) do { if (!(c)) { \
    printf("FAIL line %d: %s\n", __LINE__, message); failures++; } } while (0)

#define PATH 0x08850000u
#define STAT 0x08851000u
#define IN   0x08852000u
#define BUF  0x08860000u

static uint32_t call6(uint32_t nid, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t t0, uint32_t t1) {
    psp_cpu.r[PSP_REG_A0] = a0; psp_cpu.r[PSP_REG_A1] = a1;
    psp_cpu.r[PSP_REG_A2] = a2; psp_cpu.r[PSP_REG_A3] = a3;
    psp_cpu.r[PSP_REG_T0] = t0; psp_cpu.r[PSP_REG_T1] = t1;
    psp_hle_call(nid);
    return psp_cpu.r[PSP_REG_V0];
}
#define NID_OPEN    0x109F50BCu
#define NID_CLOSE   0x810C4BC3u
#define NID_READ    0x6A638D83u
#define NID_LSEEK   0x27EB27B8u
#define NID_GETSTAT 0xACE946E8u
#define NID_IOCTL   0x63632449u

static void put(uint32_t at, const char *s) { psp_mem_write_block(at, s, strlen(s) + 1); }

static uint32_t open_path(const char *p) { put(PATH, p); return call6(NID_OPEN, PATH, 1, 0, 0, 0, 0); }

/* Seek the raw device with the ioctl and read one sector; returns its first byte. */
static int sector_at(uint32_t fd, uint32_t lba) {
    psp_write32(IN, lba); psp_write32(IN + 4, 0);
    CHECK(call6(NID_IOCTL, fd, 0x01F100A6u, IN, 16, 0, 0) == 0, "ioctl seek");
    psp_write32(IN, 1);
    uint32_t n = call6(NID_IOCTL, fd, 0x01F30003u, IN, 4, BUF, 2048);
    return n == 1 ? psp_read8(BUF) : -1;
}

int main(void) {
    if (psp_mem_init() != 0) return 1;
    if (psp_mem_map_module(0, 4096) != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();
    psp_io_set_root(PSP_TEST_IO_ROOT);          /* disc/PSP_GAME/DATA.BIN = A B C sectors at LBA 100 */

    put(PATH, "disc0:/PSP_GAME/DATA.BIN");
    CHECK(call6(NID_GETSTAT, PATH, STAT, 0, 0, 0, 0) == 0, "getstat");
    CHECK(psp_read32(STAT + 8) == 3 * 2048 && psp_read32(STAT + 64) == 100 && psp_read32(STAT + 68) == 0,
          "size and start LBA (st_private[0]) are reported");

    uint32_t fd = open_path("umd0:");
    CHECK((int32_t)fd >= 3, "umd0: opens as a raw handle");
    CHECK(sector_at(fd, 100) == 'A' && sector_at(fd, 101) == 'B' && sector_at(fd, 102) == 'C',
          "ioctl seek+read serves sectors from the container");
    CHECK(call6(NID_LSEEK, fd, 0, 101, 0, 0, 0) == 101, "lseek moves in sectors");
    CHECK(call6(NID_READ, fd, BUF, 2048, 0, 0, 0) == 2048 && psp_read8(BUF) == 'B', "read serves the sector at the cursor");
    CHECK(call6(NID_READ, fd, BUF, 2048, 0, 0, 0) == 2048 && psp_read8(BUF) == 'C', "and the cursor advanced");
    CHECK(sector_at(fd, 50) == -1, "a sector before every container reads nothing");
    CHECK(call6(NID_CLOSE, fd, 0, 0, 0, 0, 0) == 0, "close");

    /* Another disc root: its own files and its own LBA table. */
    psp_io_set_disc_root(PSP_TEST_IO_ROOT2);
    put(PATH, "disc0:/PSP_GAME/DATA.BIN");
    CHECK(call6(NID_GETSTAT, PATH, STAT, 0, 0, 0, 0) == 0 && psp_read32(STAT + 64) == 7,
          "the disc root's LBA table replaces the root's");
    fd = open_path("umd0:/");
    CHECK(sector_at(fd, 7) == 'X', "the raw device reads the disc root's container");
    call6(NID_CLOSE, fd, 0, 0, 0, 0, 0);
    fd = open_path("disc0:/PSP_GAME/DATA.BIN");
    CHECK((int32_t)fd >= 3 && call6(NID_READ, fd, BUF, 4, 0, 0, 0) == 4 && psp_read8(BUF) == 'X',
          "disc0: files come from the disc root too");
    call6(NID_CLOSE, fd, 0, 0, 0, 0, 0);

    psp_io_set_disc_root(NULL);
    put(PATH, "disc0:/PSP_GAME/DATA.BIN");
    CHECK(call6(NID_GETSTAT, PATH, STAT, 0, 0, 0, 0) == 0 && psp_read32(STAT + 64) == 100, "NULL goes back to the root");

    psp_io_reset();
    psp_mem_free();
    printf("io_raw: %d failures\n", failures);
    return failures ? 1 : 0;
}
