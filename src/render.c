/* psprecomp — render backend selection, and the two backends that need no
 * external dependencies. See docs/RENDERER.md.
 *
 * The software backend is not a fallback. It is the reference: every other
 * backend is correct exactly insofar as it agrees with this one on the same
 * display list, and `tests/test_raster.c` pins its behaviour using synthetic
 * lists with no game data and no GPU. A GPU backend that cannot be diffed
 * against something is a backend whose bugs are indistinguishable from the
 * game's.
 *
 * Per pixel, in PPSSPP's order: depth range; in clear mode only the colour
 * (dithered) and the buffers the clear names; otherwise vertex colour, texture
 * function, alpha test, fog, depth test, blend, dither, write. Stencil, colour
 * test and logic ops are not implemented. Vertex positions are 12.4 fixed
 * point, rasterized with PPSSPP's sample points and edge rules.
 */

#include "psprecomp/render.h"
#include "psprecomp/mem.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---- shared target state ------------------------------------------------- */

static uint32_t g_fb_addr, g_fb_stride;
static int      g_fb_fmt = 3;
static uint64_t g_pixels;
static uint64_t g_bad_texels;

uint64_t psp_render_pixels(void) { return g_pixels; }
void     psp_render_reset_pixels(void) { g_pixels = 0; g_bad_texels = 0; }
uint64_t psp_render_unsupported_texels(void) { return g_bad_texels; }

/* ---- colour helpers ------------------------------------------------------ */

#define R(c) ((c) & 0xFF)
#define G(c) (((c) >> 8) & 0xFF)
#define B(c) (((c) >> 16) & 0xFF)
#define A(c) ((c) >> 24)

