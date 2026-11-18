// gdi32 (device contexts, pixel formats, a few drawing objects) and the wgl
// part of opengl32: OpenGL contexts are Apple's legacy OpenGL (CGL) drawing
// into the window's view through an NSOpenGLContext.
#define GL_SILENCE_DEPRECATION
#import <Cocoa/Cocoa.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include "win.h"

#include <stdlib.h>
#include <string.h>

void *win_hwnd_view(uint32_t hwnd);
bool win_hwnd_size(uint32_t hwnd, int *w, int *h);

// --- device contexts ---------------------------------------------------------------------------------------
struct dc {
    uint32_t hwnd; // 0: screen or memory DC
    bool memory;
    int pixel_format;
    uint32_t objects[8]; // selected objects by kind
};
#define MAX_DC 1024
static struct dc *dcs[MAX_DC];
static uint32_t dc_handle(int i) { return 0x40000 + 4 * (uint32_t)i; }
static struct dc *dc_get(uint32_t h) {
    if (h < 0x40000 || (h & 3)) return NULL;
    uint32_t i = (h - 0x40000) / 4;
    return i < MAX_DC ? dcs[i] : NULL;
}
static uint32_t dc_new(uint32_t hwnd, bool memory) {
    for (int i = 0; i < MAX_DC; i++)
        if (!dcs[i]) {
            dcs[i] = calloc(1, sizeof **dcs);
            dcs[i]->hwnd = hwnd;
            dcs[i]->memory = memory;
            return dc_handle(i);
        }
    fatal("gdi32: too many DCs");
}

// one DC per window (CS_OWNDC behaviour, which OpenGL windows need anyway)
uint32_t win_window_dc(uint32_t hwnd) {
    for (int i = 0; i < MAX_DC; i++)
        if (dcs[i] && !dcs[i]->memory && dcs[i]->hwnd == hwnd) return dc_handle(i);
    return dc_new(hwnd, false);
}

WAPI(gdi32, CreateCompatibleDC, 1) { RET(dc_new(0, true)); }
WAPI(gdi32, CreateDCA, 4) { RET(dc_new(0, false)); }
WAPI(gdi32, CreateDCW, 4) { RET(dc_new(0, false)); }
WAPI(gdi32, DeleteDC, 1) {
    struct dc *d = dc_get(ARG(0));
    if (d && d->memory) {
        uint32_t i = (ARG(0) - 0x40000) / 4;
        free(dcs[i]);
        dcs[i] = NULL;
    }
    RET(1);
}

static int screen_w(void) { return (int)NSScreen.screens.firstObject.frame.size.width; }
static int screen_h(void) { return (int)NSScreen.screens.firstObject.frame.size.height; }

WAPI(gdi32, GetDeviceCaps, 2) {
    switch (ARG(1)) {
    case 8: RET(screen_w());  // HORZRES
    case 10: RET(screen_h()); // VERTRES
    case 12: RET(32);         // BITSPIXEL
    case 14: RET(1);          // PLANES
    case 24: RET(0xffffffff); // NUMCOLORS
    case 38: RET(0x7e99);     // RASTERCAPS
    case 88:
    case 90: RET(96); // LOGPIXELSX/Y
    case 116: RET(60); // VREFRESH
    case 4: RET(screen_w() * 254 / 960); // HORZSIZE (mm)
    case 6: RET(screen_h() * 254 / 960);
    default: RET(0);
    }
}

