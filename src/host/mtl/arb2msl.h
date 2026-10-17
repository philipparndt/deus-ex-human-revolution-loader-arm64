// ARB_vertex_program / ARB_fragment_program (with the NV_*_program2/3 options
// HR's D3D9-converted shaders use) to Metal Shading Language.
//
// The generated code keeps GL's memory layout: the vertex function flips clip
// space y and maps z from [-1, 1] to [0, 1], so render targets end up with row
// 0 at the bottom like in GL, textures need no flipping, and fragment.position
// and derivatives match GL without adjustment (the host inverts the front face
// winding and flips only when presenting).
//
// Bindings:
//   vertex:   [[attribute(n)]] = vertex.attrib[n], buffer(20) = program.local,
//             buffer(21) = program.env
//   fragment: buffer(0) = program.local, buffer(1) = program.env,
//             buffer(2) = float4 { alpha test reference, 0, 0, 0 },
//             texture(n) / sampler(n) = texture[n]
//   function constant 0 (int): alpha test function (GL_NEVER..GL_ALWAYS - 0x200;
//             7 = always passes)
//   varyings: [[user(tN)]] = texcoord[N], [[user(c0)]] / [[user(c1)]] = colors;
//             a vertex function always outputs all ten
#pragma once

#include <stdbool.h>
#include <stdint.h>

enum arb_tex_kind { ARB_TEX_NONE, ARB_TEX_2D, ARB_TEX_CUBE, ARB_TEX_SHADOW2D, ARB_TEX_3D };

struct arb_info {
    bool vertex;                // ARBvp1.0 (else ARBfp1.0)
    uint8_t tex[16];            // enum arb_tex_kind per texture unit (fragment)
    uint32_t attribs;           // vertex.attrib[n] read (vertex)
    uint32_t varyings_in;       // bit n = texcoord[n], bit 8/9 = color primary/secondary (fragment)
    int locals;                 // highest program.local index used + 1
    int envs;                   // highest program.env index used + 1
};

// Returns malloc'd MSL source, or NULL with a message in err.
char *arb2msl(const char *src, int len, struct arb_info *info, char *err, int errlen);
