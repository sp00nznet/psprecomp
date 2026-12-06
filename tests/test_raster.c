/* Rasterizer tests — display list in, pixels out.
 *
 * These use hand-built display lists rather than game data, which is the point:
 * the game cannot yet reach its own draw calls, so waiting for it to render
 * would leave this code completely unmeasured until the last blocker clears.
 * A synthetic list exercises the same path the game will take.
 *
 * The checks are on *where* pixels land, not just how many. A rasterizer that
 * fills the whole screen and one that fills the right rectangle both report a
 * nonzero pixel count, and only one of them is correct.
 */

#include "psprecomp/hle.h"
#include "psprecomp/render.h"
#include "psprecomp/mem.h"
#include "psprecomp/cpu.h"
#include "psprecomp/dispatch.h"

#include <stdio.h>
#include <math.h>
#include <string.h>

static int failures;

#define CHECK(cond, ...)                                       \
    do {                                                       \
        if (!(cond)) {                                         \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);        \
            printf(__VA_ARGS__);                               \
            printf("\n");                                      \
            failures++;                                        \
        }                                                      \
    } while (0)

#define FB     0x04000000u          /* eDRAM */
#define LIST   0x08800000u
#define VERTS  0x08810000u
#define TEX    0x08820000u
#define CLUT   0x08830000u
#define TEXLIN 0x08840000u

/* VTYPE: 8888 colour, 16-bit position, through mode. */
#define VTYPE_2D  ((7u << 2) | (2u << 7) | (1u << 23))

static uint32_t call(uint32_t nid, uint32_t a0, uint32_t a1, uint32_t a2,
                     uint32_t a3) {
    psp_cpu.r[PSP_REG_A0] = a0;
    psp_cpu.r[PSP_REG_A1] = a1;
    psp_cpu.r[PSP_REG_A2] = a2;
    psp_cpu.r[PSP_REG_A3] = a3;
    psp_hle_call(nid);
    return psp_cpu.r[PSP_REG_V0];
}

static uint32_t *g_list;
static uint32_t g_pc;

static void cmd(uint8_t op, uint32_t arg) {
    psp_write32(LIST + g_pc, ((uint32_t)op << 24) | (arg & 0xFFFFFF));
    g_pc += 4;
}

static void begin_list(void) {
    g_pc = 0;
    (void)g_list;
    /* Addresses do not fit in a 24-bit argument. FBP carries the low 24 bits
     * and FBW smuggles bits 24-31 in its own top byte; VADDR is relative to
     * GE_BASE. Getting this wrong yields a plausible-looking address and
     * silently draws nothing. */
    cmd(0x10, (VERTS >> 8) & 0xFF0000);            /* BASE */
    cmd(0x9C, FB & 0xFFFFFF);                      /* FBP */
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);       /* FBW + address high byte */
    cmd(0x12, VTYPE_2D);                           /* VTYPE */
    cmd(0x01, VERTS & 0xFFFFFF);                   /* VADDR */
}

static void end_list(void) {
    cmd(0x0F, 0);                    /* FINISH */
    cmd(0x0C, 0);                    /* END */
    call(0xAB49E76A, LIST, 0, 0, 0); /* sceGeListEnQueue */
}

/* One 16-bit-position, 8888-colour vertex. Colour precedes position. */
static void vertex(int idx, int x, int y, uint32_t rgba) {
    uint32_t a = VERTS + (uint32_t)idx * 12;   /* 4 colour + 6 pos, padded to 12 */
    psp_write32(a, rgba);
    psp_write16(a + 4, (uint16_t)x);
    psp_write16(a + 6, (uint16_t)y);
    psp_write16(a + 8, 0);
}

static uint32_t pixel(int x, int y) {
    return psp_read32(FB + (uint32_t)(y * 480 + x) * 4);
}

/* Opaque black: draws keep the framebuffer's alpha (the stencil), so every
 * pixel a test expects drawn reads back with alpha FF. */
#define EMPTY 0xFF000000u

static void clear_fb(void) {
    for (int y = 0; y < 272; y++)
        for (int x = 0; x < 480; x++)
            psp_write32(FB + (uint32_t)(y * 480 + x) * 4, EMPTY);
}

/* A sprite is the PSP's 2D quad: two vertices, opposite corners. */
static void test_sprite(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 100, 50, 0xFF0000FFu);
    vertex(1, 200, 150, 0xFF0000FFu);
    cmd(0x04, (6u << 16) | 2);       /* PRIM sprites, 2 vertices */
    end_list();

    CHECK(psp_ge_pixels() == 100 * 100, "sprite pixel count: %llu (want 10000)",
          (unsigned long long)psp_ge_pixels());
    CHECK(pixel(150, 100) == 0xFF0000FFu, "sprite interior: 0x%08X", pixel(150, 100));
    CHECK(pixel(99, 100) == EMPTY, "left of sprite should be untouched: 0x%08X", pixel(99, 100));
    CHECK(pixel(150, 49) == EMPTY, "above sprite should be untouched: 0x%08X", pixel(150, 49));
    /* Half-open on the far edge, so adjacent sprites tile without overlapping. */
    CHECK(pixel(200, 100) == EMPTY, "far edge is exclusive: 0x%08X", pixel(200, 100));
}

static void test_triangle(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 10, 10, 0xFF00FF00u);
    vertex(1, 110, 10, 0xFF00FF00u);
    vertex(2, 10, 110, 0xFF00FF00u);
    cmd(0x04, (3u << 16) | 3);       /* PRIM triangles */
    end_list();

    CHECK(psp_ge_pixels() > 4000, "triangle should cover ~5000 px, got %llu",
          (unsigned long long)psp_ge_pixels());
    CHECK(pixel(20, 20) == 0xFF00FF00u, "inside triangle: 0x%08X", pixel(20, 20));
    /* The hypotenuse runs from (110,10) to (10,110); (100,100) is well past it. */
    CHECK(pixel(100, 100) == EMPTY, "outside hypotenuse: 0x%08X", pixel(100, 100));
}

/* Winding must not matter while back-face culling is unimplemented, or half of
 * any real model silently disappears. */
static void test_winding(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 10, 10, 0xFFFFFFFFu);
    vertex(1, 10, 110, 0xFFFFFFFFu);
    vertex(2, 110, 10, 0xFFFFFFFFu);
    cmd(0x04, (3u << 16) | 3);
    end_list();
    CHECK(pixel(20, 20) == 0xFFFFFFFFu, "reversed winding still fills: 0x%08X",
          pixel(20, 20));

    /* Flat shading takes the last vertex's colour whichever way it winds. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x50, 0);                                  /* SHADE flat */
    vertex(0, 10, 10, 0xFF0000FFu);
    vertex(1, 10, 110, 0xFF00FF00u);
    vertex(2, 110, 10, 0xFFFF0000u);
    cmd(0x04, (3u << 16) | 3);
    end_list();
    CHECK(pixel(20, 20) == 0xFFFF0000u, "flat reversed winding uses the last vertex: 0x%08X",
          pixel(20, 20));
}

/* Off-screen geometry must clip, not scribble outside the framebuffer or wrap
 * to the opposite edge. */
static void test_clipping(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, -50, -50, 0xFFFF0000u);
    vertex(1, 50, 50, 0xFFFF0000u);
    cmd(0x04, (6u << 16) | 2);
    end_list();

    CHECK(psp_ge_pixels() == 50 * 50, "clipped sprite: %llu (want 2500)",
          (unsigned long long)psp_ge_pixels());
    CHECK(pixel(0, 0) == 0xFFFF0000u, "clipped sprite covers origin");
    CHECK(pixel(479, 271) == EMPTY, "far corner untouched: 0x%08X", pixel(479, 271));
}

/* Transformed geometry goes through world, view and projection, then the
 * viewport and offset the way sceGuViewport(2048, 2048, 480, 272) and
 * sceGuOffset(2048 - 240, 2048 - 136) set them up: clip-space (-1, 1) is the
 * top-left pixel. A world translation of 0.25 must move the quad 60 pixels
 * right, which is what pins the matrices' column order. Texture coordinates
 * are normalised: 0..1 spans the whole texture. */
static uint32_t fbits(float f) { union { float f; uint32_t u; } c; c.f = f; return c.u; }
static void fcmd(uint8_t op, float f) { cmd(op, fbits(f) >> 8); }

#define VTYPE_3D  (3u | (7u << 2) | (3u << 7))      /* float uv, 8888, float xyz */

static void fvertex(int idx, float x, float y, float u, float v) {
    uint32_t a = VERTS + (uint32_t)idx * 24;        /* u v (8) colour (4) x y z (12) */
    psp_write32(a + 0, fbits(u));
    psp_write32(a + 4, fbits(v));
    psp_write32(a + 8, 0xFFFFFFFFu);
    psp_write32(a + 12, fbits(x));
    psp_write32(a + 16, fbits(y));
    psp_write32(a + 20, 0);
}

static void test_transformed_quad(void) {
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++)
            psp_write32(TEX + (uint32_t)(y * 2 + x) * 4, 0xFF000000u | (uint32_t)(0x40 * (y * 2 + x + 1)));
    psp_ge_reset();
    clear_fb();
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, VTYPE_3D);
    cmd(0x01, VERTS & 0xFFFFFF);
    fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);       /* XSCALE, YSCALE */
    fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);       /* XPOS, YPOS */
    cmd(0x4C, (2048 - 240) << 4);                   /* OFFSETX, 12.4 */
    cmd(0x4D, (2048 - 136) << 4);                   /* OFFSETY */
    cmd(0x3A, 0);                                   /* WORLD: identity + (0.25, 0, 0) */
    const float world[12] = { 1, 0, 0,  0, 1, 0,  0, 0, 1,  0.25f, 0, 0 };
    for (int k = 0; k < 12; k++) fcmd(0x3B, world[k]);
    cmd(0x1E, 1);                                   /* 2x2 8888 texture */
    cmd(0xA0, TEX & 0xFFFFFF);
    cmd(0xA8, ((TEX >> 8) & 0xFF0000) | 2);
    cmd(0xB8, (1u << 8) | 1u);
    cmd(0xC3, 3);
    cmd(0xC9, 3);                                   /* replace */
    /* Clip-space square (-0.5, 0.5)-(0.5, -0.5): screen (120, 68)-(360, 204)
     * before the translation, (180, 68)-(420, 204) after. */
    fvertex(0, -0.5f,  0.5f, 0, 0);
    fvertex(1,  0.5f,  0.5f, 1, 0);
    fvertex(2, -0.5f, -0.5f, 0, 1);
    fvertex(3,  0.5f, -0.5f, 1, 1);
    cmd(0x04, (4u << 16) | 4);                      /* triangle strip */
    end_list();

    CHECK(pixel(185, 75) == 0xFF000040u, "top-left quarter shows texel (0,0): 0x%08X", pixel(185, 75));
    CHECK(pixel(415, 75) == 0xFF000080u, "top-right quarter shows texel (1,0): 0x%08X", pixel(415, 75));
    CHECK(pixel(185, 200) == 0xFF0000C0u, "bottom-left quarter shows texel (0,1): 0x%08X", pixel(185, 200));
    CHECK(pixel(175, 136) == EMPTY, "world translation moved the left edge past x=175: 0x%08X", pixel(175, 136));
    CHECK(pixel(425, 136) == EMPTY, "right edge stops before x=425: 0x%08X", pixel(425, 136));
    CHECK(pixel(300, 64) == EMPTY, "top edge is at y=68: 0x%08X", pixel(300, 64));
}

/* Skinning: two float weights per vertex and two bone matrices, one moving
 * x by +0.25 (60 pixels), the other by -0.25. All weight on the first moves
 * the square right; half on each leaves it where it was. */
