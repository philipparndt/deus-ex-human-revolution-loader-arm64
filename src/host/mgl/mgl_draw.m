// Metal renderer: command stream, render passes, draws, clears, blits and present.
#include "mgl.h"

#include "gmem.h"
#include "spikes.h"
#include "stall.h"

#include <AppKit/AppKit.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdatomic.h>
#include <objc/runtime.h>
#import <QuartzCore/QuartzCore.h>

uint64_t mgl_serial = 1;

// DXH_METAL_STATS: counters, logged once per second from the present.
static struct {
    unsigned draws, ff, skip_ff, skip_prog, skip_target, skip_pipe, skip_vtx, skip_scissor, passes, clears, presents, no_drawable;
} mst;
#define STAT(x) (mst.x++)
_Atomic uint64_t mgl_completed;
static dispatch_semaphore_t inflight;
static _Atomic int in_flight;    // command buffers created and not completed (stall diagnostics)
static char last_stats[512];     // the last per-second stats line (stall diagnostics)

// --- command buffers -------------------------------------------------------------------------
id<MTLCommandBuffer> mgl_cmdbuf(struct mgl_ctx *c) {
    if (!c->cb) {
        if (!inflight) inflight = dispatch_semaphore_create(3);
        dispatch_semaphore_wait(inflight, DISPATCH_TIME_FOREVER);
        atomic_fetch_add(&in_flight, 1);
        c->cb = [mgl_queue commandBuffer];
        c->cb_since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t serial = mgl_serial;
        [c->cb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
          uint64_t cur = atomic_load(&mgl_completed);
          while (cur < serial && !atomic_compare_exchange_weak(&mgl_completed, &cur, serial)) {}
          if (cb.error) LOGE("mgl: command buffer %llu failed: %s", serial, cb.error.localizedDescription.UTF8String);
          atomic_fetch_sub(&in_flight, 1);
          dispatch_semaphore_signal(inflight);
        }];
    }
    return c->cb;
}

void mgl_end_pass(struct mgl_ctx *c) {
    if (c->enc) {
        [c->enc endEncoding];
        c->enc = nil;
        c->enc_pipe = nil;
        c->enc_ds = nil;
    }
}

void mgl_submit(struct mgl_ctx *c, bool wait) {
    mgl_end_pass(c);
    if (!c->cb) return;
    id<MTLCommandBuffer> cb = c->cb;
    c->cb = nil;
    [cb commit];
    mgl_serial++;
    if (wait) [cb waitUntilCompleted];
}

// --- default framebuffer ---------------------------------------------------------------------
void mgl_ensure_default_fb(struct mgl_ctx *c) {
    int w = c->backing_w > 0 ? c->backing_w : c->view_w, h = c->backing_h > 0 ? c->backing_h : c->view_h;
    if (w <= 0 || h <= 0) w = 1920, h = 1080;
    if (c->fb_color && (int)c->fb_color.width == w && (int)c->fb_color.height == h) return;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    c->fb_color = [mgl_dev newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float_Stencil8;
    c->fb_depth = [mgl_dev newTextureWithDescriptor:td];
    LOGI("mgl: default framebuffer %dx%d", w, h);
}

// --- render passes ---------------------------------------------------------------------------
static bool same_target(const struct mgl_target *a, const struct mgl_target *b) { return !memcmp(a, b, sizeof *a); }

static void begin_pass(struct mgl_ctx *c, const struct mgl_target *t) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    bool clear = c->pending_clear.on && same_target(&c->pending_clear.target, t);
    GLbitfield mask = clear ? c->pending_clear.mask : 0;
    for (int i = 0; i < MGL_COLOR_ATTS; i++) {
        if (!t->color[i]) continue;
        MTLRenderPassColorAttachmentDescriptor *a = rp.colorAttachments[i];
        a.texture = t->color[i];
        a.level = t->color_level[i];
        if (t->color[i].textureType == MTLTextureType3D) a.depthPlane = t->color_layer[i];
        else a.slice = t->color_layer[i];
        a.loadAction = mask & GL_COLOR_BUFFER_BIT ? MTLLoadActionClear : MTLLoadActionLoad;
        a.clearColor = MTLClearColorMake(c->pending_clear.color[0], c->pending_clear.color[1], c->pending_clear.color[2],
                                         c->pending_clear.color[3]);
        a.storeAction = MTLStoreActionStore;
    }
    if (t->depth) {
        rp.depthAttachment.texture = t->depth;
        rp.depthAttachment.level = t->depth_level;
        rp.depthAttachment.slice = t->depth_layer;
        rp.depthAttachment.loadAction = mask & GL_DEPTH_BUFFER_BIT ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.depthAttachment.clearDepth = c->pending_clear.depth;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
    }
    if (t->stencil) {
        rp.stencilAttachment.texture = t->stencil;
        rp.stencilAttachment.loadAction = mask & GL_STENCIL_BUFFER_BIT ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.stencilAttachment.clearStencil = c->pending_clear.stencil;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    if (!t->color[0] && !t->depth && !t->stencil) {
        // no attachments: Metal needs a size
        rp.renderTargetWidth = t->w, rp.renderTargetHeight = t->h, rp.defaultRasterSampleCount = 1;
    }
    if (clear) c->pending_clear.on = false;
    STAT(passes);
    c->enc = [mgl_cmdbuf(c) renderCommandEncoderWithDescriptor:rp];
    c->cur = *t;
    c->enc_drawn = false;
    c->enc_pipe = nil;
    c->enc_ds = nil;
}

// Encoder for the current draw framebuffer; NULL if it has no attachments.
static id<MTLRenderCommandEncoder> pass_for_draw(struct mgl_ctx *c) {
    struct mgl_target t;
    if (!mgl_fbo_target(c, c->draw_fbo, true, &t)) return nil;
    if (c->enc && same_target(&t, &c->cur) && !c->pending_clear.on) return c->enc;
    mgl_end_pass(c);
    begin_pass(c, &t);
    return c->enc;
}

// --- clears ----------------------------------------------------------------------------------
// glClear limited by the scissor box or write masks (e.g. one tile of the
// shadow map atlas): a quad in the open pass instead of a load action.
static NSString *const clear_src =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct CV { float4 pos [[position]]; };\n"
     "struct CO { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]];\n"
     "            float4 c4 [[color(4)]]; float4 c5 [[color(5)]]; float4 c6 [[color(6)]]; float4 c7 [[color(7)]]; };\n"
     "vertex CV clear_vs(uint vid [[vertex_id]], constant float4 &v [[buffer(0)]]) {\n"
     "  float2 p = float2(float(vid & 1), float(vid >> 1)) * 2.0 - 1.0; CV o; o.pos = float4(p, v.w, 1.0); return o; }\n"
     "fragment CO clear_fs(CV in [[stage_in]], constant float4 &v [[buffer(0)]]) {\n"
     "  CO o; o.c0 = o.c1 = o.c2 = o.c3 = o.c4 = o.c5 = o.c6 = o.c7 = v; return o; }\n";

static void clear_quad(struct mgl_ctx *c, GLbitfield mask, const struct mgl_target *t) {
    static id<MTLLibrary> lib;
    static NSMutableDictionary<NSData *, id<MTLRenderPipelineState>> *pipes_;
    static NSMutableDictionary<NSData *, id<MTLDepthStencilState>> *dss;
    @autoreleasepool {
        if (!lib) {
            NSError *e = nil;
            lib = [mgl_dev newLibraryWithSource:clear_src options:nil error:&e];
            if (!lib) {
                LOGE("mgl: clear shader: %s", e.localizedDescription.UTF8String);
                return;
            }
            pipes_ = [NSMutableDictionary new];
            dss = [NSMutableDictionary new];
        }
        id<MTLRenderCommandEncoder> enc = pass_for_draw(c);
        if (!enc) return;
        struct {
            uint16_t pf[MGL_COLOR_ATTS], dpf, spf;
            uint8_t mask[MGL_COLOR_ATTS], samples;
        } pk = {0};
        for (int i = 0; i < MGL_COLOR_ATTS; i++) {
            pk.pf[i] = t->color[i] ? (uint16_t)t->color[i].pixelFormat : 0;
            pk.mask[i] = mask & GL_COLOR_BUFFER_BIT ? c->color_mask[i] : 0;
        }
        pk.dpf = t->depth ? (uint16_t)t->depth.pixelFormat : 0;
        pk.spf = t->stencil ? (uint16_t)t->stencil.pixelFormat : 0;
        pk.samples = (uint8_t)t->samples;
        NSData *key = [NSData dataWithBytes:&pk length:sizeof pk];
        id<MTLRenderPipelineState> ps = pipes_[key];
        if (!ps) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"clear_vs"];
            pd.fragmentFunction = [lib newFunctionWithName:@"clear_fs"];
            for (int i = 0; i < MGL_COLOR_ATTS; i++) {
                pd.colorAttachments[i].pixelFormat = (MTLPixelFormat)pk.pf[i];
                pd.colorAttachments[i].writeMask = pk.mask[i];
            }
            pd.depthAttachmentPixelFormat = (MTLPixelFormat)pk.dpf;
            pd.stencilAttachmentPixelFormat = (MTLPixelFormat)pk.spf;
            pd.rasterSampleCount = pk.samples;
            NSError *e = nil;
            ps = [mgl_dev newRenderPipelineStateWithDescriptor:pd error:&e];
            if (!ps) {
                LOGE("mgl: clear pipeline: %s", e.localizedDescription.UTF8String);
                return;
            }
            pipes_[key] = ps;
        }
        struct {
            uint8_t depth, stencil, swmask;
        } dk = {(mask & GL_DEPTH_BUFFER_BIT) && c->depth_mask && t->depth, (mask & GL_STENCIL_BUFFER_BIT) && t->stencil,
                (uint8_t)c->stencil_wmask[0]};
        NSData *dkey = [NSData dataWithBytes:&dk length:sizeof dk];
        id<MTLDepthStencilState> ds = dss[dkey];
        if (!ds) {
            MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
            d.depthCompareFunction = MTLCompareFunctionAlways;
            d.depthWriteEnabled = dk.depth;
            if (dk.stencil) {
                MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
                sd.stencilCompareFunction = MTLCompareFunctionAlways;
                sd.depthStencilPassOperation = MTLStencilOperationReplace;
                sd.writeMask = dk.swmask;
                d.frontFaceStencil = d.backFaceStencil = sd;
            }
            ds = [mgl_dev newDepthStencilStateWithDescriptor:d];
            dss[dkey] = ds;
        }
        [enc setRenderPipelineState:ps];
        [enc setDepthStencilState:ds];
        c->enc_pipe = nil, c->enc_ds = nil; // the draw state cache no longer matches
        [enc setStencilReferenceValue:c->clear_stencil & 0xff];
        [enc setCullMode:MTLCullModeNone];
        [enc setDepthBias:0 slopeScale:0 clamp:0];
        [enc setViewport:(MTLViewport){0, 0, t->w, t->h, 0, 1}];
        int x0 = 0, y0 = 0, x1 = t->w, y1 = t->h;
        if (c->scissor_test) {
            x0 = c->scissor[0] > 0 ? c->scissor[0] : 0, y0 = c->scissor[1] > 0 ? c->scissor[1] : 0;
            if (c->scissor[0] + c->scissor[2] < x1) x1 = c->scissor[0] + c->scissor[2];
            if (c->scissor[1] + c->scissor[3] < y1) y1 = c->scissor[1] + c->scissor[3];
        }
        if (x1 <= x0 || y1 <= y0) return;
        [enc setScissorRect:(MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)}];
        float v[4] = {c->clear_color[0], c->clear_color[1], c->clear_color[2], (float)c->clear_depth};
        float vc[4] = {c->clear_color[0], c->clear_color[1], c->clear_color[2], c->clear_color[3]};
        [enc setVertexBytes:v length:16 atIndex:0];
        [enc setFragmentBytes:vc length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        c->enc_drawn = true;
    }
}

