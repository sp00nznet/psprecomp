/* psprecomp -- render backend interface. See docs/RENDERER.md.
 *
 * Display-list *interpretation* has one implementation (src/hle/ge.c);
 * *presentation* is pluggable. The split matters because the software
 * rasterizer is the oracle every other backend is checked against, and it has
 * to keep working on a machine with no GPU.
 *
 * Primitives arrive assembled -- vertex format decoding happens once, in the
 * interpreter, rather than being duplicated (and mis-duplicated) per backend.
 * Texel decoding is shared the same way: psp_tex_fetch() is the one place that
 * knows the texture formats, swizzling and CLUTs.
 */
#ifndef PSPRECOMP_RENDER_H
#define PSPRECOMP_RENDER_H

#include <stdint.h>

/* A vertex after format decoding: screen space, colour resolved, texture
 * coordinates in texels (through mode addresses texels directly). Colours
 * here and below are 0xAABBGGRR, the GE's own byte order. */
typedef struct {
    int      x, y;           /* 12.4 fixed point (1/16 pixel), as the GE
                                rasterizes: pixel = x / 16 */
    float    z;              /* depth, 0..65535 */
    uint32_t rgba;
    float    u, v;
    int      behind;         /* behind the eye (clip w <= 0): x, y and z are not
                                set. The software backend cuts triangles that use
                                one at the near plane, from `clip`. */
    float    w;              /* clip-space w of a transformed vertex, for
                                perspective-correct u and v; 0 in through mode */
    /* Transformed vertices only (zero in through mode): the position before
     * the transform and after it. With psp_draw_state.xf, a backend can draw
     * the primitive again through a different view -- what frame
     * interpolation does. */
    float    clip[4];        /* clip space: x, y, z, w */
    float    pos[3];         /* model space (after morphing and skinning), before WORLD */
    float    fog;            /* fog factor: 1 none, 0 all fog colour, from
                                (view z + FOG1) * FOG2; 1 unless fog is on */
    float    q;              /* texture projection (psp_draw_state.tex_proj): u and v
                                are divided by q at each pixel; 1 otherwise */
} psp_vertex;

/* The transform a transformed primitive went through. Matrices are in the
 * GE's order, column by column: world and view 4x3 (the last column is the
 * translation), projection 4x4. Clip space to screen: x * xscale / w + xpos,
 * minus the offset, and the same for y and z. The fog terms come along so a
 * primitive drawn through another view gets its fog again. */
typedef struct {
    float world[12], view[12], proj[16];
    float xscale, yscale, zscale;
    float xpos, ypos, zpos;
    float offx, offy;        /* OFFSETX/OFFSETY, in pixels */
    float fog_end, fog_slope;/* FOG1, FOG2: psp_vertex.fog = (view z + end) * slope */
} psp_xform;

/* Clip space to a screen position, as the GE rounds it (12.4). Returns 0
 * for a point behind the eye, leaving `out` alone. */
int psp_project(const psp_xform *xf, const float clip[4], psp_vertex *out);

/* A vertex's fog, (view z + FOG1) * FOG2, unclamped. An infinite or NaN FOG1
 * gives 0 or 1 for the whole draw and an infinite or NaN FOG2 a slope of
 * +-262144, so infinities never meet (PPSSPP's TransformUnit). */
float psp_fog(const psp_xform *xf, float view_z);

/* A position in 1/16 pixels to int, floored and held within +-2^29 (2^25
 * pixels): a vertex just in front of the eye projects billions of pixels
 * away, and a float out of int's range has no defined conversion. */
int psp_to_subpixel(float sixteenths);

/* GE primitive types, from the PRIM argument's type field. */
enum {
    PSP_PRIM_POINTS = 0,
    PSP_PRIM_LINES,
    PSP_PRIM_LINE_STRIP,
    PSP_PRIM_TRIANGLES,
    PSP_PRIM_TRIANGLE_STRIP,
    PSP_PRIM_TRIANGLE_FAN,
    PSP_PRIM_SPRITES
};

/* GE texture / CLUT formats (TPSM, CMODE). 0-3 are also the framebuffer and
 * display formats. */
enum {
    PSP_TPSM_565 = 0, PSP_TPSM_5551, PSP_TPSM_4444, PSP_TPSM_8888,
    PSP_TPSM_T4, PSP_TPSM_T8, PSP_TPSM_T16, PSP_TPSM_T32,
    PSP_TPSM_DXT1, PSP_TPSM_DXT3, PSP_TPSM_DXT5
};

/* Everything about the GE's state that changes what a primitive's pixels
 * become. Filled by the interpreter from the state commands; read by the
 * backend. Field comments name the command each comes from. */