static void test_skinning(void) {
    for (int pass = 0; pass < 2; pass++) {
        psp_ge_reset();
        clear_fb();
        g_pc = 0;
        cmd(0x10, (VERTS >> 8) & 0xFF0000);
        cmd(0x9C, FB & 0xFFFFFF);
        cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
        cmd(0x12, (3u << 9) | (1u << 14) | (7u << 2) | (3u << 7));   /* 2 float weights, 8888, float xyz */
        cmd(0x01, VERTS & 0xFFFFFF);
        fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
        fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
        cmd(0x4C, (2048 - 240) << 4);
        cmd(0x4D, (2048 - 136) << 4);
        cmd(0x2A, 0);                               /* BOFS */
        for (int b = 0; b < 2; b++) {
            const float m[12] = { 1, 0, 0,  0, 1, 0,  0, 0, 1,  b ? -0.25f : 0.25f, 0, 0 };
            for (int k = 0; k < 12; k++) fcmd(0x2B, m[k]);
        }
        const float w0 = pass ? 0.5f : 1.0f, w1 = pass ? 0.5f : 0.0f;
        const float corner[2][2] = { { -0.5f, 0.5f }, { 0.5f, -0.5f } };
        for (int i = 0; i < 2; i++) {
            const uint32_t a = VERTS + (uint32_t)i * 24;  /* w0 w1 (8) colour (4) x y z (12) */
            psp_write32(a, fbits(w0));
            psp_write32(a + 4, fbits(w1));
            psp_write32(a + 8, 0xFFFFFFFFu);
            psp_write32(a + 12, fbits(corner[i][0]));
            psp_write32(a + 16, fbits(corner[i][1]));
            psp_write32(a + 20, 0);
        }
        cmd(0x04, (6u << 16) | 2);
        end_list();
        if (!pass)
            CHECK(pixel(400, 136) == 0xFFFFFFFFu && pixel(150, 136) == EMPTY,
                  "one bone moves it to 180..420: 0x%08X 0x%08X", pixel(400, 136), pixel(150, 136));
        else
            CHECK(pixel(150, 136) == 0xFFFFFFFFu && pixel(400, 136) == EMPTY,
                  "half and half leaves it at 120..360: 0x%08X 0x%08X", pixel(150, 136), pixel(400, 136));
    }
}

/* Fog with an infinite or NaN FOG1 is one value for the whole draw, by the
 * signs; an infinite FOG2 becomes +-262144, so a vertex at the fog end isn't NaN. */
static void test_fog_inf(void) {
    psp_xform xf;
    memset(&xf, 0, sizeof xf);
    const float inf = INFINITY;
    const struct { float end, slope, vz, want; } c[] = {
        {  inf,  1.0f, 5.0f, 1.0f }, {  inf, -1.0f, 5.0f, 0.0f }, { -inf, 1.0f, 5.0f, 0.0f },
        { -inf, -1.0f, 5.0f, 1.0f }, {  inf,  0.0f, 5.0f, 0.0f }, { NAN,  1.0f, 5.0f, 1.0f },
        { 0.0f,  inf,  1.0f, 262144.0f }, { 0.0f, inf, -1.0f, -262144.0f }, { 1.0f, inf, -1.0f, 0.0f },
        { 2.0f,  0.5f, 1.0f, 1.5f },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        xf.fog_end = c[i].end;
        xf.fog_slope = c[i].slope;
        const float f = psp_fog(&xf, c[i].vz);
        CHECK(f == c[i].want, "fog case %d: %g, not %g", (int)i, (double)f, (double)c[i].want);
    }
}

/* GE callbacks: a host function standing in for the game's, recording what
 * each call was given. */
static uint32_t g_cb_a[4][3];
static int g_cb_n;
static void ge_cb(void) {
    if (g_cb_n < 4)
        for (int k = 0; k < 3; k++) g_cb_a[g_cb_n][k] = psp_cpu.r[PSP_REG_A0 + k];
    g_cb_n++;
}

/* SIGNAL then END: CONTINUE raises the signal callback with SIGNAL's token and
 * the list goes on; CALL runs a sub-list until a RET signal; FINISH raises the
 * finish callback with its own token. Callbacks run at the next interrupt
 * delivery, with the address after the END as their third argument. */
static void test_ge_signal(void) {
    psp_ge_reset();
    clear_fb();
    g_cb_n = 0;
    const uint32_t CB = 0x08803000u, DATA = VERTS + 0x800, SUB = LIST + 0x400;
    psp_register(CB, ge_cb);
    psp_write32(DATA, CB);       psp_write32(DATA + 4, 0x1111);
    psp_write32(DATA + 8, CB);   psp_write32(DATA + 12, 0x2222);
    const uint32_t id = call(0xA4FC06A4, DATA, 0, 0, 0);            /* sceGeSetCallback */
    CHECK(id == 0, "the first callback id is 0: 0x%08X", id);

    vertex(0, 100, 100, 0xFFFFFFFFu);
    vertex(1, 120, 120, 0xFFFFFFFFu);
    vertex(2, 200, 100, 0xFF00FF00u);
    vertex(3, 220, 120, 0xFF00FF00u);
    /* The sub-list draws the green sprite and returns. */
    psp_write32(SUB,      (0x04u << 24) | (6u << 16) | 2);
    psp_write32(SUB + 4,  (0x0Eu << 24) | (0x12u << 16));           /* SIGNAL RET */
    psp_write32(SUB + 8,  0x0Cu << 24);                             /* END */
    begin_list();
    const uint32_t sig_next = LIST + g_pc + 8;
    cmd(0x0E, (0x02u << 16) | 0x42);                                /* SIGNAL CONTINUE, token 0x42 */
    cmd(0x0C, 0);
    cmd(0x04, (6u << 16) | 2);                                      /* white sprite */
    cmd(0x0E, (0x11u << 16) | (SUB >> 16));                         /* SIGNAL CALL to SUB */
    cmd(0x0C, SUB & 0xFFFF);
    cmd(0x0F, 7);                                                   /* FINISH, token 7 */
    cmd(0x0C, 0);
    const uint32_t end = LIST + g_pc;
    call(0xAB49E76A, LIST, 0, id, 0);                               /* sceGeListEnQueue */

    CHECK(pixel(110, 110) == 0xFFFFFFFFu, "the list goes on after SIGNAL CONTINUE: 0x%08X", pixel(110, 110));
    CHECK(pixel(210, 110) == 0xFF00FF00u, "and SIGNAL CALL ran the sub-list: 0x%08X", pixel(210, 110));
    CHECK(g_cb_n == 0, "callbacks wait for an interrupt delivery: %d", g_cb_n);
    psp_intr_tick();
    CHECK(g_cb_n == 2, "two callbacks: %d", g_cb_n);
    CHECK(g_cb_a[0][0] == 0x42 && g_cb_a[0][1] == 0x1111 && g_cb_a[0][2] == sig_next,
          "signal(0x42, 0x1111, after its END): %X %X %08X", g_cb_a[0][0], g_cb_a[0][1], g_cb_a[0][2]);
    CHECK(g_cb_a[1][0] == 7 && g_cb_a[1][1] == 0x2222 && g_cb_a[1][2] == end,
          "finish(7, 0x2222, after its END): %X %X %08X", g_cb_a[1][0], g_cb_a[1][1], g_cb_a[1][2]);
    /* A finish raised, then the slot unset before delivery: nothing runs. */
    g_pc = 0;
    cmd(0x0F, 8);
    cmd(0x0C, 0);
    call(0xAB49E76A, LIST, 0, id, 0);
    call(0x05DB22CE, id, 0, 0, 0);                                  /* sceGeUnsetCallback */
    psp_intr_tick();
    CHECK(g_cb_n == 2, "an unset slot's queued callback is dropped: %d", g_cb_n);
}

/* SIGNAL SYNC, then FINISH: the FINISH only clears the signal (no callback)
 * and the list goes on to draw the sprite and finish for real. */
static void test_ge_sync(void) {
    psp_ge_reset();
    clear_fb();
    g_cb_n = 0;
    const uint32_t CB = 0x08803000u, DATA = VERTS + 0x800;
    psp_register(CB, ge_cb);
    psp_write32(DATA, CB);       psp_write32(DATA + 4, 0x1111);
    psp_write32(DATA + 8, CB);   psp_write32(DATA + 12, 0x2222);
    const uint32_t id = call(0xA4FC06A4, DATA, 0, 0, 0);            /* sceGeSetCallback */
    vertex(0, 100, 100, 0xFFFFFFFFu);
    vertex(1, 120, 120, 0xFFFFFFFFu);
    begin_list();
    cmd(0x0E, 0x08u << 16);                                         /* SIGNAL SYNC */
    cmd(0x0C, 0);
    cmd(0x0F, 5);                                                   /* FINISH, cleared */
    cmd(0x0C, 0);
    cmd(0x04, (6u << 16) | 2);
    cmd(0x0F, 6);                                                   /* FINISH */
    cmd(0x0C, 0);
    call(0xAB49E76A, LIST, 0, id, 0);
    psp_intr_tick();
    CHECK(pixel(110, 110) == 0xFFFFFFFFu, "the list goes on after SYNC's FINISH: 0x%08X", pixel(110, 110));
    CHECK(g_cb_n == 1 && g_cb_a[0][0] == 6, "one finish callback, the second: %d, token %X", g_cb_n, g_cb_a[0][0]);
    call(0x05DB22CE, id, 0, 0, 0);                                  /* sceGeUnsetCallback */
}

/* CALL nests 32 deep, as PPSSPP's per-list stack: lists 1..33 each call the
 * next; list 32 draws the white sprite before its call, list 33 the red one.
 * The 33rd call finds the stack full and is skipped, so red never draws and
 * the green sprite after the outermost call draws in its place. */
static void test_ge_stack(void) {
    psp_ge_reset();
    clear_fb();
    const uint32_t SUBS = LIST + 0x1000;
    vertex(0, 100, 100, 0xFFFFFFFFu);
    vertex(1, 120, 120, 0xFFFFFFFFu);
    vertex(2, 200, 100, 0xFF00FF00u);
    vertex(3, 220, 120, 0xFF00FF00u);
    vertex(4, 300, 100, 0xFF0000FFu);
    vertex(5, 320, 120, 0xFF0000FFu);
    for (uint32_t k = 1; k <= 33; k++) {
        const uint32_t at = SUBS + k * 16, next = SUBS + (k + 1) * 16;
        uint32_t w = 0;
        if (k == 32 || k == 33) psp_write32(at + 4 * w++, (0x04u << 24) | (6u << 16) | 2);   /* sprite */
        if (k < 33) psp_write32(at + 4 * w++, (0x0Au << 24) | (next & 0xFFFFFF));          /* CALL */
        psp_write32(at + 4 * w, 0x0Bu << 24);                                              /* RET */
    }
    begin_list();
    cmd(0x0A, (SUBS + 16) & 0xFFFFFF);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(110, 110) == 0xFFFFFFFFu, "list 32 is reached and draws: 0x%08X", pixel(110, 110));
    CHECK(pixel(210, 110) == 0xFF00FF00u, "the calls unwind to the first list: 0x%08X", pixel(210, 110));
    CHECK(pixel(310, 110) == EMPTY, "the 33rd call is skipped: 0x%08X", pixel(310, 110));
}

/* BBOX and BJUMP: two vertices to the right of the screen fail the box and
 * BJUMP skips the sprite after it; two on the screen pass and it draws; a
 * count of 0 fails without reading anything. With the offset at 0 the area's
 * left and top reach past the GE's space, which excuses only those sides: the
 * box right of the screen still fails. */
static void test_bbox(void) {
    for (int pass = 0; pass < 4; pass++) {
        psp_ge_reset();
        clear_fb();
        g_pc = 0;
        cmd(0x10, (VERTS >> 8) & 0xFF0000);
        cmd(0x9C, FB & 0xFFFFFF);
        cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
        cmd(0x12, 3u << 7);                         /* float xyz */
        cmd(0x01, (VERTS + 0x100) & 0xFFFFFF);
        const float centre = pass == 3 ? 0.0f : 2048.0f;
        fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
        fcmd(0x45, centre + 240.0f); fcmd(0x46, centre + 136.0f);
        cmd(0x4C, (uint32_t)(centre * 16.0f));
        cmd(0x4D, (uint32_t)(centre * 16.0f));
        const float x0 = pass == 1 ? -0.1f : 2.0f;  /* 2.0 is x 720, past the right edge */
        for (int i = 0; i < 2; i++) {
            const uint32_t a = VERTS + 0x100 + (uint32_t)i * 12;
            psp_write32(a, fbits(x0 + 0.2f * (float)i));
            psp_write32(a + 4, 0);
            psp_write32(a + 8, 0);
        }
        cmd(0x07, pass == 2 ? 0 : 2);               /* BBOX */
        const uint32_t bj = g_pc;
        cmd(0x09, 0);                               /* BJUMP, aimed below */
        cmd(0x12, VTYPE_2D);
        cmd(0x01, VERTS & 0xFFFFFF);
        vertex(0, 100, 100, 0xFFFFFFFFu);
        vertex(1, 200, 200, 0xFFFFFFFFu);
        cmd(0x04, (6u << 16) | 2);
        psp_write32(LIST + bj, (0x09u << 24) | ((LIST + g_pc) & 0xFFFFFC));
        end_list();
        if (pass == 1)
            CHECK(pixel(150, 150) == 0xFFFFFFFFu, "a box on the screen draws what follows: 0x%08X", pixel(150, 150));
        else
            CHECK(pixel(150, 150) == EMPTY, "BJUMP skips it (pass %d): 0x%08X", pass, pixel(150, 150));
    }
}