MGL_THUNK(glClear) {
    struct mgl_ctx *c = mgl_cur();
    GLbitfield mask = ARG(0);
    STAT(clears);
    struct mgl_target t;
    if (!mgl_fbo_target(c, c->draw_fbo, true, &t)) return;
    bool partial = (c->scissor_test && (c->scissor[0] > 0 || c->scissor[1] > 0 || c->scissor[0] + c->scissor[2] < t.w ||
                                        c->scissor[1] + c->scissor[3] < t.h)) ||
                   ((mask & GL_COLOR_BUFFER_BIT) && c->color_mask[0] != MTLColorWriteMaskAll) ||
                   ((mask & GL_DEPTH_BUFFER_BIT) && !c->depth_mask) ||
                   ((mask & GL_STENCIL_BUFFER_BIT) && (c->stencil_wmask[0] & 0xff) != 0xff);
    if (partial) {
        clear_quad(c, mask, &t);
        return;
    }
    // merge with a clear that is still waiting for the same target
    if (c->pending_clear.on && same_target(&c->pending_clear.target, &t)) {
        c->pending_clear.mask |= mask;
    } else {
        if (c->pending_clear.on) pass_for_draw(c); // flush the other target's clear (rare)
        c->pending_clear.on = true;
        c->pending_clear.target = t;
        c->pending_clear.mask = mask;
    }
    if (mask & GL_COLOR_BUFFER_BIT) memcpy(c->pending_clear.color, c->clear_color, sizeof c->clear_color);
    if (mask & GL_DEPTH_BUFFER_BIT) c->pending_clear.depth = c->clear_depth;
    if (mask & GL_STENCIL_BUFFER_BIT) c->pending_clear.stencil = c->clear_stencil;
    // an open pass on this target ends here, the clear starts the next one
    if (c->enc && same_target(&c->cur, &t)) mgl_end_pass(c);
}

// --- pipelines -------------------------------------------------------------------------------
struct vtx_layout {
    uint8_t fmt[MGL_ATTRIBS];      // MTLVertexFormat, 0 = attribute not fed
    uint16_t stride[MGL_ATTRIBS];
    uint8_t step[MGL_ATTRIBS];     // MTLVertexStepFunction
    uint32_t rate[MGL_ATTRIBS];
};

struct pipe_key {
    uint32_t vp, fp;               // program serials
    uint16_t color_pf[MGL_COLOR_ATTS];
    uint16_t depth_pf, stencil_pf;
    uint8_t samples, alpha_func, alpha_to_coverage, blend;
    uint8_t mask[MGL_COLOR_ATTS];
    uint16_t bsrc_rgb, bdst_rgb, bsrc_a, bdst_a, beq_rgb, beq_a;
    struct vtx_layout vl;
};

// Pipelines are built asynchronously by Metal; until one is ready its draws are
// skipped (DXH_METAL_WAIT=1: built synchronously). Slots are written by the
// completion handlers, under pipe_lock. The table is an open addressing hash of
// pointers (the handlers keep their slot) and doubles when it is half full: a
// long session builds tens of thousands of pipelines, because the game creates
// its programs again and again and every program gets a new serial.
static struct pipe_slot {
    struct pipe_key key;
    __strong id<MTLRenderPipelineState> ps;
    bool used, pending, failed;
} **pipes;
static uint32_t pipe_slots, pipe_count;
static pthread_mutex_t pipe_lock = PTHREAD_MUTEX_INITIALIZER;

// --- recorded pipelines ("pipelines" in the shader cache directory) ------------------------------
// Every pipeline built is recorded by its programs' text hashes and the rest of
// its key; later runs build the recorded ones a few per frame once their shaders
// are loaded (mgl_pipelines_warm_step), before the game draws with them.
struct pipe_rec {
    uint64_t vh, fh;              // program text hashes
    uint32_t vlen, flen;
    struct pipe_key k;            // serials zero
};
static const char pipe_magic[4] = {'M', 'G', 'L', 'P'};
static uint64_t *rec_seen;        // record hashes (under pipe_lock)
static size_t rec_cap, rec_n;
static struct pipe_rec *warm;     // recorded, not built yet (render thread after loading)
static _Atomic int warm_n;
static int warm_cursor;

static bool rec_add(uint64_t h) { // false: seen before; with pipe_lock held
    if (!h) h = 1;
    if ((rec_n + 1) * 2 > rec_cap) {
        size_t oc = rec_cap, nc = oc ? oc * 2 : 8192;
        uint64_t *o = rec_seen;
        rec_seen = calloc(nc, sizeof *rec_seen), rec_cap = nc, rec_n = 0;
        for (size_t i = 0; i < oc; i++)
            if (o[i]) rec_add(o[i]);
        free(o);
    }
    size_t i = h & (rec_cap - 1);
    while (rec_seen[i] && rec_seen[i] != h) i = (i + 1) & (rec_cap - 1);
    if (rec_seen[i]) return false;
    rec_seen[i] = h, rec_n++;
    return true;
}

static uint64_t key_hash(const void *p, size_t n);

static void record_pipeline(struct mgl_shader *vp, struct mgl_shader *fp, const struct pipe_key *k) {
    if (!mgl_cache_dir()) return;
    struct pipe_rec r;
    memset(&r, 0, sizeof r);
    r.vh = vp->hash, r.fh = fp->hash, r.vlen = vp->len, r.flen = fp->len;
    r.k = *k;
    r.k.vp = r.k.fp = 0;
    pthread_mutex_lock(&pipe_lock);
    bool add = rec_add(key_hash(&r, sizeof r));
    pthread_mutex_unlock(&pipe_lock);
    if (!add) return;
    uint32_t head[2];
    memcpy(head, pipe_magic, 4);
    head[1] = (uint32_t)sizeof r; // version: a changed key layout makes old records unreadable
    mgl_cache_append("pipelines", head, sizeof head, &r, sizeof r);
}

void mgl_pipelines_warm_load(void) {
    const char *dir = mgl_cache_dir();
    if (!dir) return;
    char path[1100];
    snprintf(path, sizeof path, "%s/pipelines", dir);
    NSData *d = [NSData dataWithContentsOfFile:@(path)];
    uint32_t head[2];
    if (d.length < sizeof head) return;
    memcpy(head, d.bytes, sizeof head);
    if (memcmp(head, pipe_magic, 4) || head[1] != sizeof(struct pipe_rec)) {
        LOGI("mgl: recorded pipelines are from another version, ignored");
        [[NSFileManager defaultManager] removeItemAtPath:@(path) error:nil];
        return;
    }
    size_t n = (d.length - sizeof head) / sizeof(struct pipe_rec);
    struct pipe_rec *recs = malloc((n ? n : 1) * sizeof *recs);
    memcpy(recs, (const uint8_t *)d.bytes + sizeof head, n * sizeof *recs);
    pthread_mutex_lock(&pipe_lock);
    for (size_t i = 0; i < n; i++) rec_add(key_hash(&recs[i], sizeof recs[i]));
    warm = recs;
    pthread_mutex_unlock(&pipe_lock);
    atomic_store(&warm_n, (int)n);
    LOGI("mgl: warm-up: %zu recorded pipelines", n);
}

