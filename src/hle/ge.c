/* psprecomp — sceGe_user.
 *
 * The GE is the PSP's GPU. It is not driven by function calls: user code builds
 * a **display list** — an array of 32-bit words, each an 8-bit command and 24
 * bits of argument — and hands the GE a pointer plus a *stall address*. The GE
 * consumes commands up to the stall, and the CPU moves the stall forward as it
 * writes more. That producer/consumer arrangement is the whole API.
 *
 * So `sceGu*` (the list-building library) is ordinary user code and gets
 * recompiled like anything else. Only list *execution* is emulated, and that is
 * this file.
 *
 * ## What this does and does not do
 *
 * It walks the list, follows control flow (JUMP/CALL/RET/END/FINISH), tracks
 * the state commands that matter, decodes and transforms vertices, and hands
 * assembled primitives plus a psp_draw_state to the render backend, which
 * rasterizes them (src/render.c). See the rasterizer section below for what
 * is and is not decoded.
 *
 * psp_ge_dump_stats() reports what the game asked for, including every
 * command not decoded, by opcode, with the last argument it carried. During
 * bring-up that census answers "what is the game drawing, and with what state"
 * before any pixel is trusted.
 */

#include "psprecomp/hle.h"
#include "psprecomp/render.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Display-list opcodes. Only the ones the walk needs to be correct about are
 * named; everything else is counted rather than guessed at, because a
 * misidentified state command silently changes rendering. */
#define GE_NOP          0x00
#define GE_VADDR        0x01
#define GE_IADDR        0x02
#define GE_PRIM         0x04
#define GE_BEZIER       0x05
#define GE_SPLINE       0x06
#define GE_JUMP         0x08
#define GE_BJUMP        0x09
#define GE_CALL         0x0A
#define GE_RET          0x0B
#define GE_END          0x0C
#define GE_SIGNAL       0x0E
#define GE_FINISH       0x0F
#define GE_BASE         0x10
#define GE_VTYPE        0x12
#define GE_OFFSET_ADDR  0x13
#define GE_ORIGIN_ADDR  0x14
#define GE_TME          0x1E
#define GE_LTE          0x17
#define GE_ABE          0x21
#define GE_ATE          0x22
#define GE_ZTE          0x23
#define GE_ZSCALE       0x44
#define GE_ZPOS         0x47
#define GE_RNORM        0x51
#define GE_CMAT         0x53
#define GE_EMC          0x54
#define GE_DMC          0x56
#define GE_SMC          0x57
#define GE_SPOW         0x5B
#define GE_ALC          0x5C
#define GE_ALA          0x5D
#define GE_ZBP          0x9E
#define GE_ZBW          0x9F
#define GE_ZTST         0xDE
#define GE_ZMSK         0xE7
#define GE_WMS          0x3A
#define GE_WORLD        0x3B
#define GE_VMS          0x3C
#define GE_VIEW         0x3D
#define GE_PMS          0x3E
#define GE_PROJ         0x3F
#define GE_XSCALE       0x42
#define GE_YSCALE       0x43
#define GE_XPOS         0x45
#define GE_YPOS         0x46
#define GE_USCALE       0x48
#define GE_VSCALE       0x49
#define GE_UOFFSET      0x4A
#define GE_VOFFSET      0x4B
#define GE_OFFSETX      0x4C
#define GE_OFFSETY      0x4D
#define GE_SHADE        0x50
#define GE_AMC          0x55
#define GE_AMA          0x58
#define GE_FBP          0x9C
#define GE_FBW          0x9D
#define GE_TBP0         0xA0
#define GE_TBW0         0xA8
#define GE_CBP          0xB0
#define GE_CBPH         0xB1
#define GE_TSIZE0       0xB8
#define GE_TMODE        0xC2
#define GE_TPSM         0xC3
#define GE_CLOAD        0xC4
#define GE_CMODE        0xC5
#define GE_TFLT         0xC6
#define GE_TWRAP        0xC7
#define GE_TFUNC        0xC9
#define GE_TEC          0xCA
#define GE_PSM          0xD2
#define GE_CLEAR        0xD3
#define GE_SCISSOR1     0xD4
#define GE_SCISSOR2     0xD5
#define GE_REGION2      0x16
#define GE_BCE          0x1D
#define GE_MW0          0x2C
#define GE_MW7          0x33
#define GE_FGE          0x1F
#define GE_DTE          0x20
#define GE_CULL         0x9B
#define GE_FOG1         0xCD
#define GE_FOG2         0xCE
#define GE_FC           0xCF
#define GE_MINZ         0xD6
#define GE_MAXZ         0xD7
#define GE_DITH0        0xE2
#define GE_DITH3        0xE5
#define GE_ATST         0xDB
#define GE_ALPHA        0xDF
#define GE_SFIX         0xE0
#define GE_DFIX         0xE1
#define GE_STE          0x24
#define GE_CTE          0x27
#define GE_LOE          0x28
#define GE_CTST         0xD8
#define GE_CREF         0xD9
#define GE_CMSK         0xDA
#define GE_STST         0xDC
#define GE_SOP          0xDD
#define GE_LOP          0xE6
#define GE_PMSKC        0xE8
#define GE_PMSKA        0xE9
#define GE_BOFS         0x2A
#define GE_BONE         0x2B
#define GE_TRXSBP       0xB2
#define GE_TRXSBW       0xB3
#define GE_TRXDBP       0xB4
#define GE_TRXDBW       0xB5
#define GE_TRXKICK      0xEA
#define GE_TRXPOS       0xEB
#define GE_TRXDPOS      0xEC
#define GE_TRXSIZE      0xEE

#define MAX_QUEUES 8
#define GE_STACK   8

/* Primitive types, from the PRIM argument's type field. */
static const char *const PRIM_NAME[8] = {
    "points", "lines", "line-strip", "triangles",
    "triangle-strip", "triangle-fan", "sprites", "?"
};

typedef struct {
    uint32_t id;
    uint32_t list;      /* current read pointer */
    uint32_t stall;     /* stop before this address; 0 means "no stall" */
    uint32_t base;      /* GE_BASE: high bits for addresses */
    uint32_t offset;    /* GE_OFFSET_ADDR / GE_ORIGIN_ADDR: added to every address, as PPSSPP's offsetAddr */
    struct { uint32_t ret, offset; } stack[GE_STACK];   /* CALL: kept across a stall, as PPSSPP's per-list stack */
    int      sp;
    int      used;
    int      done;
} ge_queue;

static ge_queue g_queue[MAX_QUEUES];
static uint32_t g_next_id;

/* A list-relative address, as PPSSPP's getRelativeAddress. */
static uint32_t ge_addr(const ge_queue *q, uint32_t arg) {
    return (q->offset + (q->base | arg)) & 0x0FFFFFFFu;
}

static uint64_t g_unsupported;     /* vertices in a format we do not read */

/* Draw state handed to the backend with every primitive, and the raw words it
 * is decoded from where one value spans two commands. */
static psp_draw_state g_ds;
static psp_draw_state g_ds_last;   /* the last primitive's, for its id */
static int g_clut_loaded;          /* a CLOAD since the last primitive */
static uint32_t g_tbp, g_tbw, g_cbp, g_psm;
static uint32_t g_trx[8];           /* TRXSBP, TRXSBW, TRXDBP, TRXDBW, TRXPOS, TRXDPOS, -, TRXSIZE */
static uint8_t  g_clut[2048];      /* the GE's CLUT cache, filled by CLOAD (up to 2016 bytes); clut_entry reads up to 2 KB */
/* A vertex with no colour takes the material colour: AMC's RGB, AMA's alpha. */
static uint32_t g_material = 0xFFFFFFFFu;

/* Lighting. Up to four lights, in world space like the normals they are
 * compared with. CMAT says which material colours the vertex colour stands in
 * for: bit 0 ambient, 1 diffuse, 2 specular. */
