// Direct3D 8 on Metal.
//
// All draws go into an off-screen back buffer of the size the game asked for
// (or into a render target texture); Present scales the back buffer into the
// window's CAMetalLayer (aspect kept).
//
// Vertices: the used range of every stream is copied into per-frame memory and
// read through a vertex descriptor made from the vertex declaration (or FVF
// code); attribute N is input register vN. Registers without data read
// defaults from a constant buffer.
//
// Shaders: vertex and pixel shader byte code is translated to MSL
// (d3d8_shader.c) and compiled at its first draw. The fixed function pipeline
// is one vertex function (transform only, no lighting yet) and one fragment
// function that evaluates up to 4 texture stages from uniforms. Both kinds
// share the data between the stages (two colors, four coordinate sets), so
// they can be mixed.
//
// DXH_WIN_SHOT=<dir>: every DXH_WIN_SHOT_SECS (default 5) seconds the back
// buffer is written to <dir>/frame-<n>.png.
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "d3d8_mtl.h"
#include "d3d8_shader.h"

#include "../log.h"
#include "../mainq.h"

#include <string.h>
#include <time.h>

void *win_hwnd_view(uint32_t hwnd);
bool win_hwnd_host_size(uint32_t hwnd, int *w, int *h);

enum { BUF_UNIFORMS = 16, BUF_DEFAULTS = 17 }; // vertex buffer indices after the 16 streams

@interface D3DShader : NSObject {
  @public
    struct d3d8_vdecl decl; // vertex shaders
    uint32_t uid;
    bool pixel, fixed, broken;
    uint32_t inputs; // vertex: v registers read
    uint32_t stages; // pixel: textures sampled
}
@property(strong) NSString *body;
@property(strong) id<MTLFunction> func;                                         // vertex
@property(strong) NSMutableDictionary<NSNumber *, id<MTLFunction>> *variants; // pixel: by texture types
@end
@implementation D3DShader
@end

static id<MTLDevice> mdev;
static id<MTLCommandQueue> queue;
static CAMetalLayer *layer;
static id<MTLTexture> back;
static uint32_t back_w, back_h, win;
static id<MTLTexture> target, target_depth; // what the open pass draws into
static uint32_t target_w, target_h;
static bool target_has_depth;
static NSMutableDictionary<NSNumber *, id<MTLTexture>> *depth_textures; // by size
static double scale = 1.0;
static id<MTLCommandBuffer> cmd;
static id<MTLRenderCommandEncoder> enc;
static id<MTLFunction> ff_vs, ff_fs, clear_vs, clear_fs;
static id<MTLRenderPipelineState> blit_pipe;
static NSMutableDictionary<NSData *, id> *pipes; // NSNull: could not be made
static NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *clear_pipes;
static NSMutableDictionary<NSData *, id<MTLDepthStencilState>> *ds_states;
static NSMutableDictionary<NSNumber *, id<MTLSamplerState>> *samplers;
static NSMutableDictionary<NSNumber *, D3DShader *> *fvf_shaders;
static id<MTLSamplerState> blit_sampler;
static id<MTLTexture> gamma_tex;
static id<MTLTexture> dummy; // opaque black: what a stage without a texture reads
static id<MTLBuffer> defaults;
static uint32_t next_uid = 1;

static void warn_once(bool *done, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void warn_once(bool *done, const char *fmt, ...) {
    if (*done) return;
    *done = true;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    LOGI("d3d8: %s", buf);
}

// --- shaders ----------------------------------------------------------------------------------------------
// In front of every function: the data between the stages and helpers.
static NSString *const common_src = @R"(
#include <metal_stdlib>
using namespace metal;

struct V2F {
    float4 pos [[position]];
    float4 d0 [[user(d0)]];
    float4 d1 [[user(d1)]];
    float4 t0 [[user(t0)]];
    float4 t1 [[user(t1)]];
    float4 t2 [[user(t2)]];
    float4 t3 [[user(t3)]];
    float fog [[user(fog)]];
    float psize [[point_size]];
};
struct FIn {
    float4 pos [[position]];
    float4 d0 [[user(d0)]];
    float4 d1 [[user(d1)]];
    float4 t0 [[user(t0)]];
    float4 t1 [[user(t1)]];
    float4 t2 [[user(t2)]];
    float4 t3 [[user(t3)]];
    float fog [[user(fog)]];
};
// Fixed function state
struct U {
    float4x4 mvp;
    float4 px;      // pretransformed: 2/width, 2/height of the target; else zw: 1/width, 1/height of the viewport
    float4 tfactor;
    float4 fmisc;   // x: alpha reference
    int4 cop[4];    // color: operation, argument 1, argument 2, texture coordinate set
    int4 aop[4];    // alpha: operation, argument 1, argument 2, texture bound
    int4 misc;      // x: vertices are pretransformed, y: alpha function (0: no alpha test)
};
struct VSU {
    float4 c[96];
    float4 px;      // zw: 1/width, 1/height of the viewport
};
struct PSU {
    float4 c[8];
    float4 bem[4];  // bump environment matrix of the stage: 00, 01, 10, 11
    float4 lum[4];  // x: luminance scale, y: offset
    int4 proj;      // divide the coordinates of the stage by this component (3, 4), 0: no
    int4 misc;      // y: alpha function (0: no alpha test)
    float4 fmisc;   // x: alpha reference
};

static inline bool d3d_alpha_fails(int func, float a, float ref) {
    switch (func) {
    case 1: return true;
    case 2: return !(a < ref);
    case 3: return !(a == ref);
    case 4: return !(a <= ref);
    case 5: return !(a > ref);
    case 6: return !(a != ref);
    case 7: return !(a >= ref);
    }
    return false;
}
static inline float4 d3d_proj(float4 c, int p) {
    if (p == 4) return c / c.w;
    if (p == 3) return c / c.z;
    return c;
}
static inline float4 d3d_lit(float4 s) {
    float p = clamp(s.w, -127.9961, 127.9961);
    return float4(1.0, max(s.x, 0.0), s.x > 0.0 ? pow(max(s.y, 0.0), p) : 0.0, 1.0);
}
static inline float4 d3d_expp(float w) {
    return float4(exp2(floor(w)), w - floor(w), exp2(w), 1.0);
}
)";

static NSString *const fixed_src = @R"(
struct FFIn {
    float4 pos [[attribute(0)]];
    float4 color [[attribute(5)]];
    float4 spec [[attribute(6)]];
    float4 uv0 [[attribute(7)]];
    float4 uv1 [[attribute(8)]];
    float4 uv2 [[attribute(9)]];
    float4 uv3 [[attribute(10)]];
};

// Direct3D 8 puts pixel centres on whole coordinates, Metal on halves: everything moves by half a pixel.
vertex V2F ff_vs(FFIn in [[stage_in]], constant U &u [[buffer(16)]]) {
    V2F o;
    if (u.misc.x != 0) {
        float w = in.pos.w > 0.0 ? 1.0 / in.pos.w : 1.0;
        float2 ndc = float2((in.pos.x + 0.5) * u.px.x - 1.0, 1.0 - (in.pos.y + 0.5) * u.px.y);
        o.pos = float4(ndc * w, in.pos.z * w, w);
    } else {
        o.pos = u.mvp * float4(in.pos.xyz, 1.0);
        o.pos.xy += float2(u.px.z, -u.px.w) * o.pos.w;
    }
    o.d0 = in.color;
    o.d1 = in.spec;
    o.t0 = in.uv0;
    o.t1 = in.uv1;
    o.t2 = in.uv2;
    o.t3 = in.uv3;
    o.fog = 1.0;
    o.psize = 1.0;
    return o;
}

