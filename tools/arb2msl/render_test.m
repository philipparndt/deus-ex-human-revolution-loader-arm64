// Renders each dumped ARB fragment program once with Apple's OpenGL and once
// as translated MSL with Metal (same random constants, varyings and textures)
// and compares the pixels.
//
//   build/tools/arb2msl-render <dir> [-v] [-only <file>]
#define GL_SILENCE_DEPRECATION 1
#define GL_GLEXT_PROTOTYPES 1
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

#include "../../src/host/mtl/arb2msl.h"

#define W 32
#define H 32
#define TS 64 // texture size
#define NLOCAL 256

// --- deterministic random --------------------------------------------------------------------
static uint64_t rng;
static uint32_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static float frand(float lo, float hi) { return lo + (hi - lo) * (rnd() & 0xffffff) / (float)0xffffff; }

// --- shared inputs ---------------------------------------------------------------------------
static float locals[NLOCAL][4], env[NLOCAL][4];
static float vary[4][10][4]; // corner x varying (t0..t7, c0, c1)
static uint8_t tex2d[16][TS * TS * 4];
static float texdepth[16][TS * TS];
static uint8_t texcube[16][6][16 * 16 * 4];

static void make_inputs(uint64_t seed) {
    rng = seed * 0x9E3779B97F4A7C15ull + 1;
    for (int i = 0; i < NLOCAL; i++)
        for (int k = 0; k < 4; k++) locals[i][k] = frand(-1.5f, 2.0f), env[i][k] = frand(-1, 1);
    // corners: affine so both triangulations interpolate identically (v3 = v1 + v2 - v0)
    for (int v = 0; v < 10; v++)
        for (int k = 0; k < 4; k++) {
            float lo = v >= 8 ? 0.0f : -1.0f, hi = 1.0f;
            float a = frand(lo, hi), b = frand(lo, hi), c = frand(lo, hi);
            if (v >= 8) { // colors are clamped by GL: keep all corners in [0, 1]
                b = a + (b - a) * 0.5f, c = a + (c - a) * 0.5f;
                if (b + c - a < 0 || b + c - a > 1) c = a;
            }
            vary[0][v][k] = a, vary[1][v][k] = b, vary[2][v][k] = c, vary[3][v][k] = b + c - a;
        }
    for (int u = 0; u < 16; u++) {
        for (int i = 0; i < TS * TS * 4; i++) tex2d[u][i] = rnd();
        for (int i = 0; i < TS * TS; i++) texdepth[u][i] = frand(0, 1);
        for (int f = 0; f < 6; f++)
            for (int i = 0; i < 16 * 16 * 4; i++) texcube[u][f][i] = rnd();
    }
}

// --- GL --------------------------------------------------------------------------------------
static GLuint gl_fbo, gl_t2d[16], gl_tdepth[16], gl_tcube[16];

static void gl_setup(void) {
    CGLPixelFormatAttribute attrs[] = {kCGLPFAAccelerated, kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy, 0};
    CGLPixelFormatObj pf;
    GLint npf;
    CGLChoosePixelFormat(attrs, &pf, &npf);
    CGLContextObj ctx;
    CGLCreateContext(pf, NULL, &ctx);
    CGLSetCurrentContext(ctx);
    GLuint rt;
    glGenTextures(1, &rt);
    glBindTexture(GL_TEXTURE_2D, rt);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F_ARB, W, H, 0, GL_RGBA, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glGenFramebuffersEXT(1, &gl_fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, gl_fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, rt, 0);
    if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) fprintf(stderr, "gl: fbo incomplete\n");
    glViewport(0, 0, W, H);
    glClampColorARB(GL_CLAMP_VERTEX_COLOR_ARB, GL_FALSE);
    glClampColorARB(GL_CLAMP_FRAGMENT_COLOR_ARB, GL_FALSE);
    glClampColorARB(GL_CLAMP_READ_COLOR_ARB, GL_FALSE);
    glGenTextures(16, gl_t2d), glGenTextures(16, gl_tdepth), glGenTextures(16, gl_tcube);
    for (int u = 0; u < 16; u++) {
        glBindTexture(GL_TEXTURE_2D, gl_t2d[u]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glBindTexture(GL_TEXTURE_2D, gl_tdepth[u]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE_ARB, GL_COMPARE_R_TO_TEXTURE_ARB);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC_ARB, GL_LEQUAL);
        glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_TEXTURE_MODE_ARB, GL_LUMINANCE);
        glBindTexture(GL_TEXTURE_CUBE_MAP, gl_tcube[u]);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, getenv("CUBE_NEAREST") ? GL_NEAREST : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, getenv("CUBE_NEAREST") ? GL_NEAREST : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
}

