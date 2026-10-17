// Metal renderer: device, contexts and GL objects (textures, renderbuffers,
// buffers, programs, framebuffers).
#include "mgl.h"

#include "gmem.h"

#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <stdatomic.h>

id<MTLDevice> mgl_dev;
id<MTLCommandQueue> mgl_queue;

void mgl_init(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        mgl_dev = MTLCreateSystemDefaultDevice();
        mgl_queue = [mgl_dev newCommandQueueWithMaxCommandBufferCount:64];
        LOGI("mgl: device %s", mgl_dev.name.UTF8String);
    });
}

// --- contexts --------------------------------------------------------------------------------
static pthread_mutex_t ctx_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mgl_ctx *ctxs;
static __thread struct mgl_ctx *tls_ctx;
static __thread CGLContextObj tls_cgl;

static void ctx_defaults(struct mgl_ctx *c) {
    for (int i = 0; i < MGL_ATTRIBS; i++) c->cur_attr[i][3] = 1;
    c->blend_src_rgb = c->blend_src_a = GL_ONE;
    c->blend_dst_rgb = c->blend_dst_a = GL_ZERO;
    c->blend_eq_rgb = c->blend_eq_a = GL_FUNC_ADD;
    memset(c->color_mask, MTLColorWriteMaskAll, sizeof c->color_mask);
    c->depth_func = GL_LESS;
    c->depth_mask = true;
    c->depth_far = 1;
    for (int f = 0; f < 2; f++) {
        c->stencil_func[f] = GL_ALWAYS;
        c->stencil_fail[f] = c->stencil_zfail[f] = c->stencil_zpass[f] = GL_KEEP;
        c->stencil_vmask[f] = c->stencil_wmask[f] = ~0u;
    }
    c->cull_mode = GL_BACK;
    c->front_face = GL_CCW;
    c->alpha_func = GL_ALWAYS;
    c->clear_depth = 1;
    c->unpack_align = c->pack_align = 4;
    c->default_fbo.draw_bufs[0] = GL_BACK;
    c->default_fbo.read_buf = GL_BACK;
    mgl_ff_defaults(c);
}

struct mgl_ctx *mgl_cur(void) {
    CGLContextObj g = CGLGetCurrentContext();
    if (__builtin_expect(g == tls_cgl && tls_ctx, 1)) return tls_ctx;
    pthread_mutex_lock(&ctx_lock);
    struct mgl_ctx *c = ctxs;
    while (c && c->cgl != g) c = c->next;
    if (!c) {
        mgl_init();
        c = calloc(1, sizeof *c);
        c->cgl = g;
        ctx_defaults(c);
        c->next = ctxs;
        ctxs = c;
        LOGI("mgl: context %p", (void *)g);
    }
    pthread_mutex_unlock(&ctx_lock);
    tls_cgl = g, tls_ctx = c;
    return c;
}

struct mgl_ctx *mgl_ctx_for(CGLContextObj g) {
    pthread_mutex_lock(&ctx_lock);
    struct mgl_ctx *c = ctxs;
    while (c && c->cgl != g) c = c->next;
    pthread_mutex_unlock(&ctx_lock);
    return c;
}

// --- name tables ---------------------------------------------------------------------------
// Two levels of 1024-entry chunks; chunks are never freed, so readers need no lock.
struct names {
    void **chunks[4096];
    GLuint next;
    pthread_mutex_t lock;
};
static struct names tex_names = {.lock = PTHREAD_MUTEX_INITIALIZER, .next = 1},
                    buf_names = {.lock = PTHREAD_MUTEX_INITIALIZER, .next = 1},
                    prog_names = {.lock = PTHREAD_MUTEX_INITIALIZER, .next = 1},
                    fbo_names = {.lock = PTHREAD_MUTEX_INITIALIZER, .next = 1};