/* TMAP: the 2x2 texture of test_transformed_quad on a centred square with
 * normals (0, 0, 1). The texture matrix gives ((u + 1) / 2, (v + 1) / 2)
 * through q = 2, so the whole square shows texel (1, 1); environment mapping takes u from light 0
 * at 60 degrees to the normal ((0.5 + 1) / 2 of the width: texel 1) and v
 * from light 1 facing away (0: texel row 0). Pass 3 is the texture matrix
 * with q = 0: s and t are infinite, which samples texel (0, 0). */
static void test_uv_gen(void) {
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++)
            psp_write32(TEX + (uint32_t)(y * 2 + x) * 4, 0xFF000000u | (uint32_t)(0x40 * (y * 2 + x + 1)));
    for (int mode = 1; mode <= 3; mode++) {
        psp_ge_reset();
        clear_fb();
        g_pc = 0;
        cmd(0x10, (VERTS >> 8) & 0xFF0000);
        cmd(0x9C, FB & 0xFFFFFF);
        cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
        cmd(0x12, 3u | (7u << 2) | (3u << 5) | (3u << 7));     /* float uv, 8888, float normal, float xyz */
        cmd(0x01, VERTS & 0xFFFFFF);
        fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
        fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
        cmd(0x4C, (2048 - 240) << 4);
        cmd(0x4D, (2048 - 136) << 4);
        cmd(0x1E, 1);
        cmd(0xA0, TEX & 0xFFFFFF);
        cmd(0xA8, ((TEX >> 8) & 0xFF0000) | 2);
        cmd(0xB8, (1u << 8) | 1u);
        cmd(0xC3, 3);
        cmd(0xC9, 3);                                           /* replace */
        if (mode != 2) {
            cmd(0xC0, 1u | (1u << 8));                          /* texture matrix, from the UVs */
            cmd(0x40, 0);
            const float m[12] = { 1, 0, 0,  0, 1, 0,  0, 0, 0,  1, 1, mode == 3 ? 0.0f : 2.0f };
            for (int k = 0; k < 12; k++) fcmd(0x41, m[k]);
        } else {
            cmd(0xC0, 2);                                       /* environment map */
            cmd(0xC1, 1u << 8);                                 /* lights 0 and 1 */
            fcmd(0x63, 0); fcmd(0x64, 0.8660254f); fcmd(0x65, 0.5f);
            fcmd(0x66, 0); fcmd(0x67, 0); fcmd(0x68, -1.0f);
        }
        const float sq[4][4] = { { -0.5f, 0.5f, 0, 0 }, { 0.5f, 0.5f, 1, 0 }, { -0.5f, -0.5f, 0, 1 }, { 0.5f, -0.5f, 1, 1 } };
        for (int i = 0; i < 4; i++) {
            const uint32_t a = VERTS + (uint32_t)i * 36;       /* u v, colour, nx ny nz, x y z */
            psp_write32(a, fbits(sq[i][2]));
            psp_write32(a + 4, fbits(sq[i][3]));
            psp_write32(a + 8, 0xFFFFFFFFu);
            psp_write32(a + 12, 0); psp_write32(a + 16, 0); psp_write32(a + 20, fbits(1.0f));
            psp_write32(a + 24, fbits(sq[i][0]));
            psp_write32(a + 28, fbits(sq[i][1]));
            psp_write32(a + 32, 0);
        }
        cmd(0x04, (4u << 16) | 4);
        end_list();
        const uint32_t want = mode == 1 ? 0xFF000100u : mode == 2 ? 0xFF000080u : 0xFF000040u;
        CHECK(pixel(130, 75) == want && pixel(350, 200) == want && pixel(240, 136) == want,
              "TMAP mode %d: 0x%08X 0x%08X 0x%08X", mode, pixel(130, 75), pixel(350, 200), pixel(240, 136));
    }
}

/* Patches: 4x4 control points evenly over the square (-0.5, 0.5)-(0.5, -0.5),
 * red rising by thirds from the left column to the right. A Bezier patch and
 * a spline with both edges open are the same surface: the square at (120,
 * 68)-(360, 204), red 0 at the left edge, 255 at the right, half in the middle. */
static void test_patches(void) {
    for (int spline = 0; spline < 2; spline++) {
        psp_ge_reset();
        clear_fb();
        g_pc = 0;
        cmd(0x10, (VERTS >> 8) & 0xFF0000);
        cmd(0x9C, FB & 0xFFFFFF);
        cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
        cmd(0x12, (7u << 2) | (3u << 7));               /* 8888, float xyz */
        cmd(0x01, VERTS & 0xFFFFFF);
        fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
        fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
        cmd(0x4C, (2048 - 240) << 4);
        cmd(0x4D, (2048 - 136) << 4);
        cmd(0x50, 1);                                   /* Gouraud */
        cmd(0x36, (8u << 8) | 8u);                      /* PSUB 8 x 8 */
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 4; c++) {
                const uint32_t a = VERTS + (uint32_t)(r * 4 + c) * 16;
                psp_write32(a, 0xFF000000u | (uint32_t)(c * 85));
                psp_write32(a + 4, fbits(-0.5f + (float)c / 3.0f));
                psp_write32(a + 8, fbits(0.5f - (float)r / 3.0f));
                psp_write32(a + 12, 0);
            }
        cmd(spline ? 0x06 : 0x05, (spline ? 3u << 16 | 3u << 18 : 0) | (4u << 8) | 4u);
        end_list();
        const uint32_t mid = pixel(240, 136);
        CHECK((mid & 0xFFFFFF00u) == 0xFF000000u && (mid & 0xFF) >= 126 && (mid & 0xFF) <= 129,
              "%s: half red in the middle: 0x%08X", spline ? "spline" : "Bezier", mid);
        CHECK((pixel(122, 136) & 0xFF) < 8 && (pixel(358, 136) & 0xFF) > 247,
              "%s: dark at the left, full at the right: 0x%08X 0x%08X", spline ? "spline" : "Bezier",
              pixel(122, 136), pixel(358, 136));
        CHECK(pixel(115, 136) == EMPTY && pixel(240, 64) == EMPTY && pixel(365, 136) == EMPTY,
              "%s: nothing outside the square: 0x%08X 0x%08X 0x%08X", spline ? "spline" : "Bezier",
              pixel(115, 136), pixel(240, 64), pixel(365, 136));
    }
    /* PSUB 1 x 127 on a 63 x 63 spline: lowered until it fits 65,536 vertices,
     * neither side below 1. Lowering both and then raising the 0 back to 1
     * gave 61 x 7,561 and wrote far past the grid; this crashes if it returns. */
    psp_ge_reset();
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x12, (7u << 2) | (3u << 7));
    cmd(0x01, VERTS & 0xFFFFFF);
    cmd(0x36, (127u << 8) | 1u);
    cmd(0x06, (3u << 16) | (3u << 18) | (63u << 8) | 63u);
    end_list();
}

/* A floor triangle that runs from in front of the eye to behind it. The GE cuts
 * it at the near plane and draws the part in front; dropped whole, the floor
 * under a first-person camera showed black blocks. Perspective with near 1,
 * far 100, 90 degrees: corners at z -2 land on (120, 204) and (360, 204), and
 * the near-plane cut runs off the bottom edge between x 60 and 420. */
static void test_near_clip(void) {
    psp_ge_reset();
    clear_fb();
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, (7u << 2) | (3u << 7));               /* 8888, float xyz */
    cmd(0x01, VERTS & 0xFFFFFF);
    fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
    fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
    cmd(0x4C, (2048 - 240) << 4);
    cmd(0x4D, (2048 - 136) << 4);
    cmd(0x3E, 0);                                   /* PROJ, column by column */
    const float proj[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, -101.0f / 99, -1,  0, 0, -200.0f / 99, 0 };
    for (int k = 0; k < 16; k++) fcmd(0x3F, proj[k]);
    const float tri[3][3] = { { -1, -1, -2 }, { 1, -1, -2 }, { 0, -1, 2 } };
    for (int i = 0; i < 3; i++) {
        uint32_t a = VERTS + (uint32_t)i * 16;
        psp_write32(a, 0xFFFFFFFFu);
        for (int k = 0; k < 3; k++) psp_write32(a + 4 + (uint32_t)k * 4, fbits(tri[i][k]));
    }
    cmd(0x04, (3u << 16) | 3);
    end_list();

    CHECK(pixel(240, 250) == 0xFFFFFFFFu, "the part in front of the eye draws: 0x%08X", pixel(240, 250));
    CHECK(pixel(100, 250) == 0xFFFFFFFFu, "out to the cut edges: 0x%08X", pixel(100, 250));
    CHECK(pixel(70, 250) == EMPTY, "and no further: 0x%08X", pixel(70, 250));
    CHECK(pixel(240, 200) == EMPTY, "the far edge is at y 204: 0x%08X", pixel(240, 200));
}

/* Sprites aren't cut at the near plane: one with a corner behind the eye is
 * dropped whole (PPSSPP's software clipper does the same), and one in front
 * is drawn. Same perspective as above: (-1, -1, -2) lands on (120, 204), and
 * a corner at z +2 is behind the eye, so it has no screen position at all.
 * The one in front goes first, so the one behind finds a real position left
 * in its vertex's place. */
static void test_sprite_behind(void) {
    for (int pass = 0; pass < 2; pass++) {
        psp_ge_reset();
        clear_fb();
        g_pc = 0;
        cmd(0x10, (VERTS >> 8) & 0xFF0000);
        cmd(0x9C, FB & 0xFFFFFF);
        cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
        cmd(0x12, (7u << 2) | (3u << 7));           /* 8888, float xyz */
        cmd(0x01, VERTS & 0xFFFFFF);
        fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
        fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
        cmd(0x4C, (2048 - 240) << 4);
        cmd(0x4D, (2048 - 136) << 4);
        cmd(0x3E, 0);
        const float proj[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, -101.0f / 99, -1,  0, 0, -200.0f / 99, 0 };
        for (int k = 0; k < 16; k++) fcmd(0x3F, proj[k]);
        const float spr[2][3] = { { -1, -1, -2 }, { 1, 1, pass ? 2.0f : -2.0f } };
        for (int i = 0; i < 2; i++) {
            uint32_t a = VERTS + (uint32_t)i * 16;
            psp_write32(a, 0xFFFFFFFFu);
            for (int k = 0; k < 3; k++) psp_write32(a + 4 + (uint32_t)k * 4, fbits(spr[i][k]));
        }
        cmd(0x04, (6u << 16) | 2);                  /* sprites */
        end_list();
        int drawn = 0;
        for (int y = 0; y < 272; y += 4)
            for (int x = 0; x < 480; x += 4) drawn += pixel(x, y) != EMPTY;
        if (!pass) CHECK(pixel(240, 136) == 0xFFFFFFFFu, "a sprite in front draws: 0x%08X", pixel(240, 136));
        else CHECK(drawn == 0, "a sprite with a corner behind the eye draws nothing: %d pixels", drawn);
    }
}

/* A textured floor running from z -2 (screen y 204) to z -6 (y 158.7), v 1 at
 * the near edge and 0 at the far one. The texel boundary v = 0.5 lies at z -4,
 * screen y 170; affine interpolation puts it at the screen midpoint, y 181. */