static uint32_t rgba(int r, int g, int b, int a) {
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    if (a > 255) a = 255;
    if (r < 0) r = 0;
    if (g < 0) g = 0;
    if (b < 0) b = 0;
    if (a < 0) a = 0;
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static int mul8(int a, int b) { return (a * b + 127) / 255; }

uint32_t psp_color_expand(uint32_t px, int fmt) {
    uint32_t r, g, b, a;
    switch (fmt) {
    case 0:   /* 565 */
        r = px & 0x1F; g = (px >> 5) & 0x3F; b = (px >> 11) & 0x1F;
        return rgba((int)((r << 3) | (r >> 2)), (int)((g << 2) | (g >> 4)),
                    (int)((b << 3) | (b >> 2)), 255);
    case 1:   /* 5551 */
        r = px & 0x1F; g = (px >> 5) & 0x1F; b = (px >> 10) & 0x1F;
        return rgba((int)((r << 3) | (r >> 2)), (int)((g << 3) | (g >> 2)),
                    (int)((b << 3) | (b >> 2)), (px & 0x8000) ? 255 : 0);
    case 2:   /* 4444 */
        r = px & 0xF; g = (px >> 4) & 0xF; b = (px >> 8) & 0xF; a = (px >> 12) & 0xF;
        return rgba((int)((r << 4) | r), (int)((g << 4) | g), (int)((b << 4) | b),
                    (int)((a << 4) | a));
    default:  /* 8888 */
        return px;
    }
}

/* The inverse, for writing 16-bit framebuffers. */
static uint32_t color_pack(uint32_t c, int fmt) {
    switch (fmt) {
    case 0:  return (R(c) >> 3) | ((G(c) >> 2) << 5) | ((B(c) >> 3) << 11);
    case 1:  return (R(c) >> 3) | ((G(c) >> 3) << 5) | ((B(c) >> 3) << 10) | ((A(c) >> 7) << 15);
    case 2:  return (R(c) >> 4) | ((G(c) >> 4) << 4) | ((B(c) >> 4) << 8) | ((A(c) >> 4) << 12);
    default: return c;
    }
}

/* ---- the transform's last step -------------------------------------------- */

/* A screen position in 1/16 pixels, held within +-2^29 (2^25 pixels): a
 * vertex just in front of the eye projects billions of pixels away, and a
 * float out of int's range has no defined conversion. The rasterizer's edge
 * products stay within 64 bits at this bound. */
int psp_to_subpixel(float f) {
    const float lim = (float)(1 << 29);
    return f != f ? 0 : (int)floorf(f < -lim ? -lim : (f > lim ? lim : f));
}

/* The GE rounds to the subpixel up from 0.625, as PPSSPP's ClipToScreen
 * (x * 16 + 0.375, offset in 12.4), with its order of float operations. */
int psp_project(const psp_xform *xf, const float c[4], psp_vertex *out) {
    if (c[3] <= 0) return 0;
    out->x = psp_to_subpixel((c[0] * xf->xscale / c[3] + xf->xpos) * 16.0f + 0.375f - xf->offx * 16.0f);
    out->y = psp_to_subpixel((c[1] * xf->yscale / c[3] + xf->ypos) * 16.0f + 0.375f - xf->offy * 16.0f);
    out->z = c[2] / c[3] * xf->zscale + xf->zpos;
    out->w = c[3];
    return 1;
}

float psp_fog(const psp_xform *xf, float vz) {
    const float end = xf->fog_end;
    float slope = xf->fog_slope;
    if (!isfinite(end))
        return (signbit(end) != signbit(slope)) || slope == 0.0f ? 0.0f : 1.0f;
    if (!isfinite(slope)) slope = signbit(slope) ? -262144.0f : 262144.0f;
    return (vz + end) * slope;
}

/* ---- textures ------------------------------------------------------------ */

static const int TEX_BPP[11] = { 16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8 };

/* Byte offset of texel byte column `xb` in row `y`. A swizzled texture is
 * stored as 16-byte x 8-row blocks, left to right, then top to bottom; that is
 * what makes a row of blocks one contiguous 128-byte run per block. */
static uint32_t tex_offset(const psp_draw_state *st, uint32_t xb, uint32_t y) {
    uint32_t rowb = (uint32_t)st->tex_bw * (uint32_t)TEX_BPP[st->tex_fmt] / 8;
    if (!st->tex_swizzle) return y * rowb + xb;
    uint32_t blocks = rowb / 16;
    return ((y >> 3) * blocks + (xb >> 4)) * 128 + (y & 7) * 16 + (xb & 15);
}

static uint32_t clut_entry(const psp_draw_state *st, uint32_t idx) {
    uint32_t e = (((idx >> st->clut_shift) & (uint32_t)st->clut_mask) |
                  ((uint32_t)st->clut_start << 4)) + (uint32_t)st->clut_add;
    if (!st->clut) return 0;
    if (st->clut_fmt == 3) {
        if (e >= 256) return 0;                 /* the CLUT cache is 1 KB */
        const uint8_t *p = st->clut + e * 4;
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    if (e >= 512) return 0;
    const uint8_t *p = st->clut + e * 2;
    return psp_color_expand((uint32_t)p[0] | ((uint32_t)p[1] << 8), st->clut_fmt);
}

static int wrap(int c, int size, int clamp) {
    if (clamp) return c < 0 ? 0 : (c >= size ? size - 1 : c);
    return c & (size - 1);                      /* sizes are powers of two */
}

/* DXT1/3/5. The PSP lays a block out with its colour indices first -- one
 * byte per row, two bits per texel -- then the two 565 endpoint colours, the
 * reverse of the desktop order. DXT3 and DXT5 follow the colour half with
 * their alpha half. Blocks run left to right in rows of tex_bw / 4.
 * ponytail: DXT1 is checked against WTF's backgrounds; the DXT5 alpha layout
 * (endpoints in the last two bytes) is not yet seen in a game. */
static uint32_t dxt_texel(const psp_draw_state *st, uint32_t x, uint32_t y) {
    const uint32_t size = st->tex_fmt == PSP_TPSM_DXT1 ? 8u : 16u;
    const uint32_t blk = st->tex_addr + ((y >> 2) * ((uint32_t)st->tex_bw / 4) + (x >> 2)) * size;
    const uint32_t i = (y & 3) * 4 + (x & 3);

    const uint32_t c0 = psp_read16(blk + 4), c1 = psp_read16(blk + 6);
    const uint32_t a = psp_color_expand(c0, 0), b = psp_color_expand(c1, 0);
    uint32_t out;
    switch ((psp_read32(blk) >> (2 * i)) & 3) {
    case 0:  out = a; break;
    case 1:  out = b; break;
    case 2:
        out = c0 > c1 || st->tex_fmt != PSP_TPSM_DXT1
            ? rgba((2 * R(a) + R(b)) / 3, (2 * G(a) + G(b)) / 3, (2 * B(a) + B(b)) / 3, 255)
            : rgba((R(a) + R(b)) / 2, (G(a) + G(b)) / 2, (B(a) + B(b)) / 2, 255);
        break;
    default:
        out = c0 > c1 || st->tex_fmt != PSP_TPSM_DXT1
            ? rgba((R(a) + 2 * R(b)) / 3, (G(a) + 2 * G(b)) / 3, (B(a) + 2 * B(b)) / 3, 255)
            : 0;                                /* DXT1 three-colour mode: transparent */
        break;
    }
    if (st->tex_fmt == PSP_TPSM_DXT3) {
        const uint32_t al = (psp_read16(blk + 8 + (y & 3) * 2) >> ((x & 3) * 4)) & 0xF;
        out = (out & 0x00FFFFFFu) | ((al * 17) << 24);
    } else if (st->tex_fmt == PSP_TPSM_DXT5) {
        const uint64_t bits = (uint64_t)psp_read16(blk + 12) | ((uint64_t)psp_read32(blk + 8) << 16);
        const int a0 = psp_read8(blk + 14), a1 = psp_read8(blk + 15);
        const int k = (int)(bits >> (3 * i)) & 7;
        int al;
        if (k == 0) al = a0;
        else if (k == 1) al = a1;
        else if (a0 > a1) al = ((8 - k) * a0 + (k - 1) * a1) / 7;
        else if (k < 6) al = ((6 - k) * a0 + (k - 1) * a1) / 5;
        else al = k == 6 ? 0 : 255;
        out = (out & 0x00FFFFFFu) | ((uint32_t)al << 24);
    }
    return out;
}

uint32_t psp_tex_fetch(const psp_draw_state *st, int x, int y) {
    if (st->tex_fmt > PSP_TPSM_DXT5 || st->tex_w <= 0 || st->tex_h <= 0 || st->tex_bw <= 0) {
        g_bad_texels++;
        return 0xFFFF00FFu;                     /* nonsense: loud magenta */
    }
    x = wrap(x, st->tex_w, st->tex_clamp_u);
    y = wrap(y, st->tex_h, st->tex_clamp_v);
    if (st->tex_fmt >= PSP_TPSM_DXT1) return dxt_texel(st, (uint32_t)x, (uint32_t)y);

    const int bpp = TEX_BPP[st->tex_fmt];
    const uint32_t at = st->tex_addr + tex_offset(st, (uint32_t)x * (uint32_t)bpp / 8, (uint32_t)y);
    switch (st->tex_fmt) {
    case PSP_TPSM_565: case PSP_TPSM_5551: case PSP_TPSM_4444:
        return psp_color_expand(psp_read16(at), st->tex_fmt);
    case PSP_TPSM_8888:
        return psp_read32(at);
    case PSP_TPSM_T4:
        return clut_entry(st, (psp_read8(at) >> ((x & 1) * 4)) & 0xF);
    case PSP_TPSM_T8:
        return clut_entry(st, psp_read8(at));
    case PSP_TPSM_T16:
        return clut_entry(st, psp_read16(at));
    default:  /* T32 */
        return clut_entry(st, psp_read32(at));
    }
}

/* log2 in 1/16 steps from a float's bits: the exponent and the top four
 * mantissa bits (PPSSPP's TexLog2). */
static int tex_log2(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return (int)((u >> 19) & 0xFFF) - 127 * 16;
}

int psp_tex_select(const psp_draw_state *st, float dudx, float dvdy, float w, int *level, int *frac) {
    int detail = 0;
    if (st->tex_level_mode == 0) {
        const float du = fabsf(dudx), dv = fabsf(dvdy);
        detail = tex_log2(du > dv ? du : dv);
    } else if (st->tex_level_mode == 2) {
        detail = tex_log2(2.0f * w * st->tex_lod_slope);
    }
    detail += st->tex_level_bias;
    int l = 0, f = 0;
    if (detail > 0 && st->tex_levels > 0) {
        int level16 = detail < st->tex_levels * 16 ? detail : st->tex_levels * 16;
        if (!st->tex_mip_linear) level16 += 8;          /* rounds up at x.5 */
        l = level16 >> 4;
        f = st->tex_mip_linear ? level16 & 15 : 0;
        if (l > st->tex_levels) l = st->tex_levels;
    }
    if (level) *level = l;
    if (frac) *frac = f;
    return detail > 0 ? st->tex_min_linear : st->tex_mag_linear;
}

/* What fragment() samples with: the filter, the level and the 1/16 toward the
 * next, in one int. shortcut: auto mode takes the texels per pixel per
 * primitive, where PPSSPP takes them per 2x2 pixels (the same on flat
 * mappings); slope mode is per pixel on triangles only. */
static int tex_sel(const psp_draw_state *st, float dudx, float dvdy, float w) {
    int level, frac;
    const int linear = psp_tex_select(st, dudx, dvdy, w, &level, &frac);
    return linear | level << 1 | frac << 4;
}

/* floor(f) as an int. NaN, the infinities (q == 0 under texture projection)
 * and values past an int give INT_MIN, as x86's conversion does (C leaves
 * them undefined, and ARM saturates): wrapped or clamped, that is texel 0. */
static int tex_floor(float f) {
    if (!(f > -2147483648.0f && f < 2147483648.0f)) return INT_MIN;
    const int i = (int)f;
    return f < 0 && (float)i != f ? i - 1 : i;
}

/* Bilinear: the four texels around (u, v) - 0.5, weighted in 1/16 steps as
 * PPSSPP's software renderer does. At 1:1 the weights are 0 and this is the
 * nearest texel. */
static uint32_t tex_bilinear(const psp_draw_state *st, float u, float v) {
    const float fu = u - 0.5f, fv = v - 0.5f;
    const int x = tex_floor(fu), y = tex_floor(fv);
    const int wx = x == INT_MIN ? 0 : (int)((fu - floorf(fu)) * 16.0f);
    const int wy = y == INT_MIN ? 0 : (int)((fv - floorf(fv)) * 16.0f);
    const uint32_t t00 = psp_tex_fetch(st, x, y);
    if (!wx && !wy) return t00;                 /* on a texel centre: 1:1 sprites and UI */
    const uint32_t t10 = psp_tex_fetch(st, x + 1, y);
    const uint32_t t01 = psp_tex_fetch(st, x, y + 1), t11 = psp_tex_fetch(st, x + 1, y + 1);
    uint32_t out = 0;
    for (int s = 0; s < 32; s += 8) {
        const uint32_t top = ((t00 >> s) & 0xFF) * (uint32_t)(16 - wx) + ((t10 >> s) & 0xFF) * (uint32_t)wx;
        const uint32_t bot = ((t01 >> s) & 0xFF) * (uint32_t)(16 - wx) + ((t11 >> s) & 0xFF) * (uint32_t)wx;
        out |= ((top * (uint32_t)(16 - wy) + bot * (uint32_t)wy) >> 8) << s;
    }
    return out;
}

static uint32_t tex_nearest(const psp_draw_state *st, float u, float v) {
    return psp_tex_fetch(st, tex_floor(u), tex_floor(v));   /* floor, for negative wraps */
}

/* Level l of the texture at level 0's (u, v): the level's own address, width
 * and size, with (u, v) scaled to it. */
static uint32_t tex_at_level(const psp_draw_state *st, float u, float v, int l, int linear) {
    if (l) {
        psp_draw_state lv = *st;
        lv.tex_addr = st->tex_mip_addr[l];
        lv.tex_bw = st->tex_mip_bw[l];
        lv.tex_w = st->tex_mip_w[l];
        lv.tex_h = st->tex_mip_h[l];
        if (st->clut_per_level && st->tex_fmt == PSP_TPSM_T4) lv.clut_add = 16 * l;
        u = u * (float)lv.tex_w / (float)st->tex_w;
        v = v * (float)lv.tex_h / (float)st->tex_h;
        return linear ? tex_bilinear(&lv, u, v) : tex_nearest(&lv, u, v);
    }
    return linear ? tex_bilinear(st, u, v) : tex_nearest(st, u, v);
}

/* A texel as tex_sel chose: one level, or two blended by 1/16 steps
 * (PPSSPP's SampleLinear and SampleNearest with a level fraction). */
static uint32_t tex_sample(const psp_draw_state *st, float u, float v, int sel) {
    const int linear = sel & 1, l = (sel >> 1) & 7, frac = sel >> 4;
    const uint32_t c0 = tex_at_level(st, u, v, l, linear);
    if (!frac) return c0;
    const uint32_t c1 = tex_at_level(st, u, v, l + 1, linear);
    uint32_t out = 0;
    for (int s = 0; s < 32; s += 8)
        out |= ((((c0 >> s) & 0xFF) * (uint32_t)(16 - frac) + ((c1 >> s) & 0xFF) * (uint32_t)frac) >> 4) << s;
    return out;
}

/* The texture function combines the texel `t` with the fragment colour `c`. */
static uint32_t tex_combine(const psp_draw_state *st, uint32_t t, uint32_t c) {
    int r, g, b, a;
    const int ta = st->tex_alpha;
    switch (st->tex_func) {
    case 0:   /* modulate */
        r = mul8(R(t), R(c)); g = mul8(G(t), G(c)); b = mul8(B(t), B(c));
        a = ta ? mul8(A(t), A(c)) : (int)A(c);
        break;
    case 1:   /* decal */
        if (ta) {
            r = (R(t) * A(t) + R(c) * (255 - A(t)) + 127) / 255;
            g = (G(t) * A(t) + G(c) * (255 - A(t)) + 127) / 255;
            b = (B(t) * A(t) + B(c) * (255 - A(t)) + 127) / 255;
        } else { r = R(t); g = G(t); b = B(t); }
        a = (int)A(c);
        break;
    case 2: { /* blend: towards the environment colour by the texel */
        uint32_t e = st->tex_env;
        r = (R(c) * (255 - R(t)) + R(e) * R(t) + 127) / 255;
        g = (G(c) * (255 - G(t)) + G(e) * G(t) + 127) / 255;
        b = (B(c) * (255 - B(t)) + B(e) * B(t) + 127) / 255;
        a = ta ? mul8(A(t), A(c)) : (int)A(c);
        break;
    }
    case 3:   /* replace */
        r = R(t); g = G(t); b = B(t);
        a = ta ? (int)A(t) : (int)A(c);
        break;
    default:  /* 4: add */
        r = R(t) + R(c); g = G(t) + G(c); b = B(t) + B(c);
        a = ta ? mul8(A(t), A(c)) : (int)A(c);
        break;
    }
    if (st->tex_double) { r *= 2; g *= 2; b *= 2; }
    return rgba(r, g, b, a);
}

static int alpha_pass(const psp_draw_state *st, uint32_t c) {
    int a = (int)A(c) & st->atest_mask, ref = st->atest_ref & st->atest_mask;
    switch (st->atest_func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return a == ref;
    case 3:  return a != ref;
    case 4:  return a < ref;
    case 5:  return a <= ref;
    case 6:  return a > ref;
    default: return a >= ref;
    }
}

/* Blend factor for one channel. Codes 0 and 1 name the *other* colour: as a
 * source factor they are the destination colour, as a destination factor the
 * source colour. Codes 2-9 are alpha-based for both, and 10 is SFIX/DFIX. */
static int factor(int code, int is_src, int ch, uint32_t s, uint32_t d, uint32_t fix) {
    int other = is_src ? (int)((d >> (ch * 8)) & 0xFF) : (int)((s >> (ch * 8)) & 0xFF);
    switch (code) {
    case 0:  return other;
    case 1:  return 255 - other;
    case 2:  return (int)A(s);
    case 3:  return 255 - (int)A(s);
    case 4:  return (int)A(d);
    case 5:  return 255 - (int)A(d);
    case 6:  return 2 * (int)A(s) > 255 ? 255 : 2 * (int)A(s);
    case 7:  return 255 - 2 * (int)A(s) < 0 ? 0 : 255 - 2 * (int)A(s);
    case 8:  return 2 * (int)A(d) > 255 ? 255 : 2 * (int)A(d);
    case 9:  return 255 - 2 * (int)A(d) < 0 ? 0 : 255 - 2 * (int)A(d);
    default: return (int)((fix >> (ch * 8)) & 0xFF);
    }
}

/* Dither is added to the blended colour before it is clamped. */
static uint32_t blend(const psp_draw_state *st, uint32_t s, uint32_t d, int dither) {
    int out[3];
    for (int ch = 0; ch < 3; ch++) {
        int sc = (int)((s >> (ch * 8)) & 0xFF), dc = (int)((d >> (ch * 8)) & 0xFF);
        int sv = mul8(sc, factor(st->blend_src, 1, ch, s, d, st->blend_sfix));
        int dv = mul8(dc, factor(st->blend_dst, 0, ch, s, d, st->blend_dfix));
        switch (st->blend_op) {
        case 0:  out[ch] = sv + dv; break;
        case 1:  out[ch] = sv - dv; break;
        case 2:  out[ch] = dv - sv; break;
        case 3:  out[ch] = sc < dc ? sc : dc; break;
        case 4:  out[ch] = sc > dc ? sc : dc; break;
        default: out[ch] = sc > dc ? sc - dc : dc - sc; break;
        }
    }
    /* The alpha byte is the stencil's: fragment() puts the destination's back. */
    return rgba(out[0] + dither, out[1] + dither, out[2] + dither, (int)A(s));
}

static uint32_t add_rgb(uint32_t c, int n) { return rgba((int)R(c) + n, (int)G(c) + n, (int)B(c) + n, (int)A(c)); }

/* The GE draws within 1024 x 1024 pixels (10-bit scissor and region): render
 * targets past the 480 x 272 a screen shows, a 512 x 512 texture say. */
#define DRAW_MAX 1024

/* ---- software backend ---------------------------------------------------- */

static int sw_init(int w, int h) { (void)w; (void)h; return 0; }
static void sw_shutdown(void) { }

static void sw_target(uint32_t addr, uint32_t stride, int fmt) {
    g_fb_addr = addr;
    g_fb_stride = stride;
    g_fb_fmt = fmt;
}

/* The framebuffer and depth buffer of the draw in hand as host pointers (sw_buffers, from
 * sw_draw), or NULL when one does not lie whole in one memory region: then the checked
 * accessors. The GE draws with VRAM access notes off (ge.c), so per pixel a pointer skips
 * only the region checks and the debug watches. */
static uint8_t *g_fbp, *g_zp;
static uint32_t g_zp_addr;

static void sw_buffers(const psp_draw_state *st) {
    const uint32_t bytes = g_fb_fmt == 3 ? 4u : 2u;
    /* The rows and columns the scissor lets the draw reach. */
    const uint32_t rows = st->sc_y1 > 0 ? (uint32_t)st->sc_y1 : 0u, cols = st->sc_x1 >= 0 ? (uint32_t)st->sc_x1 + 1u : 0u;
    g_fbp = g_fb_addr && g_fb_stride ? psp_mem_ptr(g_fb_addr, (rows * g_fb_stride + cols) * bytes) : NULL;
    g_zp_addr = st->zaddr;
    g_zp = st->zaddr && st->zbw > 0 ? psp_mem_ptr(st->zaddr, (rows * (uint32_t)st->zbw + cols) * 2u) : NULL;
}

/* A 16- or 32-bit pixel of a buffer at guest address `at`, `p` its pointer for `base`. */
static uint32_t buf_rd(const uint8_t *p, uint32_t base, uint32_t at, int four) {
    if (!p) return four ? psp_read32(at) : psp_read16(at);
    if (four) { uint32_t v; memcpy(&v, p + (at - base), 4); return v; }
    uint16_t h;
    memcpy(&h, p + (at - base), 2);
    return h;
}

static void buf_wr(uint8_t *p, uint32_t base, uint32_t at, int four, uint32_t v) {
    if (!p) { if (four) psp_write32(at, v); else psp_write16(at, (uint16_t)v); return; }
    if (four) { memcpy(p + (at - base), &v, 4); return; }
    const uint16_t h = (uint16_t)v;
    memcpy(p + (at - base), &h, 2);
}

/* 565 has no alpha: blending reads it as 0 (PPSSPP's GetPixelColor). */
static uint32_t fb_read(uint32_t at) {
    if (g_fb_fmt == 3) return buf_rd(g_fbp, g_fb_addr, at, 1);
    const uint32_t c = psp_color_expand((uint16_t)buf_rd(g_fbp, g_fb_addr, at, 0), g_fb_fmt);
    return g_fb_fmt == 0 ? c & 0x00FFFFFFu : c;
}

static int depth_pass(int func, int z, int d) {
    switch (func) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return z == d;
    case 3:  return z != d;
    case 4:  return z < d;
    case 5:  return z <= d;
    case 6:  return z > d;
    default: return z >= d;
    }
}

/* The stencil as the GE reads it from a pixel (expanded to 8888): 565 has
 * none and reads 0; 5551's one bit reads 0 or 255; 4444's four bits n * 17. */
static uint32_t stencil_of(uint32_t d) { return g_fb_fmt == 0 ? 0 : A(d); }

/* SOP's operations on stencil s, per framebuffer format (PPSSPP's
 * ApplyStencilOp): 4444 steps by 16, 5551 has only 0 and 255; 6 and 7 keep. */
static uint32_t stencil_op(int op, uint32_t ref, uint32_t s) {
    switch (op) {
    case 1: return 0;
    case 2: return ref;
    case 3: return ~s & 0xFF;
    case 4: return g_fb_fmt == 3 ? (s < 0xFF ? s + 1 : s) : g_fb_fmt == 2 ? (s < 0xF0 ? s + 0x10 : s)
                 : g_fb_fmt == 1 ? 0xFF : s;
    case 5: return g_fb_fmt == 3 ? (s ? s - 1 : s) : g_fb_fmt == 2 ? (s >= 0x10 ? s - 0x10 : s)
                 : g_fb_fmt == 1 ? 0 : s;
    default: return s;
    }
}

/* LOP on RGB, old the framebuffer's colour; alpha (the stencil) is new's. */
static uint32_t logic_op(int op, uint32_t old, uint32_t c) {
    uint32_t r;
    switch (op) {
    case 0:  r = 0; break;                      /* clear */
    case 1:  r = c & old; break;                /* and */
    case 2:  r = c & ~old; break;               /* and reverse */
    case 4:  r = ~c & old; break;               /* and inverted */
    case 5:  r = old; break;                    /* noop */
    case 6:  r = c ^ old; break;                /* xor */
    case 7:  r = c | old; break;                /* or */
    case 8:  r = ~(c | old); break;             /* nor */
    case 9:  r = ~(c ^ old); break;             /* equiv */
    case 10: r = ~old; break;                   /* inverted */
    case 11: r = c | ~old; break;               /* or reverse */
    case 12: r = ~c; break;                     /* copy inverted */
    case 13: r = ~c | old; break;               /* or inverted */
    case 14: r = ~(c & old); break;             /* nand */
    case 15: r = 0xFFFFFFFFu; break;            /* set */
    default: r = c; break;                      /* 3: copy */
    }
    return (r & 0x00FFFFFFu) | (c & 0xFF000000u);
}

/* c written over the pixel at `at`, keeping the bits `mask` (8888 bits, as
 * PMSKC/PMSKA) has set; for 16-bit buffers the mask is cut to the format's
 * bits the way a colour is. */
static void fb_write(uint32_t at, uint32_t c, uint32_t mask) {
    if (g_fb_fmt == 3) {
        if (mask) c = (c & ~mask) | (buf_rd(g_fbp, g_fb_addr, at, 1) & mask);
        buf_wr(g_fbp, g_fb_addr, at, 1, c);
        return;
    }
    uint32_t p = color_pack(c, g_fb_fmt);
    if (mask) {
        const uint32_t m = color_pack(mask, g_fb_fmt);
        p = (p & ~m) | (buf_rd(g_fbp, g_fb_addr, at, 0) & m);
    }
    buf_wr(g_fbp, g_fb_addr, at, 0, p & 0xFFFFu);
}

/* One fragment through the pipeline. `c` is the interpolated vertex colour,
 * `zf` its depth, `fog` its fog factor. */
static void fragment(const psp_draw_state *st, int x, int y, uint32_t c, float u, float v, float zf,
                     float fog, int sel) {
    if (!g_fb_addr || !g_fb_stride) return;
    if (x < 0 || y < 0 || x >= DRAW_MAX || y >= DRAW_MAX) return;
    if (x < st->sc_x0 || x > st->sc_x1 || y < st->sc_y0 || y > st->sc_y1) return;

    const uint32_t bytes = g_fb_fmt == 3 ? 4u : 2u;
    const uint32_t at = g_fb_addr + (uint32_t)(y * (int)g_fb_stride + x) * bytes;
    /* Rounded: coplanar layers (WTF draws LED text on its panel at the same
     * depth) must compare equal, and interpolation lands either side of it. */
    const int z = zf < 0.0f ? 0 : (zf > 65535.0f ? 65535 : (int)(zf + 0.5f));
    const uint32_t zat = st->zaddr + (uint32_t)(y * st->zbw + x) * 2u;
    const int have_z = st->zaddr && st->zbw > 0;
    if (st->xf && (z < st->minz || z > st->maxz)) return;
    const int dither = st->dither ? st->dither_matrix[(y & 3) * 4 + (x & 3)] : 0;

    if (st->clear) {
        /* Clear mode writes only the buffers its flags name. A depth-only
         * clear leaves the colour alone. */
        if (st->clear_depth && have_z) buf_wr(g_zp, g_zp_addr, zat, 0, (uint32_t)z);
        c = add_rgb(c, dither);
        if (!st->clear_color && !st->clear_alpha) return;
        /* What a clear leaves out is kept, as the write mask keeps its bits;
         * 565 has no alpha to clear. */
        const uint32_t keep = (st->clear_color ? 0u : 0x00FFFFFFu) | (st->clear_alpha && g_fb_fmt ? 0u : 0xFF000000u);
        fb_write(at, c, st->write_mask | keep);
        g_pixels++;
        return;
    } else {
        if (st->tex_enable) c = tex_combine(st, tex_sample(st, u, v, sel), c);
        if (st->atest && !alpha_pass(st, c)) return;
        if (st->fog && st->xf) {
            /* The factor in 1/256ths, floored, as PPSSPP's ClampFogDepth; rounds up. */
            const int f = fog >= 1.0f ? 255 : fog > 0.0f ? (int)(fog * 256.0f) : 0;
            const uint32_t fc = st->fog_color;
            c = rgba(((int)R(c) * f + (int)R(fc) * (255 - f) + 255) / 256,
                     ((int)G(c) * f + (int)G(fc) * (255 - f) + 255) / 256,
                     ((int)B(c) * f + (int)B(fc) * (255 - f) + 255) / 256, (int)A(c));
        }
        if (st->ctest && st->ctest_func != 1) {
            const uint32_t m = st->ctest_mask, rgb = c & m, ref = st->ctest_ref & m;
            if (st->ctest_func == 0 || (st->ctest_func == 2 && rgb != ref) || (st->ctest_func == 3 && rgb == ref)) return;
        }
        const uint32_t d = fb_read(at);
        /* The framebuffer's alpha byte is the stencil buffer. With the stencil
         * test off a draw leaves it alone (one game blends sprites with 1 -
         * destination alpha and relies on it staying as cleared); with it on,
         * SOP's result is written, even when the stencil or depth test fails. */
        uint32_t sten = stencil_of(d), keep = st->write_mask | 0xFF000000u;
        const int zok = !(st->ztest && have_z) || depth_pass(st->zfunc, z, (int)buf_rd(g_zp, g_zp_addr, zat, 0));
        if (st->stest) {
            const int m = st->stest_mask, ref = st->stest_ref & m, s = (int)sten & m;
            int pass;
            switch (st->stest_func) {               /* the reference on the left */
            case 0: pass = 0; break;
            case 2: pass = ref == s; break;
            case 3: pass = ref != s; break;
            case 4: pass = ref < s; break;
            case 5: pass = ref <= s; break;
            case 6: pass = ref > s; break;
            case 7: pass = ref >= s; break;
            default: pass = 1; break;
            }
            keep = st->write_mask;
            if (!pass || !zok) {
                sten = stencil_op(pass ? st->sop_zfail : st->sop_fail, (uint32_t)st->stest_ref, sten);
                fb_write(at, (d & 0x00FFFFFFu) | sten << 24, keep | 0x00FFFFFFu);
                return;
            }
            sten = stencil_op(st->sop_zpass, (uint32_t)st->stest_ref, sten);
        } else if (!zok) {
            return;
        }
        if (st->ztest && have_z && st->zwrite) buf_wr(g_zp, g_zp_addr, zat, 0, (uint32_t)z);
        c = st->blend ? blend(st, c, d, dither) : add_rgb(c, dither);
        c = (c & 0x00FFFFFFu) | sten << 24;
        if (st->logic) c = logic_op(st->logic_op, d, c);
        fb_write(at, c, keep);
        g_pixels++;
        return;
    }
}

/* Positions are 12.4 (render.h). A pixel's sample point is 7/16 into it, as
 * PPSSPP's TriangleEdge::Start (centerOff = SCREEN_SCALE_FACTOR / 2 - 1). */
#define SUB 16
#define SAMPLE 7

/* Floor of v / 16 for negative v too. */
static int px_floor(int v) { return v >= 0 ? v / SUB : -((SUB - 1 - v) / SUB); }

/* 64-bit: a vertex projected far off screen overflows a 32-bit product. ge.c
 * keeps positions within +-2^29, so these products stay below 2^61. */
static int64_t edge(const psp_vertex *p, const psp_vertex *q, int64_t x, int64_t y) {
    return ((int64_t)q->x - p->x) * (y - p->y) - ((int64_t)q->y - p->y) * (x - p->x);
}

/* PPSSPP's IsRightSideOrFlatBottomLine: seen from r, the edge p-q is a right
 * side or a flat bottom. A sample point exactly on such an edge is left to the
 * neighbouring triangle, so a shared edge is drawn once. */
static int right_or_bottom(const psp_vertex *r, const psp_vertex *p, const psp_vertex *q) {
    if (p->y == q->y) return r->y < p->y;
    return r->x < p->x + ((int64_t)q->x - p->x) * ((int64_t)r->y - p->y) / ((int64_t)q->y - p->y);
}

/* Barycentric fill with integer edge functions, so a shared edge belongs to
 * exactly one triangle: adjacent geometry neither double-draws nor leaves
 * seams. `cull` keeps only triangles whose edge function is >= 0 (1) or <= 0
 * (-1); 0 draws both windings. Colour is
 * interpolated when the shade model is Gouraud; flat uses the last vertex. */
static void sw_tri(const psp_vertex *a, const psp_vertex *b, const psp_vertex *c,
                   const psp_draw_state *st, int cull) {
    int minx = a->x < b->x ? (a->x < c->x ? a->x : c->x) : (b->x < c->x ? b->x : c->x);
    int maxx = a->x > b->x ? (a->x > c->x ? a->x : c->x) : (b->x > c->x ? b->x : c->x);
    int miny = a->y < b->y ? (a->y < c->y ? a->y : c->y) : (b->y < c->y ? b->y : c->y);
    int maxy = a->y > b->y ? (a->y > c->y ? a->y : c->y) : (b->y > c->y ? b->y : c->y);

    if (a->behind || b->behind || c->behind) return;   /* ge.c cuts these at the near plane first */
    minx = px_floor(minx); maxx = px_floor(maxx);
    miny = px_floor(miny); maxy = px_floor(maxy);
    if (minx < 0) minx = 0;
    if (miny < 0) miny = 0;
    if (maxx > DRAW_MAX - 1) maxx = DRAW_MAX - 1;
    if (maxy > DRAW_MAX - 1) maxy = DRAW_MAX - 1;
    if (minx < st->sc_x0) minx = st->sc_x0;     /* fragment() drops what is outside anyway */
    if (miny < st->sc_y0) miny = st->sc_y0;
    if (maxx > st->sc_x1) maxx = st->sc_x1;
    if (maxy > st->sc_y1) maxy = st->sc_y1;

    int64_t area = edge(a, b, c->x, c->y);
    if (area == 0 || (cull > 0 && area < 0) || (cull < 0 && area > 0)) return;
    const uint32_t flat = c->rgba;   /* the last vertex as given, before the swap */
    if (area < 0) { const psp_vertex *t = b; b = c; c = t; area = -area; }   /* one winding */
    const float inv = 1.0f / (float)area;
    /* Coverage and attributes are both taken at the sample point, as the GE
     * does. Exactly on an edge, a right side or flat bottom leaves the pixel
     * to its neighbour, so quads and screen tiles that share an edge draw it
     * once -- drawn twice, a blended fade showed a line along every seam.
     * Sampled at the corner instead, WTF's LED panels (dots on every other
     * texel row) lost whole rows of dots. */
    const int x0 = right_or_bottom(c, a, b), x1 = right_or_bottom(a, b, c), x2 = right_or_bottom(b, c, a);
    /* du/dx and dv/dy of the triangle's texture plane, taken as affine, in pixels. */
    const float bx = (float)(b->x - a->x) / SUB, by = (float)(b->y - a->y) / SUB;
    const float cx = (float)(c->x - a->x) / SUB, cy = (float)(c->y - a->y) / SUB;
    const float areaf = bx * cy - by * cx;
    const float dudx = ((b->u - a->u) * cy - (c->u - a->u) * by) / areaf;
    const float dvdy = ((c->v - a->v) * bx - (b->v - a->v) * cx) / areaf;
    const int slope = st->tex_enable && st->tex_level_mode == 2;
    int sel = tex_sel(st, dudx, dvdy, a->w > 0 ? a->w : 1.0f);
    /* Transformed vertices of different depths: u/w, v/w and 1/w interpolate
     * on screen, as on the GE, so textures don't bend across a wall. Colour
     * and depth stay screen-linear (the GE doesn't correct them). Through mode
     * and equal w keep the plain affine sum. */
    const int persp = a->w > 0 && b->w > 0 && c->w > 0 && !(a->w == b->w && b->w == c->w);
    const float qa = persp ? 1.0f / a->w : 1.0f, qb = persp ? 1.0f / b->w : 1.0f,
                qc = persp ? 1.0f / c->w : 1.0f;

    /* The edge functions step a pixel at a time: exact integers, the same as edge() afresh. */
    const int64_t s0 = -((int64_t)b->y - a->y) * SUB, s1 = -((int64_t)c->y - b->y) * SUB,
                  s2 = -((int64_t)a->y - c->y) * SUB;
    for (int y = miny; y <= maxy; y++) {
        const int64_t sy = (int64_t)y * SUB + SAMPLE, sx = (int64_t)minx * SUB + SAMPLE;
        int64_t w0 = edge(a, b, sx, sy);   /* weight of c */
        int64_t w1 = edge(b, c, sx, sy);   /* weight of a */
        int64_t w2 = edge(c, a, sx, sy);   /* weight of b */
        for (int x = minx; x <= maxx; x++, w0 += s0, w1 += s1, w2 += s2) {
            if (w0 < 0 || w1 < 0 || w2 < 0 || (!w0 && x0) || (!w1 && x1) || (!w2 && x2))
                continue;
            float la = (float)w1 * inv, lb = (float)w2 * inv, lc = (float)w0 * inv;
            uint32_t col = flat;
            if (st->gouraud) {
                col = rgba((int)(R(a->rgba) * la + R(b->rgba) * lb + R(c->rgba) * lc + 0.5f),
                           (int)(G(a->rgba) * la + G(b->rgba) * lb + G(c->rgba) * lc + 0.5f),
                           (int)(B(a->rgba) * la + B(b->rgba) * lb + B(c->rgba) * lc + 0.5f),
                           (int)(A(a->rgba) * la + A(b->rgba) * lb + A(c->rgba) * lc + 0.5f));
            }
            const float zf = a->z * la + b->z * lb + c->z * lc;
            const float fog = a->fog * la + b->fog * lb + c->fog * lc;
            if (persp) {
                const float pa = la * qa, pb = lb * qb, pc = lc * qc, q = pa + pb + pc;
                /* The pixel's w, screen-linear as PPSSPP's DrawTriangleSlice takes it. */
                if (slope) sel = tex_sel(st, dudx, dvdy, a->w * la + b->w * lb + c->w * lc);
                /* Projected: u and v over the interpolated q (PPSSPP's GetTextureCoordinatesProj). */
                const float d = st->tex_proj ? a->q * pa + b->q * pb + c->q * pc : q;
                fragment(st, x, y, col, (a->u * pa + b->u * pb + c->u * pc) / d,
                         (a->v * pa + b->v * pb + c->v * pc) / d, zf, fog, sel);
            } else if (st->tex_proj) {
                const float d = a->q * la + b->q * lb + c->q * lc;
                fragment(st, x, y, col, (a->u * la + b->u * lb + c->u * lc) / d,
                         (a->v * la + b->v * lb + c->v * lc) / d, zf, fog, sel);
            } else {
                fragment(st, x, y, col, a->u * la + b->u * lb + c->u * lc,
                         a->v * la + b->v * lb + c->v * lc, zf, fog, sel);
            }
        }
    }
}

/* Texture coordinate t of the way from a to b, perspective-correct when both
 * are transformed vertices, as in sw_tri. */
static float lerp_uv(float ua, float ub, const psp_vertex *a, const psp_vertex *b, float t) {
    if (a->w > 0 && b->w > 0 && a->w != b->w) {
        const float pa = (1.0f - t) / a->w, pb = t / b->w;
        return (ua * pa + ub * pb) / (pa + pb);
    }
    return ua + (ub - ua) * t;
}

/* Narrows [lo, hi) to the steps i at which p0 + d * i / steps can fall in
 * [0, size), with a step of slack; 0 if none can. A vertex projected far
 * away makes a line of billions of steps, nearly all off screen. */
static int line_span(double p0, int64_t d, int64_t steps, int size, double *lo, double *hi) {
    if (!d) return p0 >= 0 && p0 < size && *lo < *hi;
    double t0 = -p0 * (double)steps / (double)d, t1 = (size - p0) * (double)steps / (double)d;
    if (t0 > t1) { const double t = t0; t0 = t1; t1 = t; }
    if (t0 - 1 > *lo) *lo = t0 - 1;
    if (t1 + 1 < *hi) *hi = t1 + 1;
    return *lo < *hi;
}

/* A line, as PPSSPP's DrawLine draws it, in 12.4: max(|dx|, |dy|) / 16
 * whole steps from a, the end pixel left out, so a strip draws each joint once.
 * A line running left or up starts one subpixel back, so it covers the same
 * pixels as the line drawn the other way. Flat shading takes the second
 * vertex's colour. */
static void sw_line(const psp_vertex *a, const psp_vertex *b, const psp_draw_state *st) {
    if (a->behind || b->behind) return;
    /* 64-bit, as in edge(): a vertex projected far off screen overflows int. */
    int64_t dx = (int64_t)b->x - a->x, dy = (int64_t)b->y - a->y;
    const int64_t steps = (llabs(dx) > llabs(dy) ? llabs(dx) : llabs(dy)) / SUB;
    if (!steps) return;
    if (dx < 0 && dx >= -SUB) dx++;     /* PPSSPP: don't run past a short end */
    if (dy < 0 && dy >= -SUB) dy++;
    const double x0 = a->x > b->x ? a->x - 1.0 : a->x, y0 = a->y > b->y ? a->y - 1.0 : a->y;
    double lo = 0, hi = (double)steps;   /* only the steps that can land on screen */
    if (!line_span(x0, dx, steps, DRAW_MAX * SUB, &lo, &hi) || !line_span(y0, dy, steps, DRAW_MAX * SUB, &lo, &hi)) return;
    const int sel = tex_sel(st, (b->u - a->u) / (float)steps, (b->v - a->v) / (float)steps, b->w > 0 ? b->w : 1.0f);
    for (int64_t i = (int64_t)lo; (double)i < hi; i++) {
        const float t = (float)i / (float)steps;
        const float dq = st->tex_proj ? lerp_uv(a->q, b->q, a, b, t) : 1.0f;
        uint32_t col = b->rgba;
        if (st->gouraud) {
            col = 0;
            for (int s = 0; s < 32; s += 8)
                col |= (uint32_t)(((a->rgba >> s & 0xFF) * (uint64_t)(steps - i) +
                                   (b->rgba >> s & 0xFF) * (uint64_t)i) / (uint64_t)steps) << s;
        }
        fragment(st, (int)floor((x0 + (double)dx * (double)i / (double)steps) / SUB),
                 (int)floor((y0 + (double)dy * (double)i / (double)steps) / SUB),
                 col, lerp_uv(a->u, b->u, a, b, t) / dq, lerp_uv(a->v, b->v, a, b, t) / dq,
                 a->z + (b->z - a->z) * t, a->fog + (b->fog - a->fog) * t, sel);
    }
}

/* A sprite is the PSP's 2D primitive: two vertices giving opposite corners of
 * an axis-aligned rectangle, coloured by the second. As PPSSPP's
 * DrawRectangle, a pixel is drawn when its centre (16 * x + 8) lies within
 * the corners, the far one included, so whole-pixel sprites tile without
 * overlapping. Texture coordinates run linearly from one corner to the other,
 * so swapped corners mirror the image. */
static void sw_sprite(const psp_vertex *a, const psp_vertex *b, const psp_draw_state *st) {
    if (a->behind || b->behind) return;     /* not cut at the near plane: dropped whole, as PPSSPP's clipper does */
    psp_vertex pa, pb;
    if (st->tex_proj) {                     /* shortcut: projected per corner, then linear across */
        pa = *a; pb = *b;
        pa.u /= pa.q; pa.v /= pa.q; pb.u /= pb.q; pb.v /= pb.q;
        a = &pa; b = &pb;
    }
    const int X0 = a->x < b->x ? a->x : b->x, X1 = a->x > b->x ? a->x : b->x;
    const int Y0 = a->y < b->y ? a->y : b->y, Y1 = a->y > b->y ? a->y : b->y;
    if (X0 == X1 || Y0 == Y1) return;
    /* ceil, floor of (X - 8) / 16, within the scissor: fragment() drops the
     * rest anyway, and a corner just in front of the eye lands millions of pixels out. */
    int x0 = -px_floor(SUB / 2 - X0), x1 = px_floor(X1 - SUB / 2);
    int y0 = -px_floor(SUB / 2 - Y0), y1 = px_floor(Y1 - SUB / 2);
    if (x0 < st->sc_x0) x0 = st->sc_x0;
    if (x1 > st->sc_x1) x1 = st->sc_x1;
    if (y0 < st->sc_y0) y0 = st->sc_y0;
    if (y1 > st->sc_y1) y1 = st->sc_y1;
    const float du = (b->u - a->u) * SUB / (float)(b->x - a->x);
    const float dv = (b->v - a->v) * SUB / (float)(b->y - a->y);
    const int sel = tex_sel(st, du, dv, b->w > 0 ? b->w : 1.0f);
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            fragment(st, x, y, b->rgba, a->u + (float)(x * SUB + SUB / 2 - a->x) / SUB * du,
                     a->v + (float)(y * SUB + SUB / 2 - a->y) / SUB * dv, b->z, b->fog, sel);
}

static uint32_t lerp_rgba(uint32_t a, uint32_t b, float t) {
    uint32_t r = 0;
    for (int s = 0; s < 32; s += 8) {
        const float ca = (float)((a >> s) & 0xFF), cb = (float)((b >> s) & 0xFF);
        r |= (uint32_t)(int)(ca + (cb - ca) * t + 0.5f) << s;
    }
    return r;
}

/* Triangles with a vertex behind the eye, cut at the near plane (z >= -w in
 * clip space) the way the GE does, and the part in front drawn. Dropped whole,
 * a wall or floor beside a first-person camera left black blocks at the screen
 * edge. Attributes interpolate linearly in clip space, which is exact there. */
static void sw_clipped(int prim, const psp_vertex *v, int n, const psp_draw_state *st, int cull) {
    if (!st->xf) return;                    /* through mode has no "behind" */
    const int step = prim == PSP_PRIM_TRIANGLES ? 3 : 1;
    for (int i = 0; i + 2 < n; i += step) {
        const int k[3] = { prim == PSP_PRIM_TRIANGLE_FAN ? 0 : i, i + 1, i + 2 };
        psp_vertex out[4];
        int m = 0, ok = 1;
        for (int e = 0; e < 3; e++) {
            const psp_vertex *a = &v[k[e]], *b = &v[k[(e + 1) % 3]];
            const float da = a->clip[2] + a->clip[3], db = b->clip[2] + b->clip[3];
            if (da >= 0) { out[m] = *a; ok &= !a->behind; m++; }
            if ((da >= 0) != (db >= 0)) {
                const float t = da / (da - db);
                out[m] = *a;
                for (int r = 0; r < 4; r++) out[m].clip[r] = a->clip[r] + (b->clip[r] - a->clip[r]) * t;
                for (int r = 0; r < 3; r++) out[m].pos[r] = a->pos[r] + (b->pos[r] - a->pos[r]) * t;
                out[m].u = a->u + (b->u - a->u) * t;
                out[m].v = a->v + (b->v - a->v) * t;
                out[m].q = a->q + (b->q - a->q) * t;
                out[m].fog = a->fog + (b->fog - a->fog) * t;
                out[m].rgba = lerp_rgba(a->rgba, b->rgba, t);
                out[m].behind = !psp_project(st->xf, out[m].clip, &out[m]);
                ok &= !out[m].behind;
                m++;
            }
        }
        if (m < 3 || !ok) continue;
        if (!st->gouraud)                   /* flat: the original last vertex's colour */
            for (int j = 0; j < m; j++) out[j].rgba = v[k[2]].rgba;
        const int c = prim == PSP_PRIM_TRIANGLE_STRIP && (i & 1) ? -cull : cull;
        sw_tri(&out[0], &out[1], &out[2], st, c);
        if (m == 4) sw_tri(&out[0], &out[2], &out[3], st, c);
    }
}

static void sw_draw(int prim, const psp_vertex *v, int count, const psp_draw_state *st) {
    /* Through mode is culled too; clear mode never. Odd strip triangles wind
     * the other way, so their sense flips; fans and lists keep theirs. */
    const int cull = st->cull && !st->clear ? (st->cull_ccw ? 1 : -1) : 0;
    sw_buffers(st);
    if (prim >= PSP_PRIM_TRIANGLES && prim <= PSP_PRIM_TRIANGLE_FAN)
        for (int i = 0; i < count; i++)
            if (v[i].behind) { sw_clipped(prim, v, count, st, cull); return; }
    switch (prim) {
    case PSP_PRIM_SPRITES:
        for (int i = 0; i + 1 < count; i += 2) sw_sprite(&v[i], &v[i + 1], st);
        break;
    case PSP_PRIM_TRIANGLES:
        for (int i = 0; i + 2 < count; i += 3) sw_tri(&v[i], &v[i + 1], &v[i + 2], st, cull);
        break;
    case PSP_PRIM_TRIANGLE_STRIP:
        for (int i = 0; i + 2 < count; i++) sw_tri(&v[i], &v[i + 1], &v[i + 2], st, (i & 1) ? -cull : cull);
        break;
    case PSP_PRIM_TRIANGLE_FAN:
        for (int i = 1; i + 1 < count; i++) sw_tri(&v[0], &v[i], &v[i + 1], st, cull);
        break;
    case PSP_PRIM_POINTS:            /* one pixel, with the vertex's own colour */
        for (int i = 0; i < count; i++)
            if (!v[i].behind)
                fragment(st, px_floor(v[i].x), px_floor(v[i].y), v[i].rgba,
                         st->tex_proj ? v[i].u / v[i].q : v[i].u, st->tex_proj ? v[i].v / v[i].q : v[i].v, v[i].z,
                         v[i].fog, tex_sel(st, 0, 0, v[i].w > 0 ? v[i].w : 1.0f));
        break;
    case PSP_PRIM_LINES:
        for (int i = 0; i + 1 < count; i += 2) sw_line(&v[i], &v[i + 1], st);
        break;
    case PSP_PRIM_LINE_STRIP:
        for (int i = 0; i + 1 < count; i++) sw_line(&v[i], &v[i + 1], st);
        break;
    default:
        break;
    }
}

static void sw_noop(void) { }
static void sw_present(uint32_t addr, uint32_t stride, int fmt) { (void)addr; (void)stride; (void)fmt; }

/* The software backend draws into guest VRAM itself, so it needs neither
 * vram_access nor any work at present. */
const psp_render_backend psp_render_software = {
    "software", sw_init, sw_shutdown, sw_target, sw_draw, sw_noop, sw_present, NULL
};

/* ---- null backend -------------------------------------------------------- */

/* Draws nothing, and that is the point. During bring-up the question is
 * usually "did the game ask to draw" rather than "does it look right", and the
 * answer is clearer without pixels in the way. */

static int null_init(int w, int h) { (void)w; (void)h; return 0; }
static void null_target(uint32_t a, uint32_t s, int f) { (void)a; (void)s; (void)f; }
static void null_draw(int p, const psp_vertex *v, int n, const psp_draw_state *st) {
    (void)p; (void)v; (void)n; (void)st;
}
static void null_noop(void) { }
static void null_present(uint32_t a, uint32_t s, int f) { (void)a; (void)s; (void)f; }

const psp_render_backend psp_render_null = {
    "null", null_init, null_noop, null_target, null_draw, null_noop, null_present, NULL
};

/* ---- selection ----------------------------------------------------------- */

static const psp_render_backend *g_backend = &psp_render_software;

const psp_render_backend *psp_render_current(void) { return g_backend; }

void psp_render_use(const psp_render_backend *b) { g_backend = b ? b : &psp_render_software; }

void psp_render_vram_access(uint32_t addr, uint32_t size, int write) {
    if (g_backend->vram_access) g_backend->vram_access(addr, size, write);
}

void psp_render_video(uint32_t addr, uint32_t size) {
    if (g_backend->video) g_backend->video(addr, size);
}

int psp_render_select(const char *name) {
    static const psp_render_backend *const all[] = {
        &psp_render_software, &psp_render_null
    };
    if (!name) return -1;
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        if (strcmp(all[i]->name, name) == 0) { g_backend = all[i]; return 0; }
    }
    return -1;                       /* unknown: keep the current backend */
}