static void **name_slot(struct names *n, GLuint name, bool create) {
    uint32_t hi = name >> 10, lo = name & 1023;
    if (hi >= 4096) return NULL;
    void **ch = __atomic_load_n(&n->chunks[hi], __ATOMIC_ACQUIRE);
    if (!ch) {
        if (!create) return NULL;
        pthread_mutex_lock(&n->lock);
        ch = n->chunks[hi];
        if (!ch) {
            ch = calloc(1024, sizeof *ch);
            __atomic_store_n(&n->chunks[hi], ch, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&n->lock);
    }
    return &ch[lo];
}

static void *name_get(struct names *n, GLuint name, bool create, size_t size) {
    if (!name) return NULL;
    void **s = name_slot(n, name, create);
    if (!s) return NULL;
    void *o = __atomic_load_n(s, __ATOMIC_ACQUIRE);
    if (o || !create) return o;
    pthread_mutex_lock(&n->lock);
    o = *s;
    if (!o) {
        o = calloc(1, size);
        *(GLuint *)o = name; // every object starts with its name
        __atomic_store_n(s, o, __ATOMIC_RELEASE);
        if (name >= n->next) n->next = name + 1;
    }
    pthread_mutex_unlock(&n->lock);
    return o;
}

static void names_gen(struct names *n, GLsizei count, gaddr_t out) {
    pthread_mutex_lock(&n->lock);
    for (GLsizei i = 0; i < count; i++) {
        // skip names that were bound without glGen (legal in GL 2)
        for (;;) {
            void **s = name_slot(n, n->next, false); // (creating a chunk would take the lock again)
            if (!s || !*s) break;
            n->next++;
        }
        gwrite32(out + 4 * (uint32_t)i, n->next++);
    }
    pthread_mutex_unlock(&n->lock);
}

// Objects are released by clearing the slot; ObjC members are dropped by ARC
// through the destroy callbacks. The memory itself is leaked on purpose: other
// threads may still read the pointer (deletes are rare).
static void *names_take(struct names *n, GLuint name) {
    void **s = name ? name_slot(n, name, false) : NULL;
    if (!s) return NULL;
    pthread_mutex_lock(&n->lock);
    void *o = *s;
    *s = NULL;
    pthread_mutex_unlock(&n->lock);
    return o;
}

struct mgl_tex *mgl_tex_get(GLuint name, bool create) { return name_get(&tex_names, name, create, sizeof(struct mgl_tex)); }
struct mgl_buf *mgl_buf_get(GLuint name, bool create) { return name_get(&buf_names, name, create, sizeof(struct mgl_buf)); }
struct mgl_prog *mgl_prog_get(GLuint name, bool create) {
    return name_get(&prog_names, name, create, sizeof(struct mgl_prog));
}
struct mgl_fbo *mgl_fbo_get(GLuint name, bool create) {
    struct mgl_fbo *f = name_get(&fbo_names, name, create, sizeof(struct mgl_fbo));
    if (f && !f->draw_bufs[0] && !f->read_buf) f->draw_bufs[0] = f->read_buf = GL_COLOR_ATTACHMENT0;
    return f;
}

// Renderbuffers share the texture table, with names offset to keep them apart.
#define RB_NAME(n) ((n) ? (n) | 0x200000u : 0)

// --- pixel formats ---------------------------------------------------------------------------
struct fmt {
    GLenum ifmt;
    MTLPixelFormat pf;
    uint8_t bpp;            // bytes per pixel (0 = compressed)
    uint8_t block;          // compressed: bytes per 4x4 block
    MTLTextureSwizzleChannels sw;
    bool depth, stencil;
};
#define SW(r, g, b, a) {MTLTextureSwizzle##r, MTLTextureSwizzle##g, MTLTextureSwizzle##b, MTLTextureSwizzle##a}
#define SWID SW(Red, Green, Blue, Alpha)
static const struct fmt fmts[] = {
    {GL_RGBA8, MTLPixelFormatBGRA8Unorm, 4, 0, SWID, 0, 0},
    {GL_RGBA, MTLPixelFormatBGRA8Unorm, 4, 0, SWID, 0, 0},
    {4, MTLPixelFormatBGRA8Unorm, 4, 0, SWID, 0, 0},
    {GL_RGB8, MTLPixelFormatBGRA8Unorm, 4, 0, SW(Red, Green, Blue, One), 0, 0},
    {GL_RGB, MTLPixelFormatBGRA8Unorm, 4, 0, SW(Red, Green, Blue, One), 0, 0},
    {3, MTLPixelFormatBGRA8Unorm, 4, 0, SW(Red, Green, Blue, One), 0, 0},
    {GL_SRGB8_ALPHA8, MTLPixelFormatBGRA8Unorm_sRGB, 4, 0, SWID, 0, 0},
    {GL_SRGB8, MTLPixelFormatBGRA8Unorm_sRGB, 4, 0, SW(Red, Green, Blue, One), 0, 0},
    {GL_RGB10_A2, MTLPixelFormatRGB10A2Unorm, 4, 0, SWID, 0, 0},
    {GL_RGBA16, MTLPixelFormatRGBA16Unorm, 8, 0, SWID, 0, 0},
    {GL_RGBA16F_ARB, MTLPixelFormatRGBA16Float, 8, 0, SWID, 0, 0},
    {GL_RGB16F_ARB, MTLPixelFormatRGBA16Float, 8, 0, SW(Red, Green, Blue, One), 0, 0},
    {GL_RGBA32F_ARB, MTLPixelFormatRGBA32Float, 16, 0, SWID, 0, 0},
    {GL_RGB32F_ARB, MTLPixelFormatRGBA32Float, 16, 0, SW(Red, Green, Blue, One), 0, 0},
    {0x822D /* R16F */, MTLPixelFormatR16Float, 2, 0, SW(Red, Zero, Zero, One), 0, 0},
    {0x822E /* R32F */, MTLPixelFormatR32Float, 4, 0, SW(Red, Zero, Zero, One), 0, 0},
    {0x822F /* RG16F */, MTLPixelFormatRG16Float, 4, 0, SW(Red, Green, Zero, One), 0, 0},
    {0x8230 /* RG32F */, MTLPixelFormatRG32Float, 8, 0, SW(Red, Green, Zero, One), 0, 0},
    {0x8C3A /* R11F_G11F_B10F */, MTLPixelFormatRG11B10Float, 4, 0, SW(Red, Green, Blue, One), 0, 0},
    {GL_LUMINANCE8, MTLPixelFormatR8Unorm, 1, 0, SW(Red, Red, Red, One), 0, 0},
    {GL_LUMINANCE, MTLPixelFormatR8Unorm, 1, 0, SW(Red, Red, Red, One), 0, 0},
    {1, MTLPixelFormatR8Unorm, 1, 0, SW(Red, Red, Red, One), 0, 0},
    {GL_ALPHA8, MTLPixelFormatR8Unorm, 1, 0, SW(Zero, Zero, Zero, Red), 0, 0},
    {GL_ALPHA, MTLPixelFormatR8Unorm, 1, 0, SW(Zero, Zero, Zero, Red), 0, 0},
    {GL_INTENSITY8, MTLPixelFormatR8Unorm, 1, 0, SW(Red, Red, Red, Red), 0, 0},
    {GL_LUMINANCE8_ALPHA8, MTLPixelFormatRG8Unorm, 2, 0, SW(Red, Red, Red, Green), 0, 0},
    {GL_LUMINANCE_ALPHA, MTLPixelFormatRG8Unorm, 2, 0, SW(Red, Red, Red, Green), 0, 0},
    {2, MTLPixelFormatRG8Unorm, 2, 0, SW(Red, Red, Red, Green), 0, 0},
    {0x8229 /* R8 */, MTLPixelFormatR8Unorm, 1, 0, SW(Red, Zero, Zero, One), 0, 0},
    {0x822B /* RG8 */, MTLPixelFormatRG8Unorm, 2, 0, SW(Red, Green, Zero, One), 0, 0},
    {GL_COMPRESSED_RGB_S3TC_DXT1_EXT, MTLPixelFormatBC1_RGBA, 0, 8, SW(Red, Green, Blue, One), 0, 0},
    {GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, MTLPixelFormatBC1_RGBA, 0, 8, SWID, 0, 0},
    {GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, MTLPixelFormatBC2_RGBA, 0, 16, SWID, 0, 0},
    {GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, MTLPixelFormatBC3_RGBA, 0, 16, SWID, 0, 0},
    {0x8C4D /* SRGB_ALPHA_S3TC_DXT1 */, MTLPixelFormatBC1_RGBA_sRGB, 0, 8, SWID, 0, 0},
    {0x8C4C /* SRGB_S3TC_DXT1 */, MTLPixelFormatBC1_RGBA_sRGB, 0, 8, SW(Red, Green, Blue, One), 0, 0},
    {0x8C4E /* SRGB_ALPHA_S3TC_DXT3 */, MTLPixelFormatBC2_RGBA_sRGB, 0, 16, SWID, 0, 0},
    {0x8C4F /* SRGB_ALPHA_S3TC_DXT5 */, MTLPixelFormatBC3_RGBA_sRGB, 0, 16, SWID, 0, 0},
    {GL_DEPTH_COMPONENT16, MTLPixelFormatDepth32Float, 4, 0, SWID, 1, 0},
    {GL_DEPTH_COMPONENT24, MTLPixelFormatDepth32Float, 4, 0, SWID, 1, 0},
    {GL_DEPTH_COMPONENT32, MTLPixelFormatDepth32Float, 4, 0, SWID, 1, 0},
    {GL_DEPTH_COMPONENT, MTLPixelFormatDepth32Float, 4, 0, SWID, 1, 0},
    {0x8CAC /* DEPTH_COMPONENT32F */, MTLPixelFormatDepth32Float, 4, 0, SWID, 1, 0},
    {GL_DEPTH24_STENCIL8_EXT, MTLPixelFormatDepth32Float_Stencil8, 8, 0, SWID, 1, 1},
    {GL_DEPTH_STENCIL_EXT, MTLPixelFormatDepth32Float_Stencil8, 8, 0, SWID, 1, 1},
    {0x8CAD /* DEPTH32F_STENCIL8 */, MTLPixelFormatDepth32Float_Stencil8, 8, 0, SWID, 1, 1},
    {GL_STENCIL_INDEX8_EXT, MTLPixelFormatStencil8, 1, 0, SWID, 0, 1},
};

static const struct fmt *fmt_find(GLenum ifmt) {
    for (size_t i = 0; i < sizeof fmts / sizeof *fmts; i++)
        if (fmts[i].ifmt == ifmt) return &fmts[i];
    static uint8_t warned[64];
    if (!warned[ifmt & 63]) {
        warned[ifmt & 63] = 1;
        LOGE("mgl: unsupported internal format %#x, using RGBA8", ifmt);
    }
    return &fmts[0];
}

const char *mgl_pf_name(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatBGRA8Unorm: return "BGRA8";
    case MTLPixelFormatRGBA8Unorm: return "RGBA8";
    case MTLPixelFormatDepth32Float: return "D32F";
    case MTLPixelFormatDepth32Float_Stencil8: return "D32FS8";
    case MTLPixelFormatRGBA16Float: return "RGBA16F";
    case MTLPixelFormatBC1_RGBA: return "BC1";
    case MTLPixelFormatBC3_RGBA: return "BC3";
    default: return "?";
    }
}

// --- textures --------------------------------------------------------------------------------
static GLenum face_target(GLenum t) {
    return t >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && t <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? GL_TEXTURE_CUBE_MAP : t;
}

struct mgl_tex *mgl_bound_tex(struct mgl_ctx *c, GLenum target) {
    int u = c->active_unit;
    switch (face_target(target)) {
    case GL_TEXTURE_2D: return mgl_tex_get(c->tex2d[u], false);
    case GL_TEXTURE_CUBE_MAP: return mgl_tex_get(c->texcube[u], false);
    case GL_TEXTURE_3D: return mgl_tex_get(c->tex3d[u], false);
    default: return NULL;
    }
}

static void sampler_defaults(struct mgl_tex *t) {
    t->sp.min_filter = GL_NEAREST_MIPMAP_LINEAR;
    t->sp.mag_filter = GL_LINEAR;
    t->sp.wrap_s = t->sp.wrap_t = t->sp.wrap_r = GL_REPEAT;
    t->sp.compare_func = GL_LEQUAL;
    t->sp.max_aniso = 1;
    t->sp.min_lod = -1000, t->sp.max_lod = 1000;
    t->sp.max_level = 1000;
}

