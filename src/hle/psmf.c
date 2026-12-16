/* psprecomp — sceMpeg / scePsmfPlayer (Media Engine video playback).
 *
 * LocoRoco plays its title movies through Sony's PSMF player, which decodes on
 * the Media Engine. A user-space recompilation can neither run that code nor map
 * it, so this is a *simulated* player rather than a decoder: it keeps the state
 * machine the guest drives (INIT -> STANDBY -> PLAYING -> PLAYING_FINISHED),
 * hands back the shapes the guest checks (a player id where the guest keeps it,
 * an audio-out size, video frames pointing at a black buffer) and advances one
 * frame per Update. What the guest does not get is the film: the frames are
 * black and the audio is silence.
 *
 * The trade is stated rather than hidden, because the alternative is worse: with
 * no handler at all the runtime answered 0 (success) to every call and left the
 * guest's player structure untouched, so LocoRoco created a player, found an
 * uninitialised structure, and gave up (Create twice, then Delete/ReleasePsmf/
 * MpegFinish) without ever reaching the movie element of its title scene.
 *
 * The player id has to live in the guest structure's first word: Sony's own
 * library looks a player up by that word, so the guest reads it back and passes
 * the same address to every later call.
 */

#include "psprecomp/hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PSMF_ID         0x00050001u
#define PSMF_AUDIO_OUT  8192u            /* what GetAudioOutSize reports */
#define PSMF_WIDTH      480u
#define PSMF_HEIGHT     272u
#define PSMF_FB_BYTES   (PSMF_WIDTH * PSMF_HEIGHT * 4u)

enum {
    PSMF_STATUS_NONE     = 0x0,
    PSMF_STATUS_INIT     = 0x1,
    PSMF_STATUS_STANDBY  = 0x2,
    PSMF_STATUS_PLAYING  = 0x4,
    PSMF_STATUS_ERROR    = 0x100,
    PSMF_STATUS_FINISHED = 0x200,
};

#define PSMF_ERR_INVALID_STATUS 0x80618001u
#define PSMF_ERR_INVALID_PARAM  0x80618005u

static struct {
    uint32_t id;         /* id written in the guest structure, 0 = none */
    uint32_t player;     /* guest address of that structure */
    int      status;
    uint32_t step;       /* frames advanced by Update */
    uint32_t frames;     /* length of the simulated movie */
    uint32_t framebuf;   /* guest buffer handed out as displaybuf */
} g_psmf;

/* PSPRECOMP_TRACE_PSMF=1 logs the first PSMF_LOG_BUDGET calls with their
 * arguments and the status the player is left in: the quickest answer to "which
 * step did the guest give up at". The budget exists because the guest polls
 * GetCurrentStatus/GetVideoData in a tight loop -- a full trace of one run wrote
 * 4.7 GB of log and filled the disk. */
#define PSMF_LOG_BUDGET 400u
static unsigned g_psmf_log_left = PSMF_LOG_BUDGET;
static int psmf_trace(void) {
    static int t = -1;
    if (t < 0) t = getenv("PSPRECOMP_TRACE_PSMF") != NULL;
    return t;
}
#define PSMF_LOG(...) do { if (psmf_trace() && g_psmf_log_left) { g_psmf_log_left--; fprintf(stderr, __VA_ARGS__); } } while (0)

static uint32_t movie_frames(void) {
    static uint32_t n;
    if (!n) {
        const char *e = getenv("PSPRECOMP_PSMF_FRAMES");
        n = e ? (uint32_t)strtoul(e, NULL, 0) : 150u;
        if (!n) n = 150u;
    }
    return n;
}

void psp_psmf_init(void) {
    memset(&g_psmf, 0, sizeof g_psmf);
    g_psmf.frames = movie_frames();
}

/* The guest keeps the id in its own structure; a call carrying another address
 * is not this player and must not be answered as if it were. */
static int player_matches(uint32_t addr) {
    if (!addr || !g_psmf.id) return 0;
    if (g_psmf.player && addr != g_psmf.player) return 0;
    return psp_read32(addr) == g_psmf.id;
}

static void hle_MpegInit(void)   { PSMF_LOG("psmf: sceMpegInit\n"); psp_ret(0); }
static void hle_MpegFinish(void) { PSMF_LOG("psmf: sceMpegFinish\n"); psp_ret(0); }