static struct {
    int      enable, on[4], type[4], comp[4], cmat, rnorm;
    uint32_t emissive, diffuse, specular;       /* EMC, DMC, SMC */
    uint32_t ambient;                           /* ALC | ALA << 24 */
    float    spow;
    float    pos[4][3], dir[4][3], att[4][3], spot_exp[4], spot_cut[4];
    uint32_t col[4][3];                         /* ambient, diffuse, specular */
} g_lt;
static uint32_t g_zbp, g_zbw;
static float g_morph[8];                /* MW0-7: weights of a morphed vertex's sets */
static float g_bone[96];                /* BONE: eight 4x3 bone matrices, column by column */
static uint32_t g_bone_at;              /* BOFS: where the next BONE goes */
/* The scissor's far corner as set, and REGION2's: drawing stops at the nearer. */
static int g_sc_x1, g_sc_y1, g_rg_x2, g_rg_y2;

/* The transform pipeline. Matrices are uploaded one float per command, column
 * by column: world and view are 4x3 (the last column is the translation),
 * projection is 4x4. The viewport maps clip space into the GE's 4096-wide
 * drawing space, and the offset moves the screen's top-left within it. */
static struct {
    psp_xform m;                        /* matrices, viewport and offset */
    int   wi, vi, pi;
    float uscale, vscale, uoff, voff;
    uint64_t behind;                    /* vertices behind the eye */
} g_xf;

/* GE floats are the top 24 bits of an IEEE single. */
static float f24(uint32_t arg) {
    union { uint32_t u; float f; } c;
    c.u = arg << 8;
    return c.f;
}

static void xf_reset(void) {
    memset(&g_xf, 0, sizeof g_xf);
    g_xf.m.world[0] = g_xf.m.world[4] = g_xf.m.world[8] = 1;
    g_xf.m.view[0] = g_xf.m.view[4] = g_xf.m.view[8] = 1;
    g_xf.m.proj[0] = g_xf.m.proj[5] = g_xf.m.proj[10] = g_xf.m.proj[15] = 1;
    g_xf.uscale = g_xf.vscale = 1;
}

/* Model space to clip space: world, view, projection. */
static void to_clip(const float p[3], float c[4], float *view_z) {
    const float *W = g_xf.m.world, *V = g_xf.m.view, *P = g_xf.m.proj;
    float w[3], v[3];
    for (int r = 0; r < 3; r++)
        w[r] = W[r] * p[0] + W[3 + r] * p[1] + W[6 + r] * p[2] + W[9 + r];
    for (int r = 0; r < 3; r++)
        v[r] = V[r] * w[0] + V[3 + r] * w[1] + V[6 + r] * w[2] + V[9 + r];
    *view_z = v[2];
    for (int r = 0; r < 4; r++)
        c[r] = P[r] * v[0] + P[4 + r] * v[1] + P[8 + r] * v[2] + P[12 + r];
}

/* ---- lighting ------------------------------------------------------------ */

static void unpack(uint32_t c, float out[4]) {
    for (int i = 0; i < 4; i++) out[i] = (float)((c >> (8 * i)) & 0xFF);
}

static float norm3(float v[3]) {
    const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0) for (int i = 0; i < 3; i++) v[i] /= l;
    return l;
}

/* The lit colour of a vertex at model-space `p` with normal `n`, in world
 * space: emissive + ambient light x ambient material, plus for each enabled
 * light its ambient, its diffuse by N.L, and its specular by (N.H)^SPOW with
 * the viewer along +z, all scaled by distance attenuation and the spot cone.
 * Alpha is the ambient material's. */
static uint32_t light_vertex(const float p[3], const float n[3], uint32_t vcol) {
    const float *W = g_xf.m.world;
    float wp[3], wn[3];
    for (int r = 0; r < 3; r++) {
        wp[r] = W[r] * p[0] + W[3 + r] * p[1] + W[6 + r] * p[2] + W[9 + r];
        wn[r] = W[r] * n[0] + W[3 + r] * n[1] + W[6 + r] * n[2];
    }
    if (g_lt.rnorm) for (int r = 0; r < 3; r++) wn[r] = -wn[r];
    norm3(wn);

    float ma[4], md[4], ms[4], e[4], al[4], out[4];
    unpack(g_lt.cmat & 1 ? vcol : g_material, ma);
    unpack(g_lt.cmat & 2 ? vcol : g_lt.diffuse, md);
    unpack(g_lt.cmat & 4 ? vcol : g_lt.specular, ms);
    unpack(g_lt.emissive, e);
    unpack(g_lt.ambient, al);
    for (int k = 0; k < 3; k++) out[k] = e[k] + al[k] * ma[k] / 255.0f;

    for (int i = 0; i < 4; i++) {
        if (!g_lt.on[i]) continue;
        float L[3], att = 1.0f;
        if (g_lt.type[i] == 0) {                /* directional: pos is the direction */
            for (int r = 0; r < 3; r++) L[r] = g_lt.pos[i][r];
            norm3(L);
        } else {
            for (int r = 0; r < 3; r++) L[r] = g_lt.pos[i][r] - wp[r];
            const float d = norm3(L);
            const float den = g_lt.att[i][0] + g_lt.att[i][1] * d + g_lt.att[i][2] * d * d;
            att = den > 0 ? 1.0f / den : 1.0f;
            if (att > 1.0f) att = 1.0f;
            if (g_lt.type[i] == 2) {            /* spot */
                float D[3] = { g_lt.dir[i][0], g_lt.dir[i][1], g_lt.dir[i][2] };
                norm3(D);
                const float cs = -(L[0] * D[0] + L[1] * D[1] + L[2] * D[2]);
                att *= cs > g_lt.spot_cut[i] ? powf(cs, g_lt.spot_exp[i]) : 0.0f;
            }
        }
        float la[4], ld[4], ls[4];
        unpack(g_lt.col[i][0], la);
        unpack(g_lt.col[i][1], ld);
        unpack(g_lt.col[i][2], ls);
        float ndl = wn[0] * L[0] + wn[1] * L[1] + wn[2] * L[2];
        if (ndl < 0) ndl = 0;
        if (g_lt.comp[i] == 2) ndl = powf(ndl, g_lt.spow);
        float spec = 0;
        if (g_lt.comp[i] == 1 && ndl > 0) {
            float H[3] = { L[0], L[1], L[2] + 1.0f };
            norm3(H);
            const float ndh = wn[0] * H[0] + wn[1] * H[1] + wn[2] * H[2];
            if (ndh > 0) spec = powf(ndh, g_lt.spow);
        }
        for (int k = 0; k < 3; k++)
            out[k] += att * (la[k] * ma[k] + ld[k] * md[k] * ndl + ls[k] * ms[k] * spec) / 255.0f;
    }
    uint32_t c = (uint32_t)ma[3] << 24;
    for (int k = 0; k < 3; k++) {
        const int v = out[k] > 255.0f ? 255 : (int)out[k];
        c |= (uint32_t)v << (8 * k);
    }
    return c;
}

/* Light and material commands, which come in blocks of three or four. */
static int light_cmd(uint32_t cmd, uint32_t arg) {
    if (cmd >= 0x18 && cmd <= 0x1B) { g_lt.on[cmd - 0x18] = arg & 1; return 1; }
    if (cmd >= 0x5F && cmd <= 0x62) {
        g_lt.comp[cmd - 0x5F] = (int)(arg & 3);
        g_lt.type[cmd - 0x5F] = (int)((arg >> 8) & 3);
        return 1;
    }
    if (cmd >= 0x63 && cmd <= 0x6E) { g_lt.pos[(cmd - 0x63) / 3][(cmd - 0x63) % 3] = f24(arg); return 1; }
    if (cmd >= 0x6F && cmd <= 0x7A) { g_lt.dir[(cmd - 0x6F) / 3][(cmd - 0x6F) % 3] = f24(arg); return 1; }
    if (cmd >= 0x7B && cmd <= 0x86) { g_lt.att[(cmd - 0x7B) / 3][(cmd - 0x7B) % 3] = f24(arg); return 1; }
    if (cmd >= 0x87 && cmd <= 0x8A) { g_lt.spot_exp[cmd - 0x87] = f24(arg); return 1; }
    if (cmd >= 0x8B && cmd <= 0x8E) { g_lt.spot_cut[cmd - 0x8B] = f24(arg); return 1; }
    if (cmd >= 0x8F && cmd <= 0x9A) { g_lt.col[(cmd - 0x8F) / 3][(cmd - 0x8F) % 3] = arg; return 1; }
    switch (cmd) {
    case GE_LTE:   g_lt.enable = arg & 1; return 1;
    case GE_RNORM: g_lt.rnorm = arg & 1; return 1;
    case GE_CMAT:  g_lt.cmat = (int)(arg & 7); return 1;
    case GE_EMC:   g_lt.emissive = arg; return 1;
    case GE_DMC:   g_lt.diffuse = arg; return 1;
    case GE_SMC:   g_lt.specular = arg; return 1;
    case GE_SPOW:  g_lt.spow = f24(arg); return 1;
    case GE_ALC:   g_lt.ambient = (g_lt.ambient & 0xFF000000u) | arg; return 1;
    case GE_ALA:   g_lt.ambient = (g_lt.ambient & 0x00FFFFFFu) | ((arg & 0xFF) << 24); return 1;
    default:       return 0;
    }
}

