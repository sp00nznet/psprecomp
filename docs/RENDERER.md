# Rendering

How the GE gets to a window, and why the backend is an interface rather than a
Vulkan file.

## The shape of the problem

The GE is not a function you call. User code builds a **display list** — 32-bit
words, each an 8-bit command and 24 bits of argument — and hands the GE a pointer
plus a stall address. The GE consumes commands up to the stall; the CPU moves
the stall forward as it writes more.

So `sceGu*`, the list-building library, is ordinary user code and gets
recompiled like anything else. Only list *execution* is ours. That execution has
two halves, and they are worth keeping apart:

| Half | What it does | Where it lives |
|---|---|---|
| **Interpretation** | Walk the list, follow JUMP/CALL/RET/END/FINISH, track state, assemble primitives | `src/hle/ge.c` — one implementation, always |
| **Presentation** | Turn assembled primitives into pixels | a *backend*, chosen at run time |

Everything upstream of a triangle is the same regardless of how the triangle is
drawn. Mixing the two produces a renderer that cannot be tested without a GPU
and cannot be diffed against a reference — which is the thing that matters most
during bring-up.

## Why a backend interface

Three reasons, in order of how much they cost to get wrong:

1. **The software path must survive.** It is the oracle. A GPU backend that
   disagrees with it is wrong, and you cannot establish that if the GPU backend
   is the only one. `tests/test_raster.c` asserts *where* pixels land using
   nothing but the software path, and that must keep working on a machine with
   no GPU at all — CI included.

2. **A wrong pixel is harder to debug than a missing one.** During bring-up the
   question is "did the game ask to draw this", not "does it look right". A
   backend boundary lets the answer be recorded (command counts, primitive
   counts, vertex counts) independently of whether anything was presented.

3. **Portability is the point of the project.** Vulkan is one answer. It should
   not be the only place the GE's semantics are written down.

## The interface

```c
typedef struct {
    const char *name;

    int  (*init)(int width, int height);
    void (*shutdown)(void);

    /* Framebuffer target changed (GE_FBP/GE_FBW). */
    void (*set_target)(uint32_t addr, uint32_t stride, int fmt);

    /* One assembled primitive, in screen space. Vertices carry a 12.4
     * position, colour and texture coordinates in texels, and for transformed
     * primitives their clip-space and model-space positions; `st` carries the
     * texture, CLUT, texture function, alpha test, blend, clear, scissor,
     * fog, dither, depth range and culling state, the transform (`st->xf`,
     * NULL in through mode) and a state id. */
    void (*draw)(int prim, const psp_vertex *v, int count, const psp_draw_state *st);

    /* The interpreter ran out of commands; a good point to flush batched work. */
    void (*finish)(void);

    /* sceDisplaySetFrameBuf: the buffer now shown. */
    void (*present)(uint32_t addr, uint32_t stride, int fmt);

    /* CPU access to VRAM outside the GE, before a read and after a write.
     * May be NULL. */
    void (*vram_access)(uint32_t addr, uint32_t size, int write);
} psp_render_backend;
```

`draw` takes *assembled* primitives rather than raw display-list words on
purpose. Vertex format decoding — the stride arithmetic, the component
alignment, through-mode vs transformed — is fiddly and is exactly the part that
must not be duplicated per backend. Get it wrong once, centrally, and every
backend is wrong the same way, which is at least diagnosable.

What a backend other than software relies on:

- **Whole primitives.** Transformed triangles arrive unclipped, vertices behind
  the eye included and flagged. The software backend cuts them at the near
  plane itself; a GPU clips in hardware. Sprites are never cut: one with a
  corner behind the eye is dropped whole, as PPSSPP's software clipper does
  (a vertex behind the eye has no screen position). Each vertex keeps its model-space
  position and `st->xf` the world, view and projection matrices, the
  viewport and the fog terms (FOG1, FOG2), so a primitive can be drawn again
  through another view, fog included (frame interpolation). `psp_project()` is
  the one place that rounds clip space to the GE's 12.4 screen position.
