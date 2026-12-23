// Direct3D 8 shader byte code (vs 1.0/1.1, ps 1.0-1.3): reading it, listing
// it and translating it to Metal Shading Language. No Metal or guest access in
// here, so it can be tested on its own.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Number of tokens including the end token; 0 if there is no end in `max`.
uint32_t d3d8_shader_length(const uint32_t *code, uint32_t max);
// Assembler listing (malloc'ed).
char *d3d8_shader_disasm(const uint32_t *code);

// Vertex declaration (CreateVertexShader) or FVF code as a list of elements.
enum { VDT_FLOAT1, VDT_FLOAT2, VDT_FLOAT3, VDT_FLOAT4, VDT_D3DCOLOR, VDT_UBYTE4, VDT_SHORT2, VDT_SHORT4 };
struct d3d8_velem {
    uint8_t stream, reg, type;
    uint16_t offset;
};
struct d3d8_vdecl {
    int n;
    struct d3d8_velem e[17];
    uint16_t stream_size[16]; // bytes of a vertex the elements cover, 0: stream not used
    bool pretransformed;      // FVF with XYZRHW
    int nconst;               // constants set by the declaration
    struct { uint32_t reg; float v[4]; } consts[32];
};
// Fixed function meaning of the registers of a declaration without a function.
enum { VREG_POSITION = 0, VREG_BLENDWEIGHT, VREG_BLENDINDICES, VREG_NORMAL, VREG_PSIZE, VREG_DIFFUSE, VREG_SPECULAR,
       VREG_TEXCOORD0 };
uint32_t d3d8_vdecl_length(const uint32_t *decl, uint32_t max);
bool d3d8_vdecl_parse(const uint32_t *decl, struct d3d8_vdecl *out);
void d3d8_vdecl_from_fvf(uint32_t fvf, struct d3d8_vdecl *out);
char *d3d8_vdecl_describe(const struct d3d8_vdecl *d); // one line (malloc'ed)

// Translation. The result is the body of a function (malloc'ed MSL text) that
// d3d8_mtl.m puts into its frame; NULL with a message in err if the shader
// uses something that is not handled.
//
// Vertex shaders: reads `in.v<N>` (float4), `u.c[N]` and writes the locals
// oPos, oD0, oD1, oT0..oT7, oFog, oPts. *inputs: bit N set if v<N> is read.
char *d3d8_vs_to_msl(const uint32_t *code, uint32_t *inputs, char *err, size_t errlen);
// Pixel shaders: reads `in.d0`, `in.d1`, `in.t0`..`in.t3`, `u.c[N]`, the
// bump mapping values `u.bem[N]` (matrix), `u.lum[N]` (xy: scale, offset) and
// the projection divisor `u.proj[N]`; samples through the macros
// TEX<N>(float4 coordinates), which depend on the texture type; leaves the
// color in r0. *stages: bit N set if texture N is sampled.
char *d3d8_ps_to_msl(const uint32_t *code, uint32_t *stages, char *err, size_t errlen);