/* Tracked state, and the counters that make the report worth reading. */
static struct {
    uint32_t fbp, fbw, vtype, vaddr, iaddr;
    uint64_t commands;
    uint64_t prims[8];
    uint64_t vertices;
    uint64_t unknown;
    uint64_t lists;
    uint64_t finishes;
    uint64_t transfers, transfer_rows_skipped;  /* TRXKICK */
    uint64_t op_count[256];     /* undecoded commands, by opcode */
    uint32_t op_last[256];      /* and the last argument each one carried */
} g_ge;

void psp_ge_reset(void) {
    memset(g_queue, 0, sizeof g_queue);
    memset(&g_ge, 0, sizeof g_ge);
    memset(&g_ds, 0, sizeof g_ds);
    memset(&g_ds_last, 0, sizeof g_ds_last);
    g_clut_loaded = 0;
    memset(g_clut, 0, sizeof g_clut);
    g_tbp = g_tbw = g_cbp = 0;
    g_psm = 3;
    g_material = 0xFFFFFFFFu;
    g_ds.clut = g_clut;
    g_ds.clut_mask = 0xFF;
    g_ds.atest_func = 1;
    g_ds.atest_mask = 0xFF;
    g_ds.tex_w = g_ds.tex_h = 1;
    g_ds.tex_alpha = 1;
    g_ds.sc_x1 = g_sc_x1 = 479;
    g_ds.sc_y1 = g_sc_y1 = 271;
    g_rg_x2 = g_rg_y2 = 1023;
    g_ds.maxz = 0xFFFF;
    g_ds.zwrite = 1;
    memset(&g_lt, 0, sizeof g_lt);
    memset(g_morph, 0, sizeof g_morph);
    memset(g_bone, 0, sizeof g_bone);
    g_bone_at = 0;
    memset(g_trx, 0, sizeof g_trx);
    g_zbp = g_zbw = 0;
    xf_reset();
    psp_render_reset_pixels();
    g_unsupported = 0;
    g_next_id = 0x00080000u;
}

void psp_ge_init(void) { psp_ge_reset(); }

void psp_ge_dump_stats(FILE *out) {
    fprintf(out, "GE: %llu lists, %llu commands, %llu finishes\n",
            (unsigned long long)g_ge.lists,
            (unsigned long long)g_ge.commands,
            (unsigned long long)g_ge.finishes);
    fprintf(out, "    framebuffer 0x%08X stride %u, vertex type 0x%06X\n",
            g_ge.fbp, g_ge.fbw, g_ge.vtype);
    fprintf(out, "    vertices submitted: %llu\n", (unsigned long long)g_ge.vertices);
    for (int i = 0; i < 8; i++)
        if (g_ge.prims[i])
            fprintf(out, "    %-15s %llu\n", PRIM_NAME[i], (unsigned long long)g_ge.prims[i]);
    if (g_ge.unknown) {
        fprintf(out, "    %llu commands not individually decoded:\n",
                (unsigned long long)g_ge.unknown);
        for (int i = 0; i < 256; i++)
            if (g_ge.op_count[i])
                fprintf(out, "      0x%02X x%-8llu last arg 0x%06X\n", i,
                        (unsigned long long)g_ge.op_count[i], g_ge.op_last[i]);
    }
    if (g_ge.transfers)
        fprintf(out, "    block transfers: %llu (%llu rows outside memory skipped)\n",
                (unsigned long long)g_ge.transfers, (unsigned long long)g_ge.transfer_rows_skipped);
    fprintf(out, "    pixels written: %llu\n", (unsigned long long)psp_render_pixels());
    if (g_xf.behind)
        fprintf(out, "    %llu vertices behind the eye; their triangles cut at the near plane\n",
                (unsigned long long)g_xf.behind);
    if (psp_render_unsupported_texels())
        fprintf(out, "    %llu texels in an undecoded format (DXT), drawn magenta\n",
                (unsigned long long)psp_render_unsupported_texels());
    if (g_unsupported)
        fprintf(out, "    %llu vertices in an unsupported format (no position)\n",
                (unsigned long long)g_unsupported);
}

uint64_t psp_ge_command_count(void) { return g_ge.commands; }
uint64_t psp_ge_vertex_count(void)  { return g_ge.vertices; }

/* ---- rasterizer ----------------------------------------------------------
 *
 * Enough of the GE to put pixels in the framebuffer. Deliberately narrow:
 *
 *  - "through" mode (VTYPE bit 23), where vertex coordinates are already in
 *    screen space and texture coordinates are texels, and transformed mode,
 *    where positions go through world, view and projection and the viewport,
 *    and texture coordinates are normalised and scaled by UV scale/offset.
 *    Transformed vertices are lit (four lights, per vertex) and get a depth.
 *    Morphed vertices blend their sets by MW0-7, then skinned ones their
 *    bone matrices. The texture matrix is not done (docs/RENDERER.md, "Not
 *    yet built"); near-plane
 *    clipping is the backend's.
 *  - Position, normal and texture coordinates as 8- or 16-bit or float;
 *    colour as 8888, the 16-bit formats, or none; 8- or 16-bit indices.
 *  - Textures, CLUTs, the texture function, alpha test, depth test, blending,
 *    clear mode, scissor and region, fog, dithering, culling and the depth
 *    range are decoded into psp_draw_state for the backend.
 *
 * The point is to close the loop from display list to visible pixels so the
 * rest can be measured against something. Everything omitted is omitted
 * loudly: unsupported vertex formats are counted, not guessed at.
 */

/* VTYPE field extraction. */
#define VT_TEX(v)     ((v) & 3)
#define VT_COLOR(v)   (((v) >> 2) & 7)
#define VT_NORMAL(v)  (((v) >> 5) & 3)
#define VT_POS(v)     (((v) >> 7) & 3)
#define VT_WEIGHT(v)  (((v) >> 9) & 3)
#define VT_INDEX(v)   (((v) >> 11) & 3)
#define VT_WEIGHTS(v) ((((v) >> 14) & 7) + 1)
#define VT_MORPHS(v)  ((((v) >> 18) & 7) + 1)
#define VT_THROUGH(v) (((v) >> 23) & 1)


uint64_t psp_ge_pixels(void) { return psp_render_pixels(); }

/* Size of one vertex in bytes, and the offsets within it. Components appear in
 * a fixed order (weights, texture, colour, normal, position) and each is
 * aligned to its own size, which is what makes the stride awkward enough to be
 * worth computing rather than assuming. */
static int vertex_layout(uint32_t vtype, int *wgt_off, int *tex_off, int *col_off, int *nrm_off, int *pos_off) {
    static const int tex_sz[4]   = { 0, 1, 2, 4 };
    static const int col_sz[8]   = { 0, 0, 0, 0, 2, 2, 2, 4 };
    static const int norm_sz[4]  = { 0, 1, 2, 4 };
    static const int pos_sz[4]   = { 0, 1, 2, 4 };

    int off = 0, align = 1;
    int t = tex_sz[VT_TEX(vtype)] * 2;
    int c = col_sz[VT_COLOR(vtype)];
    int n = norm_sz[VT_NORMAL(vtype)] * 3;
    int p = pos_sz[VT_POS(vtype)] * 3;

    const int ws = pos_sz[VT_WEIGHT(vtype)];  /* weights first, 1, 2 or 4 bytes each */
    if (ws) { *wgt_off = 0; off = ws * (int)VT_WEIGHTS(vtype); align = ws; }
    else *wgt_off = -1;

    int ts = tex_sz[VT_TEX(vtype)];
    if (ts) { off = (off + ts - 1) & ~(ts - 1); *tex_off = off; off += t; if (ts > align) align = ts; }
    else *tex_off = -1;
    int cs = col_sz[VT_COLOR(vtype)];
    if (cs) { off = (off + cs - 1) & ~(cs - 1); *col_off = off; off += c; if (cs > align) align = cs; }
    else *col_off = -1;
    int ns = norm_sz[VT_NORMAL(vtype)];
    if (ns) { off = (off + ns - 1) & ~(ns - 1); *nrm_off = off; off += n; if (ns > align) align = ns; }
    else *nrm_off = -1;
    int ps = pos_sz[VT_POS(vtype)];
    if (!ps) return 0;                        /* no position: nothing to draw */
    off = (off + ps - 1) & ~(ps - 1); *pos_off = off; off += p;
    if (ps > align) align = ps;

    return (off + align - 1) & ~(align - 1);  /* stride */
}