static float4 ff_arg(int a, float4 cur, float4 tex, float4 dif, float4 spec, float4 tf) {
    float4 v = cur;
    switch (a & 15) {
    case 0: v = dif; break;
    case 1: v = cur; break;
    case 2: v = tex; break;
    case 3: v = tf; break;
    case 4: v = spec; break;
    }
    if ((a & 16) != 0) v = 1.0 - v;
    if ((a & 32) != 0) v = v.aaaa;
    return v;
}
static float4 ff_op(int op, float4 a, float4 b, float4 cur, float4 tex, float4 dif, float4 tf) {
    switch (op) {
    case 2: return a;
    case 3: return b;
    case 4: return a * b;
    case 5: return a * b * 2.0;
    case 6: return a * b * 4.0;
    case 7: return a + b;
    case 8: return a + b - 0.5;
    case 9: return (a + b - 0.5) * 2.0;
    case 10: return a - b;
    case 11: return a + b - a * b;
    case 12: return mix(b, a, dif.a);
    case 13: return mix(b, a, tex.a);
    case 14: return mix(b, a, tf.a);
    case 15: return a + b * (1.0 - tex.a);
    case 16: return mix(b, a, cur.a);
    }
    return a;
}

fragment float4 ff_fs(FIn in [[stage_in]], constant U &u [[buffer(0)]],
                      texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
                      texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]],
                      sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]],
                      sampler s2 [[sampler(2)]], sampler s3 [[sampler(3)]]) {
    float4 tc[4] = {in.t0, in.t1, in.t2, in.t3};
    float4 tex[4];
    tex[0] = t0.sample(s0, tc[u.cop[0].w & 3].xy);
    tex[1] = t1.sample(s1, tc[u.cop[1].w & 3].xy);
    tex[2] = t2.sample(s2, tc[u.cop[2].w & 3].xy);
    tex[3] = t3.sample(s3, tc[u.cop[3].w & 3].xy);
    float4 cur = in.d0;
    for (int i = 0; i < 4; i++) {
        int4 c = u.cop[i], a = u.aop[i];
        if (c.x <= 1) break;
        float4 rgb = ff_op(c.x, ff_arg(c.y, cur, tex[i], in.d0, in.d1, u.tfactor),
                           ff_arg(c.z, cur, tex[i], in.d0, in.d1, u.tfactor), cur, tex[i], in.d0, u.tfactor);
        float4 al = cur;
        if (a.x > 1)
            al = ff_op(a.x, ff_arg(a.y, cur, tex[i], in.d0, in.d1, u.tfactor),
                       ff_arg(a.z, cur, tex[i], in.d0, in.d1, u.tfactor), cur, tex[i], in.d0, u.tfactor);
        cur = saturate(float4(rgb.rgb, al.a));
    }
    if (u.misc.y != 0 && d3d_alpha_fails(u.misc.y, cur.a, u.fmisc.x)) discard_fragment();
    return cur;
}

struct CU {
    float4 color;
    float4 z;
};
vertex float4 clear_vs(uint vid [[vertex_id]], constant CU &u [[buffer(0)]]) {
    float2 p = float2((vid << 1) & 2, vid & 2);
    return float4(p * 2.0 - 1.0, u.z.x, 1.0);
}
fragment float4 clear_fs(constant CU &u [[buffer(0)]]) { return u.color; }

struct B {
    float4 pos [[position]];
    float2 uv;
};
vertex B blit_vs(uint vid [[vertex_id]]) {
    float2 p = float2((vid << 1) & 2, vid & 2);
    B o;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = float2(p.x, 1.0 - p.y);
    return o;
}
// The gamma ramp is a 256 x 1 texture: each channel is looked up on its own.
fragment float4 blit_fs(B in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],
                        texture2d<float> ramp [[texture(1)]]) {
    float3 c = saturate(t.sample(s, in.uv).rgb);
    uint3 i = uint3(c * 255.0 + 0.5);
    return float4(ramp.read(uint2(i.r, 0)).r, ramp.read(uint2(i.g, 0)).g, ramp.read(uint2(i.b, 0)).b, 1.0);
}
)";

struct uniforms {
    float mvp[16];
    float px[4], tfactor[4], fmisc[4];
    int32_t cop[4][4], aop[4][4];
    int32_t misc[4];
};
struct vs_uniforms {
    float c[96][4];
    float px[4];
};
struct ps_uniforms {
    float c[8][4], bem[4][4], lum[4][4];
    int32_t proj[4], misc[4];
    float fmisc[4];
};

static id<MTLFunction> compile(NSString *src, NSString *name, const char *what) {
    NSError *err = nil;
    id<MTLLibrary> lib = [mdev newLibraryWithSource:[common_src stringByAppendingString:src] options:nil error:&err];
    if (!lib) {
        LOGE("d3d8: %s does not compile: %s\n%s", what, err.localizedDescription.UTF8String, src.UTF8String);
        return nil;
    }
    return [lib newFunctionWithName:name];
}

// DXH_D3D_SHADER_DUMP=<dir>: the MSL text of every translated shader goes to <dir>/<uid>.metal
static void dump_msl(D3DShader *s, NSString *src) {
    const char *dir = getenv("DXH_D3D_SHADER_DUMP");
    if (!dir) return;
    [src writeToFile:[NSString stringWithFormat:@"%s/%s%u.metal", dir, s->pixel ? "ps" : "vs", s->uid]
          atomically:NO
            encoding:NSUTF8StringEncoding
               error:nil];
}

static id<MTLFunction> vertex_function(D3DShader *s) {
    if (s.func || s->broken) return s.func;
    NSMutableString *src = [NSMutableString stringWithString:@"struct VIn {\n"];
    for (int i = 0; i < 16; i++)
        if (s->inputs >> i & 1) [src appendFormat:@"    float4 v%d [[attribute(%d)]];\n", i, i];
    if (!s->inputs) [src appendString:@"    float4 v0 [[attribute(0)]];\n"];
    [src appendString:@"};\nvertex V2F vs_main(VIn in [[stage_in]], constant VSU &u [[buffer(16)]]) {\n"
                       "    float4 r0 = float4(0.0), r1 = r0, r2 = r0, r3 = r0, r4 = r0, r5 = r0, r6 = r0, r7 = r0, r8 = r0, "
                       "r9 = r0, r10 = r0, r11 = r0;\n"
                       "    int a0 = 0;\n"
                       "    float4 oPos = float4(0.0, 0.0, 0.0, 1.0), oD0 = float4(1.0), oD1 = float4(0.0), oFog = float4(1.0), "
                       "oPts = float4(1.0);\n"
                       "    float4 oT0 = float4(0.0, 0.0, 0.0, 1.0), oT1 = oT0, oT2 = oT0, oT3 = oT0, oT4 = oT0, oT5 = oT0, "
                       "oT6 = oT0, oT7 = oT0;\n"];
    [src appendString:s.body];
    [src appendString:@"    V2F o;\n"
                       "    o.pos = oPos;\n"
                       "    o.pos.xy += float2(u.px.z, -u.px.w) * o.pos.w;\n" // pixel centres, see ff_vs
                       "    o.d0 = saturate(oD0);\n    o.d1 = saturate(oD1);\n"
                       "    o.t0 = oT0;\n    o.t1 = oT1;\n    o.t2 = oT2;\n    o.t3 = oT3;\n"
                       "    o.fog = oFog.x;\n    o.psize = oPts.x;\n    return o;\n}\n"];
    dump_msl(s, src);
    char what[64];
    snprintf(what, sizeof what, "vertex shader %u", s->uid);
    s.func = compile(src, @"vs_main", what);
    if (!s.func) s->broken = true;
    return s.func;
}

