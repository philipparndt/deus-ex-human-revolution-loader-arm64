// Metal renderer (DXH_METAL=1): the GL entry points the game uses, implemented
// on Metal. See docs/METAL.md.
//
// GL calls only update the state below; Metal work happens at draws, clears,
// blits, uploads and presents. Objects (textures, buffers, programs,
// framebuffers) live in one namespace (the game uses one share group). The
// game drives a context from one thread at a time (CGL locks), so per-context
// state needs no locking; name tables grow under a lock and are read without.
//
// Layout: render targets keep GL's row order (row 0 = bottom), see arb2msl.h.
#pragma once

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include "api/gl_internal.h"
#include "mtl/arb2msl.h"
#include "thunk.h"

#define MGL_UNITS 16
#define MGL_ATTRIBS 16
#define MGL_COLOR_ATTS 8
#define MGL_ENVS 256
#define MGL_LOCALS 256
#define MGL_FF_UNITS 8
enum { MGL_FF_POSITION = 0, MGL_FF_COLOR = 3, MGL_FF_TEXCOORD = 8 }; // + unit

// --- objects ---------------------------------------------------------------------------------
struct mgl_sampler_params {
    uint16_t min_filter, mag_filter, wrap_s, wrap_t, wrap_r, compare_mode, compare_func, max_level;
    float max_aniso, min_lod, max_lod;
};

struct mgl_tex {
    GLuint name;
    GLenum target;          // GL_TEXTURE_2D / _CUBE_MAP / _3D, GL_RENDERBUFFER
    __strong id<MTLTexture> t;
    MTLPixelFormat pf;
    GLenum ifmt;            // GL internal format
    int w, h, d, levels, samples;
    bool depth, stencil, compressed, render_target;
    struct mgl_sampler_params sp;
    __strong id<MTLSamplerState> samp; // nil = rebuild from sp
    uint64_t busy;          // command buffer serial of the last use
};

struct mgl_buf {
    GLuint name;
    __strong id<MTLBuffer> b; // over guest memory (zero copy)
    gaddr_t g;                // guest storage, 0 = none
    uint32_t size, cap;
    GLenum usage;
    uint64_t busy;
};

// One per distinct program text: the game re-specifies the same programs often
// (every frame in the menu), so translation, compilation and pipelines are shared.
struct mgl_shader {
    uint64_t hash;
    uint32_t len;
    struct mgl_shader *next; // hash chain
    uint32_t serial;         // pipeline keys
    struct arb_info info;
    __strong id<MTLLibrary> lib;
    __strong id<MTLFunction> fn[8]; // vertex: [0]; fragment: per alpha test function
    uint8_t fn_pending;      // fn[i] being made in the background (mgl_draw.m)
    bool failed;
    int state;               // SH_* (under the compile lock)
    bool urgent;             // a draw is waiting for it
    char *msl;               // source waiting for compilation
    uint64_t msl_hash;       // key of the persistent batch cache
    struct mgl_batch *batch; // cached batch that contains it (state SH_QUEUED until loaded)
    int member;              // index in the batch
    char fn_name[32];        // entry point: dx_vp / dx_fp, or s<i>::dx_?p_<i> in a batch
    uint64_t queued_at;      // when it entered the compile queue
};
enum { SH_QUEUED = 1, SH_COMPILING, SH_DONE, SH_TRANSLATING };
struct mgl_shader *mgl_shader_for(const char *text, uint32_t len); // mgl_shaders.m
bool mgl_shader_ready(struct mgl_shader *s); // false: not compiled yet (draw skipped)
extern _Atomic uint64_t mgl_compile_ms, mgl_compile_shaders, mgl_compile_libs;
struct mgl_shader *mgl_shader_lookup(uint64_t hash, uint32_t len); // NULL if not seen in this run
bool mgl_shader_poll(struct mgl_shader *s); // ready, without queueing it as urgent