/* Three components of 8 or 16 bits or float, as fixed point unless `raw`. */
static void read3(uint32_t a, int fmt, int raw, float v[3]) {
    for (int i = 0; i < 3; i++) {
        switch (fmt) {
        case 1:  v[i] = (float)(int8_t)psp_read8(a + (uint32_t)i);
                 if (!raw) v[i] /= 128.0f; break;
        case 2:  v[i] = (float)(int16_t)psp_read16(a + (uint32_t)i * 2);
                 if (!raw) v[i] /= 32768.0f; break;
        default: v[i] = psp_read_f32(a + (uint32_t)i * 4); break;
        }
    }
}

/* Skinning (PPSSPP's ApplyGESkinning, in plain float where the GE rounds to
 * float24): each bone's translation plus its columns times the position,
 * scaled by the bone's weight and summed over the bones; the normal the same
 * without the translation. Before the world matrix. */
static void skin(const float *wgt, int n, float pos[3], float nrm[3]) {
    float p[3] = { 0, 0, 0 }, q[3] = { 0, 0, 0 };
    for (int b = 0; b < n; b++) {
        if (wgt[b] == 0.0f) continue;
        const float *m = g_bone + b * 12;
        for (int c = 0; c < 3; c++) {
            p[c] += wgt[b] * m[9 + c];
            for (int j = 0; j < 3; j++) {
                p[c] += pos[j] * (wgt[b] * m[3 * j + c]);
                q[c] += nrm[j] * (wgt[b] * m[3 * j + c]);
            }
        }
    }
    memcpy(pos, p, sizeof p);
    memcpy(nrm, q, sizeof q);
}

/* A morphed vertex's 16-bit colour, weighted: PPSSPP scales each field by
 * 255 / its maximum rather than replicating bits, and 565 is opaque. */
static void morph_color16(uint32_t c, int fmt, float w, float col[4]) {
    static const int shift[3][4] = { { 0, 5, 11, 0 }, { 0, 5, 10, 15 }, { 0, 4, 8, 12 } };
    static const int max[3][4]   = { { 31, 63, 31, 0 }, { 31, 31, 31, 1 }, { 15, 15, 15, 15 } };
    for (int k = 0; k < 4; k++)
        col[k] += w * (max[fmt][k] ? (float)((c >> shift[fmt][k]) & (uint32_t)max[fmt][k]) * 255.0f / (float)max[fmt][k]
                                   : 255.0f);
}

/* One vertex of `morphs` sets, `onesize` bytes apart. A single set is read as
 * it is; more are summed with the MW0-7 weights, each component, as PPSSPP's
 * morph decoders do. */
static int read_vertex(uint32_t addr, uint32_t vtype, int onesize, int wgt_off, int tex_off, int col_off,
                       int nrm_off, int pos_off, psp_vertex *out) {
    float pos[3] = { 0, 0, 0 }, nrm[3] = { 0, 0, 0 }, col[4] = { 0, 0, 0, 0 }, wgt[8] = { 0 };
    /* Through mode reads 8/16-bit values as integers; transformed mode reads
     * them as fixed point, signed for positions. */
    const int through = (int)VT_THROUGH(vtype);
    const int morphs = (int)VT_MORPHS(vtype);
    if (!VT_POS(vtype)) return 0;
    out->rgba = g_material;
    out->u = out->v = 0;
    for (int m = 0; m < morphs; m++) {
        const uint32_t a = addr + (uint32_t)(m * onesize);
        const float w = morphs > 1 ? g_morph[m] : 1.0f;
        if (col_off >= 0) {
            const int cf = (int)VT_COLOR(vtype);
            if (morphs == 1)    /* 4, 5, 6: 565, 5551, 4444 -- the texture formats, numbered from 4 */
                out->rgba = cf == 7 ? psp_read32(a + (uint32_t)col_off)
                                    : psp_color_expand(psp_read16(a + (uint32_t)col_off), cf - 4);
            else if (cf == 7)
                for (int k = 0; k < 4; k++) col[k] += w * (float)psp_read8(a + (uint32_t)col_off + (uint32_t)k);
            else
                morph_color16(psp_read16(a + (uint32_t)col_off), cf - 4, w, col);
        }
        /* PPSSPP's through-mode decoders morph only colour: uv and position are the first set's. */
        if (through && m) continue;
        const float wp = through ? 1.0f : w;
        if (wgt_off >= 0 && !through)       /* unsigned: 8-bit / 128, 16-bit / 32768, or float */
            for (int k = 0; k < (int)VT_WEIGHTS(vtype); k++) {
                const uint32_t at = a + (uint32_t)wgt_off;
                const int f = (int)VT_WEIGHT(vtype);
                wgt[k] += w * (f == 1 ? psp_read8(at + (uint32_t)k) / 128.0f
                             : f == 2 ? psp_read16(at + (uint32_t)k * 2) / 32768.0f : psp_read_f32(at + (uint32_t)k * 4));
            }
        if (tex_off >= 0) {
            const uint32_t t = a + (uint32_t)tex_off;
            float u, v;
            switch (VT_TEX(vtype)) {
            case 1: u = psp_read8(t);  v = psp_read8(t + 1);
                    if (!through) { u /= 128.0f; v /= 128.0f; }
                    break;
            case 2: u = psp_read16(t); v = psp_read16(t + 2);
                    if (!through) { u /= 32768.0f; v /= 32768.0f; }
                    break;
            default: u = psp_read_f32(t); v = psp_read_f32(t + 4); break;
            }
            out->u += u * wp;
            out->v += v * wp;
        }
        float p[3];
        read3(a + (uint32_t)pos_off, (int)VT_POS(vtype), through, p);
        /* Through mode's 16-bit depth is unsigned. */
        if (through && VT_POS(vtype) == 2) p[2] = (float)psp_read16(a + (uint32_t)pos_off + 4);
        for (int k = 0; k < 3; k++) pos[k] += p[k] * wp;
        if (g_lt.enable && nrm_off >= 0) {
            float n[3];
            read3(a + (uint32_t)nrm_off, (int)VT_NORMAL(vtype), 0, n);
            for (int k = 0; k < 3; k++) nrm[k] += n[k] * w;
        }
    }
    if (col_off >= 0 && morphs > 1) {
        out->rgba = 0;
        for (int k = 0; k < 4; k++) {
            /* Clamped before the conversion: a float out of int range (or NaN) is undefined there. */
            const float c = col[k];
            out->rgba |= (uint32_t)(c >= 255.0f ? 255 : c > 0.0f ? (int)c : 0) << (8 * k);
        }
    }
    if (tex_off >= 0 && !through) {     /* normalised, scaled, then in texels */
        out->u = (out->u * g_xf.uscale + g_xf.uoff) * (float)g_ds.tex_w;
        out->v = (out->v * g_xf.vscale + g_xf.voff) * (float)g_ds.tex_h;
    }

    out->behind = 0;
    out->w = 0;
    memset(out->clip, 0, sizeof out->clip);
    memset(out->pos, 0, sizeof out->pos);
    out->fog = 1;
    if (through) {
        /* Through mode's depth is an unsigned 16-bit value. */
        out->x = psp_to_subpixel(truncf(pos[0] * 16.0f));    /* float positions keep their fraction */
        out->y = psp_to_subpixel(truncf(pos[1] * 16.0f));
        out->z = pos[2];
        return 1;
    }
    if (wgt_off >= 0) skin(wgt, (int)VT_WEIGHTS(vtype), pos, nrm);
    if (g_lt.enable) {
        /* After skinning: PPSSPP's ApplyGESkinning skins only a normal the vertex has. */
        if (nrm_off < 0) nrm[2] = 1;
        out->rgba = light_vertex(pos, nrm, out->rgba);
    }
    memcpy(out->pos, pos, sizeof out->pos);
    float vz;
    to_clip(pos, out->clip, &vz);
    if (g_ds.fog) out->fog = (vz + g_xf.m.fog_end) * g_xf.m.fog_slope;
    if (!psp_project(&g_xf.m, out->clip, out)) { out->behind = 1; g_xf.behind++; }
    return 1;
}