// (Re)creates the Metal texture for level 0 of size w x h x d.
static void tex_alloc(struct mgl_tex *t, GLenum target, GLenum ifmt, int w, int h, int d, int samples, bool rb) {
    const struct fmt *f = fmt_find(ifmt);
    if (t->t && t->ifmt == ifmt && t->w == w && t->h == h && t->d == d && t->samples == samples) return;
    if (!t->sp.mag_filter) sampler_defaults(t);
    t->target = target;
    t->ifmt = ifmt;
    t->pf = f->pf;
    t->w = w, t->h = h, t->d = d, t->samples = samples;
    t->depth = f->depth, t->stencil = f->stencil, t->compressed = f->block != 0;
    int m = w > h ? w : h;
    if (target == GL_TEXTURE_3D && d > m) m = d;
    t->levels = 1;
    if (!rb && samples <= 1)
        while (m > 1) m >>= 1, t->levels++;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.pixelFormat = f->pf;
    td.width = w, td.height = h, td.depth = 1;
    td.mipmapLevelCount = t->levels;
    td.textureType = target == GL_TEXTURE_CUBE_MAP ? MTLTextureTypeCube
                     : target == GL_TEXTURE_3D     ? MTLTextureType3D
                     : samples > 1                 ? MTLTextureType2DMultisample
                                                   : MTLTextureType2D;
    if (target == GL_TEXTURE_3D) td.depth = d;
    if (samples > 1) td.sampleCount = samples;
    // everything may become a render target (FBO attachment) except compressed and 3D
    // textures; Metal does not allow swizzles on render targets, so RGB formats keep
    // their alpha = 1 from the upload conversion and only the rest is swizzled
    bool rgb = f->sw.alpha == MTLTextureSwizzleOne && f->sw.red == MTLTextureSwizzleRed &&
               f->sw.green != MTLTextureSwizzleZero && f->sw.blue != MTLTextureSwizzleZero;
    bool identity = f->sw.red == MTLTextureSwizzleRed && f->sw.green == MTLTextureSwizzleGreen &&
                    f->sw.blue == MTLTextureSwizzleBlue && f->sw.alpha == MTLTextureSwizzleAlpha;
    bool swizzle = !identity && !(rgb && !f->block);
    t->render_target = !t->compressed && target != GL_TEXTURE_3D && !swizzle;
    td.usage = MTLTextureUsageShaderRead | (t->render_target ? MTLTextureUsageRenderTarget : 0) |
               (f->depth || f->stencil ? 0 : MTLTextureUsagePixelFormatView);
    td.storageMode = rb || f->depth || f->stencil || samples > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
    if (swizzle && !f->depth && !f->stencil) td.swizzle = f->sw;
    t->t = [mgl_dev newTextureWithDescriptor:td];
    if (!t->t) LOGE("mgl: texture %u: cannot create %dx%dx%d %s", t->name, w, h, d, mgl_pf_name(f->pf));
    t->samp = nil;
    LOGD("mgl: texture %u: %dx%dx%d ifmt %#x -> %s, %d levels%s", t->name, w, h, d, ifmt, mgl_pf_name(f->pf), t->levels,
         rb ? " (renderbuffer)" : "");
}

// Converts GL pixel data (format/type) of one row to the texture's pixel format.
static bool convert_row(const struct mgl_tex *t, GLenum format, GLenum type, const uint8_t *src, uint8_t *dst, int w) {
    switch (t->pf) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
        if (format == GL_BGRA && (type == GL_UNSIGNED_INT_8_8_8_8_REV || type == GL_UNSIGNED_BYTE)) {
            memcpy(dst, src, (size_t)w * 4);
        } else if (format == GL_RGBA && (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_INT_8_8_8_8_REV)) {
            for (int i = 0; i < w; i++)
                dst[4 * i] = src[4 * i + 2], dst[4 * i + 1] = src[4 * i + 1], dst[4 * i + 2] = src[4 * i],
                        dst[4 * i + 3] = src[4 * i + 3];
        } else if (format == GL_RGB && type == GL_UNSIGNED_BYTE) {
            for (int i = 0; i < w; i++)
                dst[4 * i] = src[3 * i + 2], dst[4 * i + 1] = src[3 * i + 1], dst[4 * i + 2] = src[3 * i], dst[4 * i + 3] = 255;
        } else if (format == GL_BGR && type == GL_UNSIGNED_BYTE) {
            for (int i = 0; i < w; i++)
                dst[4 * i] = src[3 * i], dst[4 * i + 1] = src[3 * i + 1], dst[4 * i + 2] = src[3 * i + 2], dst[4 * i + 3] = 255;
        } else if (format == GL_BGRA && type == GL_UNSIGNED_INT_8_8_8_8) {
            for (int i = 0; i < w; i++)
                dst[4 * i] = src[4 * i + 3], dst[4 * i + 1] = src[4 * i + 2], dst[4 * i + 2] = src[4 * i + 1],
                        dst[4 * i + 3] = src[4 * i];
        } else {
            return false;
        }
        return true;
    case MTLPixelFormatR8Unorm:
        if (type != GL_UNSIGNED_BYTE) return false;
        memcpy(dst, src, (size_t)w);
        return true;
    case MTLPixelFormatRG8Unorm:
        if (type != GL_UNSIGNED_BYTE) return false;
        memcpy(dst, src, (size_t)w * 2);
        return true;
    case MTLPixelFormatRGBA16Float:
        if (type == GL_HALF_FLOAT_ARB && format == GL_RGBA) memcpy(dst, src, (size_t)w * 8);
        else if (type == GL_FLOAT && format == GL_RGBA)
            for (int i = 0; i < w * 4; i++) ((__fp16 *)dst)[i] = (__fp16)((const float *)src)[i];
        else return false;
        return true;
    case MTLPixelFormatRGBA32Float:
        if (type != GL_FLOAT || format != GL_RGBA) return false;
        memcpy(dst, src, (size_t)w * 16);
        return true;
    case MTLPixelFormatR32Float:
        if (type != GL_FLOAT) return false;
        memcpy(dst, src, (size_t)w * 4);
        return true;
    default:
        return false;
    }
}

static int gl_bytes_per_pixel(GLenum format, GLenum type) {
    int comps = format == GL_RGBA || format == GL_BGRA ? 4 : format == GL_RGB || format == GL_BGR ? 3
               : format == GL_LUMINANCE_ALPHA || format == 0x8227 /* RG */                         ? 2
                                                                                                   : 1;
    switch (type) {
    case GL_UNSIGNED_INT_8_8_8_8_REV:
    case GL_UNSIGNED_INT_8_8_8_8:
    case GL_UNSIGNED_INT_2_10_10_10_REV: return 4;
    case GL_UNSIGNED_SHORT:
    case GL_SHORT:
    case GL_HALF_FLOAT_ARB: return 2 * comps;
    case GL_FLOAT:
    case GL_UNSIGNED_INT:
    case GL_INT: return 4 * comps;
    default: return comps;
    }
}

// Upload source: guest pointer, or offset into the bound PIXEL_UNPACK buffer.
static const uint8_t *unpack_src(struct mgl_ctx *c, gaddr_t data) {
    if (c->unpack_buf) {
        struct mgl_buf *b = mgl_buf_get(c->unpack_buf, false);
        return b ? mgl_buf_ptr(b, data) : NULL;
    }
    return g2h(data);
}

static int texture_slice(GLenum target) {
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
               ? (int)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X)
               : 0;
}