typedef struct {
    int      clear;          /* CLEAR bit 0: write vertex colour, nothing else */
    int      clear_color;    /* CLEAR bit 8: ...to RGB */
    int      clear_alpha;    /* CLEAR bit 9: ...to alpha (stencil) */
    int      clear_depth;    /* CLEAR bit 10: ...to depth */
    int      gouraud;        /* SHADE */

    int      tex_enable;     /* TME */
    uint32_t tex_addr;       /* TBP0 + TBW0 high byte */
    int      tex_bw;         /* TBW0: buffer width, texels */
    int      tex_w, tex_h;   /* TSIZE0, as sizes not logs */
    int      tex_fmt;        /* TPSM */
    int      tex_swizzle;    /* TMODE bit 0 */
    int      tex_clamp_u, tex_clamp_v;   /* TWRAP */
    int      tex_min_linear; /* TFLT bit 0: minify bilinearly */
    int      tex_mag_linear; /* TFLT bit 8: magnify bilinearly */
    int      tex_mip_linear; /* TFLT bit 1: blend between two mip levels */
    int      tex_levels;     /* TMODE bits 16-18: the highest mip level; 0 unless TFLT bit 2 */
    uint32_t tex_mip_addr[8];/* TBP0-7 + TBW0-7 high byte, per level */
    int      tex_mip_bw[8], tex_mip_w[8], tex_mip_h[8];
    int      tex_level_mode; /* TEXLEVEL bits 0-1: 0 auto, 1 constant, 2 slope */
    int      tex_level_bias; /* TEXLEVEL bits 16-23, signed, in 1/16 levels */
    float    tex_lod_slope;  /* TEXLODSLOPE */
    int      tex_proj;       /* TMAP mode 1 (texture matrix), transformed: divide u and v by q */
    int      tex_func;       /* TFUNC bits 0-2 */
    int      tex_alpha;      /* TFUNC bit 8: texture alpha is used */
    int      tex_double;     /* TFUNC bit 16: colour doubling */
    uint32_t tex_env;        /* TEC, for the blend function */

    const uint8_t *clut;     /* bytes captured at the last CLOAD */
    int      clut_fmt;       /* CMODE bits 0-1 */
    int      clut_shift;     /* CMODE bits 2-6 */
    int      clut_mask;      /* CMODE bits 8-15 */
    int      clut_start;     /* CMODE bits 16-20, in units of 16 entries */
    int      clut_per_level; /* TMODE bit 8: a mipmapped CLUT4 texture's level l
                                reads 16 * l entries on (PPSSPP's useSharedClut) */
    int      clut_add;       /* that offset for the level being sampled (render.c) */
    uint32_t clut_cmode;     /* CMODE as written, all 24 bits */
    int      clut_load_bytes;/* bytes the last CLOAD with a nonzero size copied */
    int      clut_max_bytes; /* the most any CLOAD has copied; with the two above,
                                what a texture pack's CLUT hash covers */

    int      blend;          /* ABE */
    int      blend_src, blend_dst, blend_op;   /* ALPHA */
    uint32_t blend_sfix, blend_dfix;           /* SFIX, DFIX */

    int      atest;          /* ATE */
    int      atest_func, atest_ref, atest_mask; /* ATST */

    int      sc_x0, sc_y0, sc_x1, sc_y1;        /* SCISSOR1/2, inclusive; the far
                                                   corner also within REGION2 */

    int      cull;           /* BCE: back-face culling (not in clear mode) */
    int      cull_ccw;       /* CULL bit 0: keep triangles whose edge function
                                is >= 0 (0: <= 0); odd strip triangles flip */
    int      fog;            /* FGE: blend toward fog_color by psp_vertex.fog
                                (transformed primitives, not clear mode) */
    uint32_t fog_color;      /* FC */
    int      dither;         /* DTE: add dither_matrix[(y & 3) * 4 + (x & 3)]
                                to RGB before clamping */
    int8_t   dither_matrix[16];                 /* DITH0-3 */
    int      minz, maxz;     /* MINZ, MAXZ: transformed fragments outside are
                                dropped, clear mode too */
    int      ctest;          /* CTE: colour test, after fog (not clear mode) */
    int      ctest_func;     /* CTST: 0 never, 1 always, 2 equal, 3 not equal */
    uint32_t ctest_ref, ctest_mask;             /* CREF, CMSK: RGB, 24 bits */
    int      stest;          /* STE: stencil test on the framebuffer's alpha */
    int      stest_func;     /* STST: ref against the stencil, 0 never .. 7 >= */
    int      stest_ref, stest_mask;             /* STST: compared as (x & mask) */
    int      sop_fail, sop_zfail, sop_zpass;    /* SOP: 0 keep, 1 zero, 2 replace,
                                                   3 invert, 4 incr, 5 decr */
    int      logic;          /* LOE: logic op on RGB after blending */
    int      logic_op;       /* LOP: 0 clear .. 15 set (GL's order) */
    uint32_t write_mask;     /* PMSKC | PMSKA << 24: bits set are left as they were */

    int      ztest;          /* ZTE */
    int      zfunc;          /* ZTST: 0 never .. 7 greater-or-equal */
    int      zwrite;         /* !ZMSK */
    uint32_t zaddr;          /* ZBP/ZBW, in VRAM; 16 bits per pixel */
    int      zbw;            /* ZBW: width in pixels */

    /* The transform of a transformed primitive; NULL in through mode. Valid
     * for the call only: a backend that keeps it must copy it. */
    const psp_xform *xf;
    /* Where the primitive's vertices were read (IADDR's index list when
     * indexed): the same mesh drawn in two frames usually has the same one,
     * which lets a backend pair them up. Not part of `id`. */
    uint32_t vaddr;
    /* Changes whenever a state command ran since the last primitive, so two
     * primitives with the same id can share a batch and a cached pipeline. */
    uint32_t id;
} psp_draw_state;