/* PSPRECOMP_TRACE_GE=<frame> logs every primitive drawn during that vblank:
 * what it is, its vertex format, and the texture state it is drawn with. A
 * host can also trace by its own measure (frames presented, say) through
 * psp_ge_trace_now. */
int psp_ge_trace_now;
static int trace_frame(void) {
    if (psp_ge_trace_now) return 1;
    static long f = -2;
    if (f == -2) { const char *e = getenv("PSPRECOMP_TRACE_GE"); f = e ? atol(e) : -1; }
    return f >= 0 && (long)psp_display_vblanks() == f;
}

/* PSPRECOMP_VRAM_LOG=1 logs how a game uses VRAM, each distinct use once with
 * the vblank it first appeared at: the framebuffers it draws into, textures
 * and CLUTs it reads from VRAM (render to texture), its depth buffers, the
 * buffers it displays, and, per flip, CPU reads and writes of VRAM when their
 * pattern changes. This is what a GPU backend has to keep coherent. */
static int vram_log(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("PSPRECOMP_VRAM_LOG"); on = e && *e && *e != '0'; }
    return on;
}

static uint64_t g_flips;   /* sceDisplaySetFrameBuf calls: games that pace by event
                             flags rarely call a vblank wait, so this is the clock */

/* Prints `what` unless `key` was seen before. shortcut: a full table stops
 * logging new keys, enough for one game's handful of buffers. */
static void vram_note(uint64_t key, const char *what) {
    static uint64_t seen[4096];
    static int n;
    for (int i = 0; i < n; i++) if (seen[i] == key) return;
    if (n == (int)(sizeof seen / sizeof *seen)) return;
    seen[n++] = key;
    fprintf(stderr, "vram: flip %llu %s\n", (unsigned long long)g_flips, what);
}

static int in_vram(uint32_t a) { return ((a & PSP_ADDR_MASK) - PSP_VRAM_BASE) < PSP_VRAM_SIZE; }
static uint32_t voff(uint32_t a) { return (a & PSP_ADDR_MASK) - PSP_VRAM_BASE; }

static uint32_t fb_vram(void);

static void vram_note_draw(void) {
    char s[160];
    const uint32_t fb = voff(fb_vram());
    snprintf(s, sizeof s, "target 0x%06X fmt %u bw %u", fb, g_psm, g_ge.fbw);
    vram_note(((uint64_t)'T' << 56) | ((uint64_t)fb << 24) | ((uint64_t)g_psm << 20) | g_ge.fbw, s);
    if ((g_ds.ztest || g_ds.zwrite) && g_ds.zaddr) {
        snprintf(s, sizeof s, "depth 0x%06X bw %d (target 0x%06X)", voff(g_ds.zaddr), g_ds.zbw, fb);
        vram_note(((uint64_t)'Z' << 56) | ((uint64_t)voff(g_ds.zaddr) << 24) | (uint64_t)g_ds.zbw, s);
    }
    if (g_ds.tex_enable && in_vram(g_ds.tex_addr)) {
        const uint32_t t = voff(g_ds.tex_addr);
        snprintf(s, sizeof s, "texture from VRAM 0x%06X fmt %d %dx%d bw %d into 0x%06X%s", t,
                 g_ds.tex_fmt, g_ds.tex_w, g_ds.tex_h, g_ds.tex_bw, fb,
                 g_ds.zaddr && t == voff(g_ds.zaddr) ? " (the depth buffer)" : "");
        vram_note(((uint64_t)'X' << 56) | ((uint64_t)t << 32) | ((uint64_t)fb << 8) | (uint64_t)g_ds.tex_fmt, s);
    }
}

/* Called at sceDisplaySetFrameBuf: the buffer shown, and the CPU's VRAM
 * traffic since the last flip. */
void psp_ge_vram_flip(uint32_t addr, uint32_t width, uint32_t fmt) {
    if (!vram_log()) return;
    g_flips++;
    char s[160];
    /* Does every flip follow new drawing, or are some flips of an unchanged
     * buffer? A game rendering at 60 with logic at 30 draws before each. */
    static uint64_t last_prims;
    uint64_t prims = 0;
    for (int i = 0; i < 8; i++) prims += g_ge.prims[i];
    snprintf(s, sizeof s, "flips %s GE drawing", prims != last_prims ? "after" : "without");
    vram_note(((uint64_t)'F' << 56) | (prims != last_prims), s);
    last_prims = prims;
    snprintf(s, sizeof s, "display 0x%06X fmt %u bw %u", voff(addr), fmt, width);
    vram_note(((uint64_t)'D' << 56) | ((uint64_t)voff(addr) << 24) | ((uint64_t)fmt << 20) | width, s);
    psp_vram_traffic *m = &psp_mem_vram;
    if (m->reads || m->writes) {
        snprintf(s, sizeof s, "cpu reads %llu pages %08X fn %08X, writes %llu pages %08X fn %08X",
                 (unsigned long long)m->reads, m->rpages, m->rfn,
                 (unsigned long long)m->writes, m->wpages, m->wfn);
        vram_note(((uint64_t)'C' << 56) | ((uint64_t)m->rpages << 24) ^ m->wpages ^
                  ((uint64_t)m->rfn << 1) ^ ((uint64_t)m->wfn << 9), s);
    }
    m->reads = m->writes = 0;
    m->rpages = m->wpages = 0;
}

static void draw_prim(uint32_t type, uint32_t count) {
    if (vram_log()) vram_note_draw();
    if (trace_frame())
        fprintf(stderr, "GE prim %u x%u vtype %06X vaddr %08X tex %d fmt %d %dx%d bw %d at %08X sw %d func %d clut fmt %d blend %d atest %d clear %d z %d/%d/%d\n",
                type, count, g_ge.vtype, g_ge.vaddr, g_ds.tex_enable, g_ds.tex_fmt, g_ds.tex_w, g_ds.tex_h,
                g_ds.tex_bw, g_ds.tex_addr, g_ds.tex_swizzle, g_ds.tex_func, g_ds.clut_fmt, g_ds.blend,
                g_ds.atest, g_ds.clear, g_ds.ztest, g_ds.zfunc, g_ds.zwrite);
    if (!g_ge.vaddr) { g_unsupported += count; return; }

    int wgt_off = -1, tex_off = -1, col_off = -1, nrm_off = -1, pos_off = 0;
    const int onesize = vertex_layout(g_ge.vtype, &wgt_off, &tex_off, &col_off, &nrm_off, &pos_off);
    if (!onesize) { g_unsupported += count; return; }
    const int stride = onesize * (int)VT_MORPHS(g_ge.vtype);

    /* Indexed: the vertices are vaddr[index[i]], with 8- or 16-bit indices.
     * Format decoding stays here rather than in each backend: the stride
     * arithmetic and component alignment are fiddly, and duplicating them per
     * backend means every backend is wrong in its own way. */
    static const int ISZ[4] = { 0, 1, 2, 4 };
    const int isz = ISZ[VT_INDEX(g_ge.vtype)];
    if (isz && !g_ge.iaddr) { g_unsupported += count; return; }

    const uint32_t first = isz ? g_ge.iaddr : g_ge.vaddr;     /* psp_draw_state.vaddr */
    static psp_vertex v[65536];
    uint32_t n = 0;
    for (; n < count; n++) {
        uint32_t idx = n;
        if (isz == 1)      idx = psp_read8(g_ge.iaddr + n);
        else if (isz == 2) idx = psp_read16(g_ge.iaddr + n * 2);
        else if (isz == 4) idx = psp_read32(g_ge.iaddr + n * 4);
        if (!read_vertex(g_ge.vaddr + idx * (uint32_t)stride, g_ge.vtype, onesize,
                         wgt_off, tex_off, col_off, nrm_off, pos_off, &v[n])) break;
    }
    /* The GE leaves its read pointer after what a primitive consumed, so the
     * next PRIM continues from there without a new VADDR (or IADDR). */
    if (isz) g_ge.iaddr += count * (uint32_t)isz;
    else     g_ge.vaddr += count * (uint32_t)stride;

    if (trace_frame()) {
        fprintf(stderr, "  mat %08X cbp %08X lt %d tex0 %08X\n", g_material, g_cbp, g_lt.enable,
                psp_read32(g_ds.tex_addr));
        for (uint32_t k = 0; k < n && k < 16; k++) {
            if (v[k].behind) { fprintf(stderr, "  v%u behind the eye\n", k); continue; }
            fprintf(stderr, "  v%u (%.4g,%.4g,%.0f) rgba %08X uv %.1f %.1f texel %08X\n", k,
                    v[k].x / 16.0, v[k].y / 16.0,
                    (double)v[k].z, v[k].rgba, v[k].u, v[k].v, psp_tex_fetch(&g_ds, (int)v[k].u, (int)v[k].v));
        }
    }
    if (!n) return;
    /* A new id when the state differs from the last primitive's. CLOAD
     * changes the CLUT's bytes behind the same pointer, so it forces one. */
    g_ds.xf = NULL;
    g_ds.vaddr = 0;
    g_ds.id = g_ds_last.id;
    if (g_clut_loaded || memcmp(&g_ds, &g_ds_last, sizeof g_ds)) {
        g_ds.id++;
        g_ds_last = g_ds;
        g_clut_loaded = 0;
    }
    g_ds.xf = VT_THROUGH(g_ge.vtype) ? NULL : &g_xf.m;
    g_ds.vaddr = first;
    psp_render_current()->draw((int)type, v, (int)n, &g_ds);
}