static void test_perspective_texture(void) {
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++)
            psp_write32(TEX + (uint32_t)(y * 2 + x) * 4, 0xFF000000u | (uint32_t)(0x40 * (y * 2 + x + 1)));
    psp_ge_reset();
    clear_fb();
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, VTYPE_3D);
    cmd(0x01, VERTS & 0xFFFFFF);
    fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
    fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
    cmd(0x4C, (2048 - 240) << 4);
    cmd(0x4D, (2048 - 136) << 4);
    cmd(0x3E, 0);
    const float proj[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, -101.0f / 99, -1,  0, 0, -200.0f / 99, 0 };
    for (int k = 0; k < 16; k++) fcmd(0x3F, proj[k]);
    cmd(0x1E, 1);                                   /* 2x2 8888 texture, replace */
    cmd(0xA0, TEX & 0xFFFFFF);
    cmd(0xA8, ((TEX >> 8) & 0xFF0000) | 2);
    cmd(0xB8, (1u << 8) | 1u);
    cmd(0xC3, 3);
    cmd(0xC9, 3);
    const float q[4][5] = { { -1, -1, -2, 0, 1 }, { 1, -1, -2, 1, 1 }, { -1, -1, -6, 0, 0 }, { 1, -1, -6, 1, 0 } };
    for (int i = 0; i < 4; i++) {
        fvertex(i, q[i][0], q[i][1], q[i][3], q[i][4]);
        psp_write32(VERTS + (uint32_t)i * 24 + 20, fbits(q[i][2]));
    }
    cmd(0x04, (4u << 16) | 4);
    end_list();

    CHECK(pixel(200, 165) == 0xFF000040u, "far half shows texel row 0: 0x%08X", pixel(200, 165));
    CHECK(pixel(200, 175) == 0xFF0000C0u, "row 1 starts at y 170, not the affine 181: 0x%08X",
          pixel(200, 175));
}

/* Lines and points, in through mode. A line draws max(|dx|, |dy|) pixels and
 * leaves out its end pixel; one drawn right to left covers the same pixels as
 * the other way. */
static void test_lines_and_points(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 10, 20, 0xFFFFFFFFu);  vertex(1, 20, 20, 0xFFFFFFFFu);
    cmd(0x04, (1u << 16) | 2);                     /* lines */
    end_list();
    CHECK(psp_ge_pixels() == 10, "a 10-pixel line draws 10 pixels: %llu", (unsigned long long)psp_ge_pixels());
    CHECK(pixel(10, 20) == 0xFFFFFFFFu && pixel(19, 20) == 0xFFFFFFFFu, "line covers 10..19");
    CHECK(pixel(20, 20) == EMPTY, "the end pixel is left out: 0x%08X", pixel(20, 20));

    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 20, 30, 0xFFFFFFFFu);  vertex(1, 10, 30, 0xFFFFFFFFu);
    vertex(2, 50, 60, 0xFFFFFFFFu);  vertex(3, 55, 65, 0xFFFFFFFFu);
    cmd(0x04, (1u << 16) | 4);
    end_list();
    CHECK(pixel(10, 30) == 0xFFFFFFFFu && pixel(19, 30) == 0xFFFFFFFFu && pixel(20, 30) == EMPTY,
          "a line drawn leftwards covers 10..19 too");
    CHECK(pixel(50, 60) == 0xFFFFFFFFu && pixel(54, 64) == 0xFFFFFFFFu && pixel(55, 65) == EMPTY,
          "a diagonal steps both ways");

    /* A strip shares its joints: 10 + 10 pixels, the corner once. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 100, 100, 0xFFFFFFFFu);  vertex(1, 110, 100, 0xFFFFFFFFu);  vertex(2, 110, 110, 0xFFFFFFFFu);
    cmd(0x04, (2u << 16) | 3);                     /* line strip */
    end_list();
    CHECK(psp_ge_pixels() == 20, "strip pixel count: %llu (want 20)", (unsigned long long)psp_ge_pixels());
    CHECK(pixel(110, 100) == 0xFFFFFFFFu && pixel(110, 110) == EMPTY, "strip corner drawn, end left out");

    /* Gouraud starts at the first vertex's colour; flat takes the second's. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x50, 1);                                  /* SHADE gouraud */
    vertex(0, 10, 40, 0xFF0000FFu);  vertex(1, 20, 40, 0xFFFF0000u);
    cmd(0x04, (1u << 16) | 2);
    cmd(0x50, 0);                                  /* SHADE flat */
    vertex(2, 10, 50, 0xFF0000FFu);  vertex(3, 20, 50, 0xFFFF0000u);
    cmd(0x04, (1u << 16) | 2);
    vertex(4, 300, 200, 0xFF00FF00u);
    cmd(0x04, (0u << 16) | 1);                     /* points */
    end_list();
    CHECK(pixel(10, 40) == 0xFF0000FFu, "gouraud line starts at the first colour: 0x%08X", pixel(10, 40));
    CHECK(pixel(15, 40) != 0xFF0000FFu && pixel(15, 40) != 0xFFFF0000u, "and blends: 0x%08X", pixel(15, 40));
    CHECK(pixel(10, 50) == 0xFFFF0000u, "flat line uses the second colour: 0x%08X", pixel(10, 50));
    CHECK(pixel(300, 200) == 0xFF00FF00u && pixel(301, 200) == EMPTY, "a point is one pixel");

    /* Vertices a billion pixels away (float through-mode positions): only the
     * on-screen part is walked, and it lands where the full walk would. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_3D | (1u << 23));
    fvertex(0, 10, 20, 0, 0);       fvertex(1, 2e9f, 20, 0, 0);
    fvertex(2, -1e9f, -1e9f, 0, 0); fvertex(3, 1e9f, 1e9f, 0, 0);
    cmd(0x04, (1u << 16) | 4);
    end_list();
    CHECK(psp_ge_pixels() == 470 + 272, "far lines: %llu pixels (want 470 + 272)",
          (unsigned long long)psp_ge_pixels());
    CHECK(pixel(10, 20) == 0xFFFFFFFFu && pixel(479, 20) == 0xFFFFFFFFu && pixel(9, 20) == EMPTY,
          "a far line runs from its start to the screen edge");
    CHECK(pixel(0, 0) == 0xFFFFFFFFu && pixel(271, 271) == 0xFFFFFFFFu && pixel(1, 0) == EMPTY,
          "a far diagonal crosses the screen on x = y");

    /* A triangle with corners past int's range: the right half above x = y
     * fills, and nothing wraps or overflows into the other half. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_3D | (1u << 23));
    fvertex(0, -3e9f, -3e9f, 0, 0); fvertex(1, 3e9f, 3e9f, 0, 0); fvertex(2, 3e9f, -3e9f, 0, 0);
    cmd(0x04, (3u << 16) | 3);
    end_list();
    CHECK(pixel(100, 50) == 0xFFFFFFFFu && pixel(479, 0) == 0xFFFFFFFFu && pixel(479, 271) == 0xFFFFFFFFu,
          "a far triangle fills its side of x = y");
    CHECK(pixel(50, 100) == EMPTY && pixel(0, 271) == EMPTY, "and not the other side");
}

static void test_triangle_strip(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 10, 10, 0xFFFFFFFFu);
    vertex(1, 110, 10, 0xFFFFFFFFu);
    vertex(2, 10, 110, 0xFFFFFFFFu);
    vertex(3, 110, 110, 0xFFFFFFFFu);
    cmd(0x04, (4u << 16) | 4);       /* strip: 4 vertices -> 2 triangles */
    end_list();

    /* Two triangles sharing an edge tile the square without a seam. */
    CHECK(pixel(20, 20) == 0xFFFFFFFFu, "strip tri 0: 0x%08X", pixel(20, 20));
    CHECK(pixel(100, 100) == 0xFFFFFFFFu, "strip tri 1: 0x%08X", pixel(100, 100));

    /* Blended, a pixel drawn twice shows: the diagonal and the far edges must
     * each be drawn once, or a fading screen of tiles shows its seams. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x21, 1);                                  /* ABE */
    cmd(0xDF, (0u << 8) | (3u << 4) | 2u);         /* SRC_ALPHA, 1 - SRC_ALPHA, ADD */
    vertex(0, 10, 10, 0x80FFFFFFu);
    vertex(1, 110, 10, 0x80FFFFFFu);
    vertex(2, 10, 110, 0x80FFFFFFu);
    vertex(3, 110, 110, 0x80FFFFFFu);
    cmd(0x04, (4u << 16) | 4);
    vertex(4, 110, 10, 0x80FFFFFFu);               /* a second quad sharing x = 110 */
    vertex(5, 210, 10, 0x80FFFFFFu);
    vertex(6, 110, 110, 0x80FFFFFFu);
    vertex(7, 210, 110, 0x80FFFFFFu);
    cmd(0x04, (4u << 16) | 4);
    end_list();
    const uint32_t once = pixel(20, 20);
    int twice = 0;
    for (int y = 10; y < 110; y++)
        for (int x = 10; x < 210; x++) twice += pixel(x, y) != once;
    CHECK(once != EMPTY && twice == 0, "blended strips draw each pixel once: %d differ from 0x%08X",
          twice, once);
    CHECK(pixel(210, 50) == EMPTY && pixel(50, 110) == EMPTY, "far edges are exclusive");
}

/* The backend interface itself. The software path is the reference every other
 * backend is diffed against, so selection has to be predictable: an unknown
 * name must not silently leave you rendering into nothing. */
static void test_backend_selection(void) {
    CHECK(psp_render_current() != NULL, "there is always a backend");
    CHECK(strcmp(psp_render_current()->name, "software") == 0,
          "software is the default, got %s", psp_render_current()->name);

    CHECK(psp_render_select("null") == 0, "null backend selectable");
    CHECK(strcmp(psp_render_current()->name, "null") == 0, "null is active");

    /* An unknown name keeps the current backend rather than falling back to
     * something arbitrary -- a typo should not silently change what renders. */
    CHECK(psp_render_select("vulkan-that-does-not-exist") != 0,
          "unknown backend rejected");
    CHECK(strcmp(psp_render_current()->name, "null") == 0,
          "rejected selection leaves the backend alone");

    CHECK(psp_render_select(NULL) != 0, "NULL name rejected");

    /* The null backend must draw nothing: it is what bring-up uses to ask
     * "did the game request a draw" without pixels confusing the answer. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 10, 10, 0xFFFFFFFFu);
    vertex(1, 60, 60, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(psp_ge_pixels() == 0, "null backend wrote %llu pixels",
          (unsigned long long)psp_ge_pixels());

    CHECK(psp_render_select("software") == 0, "software reselectable");
}

/* ---- textures ------------------------------------------------------------
 *
 * Textured vertices: 16-bit u/v in texels, 8888 colour, 16-bit position,
 * through mode. Components are aligned to their own size, so the layout is
 * u v (4) colour (4) x y z (6), padded to 16. */
#define VTYPE_TEX  (2u | (7u << 2) | (2u << 7) | (1u << 23))

static void tvertex(int idx, int x, int y, int u, int v, uint32_t rgba) {
    uint32_t a = VERTS + (uint32_t)idx * 16;
    psp_write16(a + 0, (uint16_t)u);
    psp_write16(a + 2, (uint16_t)v);
    psp_write32(a + 4, rgba);
    psp_write16(a + 8, (uint16_t)x);
    psp_write16(a + 10, (uint16_t)y);
    psp_write16(a + 12, 0);
}

/* A list with a texture bound: `fmt` at TEX, w x h (powers of two), buffer
 * width w, modulate with texture alpha. */
static void begin_tex_list(int fmt, int logw, int logh, int swizzle) {
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, VTYPE_TEX);
    cmd(0x01, VERTS & 0xFFFFFF);
    cmd(0x1E, 1);                                  /* TME */
    cmd(0xA0, TEX & 0xFFFFFF);                     /* TBP0 */
    cmd(0xA8, ((TEX >> 8) & 0xFF0000) | (1u << logw)); /* TBW0 */
    cmd(0xB8, ((uint32_t)logh << 8) | (uint32_t)logw); /* TSIZE0 */
    cmd(0xC3, (uint32_t)fmt);                      /* TPSM */
    cmd(0xC2, (uint32_t)swizzle);                  /* TMODE */
    cmd(0xC9, 1u << 8);                            /* TFUNC modulate, RGBA */
}

/* An 8888 4x4 texture whose texel (x, y) is 0xFF0000xy-ish: unique per texel,
 * so a sampling error names the texel it picked. */
static uint32_t texel_id(int x, int y) { return 0xFF000000u | (uint32_t)(y * 16 + x + 1) * 0x010101u; }

/* Mip levels: an 8x8 red level 0 and a 4x4 green level 1. Drawn 1:1 the
 * sprite takes level 0; drawn at half size (two texels a pixel, log2 1.0)
 * level 1; with no levels in TMODE, or no mipmap filter in TFLT (bit 2),
 * always level 0. A constant TEXLEVEL bias of half a level with TFLT's mip
 * blend gives half of each. */