static id<MTLRenderPipelineState> pipeline(struct mgl_ctx *c, struct mgl_shader *vp, struct mgl_shader *fp,
                                           const struct pipe_key *k);
static id<MTLFunction> shader_fn(struct mgl_shader *p, int slot);

// Render thread, once per frame: builds a few recorded pipelines whose shaders
// are ready (asynchronously, like the draws' own).
void mgl_pipelines_warm_step(void) {
    int n = atomic_load(&warm_n);
    if (!n) return;
    for (int checks = 0, builds = 0; checks < 64 && builds < 8 && n > 0; checks++) {
        if (warm_cursor >= n) warm_cursor = 0;
        struct pipe_rec *r = &warm[warm_cursor];
        struct mgl_shader *vs = mgl_shader_lookup(r->vh, r->vlen), *fs = mgl_shader_lookup(r->fh, r->flen);
        bool drop = !vs || !fs || (vs->state == SH_DONE && vs->failed) || (fs->state == SH_DONE && fs->failed);
        if (!drop && mgl_shader_poll(vs) && mgl_shader_poll(fs) && shader_fn(vs, 0) &&
            shader_fn(fs, r->k.alpha_func)) {
            struct pipe_key k = r->k;
            k.vp = vs->serial, k.fp = fs->serial;
            @autoreleasepool {
                pipeline(NULL, vs, fs, &k);
            }
            builds++;
            drop = true;
        }
        if (drop) warm[warm_cursor] = warm[--n];
        else warm_cursor++;
    }
    atomic_store(&warm_n, n);
    if (!n) LOGI("mgl: warm-up: recorded pipelines built");
}


static uint64_t key_hash(const void *p, size_t n) {
    const uint8_t *b = p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}

static MTLBlendFactor blend_factor(GLenum f) {
    switch (f) {
    case GL_ZERO: return MTLBlendFactorZero;
    case GL_ONE: return MTLBlendFactorOne;
    case GL_SRC_COLOR: return MTLBlendFactorSourceColor;
    case GL_ONE_MINUS_SRC_COLOR: return MTLBlendFactorOneMinusSourceColor;
    case GL_SRC_ALPHA: return MTLBlendFactorSourceAlpha;
    case GL_ONE_MINUS_SRC_ALPHA: return MTLBlendFactorOneMinusSourceAlpha;
    case GL_DST_ALPHA: return MTLBlendFactorDestinationAlpha;
    case GL_ONE_MINUS_DST_ALPHA: return MTLBlendFactorOneMinusDestinationAlpha;
    case GL_DST_COLOR: return MTLBlendFactorDestinationColor;
    case GL_ONE_MINUS_DST_COLOR: return MTLBlendFactorOneMinusDestinationColor;
    case GL_SRC_ALPHA_SATURATE: return MTLBlendFactorSourceAlphaSaturated;
    case GL_CONSTANT_COLOR: return MTLBlendFactorBlendColor;
    case GL_ONE_MINUS_CONSTANT_COLOR: return MTLBlendFactorOneMinusBlendColor;
    case GL_CONSTANT_ALPHA: return MTLBlendFactorBlendAlpha;
    case GL_ONE_MINUS_CONSTANT_ALPHA: return MTLBlendFactorOneMinusBlendAlpha;
    default: return MTLBlendFactorOne;
    }
}
static MTLBlendOperation blend_op(GLenum e) {
    switch (e) {
    case GL_FUNC_SUBTRACT: return MTLBlendOperationSubtract;
    case GL_FUNC_REVERSE_SUBTRACT: return MTLBlendOperationReverseSubtract;
    case GL_MIN: return MTLBlendOperationMin;
    case GL_MAX: return MTLBlendOperationMax;
    default: return MTLBlendOperationAdd;
    }
}

// A shader's function for a pipeline (slot 0 = vertex, fragment: the alpha test
// function). Fragment functions are specialized per alpha test function, which
// compiles: a missing one is made on a background queue and nil returned
// meanwhile (the draw is skipped, as while a pipeline is built). Shaders from the
// compile threads come with the alpha-test-off variant, cached batches do not.
static pthread_mutex_t fn_lock = PTHREAD_MUTEX_INITIALIZER;

static id<MTLFunction> shader_fn(struct mgl_shader *p, int slot) {
    pthread_mutex_lock(&fn_lock);
    id<MTLFunction> f = p->fn[slot];
    bool start = !f && !(p->fn_pending >> slot & 1);
    if (start) p->fn_pending |= 1u << slot;
    pthread_mutex_unlock(&fn_lock);
    if (!start) return f;
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("mgl functions", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT,
                                                                                            QOS_CLASS_USER_INITIATED, 0));
    });
    dispatch_async(q, ^{
      @autoreleasepool {
          NSError *e = nil;
          id<MTLFunction> nf;
          if (p->info.vertex) {
              nf = [p->lib newFunctionWithName:@(p->fn_name)];
          } else {
              MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
              int v = slot;
              [cv setConstantValue:&v type:MTLDataTypeInt atIndex:0];
              nf = [p->lib newFunctionWithName:@(p->fn_name) constantValues:cv error:&e];
          }
          if (!nf) LOGE("mgl: shader %u: %s", p->serial, e ? e.localizedDescription.UTF8String : "function missing");
          pthread_mutex_lock(&fn_lock);
          p->fn[slot] = nf; // on failure fn_pending stays set: no retries
          pthread_mutex_unlock(&fn_lock);
      }
    });
    return nil;
}

static id<MTLRenderPipelineState> pipeline(struct mgl_ctx *c, struct mgl_shader *vp, struct mgl_shader *fp,
                                           const struct pipe_key *k) {
    if (pipe_count * 2 >= pipe_slots) {
        uint32_t n = pipe_slots ? pipe_slots * 2 : 16384;
        struct pipe_slot **t = (struct pipe_slot **)calloc(n, sizeof *t);
        pthread_mutex_lock(&pipe_lock);
        for (uint32_t i = 0; i < pipe_slots; i++) {
            if (!pipes[i]) continue;
            uint64_t oh = key_hash(&pipes[i]->key, sizeof pipes[i]->key);
            while (t[oh & (n - 1)]) oh++;
            t[oh & (n - 1)] = pipes[i];
        }
        free(pipes);
        pipes = t, pipe_slots = n;
        pthread_mutex_unlock(&pipe_lock);
        if (n > 16384) LOGI("mgl: %u pipelines, table grown to %u slots", pipe_count, n);
    }
    uint64_t h = key_hash(k, sizeof *k);
    for (uint32_t i = 0; i < pipe_slots; i++) {
        struct pipe_slot **sp = &pipes[(h + i) & (pipe_slots - 1)], *s = *sp;
        if (!s) {
            id<MTLFunction> vf = shader_fn(vp, 0), ff = shader_fn(fp, k->alpha_func);
            if (!vf || !ff) return nil;
            s = (struct pipe_slot *)calloc(1, sizeof *s);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vf;
            pd.fragmentFunction = ff;
            record_pipeline(vp, fp, k);
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            for (int a = 0; a < MGL_ATTRIBS; a++) {
                if (!k->vl.fmt[a]) continue;
                vd.attributes[a].format = (MTLVertexFormat)k->vl.fmt[a];
                vd.attributes[a].offset = 0;
                vd.attributes[a].bufferIndex = a;
                vd.layouts[a].stride = k->vl.stride[a];
                vd.layouts[a].stepFunction = (MTLVertexStepFunction)k->vl.step[a];
                vd.layouts[a].stepRate = k->vl.step[a] == MTLVertexStepFunctionConstant ? 0 : k->vl.rate[a];
            }
            pd.vertexDescriptor = vd;
            for (int i2 = 0; i2 < MGL_COLOR_ATTS; i2++) {
                MTLRenderPipelineColorAttachmentDescriptor *a = pd.colorAttachments[i2];
                a.pixelFormat = (MTLPixelFormat)k->color_pf[i2];
                if (!k->color_pf[i2]) continue;
                // the programs write color 0 only
                a.writeMask = i2 == 0 ? k->mask[i2] : MTLColorWriteMaskNone;
                a.blendingEnabled = k->blend;
                a.sourceRGBBlendFactor = blend_factor(k->bsrc_rgb);
                a.destinationRGBBlendFactor = blend_factor(k->bdst_rgb);
                a.sourceAlphaBlendFactor = blend_factor(k->bsrc_a);
                a.destinationAlphaBlendFactor = blend_factor(k->bdst_a);
                a.rgbBlendOperation = blend_op(k->beq_rgb);
                a.alphaBlendOperation = blend_op(k->beq_a);
            }
            pd.depthAttachmentPixelFormat = (MTLPixelFormat)k->depth_pf;
            pd.stencilAttachmentPixelFormat = (MTLPixelFormat)k->stencil_pf;
            pd.rasterSampleCount = k->samples;
            pd.alphaToCoverageEnabled = k->alpha_to_coverage;
            static int wait = -1;
            if (wait < 0) wait = getenv("DXH_METAL_WAIT") ? atoi(getenv("DXH_METAL_WAIT")) : 0;
            uint32_t vs = vp->serial, fs = fp->serial;
            if (wait) {
                NSError *e = nil;
                id<MTLRenderPipelineState> ps = [mgl_dev newRenderPipelineStateWithDescriptor:pd error:&e];
                if (!ps) LOGE("mgl: pipeline (shaders %u, %u): %s", vs, fs, e.localizedDescription.UTF8String);
                pthread_mutex_lock(&pipe_lock);
                s->key = *k;
                s->ps = ps;
                s->failed = !ps;
                s->used = true;
                *sp = s, pipe_count++;
                pthread_mutex_unlock(&pipe_lock);
                return ps;
            }
            pthread_mutex_lock(&pipe_lock);
            s->key = *k;
            s->used = s->pending = true;
            *sp = s, pipe_count++;
            pthread_mutex_unlock(&pipe_lock);
            [mgl_dev newRenderPipelineStateWithDescriptor:pd
                                        completionHandler:^(id<MTLRenderPipelineState> ps, NSError *e) {
                                          if (!ps) LOGE("mgl: pipeline (shaders %u, %u): %s", vs, fs, e.localizedDescription.UTF8String);
                                          pthread_mutex_lock(&pipe_lock);
                                          s->ps = ps;
                                          s->failed = !ps;
                                          s->pending = false;
                                          pthread_mutex_unlock(&pipe_lock);
                                        }];
            return nil;
        }
        if (!memcmp(&s->key, k, sizeof *k)) {
            pthread_mutex_lock(&pipe_lock);
            id<MTLRenderPipelineState> ps = s->ps;
            pthread_mutex_unlock(&pipe_lock);
            return ps;
        }
    }
    return nil; // not reached: the table is never more than half full
}