// Writes a region of one level/slice. The texture may still be read by a
// command buffer in flight: then the data goes through a blit in the stream.
static void tex_write(struct mgl_ctx *c, struct mgl_tex *t, int level, int slice, int x, int y, int z, int w, int h,
                      int d, const void *bytes, size_t row_bytes, size_t image_bytes) {
    if (!t->t || level >= t->levels) return;
    MTLRegion region = MTLRegionMake3D(x, y, z, w, h, d);
    bool private_storage = t->t.storageMode == MTLStorageModePrivate;
    if (!private_storage && t->busy <= atomic_load(&mgl_completed)) {
        [t->t replaceRegion:region mipmapLevel:level slice:slice withBytes:bytes bytesPerRow:row_bytes
              bytesPerImage:image_bytes];
        return;
    }
    @autoreleasepool {
        size_t total = image_bytes * (size_t)d;
        id<MTLBuffer> staging = [mgl_dev newBufferWithBytes:bytes length:total ? total : 1 options:MTLResourceStorageModeShared];
        mgl_end_pass(c);
        id<MTLBlitCommandEncoder> be = [mgl_cmdbuf(c) blitCommandEncoder];
        [be copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:row_bytes sourceBytesPerImage:image_bytes
                sourceSize:MTLSizeMake(w, h, d) toTexture:t->t destinationSlice:slice destinationLevel:level
         destinationOrigin:MTLOriginMake(x, y, z)];
        [be endEncoding];
        t->busy = mgl_serial;
    }
}

static void tex_image(struct mgl_ctx *c, GLenum target, int level, GLenum ifmt, int w, int h, int d, GLenum format,
                      GLenum type, gaddr_t data, bool sub, int x, int y, int z) {
    struct mgl_tex *t = mgl_bound_tex(c, target);
    if (!t) {
        LOGE("mgl: texture upload without bound texture (target %#x)", target);
        return;
    }
    if (!sub) {
        if (level == 0 || !t->t) {
            int w0 = w << level, h0 = h << level, d0 = target == GL_TEXTURE_3D ? d << level : 1;
            tex_alloc(t, face_target(target), ifmt, w0, h0, d0, 1, false);
        }
    }
    if (!data && !c->unpack_buf) return;
    const uint8_t *src = unpack_src(c, data);
    if (!src || w <= 0 || h <= 0) return;
    const struct fmt *f = fmt_find(t->ifmt);
    int gl_bpp = gl_bytes_per_pixel(format, type);
    int row_px = c->unpack_row_len ? c->unpack_row_len : w;
    size_t gl_row = ((size_t)row_px * gl_bpp + c->unpack_align - 1) / c->unpack_align * c->unpack_align;
    src += (size_t)c->unpack_skip_rows * gl_row + (size_t)c->unpack_skip_pixels * gl_bpp;
    size_t row = (size_t)w * f->bpp, image = row * h;
    uint8_t *buf = malloc(image * (d > 0 ? d : 1));
    for (int k = 0; k < (d > 0 ? d : 1); k++)
        for (int j = 0; j < h; j++)
            if (!convert_row(t, format, type, src + ((size_t)k * h + j) * gl_row, buf + k * image + j * row, w)) {
                static int warned;
                if (warned++ < 8)
                    LOGE("mgl: texture %u: no conversion from format %#x type %#x to %s", t->name, format, type,
                         mgl_pf_name(t->pf));
                free(buf);
                return;
            }
    tex_write(c, t, level, texture_slice(target), x, y, z, w, h, d > 0 ? d : 1, buf, row, image);
    free(buf);
}

MGL_THUNK(glGenTextures) { names_gen(&tex_names, ARGI(0), ARG(1)); }
MGL_THUNK(glDeleteTextures) {
    struct mgl_ctx *c = mgl_cur();
    for (GLsizei i = 0; i < ARGI(0); i++) {
        GLuint n = gread32(ARG(1) + 4 * (uint32_t)i);
        struct mgl_tex *t = names_take(&tex_names, n);
        if (t) t->t = nil, t->samp = nil;
        for (int u = 0; u < MGL_UNITS; u++) {
            if (c->tex2d[u] == n) c->tex2d[u] = 0;
            if (c->texcube[u] == n) c->texcube[u] = 0;
            if (c->tex3d[u] == n) c->tex3d[u] = 0;
        }
    }
}
MGL_THUNK(glIsTexture) { RET(mgl_tex_get(ARG(0), false) != NULL); }
MGL_THUNK(glActiveTexture) { mgl_cur()->active_unit = (ARG(0) - GL_TEXTURE0) & (MGL_UNITS - 1); }
MGL_THUNK(glBindTexture) {
    struct mgl_ctx *c = mgl_cur();
    GLenum target = ARG(0);
    GLuint n = ARG(1);
    struct mgl_tex *t = mgl_tex_get(n, true);
    if (t && !t->target) t->target = target, sampler_defaults(t);
    switch (target) {
    case GL_TEXTURE_2D: c->tex2d[c->active_unit] = n; break;
    case GL_TEXTURE_CUBE_MAP: c->texcube[c->active_unit] = n; break;
    case GL_TEXTURE_3D: c->tex3d[c->active_unit] = n; break;
    default: LOGE("mgl: glBindTexture target %#x not supported", target);
    }
}
MGL_THUNK(glPrioritizeTextures) {}

MGL_THUNK(glTexImage2D) {
    tex_image(mgl_cur(), ARG(0), ARGI(1), ARG(2), ARGI(3), ARGI(4), 1, ARG(6), ARG(7), ARG(8), false, 0, 0, 0);
}
MGL_THUNK(glTexImage3D) {
    tex_image(mgl_cur(), ARG(0), ARGI(1), ARG(2), ARGI(3), ARGI(4), ARGI(5), ARG(7), ARG(8), ARG(9), false, 0, 0, 0);
}
MGL_THUNK(glTexSubImage2D) {
    tex_image(mgl_cur(), ARG(0), ARGI(1), 0, ARGI(4), ARGI(5), 1, ARG(6), ARG(7), ARG(8), true, ARGI(2), ARGI(3), 0);
}
MGL_THUNK(glTexSubImage3D) {
    tex_image(mgl_cur(), ARG(0), ARGI(1), 0, ARGI(5), ARGI(6), ARGI(7), ARG(8), ARG(9), ARG(10), true, ARGI(2), ARGI(3),
              ARGI(4));
}

static void compressed_image(struct mgl_ctx *c, GLenum target, int level, GLenum ifmt, int x, int y, int w, int h,
                             gaddr_t data, bool sub) {
    struct mgl_tex *t = mgl_bound_tex(c, target);
    if (!t) return;
    if (!sub && (level == 0 || !t->t)) tex_alloc(t, face_target(target), ifmt, w << level, h << level, 1, 1, false);
    const uint8_t *src = unpack_src(c, data);
    if (!src || !t->t) return;
    const struct fmt *f = fmt_find(t->ifmt);
    if (!f->block) {
        LOGE("mgl: compressed upload into uncompressed texture %u", t->name);
        return;
    }
    size_t row = (size_t)((w + 3) / 4) * f->block, image = row * (size_t)((h + 3) / 4);
    tex_write(c, t, level, texture_slice(target), x, y, 0, w, h, 1, src, row, image);
}
MGL_THUNK(glCompressedTexImage2D) {
    compressed_image(mgl_cur(), ARG(0), ARGI(1), ARG(2), 0, 0, ARGI(3), ARGI(4), ARG(7), false);
}
MGL_THUNK(glCompressedTexImage2DARB) {
    compressed_image(mgl_cur(), ARG(0), ARGI(1), ARG(2), 0, 0, ARGI(3), ARGI(4), ARG(7), false);
}
MGL_THUNK(glCompressedTexSubImage2D) {
    compressed_image(mgl_cur(), ARG(0), ARGI(1), ARG(6), ARGI(2), ARGI(3), ARGI(4), ARGI(5), ARG(8), true);
}
MGL_THUNK(glCompressedTexSubImage2DARB) {
    compressed_image(mgl_cur(), ARG(0), ARGI(1), ARG(6), ARGI(2), ARGI(3), ARGI(4), ARGI(5), ARG(8), true);
}

