# Metal renderer design (GL → Metal)

Goal: draw the game through Metal instead of Apple's OpenGL, behind
`DXH_METAL` (the default now; `DXH_METAL=0` draws with Apple's OpenGL). Why:

- **Stutter.** Apple's GL-on-Metal compiles every shader + render state
  combination at its first draw (~10 ms each) and keeps nothing between runs,
  so every session stutters through the same compiles. With our own Metal
  path, shaders are compiled when the game loads them (in the loading screen,
  in parallel), and Metal's on-disk cache makes later starts nearly free.
- **Control.** Pipeline caching, render pass batching, constant uploads and
  resource sync become ours to optimize.
- **Future.** Apple's OpenGL is deprecated; this removes the dependency.

## What the game uses (measured)

Detroit hub, a few minutes of play with `DXH_THUNK_STATS=10`:

| per frame (40–70 fps) | count |
|---|---|
| `glDrawElementsBaseVertex` | 700–1750 |
| instanced draws / `glDrawArrays` | 20–70 / 40–70 |
| `glProgramEnvParameter4fvARB` (one vec4 each) | 7k–16k |
| `glProgramLocalParameters4fvEXT` | 1.6k–3.3k |
| `glBindProgramARB` | 450–800 |
| `glBindTexture` | 750–1500 |
| `glVertexAttribPointer` | 1.2k–3.3k |
| `glBindFramebuffer` (render passes) | ~45 |
| framebuffer attachment changes | ~250 |
| `CGLLockContext` / `Unlock` | 6k–13k |
| `glProgramStringARB` (shader streaming) | ~140 per second |

About 80 of the 261 imported GL/CGL functions are called at all. The renderer
is the D3D9-style path Feral ported: ARB assembly programs converted from
`vs_3_0`/`ps_3_0` (4590 fragment, 105 vertex programs in Detroit), VBOs with
`glVertexAttribPointer`, FBOs with renderbuffers, DXT textures, plus a little
fixed-function for 2D (`glTexEnvf`, `glMatrixMode`/`glLoadMatrixf`,
`glVertexPointer`, `glAlphaFunc`). No GLSL, transform feedback or queries
were seen.

## Shaders (done: `src/host/mtl/arb2msl.c`)

ARB vertex/fragment programs (with the NV_*_program2/3 options the game uses)
are translated to MSL text. Validation with `tools/arb2msl/`:

- `compile_test.m`: all 4695 programs translate and compile (Metal, M1 Max).
  Uncached ~45 ms compile + ~20 ms pipeline per program; from Metal's cache
  ~0.1 ms.
- `render_test.m`: each program rendered with Apple's GL and with Metal from
  identical random constants, varyings and textures; pixels compared. Edge
  cases matched to Apple's GL (POW = exp2(y·log2 x) with 0 for x = 0, NaN for
  x < 0; LG2 without abs; RSQ with abs). Vertex programs: 104/105 match (1
  untestable by the harness).

Layout conventions (see `arb2msl.h`): the vertex function flips clip y and maps
z to [0, 1], so render targets keep GL's row order (row 0 = bottom). Textures
are uploaded unchanged, `fragment.position` and `DDY` need no fix-up, the front
face winding is inverted, and the image is flipped once when presented.

Still to add in the translator: alpha test (`glAlphaFunc`) and fog as a
generated fragment epilogue (function constants), and a fixed-function
"program" for the 2D draws.

## Architecture

New module `src/host/mgl/` implements the ~80 used entry points on Metal. With
the Metal renderer on (default) the GL thunks call `mgl_*` instead of the system GL; everything
else (guest, CGL context creation API) stays the same.

**State.** One GL state struct per context: bound programs and their env/local
parameter arrays, texture units, vertex attribute pointers and divisors, VBO /
IBO bindings, blend / depth / stencil / cull / color mask / scissor / viewport /
polygon offset / alpha test, FBO bindings. GL calls only update this struct
(cheap), Metal work happens at draws.

**Draws.** At a draw the current state is turned into:
- a pipeline: key = (vertex program, fragment program, vertex layout,
  attachment formats, blend, color mask, alpha test, sample count), cached in a
  hash map; pipelines are created from already-compiled functions.