// types: 2 bits per stage (0: 2D, 1: cube, 2: 3D)
static id<MTLFunction> pixel_function(D3DShader *s, uint32_t types) {
    if (s->broken) return nil;
    id<MTLFunction> f = s.variants[@(types)];
    if (f) return f;
    NSMutableString *src = [NSMutableString string];
    NSMutableString *params = [NSMutableString string];
    for (int i = 0; i < 4; i++) {
        uint32_t ty = types >> (2 * i) & 3;
        [src appendFormat:@"#define TEX%d(c) tx%d.sample(sm%d, (c).%s)\n", i, i, i, ty ? "xyz" : "xy"];
        [params appendFormat:@", %s<float> tx%d [[texture(%d)]], sampler sm%d [[sampler(%d)]]",
                             ty == 1 ? "texturecube" : ty == 2 ? "texture3d" : "texture2d", i, i, i, i];
    }
    [src appendFormat:@"fragment float4 ps_main(FIn in [[stage_in]], constant PSU &u [[buffer(0)]]%@) {\n", params];
    [src appendString:@"    float4 r0 = float4(0.0), r1 = r0, t0 = r0, t1 = r0, t2 = r0, t3 = r0;\n"
                       "    float4 v0 = in.d0, v1 = in.d1;\n"];
    for (int i = 0; i < 8; i++) [src appendFormat:@"    float4 c%d = clamp(u.c[%d], -1.0, 1.0);\n", i, i];
    [src appendString:s.body];
    // Debugging: DXH_D3D_PS_RETURN="<uid>=<MSL expression>;..." replaces the result of pixel shaders
    // (to look at a texture or an intermediate value, e.g. "52=t2").
    const char *dbg = getenv("DXH_D3D_PS_RETURN");
    for (const char *p = dbg; p && *p;) {
        const char *end = strchr(p, ';');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        if (eq && (uint32_t)atoi(p) == s->uid)
            [src appendFormat:@"    r0 = float4(%.*s);\n", (int)(len - (size_t)(eq + 1 - p)), eq + 1];
        p = end ? end + 1 : p + len;
    }
    [src appendString:@"    r0 = saturate(r0);\n"
                       "    if (u.misc.y != 0 && d3d_alpha_fails(u.misc.y, r0.a, u.fmisc.x)) discard_fragment();\n"
                       "    return r0;\n}\n"];
    if (!s.variants.count) dump_msl(s, src);
    char what[64];
    snprintf(what, sizeof what, "pixel shader %u (texture types %#x)", s->uid, types);
    f = compile(src, @"ps_main", what);
    if (!f) {
        s->broken = true;
        return nil;
    }
    s.variants[@(types)] = f;
    return f;
}

void *d3dm_vs_new(const uint32_t *decl, const uint32_t *code) {
    @autoreleasepool {
        D3DShader *s = [D3DShader new];
        s->uid = next_uid++;
        if (!d3d8_vdecl_parse(decl, &s->decl)) {
            LOGE("d3d8: vertex shader %u: declaration not understood", s->uid);
            s->broken = true;
        }
        if (s->decl.nconst) LOGI("d3d8: vertex shader %u: constants in the declaration are ignored", s->uid);
        if (!code) {
            s->fixed = true;
            s->inputs = 1 << 0 | 1 << 5 | 1 << 6 | 15 << 7;
        } else {
            char err[128] = "";
            char *body = d3d8_vs_to_msl(code, &s->inputs, err, sizeof err);
            if (body) s.body = [NSString stringWithUTF8String:body];
            else {
                char *list = d3d8_shader_disasm(code);
                LOGE("d3d8: vertex shader %u not translated: %s\n%s", s->uid, err, list);
                free(list);
                s->broken = true;
            }
            free(body);
        }
        return (void *)CFBridgingRetain(s);
    }
}

void *d3dm_vs_fvf(uint32_t fvf) {
    @autoreleasepool {
        if (!fvf_shaders) fvf_shaders = [NSMutableDictionary new];
        D3DShader *s = fvf_shaders[@(fvf)];
        if (!s) {
            s = [D3DShader new];
            s->uid = next_uid++;
            s->fixed = true;
            s->inputs = 1 << 0 | 1 << 5 | 1 << 6 | 15 << 7;
            d3d8_vdecl_from_fvf(fvf, &s->decl);
            fvf_shaders[@(fvf)] = s;
        }
        return (__bridge void *)s;
    }
}

void *d3dm_ps_new(const uint32_t *code) {
    @autoreleasepool {
        D3DShader *s = [D3DShader new];
        s->uid = next_uid++;
        s->pixel = true;
        s.variants = [NSMutableDictionary new];
        char err[128] = "";
        char *body = d3d8_ps_to_msl(code, &s->stages, err, sizeof err);
        if (body) s.body = [NSString stringWithUTF8String:body];
        else {
            char *list = d3d8_shader_disasm(code);
            LOGE("d3d8: pixel shader %u not translated: %s\n%s", s->uid, err, list);
            free(list);
            s->broken = true;
        }
        free(body);
        return (void *)CFBridgingRetain(s);
    }
}

void d3dm_shader_free(void *s) {
    if (s) CFRelease(s);
}

// --- per-frame vertex memory ------------------------------------------------------------------------------
#define CHUNK (4u << 20)
static NSMutableArray<id<MTLBuffer>> *free_chunks, *frame_chunks;
static id<MTLBuffer> chunk;
static size_t chunk_off;

static void *frame_alloc(size_t n, id<MTLBuffer> *buf, size_t *off) {
    n = (n + 15) & ~(size_t)15;
    if (n > CHUNK) { // a buffer of its own, released with the frame
        *buf = [mdev newBufferWithLength:n options:MTLResourceStorageModeShared];
        *off = 0;
        return (*buf).contents;
    }
    if (!chunk || chunk_off + n > CHUNK) {
        @synchronized(free_chunks) {
            chunk = free_chunks.lastObject;
            if (chunk) [free_chunks removeLastObject];
        }
        if (!chunk) chunk = [mdev newBufferWithLength:CHUNK options:MTLResourceStorageModeShared];
        [frame_chunks addObject:chunk];
        chunk_off = 0;
    }
    *buf = chunk;
    *off = chunk_off;
    chunk_off += n;
    return (uint8_t *)chunk.contents + *off;
}

// --- set-up -----------------------------------------------------------------------------------------------
static void end_pass(void) {
    if (enc) [enc endEncoding];
    enc = nil;
}

static id<MTLTexture> depth_for(uint32_t w, uint32_t h) {
    NSNumber *key = @((uint64_t)w << 32 | h);
    id<MTLTexture> t = depth_textures[key];
    if (t) return t;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                   width:w
                                                                                  height:h
                                                                               mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    t = [mdev newTextureWithDescriptor:td];
    depth_textures[key] = t;
    return t;
}

static void set_target(id<MTLTexture> t, bool has_depth) {
    if (t == target && has_depth == target_has_depth) return;
    end_pass();
    target = t;
    target_w = (uint32_t)t.width, target_h = (uint32_t)t.height;
    target_depth = depth_for(target_w, target_h);
    target_has_depth = has_depth;
}

void d3dm_set_target(void *tex, bool has_depth) {
    if (!mdev) return;
    @autoreleasepool {
        set_target(tex ? (__bridge id<MTLTexture>)tex : back, has_depth);
    }
}