static void tex_param(struct mgl_tex *t, GLenum p, float v) {
    if (!t) return;
    int i = (int)v;
    switch (p) {
    case GL_TEXTURE_MIN_FILTER: t->sp.min_filter = i; break;
    case GL_TEXTURE_MAG_FILTER: t->sp.mag_filter = i; break;
    case GL_TEXTURE_WRAP_S: t->sp.wrap_s = i; break;
    case GL_TEXTURE_WRAP_T: t->sp.wrap_t = i; break;
    case GL_TEXTURE_WRAP_R: t->sp.wrap_r = i; break;
    case GL_TEXTURE_MAX_ANISOTROPY_EXT: t->sp.max_aniso = v; break;
    case GL_TEXTURE_MIN_LOD: t->sp.min_lod = v; break;
    case GL_TEXTURE_MAX_LOD: t->sp.max_lod = v; break;
    case GL_TEXTURE_MAX_LEVEL: t->sp.max_level = i; break;
    case GL_TEXTURE_COMPARE_MODE: t->sp.compare_mode = i; break;
    case GL_TEXTURE_COMPARE_FUNC: t->sp.compare_func = i; break;
    case GL_TEXTURE_BASE_LEVEL:
    case GL_DEPTH_TEXTURE_MODE:
    case GL_GENERATE_MIPMAP:
    case GL_TEXTURE_PRIORITY:
    case GL_TEXTURE_LOD_BIAS:
    case GL_TEXTURE_STORAGE_HINT_APPLE: return;
    default: {
        static int warned;
        if (warned++ < 16) LOGE("mgl: texture parameter %#x not supported", p);
        return;
    }
    }
    t->samp = nil;
}
MGL_THUNK(glTexParameterf) { tex_param(mgl_bound_tex(mgl_cur(), ARG(0)), ARG(1), ARGF(2)); }
MGL_THUNK(glTexParameteri) { tex_param(mgl_bound_tex(mgl_cur(), ARG(0)), ARG(1), (float)ARGI(2)); }
MGL_THUNK(glTexParameterfv) {
    if (ARG(1) == GL_TEXTURE_BORDER_COLOR) return; // only transparent black is used
    uint32_t v = gread32(ARG(2));
    float f;
    memcpy(&f, &v, 4);
    tex_param(mgl_bound_tex(mgl_cur(), ARG(0)), ARG(1), f);
}
MGL_THUNK(glTexParameteriv) {
    if (ARG(1) == GL_TEXTURE_BORDER_COLOR) return;
    tex_param(mgl_bound_tex(mgl_cur(), ARG(0)), ARG(1), (float)(int32_t)gread32(ARG(2)));
}

static MTLSamplerAddressMode wrap_mode(GLenum w) {
    switch (w) {
    case GL_CLAMP_TO_EDGE:
    case GL_CLAMP: return MTLSamplerAddressModeClampToEdge;
    case GL_MIRRORED_REPEAT: return MTLSamplerAddressModeMirrorRepeat;
    case GL_CLAMP_TO_BORDER: return MTLSamplerAddressModeClampToBorderColor;
    default: return MTLSamplerAddressModeRepeat;
    }
}

id<MTLSamplerState> mgl_sampler(struct mgl_tex *t, bool shadow) {
    if (t->samp) return t->samp;
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    GLenum mf = t->sp.min_filter;
    d.minFilter = mf == GL_NEAREST || mf == GL_NEAREST_MIPMAP_NEAREST || mf == GL_NEAREST_MIPMAP_LINEAR
                      ? MTLSamplerMinMagFilterNearest
                      : MTLSamplerMinMagFilterLinear;
    d.magFilter = t->sp.mag_filter == GL_NEAREST ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
    d.mipFilter = mf == GL_NEAREST || mf == GL_LINEAR                                  ? MTLSamplerMipFilterNotMipmapped
                  : mf == GL_NEAREST_MIPMAP_NEAREST || mf == GL_LINEAR_MIPMAP_NEAREST ? MTLSamplerMipFilterNearest
                                                                                      : MTLSamplerMipFilterLinear;
    d.sAddressMode = wrap_mode(t->sp.wrap_s);
    d.tAddressMode = wrap_mode(t->sp.wrap_t);
    d.rAddressMode = wrap_mode(t->sp.wrap_r);
    d.borderColor = MTLSamplerBorderColorTransparentBlack;
    int aniso = (int)t->sp.max_aniso;
    d.maxAnisotropy = aniso < 1 ? 1 : aniso > 16 ? 16 : aniso;
    d.lodMinClamp = t->sp.min_lod < 0 ? 0 : t->sp.min_lod;
    float maxl = t->sp.max_lod;
    if (t->sp.max_level < maxl) maxl = t->sp.max_level;
    d.lodMaxClamp = maxl < d.lodMinClamp ? d.lodMinClamp : maxl;
    if (shadow || t->sp.compare_mode == GL_COMPARE_R_TO_TEXTURE)
        d.compareFunction = (MTLCompareFunction)(t->sp.compare_func - GL_NEVER);
    d.supportArgumentBuffers = NO;
    t->samp = [mgl_dev newSamplerStateWithDescriptor:d];
    return t->samp;
}

MGL_THUNK(glGenerateMipmap) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_tex *t = mgl_bound_tex(c, ARG(0));
    if (!t || !t->t || t->levels < 2) return;
    @autoreleasepool {
        mgl_end_pass(c);
        id<MTLBlitCommandEncoder> be = [mgl_cmdbuf(c) blitCommandEncoder];
        [be generateMipmapsForTexture:t->t];
        [be endEncoding];
    }
    t->busy = mgl_serial;
}
MGL_THUNK(glGenerateMipmapEXT) { mgl_impl_glGenerateMipmap(r); }

// --- renderbuffers -------------------------------------------------------------------------
MGL_THUNK(glGenRenderbuffers) {
    names_gen(&tex_names, ARGI(0), ARG(1));
    for (GLsizei i = 0; i < ARGI(0); i++) {
        // renderbuffer names live in their own range of the texture table
        GLuint n = gread32(ARG(1) + 4 * (uint32_t)i);
        gwrite32(ARG(1) + 4 * (uint32_t)i, n);
    }
}
MGL_THUNK(glGenRenderbuffersEXT) { mgl_impl_glGenRenderbuffers(r); }
MGL_THUNK(glBindRenderbuffer) { mgl_cur()->rb = ARG(1); }
MGL_THUNK(glBindRenderbufferEXT) { mgl_cur()->rb = ARG(1); }
MGL_THUNK(glDeleteRenderbuffers) {
    for (GLsizei i = 0; i < ARGI(0); i++) {
        struct mgl_tex *t = names_take(&tex_names, RB_NAME(gread32(ARG(1) + 4 * (uint32_t)i)));
        if (t) t->t = nil;
    }
}
MGL_THUNK(glDeleteRenderbuffersEXT) { mgl_impl_glDeleteRenderbuffers(r); }

static void rb_storage(GLsizei samples, GLenum ifmt, int w, int h) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_tex *t = mgl_tex_get(RB_NAME(c->rb), true);
    if (!t) return;
    tex_alloc(t, GL_RENDERBUFFER, ifmt, w, h, 1, samples > 1 ? samples : 1, true);
    LOGI("mgl: renderbuffer %u: %dx%d ifmt %#x, %d samples -> %s", c->rb, w, h, ifmt, samples, mgl_pf_name(t->pf));
}
MGL_THUNK(glRenderbufferStorage) { rb_storage(1, ARG(1), ARGI(2), ARGI(3)); }
MGL_THUNK(glRenderbufferStorageEXT) { rb_storage(1, ARG(1), ARGI(2), ARGI(3)); }
MGL_THUNK(glRenderbufferStorageMultisample) { rb_storage(ARGI(1), ARG(2), ARGI(3), ARGI(4)); }
MGL_THUNK(glRenderbufferStorageMultisampleEXT) { rb_storage(ARGI(1), ARG(2), ARGI(3), ARGI(4)); }

// --- framebuffers ----------------------------------------------------------------------------
MGL_THUNK(glGenFramebuffers) { names_gen(&fbo_names, ARGI(0), ARG(1)); }
MGL_THUNK(glGenFramebuffersEXT) { names_gen(&fbo_names, ARGI(0), ARG(1)); }
MGL_THUNK(glDeleteFramebuffers) {
    struct mgl_ctx *c = mgl_cur();
    for (GLsizei i = 0; i < ARGI(0); i++) {
        GLuint n = gread32(ARG(1) + 4 * (uint32_t)i);
        names_take(&fbo_names, n);
        if (c->draw_fbo == n) c->draw_fbo = 0;
        if (c->read_fbo == n) c->read_fbo = 0;
    }
}
MGL_THUNK(glDeleteFramebuffersEXT) { mgl_impl_glDeleteFramebuffers(r); }