static void hle_PlayerCreate(void) {
    uint32_t player = psp_arg(0);
    uint32_t data = psp_arg(1);
    uint32_t bufsize = data ? psp_read32(data + 4) : 0;
    uint32_t prio = data ? psp_read32(data + 8) : 0;

    PSMF_LOG("psmf: Create(player=%08X data=%08X bufSize=%08X prio=%02X)\n",
             player, data, bufsize, prio);

    if (!player) { psp_ret(PSMF_ERR_INVALID_PARAM); return; }
    if (g_psmf.id) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }   /* one at a time */

    if (!g_psmf.framebuf) {
        g_psmf.framebuf = psp_sysmem_alloc(PSMF_FB_BYTES, 0);
        if (g_psmf.framebuf)
            for (uint32_t off = 0; off < PSMF_FB_BYTES; off += 4)
                psp_write32(g_psmf.framebuf + off, 0);
    }

    g_psmf.id = PSMF_ID;
    g_psmf.player = player;
    g_psmf.status = PSMF_STATUS_INIT;
    g_psmf.step = 0;
    psp_write32(player, PSMF_ID);
    psp_ret(0);
}

static void hle_PlayerDelete(void) {
    uint32_t player = psp_arg(0);
    PSMF_LOG("psmf: Delete(%08X)\n", player);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    psp_write32(player, 0);
    g_psmf.id = 0;
    g_psmf.player = 0;
    g_psmf.status = PSMF_STATUS_NONE;
    psp_ret(0);
}

static void hle_PlayerSetPsmf(void) {
    uint32_t player = psp_arg(0);
    char path[96];
    psp_str(psp_arg(1), path, sizeof path);
    PSMF_LOG("psmf: SetPsmf(%08X \"%s\")\n", player, path);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    g_psmf.status = PSMF_STATUS_STANDBY;
    g_psmf.step = 0;
    psp_ret(0);
}

static void hle_PlayerStart(void) {
    uint32_t player = psp_arg(0);
    PSMF_LOG("psmf: Start(%08X)\n", player);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status < PSMF_STATUS_STANDBY) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    g_psmf.status = PSMF_STATUS_PLAYING;
    g_psmf.step = 0;
    psp_ret(0);
}

static void hle_PlayerUpdate(void) {
    uint32_t player = psp_arg(0);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status < PSMF_STATUS_PLAYING) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.step < 0xFFFFFFFFu) g_psmf.step++;
    if (g_psmf.step >= g_psmf.frames && g_psmf.status != PSMF_STATUS_FINISHED) {
        g_psmf.status = PSMF_STATUS_FINISHED;
        PSMF_LOG("psmf: movie finished after %u updates\n", g_psmf.step);
    }
    psp_ret(0);
}

static void hle_PlayerGetCurrentStatus(void) {
    uint32_t player = psp_arg(0);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status == PSMF_STATUS_NONE) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    PSMF_LOG("psmf: GetCurrentStatus -> %X\n", g_psmf.status);
    psp_ret((uint32_t)g_psmf.status);
}

/* PsmfVideoData: { frameWidth, displaybuf, displaypts }. The buffer is black,
 * but it is a real guest address, so a guest that hands it to the GE reads
 * pixels rather than faulting. */
static void hle_PlayerGetVideoData(void) {
    uint32_t player = psp_arg(0);
    uint32_t out = psp_arg(1);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status < PSMF_STATUS_PLAYING) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (out) {
        psp_write32(out + 0, PSMF_WIDTH);
        psp_write32(out + 4, g_psmf.framebuf);
        psp_write32(out + 8, g_psmf.step * 3003u);   /* 29.97 fps, in µs */
    }
    PSMF_LOG("psmf: GetVideoData -> fb %08X step %u\n", g_psmf.framebuf, g_psmf.step);
    psp_ret(0);
}

static void hle_PlayerGetAudioData(void) {
    uint32_t player = psp_arg(0);
    uint32_t out = psp_arg(1);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (out) for (uint32_t off = 0; off < PSMF_AUDIO_OUT; off += 4) psp_write32(out + off, 0);
    psp_ret(0);
}

static void hle_PlayerGetAudioOutSize(void) {
    uint32_t player = psp_arg(0);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    PSMF_LOG("psmf: GetAudioOutSize -> %u\n", PSMF_AUDIO_OUT);
    psp_ret(PSMF_AUDIO_OUT);
}