static void gl_upload(void) {
    for (int u = 0; u < 16; u++) {
        glBindTexture(GL_TEXTURE_2D, gl_t2d[u]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, TS, TS, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex2d[u]);
        glBindTexture(GL_TEXTURE_2D, gl_tdepth[u]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, TS, TS, 0, GL_DEPTH_COMPONENT, GL_FLOAT, texdepth[u]);
        glBindTexture(GL_TEXTURE_CUBE_MAP, gl_tcube[u]);
        for (int f = 0; f < 6; f++)
            glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA8, 16, 16, 0, GL_RGBA, GL_UNSIGNED_BYTE, texcube[u][f]);
    }
}

static bool gl_render(const char *src, int len, const struct arb_info *info, float *out, char *err, int errlen) {
    GLuint prog;
    glGenProgramsARB(1, &prog);
    glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, prog);
    while (glGetError()) {}
    glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, len, src);
    if (glGetError()) {
        GLint pos;
        glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &pos);
        snprintf(err, errlen, "gl: %s at %d", glGetString(GL_PROGRAM_ERROR_STRING_ARB), pos);
        glDeleteProgramsARB(1, &prog);
        return false;
    }
    glEnable(GL_FRAGMENT_PROGRAM_ARB);
    for (int i = 0; i < NLOCAL; i++) glProgramLocalParameter4fvARB(GL_FRAGMENT_PROGRAM_ARB, i, locals[i]);
    for (int i = 0; i < 64; i++) glProgramEnvParameter4fvARB(GL_FRAGMENT_PROGRAM_ARB, i, env[i]);
    for (int u = 0; u < 16; u++) {
        glActiveTexture(GL_TEXTURE0 + u);
        glBindTexture(GL_TEXTURE_2D, info->tex[u] == ARB_TEX_SHADOW2D ? gl_tdepth[u] : gl_t2d[u]);
        glBindTexture(GL_TEXTURE_CUBE_MAP, gl_tcube[u]);
    }
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    static const float pos[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    static const int order[4] = {0, 1, 3, 2};
    glBegin(GL_QUADS);
    for (int j = 0; j < 4; j++) {
        int v = order[j];
        for (int t = 0; t < 8; t++) glMultiTexCoord4fv(GL_TEXTURE0 + t, vary[v][t]);
        glSecondaryColor3fv(vary[v][9]);
        glColor4fv(vary[v][8]);
        glVertex2fv(pos[v]);
    }
    glEnd();
    glReadPixels(0, 0, W, H, GL_RGBA, GL_FLOAT, out);
    glDisable(GL_FRAGMENT_PROGRAM_ARB);
    glDeleteProgramsARB(1, &prog);
    return true;
}

// --- Metal -----------------------------------------------------------------------------------
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLFunction> mvp;
static id<MTLTexture> m_rt, m_t2d[16], m_tdepth[16], m_tcube[16];
static id<MTLSamplerState> m_s2d, m_sdepth, m_scube;