static void bind_fbo(GLenum target, GLuint n) {
    struct mgl_ctx *c = mgl_cur();
    if (n) mgl_fbo_get(n, true);
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) c->draw_fbo = n;
    if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) c->read_fbo = n;
}
MGL_THUNK(glBindFramebuffer) { bind_fbo(ARG(0), ARG(1)); }
MGL_THUNK(glBindFramebufferEXT) { bind_fbo(ARG(0), ARG(1)); }

static void fbo_attach(GLenum target, GLenum attachment, GLuint name, bool rb, int level, int layer) {
    struct mgl_ctx *c = mgl_cur();
    GLuint fn = target == GL_READ_FRAMEBUFFER ? c->read_fbo : c->draw_fbo;
    struct mgl_fbo *f = mgl_fbo_get(fn, false);
    if (!f) {
        LOGE("mgl: attachment to the default framebuffer");
        return;
    }
    struct mgl_att a = {rb ? RB_NAME(name) : name, rb, level, layer};
    if (!name) a = (struct mgl_att){0};
    if (attachment >= GL_COLOR_ATTACHMENT0 && attachment < GL_COLOR_ATTACHMENT0 + MGL_COLOR_ATTS)
        f->att[attachment - GL_COLOR_ATTACHMENT0] = a;
    else if (attachment == GL_DEPTH_ATTACHMENT) f->att[MGL_ATT_DEPTH] = a;
    else if (attachment == GL_STENCIL_ATTACHMENT) f->att[MGL_ATT_STENCIL] = a;
    else if (attachment == 0x821A /* DEPTH_STENCIL_ATTACHMENT */) f->att[MGL_ATT_DEPTH] = f->att[MGL_ATT_STENCIL] = a;
    else LOGE("mgl: attachment %#x not supported", attachment);
}
MGL_THUNK(glFramebufferRenderbuffer) { fbo_attach(ARG(0), ARG(1), ARG(3), true, 0, 0); }
MGL_THUNK(glFramebufferRenderbufferEXT) { fbo_attach(ARG(0), ARG(1), ARG(3), true, 0, 0); }
MGL_THUNK(glFramebufferTexture2D) { fbo_attach(ARG(0), ARG(1), ARG(3), false, ARGI(4), texture_slice(ARG(2))); }
MGL_THUNK(glFramebufferTexture2DEXT) { fbo_attach(ARG(0), ARG(1), ARG(3), false, ARGI(4), texture_slice(ARG(2))); }
MGL_THUNK(glFramebufferTextureLayer) { fbo_attach(ARG(0), ARG(1), ARG(2), false, ARGI(3), ARGI(4)); }
MGL_THUNK(glFramebufferTexture) { fbo_attach(ARG(0), ARG(1), ARG(2), false, ARGI(3), 0); }
MGL_THUNK(glCheckFramebufferStatus) { RET(GL_FRAMEBUFFER_COMPLETE); }
MGL_THUNK(glCheckFramebufferStatusEXT) { RET(GL_FRAMEBUFFER_COMPLETE); }

MGL_THUNK(glDrawBuffers) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_fbo *f = c->draw_fbo ? mgl_fbo_get(c->draw_fbo, false) : &c->default_fbo;
    if (!f) return;
    for (int i = 0; i < MGL_COLOR_ATTS; i++) f->draw_bufs[i] = i < ARGI(0) ? gread32(ARG(1) + 4 * (uint32_t)i) : GL_NONE;
}
MGL_THUNK(glDrawBuffer) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_fbo *f = c->draw_fbo ? mgl_fbo_get(c->draw_fbo, false) : &c->default_fbo;
    if (!f) return;
    memset(f->draw_bufs, 0, sizeof f->draw_bufs);
    f->draw_bufs[0] = ARG(0);
}
MGL_THUNK(glReadBuffer) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_fbo *f = c->read_fbo ? mgl_fbo_get(c->read_fbo, false) : &c->default_fbo;
    if (f) f->read_buf = ARG(0);
}

// Resolves an FBO (0 = default framebuffer) to Metal textures.
bool mgl_fbo_target(struct mgl_ctx *c, GLuint fbo, bool draw, struct mgl_target *t) {
    memset(t, 0, sizeof *t);
    if (!fbo) {
        mgl_ensure_default_fb(c);
        t->color[0] = c->fb_color;
        t->depth = t->stencil = c->fb_depth;
        t->w = (int)c->fb_color.width, t->h = (int)c->fb_color.height, t->samples = 1;
        return true;
    }
    struct mgl_fbo *f = mgl_fbo_get(fbo, false);
    if (!f) return false;
    bool any = false;
    for (int i = 0; i < MGL_COLOR_ATTS; i++) {
        GLenum db = draw ? f->draw_bufs[i] : (i == 0 ? f->read_buf : GL_NONE);
        if (db < GL_COLOR_ATTACHMENT0 || db >= GL_COLOR_ATTACHMENT0 + MGL_COLOR_ATTS) continue;
        struct mgl_att *a = &f->att[db - GL_COLOR_ATTACHMENT0];
        struct mgl_tex *x = a->name ? mgl_tex_get(a->name, false) : NULL;
        if (!x || !x->t) continue;
        t->color[i] = x->t, t->color_level[i] = a->level, t->color_layer[i] = a->layer;
        t->w = (int)x->t.width >> a->level, t->h = (int)x->t.height >> a->level, t->samples = x->samples;
        any = true;
    }
    for (int k = MGL_ATT_DEPTH; k <= MGL_ATT_STENCIL; k++) {
        struct mgl_att *a = &f->att[k];
        struct mgl_tex *x = a->name ? mgl_tex_get(a->name, false) : NULL;
        if (!x || !x->t) continue;
        if (k == MGL_ATT_DEPTH && x->depth) t->depth = x->t, t->depth_level = a->level, t->depth_layer = a->layer;
        if (x->stencil) t->stencil = x->t;
        if (!any) t->w = (int)x->t.width >> a->level, t->h = (int)x->t.height >> a->level, t->samples = x->samples;
        any = true;
    }
    if (t->w < 1) t->w = 1;
    if (t->h < 1) t->h = 1;
    if (!t->samples) t->samples = 1;
    return any;
}

// --- buffers ---------------------------------------------------------------------------------
static GLuint *buf_binding(struct mgl_ctx *c, GLenum target) {
    switch (target) {
    case GL_ARRAY_BUFFER: return &c->array_buf;
    case GL_ELEMENT_ARRAY_BUFFER: return &c->elem_buf;
    case GL_PIXEL_UNPACK_BUFFER: return &c->unpack_buf;
    case GL_PIXEL_PACK_BUFFER: return &c->pack_buf;
    default: return NULL;
    }
}

static struct mgl_buf *bound_buf(struct mgl_ctx *c, GLenum target) {
    GLuint *b = buf_binding(c, target);
    return b && *b ? mgl_buf_get(*b, false) : NULL;
}

void *mgl_buf_ptr(struct mgl_buf *b, uint32_t off) { return b->g && off <= b->cap ? g2h(b->g + off) : NULL; }

// New storage of at least size bytes: guest pages wrapped by a no-copy MTLBuffer.
// The guest memory is unmapped when Metal releases the buffer (after the GPU is done).
static void buf_storage(struct mgl_buf *b, uint32_t size) {
    uint32_t cap = (size + GPAGE_SIZE - 1) & ~(GPAGE_SIZE - 1);
    if (!cap) cap = GPAGE_SIZE;
    gaddr_t g = gmem_map_anywhere(cap, GPROT_RW, 0);
    if (!g) {
        LOGE("mgl: buffer %u: no guest memory for %u bytes", b->name, size);
        return;
    }
    b->b = [mgl_dev newBufferWithBytesNoCopy:g2h(g) length:cap options:MTLResourceStorageModeShared
                                 deallocator:^(void *p, NSUInteger len) {
                                   gmem_unmap(g, (uint32_t)len);
                                 }];
    b->g = g, b->cap = cap, b->size = size;
    b->busy = 0;
}