// --- pixel formats --------------------------------------------------------------------------------------------
static void fill_pfd(gaddr_t p) {
    memset(g2h(p), 0, 40);
    gwrite16(p, 40);
    gwrite16(p + 2, 1);
    gwrite32(p + 4, 0x25); // DRAW_TO_WINDOW | SUPPORT_OPENGL | DOUBLEBUFFER
    gwrite8(p + 8, 0);     // PFD_TYPE_RGBA
    gwrite8(p + 9, 32);
    gwrite8(p + 10, 8), gwrite8(p + 11, 16);
    gwrite8(p + 12, 8), gwrite8(p + 13, 8);
    gwrite8(p + 14, 8), gwrite8(p + 15, 0);
    gwrite8(p + 16, 8), gwrite8(p + 17, 24);
    gwrite8(p + 23, 24); // depth
    gwrite8(p + 24, 8);  // stencil
}
WAPI(gdi32, ChoosePixelFormat, 2) { RET(1); }
WAPI(gdi32, DescribePixelFormat, 4) {
    if (ARG(3) && ARG(2) >= 40) fill_pfd(ARG(3));
    RET(1); // one format
}
WAPI(gdi32, SetPixelFormat, 3) {
    struct dc *d = dc_get(ARG(0));
    if (d) d->pixel_format = (int)ARG(1);
    RET(1);
}
WAPI(gdi32, GetPixelFormat, 1) {
    struct dc *d = dc_get(ARG(0));
    RET(d && d->pixel_format ? (uint32_t)d->pixel_format : 0);
}
WAPI(opengl32, wglChoosePixelFormat, 2) { RET(1); }
WAPI(opengl32, wglDescribePixelFormat, 4) {
    if (ARG(3) && ARG(2) >= 40) fill_pfd(ARG(3));
    RET(1);
}
WAPI(opengl32, wglSetPixelFormat, 3) { RET(1); }
WAPI(opengl32, wglGetPixelFormat, 1) { RET(1); }

// gamma: the display's gamma is left alone (a crash would leave it changed)
WAPI(gdi32, GetDeviceGammaRamp, 2) {
    for (int c = 0; c < 3; c++)
        for (int i = 0; i < 256; i++) gwrite16(ARG(1) + (uint32_t)(2 * (c * 256 + i)), (uint16_t)(i * 257));
    RET(1);
}
WAPI(gdi32, SetDeviceGammaRamp, 2) { RET(1); }