static void test_mip(void) {
    const uint32_t L1 = TEX + 0x1000;
    for (int i = 0; i < 64; i++) psp_write32(TEX + (uint32_t)i * 4, 0xFF0000FFu);
    for (int i = 0; i < 16; i++) psp_write32(L1 + (uint32_t)i * 4, 0xFF00FF00u);
    static const struct { int size, levels, level_cmd, tflt; uint32_t want; const char *what; } c[] = {
        { 8, 1, 0, 4, 0xFF0000FFu, "1:1 takes level 0" },
        { 4, 1, 0, 4, 0xFF00FF00u, "half size takes level 1" },
        { 4, 0, 0, 4, 0xFF0000FFu, "no levels in TMODE: level 0" },
        { 4, 1, 0, 0, 0xFF0000FFu, "no mipmap filter in TFLT: level 0" },
        { 8, 1, (8 << 16) | 1, 6, 0xFF007F7Fu, "a bias of half a level, blended" },
    };
    for (size_t k = 0; k < sizeof c / sizeof c[0]; k++) {
        psp_ge_reset();
        clear_fb();
        begin_tex_list(3, 3, 3, 0);
        cmd(0xC2, (uint32_t)c[k].levels << 16);    /* TMODE: highest level */
        cmd(0xA1, L1 & 0xFFFFFF);                  /* TBP1 */
        cmd(0xA9, ((L1 >> 8) & 0xFF0000) | 4);     /* TBW1 */
        cmd(0xB9, (2u << 8) | 2u);                 /* TSIZE1: 4x4 */
        cmd(0xC6, (uint32_t)c[k].tflt);            /* TFLT */
        cmd(0xC8, (uint32_t)c[k].level_cmd);       /* TEXLEVEL */
        cmd(0xC9, (1u << 8) | 3);                  /* TFUNC replace */
        tvertex(0, 10, 20, 0, 0, 0xFFFFFFFFu);
        tvertex(1, 10 + c[k].size, 20 + c[k].size, 8, 8, 0xFFFFFFFFu);
        cmd(0x04, (6u << 16) | 2);
        end_list();
        CHECK(pixel(11, 21) == c[k].want, "%s: 0x%08X", c[k].what, pixel(11, 21));
    }
}

/* A mipmapped CLUT4 texture, every texel index 0, drawn at half size (level
 * 1): CLUT entry 0 is red, 16 green. With TMODE bit 8 level 1 reads 16
 * entries on (green); without it the levels share the CLUT (red). */
static void test_mip_clut4(void) {
    const uint32_t L1 = TEX + 0x1000;
    for (int i = 0; i < 32; i++) psp_write8(TEX + (uint32_t)i, 0);
    for (int i = 0; i < 8; i++) psp_write8(L1 + (uint32_t)i, 0);
    for (int i = 0; i < 32; i++)
        psp_write32(CLUT + (uint32_t)i * 4, i == 0 ? 0xFF0000FFu : i == 16 ? 0xFF00FF00u : 0xFF000000u);
    for (int per = 0; per < 2; per++) {
        psp_ge_reset();
        clear_fb();
        begin_tex_list(4, 3, 3, 0);
        cmd(0xB0, CLUT & 0xFFFFFF);                    /* CBP */
        cmd(0xB1, (CLUT >> 8) & 0xFF0000);
        cmd(0xC5, (0xFFu << 8) | 3);                   /* CMODE 8888, mask FF */
        cmd(0xC4, 4);                                  /* CLOAD 4 blocks = 32 entries */
        cmd(0xC2, (1u << 16) | ((uint32_t)per << 8));  /* TMODE: one more level, CLUT per level */
        cmd(0xA1, L1 & 0xFFFFFF);
        cmd(0xA9, ((L1 >> 8) & 0xFF0000) | 4);
        cmd(0xB9, (2u << 8) | 2u);                     /* TSIZE1: 4x4 */
        cmd(0xC6, 4);                                  /* TFLT: mip levels on */
        cmd(0xC9, (1u << 8) | 3);                      /* TFUNC replace */
        tvertex(0, 10, 20, 0, 0, 0xFFFFFFFFu);
        tvertex(1, 14, 24, 8, 8, 0xFFFFFFFFu);
        cmd(0x04, (6u << 16) | 2);
        end_list();
        const uint32_t want = per ? 0xFF00FF00u : 0xFF0000FFu;
        CHECK(pixel(11, 21) == want, "CLUT4 level 1, %s CLUT: 0x%08X", per ? "its own" : "a shared", pixel(11, 21));
    }
}

static void test_textured_sprite(void) {
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            psp_write32(TEX + (uint32_t)(y * 4 + x) * 4, texel_id(x, y));
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    tvertex(0, 10, 20, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 14, 24, 4, 4, 0xFFFFFFFFu);          /* 1:1 */
    cmd(0x04, (6u << 16) | 2);
    end_list();
    int bad = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            if (pixel(10 + x, 20 + y) != texel_id(x, y)) bad++;
    CHECK(bad == 0, "1:1 textured sprite: %d of 16 texels wrong (0,0)=0x%08X (3,2)=0x%08X",
          bad, pixel(10, 20), pixel(13, 22));

    /* Twice the size: each texel covers 2x2 pixels. */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 8, 8, 4, 4, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(5, 3) == texel_id(2, 1), "2x scaled: pixel (5,3) is texel (2,1): 0x%08X", pixel(5, 3));

    /* The same with TFLT linear: pixel (3,3) samples at (1.75, 1.75), between
     * texels (1..2, 1..2) with weights 12/16 and 4/16: (18,19,34,35) -> 22. */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    cmd(0xC6, (1u << 8) | 1u);
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 8, 8, 4, 4, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(3, 3) == 0xFF161616u, "2x bilinear: pixel (3,3) blends four texels: 0x%08X", pixel(3, 3));

    /* Minify linear only: the magnified sprite stays nearest... */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    cmd(0xC6, 1u);
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 8, 8, 4, 4, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(3, 3) == texel_id(1, 1), "2x, minify-only filter: nearest: 0x%08X", pixel(3, 3));

    /* ...and a half-size one blends: pixel (0,0) samples at (1, 1), the
     * middle of texels (0..1, 0..1): (1,2,17,18) -> 9. */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    cmd(0xC6, 1u);
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 2, 2, 4, 4, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(0, 0) == 0xFF090909u, "half size, minify filter: blends four texels: 0x%08X", pixel(0, 0));

    /* Linear at 1:1 lands on texel centres: the same as nearest. */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    cmd(0xC6, (1u << 8) | 1u);
    tvertex(0, 10, 20, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 14, 24, 4, 4, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    bad = 0;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            if (pixel(10 + x, 20 + y) != texel_id(x, y)) bad++;
    CHECK(bad == 0, "1:1 bilinear sprite: %d of 16 texels wrong", bad);

    /* Modulate: a half-grey vertex colour halves each channel. */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 2, 2, 0);
    psp_write32(TEX, 0xFF80FF40u);
    tvertex(0, 0, 0, 0, 0, 0xFF808080u);
    tvertex(1, 1, 1, 1, 1, 0xFF808080u);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(0, 0) == 0xFF408020u, "modulate by half grey: 0x%08X (want 0xFF408020)", pixel(0, 0));
}

/* Swizzle by moving blocks in storage order, independent of the renderer's
 * address arithmetic: 16-byte x 8-row blocks, row of blocks after row. */
static void swizzle_copy(uint32_t dst, uint32_t src, uint32_t row_bytes, uint32_t rows) {
    uint32_t o = 0;
    for (uint32_t by = 0; by < rows / 8; by++)
        for (uint32_t bx = 0; bx < row_bytes / 16; bx++)
            for (uint32_t r = 0; r < 8; r++)
                for (uint32_t i = 0; i < 16; i++)
                    psp_write8(dst + o++, psp_read8(src + (by * 8 + r) * row_bytes + bx * 16 + i));
}

static void test_clut4_swizzled(void) {
    /* 64x16 CLUT4: 32 bytes per row, so two blocks across and two down. The
     * index of texel (x, y) is (x + y) & 15. */
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 64; x += 2) {
            uint8_t lo = (uint8_t)((x + y) & 15), hi = (uint8_t)((x + 1 + y) & 15);
            psp_write8(TEXLIN + (uint32_t)(y * 32 + x / 2), (uint8_t)(lo | (hi << 4)));
        }
    swizzle_copy(TEX, TEXLIN, 32, 16);
    for (int i = 0; i < 16; i++) psp_write32(CLUT + (uint32_t)i * 4, 0xFF000000u | (uint32_t)(i * 0x0F0E0D));

    psp_ge_reset();
    clear_fb();
    begin_tex_list(4, 6, 4, 1);
    cmd(0xB0, CLUT & 0xFFFFFF);                    /* CBP */
    cmd(0xB1, (CLUT >> 8) & 0xF0000);              /* CBPH */
    cmd(0xC5, (0xFFu << 8) | 3);                   /* CMODE 8888, mask FF */
    cmd(0xC4, 2);                                  /* CLOAD 2 blocks = 16 entries */
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 64, 16, 64, 16, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();

    int bad = 0, fx = -1, fy = -1;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 64; x++) {
            uint32_t want = 0xFF000000u | (uint32_t)(((x + y) & 15) * 0x0F0E0D);
            if (pixel(x, y) != want) { if (!bad) { fx = x; fy = y; } bad++; }
        }
    CHECK(bad == 0, "swizzled CLUT4: %d of 1024 wrong, first at (%d,%d) = 0x%08X", bad, fx, fy,
          fx >= 0 ? pixel(fx, fy) : 0);

    /* The CLUT is captured at CLOAD: rewriting the palette afterwards does not
     * change a draw that follows without another load. */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(4, 6, 4, 1);
    cmd(0xB0, CLUT & 0xFFFFFF);
    cmd(0xB1, (CLUT >> 8) & 0xF0000);
    cmd(0xC5, (0xFFu << 8) | 3);
    cmd(0xC4, 2);
    end_list();
    psp_write32(CLUT + 4, 0xFF0000FFu);            /* entry 1 -> red, after the load */
    g_pc = 0;
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(1, 0) == 0xFF0F0E0Du, "CLUT is copied at load, not read at draw: 0x%08X", pixel(1, 0));
}

static void test_alpha_test_and_blend(void) {
    psp_write32(TEX + 0, 0x00FFFFFFu);             /* texel 0: transparent */
    psp_write32(TEX + 4, 0x800000FFu);             /* texel 1: half-alpha red */

    /* Alpha test GREATER 0 drops the transparent texel, keeps the other. */
    psp_ge_reset();
    for (int i = 0; i < 4; i++) psp_write32(FB + (uint32_t)i * 4, 0xFFFF0000u);   /* blue */
    begin_tex_list(3, 1, 0, 0);
    cmd(0x22, 1);                                  /* ATE */
    cmd(0xDB, (0xFFu << 16) | 6);                  /* ATST > 0 */
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 2, 1, 2, 1, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(0, 0) == 0xFFFF0000u, "alpha test drops alpha-0 texel: 0x%08X", pixel(0, 0));
    CHECK(pixel(1, 0) == 0xFF0000FFu, "alpha test keeps alpha-128 texel, not its alpha: 0x%08X", pixel(1, 0));

    /* SRC_ALPHA, ONE_MINUS_SRC_ALPHA, ADD: half red over blue. */
    psp_ge_reset();
    for (int i = 0; i < 4; i++) psp_write32(FB + (uint32_t)i * 4, 0xFFFF0000u);
    begin_tex_list(3, 1, 0, 0);
    cmd(0x21, 1);                                  /* ABE */
    cmd(0xDF, (0u << 8) | (3u << 4) | 2u);         /* ALPHA */
    tvertex(0, 1, 0, 1, 0, 0xFFFFFFFFu);
    tvertex(1, 2, 1, 2, 1, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    uint32_t c = pixel(1, 0);
    int r = (int)(c & 0xFF), b = (int)((c >> 16) & 0xFF), g = (int)((c >> 8) & 0xFF);
    CHECK(r >= 126 && r <= 130 && b >= 125 && b <= 129 && g == 0,
          "half red over blue blends to ~(128,0,127): 0x%08X", c);
}

/* One untextured sprite from (x0, 0) to (x1, 1) in colour c, with the
 * commands already in the list. */
static void flat_sprite(int x0, int x1, uint32_t c) {
    vertex(0, x0, 0, c);
    vertex(1, x1, 1, c);
    cmd(0x04, (6u << 16) | 2);
    end_list();
}

static void fill_row(uint32_t c) {
    for (int x = 0; x < 8; x++) psp_write32(FB + (uint32_t)x * 4, c);
}

/* The colour test, the stencil test and its operations, logic ops and the
 * write masks, in PPSSPP's order: colour test after fog, stencil around the
 * depth test, then blend and dither, the logic op, and the masks last. */