// Persistent cache directory (DXH_METAL_CACHE; NULL = off) and appends to its
// files from a background queue (header: written first when the file is new).
const char *mgl_cache_dir(void);
void mgl_cache_append(const char *name, const void *header, size_t hlen, const void *data, size_t len);
// Pipelines seen in earlier runs (mgl_draw.m): loaded by the warm-up thread,
// built a few per frame on the render thread.
void mgl_pipelines_warm_load(void);
void mgl_pipelines_warm_step(void);
// dxhost --metal-precompile [dirs...]: compiles recorded programs (and *.txt dumps) into the cache.
int mgl_precompile_main(int argc, char **argv);

struct mgl_prog {
    GLuint name;
    GLenum target;          // GL_VERTEX_PROGRAM_ARB / GL_FRAGMENT_PROGRAM_ARB
    struct mgl_shader *sh;  // NULL until a valid program string was given
    float local[MGL_LOCALS][4];
};

struct mgl_att {
    GLuint name;            // texture or renderbuffer name, 0 = none
    bool rb;
    int level, layer;       // layer = cube face or 3D slice
};
enum { MGL_ATT_DEPTH = MGL_COLOR_ATTS, MGL_ATT_STENCIL, MGL_ATT_COUNT };

struct mgl_fbo {
    GLuint name;
    struct mgl_att att[MGL_ATT_COUNT];
    GLenum draw_bufs[MGL_COLOR_ATTS]; // GL_COLOR_ATTACHMENTi or GL_NONE
    GLenum read_buf;
};

// --- state -----------------------------------------------------------------------------------
struct mgl_attrib {
    bool enabled, norm;
    GLint size;
    GLenum type;
    GLsizei stride;
    gaddr_t ptr;            // offset into buf, or guest pointer if buf == 0
    GLuint buf;
    GLuint divisor;
};

// Render target configuration of a pass.
struct mgl_target {
    __unsafe_unretained id<MTLTexture> color[MGL_COLOR_ATTS];
    int color_level[MGL_COLOR_ATTS], color_layer[MGL_COLOR_ATTS];
    __unsafe_unretained id<MTLTexture> depth, stencil;
    int depth_level, depth_layer;
    int w, h, samples;
};

struct mgl_ctx {
    CGLContextObj cgl;
    struct mgl_ctx *next;

    // bindings
    GLuint array_buf, elem_buf, unpack_buf, pack_buf;
    struct mgl_attrib attr[MGL_ATTRIBS];
    float cur_attr[MGL_ATTRIBS][4];
    int active_unit;
    GLuint tex2d[MGL_UNITS], texcube[MGL_UNITS], tex3d[MGL_UNITS];
    GLuint vp, fp;
    bool vp_on, fp_on;
    float vp_env[MGL_ENVS][4], fp_env[MGL_ENVS][4];

    // fixed function (mgl_ff.m): conventional arrays live in ff_attr at the
    // attribute slots the generated vertex program reads (MGL_FF_*)
    struct mgl_attrib ff_attr[MGL_ATTRIBS];
    float ff_cur[MGL_ATTRIBS][4];   // current color / texture coordinates
    int client_unit;
    GLenum matrix_mode;
    struct mgl_mstack { float m[32][16]; int top; } mv, proj, texm[MGL_FF_UNITS];
    uint16_t ff_tex2d, ff_texcube;  // texture enables per unit
    GLenum tex_env[MGL_FF_UNITS];
    bool fog;
    struct mgl_prog ff_vp, ff_fp;   // generated programs of the current draw
    GLuint draw_fbo, read_fbo, rb;
    struct mgl_fbo default_fbo;