/* The framebuffer is always in eDRAM. Games send FBP relative to it, so a high
 * byte of 0 is the norm, and an absolute 0x04xxxxxx folds to the same place.
 * Taken literally, 0x88000 is main RAM: for a vaddr-0 module, its own code. */
static uint32_t fb_vram(void) { return PSP_VRAM_BASE | (g_ge.fbp & (PSP_VRAM_SIZE - 1)); }

/* Walk a list until END/FINISH, the stall address, or a step budget.
 *
 * The budget is not paranoia: a list whose JUMP forms a cycle is a normal
 * intermediate state while the CPU is still writing, and without a bound a
 * malformed or partially-written list hangs the host with no diagnostic. */
static void walk_list(ge_queue *q);

/* TRXKICK: a copy of TRXSIZE's width x height pixels of bpp bytes, from the
 * source buffer's (x, y) to the destination's, row by row (PPSSPP's
 * DoBlockTransfer): base addresses 16-byte aligned with the high byte from
 * the width command, strides in pixels (multiples of 8, over 1024 counts as
 * 0). The destination rows are reported as written, so a GPU backend re-reads
 * them. shortcut: a row past the end of RAM or VRAM is skipped; PPSSPP wraps
 * it through VRAM's mirrors, which psprecomp doesn't map. shortcut: a row
 * overlapping itself is memmoved; the GE copies it in 16-byte blocks with
 * other results (PPSSPP's BlockTransferOverlappingRow), port it if a game
 * scrolls in place. */
static void block_transfer(uint32_t bpp) {
    const uint32_t sbase = (g_trx[0] & 0xFFFFF0u) | (g_trx[1] & 0xFF0000u) << 8;
    const uint32_t dbase = (g_trx[2] & 0xFFFFF0u) | (g_trx[3] & 0xFF0000u) << 8;
    const uint32_t sw = (g_trx[1] & 0x7F8u) > 0x400 ? 0 : g_trx[1] & 0x7F8u;
    const uint32_t dw = (g_trx[3] & 0x7F8u) > 0x400 ? 0 : g_trx[3] & 0x7F8u;
    const uint32_t sx = g_trx[4] & 0x3FF, sy = (g_trx[4] >> 10) & 0x3FF;
    const uint32_t dx = g_trx[5] & 0x3FF, dy = (g_trx[5] >> 10) & 0x3FF;
    const uint32_t w = (g_trx[7] & 0x3FF) + 1, h = ((g_trx[7] >> 10) & 0x3FF) + 1, row = w * bpp;
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t from = sbase + ((sy + y) * sw + sx) * bpp, to = dbase + ((dy + y) * dw + dx) * bpp;
        const uint8_t *src = psp_mem_ptr(from, row);
        uint8_t *dst = psp_mem_ptr(to, row);
        if (!src || !dst) { g_ge.transfer_rows_skipped++; continue; }
        psp_render_vram_access(from, row, 0);
        memmove(dst, src, row);
        psp_render_vram_access(to, row, 1);
    }
    g_ge.transfers++;
}

/* The GE's own VRAM traffic (framebuffer, depth, textures) is not the CPU's. */
static void run_list(ge_queue *q) {
    psp_mem_vram_quiet(+1);
    walk_list(q);
    psp_render_current()->finish();
    psp_mem_vram_quiet(-1);
}