static void make_back_buffer(uint32_t w, uint32_t h) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:w
                                                                                  height:h
                                                                               mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared; // read back for screenshots
    back = [mdev newTextureWithDescriptor:td];
    back_w = w, back_h = h;
    // Start black instead of with whatever the memory holds.
    uint32_t *zero = calloc((size_t)w * h, 4);
    [back replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:zero bytesPerRow:w * 4];
    free(zero);
    target = nil;
    set_target(back, true);
}

bool d3dm_init(uint32_t hwnd, uint32_t w, uint32_t h) {
    @autoreleasepool {
        if (mdev) {
            d3dm_resize(w, h);
            return true;
        }
        mdev = MTLCreateSystemDefaultDevice();
        if (!mdev) {
            LOGE("d3d8: no Metal device");
            return false;
        }
        queue = [mdev newCommandQueue];
        ff_vs = compile(fixed_src, @"ff_vs", "fixed function shaders");
        ff_fs = compile(fixed_src, @"ff_fs", "fixed function shaders");
        clear_vs = compile(fixed_src, @"clear_vs", "fixed function shaders");
        clear_fs = compile(fixed_src, @"clear_fs", "fixed function shaders");
        if (!ff_vs || !ff_fs || !clear_vs || !clear_fs) fatal("d3d8: the built-in shaders do not compile");
        NSError *err = nil;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = compile(fixed_src, @"blit_vs", "blit");
        pd.fragmentFunction = compile(fixed_src, @"blit_fs", "blit");
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        blit_pipe = [mdev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!blit_pipe) fatal("d3d8: blit pipeline: %s", err.localizedDescription.UTF8String);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        blit_sampler = [mdev newSamplerStateWithDescriptor:sd];
        pipes = [NSMutableDictionary new];
        clear_pipes = [NSMutableDictionary new];
        ds_states = [NSMutableDictionary new];
        samplers = [NSMutableDictionary new];
        depth_textures = [NSMutableDictionary new];
        if (!fvf_shaders) fvf_shaders = [NSMutableDictionary new];
        free_chunks = [NSMutableArray new];
        frame_chunks = [NSMutableArray new];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:1
                                                                                      height:1
                                                                                   mipmapped:NO];
        dummy = [mdev newTextureWithDescriptor:td];
        uint32_t black = 0xff000000;
        [dummy replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&black bytesPerRow:4];
        // Values of vertex registers without data: (0, 0, 0, 1), white (diffuse), zero (specular).
        static const float def[12] = {0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0};
        defaults = [mdev newBufferWithBytes:def length:sizeof def options:MTLResourceStorageModeShared];
        make_back_buffer(w, h);
        win = hwnd;
        mainq_run(^{
            NSView *v = (__bridge NSView *)win_hwnd_view(hwnd);
            if (!v) return;
            layer = [CAMetalLayer layer];
            layer.device = mdev;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = YES;
            layer.opaque = YES;
            layer.displaySyncEnabled = NO; // Present paces the frames itself
            scale = v.window ? v.window.backingScaleFactor : 1.0;
            layer.contentsScale = scale;
            v.layer = layer;
            v.wantsLayer = YES;
        });
        if (!layer) LOGE("d3d8: window %#x has no view, nothing will be shown", hwnd);
        LOGI("d3d8: Metal device \"%s\", back buffer %ux%u, window scale %g", mdev.name.UTF8String, w, h, scale);
        return true;
    }
}

void d3dm_resize(uint32_t w, uint32_t h) {
    @autoreleasepool {
        if (!mdev || (w == back_w && h == back_h)) return;
        end_pass();
        make_back_buffer(w, h);
        LOGI("d3d8: back buffer now %ux%u", w, h);
    }
}

static id<MTLRenderCommandEncoder> encoder(void) {
    if (enc) return enc;
    if (!cmd) cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = target;
    p.colorAttachments[0].loadAction = MTLLoadActionLoad;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.depthAttachment.texture = target_depth;
    p.depthAttachment.loadAction = MTLLoadActionLoad;
    p.depthAttachment.storeAction = MTLStoreActionStore;
    p.stencilAttachment.texture = target_depth;
    p.stencilAttachment.loadAction = MTLLoadActionLoad;
    p.stencilAttachment.storeAction = MTLStoreActionStore;
    enc = [cmd renderCommandEncoderWithDescriptor:p];
    return enc;
}

// --- textures ---------------------------------------------------------------------------------------------
enum { F_A8R8G8B8 = 21, F_X8R8G8B8 = 22, F_R5G6B5 = 23, F_X1R5G5B5 = 24, F_A1R5G5B5 = 25, F_A4R4G4B4 = 26, F_A8 = 28,
       F_L8 = 50, F_A8L8 = 51, F_V8U8 = 60, F_Q8W8V8U8 = 63, F_DXT1 = 0x31545844, F_DXT2 = 0x32545844,
       F_DXT3 = 0x33545844, F_DXT4 = 0x34545844, F_DXT5 = 0x35545844 };

void *d3dm_texture_new(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, bool cube, bool render_target) {
    @autoreleasepool {
        if (!mdev) return NULL;
        MTLPixelFormat pf;
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                                                     MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
        switch (fmt) {
        case F_A8R8G8B8: pf = MTLPixelFormatBGRA8Unorm; break;
        case F_X8R8G8B8: pf = MTLPixelFormatBGRA8Unorm, sw.alpha = MTLTextureSwizzleOne; break;
        case F_R5G6B5: pf = MTLPixelFormatB5G6R5Unorm; break;
        case F_A1R5G5B5: pf = MTLPixelFormatBGR5A1Unorm; break;
        case F_X1R5G5B5: pf = MTLPixelFormatBGR5A1Unorm, sw.alpha = MTLTextureSwizzleOne; break;
        case F_A4R4G4B4: // Metal's 4444 format has red in the low bits
            pf = MTLPixelFormatABGR4Unorm, sw.red = MTLTextureSwizzleBlue, sw.blue = MTLTextureSwizzleRed;
            break;
        case F_A8: pf = MTLPixelFormatA8Unorm; break;
        case F_L8:
            pf = MTLPixelFormatR8Unorm;
            sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
            break;
        case F_A8L8:
            pf = MTLPixelFormatRG8Unorm;
            sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen);
            break;
        case F_V8U8: // signed u, v; the other channels read 1
            pf = MTLPixelFormatRG8Snorm;
            sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne, MTLTextureSwizzleOne);
            break;
        case F_Q8W8V8U8: pf = MTLPixelFormatRGBA8Snorm; break;
        case F_DXT1: pf = MTLPixelFormatBC1_RGBA; break;
        case F_DXT2: case F_DXT3: pf = MTLPixelFormatBC2_RGBA; break;
        case F_DXT4: case F_DXT5: pf = MTLPixelFormatBC3_RGBA; break;
        default: return NULL;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = cube ? MTLTextureTypeCube : MTLTextureType2D;
        td.pixelFormat = pf;
        td.width = w ? w : 1;
        td.height = h ? h : 1;
        td.mipmapLevelCount = levels ? levels : 1;
        td.usage = MTLTextureUsageShaderRead;
        if (render_target) td.usage |= MTLTextureUsageRenderTarget; // drawn into as BGRA: no swizzle
        else td.swizzle = sw;
        id<MTLTexture> t = [mdev newTextureWithDescriptor:td];
        return t ? (void *)CFBridgingRetain(t) : NULL;
    }
}