static NSString *const vp_src =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 v[11]; };\n"
     "struct VOut { float4 pos [[position]];\n"
     "  float4 t0 [[user(t0)]]; float4 t1 [[user(t1)]]; float4 t2 [[user(t2)]]; float4 t3 [[user(t3)]];\n"
     "  float4 t4 [[user(t4)]]; float4 t5 [[user(t5)]]; float4 t6 [[user(t6)]]; float4 t7 [[user(t7)]];\n"
     "  float4 c0 [[user(c0)]]; float4 c1 [[user(c1)]]; };\n"
     "vertex VOut gen_vp(uint vid [[vertex_id]], constant V *vs [[buffer(0)]]) {\n"
     "  constant V &x = vs[vid]; VOut o;\n"
     "  o.pos = x.v[10]; o.pos.y = -o.pos.y; o.pos.z = (o.pos.z + o.pos.w) * 0.5;\n"
     "  o.t0 = x.v[0]; o.t1 = x.v[1]; o.t2 = x.v[2]; o.t3 = x.v[3]; o.t4 = x.v[4]; o.t5 = x.v[5];\n"
     "  o.t6 = x.v[6]; o.t7 = x.v[7]; o.c0 = x.v[8]; o.c1 = float4(x.v[9].xyz, 0.0); return o; }\n";

static void mtl_setup(void) {
    dev = MTLCreateSystemDefaultDevice();
    queue = [dev newCommandQueue];
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:vp_src options:nil error:&e];
    if (!lib) { fprintf(stderr, "vp: %s\n", e.localizedDescription.UTF8String); exit(1); }
    mvp = [lib newFunctionWithName:@"gen_vp"];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:W height:H mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModeShared;
    m_rt = [dev newTextureWithDescriptor:d];
    for (int u = 0; u < 16; u++) {
        d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:TS height:TS mipmapped:NO];
        m_t2d[u] = [dev newTextureWithDescriptor:d];
        d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:TS height:TS mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        m_tdepth[u] = [dev newTextureWithDescriptor:d];
        d = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        m_tcube[u] = [dev newTextureWithDescriptor:d];
    }
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
    s.sAddressMode = s.tAddressMode = MTLSamplerAddressModeRepeat;
    m_s2d = [dev newSamplerStateWithDescriptor:s];
    s.sAddressMode = s.tAddressMode = s.rAddressMode = MTLSamplerAddressModeClampToEdge;
    if (getenv("CUBE_NEAREST")) s.minFilter = s.magFilter = MTLSamplerMinMagFilterNearest;
    m_scube = [dev newSamplerStateWithDescriptor:s];
    s.minFilter = s.magFilter = MTLSamplerMinMagFilterNearest;
    s.compareFunction = getenv("CMP_GE") ? MTLCompareFunctionGreaterEqual : MTLCompareFunctionLessEqual;
    m_sdepth = [dev newSamplerStateWithDescriptor:s];
}