// --- depth/stencil state -------------------------------------------------------------------------
static MTLStencilOperation stencil_op(GLenum o) {
    switch (o) {
    case GL_ZERO: return MTLStencilOperationZero;
    case GL_REPLACE: return MTLStencilOperationReplace;
    case GL_INCR: return MTLStencilOperationIncrementClamp;
    case GL_DECR: return MTLStencilOperationDecrementClamp;
    case GL_INVERT: return MTLStencilOperationInvert;
    case GL_INCR_WRAP: return MTLStencilOperationIncrementWrap;
    case GL_DECR_WRAP: return MTLStencilOperationDecrementWrap;
    default: return MTLStencilOperationKeep;
    }
}

struct ds_key {
    uint8_t depth_on, depth_func, depth_write, stencil_on;
    uint8_t sfunc[2], sfail[2], szfail[2], szpass[2];
    uint8_t vmask[2], wmask[2];
};
static NSMutableDictionary<NSData *, id<MTLDepthStencilState>> *ds_cache;

static id<MTLDepthStencilState> depth_stencil(struct mgl_ctx *c, bool has_depth, bool has_stencil) {
    struct ds_key k = {0};
    k.depth_on = c->depth_test && has_depth;
    k.depth_func = k.depth_on ? (uint8_t)(c->depth_func - GL_NEVER) : MTLCompareFunctionAlways;
    k.depth_write = k.depth_on && c->depth_mask;
    k.stencil_on = c->stencil_test && has_stencil;
    if (k.stencil_on)
        for (int f = 0; f < 2; f++) {
            k.sfunc[f] = (uint8_t)(c->stencil_func[f] - GL_NEVER);
            k.sfail[f] = stencil_op(c->stencil_fail[f]);
            k.szfail[f] = stencil_op(c->stencil_zfail[f]);
            k.szpass[f] = stencil_op(c->stencil_zpass[f]);
            k.vmask[f] = (uint8_t)c->stencil_vmask[f];
            k.wmask[f] = (uint8_t)c->stencil_wmask[f];
        }
    NSData *key = [NSData dataWithBytes:&k length:sizeof k];
    if (!ds_cache) ds_cache = [NSMutableDictionary new];
    id<MTLDepthStencilState> s = ds_cache[key];
    if (s) return s;
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = (MTLCompareFunction)k.depth_func;
    d.depthWriteEnabled = k.depth_write;
    if (k.stencil_on) {
        MTLStencilDescriptor *sd[2] = {[MTLStencilDescriptor new], [MTLStencilDescriptor new]};
        for (int f = 0; f < 2; f++) {
            sd[f].stencilCompareFunction = (MTLCompareFunction)k.sfunc[f];
            sd[f].stencilFailureOperation = (MTLStencilOperation)k.sfail[f];
            sd[f].depthFailureOperation = (MTLStencilOperation)k.szfail[f];
            sd[f].depthStencilPassOperation = (MTLStencilOperation)k.szpass[f];
            sd[f].readMask = k.vmask[f];
            sd[f].writeMask = k.wmask[f];
        }
        d.frontFaceStencil = sd[0];
        d.backFaceStencil = sd[1];
    }
    s = [mgl_dev newDepthStencilStateWithDescriptor:d];
    ds_cache[key] = s;
    return s;
}

// --- vertex input ----------------------------------------------------------------------------
static MTLVertexFormat vertex_format(const struct mgl_attrib *a, int *bytes) {
    int n = a->size == GL_BGRA ? 4 : a->size;
    switch (a->type) {
    case GL_FLOAT:
        *bytes = 4 * n;
        return n == 1 ? MTLVertexFormatFloat : n == 2 ? MTLVertexFormatFloat2 : n == 3 ? MTLVertexFormatFloat3 : MTLVertexFormatFloat4;
    case GL_HALF_FLOAT_ARB:
        *bytes = 2 * n;
        return n == 1 ? MTLVertexFormatHalf : n == 2 ? MTLVertexFormatHalf2 : n == 3 ? MTLVertexFormatHalf3 : MTLVertexFormatHalf4;
    case GL_UNSIGNED_BYTE:
        *bytes = n;
        if (a->size == GL_BGRA) return MTLVertexFormatUChar4Normalized_BGRA;
        if (a->norm)
            return n == 1 ? MTLVertexFormatUCharNormalized : n == 2 ? MTLVertexFormatUChar2Normalized
                   : n == 3 ? MTLVertexFormatUChar3Normalized : MTLVertexFormatUChar4Normalized;
        return n == 1 ? MTLVertexFormatUChar : n == 2 ? MTLVertexFormatUChar2 : n == 3 ? MTLVertexFormatUChar3 : MTLVertexFormatUChar4;
    case GL_BYTE:
        *bytes = n;
        if (a->norm)
            return n == 1 ? MTLVertexFormatCharNormalized : n == 2 ? MTLVertexFormatChar2Normalized
                   : n == 3 ? MTLVertexFormatChar3Normalized : MTLVertexFormatChar4Normalized;
        return n == 1 ? MTLVertexFormatChar : n == 2 ? MTLVertexFormatChar2 : n == 3 ? MTLVertexFormatChar3 : MTLVertexFormatChar4;
    case GL_UNSIGNED_SHORT:
        *bytes = 2 * n;
        if (a->norm)
            return n == 1 ? MTLVertexFormatUShortNormalized : n == 2 ? MTLVertexFormatUShort2Normalized
                   : n == 3 ? MTLVertexFormatUShort3Normalized : MTLVertexFormatUShort4Normalized;
        return n == 1 ? MTLVertexFormatUShort : n == 2 ? MTLVertexFormatUShort2 : n == 3 ? MTLVertexFormatUShort3 : MTLVertexFormatUShort4;
    case GL_SHORT:
        *bytes = 2 * n;
        if (a->norm)
            return n == 1 ? MTLVertexFormatShortNormalized : n == 2 ? MTLVertexFormatShort2Normalized
                   : n == 3 ? MTLVertexFormatShort3Normalized : MTLVertexFormatShort4Normalized;
        return n == 1 ? MTLVertexFormatShort : n == 2 ? MTLVertexFormatShort2 : n == 3 ? MTLVertexFormatShort3 : MTLVertexFormatShort4;
    }
    static int warned;
    if (warned++ < 8) LOGE("mgl: vertex attribute type %#x size %d normalized %d not supported", a->type, a->size, a->norm);
    *bytes = 0;
    return MTLVertexFormatInvalid;
}