static void test_pixel_ops(void) {
    /* PMSKC keeps the bits it sets: here red stays as it was. */
    psp_ge_reset();
    fill_row(0xFF102030u);
    begin_list();
    cmd(0xE8, 0x0000FF);
    flat_sprite(0, 2, 0xFFAABBCCu);
    CHECK(pixel(0, 0) == 0xFFAABB30u, "write mask keeps red: 0x%08X", pixel(0, 0));

    /* Colour test EQUAL on red: the red sprite draws, the green one doesn't. */
    psp_ge_reset();
    fill_row(EMPTY);
    begin_list();
    cmd(0x27, 1);                                  /* CTE */
    cmd(0xD8, 2);                                  /* CTST equal */
    cmd(0xD9, 0x0000FF);                           /* CREF */
    cmd(0xDA, 0x0000FF);                           /* CMSK: red only */
    vertex(0, 0, 0, 0xFF0000FFu);
    vertex(1, 1, 1, 0xFF0000FFu);
    vertex(2, 1, 0, 0xFF00FF00u);
    vertex(3, 2, 1, 0xFF00FF00u);
    cmd(0x04, (6u << 16) | 4);
    end_list();
    CHECK(pixel(0, 0) == 0xFF0000FFu && pixel(1, 0) == EMPTY, "colour test: 0x%08X 0x%08X", pixel(0, 0), pixel(1, 0));

    /* Logic op XOR on RGB; alpha (the stencil) stays. */
    psp_ge_reset();
    fill_row(0xFF0F0F0Fu);
    begin_list();
    cmd(0x28, 1);                                  /* LOE */
    cmd(0xE6, 6);                                  /* LOP xor */
    flat_sprite(0, 1, 0xFFFFFFFFu);
    CHECK(pixel(0, 0) == 0xFFF0F0F0u, "logic op xor: 0x%08X", pixel(0, 0));

    /* Stencil: REPLACE 0x80 where a sprite passes, then draw red only where
     * the stencil equals 0x80, then INCR where the test fails. */
    psp_ge_reset();
    fill_row(0);
    begin_list();
    cmd(0x24, 1);                                  /* STE */
    cmd(0xDC, (0xFFu << 16) | (0x80u << 8) | 1);   /* STST always, ref 0x80 */
    cmd(0xDD, 2u << 16);                           /* SOP zpass replace */
    flat_sprite(0, 2, 0xFFFFFFFFu);
    CHECK(pixel(0, 0) == 0x80FFFFFFu && pixel(2, 0) == 0, "stencil replace on pass: 0x%08X", pixel(0, 0));
    begin_list();
    cmd(0x24, 1);
    cmd(0xDC, (0xFFu << 16) | (0x80u << 8) | 2);   /* STST equal 0x80 */
    cmd(0xDD, 4);                                  /* SOP fail incr */
    flat_sprite(0, 4, 0xFF0000FFu);
    CHECK(pixel(1, 0) == 0x800000FFu, "drawn where the stencil is 0x80: 0x%08X", pixel(1, 0));
    CHECK(pixel(3, 0) == 0x01000000u, "elsewhere only the stencil steps: 0x%08X", pixel(3, 0));

    /* PMSKA masks the stencil a REPLACE writes: the low nibble stays. */
    psp_ge_reset();
    fill_row(0x05000000u);
    begin_list();
    cmd(0x24, 1);
    cmd(0xDC, (0xFFu << 16) | (0xFFu << 8) | 1);
    cmd(0xDD, 2u << 16);
    cmd(0xE9, 0x0F);                               /* PMSKA */
    flat_sprite(0, 1, 0xFF000000u);
    CHECK(pixel(0, 0) == 0xF5000000u, "stencil write mask: 0x%08X", pixel(0, 0));

    /* A clear writes through the masks too. */
    psp_ge_reset();
    fill_row(0x11223344u);
    begin_list();
    cmd(0xD3, 1u | 1u << 8 | 1u << 9);             /* CLEAR colour and alpha */
    cmd(0xE8, 0xFF0000);                           /* keep blue */
    flat_sprite(0, 1, 0x88776655u);
    CHECK(pixel(0, 0) == 0x88226655u, "a masked clear: 0x%08X", pixel(0, 0));

    /* 4444: the stencil is the top nibble read as n * 17, INCR steps it by
     * 16, and PMSKC's red byte keeps red's four bits. */
    psp_ge_reset();
    psp_write16(FB, 0x1000);
    begin_list();
    cmd(0xD2, 2);                                  /* PSM 4444 */
    cmd(0x24, 1);
    cmd(0xDC, (0xFFu << 16) | 1);
    cmd(0xDD, 4u << 16);                           /* SOP zpass incr */
    cmd(0xE8, 0x0000FF);
    flat_sprite(0, 1, 0xFFFFFFFFu);
    CHECK(psp_read16(FB) == 0x2FF0, "4444 stencil incr and mask: 0x%04X", psp_read16(FB));
}

/* TRXKICK copies a block of pixels between buffers: base, stride (pixels),
 * position and size, 32 or 16 bits a pixel; overlapping rows copy as if
 * through a temporary. */
static void trx(uint32_t src, int sstride, int sx, int sy, uint32_t dst, int dstride, int dx, int dy,
                int w, int h, int bits32) {
    psp_ge_reset();
    begin_list();
    cmd(0xB2, src & 0xFFFFF0u);
    cmd(0xB3, ((src >> 8) & 0xFF0000u) | (uint32_t)sstride);
    cmd(0xB4, dst & 0xFFFFF0u);
    cmd(0xB5, ((dst >> 8) & 0xFF0000u) | (uint32_t)dstride);
    cmd(0xEB, (uint32_t)(sy << 10 | sx));
    cmd(0xEC, (uint32_t)(dy << 10 | dx));
    cmd(0xEE, (uint32_t)((h - 1) << 10 | (w - 1)));
    cmd(0xEA, bits32 ? 1 : 0);
    end_list();
}

static void test_block_transfer(void) {
    clear_fb();
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 4; x++) psp_write32(FB + (uint32_t)(y * 480 + x) * 4, 0xFF000000u | (uint32_t)(y * 16 + x));
    trx(FB, 480, 0, 0, FB, 480, 10, 5, 4, 2, 1);
    CHECK(pixel(10, 5) == 0xFF000000u && pixel(13, 6) == 0xFF000013u && pixel(14, 6) == EMPTY,
          "32-bit block to (10,5): 0x%08X 0x%08X 0x%08X", pixel(10, 5), pixel(13, 6), pixel(14, 6));

    /* From RAM, 16 bits a pixel, stride 8. */
    for (int i = 0; i < 16; i++) psp_write16(TEX + (uint32_t)i * 2, (uint16_t)(0x100 + i));
    trx(TEX, 8, 2, 1, FB + 0x10000, 64, 0, 0, 3, 1, 0);
    CHECK(psp_read16(FB + 0x10000) == 0x10A && psp_read16(FB + 0x10004) == 0x10C,
          "16-bit block from RAM: 0x%04X 0x%04X", psp_read16(FB + 0x10000), psp_read16(FB + 0x10004));

    /* Overlapping: a row moved one pixel right keeps its values. */
    trx(FB, 480, 0, 0, FB, 480, 1, 0, 4, 1, 1);
    CHECK(pixel(1, 0) == 0xFF000000u && pixel(4, 0) == 0xFF000003u, "overlapping copy: 0x%08X 0x%08X",
          pixel(1, 0), pixel(4, 0));
}

static void test_clear_mode_and_scissor(void) {
    psp_write32(TEX, 0xFF00FF00u);
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 0, 0, 0);
    cmd(0xD3, (7u << 8) | 1);                      /* CLEAR on: texture ignored */
    tvertex(0, 0, 0, 0, 0, 0xFF123456u);
    tvertex(1, 4, 4, 1, 1, 0xFF123456u);
    cmd(0x04, (6u << 16) | 2);
    cmd(0xD3, 0);
    cmd(0xD4, (2u << 10) | 2u);                    /* SCISSOR (2,2)-(3,3) */
    cmd(0xD5, (3u << 10) | 3u);
    tvertex(2, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(3, 8, 8, 1, 1, 0xFFFFFFFFu);
    cmd(0x01, (VERTS + 32) & 0xFFFFFF);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(0, 0) == 0xFF123456u, "clear mode writes the vertex colour: 0x%08X", pixel(0, 0));
    CHECK(pixel(2, 2) == 0xFF00FF00u, "inside the scissor is textured: 0x%08X", pixel(2, 2));
    CHECK(pixel(5, 5) == EMPTY, "outside the scissor is untouched: 0x%08X", pixel(5, 5));
    CHECK(pixel(1, 1) == 0xFF123456u, "scissor kept the clear at (1,1): 0x%08X", pixel(1, 1));

    /* A depth-only clear (bit 10) leaves the colour buffer alone. */
    psp_ge_reset();
    g_pc = 0;
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, VTYPE_TEX);
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x01, VERTS & 0xFFFFFF);
    cmd(0xD3, (4u << 8) | 1);
    tvertex(0, 0, 0, 0, 0, 0xFF0000FFu);
    tvertex(1, 4, 4, 1, 1, 0xFF0000FFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(0, 0) == 0xFF123456u, "depth-only clear keeps the colour: 0x%08X", pixel(0, 0));
}

/* FBP is an offset into VRAM: games send the pointer relative to eDRAM
 * (sceGuDrawBuffer's 0x88000 is the second buffer), so the high byte is 0.
 * Taken as an absolute address it lands in main RAM. For a module loaded
 * at vaddr 0 that is the game's own code and data. WTF overwrote a jump table
 * this way and every clear went to RAM instead of the screen. */
static void test_framebuffer_is_vram_relative(void) {
    const uint32_t rel = 0x00088000u, ram_probe = rel + (100u * 480u + 150u) * 4u;
    const int ram_ok = psp_mem_ptr(ram_probe, 4) != NULL;
    if (ram_ok) psp_write32(ram_probe, 0x12345678u);
    psp_ge_reset();
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, rel);                       /* FBP, relative */
    cmd(0x9D, 480);                       /* FBW, high byte 0 */
    cmd(0x12, VTYPE_2D);
    cmd(0x01, VERTS & 0xFFFFFF);
    vertex(0, 100, 50, 0xFF00FF00u);
    vertex(1, 200, 150, 0xFF00FF00u);
    cmd(0x04, (6u << 16) | 2);
    end_list();

    uint32_t got = psp_read32(PSP_VRAM_BASE + ram_probe);
    CHECK((got & 0xFFFFFFu) == 0x00FF00u, "relative FBP draws into VRAM at 0x%08X: 0x%08X",
          PSP_VRAM_BASE + ram_probe, got);
    if (ram_ok)
        CHECK(psp_read32(ram_probe) == 0x12345678u,
              "relative FBP must not write main RAM at 0x%08X: 0x%08X",
              ram_probe, psp_read32(ram_probe));
}

/* ---- DXT, depth, sampling, vertex flow, lighting ------------------------ */

/* One DXT1 block, PSP layout: the 2-bit indices first (a byte per row), then
 * the two 565 endpoints. Endpoint 0 > endpoint 1 selects four-colour mode, so
 * indices 2 and 3 are the 2/3 and 1/3 blends. */
static void test_dxt1(void) {
    psp_write32(TEX, 0xE4E4E4E4u);                 /* every row: 0, 1, 2, 3 */
    psp_write16(TEX + 4, 0xF800);                  /* endpoint 0: blue */
    psp_write16(TEX + 6, 0x001F);                  /* endpoint 1: red */
    psp_ge_reset();
    clear_fb();
    begin_tex_list(8, 2, 2, 0);                    /* DXT1, 4x4 */
    tvertex(0, 0, 0, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 4, 4, 4, 4, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(0, 0) == 0xFFFF0000u, "DXT1 index 0 is endpoint 0 (blue): 0x%08X", pixel(0, 0));
    CHECK(pixel(1, 0) == 0xFF0000FFu, "DXT1 index 1 is endpoint 1 (red): 0x%08X", pixel(1, 0));
    CHECK(pixel(2, 0) == 0xFFAA0055u, "DXT1 index 2 is 2/3 endpoint 0: 0x%08X", pixel(2, 0));
    CHECK(pixel(3, 3) == 0xFF5500AAu, "DXT1 index 3 is 1/3 endpoint 0: 0x%08X", pixel(3, 3));
    CHECK(psp_render_unsupported_texels() == 0, "no texel was undecodable");
}

/* Through-mode sprites with a depth: GEQUAL keeps the nearer (larger) one,
 * and an equal depth passes, so coplanar layers draw in order. */