void d3dm_texture_upload(void *tex, uint32_t face, uint32_t level, uint32_t w, uint32_t h, const void *data, uint32_t pitch) {
    @autoreleasepool {
        id<MTLTexture> t = (__bridge id<MTLTexture>)tex;
        if (level >= t.mipmapLevelCount) return;
        [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level slice:face withBytes:data bytesPerRow:pitch bytesPerImage:0];
    }
}

void d3dm_texture_free(void *tex) {
    if (!tex) return;
    @autoreleasepool {
        if ((__bridge id<MTLTexture>)tex == target) set_target(back, true);
        CFRelease(tex);
    }
}

// --- state objects ----------------------------------------------------------------------------------------
static MTLBlendFactor blend_factor(uint32_t b, bool dst) {
    switch (b) {
    case 1: return MTLBlendFactorZero;
    case 2: return MTLBlendFactorOne;
    case 3: return MTLBlendFactorSourceColor;
    case 4: return MTLBlendFactorOneMinusSourceColor;
    case 5: return MTLBlendFactorSourceAlpha;
    case 6: return MTLBlendFactorOneMinusSourceAlpha;
    case 7: return MTLBlendFactorDestinationAlpha;
    case 8: return MTLBlendFactorOneMinusDestinationAlpha;
    case 9: return MTLBlendFactorDestinationColor;
    case 10: return MTLBlendFactorOneMinusDestinationColor;
    case 11: return MTLBlendFactorSourceAlphaSaturated;
    case 12: return dst ? MTLBlendFactorOneMinusSourceAlpha : MTLBlendFactorSourceAlpha;
    case 13: return dst ? MTLBlendFactorSourceAlpha : MTLBlendFactorOneMinusSourceAlpha;
    }
    return dst ? MTLBlendFactorZero : MTLBlendFactorOne;
}
static MTLColorWriteMask write_mask(uint32_t d3d) {
    return (d3d & 1 ? MTLColorWriteMaskRed : 0) | (d3d & 2 ? MTLColorWriteMaskGreen : 0) |
           (d3d & 4 ? MTLColorWriteMaskBlue : 0) | (d3d & 8 ? MTLColorWriteMaskAlpha : 0);
}

struct pipe_key {
    uint32_t vs, ps, types, blend;
    uint16_t stride[16];
};

// The pipeline of a draw: functions, vertex layout, blending. nil: cannot be drawn.
static id<MTLRenderPipelineState> pipeline(const struct d3dm_draw *d, D3DShader *vs, D3DShader *ps, uint32_t types) {
    const uint32_t *rs = d->rs;
    bool blend = rs[27] != 0;
    uint32_t src = blend ? rs[19] & 15 : 2, dst = blend ? rs[20] & 15 : 1, mask = rs[168] & 15;
    if (src == 12 || src == 13) dst = src; // "both" factors set the destination too
    struct pipe_key k;
    memset(&k, 0, sizeof k);
    k.vs = vs->uid, k.ps = ps ? ps->uid : 0, k.types = types, k.blend = src | dst << 4 | mask << 8;
    for (int s = 0; s < 16; s++)
        if (vs->decl.stream_size[s]) k.stride[s] = (uint16_t)d->stride[s];
    NSData *key = [NSData dataWithBytes:&k length:sizeof k];
    id p = pipes[key];
    if (p) return p == NSNull.null ? nil : p;

    id<MTLFunction> vf = vs->fixed ? ff_vs : vertex_function(vs), ff = ps ? pixel_function(ps, types) : ff_fs;
    if (!vf || !ff) {
        pipes[key] = NSNull.null;
        return nil;
    }
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    bool use_defaults = false, bad = false;
    for (uint32_t reg = 0; reg < 16; reg++) {
        if (!(vs->inputs >> reg & 1)) continue;
        const struct d3d8_velem *e = NULL;
        for (int i = 0; i < vs->decl.n; i++)
            if (vs->decl.e[i].reg == reg) e = &vs->decl.e[i];
        MTLVertexAttributeDescriptor *a = vd.attributes[reg];
        if (!e) {
            a.format = MTLVertexFormatFloat4;
            a.offset = vs->fixed && reg == VREG_DIFFUSE ? 16 : vs->fixed && reg == VREG_SPECULAR ? 32 : 0;
            a.bufferIndex = BUF_DEFAULTS;
            use_defaults = true;
            continue;
        }
        static const MTLVertexFormat formats[8] = {MTLVertexFormatFloat, MTLVertexFormatFloat2, MTLVertexFormatFloat3,
                                                   MTLVertexFormatFloat4, MTLVertexFormatUChar4Normalized_BGRA};
        if (e->type > VDT_D3DCOLOR) {
            LOGE("d3d8: vertex element type %u (v%u) is not handled yet", e->type, reg);
            bad = true;
            break;
        }
        a.format = formats[e->type];
        a.offset = e->offset;
        a.bufferIndex = e->stream;
        vd.layouts[e->stream].stride = d->stride[e->stream];
    }
    if (use_defaults) {
        vd.layouts[BUF_DEFAULTS].stride = 16;
        vd.layouts[BUF_DEFAULTS].stepFunction = MTLVertexStepFunctionConstant;
        vd.layouts[BUF_DEFAULTS].stepRate = 0;
    }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vf;
    pd.fragmentFunction = ff;
    pd.vertexDescriptor = vd;
    MTLRenderPipelineColorAttachmentDescriptor *c = pd.colorAttachments[0];
    c.pixelFormat = MTLPixelFormatBGRA8Unorm;
    c.writeMask = write_mask(mask);
    c.blendingEnabled = !(src == 2 && dst == 1);
    c.sourceRGBBlendFactor = c.sourceAlphaBlendFactor = blend_factor(src, false);
    c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = blend_factor(dst, true);
    pd.depthAttachmentPixelFormat = pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    NSError *err = nil;
    id<MTLRenderPipelineState> ps_ = bad ? nil : [mdev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!ps_ && !bad)
        LOGE("d3d8: no pipeline for vertex shader %u, pixel shader %u: %s", k.vs, k.ps, err.localizedDescription.UTF8String);
    pipes[key] = ps_ ? (id)ps_ : NSNull.null;
    return ps_;
}