// --- objects: handles without content ---------------------------------------------------------------------------
static uint32_t next_obj = 0x70000;
static uint32_t new_obj(void) { return __atomic_add_fetch(&next_obj, 4, __ATOMIC_RELAXED); }
WAPI(gdi32, CreateSolidBrush, 1) { RET(new_obj()); }
WAPI(gdi32, CreatePatternBrush, 1) { RET(new_obj()); }
WAPI(gdi32, CreatePen, 3) { RET(new_obj()); }
WAPI(gdi32, CreateFontA, 14) { RET(new_obj()); }
WAPI(gdi32, CreateFontW, 14) { RET(new_obj()); }
WAPI(gdi32, CreateFontIndirectA, 1) { RET(new_obj()); }
WAPI(gdi32, CreateFontIndirectW, 1) { RET(new_obj()); }
WAPI(gdi32, CreateBitmap, 5) { RET(new_obj()); }
WAPI(gdi32, CreateCompatibleBitmap, 3) { RET(new_obj()); }
WAPI(gdi32, CreateDIBitmap, 6) { RET(new_obj()); }
// CreateDIBSection(hdc, BITMAPINFO*, usage, void **bits, section, offset)
WAPI(gdi32, CreateDIBSection, 6) {
    gaddr_t bi = ARG(1);
    int32_t w = (int32_t)gread32(bi + 4), h = (int32_t)gread32(bi + 8);
    uint32_t bpp = gread16(bi + 14);
    if (h < 0) h = -h;
    uint32_t stride = ((uint32_t)w * bpp / 8 + 3) & ~3u;
    gaddr_t bits = gheap_calloc(1, stride * (uint32_t)h + 16);
    if (ARG(3)) gwrite32(ARG(3), bits);
    RET(new_obj());
}
WAPI(gdi32, GetStockObject, 1) { RET(0x7f000 + ARG(0) * 4); }
WAPI(gdi32, SelectObject, 2) {
    struct dc *d = dc_get(ARG(0));
    uint32_t k = (ARG(1) >> 2) & 7, old = d ? d->objects[k] : 0;
    if (d) d->objects[k] = ARG(1);
    RET(old ? old : 0x7f000);
}
WAPI(gdi32, DeleteObject, 1) { RET(1); }
WAPI(gdi32, GetObjectA, 3) {
    memset(g2h(ARG(2)), 0, ARG(1));
    RET(ARG(1));
}
WAPI(gdi32, GetObjectW, 3) {
    memset(g2h(ARG(2)), 0, ARG(1));
    RET(ARG(1));
}
WAPI(gdi32, SetBkMode, 2) { RET(1); }
WAPI(gdi32, SetBkColor, 2) { RET(0); }
WAPI(gdi32, SetTextColor, 2) { RET(0); }
WAPI(gdi32, SetTextAlign, 2) { RET(0); }
WAPI(gdi32, TextOutA, 5) { RET(1); }
WAPI(gdi32, TextOutW, 5) { RET(1); }
WAPI(gdi32, ExtTextOutA, 8) { RET(1); }
WAPI(gdi32, ExtTextOutW, 8) { RET(1); }
WAPI(gdi32, BitBlt, 9) { RET(1); }
WAPI(gdi32, StretchBlt, 11) { RET(1); }
WAPI(gdi32, PatBlt, 6) { RET(1); }
WAPI(gdi32, StretchDIBits, 13) { RET(ARG(4) ? ARG(4) : 1); }
WAPI(gdi32, SetDIBitsToDevice, 12) { RET(ARG(5)); }
WAPI(gdi32, Rectangle, 5) { RET(1); }
WAPI(gdi32, MoveToEx, 4) { RET(1); }
WAPI(gdi32, LineTo, 3) { RET(1); }
WAPI(gdi32, GdiFlush, 0) { RET(1); }
// GetTextExtentPoint32(hdc, str, n, SIZE*): a fixed 8x16 cell
WAPI(gdi32, GetTextExtentPoint32A, 4) {
    gwrite32(ARG(3), ARG(2) * 8);
    gwrite32(ARG(3) + 4, 16);
    RET(1);
}
WAPI(gdi32, GetTextExtentPoint32W, 4) {
    gwrite32(ARG(3), ARG(2) * 8);
    gwrite32(ARG(3) + 4, 16);
    RET(1);
}
// TEXTMETRIC: height, ascent, descent, internal leading, external leading, avg width, max width, ...
static void text_metrics(gaddr_t p, uint32_t size) {
    memset(g2h(p), 0, size);
    gwrite32(p, 16);
    gwrite32(p + 4, 13);
    gwrite32(p + 8, 3);
    gwrite32(p + 20, 8);
    gwrite32(p + 24, 8);
    gwrite32(p + 28, 400);
}
WAPI(gdi32, GetTextMetricsA, 2) {
    text_metrics(ARG(1), 56);
    RET(1);
}
WAPI(gdi32, GetTextMetricsW, 2) {
    text_metrics(ARG(1), 60);
    RET(1);
}

// --- wgl -------------------------------------------------------------------------------------------------------
struct glctx {
    CGLContextObj cgl;
    NSOpenGLContext *ns;
    uint32_t hwnd; // window the context draws into (set at MakeCurrent)
    NSView *view;  // attached view
};
#define MAX_GLCTX 64
static struct glctx ctxs[MAX_GLCTX];
static _Thread_local int cur_ctx = -1;
static _Thread_local uint32_t cur_dc;

static struct glctx *ctx_get(uint32_t h) {
    uint32_t i = h - 0x90000;
    return h >= 0x90000 && i < MAX_GLCTX && ctxs[i].cgl ? &ctxs[i] : NULL;
}

// Attach the context to its window's view (once the window exists).
static void attach(struct glctx *c) {
    NSView *v = (__bridge NSView *)win_hwnd_view(c->hwnd);
    if (!v || v == c->view) return;
    v.wantsBestResolutionOpenGLSurface = NO; // GL pixels = Windows pixels = points
    if (!c->ns) c->ns = [[NSOpenGLContext alloc] initWithCGLContextObj:c->cgl];
    [c->ns setView:v];
    [c->ns update];
    c->view = v;
    LOGI("wgl: context %u draws into window %#x (%gx%g)", (unsigned)(c - ctxs), c->hwnd, v.bounds.size.width,
         v.bounds.size.height);
}