static void walk_list(ge_queue *q) {
    uint64_t budget = 1u << 22;

    g_ge.lists++;

    while (budget--) {
        /* Caught up to the CPU. Compared through the cache mirrors: one game
         * starts its list and moves the stall in the uncached mirror (0x4...)
         * and JUMPs into the cached one, and compared raw the stall was never
         * met -- the GE ran on into commands and vertices left from an older
         * frame, and anything new on screen drew from stale or zero data. */
        if (q->stall && ((q->list ^ q->stall) & PSP_ADDR_MASK) == 0) break;

        uint32_t word = psp_read32(q->list);
        uint32_t cmd  = word >> 24;
        uint32_t arg  = word & 0x00FFFFFF;
        q->list += 4;
        g_ge.commands++;
        if (trace_frame()) fprintf(stderr, "GE @%08X %02X %06X\n", q->list - 4, cmd, arg);

        switch (cmd) {
        case GE_NOP:
            break;

        case GE_PRIM: {
            uint32_t type  = (arg >> 16) & 7;
            uint32_t count = arg & 0xFFFF;
            g_ge.prims[type]++;
            g_ge.vertices += count;
            draw_prim(type, count);
            break;
        }
        case GE_BEZIER:
        case GE_SPLINE:
            /* Patches expand to triangles on hardware; counted as their own
             * thing rather than folded into the triangle count. */
            g_ge.prims[3]++;
            break;

        case GE_JUMP:
            q->list = ge_addr(q, arg & 0xFFFFFC);
            break;
        case GE_CALL:
            if (q->sp < GE_STACK) {
                q->stack[q->sp].ret = q->list;
                q->stack[q->sp++].offset = q->offset;
            }
            q->list = ge_addr(q, arg & 0xFFFFFC);
            break;
        case GE_RET:
            if (q->sp > 0) {
                q->sp--;
                q->list = q->stack[q->sp].ret;
                q->offset = q->stack[q->sp].offset;
            }
            break;
        case GE_BJUMP:
            /* Conditional on the bounding-box test, which needs geometry we do
             * not process. Not taking it means we walk the enclosed commands
             * rather than skipping them -- the conservative direction, since
             * skipping would under-report what the game drew. */
            break;

        case GE_END:
        case GE_FINISH:
            if (cmd == GE_FINISH) g_ge.finishes++;
            /* A finished list gives its slot back. Keeping it used meant the
             * ninth enqueue failed, and WTF then dropped 3,870 of 3,885
             * frames while running at full speed. */
            q->done = 1;
            q->used = 0;
            return;

        case GE_SIGNAL:
            /* Raises a callback on hardware. Callbacks are not delivered yet
             * (no scheduler), so this is recorded and ignored. */
            break;

        case GE_BASE:        q->base = (arg & 0xFF0000) << 8; break;
        case GE_ORIGIN_ADDR: q->offset = q->list - 4; break;   /* this command's own address */
        case GE_OFFSET_ADDR: q->offset = arg << 8; break;

        case GE_VTYPE: g_ge.vtype = arg; break;
        case GE_FBP:
            g_ge.fbp = (g_ge.fbp & 0xFF000000u) | arg;
            psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
            break;
        case GE_FBW:
            g_ge.fbw = arg & 0xFFFF;
            g_ge.fbp = (g_ge.fbp & 0x00FFFFFFu) | ((arg & 0xFF0000) << 8);
            psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
            break;

        case GE_PSM:
            g_psm = arg & 3;
            psp_render_current()->set_target(fb_vram(), g_ge.fbw, (int)g_psm);
            break;

        case GE_WMS:   g_xf.wi = (int)(arg & 0xF); break;
        case GE_WORLD: if (g_xf.wi < 12) g_xf.m.world[g_xf.wi++] = f24(arg); break;
        case GE_VMS:   g_xf.vi = (int)(arg & 0xF); break;
        case GE_VIEW:  if (g_xf.vi < 12) g_xf.m.view[g_xf.vi++] = f24(arg); break;
        case GE_PMS:   g_xf.pi = (int)(arg & 0xF); break;
        case GE_PROJ:  if (g_xf.pi < 16) g_xf.m.proj[g_xf.pi++] = f24(arg); break;
        case GE_XSCALE:  g_xf.m.xscale = f24(arg); break;
        case GE_YSCALE:  g_xf.m.yscale = f24(arg); break;
        case GE_XPOS:    g_xf.m.xpos = f24(arg); break;
        case GE_YPOS:    g_xf.m.ypos = f24(arg); break;
        case GE_USCALE:  g_xf.uscale = f24(arg); break;
        case GE_VSCALE:  g_xf.vscale = f24(arg); break;
        case GE_UOFFSET: g_xf.uoff = f24(arg); break;
        case GE_VOFFSET: g_xf.voff = f24(arg); break;
        case GE_OFFSETX: g_xf.m.offx = (float)(arg & 0xFFFF) / 16.0f; break;   /* 12.4 */
        case GE_OFFSETY: g_xf.m.offy = (float)(arg & 0xFFFF) / 16.0f; break;

        case GE_TME:   g_ds.tex_enable = arg & 1; break;
        case GE_ABE:   g_ds.blend = arg & 1; break;
        case GE_ATE:   g_ds.atest = arg & 1; break;
        case GE_SHADE: g_ds.gouraud = arg & 1; break;
        case GE_AMC:   g_material = (g_material & 0xFF000000u) | arg; break;
        case GE_AMA:   g_material = (g_material & 0x00FFFFFFu) | ((arg & 0xFF) << 24); break;
        case GE_CLEAR:
            g_ds.clear = arg & 1;
            g_ds.clear_color = (arg >> 8) & 1;
            g_ds.clear_alpha = (arg >> 9) & 1;
            g_ds.clear_depth = (arg >> 10) & 1;
            break;

        /* Depth. The buffer is 16 bits per pixel in VRAM; ZBW carries the
         * address's high byte like FBW does. */
        case GE_ZTE:    g_ds.ztest = arg & 1; break;
        case GE_ZTST:   g_ds.zfunc = (int)(arg & 7); break;
        case GE_ZMSK:   g_ds.zwrite = !(arg & 1); break;
        case GE_ZSCALE: g_xf.m.zscale = f24(arg); break;
        case GE_ZPOS:   g_xf.m.zpos = f24(arg); break;
        case GE_ZBP:
        case GE_ZBW:
            if (cmd == GE_ZBP) g_zbp = arg; else g_zbw = arg;
            g_ds.zaddr = PSP_VRAM_BASE | ((((g_zbw & 0xFF0000u) << 8) | g_zbp) & (PSP_VRAM_SIZE - 1));
            g_ds.zbw = (int)(g_zbw & 0xFFFF);
            break;

        /* TBP0 carries the low 24 bits and TBW0 bits 24-31 in its top byte. */
        case GE_TBP0:
            g_tbp = arg;
            g_ds.tex_addr = ((g_tbw & 0xFF0000u) << 8) | g_tbp;
            break;
        case GE_TBW0:
            g_tbw = arg;
            g_ds.tex_bw = (int)(arg & 0xFFFF);
            g_ds.tex_addr = ((g_tbw & 0xFF0000u) << 8) | g_tbp;
            break;
        case GE_TSIZE0:
            g_ds.tex_w = 1 << (arg & 0xF);
            g_ds.tex_h = 1 << ((arg >> 8) & 0xF);
            break;
        case GE_TMODE: g_ds.tex_swizzle = arg & 1; break;
        case GE_TPSM:  g_ds.tex_fmt = (int)(arg & 0xF); break;
        case GE_TFLT:
            g_ds.tex_min_linear = arg & 1;          /* 1, 5 and 7 are linear within a level */
            g_ds.tex_mag_linear = (arg >> 8) & 1;
            break;
        case GE_TWRAP:
            g_ds.tex_clamp_u = arg & 1;
            g_ds.tex_clamp_v = (arg >> 8) & 1;
            break;
        case GE_TFUNC:
            g_ds.tex_func = (int)(arg & 7);
            g_ds.tex_alpha = (arg >> 8) & 1;
            g_ds.tex_double = (arg >> 16) & 1;
            break;
        case GE_TEC:   g_ds.tex_env = arg; break;

        /* The CLUT is copied into the GE when CLOAD runs, so a game may
         * rewrite the memory afterwards. CBPH carries bits 24-27. */
        case GE_CBP:   g_cbp = (g_cbp & 0xFF000000u) | arg; break;
        case GE_CBPH:  g_cbp = (g_cbp & 0x00FFFFFFu) | ((arg & 0x0F0000u) << 8); break;
        case GE_CLOAD: {
            const uint32_t n = (arg & 0x3F) * 32u;      /* at most 2016: fits */
            for (uint32_t i = 0; i < n; i++) g_clut[i] = psp_read8(g_cbp + i);
            if (n) {
                g_ds.clut_load_bytes = (int)n;
                if ((int)n > g_ds.clut_max_bytes) g_ds.clut_max_bytes = (int)n;
            }
            g_clut_loaded = 1;
            if (vram_log() && in_vram(g_cbp)) {
                char s[80];
                snprintf(s, sizeof s, "clut from VRAM 0x%06X, %u bytes", voff(g_cbp), n);
                vram_note(((uint64_t)'L' << 56) | ((uint64_t)voff(g_cbp) << 16) | n, s);
            }
            break;
        }
        case GE_CMODE:
            g_ds.clut_cmode = arg;
            g_ds.clut_fmt = (int)(arg & 3);
            g_ds.clut_shift = (int)((arg >> 2) & 0x1F);
            g_ds.clut_mask = (int)((arg >> 8) & 0xFF);
            g_ds.clut_start = (int)((arg >> 16) & 0x1F);
            break;

        case GE_SCISSOR1:
            g_ds.sc_x0 = (int)(arg & 0x3FF);
            g_ds.sc_y0 = (int)((arg >> 10) & 0x3FF);
            break;
        case GE_SCISSOR2:
        case GE_REGION2:
            if (cmd == GE_SCISSOR2) { g_sc_x1 = (int)(arg & 0x3FF); g_sc_y1 = (int)((arg >> 10) & 0x3FF); }
            else                    { g_rg_x2 = (int)(arg & 0x3FF); g_rg_y2 = (int)((arg >> 10) & 0x3FF); }
            g_ds.sc_x1 = g_sc_x1 < g_rg_x2 ? g_sc_x1 : g_rg_x2;
            g_ds.sc_y1 = g_sc_y1 < g_rg_y2 ? g_sc_y1 : g_rg_y2;
            break;

        case GE_BCE:   g_ds.cull = arg & 1; break;
        case GE_MW0: case GE_MW0 + 1: case GE_MW0 + 2: case GE_MW0 + 3:
        case GE_MW0 + 4: case GE_MW0 + 5: case GE_MW0 + 6: case GE_MW7:
            g_morph[cmd - GE_MW0] = f24(arg);
            break;
        case GE_CULL:  g_ds.cull_ccw = arg & 1; break;
        case GE_FGE:   g_ds.fog = arg & 1; break;
        case GE_FOG1:  g_xf.m.fog_end = f24(arg); break;
        case GE_FOG2:  g_xf.m.fog_slope = f24(arg); break;
        case GE_FC:    g_ds.fog_color = arg; break;
        case GE_DTE:   g_ds.dither = arg & 1; break;
        case GE_MINZ:  g_ds.minz = (int)(arg & 0xFFFF); break;
        case GE_MAXZ:  g_ds.maxz = (int)(arg & 0xFFFF); break;
        case GE_DITH0: case GE_DITH0 + 1: case GE_DITH0 + 2: case GE_DITH3:
            for (int x = 0; x < 4; x++)     /* signed 4-bit values, x = 0 in the low nibble */
                g_ds.dither_matrix[(cmd - GE_DITH0) * 4 + x] = (int8_t)(((int)((arg >> (x * 4)) & 0xF) ^ 8) - 8);
            break;

        case GE_CTE:   g_ds.ctest = arg & 1; break;
        case GE_CTST:  g_ds.ctest_func = (int)(arg & 3); break;
        case GE_CREF:  g_ds.ctest_ref = arg & 0xFFFFFF; break;
        case GE_CMSK:  g_ds.ctest_mask = arg & 0xFFFFFF; break;
        case GE_STE:   g_ds.stest = arg & 1; break;
        case GE_STST:
            g_ds.stest_func = (int)(arg & 7);
            g_ds.stest_ref = (int)((arg >> 8) & 0xFF);
            g_ds.stest_mask = (int)((arg >> 16) & 0xFF);
            break;
        case GE_SOP:
            g_ds.sop_fail = (int)(arg & 7);
            g_ds.sop_zfail = (int)((arg >> 8) & 7);
            g_ds.sop_zpass = (int)((arg >> 16) & 7);
            break;
        case GE_LOE:   g_ds.logic = arg & 1; break;
        case GE_LOP:   g_ds.logic_op = (int)(arg & 0xF); break;
        case GE_PMSKC: g_ds.write_mask = (g_ds.write_mask & 0xFF000000u) | (arg & 0xFFFFFF); break;
        case GE_PMSKA: g_ds.write_mask = (g_ds.write_mask & 0x00FFFFFFu) | (arg & 0xFF) << 24; break;
        case GE_ATST:
            g_ds.atest_func = (int)(arg & 7);
            g_ds.atest_ref = (int)((arg >> 8) & 0xFF);
            g_ds.atest_mask = (int)((arg >> 16) & 0xFF);
            break;
        case GE_ALPHA:
            g_ds.blend_src = (int)(arg & 0xF);
            g_ds.blend_dst = (int)((arg >> 4) & 0xF);
            g_ds.blend_op = (int)((arg >> 8) & 0xF);
            break;
        case GE_SFIX:  g_ds.blend_sfix = arg; break;
        case GE_DFIX:  g_ds.blend_dfix = arg; break;

        case GE_TRXSBP: case GE_TRXSBW: case GE_TRXDBP: case GE_TRXDBW:
            g_trx[cmd - GE_TRXSBP] = arg;
            break;
        case GE_TRXPOS: case GE_TRXDPOS: case GE_TRXSIZE:
            g_trx[4 + cmd - GE_TRXPOS] = arg;
            break;
        case GE_TRXKICK: block_transfer(arg & 1 ? 4u : 2u); break;
        case GE_BOFS:  g_bone_at = arg & 0x7F; break;
        case GE_BONE:                       /* past the last matrix: counted on, not stored */
            if (g_bone_at < 96) g_bone[g_bone_at] = f24(arg);
            g_bone_at++;
            break;

        case GE_VADDR: g_ge.vaddr = ge_addr(q, arg & 0xFFFFFF); break;
        case GE_IADDR: g_ge.iaddr = ge_addr(q, arg & 0xFFFFFF); break;

        default:
            if (light_cmd(cmd, arg)) break;
            /* A real state command we do not decode individually. Counted --
             * and, for the first few, named. "240 commands not individually
             * decoded" hides whether the game is configuring a draw or just
             * poking state, which is the difference between a rendering bug
             * and a game that has not asked to render yet. */
            g_ge.unknown++;
            g_ge.op_count[cmd]++;
            g_ge.op_last[cmd] = arg;
            break;
        }
    }
}

