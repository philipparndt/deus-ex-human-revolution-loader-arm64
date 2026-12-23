// Direct3D 8 on Metal (d3d8_mtl.m): the part of d3d8.c that draws.
//
// d3d8.c keeps the Direct3D objects and state in guest terms; this side owns
// the Metal objects: the back buffer, textures, pipelines and the layer in the
// game's window.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Back buffer of w x h pixels, shown (scaled, aspect kept) in the window's view.
bool d3dm_init(uint32_t hwnd, uint32_t w, uint32_t h);
void d3dm_resize(uint32_t w, uint32_t h);

// Textures: NULL if the format is not handled yet. Faces: 6 for cube maps.
void *d3dm_texture_new(uint32_t d3dfmt, uint32_t w, uint32_t h, uint32_t levels, bool cube, bool render_target);
void d3dm_texture_upload(void *tex, uint32_t face, uint32_t level, uint32_t w, uint32_t h, const void *data, uint32_t pitch);
void d3dm_texture_free(void *tex);

// Shaders. Vertex shaders carry their vertex declaration; without code they
// are the fixed function pipeline with that declaration. d3dm_vs_fvf gives the
// (cached, never freed) fixed function "shader" of an FVF code.
void *d3dm_vs_new(const uint32_t *decl, const uint32_t *code);
void *d3dm_vs_fvf(uint32_t fvf);
void *d3dm_ps_new(const uint32_t *code);
void d3dm_shader_free(void *shader);

// Draw into this texture from now on (NULL: the back buffer).
void d3dm_set_target(void *tex, bool has_depth);

struct d3dm_draw {
    uint32_t prim, prim_count;    // D3DPRIMITIVETYPE, number of primitives
    uint32_t nverts;              // vertices in the range the draw uses
    void *vs, *ps;                // ps NULL: fixed function texture stages
    const uint8_t *stream[16];    // first vertex of the range, NULL: stream not set
    uint32_t stride[16];
    const void *indices;          // NULL: not indexed
    uint32_t index_size;          // 2 or 4
    uint32_t index_bias;          // subtracted from every index (index of the first vertex of the range)
    const uint32_t *rs;           // render states [256]
    const uint32_t (*tss)[32];    // texture stage states [8][32]
    const float (*transform)[16]; // transforms [512][16]
    const uint32_t *viewport;     // D3DVIEWPORT8
    const float (*vconst)[4];     // vertex shader constants [96]
    const float (*pconst)[4];     // pixel shader constants [8]
    void *tex[4];                 // d3dm textures of the stages (NULL: none)
};
// False: not drawn (the reason is logged once).
bool d3dm_draw(const struct d3dm_draw *d);

// Clear(flags: 1 target, 2 depth, 4 stencil) inside the viewport or the rects (x1, y1, x2, y2).
void d3dm_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil, const uint32_t *viewport, uint32_t nrects,
                const int32_t *rects);
void d3dm_present(void);
// Gamma ramp of the display (3 x 256 16 bit values: red, green, blue), applied when the back buffer is shown.
void d3dm_set_gamma(const uint16_t *ramp);
// Debugging: write what the current render target holds now to a PNG file.
void d3dm_snapshot(const char *path);
// Debugging: uid of a shader (the number in the DXH_D3D_SHADER_DUMP file names).
uint32_t d3dm_shader_uid(void *shader);