MGL_THUNK(glGenBuffers) { names_gen(&buf_names, ARGI(0), ARG(1)); }
MGL_THUNK(glGenBuffersARB) { names_gen(&buf_names, ARGI(0), ARG(1)); }
MGL_THUNK(glDeleteBuffers) {
    struct mgl_ctx *c = mgl_cur();
    for (GLsizei i = 0; i < ARGI(0); i++) {
        GLuint n = gread32(ARG(1) + 4 * (uint32_t)i);
        struct mgl_buf *b = names_take(&buf_names, n);
        if (b) b->b = nil, b->g = 0;
        if (c->array_buf == n) c->array_buf = 0;
        if (c->elem_buf == n) c->elem_buf = 0;
        for (int a = 0; a < MGL_ATTRIBS; a++)
            if (c->attr[a].buf == n) c->attr[a].buf = 0;
    }
}
MGL_THUNK(glDeleteBuffersARB) { mgl_impl_glDeleteBuffers(r); }
MGL_THUNK(glBindBuffer) {
    struct mgl_ctx *c = mgl_cur();
    GLuint *b = buf_binding(c, ARG(0));
    if (b) *b = ARG(1), mgl_buf_get(ARG(1), true);
    else LOGE("mgl: glBindBuffer target %#x not supported", ARG(0));
}
MGL_THUNK(glBindBufferARB) { mgl_impl_glBindBuffer(r); }

MGL_THUNK(glBufferData) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_buf *b = bound_buf(c, ARG(0));
    if (!b) return;
    uint32_t size = ARG(1);
    // keep the storage unless the GPU may still read it (or it is too small)
    if (!b->g || size > b->cap || b->busy > atomic_load(&mgl_completed)) buf_storage(b, size);
    b->size = size;
    b->usage = ARG(3);
    if (ARG(2) && b->g) memcpy(g2h(b->g), g2h(ARG(2)), size);
}
MGL_THUNK(glBufferDataARB) { mgl_impl_glBufferData(r); }
MGL_THUNK(glBufferSubData) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_buf *b = bound_buf(c, ARG(0));
    uint32_t off = ARG(1), size = ARG(2);
    if (!b || !b->g || off + size > b->cap) return;
    if (b->busy > atomic_load(&mgl_completed)) {
        // copy on write: the GPU keeps reading the old storage
        gaddr_t old = b->g;
        uint32_t osize = b->size;
        id<MTLBuffer> keep = b->b;
        buf_storage(b, osize);
        memcpy(g2h(b->g), g2h(old), osize);
        (void)keep;
    }
    memcpy(g2h(b->g + off), g2h(ARG(3)), size);
}
MGL_THUNK(glBufferSubDataARB) { mgl_impl_glBufferSubData(r); }
MGL_THUNK(glGetBufferSubData) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_buf *b = bound_buf(c, ARG(0));
    if (!b || !b->g) return;
    mgl_submit(c, true);
    memcpy(g2h(ARG(3)), g2h(b->g + ARG(1)), ARG(2));
}
// The buffer lives in guest memory, so a mapping is just its address. The game
// sets BUFFER_SERIALIZED_MODIFY_APPLE to FALSE: it does not overwrite data the
// GPU still uses, so no synchronisation is needed here either.
MGL_THUNK(glMapBuffer) {
    struct mgl_buf *b = bound_buf(mgl_cur(), ARG(0));
    RET(b ? b->g : 0);
}
MGL_THUNK(glMapBufferARB) { mgl_impl_glMapBuffer(r); }
MGL_THUNK(glMapBufferRange) {
    struct mgl_buf *b = bound_buf(mgl_cur(), ARG(0));
    RET(b && b->g ? b->g + ARG(1) : 0);
}
MGL_THUNK(glUnmapBuffer) { RET(1); }
MGL_THUNK(glUnmapBufferARB) { RET(1); }
MGL_THUNK(glFlushMappedBufferRange) {}
MGL_THUNK(glFlushMappedBufferRangeAPPLE) {}
MGL_THUNK(glBufferParameteriAPPLE) {}

// --- programs --------------------------------------------------------------------------------
MGL_THUNK(glGenProgramsARB) { names_gen(&prog_names, ARGI(0), ARG(1)); }
MGL_THUNK(glDeleteProgramsARB) {
    struct mgl_ctx *c = mgl_cur();
    for (GLsizei i = 0; i < ARGI(0); i++) {
        GLuint n = gread32(ARG(1) + 4 * (uint32_t)i);
        names_take(&prog_names, n); // shaders stay cached
        if (c->vp == n) c->vp = 0;
        if (c->fp == n) c->fp = 0;
    }
}
MGL_THUNK(glBindProgramARB) {
    struct mgl_ctx *c = mgl_cur();
    GLuint n = ARG(1);
    struct mgl_prog *p = mgl_prog_get(n, true);
    if (p && !p->target) p->target = ARG(0);
    if (ARG(0) == GL_VERTEX_PROGRAM_ARB) c->vp = n;
    else c->fp = n;
}
MGL_THUNK(glIsProgramARB) { RET(mgl_prog_get(ARG(0), false) != NULL); }

static pthread_mutex_t compile_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t compile_cond = PTHREAD_COND_INITIALIZER;
static uint32_t shader_serial;
#define SH_BUCKETS 65536
static struct mgl_shader *sh_table[SH_BUCKETS];

// FIFO of shaders waiting for a background compile (under compile_lock).
static struct mgl_shader **cq;
static size_t cq_head = 1u << 30, cq_tail = 1u << 30, cq_cap; // room to push at the front
static int background_compilers;
static void *compile_worker(void *arg);

static void compile_queue_push(struct mgl_shader *sh) {
    static bool started;
    if (!started) {
        started = true;
        int n = (int)NSProcessInfo.processInfo.activeProcessorCount / 2;
        const char *e = getenv("DXH_METAL_COMPILERS"); // background compile threads (0 = compile at first draw)
        if (e) n = atoi(e);
        else if (n < 2) n = 2;
        background_compilers = n;
        for (int i = 0; i < n; i++) {
            pthread_t t;
            pthread_create(&t, NULL, compile_worker, NULL);
            pthread_detach(t);
        }
    }
    if (cq_tail - cq_head == cq_cap) {
        size_t nc = cq_cap ? cq_cap * 2 : 1024;
        struct mgl_shader **n = malloc(nc * sizeof *n);
        for (size_t i = 0; i < cq_cap; i++) n[i] = cq[(cq_head + i) % cq_cap];
        free(cq);
        cq = n, cq_tail -= cq_head, cq_head = 0, cq_cap = nc;
    }
    cq[cq_tail++ % cq_cap] = sh;
    pthread_cond_signal(&compile_cond);
}

static struct mgl_shader *compile_queue_pop(void) {
    while (cq_head != cq_tail) {
        struct mgl_shader *sh = cq[cq_head++ % cq_cap];
        if (sh->state == SH_QUEUED) return sh;
    }
    return NULL;
}

// With compile_lock held and sh->state == SH_QUEUED; drops the lock while compiling.
static void compile_now(struct mgl_shader *sh) {
    char *msl = sh->msl;
    sh->msl = NULL;
    sh->state = SH_COMPILING;
    pthread_mutex_unlock(&compile_lock);
    id<MTLLibrary> lib;
    @autoreleasepool {
        NSError *e = nil;
        MTLCompileOptions *o = [MTLCompileOptions new];
        o.mathMode = MTLMathModeSafe;
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        lib = [mgl_dev newLibraryWithSource:@(msl) options:o error:&e];
        double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
        if (ms > 20) LOGI("mgl: shader %u: Metal compile %.1f ms (%zu bytes of MSL)", sh->serial, ms, strlen(msl));
        if (!lib) LOGE("mgl: shader %u: Metal compile failed: %s", sh->serial, e.localizedDescription.UTF8String);
    }
    free(msl);
    pthread_mutex_lock(&compile_lock);
    sh->lib = lib;
    sh->failed = !lib;
    sh->state = SH_DONE;
    pthread_cond_broadcast(&compile_cond);
}