static MTLCompareFunction compare(uint32_t f) {
    switch (f) {
    case 1: return MTLCompareFunctionNever;
    case 2: return MTLCompareFunctionLess;
    case 3: return MTLCompareFunctionEqual;
    case 4: return MTLCompareFunctionLessEqual;
    case 5: return MTLCompareFunctionGreater;
    case 6: return MTLCompareFunctionNotEqual;
    case 7: return MTLCompareFunctionGreaterEqual;
    }
    return MTLCompareFunctionAlways;
}
static MTLStencilOperation stencil_op(uint32_t op) {
    switch (op) {
    case 2: return MTLStencilOperationZero;
    case 3: return MTLStencilOperationReplace;
    case 4: return MTLStencilOperationIncrementClamp;
    case 5: return MTLStencilOperationDecrementClamp;
    case 6: return MTLStencilOperationInvert;
    case 7: return MTLStencilOperationIncrementWrap;
    case 8: return MTLStencilOperationDecrementWrap;
    }
    return MTLStencilOperationKeep;
}
struct ds_key {
    uint8_t zfunc, zwrite, stencil, sfunc, sfail, szfail, spass, pad;
    uint32_t rmask, wmask;
};
static id<MTLDepthStencilState> depth_state_for(const struct ds_key *k) {
    NSData *key = [NSData dataWithBytes:k length:sizeof *k];
    id<MTLDepthStencilState> s = ds_states[key];
    if (s) return s;
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = compare(k->zfunc);
    d.depthWriteEnabled = k->zwrite;
    if (k->stencil) {
        MTLStencilDescriptor *st = [MTLStencilDescriptor new];
        st.stencilCompareFunction = compare(k->sfunc);
        st.stencilFailureOperation = stencil_op(k->sfail);
        st.depthFailureOperation = stencil_op(k->szfail);
        st.depthStencilPassOperation = stencil_op(k->spass);
        st.readMask = k->rmask;
        st.writeMask = k->wmask;
        d.frontFaceStencil = d.backFaceStencil = st;
    }
    s = [mdev newDepthStencilStateWithDescriptor:d];
    ds_states[key] = s;
    return s;
}
// Render states: 7 ZENABLE, 14 ZWRITEENABLE, 23 ZFUNC, 52 STENCILENABLE, 53 FAIL, 54 ZFAIL, 55 PASS, 56 FUNC,
// 57 REF, 58 MASK, 59 WRITEMASK
static id<MTLDepthStencilState> depth_state(const uint32_t *rs) {
    struct ds_key k;
    memset(&k, 0, sizeof k);
    bool z = rs[7] != 0 && target_has_depth;
    k.zfunc = z ? (uint8_t)rs[23] : 8, k.zwrite = z && rs[14];
    if (rs[52] && target_has_depth) {
        k.stencil = 1, k.sfunc = (uint8_t)rs[56], k.sfail = (uint8_t)rs[53], k.szfail = (uint8_t)rs[54];
        k.spass = (uint8_t)rs[55], k.rmask = rs[58] & 255, k.wmask = rs[59] & 255;
    }
    return depth_state_for(&k);
}

static MTLSamplerAddressMode address(uint32_t a) {
    switch (a) {
    case 2: return MTLSamplerAddressModeMirrorRepeat;
    case 3: return MTLSamplerAddressModeClampToEdge;
    case 4: return MTLSamplerAddressModeClampToBorderColor;
    case 5: return MTLSamplerAddressModeMirrorClampToEdge;
    }
    return MTLSamplerAddressModeRepeat;
}
// Texture stage states: 13 ADDRESSU, 14 ADDRESSV, 16 MAGFILTER, 17 MINFILTER, 18 MIPFILTER, 25 ADDRESSW
static id<MTLSamplerState> sampler(const uint32_t *tss) {
    uint32_t u = tss[13] & 7, v = tss[14] & 7, w = tss[25] & 7, mag = tss[16] & 3, min = tss[17] & 3, mip = tss[18] & 3;
    NSNumber *key = @(u | v << 3 | mag << 6 | min << 8 | mip << 10 | w << 12);
    id<MTLSamplerState> s = samplers[key];
    if (s) return s;
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.sAddressMode = address(u);
    d.tAddressMode = address(v);
    d.rAddressMode = address(w);
    d.magFilter = mag >= 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.minFilter = min >= 2 ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.mipFilter = mip == 0 ? MTLSamplerMipFilterNotMipmapped : mip == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    if (min == 3) d.maxAnisotropy = 8;
    s = [mdev newSamplerStateWithDescriptor:d];
    samplers[key] = s;
    return s;
}

// --- draw -------------------------------------------------------------------------------------------------
// a = a * b (row vector convention: a is applied first)
static void mat_mul(float *out, const float *a, const float *b) {
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
    memcpy(out, r, sizeof r);
}

static MTLScissorRect clamp_scissor(int64_t x1, int64_t y1, int64_t x2, int64_t y2) {
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > target_w) x2 = target_w;
    if (y2 > target_h) y2 = target_h;
    if (x2 < x1) x2 = x1;
    if (y2 < y1) y2 = y1;
    return (MTLScissorRect){(NSUInteger)x1, (NSUInteger)y1, (NSUInteger)(x2 - x1), (NSUInteger)(y2 - y1)};
}