// Binds vertex buffers and fills the layout part of the pipeline key. Client
// arrays (no buffer) are copied: count = vertices needed (first + count).
static bool bind_vertices(id<MTLRenderCommandEncoder> enc, struct mgl_shader *vp, struct mgl_attrib *attrs,
                          float (*cur)[4], struct vtx_layout *vl, uint32_t vertices) {
    memset(vl, 0, sizeof *vl);
    for (int i = 0; i < MGL_ATTRIBS; i++) {
        if (!(vp->info.attribs >> i & 1)) continue;
        struct mgl_attrib *a = &attrs[i];
        if (!a->enabled) {
            vl->fmt[i] = MTLVertexFormatFloat4;
            vl->stride[i] = 16;
            vl->step[i] = MTLVertexStepFunctionConstant;
            [enc setVertexBytes:cur[i] length:16 atIndex:i];
            continue;
        }
        int bytes;
        MTLVertexFormat f = vertex_format(a, &bytes);
        if (f == MTLVertexFormatInvalid) return false;
        int stride = a->stride ? a->stride : bytes;
        vl->fmt[i] = (uint8_t)f;
        vl->stride[i] = (uint16_t)stride;
        vl->step[i] = a->divisor ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
        vl->rate[i] = a->divisor ? a->divisor : 1;
        if (a->buf) {
            struct mgl_buf *b = mgl_buf_get(a->buf, false);
            if (!b || !b->b) return false;
            if (a->ptr & 3) {
                static int warned;
                if (warned++ < 4) LOGE("mgl: unaligned vertex offset %#x", a->ptr);
                return false;
            }
            [enc setVertexBuffer:b->b offset:a->ptr atIndex:i];
            b->busy = mgl_serial;
        } else {
            uint32_t len = vertices ? (vertices - 1) * stride + bytes : bytes;
            if (len <= 4096) {
                [enc setVertexBytes:g2h(a->ptr) length:len atIndex:i];
            } else {
                id<MTLBuffer> tmp = [mgl_dev newBufferWithBytes:g2h(a->ptr) length:len options:MTLResourceStorageModeShared];
                [enc setVertexBuffer:tmp offset:0 atIndex:i];
            }
        }
    }
    return true;
}

// --- textures for a draw ---------------------------------------------------------------------
static id<MTLTexture> dummy_tex(MTLTextureType type, bool depth) {
    static id<MTLTexture> d2, dc, d3, dd;
    id<MTLTexture> __strong *slot = depth ? &dd : type == MTLTextureTypeCube ? &dc : type == MTLTextureType3D ? &d3 : &d2;
    if (!*slot) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = type;
        td.pixelFormat = depth ? MTLPixelFormatDepth32Float : MTLPixelFormatRGBA8Unorm;
        td.width = td.height = 1;
        td.storageMode = depth ? MTLStorageModePrivate : MTLStorageModeShared;
        *slot = [mgl_dev newTextureWithDescriptor:td];
        if (!depth) {
            static const uint8_t black[4] = {0, 0, 0, 255};
            for (int f = 0; f < (type == MTLTextureTypeCube ? 6 : 1); f++)
                [*slot replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:f withBytes:black bytesPerRow:4
                       bytesPerImage:4];
        }
    }
    return *slot;
}

static id<MTLSamplerState> dummy_sampler(bool compare) {
    static id<MTLSamplerState> s, sc;
    if (!s) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        s = [mgl_dev newSamplerStateWithDescriptor:d];
        d.compareFunction = MTLCompareFunctionLessEqual;
        sc = [mgl_dev newSamplerStateWithDescriptor:d];
    }
    return compare ? sc : s;
}

static void bind_textures(struct mgl_ctx *c, id<MTLRenderCommandEncoder> enc, struct mgl_shader *fp) {
    for (int u = 0; u < MGL_UNITS; u++) {
        uint8_t kind = fp->info.tex[u];
        if (!kind) continue;
        GLuint n = kind == ARB_TEX_CUBE ? c->texcube[u] : kind == ARB_TEX_3D ? c->tex3d[u] : c->tex2d[u];
        struct mgl_tex *t = mgl_tex_get(n, false);
        MTLTextureType want = kind == ARB_TEX_CUBE ? MTLTextureTypeCube : kind == ARB_TEX_3D ? MTLTextureType3D : MTLTextureType2D;
        bool shadow = kind == ARB_TEX_SHADOW2D;
        if (t && t->t && t->t.textureType == want && (!shadow || t->depth)) {
            [enc setFragmentTexture:t->t atIndex:u];
            [enc setFragmentSamplerState:mgl_sampler(t, shadow) atIndex:u];
            t->busy = mgl_serial;
        } else {
            [enc setFragmentTexture:dummy_tex(want, shadow) atIndex:u];
            [enc setFragmentSamplerState:dummy_sampler(shadow) atIndex:u];
        }
    }
}

// --- draws -----------------------------------------------------------------------------------
static int warn_once(const char *what) {
    static const char *seen[64];
    for (int i = 0; i < 64; i++) {
        if (seen[i] == what) return 0;
        if (!seen[i]) {
            seen[i] = what;
            LOGE("mgl: %s", what);
            return 1;
        }
    }
    return 0;
}

static MTLPrimitiveType prim_type(GLenum mode, bool *ok) {
    *ok = true;
    switch (mode) {
    case GL_POINTS: return MTLPrimitiveTypePoint;
    case GL_LINES: return MTLPrimitiveTypeLine;
    case GL_LINE_STRIP: return MTLPrimitiveTypeLineStrip;
    case GL_TRIANGLES: return MTLPrimitiveTypeTriangle;
    case GL_TRIANGLE_STRIP: return MTLPrimitiveTypeTriangleStrip;
    default: *ok = false; return MTLPrimitiveTypeTriangle;
    }
}

static void bind_constants(id<MTLRenderCommandEncoder> enc, bool vertex, const float (*local)[4], int nlocal,
                           const float (*env)[4], int nenv) {
    static const float zero[4];
    const void *lp = nlocal ? (const void *)local : zero, *ep = nenv ? (const void *)env : zero;
    NSUInteger ll = nlocal ? 16 * nlocal : 16, el = nenv ? 16 * nenv : 16;
    if (vertex) {
        [enc setVertexBytes:lp length:ll atIndex:20];
        [enc setVertexBytes:ep length:el atIndex:21];
    } else {
        [enc setFragmentBytes:lp length:ll atIndex:0];
        [enc setFragmentBytes:ep length:el atIndex:1];
    }
}

// Common draw setup; returns the encoder ready for the draw call, or nil to skip.
static id<MTLRenderCommandEncoder> prepare_draw(struct mgl_ctx *c, uint32_t vertices) {
    struct mgl_prog *vp = c->vp_on ? mgl_prog_get(c->vp, false) : NULL;
    struct mgl_prog *fp = c->fp_on ? mgl_prog_get(c->fp, false) : NULL;
    // disabled stages run generated fixed-function programs (mgl_ff.m)
    bool ff_vertex = !vp;
    if (!vp) vp = mgl_ff_vertex(c);
    if (!fp) fp = mgl_ff_fragment(c);
    if (!vp || !fp) return STAT(skip_ff), nil;
    if (ff_vertex || !c->fp_on) STAT(ff);
    struct mgl_shader *vs = vp->sh, *fs = fp->sh;
    uint64_t tw = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!vs || !fs || !mgl_shader_ready(vs) || !mgl_shader_ready(fs)) return STAT(skip_prog), nil;
    tw = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tw;
    if (tw > 20000000) LOGI("mgl: draw waited %.1f ms for shaders %u/%u", tw / 1e6, vs->serial, fs->serial);
    id<MTLRenderCommandEncoder> enc = pass_for_draw(c);
    if (!enc) return STAT(skip_target), nil;
    const struct mgl_target *t = &c->cur;

    struct pipe_key k;
    memset(&k, 0, sizeof k);
    if (!bind_vertices(enc, vs, ff_vertex ? c->ff_attr : c->attr, ff_vertex ? c->ff_cur : c->cur_attr, &k.vl, vertices))
        return STAT(skip_vtx), nil;
    k.vp = vs->serial, k.fp = fs->serial;
    for (int i = 0; i < MGL_COLOR_ATTS; i++) {
        k.color_pf[i] = t->color[i] ? (uint16_t)t->color[i].pixelFormat : 0;
        k.mask[i] = c->color_mask[i];
    }
    k.depth_pf = t->depth ? (uint16_t)t->depth.pixelFormat : 0;
    k.stencil_pf = t->stencil ? (uint16_t)t->stencil.pixelFormat : 0;
    k.samples = (uint8_t)t->samples;
    k.alpha_func = c->alpha_test ? (uint8_t)(c->alpha_func - GL_NEVER) : 7;
    k.alpha_to_coverage = c->alpha_to_coverage;
    k.blend = c->blend;
    if (c->blend) {
        k.bsrc_rgb = c->blend_src_rgb, k.bdst_rgb = c->blend_dst_rgb, k.bsrc_a = c->blend_src_a, k.bdst_a = c->blend_dst_a;
        k.beq_rgb = c->blend_eq_rgb, k.beq_a = c->blend_eq_a;
    }
    uint64_t tp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    id<MTLRenderPipelineState> ps = pipeline(c, vs, fs, &k);
    tp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tp;
    if (tp > 20000000) LOGI("mgl: pipeline for shaders %u/%u took %.1f ms", vs->serial, fs->serial, tp / 1e6);
    if (!ps) return STAT(skip_pipe), nil;
    if (ps != c->enc_pipe) [enc setRenderPipelineState:ps], c->enc_pipe = ps;
    id<MTLDepthStencilState> ds = depth_stencil(c, t->depth != nil, t->stencil != nil);
    if (ds != c->enc_ds) [enc setDepthStencilState:ds], c->enc_ds = ds;
    if (c->stencil_test) [enc setStencilFrontReferenceValue:c->stencil_ref[0] & 0xff backReferenceValue:c->stencil_ref[1] & 0xff];
    if (c->blend) [enc setBlendColorRed:c->blend_color[0] green:c->blend_color[1] blue:c->blend_color[2] alpha:c->blend_color[3]];

    // GL's front face is counter-clockwise in its window space; rendering flips y
    [enc setFrontFacingWinding:c->front_face == GL_CCW ? MTLWindingClockwise : MTLWindingCounterClockwise];
    [enc setCullMode:!c->cull ? MTLCullModeNone : c->cull_mode == GL_FRONT ? MTLCullModeFront
                     : c->cull_mode == GL_BACK ? MTLCullModeBack : MTLCullModeNone];
    if (c->cull && c->cull_mode == GL_FRONT_AND_BACK) return nil;
    [enc setViewport:(MTLViewport){c->viewport[0], c->viewport[1], c->viewport[2], c->viewport[3], c->depth_near, c->depth_far}];
    MTLScissorRect sr = {0, 0, (NSUInteger)t->w, (NSUInteger)t->h};
    if (c->scissor_test) {
        int x0 = c->scissor[0] < 0 ? 0 : c->scissor[0], y0 = c->scissor[1] < 0 ? 0 : c->scissor[1];
        int x1 = c->scissor[0] + c->scissor[2], y1 = c->scissor[1] + c->scissor[3];
        if (x1 > t->w) x1 = t->w;
        if (y1 > t->h) y1 = t->h;
        if (x1 <= x0 || y1 <= y0) return STAT(skip_scissor), nil; // nothing to draw
        sr = (MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)};
    }
    [enc setScissorRect:sr];
    if (c->poly_offset) [enc setDepthBias:c->poly_units slopeScale:c->poly_factor clamp:0];
    else [enc setDepthBias:0 slopeScale:0 clamp:0];

    bind_constants(enc, true, (const float(*)[4])vp->local, vs->info.locals, (const float(*)[4])c->vp_env, vs->info.envs);
    bind_constants(enc, false, (const float(*)[4])fp->local, fs->info.locals, (const float(*)[4])c->fp_env, fs->info.envs);
    float st[4] = {c->alpha_ref, 0, 0, 0};
    [enc setFragmentBytes:st length:16 atIndex:2];
    bind_textures(c, enc, fs);
    c->enc_drawn = true;
    STAT(draws);
    return enc;
}