- **Pairing across frames.** `st->vaddr` is the address the primitive's
  vertices were read from (the index list's when indexed). The same mesh drawn
  in two frames usually has the same one, so a backend can pair primitives up.
  It is not part of the state id.
- **State id.** `st->id` changes whenever the draw state differs from the
  previous primitive's (a CLOAD always counts), so equal ids can share a batch
  and a cached pipeline. Matrices are not part of it.
- **VRAM coherence.** Guest reads and writes of VRAM through `psp_read*` and
  `psp_write*` reach `vram_access`; the GE's own accesses during a list do not.
  Host code that writes VRAM through `psp_mem_ptr` calls
  `psp_render_vram_access()` itself. Not yet covered: the interpreter reading a
  CLUT or texture from VRAM that a GPU backend has drawn into.
- **Installing one.** `psp_render_use(&backend)` makes a host's backend active;
  `psp_render_select(name)` picks a built-in one.

## Backends

| Backend | State | Notes |
|---|---|---|
| **software** | Working | The reference. Triangles, strips, fans, sprites, lines and points; perspective-correct texture coordinates for transformed vertices; textures (all formats including DXT, swizzle, CLUTs) through the shared `psp_tex_fetch()`; texture function, alpha test, fog, colour test, stencil test and operations (on the framebuffer's alpha), depth test, blend, dithering, logic ops, write masks, clear mode, scissor, drawing region, depth range, back-face culling, in the order of PPSSPP's software renderer; lighting, indexed drawing, vertex morphing and skinning in the interpreter; 12.4 subpixel positions with PPSSPP's sample points and edge rules. Tests assert pixel positions and colours. Not yet: see [Not yet built](#not-yet-built). No GPU, no dependencies, runs in CI. |
| **null** | Working | Counts primitives, draws nothing. What the bring-up host uses when the question is "did it ask to draw". |
| **sdl3-vulkan** | Not started | The intended presentation path. See below. |

## Not yet built

GE features neither the interpreter nor the software backend handles yet. Persona sends
none of them past its library's start-up, so they wait for a game that does; each needs
the same treatment as the rest: PPSSPP's rule, a `test_raster.c` case, and a comparison
with PPSSPP's output.

| Feature | Commands | Today |
|---|---|---|
| Bezier and spline patches | BEZIER 0x05, SPLINE 0x06, PSUB 0x36 | Counted, not drawn |
| Mip levels and per-pixel filter choice | TBP1-7, TBW1-7, TSIZE1-7, TFLT mip modes, TLEVEL 0xC8 | Level 0 only; one filter per primitive |
| Texture projection and environment mapping | TMAP 0xC0, TEXSHADELS 0xC1, TMS/TMATRIX 0x40-0x41 | UV mapping only |
| Bounding-box test | BBOX 0x07, BJUMP 0x09 | Never jumps: the enclosed draws always run |
| Signals and finish callbacks | SIGNAL 0x0E, `sceGeSetCallback` | Ignored |
| Fog with an infinite or NaN FOG1/FOG2 | FOG1 0xCD, FOG2 0xCE | PPSSPP special-cases these; plain arithmetic here |

The colour test, the stencil test and its operations, logic ops and the write masks
follow PPSSPP's rules and have `test_raster` cases (`test_pixel_ops`), as do block
transfers (TRXKICK, `test_block_transfer`: rows copied as if through a temporary, each
destination row reported to the backend as written; a row past the end of memory is
skipped and counted, where PPSSPP wraps it through VRAM's mirrors) and skinning
(`test_skinning`: up to eight bone matrices, after morphing, in plain float where the GE
rounds each product and sum to float24). No game that uses them has been compared with
PPSSPP's output yet.

Interface work still open for a GPU backend:

- **Batched draws**: one call per primitive today. `st->id` lets a backend batch by itself;
  a vertex-range call would save the copying.
- **GPU-drawn VRAM read by the interpreter**: a CLUT load or texture fetch from VRAM a GPU
  backend has drawn into is not reported to the backend before the read.

## The SDL3 + Vulkan backend, when it happens

Scope it deliberately, because the GE has a large state space and most of it
does not matter until a game is already drawing:

**First increment** — enough to see the software path's output in a window:
- SDL3 window + swapchain
- Upload the emulated framebuffer as a texture, blit, present

That is not really a GPU backend — it is a *presenter* for the software
rasterizer. It is worth doing first anyway, because it makes everything after it
visible, and because "the software renderer's output, on screen" is a milestone
with no ambiguity about whether it worked.

**Second increment** — geometry on the GPU:
- Vertex buffer per display list, one draw per primitive batch
- Through-mode only, matching what the software path already does
- Diff against the software path on the same list: same pixels, or the backend
  is wrong

**Third increment** — the parts that need real work:
- Texture cache keyed on the GE's texture state (address, format, size, CLUT)
- The transform pipeline, which needs the VFPU matrices to be correct first
- Blending, depth, scissor — each is a small addition once the above holds

## Validation

The software backend is checked against hand-built display lists in
`tests/test_raster.c` — synthetic, no game data, asserting pixel positions rather
than pixel counts. A backend that fills the whole screen and one that fills the
right rectangle both report a nonzero count; only one is correct.

Any GPU backend is checked against the software backend on the same list. That
is the same oracle arrangement the rest of the project uses (see
[ORACLE.md](ORACLE.md)): a reference you diff against, not a dependency you
link.

## Prior art

[sal063/PSP-recompilation-project](https://github.com/sal063/PSP-recompilation-project)
independently built an SDL3 + Vulkan GE backend, validated against PPSSPP's
software renderer. It demonstrates the approach is sound.

This design was written from the GE's documented behaviour and the shape of the
existing interpreter, not from reading that project's code: it incorporates GPL
code from PPSSPP in parts of its HLE. Their *result* is evidence the problem is
tractable; their *implementation* is not something this project borrows from.

PPSSPP's own source (GPLv2+) was read as a behaviour reference for the software
backend's exact rules: where a pixel samples and which edge owns it, how lines
and sprites cover pixels, and the per-pixel order of depth range, alpha test,
fog, depth test, blend and dither with their rounding. Those rules are written
fresh in `src/render.c` and `src/hle/ge.c`, credited where they apply; no
PPSSPP code is copied, linked or vendored, and the result is checked against
PPSSPP's output as an oracle (see [ORACLE.md](ORACLE.md)).