static void *compile_worker(void *arg) {
    pthread_setname_np("mgl compile");
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    pthread_mutex_lock(&compile_lock);
    for (;;) {
        struct mgl_shader *sh = compile_queue_pop();
        if (!sh) {
            pthread_cond_wait(&compile_cond, &compile_lock);
            continue;
        }
        compile_now(sh);
    }
    return arg;
}

// Front of the queue: shaders a draw is waiting for.
static void compile_queue_urgent(struct mgl_shader *sh) {
    if (cq_tail - cq_head == cq_cap) compile_queue_push(sh), cq_tail--; // grow (pushes and undoes)
    cq_head--;
    cq[cq_head % cq_cap] = sh;
    pthread_cond_signal(&compile_cond);
}

// A draw needs this shader. Not compiled yet: by default the draw is skipped and
// the shader compiled next in the background (objects appear a little later on
// the first run, frames keep going); DXH_METAL_WAIT=1 waits like OpenGL does.
bool mgl_shader_ready(struct mgl_shader *sh) {
    if (__atomic_load_n(&sh->state, __ATOMIC_ACQUIRE) == SH_DONE) return !sh->failed;
    static int wait = -1;
    if (wait < 0) wait = getenv("DXH_METAL_WAIT") ? atoi(getenv("DXH_METAL_WAIT")) : 0;
    if (!wait && background_compilers > 0) {
        pthread_mutex_lock(&compile_lock);
        if (sh->state == SH_QUEUED && !sh->urgent) {
            sh->urgent = true;
            compile_queue_urgent(sh);
        }
        pthread_mutex_unlock(&compile_lock);
        return false;
    }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_mutex_lock(&compile_lock);
    if (sh->state == SH_QUEUED) compile_now(sh); // jump the queue
    while (sh->state == SH_COMPILING) pthread_cond_wait(&compile_cond, &compile_lock);
    pthread_mutex_unlock(&compile_lock);
    double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6;
    if (ms > 20) LOGI("mgl: draw waited %.1f ms for shader %u", ms, sh->serial);
    return !sh->failed;
}

static uint64_t text_hash(const uint8_t *p, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// The shader for a program text: translated once, compiled in the background
// (low priority; a draw that needs it first compiles it right away). Metal's
// shader cache makes compiles cheap from the second run on.
struct mgl_shader *mgl_shader_for(const char *text, uint32_t len) {
    uint64_t h = text_hash((const uint8_t *)text, len);
    pthread_mutex_lock(&compile_lock);
    struct mgl_shader *sh = sh_table[h & (SH_BUCKETS - 1)];
    while (sh && (sh->hash != h || sh->len != len)) sh = sh->next;
    pthread_mutex_unlock(&compile_lock);
    if (sh) return sh;
    sh = calloc(1, sizeof *sh);
    sh->hash = h, sh->len = len;
    char err[256];
    sh->msl = arb2msl(text, (int)len, &sh->info, err, sizeof err);
    pthread_mutex_lock(&compile_lock);
    // another thread may have added it meanwhile
    struct mgl_shader *o = sh_table[h & (SH_BUCKETS - 1)];
    while (o && (o->hash != h || o->len != len)) o = o->next;
    if (o) {
        pthread_mutex_unlock(&compile_lock);
        free(sh->msl);
        free(sh);
        return o;
    }
    sh->serial = ++shader_serial;
    static const char *dump = (const char *)-1;
    if (dump == (const char *)-1) dump = getenv("DXH_METAL_DUMP"); // directory for program texts
    if (dump) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%05u.txt", dump, sh->serial);
        FILE *f = fopen(path, "w");
        if (f) fwrite(text, 1, len, f), fclose(f);
    }
    sh->next = sh_table[h & (SH_BUCKETS - 1)];
    sh_table[h & (SH_BUCKETS - 1)] = sh;
    if (!sh->msl) {
        LOGE("mgl: shader %u: %s", sh->serial, err);
        sh->failed = true;
        sh->state = SH_DONE;
    } else {
        sh->state = SH_QUEUED;
        compile_queue_push(sh);
    }
    pthread_mutex_unlock(&compile_lock);
    return sh;
}

MGL_THUNK(glProgramStringARB) {
    struct mgl_ctx *c = mgl_cur();
    GLenum target = ARG(0);
    struct mgl_prog *p = mgl_prog_get(target == GL_VERTEX_PROGRAM_ARB ? c->vp : c->fp, false);
    if (!p) return;
    p->target = target;
    p->sh = mgl_shader_for(ARGS(3), ARG(2));
}

static void set_param(float (*arr)[4], uint32_t index, uint32_t count, gaddr_t src, int max) {
    if (index >= (uint32_t)max) return;
    if (index + count > (uint32_t)max) count = max - index;
    memcpy(arr[index], g2h(src), 16 * count);
}

MGL_THUNK(glProgramEnvParameter4fvARB) {
    struct mgl_ctx *c = mgl_cur();
    set_param(ARG(0) == GL_VERTEX_PROGRAM_ARB ? c->vp_env : c->fp_env, ARG(1), 1, ARG(2), MGL_ENVS);
}
MGL_THUNK(glProgramEnvParameters4fvEXT) {
    struct mgl_ctx *c = mgl_cur();
    set_param(ARG(0) == GL_VERTEX_PROGRAM_ARB ? c->vp_env : c->fp_env, ARG(1), ARG(2), ARG(3), MGL_ENVS);
}
MGL_THUNK(glProgramEnvParameter4fARB) {
    struct mgl_ctx *c = mgl_cur();
    float(*e)[4] = ARG(0) == GL_VERTEX_PROGRAM_ARB ? c->vp_env : c->fp_env;
    if (ARG(1) < MGL_ENVS) e[ARG(1)][0] = ARGF(2), e[ARG(1)][1] = ARGF(3), e[ARG(1)][2] = ARGF(4), e[ARG(1)][3] = ARGF(5);
}
static struct mgl_prog *cur_prog(struct mgl_ctx *c, GLenum target) {
    return mgl_prog_get(target == GL_VERTEX_PROGRAM_ARB ? c->vp : c->fp, false);
}
MGL_THUNK(glProgramLocalParameter4fvARB) {
    struct mgl_prog *p = cur_prog(mgl_cur(), ARG(0));
    if (p) set_param(p->local, ARG(1), 1, ARG(2), MGL_LOCALS);
}
MGL_THUNK(glProgramLocalParameters4fvEXT) {
    struct mgl_prog *p = cur_prog(mgl_cur(), ARG(0));
    if (p) set_param(p->local, ARG(1), ARG(2), ARG(3), MGL_LOCALS);
}
MGL_THUNK(glProgramLocalParameter4fARB) {
    struct mgl_prog *p = cur_prog(mgl_cur(), ARG(0));
    if (p && ARG(1) < MGL_LOCALS)
        p->local[ARG(1)][0] = ARGF(2), p->local[ARG(1)][1] = ARGF(3), p->local[ARG(1)][2] = ARGF(4),
        p->local[ARG(1)][3] = ARGF(5);
}

// Per-program queries; limits (MAX_PROGRAM_*) come from the real driver.
MGL_THUNK(glGetProgramivARB) {
    GLenum pname = ARG(1);
    struct mgl_prog *p = cur_prog(mgl_cur(), ARG(0));
    int32_t v;
    switch (pname) {
    case GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB: v = p && p->sh && !(p->sh->state == SH_DONE && p->sh->failed); break;
    case GL_PROGRAM_LENGTH_ARB:
    case GL_PROGRAM_INSTRUCTIONS_ARB:
    case GL_PROGRAM_NATIVE_INSTRUCTIONS_ARB: v = 1; break;
    case GL_PROGRAM_BINDING_ARB: v = p ? (int32_t)p->name : 0; break;
    case GL_PROGRAM_FORMAT_ARB: v = GL_PROGRAM_FORMAT_ASCII_ARB; break;
    default:
        thunk_original(r->thunk_id)(r);
        return;
    }
    gwrite32(ARG(2), (uint32_t)v);
}