static float as_float(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// Render states: 8 FILLMODE, 15 ALPHATESTENABLE, 19 SRCBLEND, 20 DESTBLEND, 22 CULLMODE, 24 ALPHAREF, 25 ALPHAFUNC,
// 27 ALPHABLENDENABLE, 28 FOGENABLE, 47 ZBIAS, 60 TEXTUREFACTOR, 137 LIGHTING, 168 COLORWRITEENABLE.
// Transforms: 2 view, 3 projection, 256 world.
bool d3dm_draw(const struct d3dm_draw *d) {
    static bool w_stream, w_prim, w_light, w_fog, w_stages, w_transform;
    if (!mdev || !d->nverts || !d->prim_count || !d->vs) return false;
    @autoreleasepool {
        D3DShader *vs = (__bridge D3DShader *)d->vs, *ps = d->ps ? (__bridge D3DShader *)d->ps : nil;
        if (vs->broken || (ps && ps->broken)) return false;
        uint32_t n = d->prim_count, nidx;
        MTLPrimitiveType pt;
        bool fan = false;
        switch (d->prim) {
        case 1: pt = MTLPrimitiveTypePoint, nidx = n; break;
        case 2: pt = MTLPrimitiveTypeLine, nidx = 2 * n; break;
        case 3: pt = MTLPrimitiveTypeLineStrip, nidx = n + 1; break;
        case 4: pt = MTLPrimitiveTypeTriangle, nidx = 3 * n; break;
        case 5: pt = MTLPrimitiveTypeTriangleStrip, nidx = n + 2; break;
        case 6: pt = MTLPrimitiveTypeTriangle, nidx = n + 2, fan = true; break;
        default:
            warn_once(&w_prim, "primitive type %u: not drawn", d->prim);
            return false;
        }
        if (!d->indices && nidx > d->nverts) return false;
        for (int s = 0; s < 16; s++)
            if (vs->decl.stream_size[s] && (!d->stream[s] || d->stride[s] < vs->decl.stream_size[s])) {
                warn_once(&w_stream, "stream %d: the declaration needs %u bytes per vertex, the stream has %u: not drawn", s,
                          vs->decl.stream_size[s], d->stream[s] ? d->stride[s] : 0);
                return false;
            }
        const uint32_t *rs = d->rs;
        // Textures and their types (the pixel shader variant depends on them).
        id<MTLTexture> tex[4];
        uint32_t types = 0;
        for (int s = 0; s < 4; s++) {
            tex[s] = d->tex[s] ? (__bridge id<MTLTexture>)d->tex[s] : dummy;
            if (tex[s] == target) tex[s] = dummy; // a texture cannot be read while it is drawn into
            uint32_t ty = tex[s].textureType == MTLTextureTypeCube ? 1 : tex[s].textureType == MTLTextureType3D ? 2 : 0;
            if (!ps && ty) tex[s] = dummy, ty = 0; // the fixed function fragment shader knows 2D textures only
            types |= ty << (2 * s);
        }
        id<MTLRenderPipelineState> pipe = pipeline(d, vs, ps, types);
        if (!pipe) return false;

        id<MTLRenderCommandEncoder> e = encoder();
        for (int s = 0; s < 16; s++) {
            if (!vs->decl.stream_size[s]) continue;
            id<MTLBuffer> vbuf;
            size_t voff, len = (size_t)d->nverts * d->stride[s];
            memcpy(frame_alloc(len, &vbuf, &voff), d->stream[s], len);
            [e setVertexBuffer:vbuf offset:voff atIndex:(NSUInteger)s];
        }
        [e setVertexBuffer:defaults offset:0 atIndex:BUF_DEFAULTS];
        // Indices: rebased to the copied range; a fan becomes a triangle list.
        id<MTLBuffer> ibuf = nil;
        size_t ioff = 0;
        uint32_t count = nidx;
        if (d->indices || fan) {
            count = fan ? 3 * n : nidx;
            uint32_t *out = frame_alloc((size_t)count * 4, &ibuf, &ioff);
#define IDX(i) (d->indices ? (d->index_size == 4 ? ((const uint32_t *)d->indices)[i] : ((const uint16_t *)d->indices)[i]) - d->index_bias : (i))
            if (fan) {
                for (uint32_t i = 0; i < n; i++) out[3 * i] = IDX(0), out[3 * i + 1] = IDX(i + 1), out[3 * i + 2] = IDX(i + 2);
            } else {
                for (uint32_t i = 0; i < nidx; i++) out[i] = IDX(i);
            }
#undef IDX
            for (uint32_t i = 0; i < count; i++)
                if (out[i] >= d->nverts) out[i] = 0; // never read past the copied vertices
        }

        const uint32_t *vp = d->viewport;
        bool pre = vs->decl.pretransformed;
        float inv_w = 1.0f / (float)(vp[2] ? vp[2] : 1), inv_h = 1.0f / (float)(vp[3] ? vp[3] : 1);
        int alpha_func = rs[15] && rs[25] != 8 ? (int)rs[25] : 0;
        float alpha_ref = (float)(rs[24] & 255) / 255.0f;
        if (vs->fixed || !ps) {
            struct uniforms u;
            memset(&u, 0, sizeof u);
            if (pre) {
                u.px[0] = 2.0f / (float)target_w, u.px[1] = 2.0f / (float)target_h;
            } else {
                mat_mul(u.mvp, d->transform[256], d->transform[2]);
                mat_mul(u.mvp, u.mvp, d->transform[3]);
                u.px[2] = inv_w, u.px[3] = inv_h;
            }
            uint32_t tf = rs[60];
            u.tfactor[0] = (float)(tf >> 16 & 255) / 255.0f, u.tfactor[1] = (float)(tf >> 8 & 255) / 255.0f;
            u.tfactor[2] = (float)(tf & 255) / 255.0f, u.tfactor[3] = (float)(tf >> 24) / 255.0f;
            u.fmisc[0] = alpha_ref;
            u.misc[0] = pre;
            u.misc[1] = alpha_func;
            for (int s = 0; s < 4; s++) {
                const uint32_t *t = d->tss[s];
                // Texture stage states: 1 COLOROP, 2 COLORARG1, 3 COLORARG2, 4 ALPHAOP, 5 ALPHAARG1, 6 ALPHAARG2,
                // 11 TEXCOORDINDEX, 24 TEXTURETRANSFORMFLAGS
                u.cop[s][0] = (int32_t)t[1], u.cop[s][1] = (int32_t)t[2], u.cop[s][2] = (int32_t)t[3];
                u.cop[s][3] = (int32_t)(t[11] & 3);
                u.aop[s][0] = (int32_t)t[4], u.aop[s][1] = (int32_t)t[5], u.aop[s][2] = (int32_t)t[6];
                u.aop[s][3] = d->tex[s] != NULL;
                if (vs->fixed && t[1] > 1 && (t[24] & 0xff))
                    warn_once(&w_transform, "texture coordinate transforms are not there yet");
            }
            if (vs->fixed) {
                if (!pre && rs[137]) warn_once(&w_light, "fixed function lighting is not there yet (vertices drawn with their own color)");
                [e setVertexBytes:&u length:sizeof u atIndex:BUF_UNIFORMS];
            }
            if (!ps) {
                if (d->tss[4][1] > 1) warn_once(&w_stages, "more than 4 texture stages: the rest is ignored");
                [e setFragmentBytes:&u length:sizeof u atIndex:0];
            }
        }
        if (!vs->fixed) {
            struct vs_uniforms u;
            memcpy(u.c, d->vconst, sizeof u.c);
            u.px[0] = u.px[1] = 0, u.px[2] = inv_w, u.px[3] = inv_h;
            [e setVertexBytes:&u length:sizeof u atIndex:BUF_UNIFORMS];
        }
        if (ps) {
            struct ps_uniforms u;
            memset(&u, 0, sizeof u);
            memcpy(u.c, d->pconst, sizeof u.c);
            for (int s = 0; s < 4; s++) {
                const uint32_t *t = d->tss[s];
                // 7-10 BUMPENVMAT00, 01, 10, 11; 22 BUMPENVLSCALE, 23 BUMPENVLOFFSET; 24 TEXTURETRANSFORMFLAGS
                for (int k = 0; k < 4; k++) u.bem[s][k] = as_float(t[7 + k]);
                u.lum[s][0] = as_float(t[22]), u.lum[s][1] = as_float(t[23]);
                if (t[24] & 0x100) u.proj[s] = (t[24] & 0xff) == 3 ? 3 : 4; // D3DTTFF_PROJECTED
            }
            u.misc[1] = alpha_func;
            u.fmisc[0] = alpha_ref;
            [e setFragmentBytes:&u length:sizeof u atIndex:0];
        }
        if (rs[28]) warn_once(&w_fog, "fog is not there yet");
        for (int s = 0; s < 4; s++) {
            [e setFragmentTexture:tex[s] atIndex:(NSUInteger)s];
            [e setFragmentSamplerState:sampler(d->tss[s]) atIndex:(NSUInteger)s];
        }
        [e setRenderPipelineState:pipe];
        [e setDepthStencilState:depth_state(rs)];
        [e setStencilReferenceValue:rs[57] & 255];
        // Direct3D culls by winding on screen: CCW (3) removes what Metal calls back faces of clockwise fronts.
        [e setFrontFacingWinding:MTLWindingClockwise];
        [e setCullMode:rs[22] == 3 ? MTLCullModeBack : rs[22] == 2 ? MTLCullModeFront : MTLCullModeNone];
        [e setTriangleFillMode:rs[8] == 2 ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
        // ZBIAS 0..16: larger values are nearer. The factors are a guess that keeps decals on their walls.
        float zbias = (float)(rs[47] & 31);
        [e setDepthBias:-zbias * 2.0f slopeScale:-zbias * 0.25f clamp:0];
        if (pre) [e setViewport:(MTLViewport){0, 0, target_w, target_h, 0, 1}];
        else [e setViewport:(MTLViewport){vp[0], vp[1], vp[2], vp[3], as_float(vp[4]), as_float(vp[5])}];
        [e setScissorRect:clamp_scissor(vp[0], vp[1], (int64_t)vp[0] + vp[2], (int64_t)vp[1] + vp[3])];
        if (ibuf)
            [e drawIndexedPrimitives:pt indexCount:count indexType:MTLIndexTypeUInt32 indexBuffer:ibuf indexBufferOffset:ioff];
        else [e drawPrimitives:pt vertexStart:0 vertexCount:count];
        return true;
    }
}

// --- clear, present ---------------------------------------------------------------------------------------
void d3dm_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil, const uint32_t *vp, uint32_t nrects,
                const int32_t *rects) {
    if (!mdev || !(flags & 7)) return;
    @autoreleasepool {
        NSNumber *key = @(flags & 1);
        id<MTLRenderPipelineState> p = clear_pipes[key];
        if (!p) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = clear_vs;
            pd.fragmentFunction = clear_fs;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            pd.colorAttachments[0].writeMask = flags & 1 ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
            pd.depthAttachmentPixelFormat = pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            NSError *err = nil;
            p = [mdev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!p) fatal("d3d8: clear pipeline: %s", err.localizedDescription.UTF8String);
            clear_pipes[key] = p;
        }
        struct { float color[4], z[4]; } u = {{(float)(color >> 16 & 255) / 255.0f, (float)(color >> 8 & 255) / 255.0f,
                                               (float)(color & 255) / 255.0f, (float)(color >> 24) / 255.0f},
                                              {z < 0 ? 0 : z > 1 ? 1 : z, 0, 0, 0}};
        struct ds_key k;
        memset(&k, 0, sizeof k);
        k.zfunc = 8, k.zwrite = (flags & 2) != 0;
        if (flags & 4) k.stencil = 1, k.sfunc = 8, k.sfail = k.szfail = k.spass = 3, k.rmask = k.wmask = 255;
        id<MTLRenderCommandEncoder> e = encoder();
        [e setRenderPipelineState:p];
        [e setDepthStencilState:depth_state_for(&k)];
        [e setStencilReferenceValue:stencil];
        [e setCullMode:MTLCullModeNone];
        [e setTriangleFillMode:MTLTriangleFillModeFill];
        [e setDepthBias:0 slopeScale:0 clamp:0];
        [e setViewport:(MTLViewport){0, 0, target_w, target_h, 0, 1}];
        [e setVertexBytes:&u length:sizeof u atIndex:0];
        [e setFragmentBytes:&u length:sizeof u atIndex:0];
        if (!nrects || !rects) {
            [e setScissorRect:clamp_scissor(vp[0], vp[1], (int64_t)vp[0] + vp[2], (int64_t)vp[1] + vp[3])];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        } else
            for (uint32_t i = 0; i < nrects; i++) {
                const int32_t *q = rects + 4 * i;
                MTLScissorRect sr = clamp_scissor(q[0], q[1], q[2], q[3]);
                if (!sr.width || !sr.height) continue;
                [e setScissorRect:sr];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
    }
}

static void write_png(const uint8_t *bgra, uint32_t w, uint32_t h, const char *path) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bc = CGBitmapContextCreate((void *)bgra, w, h, 8, (size_t)w * 4, cs,
                                            kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(bc);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dst) {
        CGImageDestinationAddImage(dst, img, NULL);
        CGImageDestinationFinalize(dst);
        CFRelease(dst);
    }
    CFRelease(url);
    CGImageRelease(img);
    CGContextRelease(bc);
    CGColorSpaceRelease(cs);
}