static void mtl_upload(void) {
    for (int u = 0; u < 16; u++) {
        [m_t2d[u] replaceRegion:MTLRegionMake2D(0, 0, TS, TS) mipmapLevel:0 withBytes:tex2d[u] bytesPerRow:TS * 4];
        [m_tdepth[u] replaceRegion:MTLRegionMake2D(0, 0, TS, TS) mipmapLevel:0 withBytes:texdepth[u] bytesPerRow:TS * 4];
        for (int f = 0; f < 6; f++)
            [m_tcube[u] replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:texcube[u][f]
                          bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
    }
}

// Fragment function with the alpha test off (function constant 0 = 7, GL_ALWAYS).
static id<MTLFunction> fragment_function(id<MTLLibrary> lib) {
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    int v = 7;
    [cv setConstantValue:&v type:MTLDataTypeInt atIndex:0];
    return [lib newFunctionWithName:@"dx_fp" constantValues:cv error:nil];
}

static bool mtl_render(const char *msl, const struct arb_info *info, float *out, char *err, int errlen) {
    NSError *e = nil;
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.mathMode = MTLMathModeSafe;
    id<MTLLibrary> lib = [dev newLibraryWithSource:@(msl) options:o error:&e];
    if (!lib) { snprintf(err, errlen, "metal: %s", e.localizedDescription.UTF8String); return false; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = mvp;
    pd.fragmentFunction = fragment_function(lib);
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!ps) { snprintf(err, errlen, "pipeline: %s", e.localizedDescription.UTF8String); return false; }

    static const float pos[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    float verts[4][11][4];
    for (int v = 0; v < 4; v++) {
        memcpy(verts[v], vary[v], sizeof vary[v]);
        verts[v][10][0] = pos[v][0], verts[v][10][1] = pos[v][1], verts[v][10][2] = 0, verts[v][10][3] = 1;
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = m_rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:ps];
    [enc setVertexBytes:verts length:sizeof verts atIndex:0];
    [enc setFragmentBytes:locals length:sizeof locals atIndex:0];
    [enc setFragmentBytes:env length:sizeof env atIndex:1];
    static const float alpha_ref[4];
    [enc setFragmentBytes:alpha_ref length:sizeof alpha_ref atIndex:2];
    for (int u = 0; u < 16; u++) {
        switch (info->tex[u]) {
        case ARB_TEX_2D: [enc setFragmentTexture:m_t2d[u] atIndex:u], [enc setFragmentSamplerState:m_s2d atIndex:u]; break;
        case ARB_TEX_SHADOW2D: [enc setFragmentTexture:m_tdepth[u] atIndex:u], [enc setFragmentSamplerState:m_sdepth atIndex:u]; break;
        case ARB_TEX_CUBE: [enc setFragmentTexture:m_tcube[u] atIndex:u], [enc setFragmentSamplerState:m_scube atIndex:u]; break;
        default: break;
        }
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    [m_rt getBytes:out bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    return true;
}


// --- vertex programs -------------------------------------------------------------------------
// The program's position goes to an unused texcoord and the vertex is placed by
// vertex.attrib[15] instead: one small triangle per pixel, all three corners with
// the same random attributes, so every pixel shows one vertex's outputs. Each
// output is shown by a fragment program that copies it.
#define NV (W * H * 3)
static float vattr[NV][16][4];

static char *vp_patch(const char *src, int len, int *slot, uint32_t *outs) {
    const char *m = strstr(src, "MOV result.position, o0;");
    if (!m || m >= src + len) return NULL;
    *outs = 0;
    for (int k = 0; k < 8; k++) {
        char b[32];
        snprintf(b, sizeof b, "result.texcoord[%d]", k);
        if (strstr(src, b)) *outs |= 1u << k;
    }
    if (strstr(src, "result.color.secondary")) *outs |= 1u << 9;
    if (strstr(src, "result.color") && (strstr(src, "result.color;") || strstr(src, "result.color.primary"))) *outs |= 1u << 8;
    *slot = -1;
    for (int k = 7; k >= 0; k--)
        if (!(*outs >> k & 1)) { *slot = k; break; }
    if (*slot < 0) return NULL;
    char *o = malloc(len + 128);
    int pre = (int)(m - src);
    int n = sprintf(o, "%.*sMOV result.position, vertex.attrib[15];\nMOV result.texcoord[%d], o0;", pre, src, *slot);
    const char *rest = m + strlen("MOV result.position, o0;");
    n += sprintf(o + n, "%.*s", (int)(src + len - rest), rest);
    *outs |= 1u << *slot;
    return o;
}

static void vp_inputs(uint64_t seed, bool small) {
    make_inputs(seed);
    for (int p = 0; p < W * H; p++) {
        float v[16][4];
        for (int a = 0; a < 15; a++)
            for (int k = 0; k < 4; k++) v[a][k] = small ? frand(0, 0.12f) : frand(-1, 1);
        int x = p % W, y = p / W;
        static const float cx[3] = {0, 1.9f, 0}, cy[3] = {0, 0, 1.9f};
        for (int c = 0; c < 3; c++) {
            memcpy(vattr[p * 3 + c], v, sizeof v);
            vattr[p * 3 + c][15][0] = (x + cx[c]) / W * 2 - 1;
            vattr[p * 3 + c][15][1] = (y + cy[c]) / H * 2 - 1;
            vattr[p * 3 + c][15][2] = 0, vattr[p * 3 + c][15][3] = 1;
        }
    }
}

static const char *show_fp(int k, char *buf) {
    if (k < 8) sprintf(buf, "!!ARBfp1.0\nMOV result.color, fragment.texcoord[%d];\nEND\n", k);
    else sprintf(buf, "!!ARBfp1.0\nMOV result.color, fragment.color.%s;\nEND\n", k == 8 ? "primary" : "secondary");
    return buf;
}

static bool gl_render_vp(const char *vsrc, int k, float *out, char *err, int errlen) {
    GLuint p[2];
    glGenProgramsARB(2, p);
    while (glGetError()) {}
    glBindProgramARB(GL_VERTEX_PROGRAM_ARB, p[0]);
    glProgramStringARB(GL_VERTEX_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(vsrc), vsrc);
    if (glGetError()) {
        GLint pos;
        glGetIntegerv(GL_PROGRAM_ERROR_POSITION_ARB, &pos);
        snprintf(err, errlen, "gl: %s at %d", glGetString(GL_PROGRAM_ERROR_STRING_ARB), pos);
        glDeleteProgramsARB(2, p);
        return false;
    }
    char fb[128];
    show_fp(k, fb);
    glBindProgramARB(GL_FRAGMENT_PROGRAM_ARB, p[1]);
    glProgramStringARB(GL_FRAGMENT_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(fb), fb);
    glEnable(GL_VERTEX_PROGRAM_ARB);
    glEnable(GL_FRAGMENT_PROGRAM_ARB);
    for (int i = 0; i < NLOCAL; i++) glProgramLocalParameter4fvARB(GL_VERTEX_PROGRAM_ARB, i, locals[i]);
    for (int i = 0; i < 96; i++) glProgramEnvParameter4fvARB(GL_VERTEX_PROGRAM_ARB, i, env[i]);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glBegin(GL_TRIANGLES);
    for (int v = 0; v < NV; v++) {
        for (int a = 1; a < 16; a++) glVertexAttrib4fvARB(a, vattr[v][a]);
        glVertexAttrib4fvARB(0, vattr[v][0]);
    }
    glEnd();
    glReadPixels(0, 0, W, H, GL_RGBA, GL_FLOAT, out);
    glDisable(GL_VERTEX_PROGRAM_ARB);
    glDisable(GL_FRAGMENT_PROGRAM_ARB);
    glDeleteProgramsARB(2, p);
    if (glGetError()) { snprintf(err, errlen, "gl: error while drawing"); return false; }
    return true;
}

static bool mtl_render_vp(const char *vmsl, const struct arb_info *vinfo, int k, float *out, char *err, int errlen) {
    NSError *e = nil;
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.mathMode = MTLMathModeSafe;
    id<MTLLibrary> vl = [dev newLibraryWithSource:@(vmsl) options:o error:&e];
    if (!vl) { snprintf(err, errlen, "metal vp: %s", e.localizedDescription.UTF8String); return false; }
    char fb[128], ferr[256];
    struct arb_info finfo;
    char *fmsl = arb2msl(show_fp(k, fb), (int)strlen(fb), &finfo, ferr, sizeof ferr);
    id<MTLLibrary> fl = [dev newLibraryWithSource:@(fmsl) options:o error:&e];
    free(fmsl);
    if (!fl) { snprintf(err, errlen, "metal fp: %s", e.localizedDescription.UTF8String); return false; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [vl newFunctionWithName:@"dx_vp"];
    pd.fragmentFunction = fragment_function(fl);
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    for (int a = 0; a < 16; a++) {
        if (!(vinfo->attribs >> a & 1)) continue;
        vd.attributes[a].format = MTLVertexFormatFloat4;
        vd.attributes[a].offset = 16 * a;
        vd.attributes[a].bufferIndex = 0;
    }
    vd.layouts[0].stride = 256;
    pd.vertexDescriptor = vd;
    id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!ps) { snprintf(err, errlen, "pipeline: %s", e.localizedDescription.UTF8String); return false; }
    static id<MTLBuffer> vb;
    if (!vb) vb = [dev newBufferWithLength:sizeof vattr options:MTLResourceStorageModeShared];
    memcpy(vb.contents, vattr, sizeof vattr);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = m_rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:ps];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setVertexBytes:locals length:sizeof locals atIndex:20];
    [enc setVertexBytes:env length:sizeof env atIndex:21];
    static const float zero[1][4];
    [enc setFragmentBytes:zero length:sizeof zero atIndex:0];
    [enc setFragmentBytes:zero length:sizeof zero atIndex:1];
    [enc setFragmentBytes:zero length:16 atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:NV];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    [m_rt getBytes:out bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    return true;
}

// --- compare ---------------------------------------------------------------------------------
static bool close_enough(float a, float b) {
    if (isnan(a) || isnan(b)) return isnan(a) && isnan(b);
    if (isinf(a) || isinf(b)) return a == b;
    float d = fabsf(a - b), m = fmaxf(1.0f, fmaxf(fabsf(a), fabsf(b)));
    return d <= 2e-3f * m;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: %s <dir> [-v] [-only file]\n", argv[0]); return 2; }
        const char *dir = argv[1], *only = NULL;
        bool verbose = false;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-v")) verbose = true;
            else if (!strcmp(argv[i], "-only") && i + 1 < argc) only = argv[++i];
        }
        gl_setup();
        mtl_setup();

        if (getenv("VP")) {
            NSArray<NSString *> *vfiles = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:@(dir) error:nil]
                filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF BEGINSWITH 'vp-' AND SELF ENDSWITH '.txt'"]];
            int vn = 0, vok = 0, vbad = 0, vskip = 0;
            static float va[W * H * 4], vb2[W * H * 4];
            for (NSString *f in [vfiles sortedArrayUsingSelector:@selector(compare:)]) {
                if (only && strcmp(f.UTF8String, only)) continue;
                @autoreleasepool {
                    NSData *d = [NSData dataWithContentsOfFile:[@(dir) stringByAppendingPathComponent:f]];
                    char *src = strndup(d.bytes, d.length);
                    int slot;
                    uint32_t outs;
                    char *patched = vp_patch(src, (int)d.length, &slot, &outs);
                    vn++;
                    if (!patched) { printf("%s: skipped (no free output for the position)\n", f.UTF8String), vskip++, free(src); continue; }
                    struct arb_info info;
                    char err[512];
                    char *msl = arb2msl(patched, (int)strlen(patched), &info, err, sizeof err);
                    if (!msl) { printf("%s: translate: %s\n", f.UTF8String, err), vbad++, free(src), free(patched); continue; }
                    vp_inputs([f hash], strstr(src, "ARL") != NULL);
                    bool fbad = false;
                    for (int k = 0; k < 10 && !fbad; k++) {
                        if (!(outs >> k & 1)) continue;
                        if (!gl_render_vp(patched, k, va, err, sizeof err) || !mtl_render_vp(msl, &info, k, vb2, err, sizeof err)) {
                            printf("%s: %s\n", f.UTF8String, err), fbad = true;
                            break;
                        }
                        int bad = 0, first = -1;
                        for (int i = 0; i < W * H * 4; i++)
                            if (!close_enough(va[i], vb2[i])) { bad++; if (first < 0) first = i; }
                        if (bad > W * H * 4 / 200) {
                            fbad = true;
                            printf("%s: output %s%d: %d components differ, first at pixel (%d,%d).%c gl %g metal %g%s\n", f.UTF8String,
                                   k < 8 ? "texcoord" : "color", k < 8 ? k : k - 8, bad, first / 4 % W, first / 4 / W, "xyzw"[first % 4],
                                   va[first], vb2[first], k == slot ? " (position)" : "");
                        }
                    }
                    if (fbad) vbad++;
                    else vok++;
                    free(msl), free(src), free(patched);
                }
            }
            printf("%d vertex programs: %d match, %d differ, %d skipped\n", vn, vok, vbad, vskip);
            return 0;
        }
        NSArray<NSString *> *files = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:@(dir) error:nil]
            filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF BEGINSWITH 'fp-' AND SELF ENDSWITH '.txt'"]];
        files = [files sortedArrayUsingSelector:@selector(compare:)];
        int n = 0, exact = 0, close = 0, mism = 0, nogl = 0, nomtl = 0, nan_only = 0;
        static float a[W * H * 4], b[W * H * 4];
        for (NSString *f in files) {
            if (only && strcmp(f.UTF8String, only)) continue;
            @autoreleasepool {
                NSData *d = [NSData dataWithContentsOfFile:[@(dir) stringByAppendingPathComponent:f]];
                struct arb_info info;
                char err[512];
                char *msl = arb2msl(d.bytes, (int)d.length, &info, err, sizeof err);
                n++;
                if (!msl) { printf("%s: translate: %s\n", f.UTF8String, err), nomtl++; continue; }
                make_inputs([f hash]);
                gl_upload();
                mtl_upload();
                if (!gl_render(d.bytes, (int)d.length, &info, a, err, sizeof err)) { printf("%s: %s\n", f.UTF8String, err), nogl++, free(msl); continue; }
                if (!mtl_render(msl, &info, b, err, sizeof err)) { printf("%s: %s\n", f.UTF8String, err), nomtl++, free(msl); continue; }
                free(msl);
                int bad = 0, diff = 0, badnan = 0, first = -1;
                for (int i = 0; i < W * H * 4; i++) {
                    if (a[i] != b[i] && !(isnan(a[i]) && isnan(b[i]))) diff++;
                    if (!close_enough(a[i], b[i])) {
                        bad++;
                        if (isnan(a[i]) || isnan(b[i]) || isinf(a[i]) || isinf(b[i])) badnan++;
                        if (first < 0) first = i;
                    }
                }
                // a few texels may land on filtering/rounding boundaries
                if (only) {
                    for (int y = 0; y < H; y += 9)
                        for (int x = 0; x < W; x += 9) {
                            int i = (y * W + x) * 4;
                            printf("(%2d,%2d) gl %10.5g %10.5g %10.5g %10.5g | mtl %10.5g %10.5g %10.5g %10.5g\n", x, y, a[i], a[i + 1],
                                   a[i + 2], a[i + 3], b[i], b[i + 1], b[i + 2], b[i + 3]);
                        }
                }
                if (!diff) exact++;
                else if (bad <= W * H * 4 / 200) close++;
                else {
                    mism++;
                    if (bad == badnan) nan_only++;
                    if (verbose || mism <= 30)
                        printf("%s: %d/%d components differ (%d nan/inf), first at pixel (%d,%d).%c gl %g metal %g\n", f.UTF8String, bad,
                               W * H * 4, badnan, first / 4 % W, first / 4 / W, "xyzw"[first % 4], a[first], b[first]);
                }
            }
        }
        printf("%d fragment programs: %d identical, %d within tolerance, %d differ (%d only nan/inf), %d gl errors, %d metal errors\n",
               n, exact, close, mism, nan_only, nogl, nomtl);
    }
    return 0;
}