/* ---- the calls ----------------------------------------------------------- */

static ge_queue *find_queue(uint32_t id) {
    for (int i = 0; i < MAX_QUEUES; i++)
        if (g_queue[i].used && g_queue[i].id == id) return &g_queue[i];
    return NULL;
}

static void enqueue(int head) {
    /* (list, stall, cbid, arg) */
    ge_queue *q = NULL;
    for (int i = 0; i < MAX_QUEUES; i++) if (!g_queue[i].used) { q = &g_queue[i]; break; }
    if (!q) { psp_ret(SCE_KERNEL_ERROR_NO_MEMORY); return; }

    memset(q, 0, sizeof *q);
    q->id    = g_next_id++;
    q->list  = psp_arg(0) & ~3u;
    q->stall = psp_arg(1) & ~3u;
    q->used  = 1;
    (void)head;

    /* Hardware runs the list asynchronously. We run it here and finish before
     * returning, which is indistinguishable from the game's point of view
     * because every way it can observe progress -- ListSync, DrawSync -- then
     * reports completion. */
    if (trace_frame()) fprintf(stderr, "GE enqueue%s list %08X stall %08X\n", head ? "Head" : "", q->list, q->stall);
    run_list(q);
    psp_ret(q->id);
}

static void hle_ListEnQueue(void)     { enqueue(0); }
static void hle_ListEnQueueHead(void) { enqueue(1); }

static void hle_ListUpdateStallAddr(void) {
    uint32_t id = psp_arg(0);
    ge_queue *q = find_queue(id);
    if (!q) {
        /* A list that already finished has released its slot; moving its
         * stall is harmless. An id never issued is an error. */
        psp_ret(id >= 0x00080000u && id < g_next_id ? SCE_KERNEL_ERROR_OK
                                                    : SCE_KERNEL_ERROR_UNKNOWN_UID);
        return;
    }
    q->stall = psp_arg(1) & ~3u;
    if (trace_frame()) fprintf(stderr, "GE stall %08X\n", q->stall);
    if (!q->done) run_list(q);          /* the new stall released more commands */
    psp_ret(SCE_KERNEL_ERROR_OK);
}

/* Lists are complete by the time they are enqueued, so every sync succeeds
 * immediately. */
static void hle_ListSync(void) { if (trace_frame()) fprintf(stderr, "GE listsync\n"); psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_DrawSync(void) { if (trace_frame()) fprintf(stderr, "GE drawsync\n"); psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_Break(void)    { psp_ret(SCE_KERNEL_ERROR_OK); }
static void hle_Continue(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

static void hle_SetCallback(void)   { psp_ret(0); }
static void hle_UnsetCallback(void) { psp_ret(SCE_KERNEL_ERROR_OK); }

/* eDRAM is the GPU-visible VRAM window: 2 MB at 0x04000000. */
static void hle_EdramGetAddr(void) { psp_ret(PSP_VRAM_BASE); }
static void hle_EdramGetSize(void) { psp_ret(PSP_VRAM_SIZE); }

void psp_ge_register(void) {
    psp_hle_register(0xAB49E76A, "sceGe_user", "sceGeListEnQueue",         hle_ListEnQueue);
    psp_hle_register(0x1C0D95A6, "sceGe_user", "sceGeListEnQueueHead",     hle_ListEnQueueHead);
    psp_hle_register(0xE0D68148, "sceGe_user", "sceGeListUpdateStallAddr", hle_ListUpdateStallAddr);
    psp_hle_register(0x03444EB4, "sceGe_user", "sceGeListSync",            hle_ListSync);
    psp_hle_register(0xB287BD61, "sceGe_user", "sceGeDrawSync",            hle_DrawSync);
    psp_hle_register(0xB448EC0D, "sceGe_user", "sceGeBreak",               hle_Break);
    psp_hle_register(0x4C06E472, "sceGe_user", "sceGeContinue",            hle_Continue);
    psp_hle_register(0xA4FC06A4, "sceGe_user", "sceGeSetCallback",         hle_SetCallback);
    psp_hle_register(0x05DB22CE, "sceGe_user", "sceGeUnsetCallback",       hle_UnsetCallback);
    psp_hle_register(0xE47E40E4, "sceGe_user", "sceGeEdramGetAddr",        hle_EdramGetAddr);
    psp_hle_register(0x1F6752AD, "sceGe_user", "sceGeEdramGetSize",        hle_EdramGetSize);
}