// True if a screenshot is due now.
static bool shot_due(char *path, size_t len) {
    static const char *dir;
    static int secs = -1, n;
    static uint64_t last;
    if (secs < 0) {
        dir = getenv("DXH_WIN_SHOT");
        secs = getenv("DXH_WIN_SHOT_SECS") ? atoi(getenv("DXH_WIN_SHOT_SECS")) : 5;
    }
    if (!dir) return false;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (last && now - last < (uint64_t)secs * 1000000000ull) return false;
    last = now;
    snprintf(path, len, "%s/frame-%03d.png", dir, n++);
    return true;
}

uint32_t d3dm_shader_uid(void *shader) { return shader ? ((__bridge D3DShader *)shader)->uid : 0; }

void d3dm_snapshot(const char *path) {
    if (!mdev || !target) return;
    @autoreleasepool {
        end_pass();
        if (cmd) {
            // The frame's vertex memory stays in use: only the commands so far are sent.
            [cmd commit];
            [cmd waitUntilCompleted];
            cmd = nil;
        }
        id<MTLTexture> t = target;
        if (t.storageMode == MTLStorageModePrivate) return;
        uint8_t *px = malloc((size_t)target_w * target_h * 4);
        [t getBytes:px bytesPerRow:target_w * 4 fromRegion:MTLRegionMake2D(0, 0, target_w, target_h) mipmapLevel:0];
        write_png(px, target_w, target_h, path);
        free(px);
    }
}

static uint16_t gamma_copy[768];
static bool gamma_on;

void d3dm_set_gamma(const uint16_t *ramp) {
    if (!mdev) return;
    @autoreleasepool {
        if (!gamma_tex) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm
                                                                                           width:256
                                                                                          height:1
                                                                                       mipmapped:NO];
            gamma_tex = [mdev newTextureWithDescriptor:td];
        }
        gamma_on = ramp != NULL;
        if (ramp) memcpy(gamma_copy, ramp, sizeof gamma_copy);
        uint16_t px[256][4];
        for (int i = 0; i < 256; i++) {
            px[i][0] = ramp ? ramp[i] : (uint16_t)(i * 257);
            px[i][1] = ramp ? ramp[256 + i] : (uint16_t)(i * 257);
            px[i][2] = ramp ? ramp[512 + i] : (uint16_t)(i * 257);
            px[i][3] = 0xffff;
        }
        [gamma_tex replaceRegion:MTLRegionMake2D(0, 0, 256, 1) mipmapLevel:0 withBytes:px bytesPerRow:sizeof px];
    }
}

void d3dm_present(void) {
    if (!mdev) return;
    @autoreleasepool {
        end_pass();
        if (!cmd) cmd = [queue commandBuffer];
        int ww = 0, wh = 0;
        id<CAMetalDrawable> drawable = nil;
        if (layer && win_hwnd_host_size(win, &ww, &wh) && ww > 0 && wh > 0) {
            CGSize want = CGSizeMake(ww * scale, wh * scale);
            if (!CGSizeEqualToSize(layer.drawableSize, want)) layer.drawableSize = want;
            drawable = [layer nextDrawable];
        }
        if (drawable) {
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
            p.colorAttachments[0].texture = drawable.texture;
            p.colorAttachments[0].loadAction = MTLLoadActionClear;
            p.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            p.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:p];
            double dw = (double)drawable.texture.width, dh = (double)drawable.texture.height;
            double k = fmin(dw / back_w, dh / back_h);
            double vw = back_w * k, vh = back_h * k;
            [e setViewport:(MTLViewport){(dw - vw) / 2, (dh - vh) / 2, vw, vh, 0, 1}];
            [e setRenderPipelineState:blit_pipe];
            if (!gamma_tex) d3dm_set_gamma(NULL);
            [e setFragmentTexture:back atIndex:0];
            [e setFragmentTexture:gamma_tex atIndex:1];
            [e setFragmentSamplerState:blit_sampler atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
            [cmd presentDrawable:drawable];
        }
        NSArray<id<MTLBuffer>> *used = [frame_chunks copy];
        [frame_chunks removeAllObjects];
        chunk = nil;
        NSMutableArray<id<MTLBuffer>> *pool = free_chunks;
        [cmd addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            @synchronized(pool) {
                [pool addObjectsFromArray:used];
            }
        }];
        [cmd commit];
        char path[1024];
        if (shot_due(path, sizeof path)) {
            [cmd waitUntilCompleted];
            uint8_t *px = malloc((size_t)back_w * back_h * 4);
            [back getBytes:px bytesPerRow:back_w * 4 fromRegion:MTLRegionMake2D(0, 0, back_w, back_h) mipmapLevel:0];
            if (gamma_on) // as shown: with the gamma ramp (pixels are B, G, R, x)
                for (size_t i = 0; i < (size_t)back_w * back_h; i++) {
                    px[4 * i] = (uint8_t)(gamma_copy[512 + px[4 * i]] >> 8);
                    px[4 * i + 1] = (uint8_t)(gamma_copy[256 + px[4 * i + 1]] >> 8);
                    px[4 * i + 2] = (uint8_t)(gamma_copy[px[4 * i + 2]] >> 8);
                }
            write_png(px, back_w, back_h, path);
            free(px);
            LOGI("d3d8: screenshot %s", path);
        }
        cmd = nil;
    }
}