static void zsprite(int idx, int x0, int y0, int x1, int y1, int z, uint32_t rgba) {
    for (int k = 0; k < 2; k++) {
        uint32_t a = VERTS + (uint32_t)(idx + k) * 12;
        psp_write32(a, rgba);
        psp_write16(a + 4, (uint16_t)(k ? x1 : x0));
        psp_write16(a + 6, (uint16_t)(k ? y1 : y0));
        psp_write16(a + 8, (uint16_t)z);
    }
}

static void test_depth(void) {
    const uint32_t ZB = 0x00110000u;               /* VRAM-relative, like FBP */
    for (uint32_t i = 0; i < 16u * 480u; i++) psp_write16(PSP_VRAM_BASE + ZB + i * 2, 0);
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x9E, ZB & 0xFFFFFF);                      /* ZBP */
    cmd(0x9F, 480);                                /* ZBW */
    cmd(0x23, 1);                                  /* ZTE */
    cmd(0xDE, 7);                                  /* ZTST GEQUAL */
    zsprite(0, 0, 0, 8, 8, 100, 0xFF0000FFu);
    zsprite(2, 4, 0, 12, 8, 50, 0xFF00FF00u);      /* farther: hidden where they overlap */
    zsprite(4, 0, 4, 4, 8, 100, 0xFFFF0000u);      /* equal: drawn */
    cmd(0x04, (6u << 16) | 6);
    end_list();
    CHECK(pixel(2, 2) == 0xFF0000FFu, "nearer sprite drawn: 0x%08X", pixel(2, 2));
    CHECK(pixel(6, 2) == 0xFF0000FFu, "farther sprite hidden behind it: 0x%08X", pixel(6, 2));
    CHECK(pixel(10, 2) == 0xFF00FF00u, "farther sprite drawn where uncovered: 0x%08X", pixel(10, 2));
    CHECK(pixel(2, 6) == 0xFFFF0000u, "equal depth passes GEQUAL: 0x%08X", pixel(2, 6));
}

/* Attributes are sampled at pixel centres. This is WTF's LED panel: a quad
 * 243 pixels wide mapping 244 texels, 16 rows 1:1, as two triangles. At the
 * pixel corner the v of row 2 came out 1.99999 and floored to row 1, and the
 * panel -- lit dots on every other row -- lost whole rows. */
static void test_samples_at_pixel_centres(void) {
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 256; x++)
            psp_write32(TEX + (uint32_t)(y * 256 + x) * 4, 0xFF000000u | (uint32_t)(y + 1));
    psp_ge_reset();
    clear_fb();
    begin_tex_list(3, 8, 4, 0);                    /* 8888, 256x16 */
    cmd(0xC9, (1u << 8) | 3);                      /* replace */
    tvertex(0, 118, 159, 0, 0, 0xFFFFFFFFu);
    tvertex(1, 361, 159, 244, 0, 0xFFFFFFFFu);
    tvertex(2, 118, 175, 0, 16, 0xFFFFFFFFu);
    tvertex(3, 361, 175, 244, 16, 0xFFFFFFFFu);
    tvertex(4, 118, 175, 0, 16, 0xFFFFFFFFu);
    tvertex(5, 361, 159, 244, 0, 0xFFFFFFFFu);
    cmd(0x04, (3u << 16) | 6);
    end_list();
    int bad = 0, first = -1;
    for (int y = 0; y < 16; y++)
        for (int x = 120; x < 360; x += 7)
            if (pixel(x, 159 + y) != (0xFF000000u | (uint32_t)(y + 1))) { bad++; if (first < 0) first = y; }
    CHECK(bad == 0, "every row samples its own texel row: %d wrong, first in row %d", bad, first);
}

/* One float-position, 8888-colour through-mode vertex: 16 bytes. */
#define VTYPE_2DF ((7u << 2) | (3u << 7) | (1u << 23))
static void subvertex(int idx, float x, float y, uint32_t rgba) {
    const uint32_t a = VERTS + (uint32_t)idx * 16;
    union { float f; uint32_t u; } cx = { x }, cy = { y };
    psp_write32(a, rgba);
    psp_write32(a + 4, cx.u);
    psp_write32(a + 8, cy.u);
    psp_write32(a + 12, 0);
}

/* Positions are 12.4, sampled 7/16 into each pixel (PPSSPP's rules). */
static void test_subpixel(void) {
    /* A sprite draws the pixels whose centre (x + 0.5) lies within its
     * corners, both included: 10.5 .. 20.5 covers pixels 10 to 20. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_2DF);
    subvertex(0, 10.5f, 5.0f, 0xFF0000FFu);
    subvertex(1, 20.5f, 8.0f, 0xFF0000FFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(10, 6) == 0xFF0000FFu && pixel(20, 6) == 0xFF0000FFu, "half-pixel sprite ends: %08X %08X",
          pixel(10, 6), pixel(20, 6));
    CHECK(pixel(9, 6) == EMPTY && pixel(21, 6) == EMPTY, "half-pixel sprite outside: %08X %08X",
          pixel(9, 6), pixel(21, 6));

    /* Two triangles sharing a diagonal, corners off the pixel grid, added
     * together: a pixel drawn twice turns yellow, one missed stays black. The
     * corners land on 10.25, 50.875, 10.6875 and 40.1875 (16ths, truncated),
     * so sample points x + 7/16 cover columns 10-50 and rows 11-39 exactly. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_2DF);
    cmd(0x21, 1);                                  /* ABE */
    cmd(0xDF, 10u | (10u << 4));                   /* ALPHA: SFIX + DFIX */
    cmd(0xE0, 0xFFFFFF);
    cmd(0xE1, 0xFFFFFF);
    subvertex(0, 10.3f, 10.7f, 0xFF0000FFu);
    subvertex(1, 50.9f, 10.7f, 0xFF0000FFu);
    subvertex(2, 50.9f, 40.2f, 0xFF0000FFu);
    subvertex(3, 10.3f, 10.7f, 0xFF00FF00u);
    subvertex(4, 50.9f, 40.2f, 0xFF00FF00u);
    subvertex(5, 10.3f, 40.2f, 0xFF00FF00u);
    cmd(0x04, (3u << 16) | 6);
    end_list();
    int twice = 0, missed = 0, stray = 0;
    for (int y = 5; y < 46; y++)
        for (int x = 5; x < 56; x++) {
            const uint32_t p = pixel(x, y);
            const int in = x >= 10 && x <= 50 && y >= 11 && y <= 39;
            if (p == 0xFF00FFFFu) twice++;
            else if (in && p == EMPTY) missed++;
            else if (!in && p != EMPTY) stray++;
        }
    CHECK(!twice && !missed && !stray, "shared subpixel edge: %d drawn twice, %d missed, %d outside",
          twice, missed, stray);
}

/* A white transformed quad over (120, 68)-(360, 204), untextured, with depth
 * `zpos` everywhere; `extra` adds state commands before the PRIM. */
static void quad_3d(float zpos, void (*extra)(void)) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_3D);
    fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);       /* XSCALE, YSCALE */
    fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);       /* XPOS, YPOS */
    fcmd(0x44, 0.0f);    fcmd(0x47, zpos);          /* ZSCALE, ZPOS */
    cmd(0x4C, (2048 - 240) << 4);
    cmd(0x4D, (2048 - 136) << 4);
    fvertex(0, -0.5f,  0.5f, 0, 0);
    fvertex(1,  0.5f,  0.5f, 1, 0);
    fvertex(2, -0.5f, -0.5f, 0, 1);
    fvertex(3,  0.5f, -0.5f, 1, 1);
    if (extra) extra();
    cmd(0x04, (4u << 16) | 4);
    end_list();
}

static void maxz_below(void) { cmd(0xD6, 0x1000); cmd(0xD7, 20000); }
static void fog_half(void) {
    cmd(0x1F, 1);                                  /* FGE */
    fcmd(0xCD, 0.5f); fcmd(0xCE, 1.0f);            /* view z 0: (0 + 0.5) * 1 */
    cmd(0xCF, 0x0000FF);                           /* red */
}

/* State one game's lists set that the earlier tests leave at defaults:
 * culling, the drawing region, the depth range, fog and dithering, each as
 * PPSSPP's software renderer applies it. */
static void test_ge_features(void) {
    /* Culling. (10,10) (30,10) (10,30) has a positive edge function; CULL 1
     * keeps that winding, CULL 0 the other. A strip's odd triangle winds the
     * other way and flips the sense, so a strip quad is kept or dropped
     * whole: unflipped, each mode would keep one half. */
    for (int ccw = 0; ccw < 2; ccw++) {
        psp_ge_reset();
        clear_fb();
        begin_list();
        cmd(0x12, VTYPE_2DF);
        cmd(0x1D, 1);                              /* BCE */
        cmd(0x9B, (uint32_t)ccw);                  /* CULL */
        subvertex(0, 10, 10, 0xFF0000FFu); subvertex(1, 30, 10, 0xFF0000FFu); subvertex(2, 10, 30, 0xFF0000FFu);
        subvertex(3, 50, 10, 0xFF00FF00u); subvertex(4, 50, 30, 0xFF00FF00u); subvertex(5, 70, 10, 0xFF00FF00u);
        cmd(0x04, (3u << 16) | 6);
        subvertex(6, 90, 10, 0xFFFF0000u); subvertex(7, 110, 10, 0xFFFF0000u);
        subvertex(8, 90, 30, 0xFFFF0000u); subvertex(9, 110, 30, 0xFFFF0000u);
        cmd(0x04, (4u << 16) | 4);                 /* continues after the list's vertices */
        end_list();
        CHECK((pixel(13, 13) != EMPTY) == ccw, "CULL %d, positive winding: %08X", ccw, pixel(13, 13));
        CHECK((pixel(53, 13) != EMPTY) == !ccw, "CULL %d, negative winding: %08X", ccw, pixel(53, 13));
        CHECK((pixel(93, 13) == 0xFFFF0000u) == ccw && (pixel(107, 27) == 0xFFFF0000u) == ccw,
              "CULL %d, strip quad halves: %08X %08X", ccw, pixel(93, 13), pixel(107, 27));
    }

    /* REGION2 bounds drawing like the scissor; the nearer far corner wins. */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_2DF);
    cmd(0x16, 19u | (19u << 10));                  /* REGION2 */
    subvertex(0, 0, 0, 0xFF0000FFu);
    subvertex(1, 40, 40, 0xFF0000FFu);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(19, 19) == 0xFF0000FFu && pixel(20, 5) == EMPTY && pixel(5, 20) == EMPTY,
          "region ends at (19, 19): %08X %08X %08X", pixel(19, 19), pixel(20, 5), pixel(5, 20));

    /* MINZ/MAXZ drop transformed fragments outside the range. */
    quad_3d(30000.0f, NULL);
    CHECK(pixel(240, 136) == 0xFFFFFFFFu, "depth 30000 within the default range: %08X", pixel(240, 136));
    quad_3d(30000.0f, maxz_below);
    CHECK(pixel(240, 136) == EMPTY, "depth 30000 above MAXZ 20000: %08X", pixel(240, 136));

    /* Fog factor 0.5 is 128/256: white moves halfway to red, rounding up. */
    quad_3d(30000.0f, fog_half);
    CHECK(pixel(240, 136) == 0xFF8080FFu, "half fog toward red: %08X", pixel(240, 136));

    /* Dither: DITH0's low nibble 0xC is -4 at (0, 0) of each 4x4 cell, added
     * before clamping; drawn in clear mode as well. */
    for (int clear = 0; clear < 2; clear++) {
        psp_ge_reset();
        clear_fb();
        begin_list();
        cmd(0x12, VTYPE_2DF);
        cmd(0x20, 1);                              /* DTE */
        cmd(0xE2, 0x00000C);
        if (clear) cmd(0xD3, 1u | (1u << 8) | (1u << 9));
        subvertex(0, 8, 8, 0xFF808080u);
        subvertex(1, 16, 16, 0xFF808080u);
        cmd(0x04, (6u << 16) | 2);
        end_list();
        CHECK(pixel(8, 8) == 0xFF7C7C7Cu && pixel(9, 8) == 0xFF808080u,
              "dither (clear %d): %08X %08X", clear, pixel(8, 8), pixel(9, 8));
    }

    /* Morphing: two sets per vertex, 32 bytes a vertex, weighted 1/4 and 3/4.
     * Through mode blends colour only (as PPSSPP): red and green give 63 red,
     * 191 green (truncated), and the corners stay the first set's (0,0)-(40,40). */
    psp_ge_reset();
    clear_fb();
    begin_list();
    cmd(0x12, VTYPE_2DF | (1u << 18));             /* morph count 2 */
    fcmd(0x2C, 0.25f); fcmd(0x2D, 0.75f);          /* MW0, MW1 */
    subvertex(0, 0, 0, 0xFF0000FFu);   subvertex(1, 40, 40, 0xFF00FF00u);
    subvertex(2, 40, 40, 0xFF0000FFu); subvertex(3, 80, 80, 0xFF00FF00u);
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(pixel(20, 20) == 0xFF00BF3Fu && pixel(50, 50) == EMPTY,
          "morphed sprite: %08X %08X", pixel(20, 20), pixel(50, 50));
}