void win_gl_view_resized(uint32_t hwnd) {
    for (int i = 0; i < MAX_GLCTX; i++)
        if (ctxs[i].cgl && ctxs[i].hwnd == hwnd && ctxs[i].ns) [ctxs[i].ns update];
}

WAPI(opengl32, wglCreateContext, 1) {
    struct dc *d = dc_get(ARG(0));
    CGLPixelFormatAttribute attrs[] = {kCGLPFAAccelerated,
                                       kCGLPFADoubleBuffer,
                                       kCGLPFAColorSize,
                                       (CGLPixelFormatAttribute)24,
                                       kCGLPFAAlphaSize,
                                       (CGLPixelFormatAttribute)8,
                                       kCGLPFADepthSize,
                                       (CGLPixelFormatAttribute)24,
                                       kCGLPFAStencilSize,
                                       (CGLPixelFormatAttribute)8,
                                       kCGLPFAOpenGLProfile,
                                       (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
                                       (CGLPixelFormatAttribute)0};
    CGLPixelFormatObj pf;
    GLint n;
    if (CGLChoosePixelFormat(attrs, &pf, &n) != kCGLNoError || !pf) {
        LOGE("wgl: no pixel format");
        RET(0);
    }
    // all contexts share objects (wglShareLists is then a no-op)
    CGLContextObj share = NULL;
    for (int i = 0; i < MAX_GLCTX && !share; i++) share = ctxs[i].cgl;
    CGLContextObj cgl;
    CGLError e = CGLCreateContext(pf, share, &cgl);
    CGLReleasePixelFormat(pf);
    if (e != kCGLNoError) {
        LOGE("wgl: CGLCreateContext failed (%d)", e);
        RET(0);
    }
    for (int i = 0; i < MAX_GLCTX; i++)
        if (!ctxs[i].cgl) {
            ctxs[i] = (struct glctx){.cgl = cgl, .hwnd = d ? d->hwnd : 0};
            LOGI("wgl: context %d created", i);
            RET(0x90000 + (uint32_t)i);
        }
    RET(0);
}

WAPI(opengl32, wglDeleteContext, 1) {
    struct glctx *c = ctx_get(ARG(0));
    if (!c) RET(0);
    if (cur_ctx == (int)(c - ctxs)) {
        CGLSetCurrentContext(NULL);
        cur_ctx = -1;
    }
    if (c->ns) {
        [c->ns clearDrawable];
        [c->ns release];
    }
    CGLReleaseContext(c->cgl);
    memset(c, 0, sizeof *c);
    RET(1);
}

WAPI(opengl32, wglMakeCurrent, 2) {
    if (!ARG(1)) {
        CGLSetCurrentContext(NULL);
        cur_ctx = -1;
        cur_dc = 0;
        RET(1);
    }
    struct glctx *c = ctx_get(ARG(1));
    struct dc *d = dc_get(ARG(0));
    if (!c) RET(0);
    if (d && d->hwnd && d->hwnd != c->hwnd) {
        c->hwnd = d->hwnd;
        c->view = nil;
    }
    attach(c);
    CGLSetCurrentContext(c->cgl);
    cur_ctx = (int)(c - ctxs);
    cur_dc = ARG(0);
    RET(1);
}
WAPI(opengl32, wglGetCurrentContext, 0) { RET(cur_ctx >= 0 ? 0x90000 + (uint32_t)cur_ctx : 0); }
WAPI(opengl32, wglGetCurrentDC, 0) { RET(cur_dc); }
WAPI(opengl32, wglShareLists, 2) { RET(1); }
WAPI(opengl32, wglCopyContext, 3) { RET(1); }
WAPI(opengl32, wglCreateLayerContext, 2) { RET(0); }

// DXH_WIN_SHOT=<dir>: every DXH_WIN_SHOT_SECS (default 5) seconds the presented
// frame is written to <dir>/frame-<n>.png (testing without looking at the screen).
static void maybe_screenshot(uint32_t hwnd) {
    static const char *dir;
    static int secs = -1, n;
    static uint64_t last;
    if (secs < 0) {
        dir = getenv("DXH_WIN_SHOT");
        secs = getenv("DXH_WIN_SHOT_SECS") ? atoi(getenv("DXH_WIN_SHOT_SECS")) : 5;
    }
    if (!dir) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (last && now - last < (uint64_t)secs * 1000000000ull) return;
    last = now;
    int w, h;
    if (!win_hwnd_size(hwnd, &w, &h) || w <= 0 || h <= 0) return;
    uint8_t *px = malloc((size_t)w * h * 4);
    glReadBuffer(GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    // flip to top-down
    size_t row = (size_t)w * 4;
    uint8_t *tmp = malloc(row);
    for (int y = 0; y < h / 2; y++) {
        memcpy(tmp, px + row * y, row);
        memcpy(px + row * y, px + row * (h - 1 - y), row);
        memcpy(px + row * (h - 1 - y), tmp, row);
    }
    free(tmp);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef bc = CGBitmapContextCreate(px, w, h, 8, row, cs, kCGImageAlphaNoneSkipLast);
    CGImageRef img = CGBitmapContextCreateImage(bc);
    char path[1024];
    snprintf(path, sizeof path, "%s/frame-%03d.png", dir, n++);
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
    free(px);
    LOGI("wgl: screenshot %s", path);
}

static uint32_t swap(uint32_t hdc) {
    struct dc *d = dc_get(hdc);
    if (cur_ctx < 0) return 0;
    struct glctx *c = &ctxs[cur_ctx];
    if (d && d->hwnd && d->hwnd != c->hwnd) c->hwnd = d->hwnd, c->view = nil;
    attach(c);
    maybe_screenshot(c->hwnd);
    CGLFlushDrawable(c->cgl);
    return 1;
}
WAPI(gdi32, SwapBuffers, 1) { RET(swap(ARG(0))); }
WAPI(opengl32, wglSwapBuffers, 1) { RET(swap(ARG(0))); }
WAPI(opengl32, wglSwapLayerBuffers, 2) { RET(swap(ARG(0))); }

WAPI(opengl32, wglSwapIntervalEXT, 1) {
    if (cur_ctx >= 0) {
        GLint v = (GLint)ARG(0);
        CGLSetParameter(ctxs[cur_ctx].cgl, kCGLCPSwapInterval, &v);
    }
    RET(1);
}
WAPI(opengl32, wglGetSwapIntervalEXT, 0) {
    GLint v = 0;
    if (cur_ctx >= 0) CGLGetParameter(ctxs[cur_ctx].cgl, kCGLCPSwapInterval, &v);
    RET((uint32_t)v);
}

WAPI(opengl32, wglGetProcAddress, 1) {
    char full[256];
    snprintf(full, sizeof full, "opengl32.dll!%s", ARGS(0));
    gaddr_t a = hostsym_lookup(full);
    LOGI("wgl: wglGetProcAddress(%s) = %#x", ARGS(0), a);
    RET(a);
}

// --- GL functions that need more than forwarding -------------------------------------------------------------------
WAPI(opengl32, glGetString, 1) {
    static struct { GLenum name; gaddr_t s; } cache[8];
    GLenum name = ARG(0);
    for (int i = 0; i < 8; i++)
        if (cache[i].s && cache[i].name == name) RET(cache[i].s);
    const char *s = (const char *)glGetString(name);
    if (!s) RET(0);
    gaddr_t g = gheap_strdup(s);
    for (int i = 0; i < 8; i++)
        if (!cache[i].s) {
            cache[i].name = name, cache[i].s = g;
            break;
        }
    LOGI("wgl: glGetString(%#x) = %s", name, s);
    RET(g);
}
WAPI(opengl32, glGetPointerv, 2) {
    gwrite32(ARG(1), 0);
}