static void hle_PlayerGetPsmfInfo(void) {
    uint32_t player = psp_arg(0);
    uint32_t info = psp_arg(1);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (info) for (int i = 0; i < 5; i++) psp_write32(info + (uint32_t)i * 4, 0);
    psp_ret(0);
}

static void hle_PlayerStop(void) {
    uint32_t player = psp_arg(0);
    PSMF_LOG("psmf: Stop(%08X)\n", player);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status >= PSMF_STATUS_PLAYING) g_psmf.status = PSMF_STATUS_STANDBY;
    psp_ret(0);
}

static void hle_PlayerBreak(void) {
    uint32_t player = psp_arg(0);
    PSMF_LOG("psmf: Break(%08X)\n", player);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status >= PSMF_STATUS_PLAYING) g_psmf.status = PSMF_STATUS_STANDBY;
    psp_ret(0);
}

static void hle_PlayerReleasePsmf(void) {
    uint32_t player = psp_arg(0);
    PSMF_LOG("psmf: ReleasePsmf(%08X)\n", player);
    if (!player_matches(player)) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    if (g_psmf.status < PSMF_STATUS_STANDBY) { psp_ret(PSMF_ERR_INVALID_STATUS); return; }
    g_psmf.status = PSMF_STATUS_INIT;
    g_psmf.step = 0;
    psp_ret(0);
}

static void hle_PlayerConfigPlayer(void) { psp_ret(0); }

static void hle_PlayerAccept(void) { psp_ret(0); }

void psp_psmf_register(void) {
    psp_hle_register(0x682A619B, "sceMpeg", "sceMpegInit",                   hle_MpegInit);
    psp_hle_register(0x874624D6, "sceMpeg", "sceMpegFinish",                 hle_MpegFinish);

    psp_hle_register(0x235D8787, "scePsmfPlayer", "scePsmfPlayerCreate",     hle_PlayerCreate);
    psp_hle_register(0x9B71A274, "scePsmfPlayer", "scePsmfPlayerDelete",     hle_PlayerDelete);
    psp_hle_register(0x3D6D25A9, "scePsmfPlayer", "scePsmfPlayerSetPsmf",    hle_PlayerSetPsmf);
    psp_hle_register(0x95A84EE5, "scePsmfPlayer", "scePsmfPlayerStart",      hle_PlayerStart);
    psp_hle_register(0xA0B8CA55, "scePsmfPlayer", "scePsmfPlayerUpdate",     hle_PlayerUpdate);
    psp_hle_register(0xF8EF08A6, "scePsmfPlayer", "scePsmfPlayerGetCurrentStatus", hle_PlayerGetCurrentStatus);
    psp_hle_register(0x46F61F8B, "scePsmfPlayer", "scePsmfPlayerGetVideoData", hle_PlayerGetVideoData);
    psp_hle_register(0xB9848A74, "scePsmfPlayer", "scePsmfPlayerGetAudioData", hle_PlayerGetAudioData);
    psp_hle_register(0x3EA82A4B, "scePsmfPlayer", "scePsmfPlayerGetAudioOutSize", hle_PlayerGetAudioOutSize);
    psp_hle_register(0xDF089680, "scePsmfPlayer", "scePsmfPlayerGetPsmfInfo", hle_PlayerGetPsmfInfo);
    psp_hle_register(0x1078C008, "scePsmfPlayer", "scePsmfPlayerStop",       hle_PlayerStop);
    psp_hle_register(0x2BEB1569, "scePsmfPlayer", "scePsmfPlayerBreak",      hle_PlayerBreak);
    psp_hle_register(0xE792CD94, "scePsmfPlayer", "scePsmfPlayerReleasePsmf", hle_PlayerReleasePsmf);
    psp_hle_register(0x1E57A8E7, "scePsmfPlayer", "scePsmfPlayerConfigPlayer", hle_PlayerConfigPlayer);
    psp_hle_register(0xA3D81169, "scePsmfPlayer", "scePsmfPlayerChangePlayMode", hle_PlayerAccept);
    psp_hle_register(0x8A9EBDCD, "scePsmfPlayer", "scePsmfPlayerSelectVideo", hle_PlayerAccept);
    psp_hle_register(0xB8D10C56, "scePsmfPlayer", "scePsmfPlayerSelectAudio", hle_PlayerAccept);
    psp_hle_register(0x2D0E4E0A, "scePsmfPlayer", "scePsmfPlayerSetTempBuf", hle_PlayerAccept);
}