typedef struct {
    const char *name;

    int  (*init)(int width, int height);
    void (*shutdown)(void);

    /* GE_FBP / GE_FBW: the framebuffer being drawn into. */
    void (*set_target)(uint32_t addr, uint32_t stride, int fmt);

    /* One assembled primitive. `count` vertices, already in screen space,
     * drawn with state `st`. Transformed primitives arrive whole, including
     * vertices behind the eye: clipping is the backend's (a GPU clips by
     * itself; the software backend cuts at the near plane). */
    void (*draw)(int prim, const psp_vertex *v, int count, const psp_draw_state *st);

    /* The interpreter ran out of commands (END, FINISH or the stall): a
     * natural point to flush batched work. */
    void (*finish)(void);

    /* sceDisplaySetFrameBuf: the buffer the PSP now shows. */
    void (*present)(uint32_t addr, uint32_t stride, int fmt);

    /* The CPU is about to read or write VRAM outside the GE: `size` bytes
     * at `addr`. A backend that keeps pixels elsewhere downloads before a
     * read, and before a write too when it needs VRAM current around it;
     * it uploads what was written later. May be NULL. */
    void (*vram_access)(uint32_t addr, uint32_t size, int write);

    /* The host decoded a video frame into `size` bytes at `addr` (RAM or
     * VRAM): textures read from there are a video's, which a backend may
     * filter differently or leave out of texture replacement. May be NULL. */
    void (*video)(uint32_t addr, uint32_t size);
} psp_render_backend;

/* Reports a CPU access to VRAM to the active backend (see vram_access), before
 * it happens. Guest accesses are reported by psp_read, psp_write,
 * psp_mem_read_block and psp_mem_write_block; host code that writes VRAM
 * through psp_mem_ptr calls this itself. */
void psp_render_vram_access(uint32_t addr, uint32_t size, int write);

/* Reports a decoded video frame to the active backend (see video). */
void psp_render_video(uint32_t addr, uint32_t size);

/* Select a backend by name ("software", "null", ...). Returns 0 on success,
 * -1 if the name is unknown, leaving the current backend in place. */
int psp_render_select(const char *name);

/* Makes `b` the active backend: one the host provides, such as a GPU
 * backend. NULL goes back to software. */
void psp_render_use(const psp_render_backend *b);

/* The active backend. Never NULL -- defaults to software. */
const psp_render_backend *psp_render_current(void);

/* Backends provided by the runtime. */
extern const psp_render_backend psp_render_software;
extern const psp_render_backend psp_render_null;

/* Pixels written by the active backend -- the proof of life during bring-up. */
uint64_t psp_render_pixels(void);
void     psp_render_reset_pixels(void);

/* One pixel in format 0-3 (565, 5551, 4444, 8888) as 0xAABBGGRR. The 16-bit
 * formats replicate their high bits into the low ones. */
uint32_t psp_color_expand(uint32_t px, int fmt);

/* The texel at integer coordinates (x, y), wrapped or clamped, as 0xAABBGGRR.
 * Anything undecodable returns opaque magenta and is counted. */
uint32_t psp_tex_fetch(const psp_draw_state *st, int x, int y);
/* The mip level and filter for a pixel (PPSSPP's CalculateSamplingParams):
 * from the texels per pixel along x (u) and y (v) in auto mode, from the
 * pixel's w and TEXLODSLOPE in slope mode, plus TEXLEVEL's bias. Returns 1 to
 * filter bilinearly; *level and *frac (1/16, toward level + 1) may be NULL. */
int psp_tex_select(const psp_draw_state *st, float dudx, float dvdy, float w, int *level, int *frac);
uint64_t psp_render_unsupported_texels(void);

#endif
