/* sceMpeg / scePsmfPlayer: the simulated player's state machine only.
 * No media is read: the point of these checks is the order the guest's calls
 * are accepted in, and that a handle this module never handed out is refused. */
#include "psprecomp/hle.h"
#include "psprecomp/dispatch.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, s) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, s); failures++; } } while (0)

#define OUT       0x08A00000u   /* player structure, first word = handle */
#define VIDEO     0x08A00100u   /* PsmfVideoData out */
#define PATHSTR   0x08A00200u

#define NID_MPEG_INIT 0x682A619Bu
#define NID_CREATE    0x235D8787u
#define NID_DELETE    0x9B71A274u
#define NID_SETPSMF   0x3D6D25A9u
#define NID_START     0x95A84EE5u
#define NID_UPDATE    0xA0B8CA55u
#define NID_STATUS    0xF8EF08A6u
#define NID_VIDEO     0x46F61F8Bu
#define NID_AUDIOSIZE 0x3EA82A4Bu
#define NID_STOP      0x1078C008u

#define STATUS_PLAYING  4u      /* PSMF_PLAYER_STATUS_PLAYING */

static uint32_t call4(uint32_t nid, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    psp_cpu.r[PSP_REG_A0] = a0;
    psp_cpu.r[PSP_REG_A1] = a1;
    psp_cpu.r[PSP_REG_A2] = a2;
    psp_cpu.r[PSP_REG_A3] = a3;
    psp_hle_call(nid);
    return psp_cpu.r[PSP_REG_V0];
}
#define call(nid, a0, a1) call4((nid), (a0), (a1), 0, 0)

static void put_str(uint32_t at, const char *s) {
    while (*s) psp_write8(at++, (uint8_t)*s++);
    psp_write8(at, 0);
}

int main(void) {
    static const char movie[] = "disc0:/PSP_GAME/USRDIR/data/movie/titledemo.pmf";

    if (psp_mem_init() != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();

    /* Without a player, every player call reports an error instead of crashing. */
    CHECK(call(NID_STATUS, OUT, 0) != 0, "status without a player is refused");
    CHECK(call(NID_VIDEO, OUT, VIDEO) != 0, "video without a player is refused");
    CHECK(call(NID_START, OUT, 0) != 0, "start without a player is refused");

    CHECK(call(NID_MPEG_INIT, 0, 0) == 0, "sceMpegInit succeeds");

    /* scePsmfPlayerCreate plants the handle the guest will pass back. */
    CHECK(call(NID_CREATE, OUT, 0) == 0, "create succeeds");
    CHECK(psp_read32(OUT) != 0, "handle written into the guest structure");
    CHECK(call(NID_CREATE, OUT, 0) != 0, "a second player is refused");
    CHECK(call(NID_AUDIOSIZE, OUT, 0) == 8192, "GetAudioOutSize reports its buffer");

    /* The order matters: Start before SetPsmf is a status error, not a crash. */
    CHECK(call(NID_START, OUT, 0) != 0, "start before SetPsmf is refused");
    put_str(PATHSTR, movie);
    CHECK(call(NID_SETPSMF, OUT, PATHSTR) == 0, "SetPsmf accepts a path");
    CHECK(call(NID_START, OUT, 0) == 0, "start after SetPsmf succeeds");
    CHECK(call(NID_STATUS, OUT, 0) == STATUS_PLAYING, "status is PLAYING once started");

    /* The frames are black, but they are real guest memory with a plausible header. */
    psp_write32(VIDEO, 0xDEADBEEFu);
    CHECK(call(NID_VIDEO, OUT, VIDEO) == 0, "GetVideoData returns a frame");
    CHECK(psp_read32(VIDEO) != 0xDEADBEEFu, "GetVideoData filled the structure");
    CHECK(psp_read32(VIDEO + 4) != 0, "the frame buffer is a guest address");

    /* Updating past the frame count ends the movie; the status has to say so. */
    for (int i = 0; i < 200; i++) call(NID_UPDATE, OUT, 0);
    CHECK(call(NID_STATUS, OUT, 0) != STATUS_PLAYING, "the movie ends after its frames");

    /* A handle that was never handed out is refused rather than trusted. */
    CHECK(call(NID_STATUS, 0x08A0F000u, 0) != 0, "a foreign handle is refused");
    CHECK(call(NID_STOP, OUT, 0) == 0, "stop is accepted");
    CHECK(call(NID_DELETE, OUT, 0) == 0, "delete succeeds");
    CHECK(psp_read32(OUT) == 0, "handle cleared in the guest structure");
    CHECK(call(NID_STATUS, OUT, 0) != 0, "no player after delete");

    if (failures) { printf("psmf: %d check(s) failed\n", failures); return 1; }
    printf("psmf: all checks passed\n");
    return 0;
}