/* What a backend other than software is told: whole transformed primitives
 * with their transform, a state id that changes with the state, the end of
 * each list, the buffer shown, and CPU access to VRAM (the GE's own reads and
 * writes, inside a list, are not reported). */
static struct {
    int draws, finishes, presents, counts[8], behind[8];
    uint32_t ids[8], present_addr, vram_addr, vram_size;
    int vram_reads, vram_writes, has_xf[8];
    float pos0[3], proj10;
} g_rec;

static int rec_init(int w, int h) { (void)w; (void)h; return 0; }
static void rec_noop(void) { }
static void rec_target(uint32_t a, uint32_t s, int f) { (void)a; (void)s; (void)f; }
static void rec_draw(int prim, const psp_vertex *v, int n, const psp_draw_state *st) {
    (void)prim;
    const int i = g_rec.draws++ & 7;
    g_rec.ids[i] = st->id;
    g_rec.counts[i] = n;
    g_rec.has_xf[i] = st->xf != NULL;
    g_rec.behind[i] = 0;
    for (int k = 0; k < n; k++) g_rec.behind[i] += v[k].behind;
    if (st->xf) { memcpy(g_rec.pos0, v[0].pos, sizeof g_rec.pos0); g_rec.proj10 = st->xf->proj[10]; }
}
/* A matrix word carries the top 24 bits of a float. */
static float f24_of(float f) { union { float f; uint32_t u; } c; c.f = f; c.u &= 0xFFFFFF00u; return c.f; }
static void rec_finish(void) { g_rec.finishes++; }
static void rec_present(uint32_t a, uint32_t s, int f) { (void)s; (void)f; g_rec.presents++; g_rec.present_addr = a; }
static void rec_vram(uint32_t a, uint32_t n, int write) {
    g_rec.vram_addr = a; g_rec.vram_size = n;
    if (write) g_rec.vram_writes++; else g_rec.vram_reads++;
}
static const psp_render_backend rec_backend = {
    "record", rec_init, rec_noop, rec_target, rec_draw, rec_finish, rec_present, rec_vram
};

static void test_backend_hooks(void) {
    memset(&g_rec, 0, sizeof g_rec);
    psp_render_use(&rec_backend);

    /* Same state, same id; a state command in between, a new one. */
    psp_ge_reset();
    begin_list();
    vertex(0, 10, 10, 0xFFFFFFFFu);
    vertex(1, 20, 20, 0xFFFFFFFFu);
    vertex(2, 30, 30, 0xFFFFFFFFu);
    vertex(3, 40, 40, 0xFFFFFFFFu);
    vertex(4, 50, 50, 0xFFFFFFFFu);
    vertex(5, 60, 60, 0xFFFFFFFFu);
    cmd(0x04, (6u << 16) | 2);
    cmd(0x04, (6u << 16) | 2);                     /* continues from vertex 2 */
    cmd(0x21, 1);                                  /* ABE */
    cmd(0x04, (6u << 16) | 2);
    end_list();
    CHECK(g_rec.draws == 3, "three sprites, got %d draws", g_rec.draws);
    CHECK(g_rec.ids[0] == g_rec.ids[1] && g_rec.ids[2] != g_rec.ids[1], "state ids %u %u %u",
          g_rec.ids[0], g_rec.ids[1], g_rec.ids[2]);
    CHECK(!g_rec.has_xf[0], "through mode has no transform");
    CHECK(g_rec.finishes >= 1, "finish after the list");

    /* A transformed triangle with a vertex behind the eye arrives whole,
     * with its model-space positions and the transform. */
    psp_ge_reset();
    memset(&g_rec, 0, sizeof g_rec);
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, (7u << 2) | (3u << 7));
    cmd(0x01, VERTS & 0xFFFFFF);
    fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
    fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
    cmd(0x4C, (2048 - 240) << 4);
    cmd(0x4D, (2048 - 136) << 4);
    cmd(0x3E, 0);
    const float proj[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, -101.0f / 99, -1,  0, 0, -200.0f / 99, 0 };
    for (int k = 0; k < 16; k++) fcmd(0x3F, proj[k]);
    const float tri[3][3] = { { -1, -1, -2 }, { 1, -1, -2 }, { 0, -1, 2 } };
    for (int i = 0; i < 3; i++) {
        const uint32_t a = VERTS + (uint32_t)i * 16;
        psp_write32(a, 0xFFFFFFFFu);
        for (int k = 0; k < 3; k++) psp_write32(a + 4 + (uint32_t)k * 4, fbits(tri[i][k]));
    }
    cmd(0x04, (3u << 16) | 3);
    end_list();
    CHECK(g_rec.draws == 1 && g_rec.counts[0] == 3 && g_rec.behind[0] == 1,
          "whole triangle: %d draws, %d vertices, %d behind", g_rec.draws, g_rec.counts[0], g_rec.behind[0]);
    CHECK(g_rec.has_xf[0] && g_rec.proj10 == f24_of(-101.0f / 99), "the transform comes along");
    CHECK(g_rec.pos0[0] == -1 && g_rec.pos0[1] == -1 && g_rec.pos0[2] == -2, "model position %g %g %g",
          g_rec.pos0[0], g_rec.pos0[1], g_rec.pos0[2]);

    /* sceDisplaySetFrameBuf presents; the CPU reading and writing VRAM is
     * reported, the GE's own drawing is not. */
    call(0x289D82FE, 0x04088000u, 512, 3, 1);
    CHECK(g_rec.presents == 1 && g_rec.present_addr == 0x04088000u, "present: %d at %08X",
          g_rec.presents, g_rec.present_addr);
    (void)psp_read32(FB + 64);
    CHECK(g_rec.vram_reads == 1 && g_rec.vram_addr == FB + 64 && g_rec.vram_size == 4,
          "VRAM read: %d at %08X size %u", g_rec.vram_reads, g_rec.vram_addr, g_rec.vram_size);
    psp_write16(FB + 66, 0);
    CHECK(g_rec.vram_writes == 1 && g_rec.vram_size == 2, "VRAM write: %d size %u",
          g_rec.vram_writes, g_rec.vram_size);
    psp_render_use(NULL);
    CHECK(strcmp(psp_render_current()->name, "software") == 0, "NULL goes back to software");
}

/* A PRIM leaves the vertex pointer after what it used, so a second PRIM with
 * no VADDR continues from there; with an index type, vertices come through
 * the index list instead and IADDR advances. */
static void test_vertex_flow(void) {
    psp_ge_reset();
    clear_fb();
    begin_list();
    vertex(0, 0, 0, 0xFF0000FFu);
    vertex(1, 4, 4, 0xFF0000FFu);
    vertex(2, 10, 0, 0xFF00FF00u);
    vertex(3, 14, 4, 0xFF00FF00u);
    cmd(0x04, (6u << 16) | 2);
    cmd(0x04, (6u << 16) | 2);                     /* no new VADDR */
    psp_write8(VERTS + 0x400, 3);                  /* indices: vertex 2 then 3 */
    psp_write8(VERTS + 0x401, 2);
    psp_write8(VERTS + 0x402, 0);
    psp_write8(VERTS + 0x403, 1);
    cmd(0x12, VTYPE_2D | (1u << 11));              /* 8-bit indices */
    cmd(0x01, VERTS & 0xFFFFFF);
    cmd(0x02, (VERTS + 0x400) & 0xFFFFFF);         /* IADDR */
    cmd(0x04, (6u << 16) | 2);                     /* corners 3, 2: still the green box */
    cmd(0x04, (6u << 16) | 2);                     /* IADDR moved on: 0, 1, the red box */
    end_list();
    CHECK(pixel(2, 2) == 0xFF0000FFu, "first sprite: 0x%08X", pixel(2, 2));
    CHECK(pixel(12, 2) == 0xFF00FF00u, "second PRIM continued from the vertex pointer: 0x%08X", pixel(12, 2));
    CHECK(psp_ge_pixels() == 4 * 16, "indexed sprites drew the same boxes again: %llu pixels",
          (unsigned long long)psp_ge_pixels());
}

/* One directional light along +z on a face whose normal is +z: the face takes
 * the full diffuse colour. Turned to +x, N.L is 0 and only ambient (none)
 * remains. Lights are in world space and act only on transformed vertices. */
static void lit_quad(float lx, float lz) {
    psp_ge_reset();
    clear_fb();
    g_pc = 0;
    cmd(0x10, (VERTS >> 8) & 0xFF0000);
    cmd(0x9C, FB & 0xFFFFFF);
    cmd(0x9D, ((FB >> 8) & 0xFF0000) | 480);
    cmd(0x12, (3u << 5) | (3u << 7));              /* float normal, float position */
    cmd(0x01, VERTS & 0xFFFFFF);
    fcmd(0x42, 240.0f);  fcmd(0x43, -136.0f);
    fcmd(0x45, 2048.0f); fcmd(0x46, 2048.0f);
    cmd(0x4C, (2048 - 240) << 4);
    cmd(0x4D, (2048 - 136) << 4);
    cmd(0x17, 1);                                  /* LTE */
    cmd(0x18, 1);                                  /* light 0 on */
    cmd(0x5F, 0);                                  /* directional, diffuse only */
    fcmd(0x63, lx); fcmd(0x64, 0); fcmd(0x65, lz);
    cmd(0x90, 0xFFFFFF);                           /* light 0 diffuse: white */
    cmd(0x56, 0x0000FF);                           /* material diffuse: red */
    cmd(0x5C, 0);                                  /* no ambient light */
    const float q[4][2] = { { -0.5f, 0.5f }, { 0.5f, 0.5f }, { -0.5f, -0.5f }, { 0.5f, -0.5f } };
    for (int i = 0; i < 4; i++) {
        uint32_t a = VERTS + (uint32_t)i * 24;
        psp_write32(a + 0, 0); psp_write32(a + 4, 0); psp_write32(a + 8, fbits(1.0f));
        psp_write32(a + 12, fbits(q[i][0])); psp_write32(a + 16, fbits(q[i][1])); psp_write32(a + 20, 0);
    }
    cmd(0x04, (4u << 16) | 4);
    end_list();
}

static void test_lighting(void) {
    lit_quad(0, 1);
    CHECK(pixel(240, 136) == 0xFF0000FFu, "light along the normal: full diffuse: 0x%08X", pixel(240, 136));
    lit_quad(1, 0);
    CHECK(pixel(240, 136) == 0xFF000000u, "light across the face: no diffuse: 0x%08X", pixel(240, 136));
}

int main(void) {
    if (psp_mem_init() != 0) { printf("memory init failed\n"); return 1; }
    psp_cpu_reset();
    psp_hle_init();
    psp_cpu.r[PSP_REG_SP] = 0x08F00000u;

    test_sprite();
    test_triangle();
    test_winding();
    test_clipping();
    test_transformed_quad();
    test_skinning();
    test_bbox();
    test_fog_inf();
    test_ge_signal();
    test_ge_stack();
    test_ge_sync();
    test_mip();
    test_mip_clut4();
    test_uv_gen();
    test_patches();
    test_near_clip();
    test_sprite_behind();
    test_perspective_texture();
    test_lines_and_points();
    test_triangle_strip();
    test_framebuffer_is_vram_relative();
    test_textured_sprite();
    test_clut4_swizzled();
    test_alpha_test_and_blend();
    test_clear_mode_and_scissor();
    test_pixel_ops();
    test_block_transfer();
    test_dxt1();
    test_depth();
    test_samples_at_pixel_centres();
    test_subpixel();
    test_ge_features();
    test_backend_hooks();
    test_vertex_flow();
    test_lighting();
    test_backend_selection();

    psp_mem_free();
    printf(failures ? "raster: %d failure(s)\n" : "raster: all tests passed\n", failures);
    return failures ? 1 : 0;
}