static void draw_arrays(struct mgl_ctx *c, GLenum mode, GLint first, GLsizei count, GLsizei instances) {
    bool ok;
    MTLPrimitiveType pt = prim_type(mode, &ok);
    if (!ok) {
        warn_once("draw mode not supported (fan/quads)");
        return;
    }
    if (count <= 0 || instances <= 0) return;
    @autoreleasepool {
        id<MTLRenderCommandEncoder> enc = prepare_draw(c, first + count);
        if (!enc) return;
        [enc drawPrimitives:pt vertexStart:first vertexCount:count instanceCount:instances];
    }
}

static void draw_elements(struct mgl_ctx *c, GLenum mode, GLsizei count, GLenum type, gaddr_t indices, GLsizei instances,
                          GLint base_vertex) {
    bool ok;
    MTLPrimitiveType pt = prim_type(mode, &ok);
    if (!ok) {
        warn_once("draw mode not supported (fan/quads)");
        return;
    }
    if (count <= 0 || instances <= 0) return;
    int isize = type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 1;
    @autoreleasepool {
        struct mgl_buf *ib = c->elem_buf ? mgl_buf_get(c->elem_buf, false) : NULL;
        const uint8_t *idx = ib ? mgl_buf_ptr(ib, indices) : g2h(indices);
        if (!idx) return;
        // client vertex arrays need the highest index
        uint32_t vertices = 0;
        bool client = false;
        struct mgl_attrib *attrs = c->vp_on ? c->attr : c->ff_attr;
        for (int i = 0; i < MGL_ATTRIBS; i++)
            if (attrs[i].enabled && !attrs[i].buf) client = true;
        if (client) {
            for (GLsizei i = 0; i < count; i++) {
                uint32_t v = isize == 4 ? ((const uint32_t *)idx)[i] : isize == 2 ? ((const uint16_t *)idx)[i] : idx[i];
                if (v + 1 > vertices) vertices = v + 1;
            }
            vertices += base_vertex > 0 ? base_vertex : 0;
        }
        id<MTLRenderCommandEncoder> enc = prepare_draw(c, vertices);
        if (!enc) return;
        id<MTLBuffer> buf;
        NSUInteger off = 0;
        if (ib && isize > 1 && !(indices % isize)) {
            buf = ib->b, off = indices;
            ib->busy = mgl_serial;
        } else {
            // client indices, byte indices or misaligned offsets: copy (bytes become shorts)
            size_t n = (size_t)count * (isize == 1 ? 2 : isize);
            buf = [mgl_dev newBufferWithLength:n options:MTLResourceStorageModeShared];
            if (isize == 1)
                for (GLsizei i = 0; i < count; i++) ((uint16_t *)buf.contents)[i] = idx[i];
            else memcpy(buf.contents, idx, n);
        }
        [enc drawIndexedPrimitives:pt indexCount:count
                         indexType:isize == 4 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                       indexBuffer:buf indexBufferOffset:off instanceCount:instances baseVertex:base_vertex baseInstance:0];
    }
}

MGL_THUNK(glDrawArrays) { draw_arrays(mgl_cur(), ARG(0), ARGI(1), ARGI(2), 1); }
MGL_THUNK(glDrawArraysInstanced) { draw_arrays(mgl_cur(), ARG(0), ARGI(1), ARGI(2), ARGI(3)); }
MGL_THUNK(glDrawElements) { draw_elements(mgl_cur(), ARG(0), ARGI(1), ARG(2), ARG(3), 1, 0); }
MGL_THUNK(glDrawElementsBaseVertex) { draw_elements(mgl_cur(), ARG(0), ARGI(1), ARG(2), ARG(3), 1, ARGI(4)); }
MGL_THUNK(glDrawElementsInstanced) { draw_elements(mgl_cur(), ARG(0), ARGI(1), ARG(2), ARG(3), ARGI(4), 0); }
MGL_THUNK(glDrawElementsInstancedBaseVertex) {
    draw_elements(mgl_cur(), ARG(0), ARGI(1), ARG(2), ARG(3), ARGI(4), ARGI(5));
}
MGL_THUNK(glDrawRangeElements) { draw_elements(mgl_cur(), ARG(0), ARGI(3), ARG(4), ARG(5), 1, 0); }

// --- blits -----------------------------------------------------------------------------------
static NSString *const blit_src =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 pos [[position]]; float2 uv; };\n"
     "vertex V blit_vs(uint vid [[vertex_id]], constant float4 &rect [[buffer(0)]]) {\n"
     "  float2 p = float2(float(vid & 1), float(vid >> 1));\n"
     "  V o; o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0); o.pos.y = -o.pos.y;\n"
     "  o.uv = mix(rect.xy, rect.zw, p); return o; }\n"
     "fragment float4 blit_fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
     "  return t.sample(s, in.uv, level(0)); }\n";

// Draws src (normalized rect x0,y0,x1,y1 in texture coordinates; row 0 =
// bottom) into dst_rect (pixels x0,y0,x1,y1). flip_dst_rows: dst is a drawable
// (row 0 at the top); it is cleared to black first (letterbox bars).
void mgl_blit_quad(struct mgl_ctx *c, id<MTLTexture> src, int src_level, const float src_rect[4], id<MTLTexture> dst,
                   const int dst_rect[4], bool linear, bool flip_dst_rows) {
    static id<MTLLibrary> lib;
    static NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *ps_cache;
    static id<MTLSamplerState> s_lin, s_near;
    if (!lib) {
        NSError *e = nil;
        lib = [mgl_dev newLibraryWithSource:blit_src options:nil error:&e];
        if (!lib) {
            LOGE("mgl: blit shader: %s", e.localizedDescription.UTF8String);
            return;
        }
        ps_cache = [NSMutableDictionary new];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        s_near = [mgl_dev newSamplerStateWithDescriptor:sd];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        s_lin = [mgl_dev newSamplerStateWithDescriptor:sd];
    }
    id<MTLRenderPipelineState> ps = ps_cache[@(dst.pixelFormat)];
    if (!ps) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"blit_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"blit_fs"];
        pd.colorAttachments[0].pixelFormat = dst.pixelFormat;
        NSError *e = nil;
        ps = [mgl_dev newRenderPipelineStateWithDescriptor:pd error:&e];
        if (!ps) {
            LOGE("mgl: blit pipeline: %s", e.localizedDescription.UTF8String);
            return;
        }
        ps_cache[@(dst.pixelFormat)] = ps;
    }
    mgl_end_pass(c);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst;
    rp.colorAttachments[0].loadAction = flip_dst_rows ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [mgl_cmdbuf(c) renderCommandEncoderWithDescriptor:rp];
    [enc setRenderPipelineState:ps];
    // the quad spans the viewport; its v runs from src y0 (bottom) to y1
    float rect[4] = {src_rect[0], src_rect[1], src_rect[2], src_rect[3]};
    int x0 = dst_rect[0], y0 = dst_rect[1], x1 = dst_rect[2], y1 = dst_rect[3];
    double vy = y0, vh = y1 - y0;
    if (flip_dst_rows) vy = (double)dst.height - y0, vh = -(double)(y1 - y0);
    [enc setViewport:(MTLViewport){x0, vy, x1 - x0, vh, 0, 1}];
    [enc setVertexBytes:rect length:16 atIndex:0];
    id<MTLTexture> view = src;
    if (src_level || src.textureType != MTLTextureType2D)
        view = [src newTextureViewWithPixelFormat:src.pixelFormat textureType:MTLTextureType2D
                                           levels:NSMakeRange(src_level, 1) slices:NSMakeRange(0, 1)];
    [enc setFragmentTexture:view atIndex:0];
    [enc setFragmentSamplerState:linear ? s_lin : s_near atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
}