    // raster state
    bool blend, depth_test, stencil_test, cull, scissor_test, poly_offset, alpha_test, alpha_to_coverage, srgb;
    GLenum blend_src_rgb, blend_dst_rgb, blend_src_a, blend_dst_a, blend_eq_rgb, blend_eq_a;
    float blend_color[4];
    uint8_t color_mask[MGL_COLOR_ATTS]; // MTLColorWriteMask bits
    GLenum depth_func;
    bool depth_mask;
    double depth_near, depth_far;
    GLenum stencil_func[2], stencil_fail[2], stencil_zfail[2], stencil_zpass[2];
    GLint stencil_ref[2];
    GLuint stencil_vmask[2], stencil_wmask[2];
    GLenum cull_mode, front_face;
    GLint viewport[4], scissor[4];
    float poly_factor, poly_units;
    GLenum alpha_func;
    float alpha_ref;
    float clear_color[4];
    double clear_depth;
    GLint clear_stencil;
    GLint unpack_align, unpack_row_len, unpack_skip_rows, unpack_skip_pixels, unpack_image_height;
    GLint pack_align, pack_row_len;

    // default framebuffer
    int backing_w, backing_h; // CGLSetParameter(kCGLCPSurfaceBackingSize), 0 = view size
    __strong id<MTLTexture> fb_color, fb_depth;
    __strong CAMetalLayer *layer;
    int view_w, view_h;       // drawable size in pixels

    // Metal command stream
    __strong id<MTLCommandBuffer> cb;
    uint64_t cb_since;        // when cb was created (stall diagnostics)
    __strong id<MTLRenderCommandEncoder> enc;
    struct mgl_target cur;    // target of enc
    bool enc_drawn;           // enc has draws
    struct {                  // glClear waiting for the next pass on the same target
        bool on;
        struct mgl_target target;
        GLbitfield mask;
        float color[4];
        double depth;
        GLint stencil;
    } pending_clear;
    // encoder state cache (invalid when the encoder changes)
    __unsafe_unretained id<MTLRenderPipelineState> enc_pipe;
    __unsafe_unretained id<MTLDepthStencilState> enc_ds;
};

// --- shared helpers --------------------------------------------------------------------------
extern id<MTLDevice> mgl_dev;
extern id<MTLCommandQueue> mgl_queue;
extern uint64_t mgl_serial;                // serial of the command buffer being recorded
extern _Atomic uint64_t mgl_completed;     // highest completed command buffer serial

struct mgl_ctx *mgl_cur(void);
struct mgl_ctx *mgl_ctx_list(void); // all contexts (never freed), linked by next
void mgl_init(void);
void mgl_diag_log(void);            // renderer state for the stall watchdog (stall.c)

struct mgl_tex *mgl_tex_get(GLuint name, bool create);
struct mgl_buf *mgl_buf_get(GLuint name, bool create);
struct mgl_prog *mgl_prog_get(GLuint name, bool create);
struct mgl_fbo *mgl_fbo_get(GLuint name, bool create);
struct mgl_tex *mgl_bound_tex(struct mgl_ctx *c, GLenum target);
id<MTLSamplerState> mgl_sampler(struct mgl_tex *t, bool shadow);
void *mgl_buf_ptr(struct mgl_buf *b, uint32_t off); // host pointer into a buffer

// command stream (mgl_draw.m)
id<MTLCommandBuffer> mgl_cmdbuf(struct mgl_ctx *c);
void mgl_end_pass(struct mgl_ctx *c);
void mgl_submit(struct mgl_ctx *c, bool wait);
bool mgl_fbo_target(struct mgl_ctx *c, GLuint fbo, bool draw, struct mgl_target *t);
void mgl_blit_quad(struct mgl_ctx *c, id<MTLTexture> src, int src_level, const float src_rect[4], id<MTLTexture> dst,
                   const int dst_rect[4], bool linear, bool flip_dst_rows);
void mgl_ensure_default_fb(struct mgl_ctx *c);

// fixed function (mgl_ff.m): generated programs for the disabled program stages
struct mgl_prog *mgl_ff_vertex(struct mgl_ctx *c);
struct mgl_prog *mgl_ff_fragment(struct mgl_ctx *c);
void mgl_ff_defaults(struct mgl_ctx *c);

// format helpers (mgl_objects.m)
const char *mgl_pf_name(MTLPixelFormat pf);