- depth-stencil state and sampler states: small caches by key.
- constants: the used ranges of env/local parameters are copied into a
  per-frame ring buffer (`setVertexBuffer:offset:` / `setFragmentBuffer:offset:`).
  15k single-vec4 env updates per frame then cost a memcpy, not a GL call.

**Render passes.** The FBO binding plus its attachments define a pass. A pass
starts lazily at the first draw or clear after a binding change; `glClear` at
the start of a pass becomes a load action, later clears a full-screen quad.
Passes end on FBO change, blit, readback, mipmap generation or present.

**Buffers.** VBOs/IBOs are MTLBuffers in shared memory. Zero-copy where
possible: `newBufferWithBytesNoCopy` over page-aligned guest memory, so
`glMapBuffer` returns a guest pointer without the current shadow copies.
`glBufferData` (orphaning) gives the buffer new storage if the GPU may still
read the old one; client-side arrays go through the ring buffer.

**Textures.** MTLTextures, BC1–3 (DXT) natively, luminance/alpha formats via
texture swizzles, `GL_TEXTURE_COMPARE_MODE` → comparison samplers. Renderbuffers
are textures too.

**Shader compilation** (`mgl_shaders.m`). `glProgramStringARB` only hashes the
text; translation and the Metal compile run in the background, several
programs per library (batches are about 4x cheaper per shader). A draw whose
shader, specialized function or pipeline is not ready is skipped (pop-in
instead of a stall; `DXH_METAL_WAIT=1` waits). The cache directory
(`DXH_METAL_CACHE`, default `~/Library/Caches/dxhost/mgl`) keeps:

- the batch sources and an index, so later runs compile the very same text,
  which Metal answers from its own (shared, size-limited) cache;
- `programs`: every program text seen, and `pipelines`: every pipeline key
  (by program text hashes). At start a background warm-up translates all
  recorded programs and loads their batches, then the render thread builds the
  recorded pipelines a few per frame, so areas seen before draw at once;
- `<batch>.metallib`, built by `make metal-precompile` (`dxhost
  --metal-precompile [dump dirs]`) with the offline Metal compiler: these load
  without compiling and do not depend on Metal's cache. Without the toolchain
  the command still compiles everything once into Metal's cache.

Menu bot run with a cold Metal cache: 301k draws skipped waiting for programs
on the first run; after `make metal-precompile` (4668 programs, 292 metallibs,
about 90 s on an M1 Max) 46.

**Present.** `CGLFlushDrawable` blits the default framebuffer (flipped,
scaled: the render scale / HUD logic of `gl_scale.c` moves here) to a
CAMetalLayer drawable in the game window and commits the frame.

**Sync.** `glFinish`, `APPLE_fence`, `glReadPixels` wait for the relevant
command buffer. CGL locks become no-ops (single encoder thread).
`glFlush` commits the context's open command buffer without waiting (GL's
guarantee that flushed commands complete, and the precondition for other
contexts of the share group to see the changes).

**Stall watchdog** (`src/host/stall.c`, `DXH_STALL=<s>`, default 5, 0 = off):
a 160x90 thumbnail of the presented image is compared a few times per second;
when it stays the same for the threshold while frames are presented (a frozen
picture: the game renders, its simulation waits), the log gets a `stall:`
report: the renderer's state, every guest thread's host call and guest frames,
and 2 s of host calls of all guest threads aggregated by guest call stack
(what WinMain polls). `kill -INFO <pid>` (Ctrl-T in the terminal) logs the
same report on demand.

## Milestones

1. **Done:** shader translator and test tools.
2. **Main menu in Metal:** context + present, textures, buffers, state,
   draws with translated shaders, 2D fixed-function, alpha test.
3. **Detroit renders correctly:** FBO passes and post-processing, shadow
   maps, instancing, blits, readbacks, mipmaps. Compare screenshots against
   the GL path (autoplay harness `shot`) and use Metal frame capture.
4. **No stutter:** async compile + binary archive, then performance work
   (constant ring, pipeline cache, fewer pass breaks).
5. **Parity and default:** render scale, HUD, movies, remaining edge cases;
   switch the default once it is stable.

Risks: GL semantics the tests do not cover (exact clear/blit/sRGB behaviour,
undefined behaviour the game relies on), CPU/GPU sync bugs with zero-copy
buffers, and the long tail of state combinations. The GL path stays as the
reference throughout.