MGL_THUNK(glBlitFramebuffer) {
    struct mgl_ctx *c = mgl_cur();
    int s[4] = {ARGI(0), ARGI(1), ARGI(2), ARGI(3)}, d[4] = {ARGI(4), ARGI(5), ARGI(6), ARGI(7)};
    GLbitfield mask = ARG(8);
    GLenum filter = ARG(9);
    struct mgl_target rt, dt;
    if (!mgl_fbo_target(c, c->read_fbo, false, &rt) || !mgl_fbo_target(c, c->draw_fbo, true, &dt)) return;
    @autoreleasepool {
        // a clear waiting for the destination happens before the blit
        if (c->pending_clear.on) pass_for_draw(c);
        if (mask & GL_COLOR_BUFFER_BIT) {
            id<MTLTexture> src = rt.color[0];
            if (src && src.textureType == MTLTextureType2DMultisample) {
                warn_once("blit from a multisampled framebuffer not supported");
            } else if (src) {
                float sr[4] = {(float)s[0] / src.width, (float)s[1] / src.height, (float)s[2] / src.width,
                               (float)s[3] / src.height};
                for (int i = 0; i < MGL_COLOR_ATTS; i++)
                    if (dt.color[i]) mgl_blit_quad(c, src, rt.color_level[0], sr, dt.color[i], d, filter == GL_LINEAR, false);
            }
        }
        if (mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
            id<MTLTexture> sd = rt.depth ? rt.depth : rt.stencil, dd = dt.depth ? dt.depth : dt.stencil;
            if (sd && dd && sd.pixelFormat == dd.pixelFormat && s[2] - s[0] == d[2] - d[0] && s[3] - s[1] == d[3] - d[1] &&
                sd.sampleCount == dd.sampleCount) {
                mgl_end_pass(c);
                id<MTLBlitCommandEncoder> be = [mgl_cmdbuf(c) blitCommandEncoder];
                [be copyFromTexture:sd sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(s[0], s[1], 0)
                         sourceSize:MTLSizeMake(s[2] - s[0], s[3] - s[1], 1) toTexture:dd destinationSlice:0
                   destinationLevel:0 destinationOrigin:MTLOriginMake(d[0], d[1], 0)];
                [be endEncoding];
            } else if (sd && dd) {
                warn_once("depth/stencil blit with scaling or format change not supported");
            }
        }
    }
}

// --- present ---------------------------------------------------------------------------------
void mgl_view_attached(CGLContextObj cgl, NSView *view); // main thread
struct mgl_ctx *mgl_ctx_for(CGLContextObj g);

// Main thread: the layer covers the view; the drawable has the view's pixel size
// (the image is scaled into it at present, so the window can have any size).
static void layer_size(struct mgl_ctx *c, NSView *view) {
    CGFloat scale = view.window ? view.window.backingScaleFactor : 2;
    NSRect b = view.bounds;
    [CATransaction begin];
    [CATransaction setDisableActions:YES]; // no implicit animation while resizing
    c->layer.frame = b;
    c->layer.contentsScale = scale;
    [CATransaction commit];
    int w = (int)(b.size.width * scale), h = (int)(b.size.height * scale);
    if (w > 0 && h > 0) {
        c->layer.drawableSize = CGSizeMake(w, h);
        c->view_w = w, c->view_h = h;
    }
}

extern void cb_set_game_window(NSWindow *w); // carbon_event.m: mouse mapping for letterboxing
extern void cb_set_game_aspect(double aspect);

// NSOpenGLContext -setView: / -update (objc_msg.m): put a CAMetalLayer on the
// view; the OpenGL surface underneath is never presented. The view follows the
// window (resizing, fullscreen); the layer follows the view.
void mgl_view_attached(CGLContextObj cgl, NSView *view) {
    if (!mgl_enabled || !view) return;
    mgl_init();
    // the context may not have been made current yet
    struct mgl_ctx *c = mgl_ctx_for(cgl);
    if (!c) {
        CGLContextObj prev = CGLGetCurrentContext();
        CGLSetCurrentContext(cgl);
        c = mgl_cur();
        CGLSetCurrentContext(prev);
    }
    if (!c->layer) {
        CAMetalLayer *l = [CAMetalLayer layer];
        l.device = mgl_dev;
        l.pixelFormat = MTLPixelFormatBGRA8Unorm;
        l.framebufferOnly = NO;
        l.displaySyncEnabled = NO;
        l.maximumDrawableCount = 3;
        l.zPosition = 1000;
        l.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        l.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        view.wantsLayer = YES;
        [view.layer addSublayer:l];
        c->layer = l;
        view.postsFrameChangedNotifications = YES;
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        __weak NSView *weak_view = view;
        void (^resized)(NSNotification *) = ^(NSNotification *n) {
          NSView *v = weak_view;
          if (v) layer_size(c, v);
        };
        [nc addObserverForName:NSViewFrameDidChangeNotification object:view queue:nil usingBlock:resized];
        [nc addObserverForName:NSWindowDidResizeNotification object:nil queue:nil usingBlock:resized];
        [nc addObserverForName:NSWindowDidChangeBackingPropertiesNotification object:nil queue:nil usingBlock:resized];
        LOGI("mgl: Metal layer on %s %p (%gx%g points, window content %gx%g)", object_getClassName(view),
             (__bridge void *)view, view.bounds.size.width, view.bounds.size.height,
             view.window.contentView.bounds.size.width, view.window.contentView.bounds.size.height);
    }
    if (view.window) cb_set_game_window(view.window);
    layer_size(c, view);
}

// Where the image goes in a drawable of dw x dh: as large as fits, aspect kept,
// centred (black bars on the remaining sides).
static void letterbox(int fw, int fh, int dw, int dh, int r[4]) {
    double s = fmin((double)dw / fw, (double)dh / fh);
    int w = (int)lround(fw * s), h = (int)lround(fh * s);
    r[0] = (dw - w) / 2, r[1] = (dh - h) / 2, r[2] = r[0] + w, r[3] = r[1] + h;
}

// Autoplay (DXH_AUTOPLAY "dshot"): a copy of the next presented drawable, RGBA, top row first.
static struct dshot {
    dispatch_semaphore_t done;
    uint8_t *px;
    int w, h;
} *_Atomic dshot_req;

uint8_t *mgl_capture_drawable(int *w, int *h, double timeout) {
    if (!mgl_enabled) return NULL;
    struct dshot *r = calloc(1, sizeof *r);
    r->done = dispatch_semaphore_create(0);
    struct dshot *none = NULL;
    if (!atomic_compare_exchange_strong(&dshot_req, &none, r)) {
        free(r);
        return NULL;
    }
    if (dispatch_semaphore_wait(r->done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout * 1e9)))) {
        struct dshot *mine = r;
        if (atomic_compare_exchange_strong(&dshot_req, &mine, NULL)) {
            free(r);
            return NULL;
        }
        dispatch_semaphore_wait(r->done, DISPATCH_TIME_FOREVER);
    }
    uint8_t *px = r->px;
    *w = r->w, *h = r->h;
    free(r);
    return px;
}

static void dshot_capture(struct mgl_ctx *c, id<MTLTexture> t, struct dshot *req) {
    int w = (int)t.width, h = (int)t.height;
    id<MTLBuffer> buf = [mgl_dev newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> be = [mgl_cmdbuf(c) blitCommandEncoder];
    [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:buf destinationOffset:0 destinationBytesPerRow:(NSUInteger)w * 4 destinationBytesPerImage:(NSUInteger)w * h * 4];
    [be endEncoding];
    mgl_submit(c, true);
    uint8_t *px = malloc((size_t)w * h * 4);
    const uint8_t *s = buf.contents;
    for (size_t i = 0; i < (size_t)w * h; i++)
        px[4 * i] = s[4 * i + 2], px[4 * i + 1] = s[4 * i + 1], px[4 * i + 2] = s[4 * i], px[4 * i + 3] = 255;
    req->px = px, req->w = w, req->h = h;
    dispatch_semaphore_signal(req->done);
}

// Stall watchdog (stall.c): a few times per second a thumbnail of the default
// framebuffer is compared with the previous one, once the GPU is done with it.
#define THUMB_W 160
#define THUMB_H 90
static void picture_sample(struct mgl_ctx *c) {
    static id<MTLTexture> thumb;
    static _Atomic bool busy;
    static uint64_t last;
    static uint8_t prev[THUMB_W * THUMB_H * 4];
    static bool have_prev;
    if (!stall_enabled() || !c->fb_color || atomic_load(&busy)) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last < 250000000ull) return;
    last = now;
    if (!thumb) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:THUMB_W height:THUMB_H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        thumb = [mgl_dev newTextureWithDescriptor:td];
        if (!thumb) return;
    }
    atomic_store(&busy, true);
    float sr[4] = {0, 0, 1, 1};
    int dr[4] = {0, 0, THUMB_W, THUMB_H};
    mgl_blit_quad(c, c->fb_color, 0, sr, thumb, dr, true, false);
    id<MTLTexture> t = thumb;
    [mgl_cmdbuf(c) addCompletedHandler:^(id<MTLCommandBuffer> cb) {
      static uint8_t px[THUMB_W * THUMB_H * 4];
      [t getBytes:px bytesPerRow:THUMB_W * 4 fromRegion:MTLRegionMake2D(0, 0, THUMB_W, THUMB_H) mipmapLevel:0];
      int maxd = 0;
      for (size_t i = 0; i < sizeof px; i++) {
          int d = px[i] - prev[i];
          if (d < 0) d = -d;
          if (d > maxd) maxd = d;
      }
      bool changed = !have_prev || maxd > 2; // a few levels: dithering or GPU float noise is not motion
      memcpy(prev, px, sizeof px);
      have_prev = true;
      stall_picture(changed);
      atomic_store(&busy, false);
    }];
}

// Stall watchdog report: what the renderer is doing (read without locks, the
// numbers may be a moment apart).
void mgl_diag_log(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (struct mgl_ctx *c = mgl_ctx_list(); c; c = c->next) {
        char cb[64] = "none";
        if (c->cb) snprintf(cb, sizeof cb, "open for %.1f ms", (now - c->cb_since) / 1e6);
        LOGE("stall: mgl ctx %p: command buffer %s, encoder %s, pending clear %s, draw fbo %u, read fbo %u", (void *)c->cgl,
             cb, c->enc ? "open" : "none", c->pending_clear.on ? "yes" : "no", c->draw_fbo, c->read_fbo);
    }
    int building = 0;
    pthread_mutex_lock(&pipe_lock);
    for (uint32_t i = 0; i < pipe_slots; i++)
        if (pipes[i] && pipes[i]->pending) building++;
    pthread_mutex_unlock(&pipe_lock);
    LOGE("stall: mgl serial %llu, completed %llu, command buffers in flight %d (of 3), pipelines being built %d, "
         "recorded pipelines left %d",
         (unsigned long long)mgl_serial, (unsigned long long)atomic_load(&mgl_completed), atomic_load(&in_flight), building,
         atomic_load(&warm_n));
    LOGE("stall: mgl last second: %s", last_stats);
}

extern void gl_frame_presented(uint64_t flush_ns); // gl_cgl.c: fps statistics, frame counter
struct glshot;
extern struct glshot *gl_shot_take(void);
extern void gl_shot_done(struct glshot *s, int w, int h, uint8_t *px);

// Copies the default framebuffer into RGBA pixels, bottom row first (autoplay screenshots).
static void capture(struct mgl_ctx *c, struct glshot *req) {
    id<MTLTexture> t = c->fb_color;
    int w = (int)t.width, h = (int)t.height;
    id<MTLBuffer> buf = [mgl_dev newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
    mgl_end_pass(c);
    id<MTLBlitCommandEncoder> be = [mgl_cmdbuf(c) blitCommandEncoder];
    [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:buf destinationOffset:0 destinationBytesPerRow:(NSUInteger)w * 4 destinationBytesPerImage:(NSUInteger)w * h * 4];
    [be endEncoding];
    mgl_submit(c, true);
    uint8_t *px = malloc((size_t)w * h * 4);
    const uint8_t *s = buf.contents;
    for (size_t i = 0; i < (size_t)w * h; i++)
        px[4 * i] = s[4 * i + 2], px[4 * i + 1] = s[4 * i + 1], px[4 * i + 2] = s[4 * i], px[4 * i + 3] = s[4 * i + 3];
    gl_shot_done(req, w, h, px);
}

MGL_THUNK(CGLFlushDrawable) {
    struct mgl_ctx *c = mgl_ctx_for((CGLContextObj)hobj_unwrap(ARG(0)));
    if (!c) c = mgl_cur();
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    @autoreleasepool {
        mgl_pipelines_warm_step();
        if (c->pending_clear.on) pass_for_draw(c);
        mgl_ensure_default_fb(c);
        struct glshot *req = gl_shot_take();
        if (req) capture(c, req);
        id<CAMetalDrawable> d = c->layer ? [c->layer nextDrawable] : nil;
        STAT(presents);
        if (!d) STAT(no_drawable);
        static uint64_t last;
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now - last > 1000000000ull) {
            last = now;
            snprintf(last_stats, sizeof last_stats,
                     "ctx %p layer %p view %dx%d fb %dx%d: %u presents (%u without drawable), %u draws, %u passes, %u "
                     "clears, %u fixed-function; skipped: %u fixed-function, %u program, %u target, %u vertex, %u pipeline, %u scissor",
                     (void *)c->cgl, (__bridge void *)c->layer, c->view_w, c->view_h, (int)c->fb_color.width,
                     (int)c->fb_color.height, mst.presents, mst.no_drawable, mst.draws, mst.passes, mst.clears, mst.ff,
                     mst.skip_ff, mst.skip_prog, mst.skip_target, mst.skip_vtx, mst.skip_pipe, mst.skip_scissor);
            LOGI("mgl: %s", last_stats);
            LOGI("mgl: compiles so far: %llu libraries, %llu shaders, %.1f s", (unsigned long long)mgl_compile_libs,
                 (unsigned long long)mgl_compile_shaders, mgl_compile_ms / 1000.0);
            memset(&mst, 0, sizeof mst);
        }
        picture_sample(c);
        if (d) {
            float sr[4] = {0, 0, 1, 1};
            int fw = (int)c->fb_color.width, fh = (int)c->fb_color.height, dr[4];
            letterbox(fw, fh, (int)d.texture.width, (int)d.texture.height, dr);
            cb_set_game_aspect((double)fw / fh);
            mgl_blit_quad(c, c->fb_color, 0, sr, d.texture, dr, true, true);
            struct dshot *dreq = atomic_exchange(&dshot_req, NULL);
            if (dreq) {
                mgl_end_pass(c);
                dshot_capture(c, d.texture, dreq); // submits; present in a new command buffer
            }
            [mgl_cmdbuf(c) presentDrawable:d];
        }
        mgl_submit(c, false);
    }
    gl_frame_presented(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
    RET(0);
}

MGL_THUNK(CGLSetParameter) {
    // kCGLCPSurfaceBackingSize: the size of the default framebuffer
    if (ARGI(1) == kCGLCPSurfaceBackingSize && ARG(2)) {
        struct mgl_ctx *c = mgl_ctx_for((CGLContextObj)hobj_unwrap(ARG(0)));
        if (!c) c = mgl_cur();
        c->backing_w = (int)gread32(ARG(2)), c->backing_h = (int)gread32(ARG(2) + 4);
        LOGI("mgl: backing size %dx%d", c->backing_w, c->backing_h);
    }
    thunk_original(r->thunk_id)(r);
}

// --- readback --------------------------------------------------------------------------------
MGL_THUNK(glReadPixels) {
    struct mgl_ctx *c = mgl_cur();
    int x = ARGI(0), y = ARGI(1), w = ARGI(2), h = ARGI(3);
    GLenum format = ARG(4), type = ARG(5);
    struct mgl_target t;
    if (!mgl_fbo_target(c, c->read_fbo, false, &t) || !t.color[0] || w <= 0 || h <= 0) return;
    if (!((format == GL_BGRA || format == GL_RGBA) && (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_INT_8_8_8_8_REV)) ||
        t.color[0].pixelFormat != MTLPixelFormatBGRA8Unorm) {
        warn_once("glReadPixels format not supported");
        return;
    }
    @autoreleasepool {
        if (c->pending_clear.on) pass_for_draw(c);
        id<MTLBuffer> buf = [mgl_dev newBufferWithLength:(NSUInteger)w * h * 4 options:MTLResourceStorageModeShared];
        mgl_end_pass(c);
        id<MTLBlitCommandEncoder> be = [mgl_cmdbuf(c) blitCommandEncoder];
        [be copyFromTexture:t.color[0] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x, y, 0)
                 sourceSize:MTLSizeMake(w, h, 1) toBuffer:buf destinationOffset:0 destinationBytesPerRow:(NSUInteger)w * 4
         destinationBytesPerImage:(NSUInteger)w * h * 4];
        [be endEncoding];
        mgl_submit(c, true);
        uint8_t *dst;
        if (c->pack_buf) {
            struct mgl_buf *pb = mgl_buf_get(c->pack_buf, false);
            dst = pb ? mgl_buf_ptr(pb, ARG(6)) : NULL;
        } else {
            dst = g2h(ARG(6));
        }
        if (!dst) return;
        const uint8_t *s = buf.contents;
        size_t row = (size_t)(c->pack_row_len ? c->pack_row_len : w) * 4;
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                const uint8_t *p = s + ((size_t)j * w + i) * 4;
                uint8_t *q = dst + j * row + (size_t)i * 4;
                if (format == GL_BGRA) memcpy(q, p, 4);
                else q[0] = p[2], q[1] = p[1], q[2] = p[0], q[3] = p[3];
            }
    }
}
