// Direct3D 8: the objects and the state; d3d8_mtl.m draws (Metal).
//
// Adapter questions are answered like a shader-capable card of 2003, resources
// (textures, surfaces, vertex and index buffers) are plain guest memory that
// can be locked and filled, state is stored and returned. Fixed function draws
// into the back buffer are drawn; draws with vertex or pixel shaders and draws
// into other render targets are still skipped. Present paces to 60 Hz. With
// DXH_COM_LOG=1 the first call of every method and call counts every 10 s show
// what a game uses.
//
// DXH_D3D_WINDOW=<w>x<h>: size of the window of a fullscreen device (default:
// the whole screen).
#include "com.h"
#include "d3d8_mtl.h"
#include "d3d8_shader.h"

#include "../gmem.h"

#include <CoreGraphics/CoreGraphics.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define D3D_OK 0u
#define D3DERR_INVALIDCALL 0x8876086cu
#define D3DERR_NOTAVAILABLE 0x8876086au
#define D3DERR_NOTFOUND 0x88760866u

enum {
    D3DFMT_R8G8B8 = 20, D3DFMT_A8R8G8B8 = 21, D3DFMT_X8R8G8B8 = 22, D3DFMT_R5G6B5 = 23, D3DFMT_X1R5G5B5 = 24,
    D3DFMT_A1R5G5B5 = 25, D3DFMT_A4R4G4B4 = 26, D3DFMT_A8 = 28, D3DFMT_P8 = 41, D3DFMT_L8 = 50, D3DFMT_A8L8 = 51,
    D3DFMT_V8U8 = 60, D3DFMT_L6V5U5 = 61, D3DFMT_X8L8V8U8 = 62, D3DFMT_Q8W8V8U8 = 63, D3DFMT_D16_LOCKABLE = 70,
    D3DFMT_D32 = 71, D3DFMT_D24S8 = 75, D3DFMT_D16 = 80, D3DFMT_D24X8 = 77, D3DFMT_INDEX16 = 101, D3DFMT_INDEX32 = 102,
    D3DFMT_DXT1 = 0x31545844, D3DFMT_DXT2 = 0x32545844, D3DFMT_DXT3 = 0x33545844, D3DFMT_DXT4 = 0x34545844,
    D3DFMT_DXT5 = 0x35545844,
};
enum { D3DRTYPE_SURFACE = 1, D3DRTYPE_VOLUME, D3DRTYPE_TEXTURE, D3DRTYPE_VOLUMETEXTURE, D3DRTYPE_CUBETEXTURE,
       D3DRTYPE_VERTEXBUFFER, D3DRTYPE_INDEXBUFFER };

static const char *fmt_name(uint32_t f) {
    static _Thread_local char buf[16];
    switch (f) {
    case D3DFMT_R8G8B8: return "R8G8B8";
    case D3DFMT_A8R8G8B8: return "A8R8G8B8";
    case D3DFMT_X8R8G8B8: return "X8R8G8B8";
    case D3DFMT_R5G6B5: return "R5G6B5";
    case D3DFMT_X1R5G5B5: return "X1R5G5B5";
    case D3DFMT_A1R5G5B5: return "A1R5G5B5";
    case D3DFMT_A4R4G4B4: return "A4R4G4B4";
    case D3DFMT_A8: return "A8";
    case D3DFMT_P8: return "P8";
    case D3DFMT_L8: return "L8";
    case D3DFMT_A8L8: return "A8L8";
    case D3DFMT_V8U8: return "V8U8";
    case D3DFMT_L6V5U5: return "L6V5U5";
    case D3DFMT_X8L8V8U8: return "X8L8V8U8";
    case D3DFMT_Q8W8V8U8: return "Q8W8V8U8";
    case D3DFMT_D16_LOCKABLE: return "D16_LOCKABLE";
    case D3DFMT_D32: return "D32";
    case D3DFMT_D24S8: return "D24S8";
    case D3DFMT_D24X8: return "D24X8";
    case D3DFMT_D16: return "D16";
    }
    if (f > 0x10000) snprintf(buf, sizeof buf, "%c%c%c%c", f & 0xff, f >> 8 & 0xff, f >> 16 & 0xff, f >> 24);
    else snprintf(buf, sizeof buf, "fmt%u", f);
    return buf;
}

// Bytes per pixel; 0 for block-compressed formats (*block = bytes per 4x4 block).
static uint32_t fmt_bpp(uint32_t f, uint32_t *block) {
    *block = 0;
    switch (f) {
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_X8L8V8U8: case D3DFMT_Q8W8V8U8: case D3DFMT_D32:
    case D3DFMT_D24S8: case D3DFMT_D24X8: return 4;
    case D3DFMT_R8G8B8: return 3;
    case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_A8L8:
    case D3DFMT_V8U8: case D3DFMT_L6V5U5: case D3DFMT_D16: case D3DFMT_D16_LOCKABLE: return 2;
    case D3DFMT_A8: case D3DFMT_P8: case D3DFMT_L8: return 1;
    case D3DFMT_DXT1: *block = 8; return 0;
    case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5: *block = 16; return 0;
    }
    return 4;
}

static bool fmt_known(uint32_t f) {
    uint32_t b;
    return fmt_bpp(f, &b) != 4 || b || f == D3DFMT_A8R8G8B8 || f == D3DFMT_X8R8G8B8 || f == D3DFMT_X8L8V8U8 ||
           f == D3DFMT_Q8W8V8U8 || f == D3DFMT_D32 || f == D3DFMT_D24S8 || f == D3DFMT_D24X8;
}

// --- surfaces ---------------------------------------------------------------------------------------------
struct d3d_surface {
    uint32_t w, h, d, fmt, usage, pool, type;
    uint32_t bpp, block, pitch, slice, size;
    gaddr_t data;
    gaddr_t container; // texture object, 0 for stand-alone surfaces
    bool dirty;        // locked since the last upload to the host texture
};

static void surface_init(struct d3d_surface *s, uint32_t w, uint32_t h, uint32_t d, uint32_t fmt, uint32_t usage, uint32_t pool) {
    memset(s, 0, sizeof *s);
    s->w = w ? w : 1, s->h = h ? h : 1, s->d = d ? d : 1;
    s->fmt = fmt, s->usage = usage, s->pool = pool, s->type = D3DRTYPE_SURFACE;
    s->bpp = fmt_bpp(fmt, &s->block);
    if (s->block) {
        s->pitch = (s->w + 3) / 4 * s->block;
        s->slice = s->pitch * ((s->h + 3) / 4);
    } else {
        s->pitch = s->w * s->bpp;
        s->slice = s->pitch * s->h;
    }
    s->size = s->slice * s->d;
    s->data = gheap_calloc(1, s->size + 16);
    if (!s->data) fatal("d3d8: no guest memory for a %ux%ux%u %s surface", s->w, s->h, s->d, fmt_name(fmt));
}

static struct com_iface IDirect3DSurface8, IDirect3DVolume8;
static gaddr_t device_obj, d3d_obj;

static void add_ref(gaddr_t obj) {
    if (obj) gwrite32(obj + 4, gread32(obj + 4) + 1);
}

// GetDevice(this, out)
static void res_get_device(struct guest_regs *r) {
    add_ref(device_obj);
    gwrite32(ARG(1), device_obj);
    RET(D3D_OK);
}
// GetContainer(this, riid, out)
static void surf_get_container(struct guest_regs *r) {
    struct d3d_surface *s = com_state(ARG(0));
    gaddr_t c = s->container ? s->container : device_obj;
    add_ref(c);
    gwrite32(ARG(2), c);
    RET(D3D_OK);
}
// D3DSURFACE_DESC: Format, Type, Usage, Pool, Size, MultiSampleType, Width, Height
static void write_surface_desc(gaddr_t p, const struct d3d_surface *s) {
    gwrite32(p, s->fmt);
    gwrite32(p + 4, s->type);
    gwrite32(p + 8, s->usage);
    gwrite32(p + 12, s->pool);
    gwrite32(p + 16, s->size);
    gwrite32(p + 20, 0);
    gwrite32(p + 24, s->w);
    gwrite32(p + 28, s->h);
}
static void surf_get_desc(struct guest_regs *r) {
    write_surface_desc(ARG(1), com_state(ARG(0)));
    RET(D3D_OK);
}
// D3DLOCKED_RECT {Pitch, pBits}; RECT {left, top, right, bottom}
static void lock_rect(struct d3d_surface *s, gaddr_t out, gaddr_t rect, uint32_t flags) {
    uint32_t off = 0;
    if (!(flags & 0x10)) s->dirty = true; // not D3DLOCK_READONLY
    if (rect) {
        uint32_t left = gread32(rect), top = gread32(rect + 4);
        off = s->block ? top / 4 * s->pitch + left / 4 * s->block : top * s->pitch + left * s->bpp;
        if (off >= s->size) off = 0;
    }
    gwrite32(out, s->pitch);
    gwrite32(out + 4, s->data + off);
}
// LockRect(this, D3DLOCKED_RECT*, RECT*, flags)
static void surf_lock_rect(struct guest_regs *r) {
    lock_rect(com_state(ARG(0)), ARG(1), ARG(2), ARG(3));
    RET(D3D_OK);
}

static const struct com_method surf_methods[] = {
    COM_UNKNOWN,
    {"GetDevice", 2, res_get_device, 0},
    {"SetPrivateData", 5, NULL, D3D_OK},
    {"GetPrivateData", 4, NULL, D3DERR_NOTFOUND},
    {"FreePrivateData", 2, NULL, D3D_OK},
    {"GetContainer", 3, surf_get_container, 0},
    {"GetDesc", 2, surf_get_desc, 0},
    {"LockRect", 4, surf_lock_rect, 0},
    {"UnlockRect", 1, NULL, D3D_OK},
};
static COM_IFACE(IDirect3DSurface8, surf_methods);

// D3DVOLUME_DESC: Format, Type, Usage, Pool, Size, Width, Height, Depth
static void write_volume_desc(gaddr_t p, const struct d3d_surface *s) {
    gwrite32(p, s->fmt);
    gwrite32(p + 4, D3DRTYPE_VOLUME);
    gwrite32(p + 8, s->usage);
    gwrite32(p + 12, s->pool);
    gwrite32(p + 16, s->size);
    gwrite32(p + 20, s->w);
    gwrite32(p + 24, s->h);
    gwrite32(p + 28, s->d);
}
static void vol_get_desc(struct guest_regs *r) {
    write_volume_desc(ARG(1), com_state(ARG(0)));
    RET(D3D_OK);
}
// D3DLOCKED_BOX {RowPitch, SlicePitch, pBits}; D3DBOX {Left, Top, Right, Bottom, Front, Back}
static void lock_box(const struct d3d_surface *s, gaddr_t out, gaddr_t box) {
    uint32_t off = 0;
    if (box) {
        off = gread32(box + 16) * s->slice + gread32(box + 4) * s->pitch + gread32(box) * s->bpp;
        if (off >= s->size) off = 0;
    }
    gwrite32(out, s->pitch);
    gwrite32(out + 4, s->slice);
    gwrite32(out + 8, s->data + off);
}
static void vol_lock_box(struct guest_regs *r) {
    lock_box(com_state(ARG(0)), ARG(1), ARG(2));
    RET(D3D_OK);
}
static const struct com_method vol_methods[] = {
    COM_UNKNOWN,
    {"GetDevice", 2, res_get_device, 0},
    {"SetPrivateData", 5, NULL, D3D_OK},
    {"GetPrivateData", 4, NULL, D3DERR_NOTFOUND},
    {"FreePrivateData", 2, NULL, D3D_OK},
    {"GetContainer", 3, surf_get_container, 0},
    {"GetDesc", 2, vol_get_desc, 0},
    {"LockBox", 4, vol_lock_box, 0},
    {"UnlockBox", 1, NULL, D3D_OK},
};
static COM_IFACE(IDirect3DVolume8, vol_methods);

static gaddr_t new_surface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool) {
    struct d3d_surface *s = malloc(sizeof *s);
    surface_init(s, w, h, 1, fmt, usage, pool);
    return com_new(&IDirect3DSurface8, s);
}

// --- textures ---------------------------------------------------------------------------------------------
struct d3d_texture {
    uint32_t type, levels, faces, lod, priority;
    struct d3d_surface *surf; // faces * levels
    void *host;               // d3dm texture, NULL: format not handled
};
static void unbind_texture(gaddr_t obj);

static void tex_release(struct guest_regs *r) {
    uint32_t n = gread32(ARG(0) + 4) - 1;
    gwrite32(ARG(0) + 4, n);
    if (!n) {
        struct d3d_texture *t = com_state(ARG(0));
        unbind_texture(ARG(0));
        d3dm_texture_free(t->host);
        for (uint32_t i = 0; i < t->faces * t->levels; i++) gheap_free(t->surf[i].data);
        free(t->surf);
        free(t);
        gheap_free(ARG(0));
    }
    RET(n);
}
static void res_set_priority(struct guest_regs *r) {
    struct d3d_texture *t = com_state(ARG(0));
    uint32_t old = t->priority;
    t->priority = ARG(1);
    RET(old);
}
static void res_get_priority(struct guest_regs *r) { RET(((struct d3d_texture *)com_state(ARG(0)))->priority); }
static void tex_get_type(struct guest_regs *r) { RET(((struct d3d_texture *)com_state(ARG(0)))->type); }
static void tex_set_lod(struct guest_regs *r) {
    struct d3d_texture *t = com_state(ARG(0));
    uint32_t old = t->lod;
    t->lod = ARG(1);
    RET(old);
}
static void tex_get_lod(struct guest_regs *r) { RET(((struct d3d_texture *)com_state(ARG(0)))->lod); }
static void tex_get_level_count(struct guest_regs *r) { RET(((struct d3d_texture *)com_state(ARG(0)))->levels); }

static struct d3d_surface *tex_level(struct guest_regs *r, uint32_t face, uint32_t level) {
    struct d3d_texture *t = com_state(ARG(0));
    if (level >= t->levels || face >= t->faces) return NULL;
    return &t->surf[face * t->levels + level];
}
// GetLevelDesc(this, level, desc)
static void tex_get_level_desc(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, 0, ARG(1));
    if (!s) RET(D3DERR_INVALIDCALL);
    if (s->type == D3DRTYPE_VOLUME) write_volume_desc(ARG(2), s);
    else write_surface_desc(ARG(2), s);
    RET(D3D_OK);
}
// GetSurfaceLevel(this, level, out): a surface object for the level's memory
static void tex_get_surface_level(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, 0, ARG(1));
    gwrite32(ARG(2), s ? com_new(&IDirect3DSurface8, s) : 0);
    RET(s ? D3D_OK : D3DERR_INVALIDCALL);
}
// LockRect(this, level, D3DLOCKED_RECT*, RECT*, flags)
static void tex_lock_rect(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, 0, ARG(1));
    if (!s) RET(D3DERR_INVALIDCALL);
    lock_rect(s, ARG(2), ARG(3), ARG(4));
    RET(D3D_OK);
}
#define RESOURCE_METHODS                                                                           \
    {"QueryInterface", 3, com_query_interface, 0}, {"AddRef", 1, com_add_ref, 0},                  \
    {"Release", 1, tex_release, 0}, {"GetDevice", 2, res_get_device, 0},                           \
    {"SetPrivateData", 5, NULL, D3D_OK}, {"GetPrivateData", 4, NULL, D3DERR_NOTFOUND},             \
    {"FreePrivateData", 2, NULL, D3D_OK}, {"SetPriority", 2, res_set_priority, 0},                 \
    {"GetPriority", 1, res_get_priority, 0}, {"PreLoad", 1, NULL, 0}
#define TEXTURE_METHODS                                                                            \
    RESOURCE_METHODS, {"GetType", 1, tex_get_type, 0}, {"SetLOD", 2, tex_set_lod, 0},              \
    {"GetLOD", 1, tex_get_lod, 0}, {"GetLevelCount", 1, tex_get_level_count, 0}

static const struct com_method tex_methods[] = {
    TEXTURE_METHODS,
    {"GetLevelDesc", 3, tex_get_level_desc, 0},
    {"GetSurfaceLevel", 3, tex_get_surface_level, 0},
    {"LockRect", 5, tex_lock_rect, 0},
    {"UnlockRect", 2, NULL, D3D_OK},
    {"AddDirtyRect", 2, NULL, D3D_OK},
};
static COM_IFACE(IDirect3DTexture8, tex_methods);

// GetCubeMapSurface(this, face, level, out)
static void cube_get_surface(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, ARG(1), ARG(2));
    gwrite32(ARG(3), s ? com_new(&IDirect3DSurface8, s) : 0);
    RET(s ? D3D_OK : D3DERR_INVALIDCALL);
}
// LockRect(this, face, level, D3DLOCKED_RECT*, RECT*, flags)
static void cube_lock_rect(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, ARG(1), ARG(2));
    if (!s) RET(D3DERR_INVALIDCALL);
    lock_rect(s, ARG(3), ARG(4), ARG(5));
    RET(D3D_OK);
}
static const struct com_method cube_methods[] = {
    TEXTURE_METHODS,
    {"GetLevelDesc", 3, tex_get_level_desc, 0},
    {"GetCubeMapSurface", 4, cube_get_surface, 0},
    {"LockRect", 6, cube_lock_rect, 0},
    {"UnlockRect", 3, NULL, D3D_OK},
    {"AddDirtyRect", 3, NULL, D3D_OK},
};
static COM_IFACE(IDirect3DCubeTexture8, cube_methods);

// GetVolumeLevel(this, level, out)
static void voltex_get_volume_level(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, 0, ARG(1));
    gwrite32(ARG(2), s ? com_new(&IDirect3DVolume8, s) : 0);
    RET(s ? D3D_OK : D3DERR_INVALIDCALL);
}
// LockBox(this, level, D3DLOCKED_BOX*, D3DBOX*, flags)
static void voltex_lock_box(struct guest_regs *r) {
    struct d3d_surface *s = tex_level(r, 0, ARG(1));
    if (!s) RET(D3DERR_INVALIDCALL);
    lock_box(s, ARG(2), ARG(3));
    RET(D3D_OK);
}
static const struct com_method voltex_methods[] = {
    TEXTURE_METHODS,
    {"GetLevelDesc", 3, tex_get_level_desc, 0},
    {"GetVolumeLevel", 3, voltex_get_volume_level, 0},
    {"LockBox", 5, voltex_lock_box, 0},
    {"UnlockBox", 2, NULL, D3D_OK},
    {"AddDirtyBox", 2, NULL, D3D_OK},
};
static COM_IFACE(IDirect3DVolumeTexture8, voltex_methods);

static uint64_t tex_bytes; // created so far (statistics)
static uint32_t tex_count;

static gaddr_t new_texture(struct com_iface *iface, uint32_t type, uint32_t w, uint32_t h, uint32_t d, uint32_t levels,
                           uint32_t usage, uint32_t fmt, uint32_t pool) {
    uint32_t full = 1;
    for (uint32_t m = w > h ? w : h, dd = d; m > 1 || dd > 1; m >>= 1, dd >>= 1) full++;
    if (!levels || levels > full) levels = full;
    struct d3d_texture *t = calloc(1, sizeof *t);
    t->type = type;
    t->levels = levels;
    t->faces = type == D3DRTYPE_CUBETEXTURE ? 6 : 1;
    t->surf = calloc(t->faces * levels, sizeof *t->surf);
    gaddr_t obj = com_new(iface, t);
    for (uint32_t f = 0; f < t->faces; f++)
        for (uint32_t l = 0; l < levels; l++) {
            struct d3d_surface *s = &t->surf[f * levels + l];
            surface_init(s, w >> l, h >> l, d >> l, fmt, usage, pool);
            s->container = obj;
            if (type == D3DRTYPE_VOLUMETEXTURE) s->type = D3DRTYPE_VOLUME;
            tex_bytes += s->size;
        }
    if (type != D3DRTYPE_VOLUMETEXTURE) {
        t->host = d3dm_texture_new(fmt, w, h, levels, type == D3DRTYPE_CUBETEXTURE, usage & 1);
        static int logged;
        if (!t->host && logged++ < 16) LOGI("d3d8: no host texture for format %s yet", fmt_name(fmt));
    }
    tex_count++;
    return obj;
}

// --- vertex and index buffers -----------------------------------------------------------------------------
struct d3d_buffer {
    uint32_t type, size, usage, fvf_or_fmt, pool, priority;
    gaddr_t data;
};
static void buf_release(struct guest_regs *r) {
    uint32_t n = gread32(ARG(0) + 4) - 1;
    gwrite32(ARG(0) + 4, n);
    if (!n) {
        struct d3d_buffer *b = com_state(ARG(0));
        gheap_free(b->data);
        free(b);
        gheap_free(ARG(0));
    }
    RET(n);
}
static void buf_get_type(struct guest_regs *r) { RET(((struct d3d_buffer *)com_state(ARG(0)))->type); }
// Lock(this, offset, size, BYTE **data, flags)
static void buf_lock(struct guest_regs *r) {
    struct d3d_buffer *b = com_state(ARG(0));
    if (ARG(1) > b->size) RET(D3DERR_INVALIDCALL);
    gwrite32(ARG(3), b->data + ARG(1));
    RET(D3D_OK);
}
// D3DVERTEXBUFFER_DESC: Format, Type, Usage, Pool, Size, FVF; D3DINDEXBUFFER_DESC: the same without FVF
static void buf_get_desc(struct guest_regs *r) {
    struct d3d_buffer *b = com_state(ARG(0));
    gaddr_t p = ARG(1);
    bool vb = b->type == D3DRTYPE_VERTEXBUFFER;
    gwrite32(p, vb ? 100 : b->fvf_or_fmt); // D3DFMT_VERTEXDATA
    gwrite32(p + 4, b->type);
    gwrite32(p + 8, b->usage);
    gwrite32(p + 12, b->pool);
    gwrite32(p + 16, b->size);
    if (vb) gwrite32(p + 20, b->fvf_or_fmt);
    RET(D3D_OK);
}
static const struct com_method buf_methods[] = {
    {"QueryInterface", 3, com_query_interface, 0},
    {"AddRef", 1, com_add_ref, 0},
    {"Release", 1, buf_release, 0},
    {"GetDevice", 2, res_get_device, 0},
    {"SetPrivateData", 5, NULL, D3D_OK},
    {"GetPrivateData", 4, NULL, D3DERR_NOTFOUND},
    {"FreePrivateData", 2, NULL, D3D_OK},
    {"SetPriority", 2, NULL, 0},
    {"GetPriority", 1, NULL, 0},
    {"PreLoad", 1, NULL, 0},
    {"GetType", 1, buf_get_type, 0},
    {"Lock", 5, buf_lock, 0},
    {"Unlock", 1, NULL, D3D_OK},
    {"GetDesc", 2, buf_get_desc, 0},
};
static COM_IFACE(IDirect3DVertexBuffer8, buf_methods);
static COM_IFACE(IDirect3DIndexBuffer8, buf_methods);

static gaddr_t new_buffer(uint32_t type, uint32_t size, uint32_t usage, uint32_t fvf_or_fmt, uint32_t pool) {
    struct d3d_buffer *b = calloc(1, sizeof *b);
    b->type = type, b->size = size, b->usage = usage, b->fvf_or_fmt = fvf_or_fmt, b->pool = pool;
    b->data = gheap_calloc(1, size + 16);
    if (!b->data) fatal("d3d8: no guest memory for a buffer of %u bytes", size);
    return com_new(type == D3DRTYPE_VERTEXBUFFER ? &IDirect3DVertexBuffer8 : &IDirect3DIndexBuffer8, b);
}

// --- adapter ----------------------------------------------------------------------------------------------
static void desktop_size(uint32_t *w, uint32_t *h) {
    CGDirectDisplayID d = CGMainDisplayID();
    *w = (uint32_t)CGDisplayPixelsWide(d);
    *h = (uint32_t)CGDisplayPixelsHigh(d);
    if (!*w || !*h) *w = 1920, *h = 1080; // displays asleep
}

static const uint16_t modes[][2] = {{640, 480},  {800, 600},   {1024, 768},  {1152, 864},  {1280, 720},
                                    {1280, 800}, {1280, 1024}, {1440, 900},  {1600, 900},  {1600, 1200},
                                    {1680, 1050}, {1920, 1080}, {1920, 1200}, {2560, 1440}};
#define NMODES (sizeof modes / sizeof *modes)

// D3DDISPLAYMODE: Width, Height, RefreshRate, Format
static void write_mode(gaddr_t p, uint32_t w, uint32_t h) {
    gwrite32(p, w);
    gwrite32(p + 4, h);
    gwrite32(p + 8, 60);
    gwrite32(p + 12, D3DFMT_X8R8G8B8);
}

// GetAdapterIdentifier(this, adapter, flags, D3DADAPTER_IDENTIFIER8*)
static void d3d_get_adapter_identifier(struct guest_regs *r) {
    gaddr_t p = ARG(3);
    memset(g2h(p), 0, 1068);
    // A card of the game's time, so that vendor and device checks choose a known path.
    strcpy((char *)g2h(p), "nv4_disp.dll");
    strcpy((char *)g2h(p + 512), "NVIDIA GeForce FX 5900");
    gwrite32(p + 1024, 0x000d1a4a); // DriverVersion 6.14.13.6730 (low part)
    gwrite32(p + 1028, 0x0006000e);
    gwrite32(p + 1032, 0x10de); // VendorId
    gwrite32(p + 1036, 0x0331); // DeviceId
    gwrite32(p + 1040, 0);
    gwrite32(p + 1044, 0xa1);
    gwrite32(p + 1048, 0xd7b71e3e); // DeviceIdentifier
    gwrite32(p + 1064, 1);          // WHQLLevel
    RET(D3D_OK);
}
// EnumAdapterModes(this, adapter, mode, D3DDISPLAYMODE*)
static void d3d_enum_adapter_modes(struct guest_regs *r) {
    if (ARG(2) >= NMODES) RET(D3DERR_INVALIDCALL);
    write_mode(ARG(3), modes[ARG(2)][0], modes[ARG(2)][1]);
    RET(D3D_OK);
}
// GetAdapterDisplayMode(this, adapter, D3DDISPLAYMODE*)
static void d3d_get_adapter_display_mode(struct guest_regs *r) {
    uint32_t w, h;
    desktop_size(&w, &h);
    write_mode(ARG(2), w, h);
    RET(D3D_OK);
}
// CheckDeviceType(this, adapter, type, display format, back buffer format, windowed)
static void d3d_check_device_type(struct guest_regs *r) {
    bool ok = (ARG(3) == D3DFMT_X8R8G8B8 || ARG(3) == D3DFMT_A8R8G8B8) && (ARG(4) == D3DFMT_X8R8G8B8 || ARG(4) == D3DFMT_A8R8G8B8);
    LOGI("d3d8: CheckDeviceType(type %u, display %s, back buffer %s, windowed %u): %s", ARG(2), fmt_name(ARG(3)),
         fmt_name(ARG(4)), ARG(5), ok ? "ok" : "not available");
    RET(ok ? D3D_OK : D3DERR_NOTAVAILABLE);
}
// CheckDeviceFormat(this, adapter, type, adapter format, usage, resource type, format)
static void d3d_check_device_format(struct guest_regs *r) {
    uint32_t usage = ARG(4), f = ARG(6);
    bool depth = f == D3DFMT_D16 || f == D3DFMT_D24S8 || f == D3DFMT_D24X8 || f == D3DFMT_D32;
    bool ok = fmt_known(f) && f != D3DFMT_P8 && f != D3DFMT_R8G8B8;
    if (usage & 2) ok = ok && depth;                                           // D3DUSAGE_DEPTHSTENCIL
    else if (depth) ok = false;
    if (usage & 1) ok = ok && (f == D3DFMT_X8R8G8B8 || f == D3DFMT_A8R8G8B8 || f == D3DFMT_R5G6B5); // RENDERTARGET
    static int logged;
    if (logged++ < 80)
        LOGI("d3d8: CheckDeviceFormat(usage %#x, resource type %u, %s): %s", usage, ARG(5), fmt_name(f), ok ? "ok" : "not available");
    RET(ok ? D3D_OK : D3DERR_NOTAVAILABLE);
}
// CheckDeviceMultiSampleType(this, adapter, type, format, windowed, samples): none
static void d3d_check_multisample(struct guest_regs *r) { RET(ARG(5) <= 1 ? D3D_OK : D3DERR_NOTAVAILABLE); }

static void put_float(gaddr_t p, float f) {
    uint32_t v;
    memcpy(&v, &f, 4);
    gwrite32(p, v);
}
// D3DCAPS8 (212 bytes) of a DirectX 8.1 card with hardware T&L, vertex shaders 1.1, pixel shaders 1.4.
static void write_caps(gaddr_t c) {
    memset(g2h(c), 0, 212);
    gwrite32(c + 0, 1);              // DeviceType HAL
    gwrite32(c + 12, 0x200a0000);    // Caps2: windowed, fullscreen gamma, dynamic textures
    gwrite32(c + 16, 0x20);          // Caps3: alpha fullscreen flip or discard
    gwrite32(c + 20, 0x80000001);    // PresentationIntervals: immediate, one
    gwrite32(c + 24, 1);             // CursorCaps: color
    gwrite32(c + 28, 0x001bbef0);    // DevCaps: HAL with T&L, pure device
    gwrite32(c + 32, 0x00000ff2);    // PrimitiveMiscCaps
    gwrite32(c + 36, 0x00736191);    // RasterCaps
    gwrite32(c + 40, 0xff);          // ZCmpCaps
    gwrite32(c + 44, 0x1fff);        // SrcBlendCaps
    gwrite32(c + 48, 0x1fff);        // DestBlendCaps
    gwrite32(c + 52, 0xff);          // AlphaCmpCaps
    gwrite32(c + 56, 0x00084208);    // ShadeCaps
    gwrite32(c + 60, 0x0001ec05);    // TextureCaps: perspective, alpha, projected, cube, volume, mip maps
    gwrite32(c + 64, 0x07030700);    // TextureFilterCaps
    gwrite32(c + 68, 0x03030300);    // CubeTextureFilterCaps
    gwrite32(c + 72, 0x03030300);    // VolumeTextureFilterCaps
    gwrite32(c + 76, 0x3f);          // TextureAddressCaps
    gwrite32(c + 80, 0x3f);          // VolumeTextureAddressCaps
    gwrite32(c + 84, 0x1f);          // LineCaps
    gwrite32(c + 88, 4096);          // MaxTextureWidth
    gwrite32(c + 92, 4096);          // MaxTextureHeight
    gwrite32(c + 96, 512);           // MaxVolumeExtent
    gwrite32(c + 100, 8192);         // MaxTextureRepeat
    gwrite32(c + 104, 4096);         // MaxTextureAspectRatio
    gwrite32(c + 108, 8);            // MaxAnisotropy
    put_float(c + 112, 1e10f);       // MaxVertexW
    put_float(c + 116, -1e8f);       // guard band
    put_float(c + 120, -1e8f);
    put_float(c + 124, 1e8f);
    put_float(c + 128, 1e8f);
    gwrite32(c + 136, 0xff);         // StencilCaps
    gwrite32(c + 140, 0x00180008);   // FVFCaps: 8 texture coordinate sets, point size, no strip of unused
    gwrite32(c + 144, 0x03ffffff);   // TextureOpCaps
    gwrite32(c + 148, 8);            // MaxTextureBlendStages
    gwrite32(c + 152, 4);            // MaxSimultaneousTextures
    gwrite32(c + 156, 0x7b);         // VertexProcessingCaps
    gwrite32(c + 160, 8);            // MaxActiveLights
    gwrite32(c + 164, 6);            // MaxUserClipPlanes
    gwrite32(c + 168, 4);            // MaxVertexBlendMatrices
    put_float(c + 176, 64.0f);       // MaxPointSize
    gwrite32(c + 180, 0x000fffff);   // MaxPrimitiveCount
    gwrite32(c + 184, 0x00ffffff);   // MaxVertexIndex
    gwrite32(c + 188, 16);           // MaxStreams
    gwrite32(c + 192, 255);          // MaxStreamStride
    gwrite32(c + 196, 0xfffe0101);   // VertexShaderVersion 1.1
    gwrite32(c + 200, 96);           // MaxVertexShaderConst
    gwrite32(c + 204, 0xffff0104);   // PixelShaderVersion 1.4
    put_float(c + 208, 1.0f);        // MaxPixelShaderValue
}
// GetDeviceCaps(this, adapter, type, D3DCAPS8*)
static void d3d_get_device_caps(struct guest_regs *r) {
    write_caps(ARG(3));
    RET(D3D_OK);
}

// --- device -----------------------------------------------------------------------------------------------
static struct {
    uint32_t adapter, type, hwnd, behavior;
    uint32_t width, height, format, windowed;
    gaddr_t back_buffer, depth, render_target, cur_depth;
    uint32_t rs[256];
    uint32_t tss[8][32];
    float transform[512][16];
    uint8_t viewport[24], material[68];
    gaddr_t textures[8];
    gaddr_t stream[16], indices;
    uint32_t stream_stride[16], base_vertex;
    uint32_t vshader, pshader, next_handle;
    float vconst[256][4], pconst[16][4];
    uint64_t frames, prims, drawn, skipped_shader, skipped_target;
    bool target_ok; // the render target is something the host can draw into
} dev;

static void unbind_texture(gaddr_t obj) {
    for (int i = 0; i < 8; i++)
        if (dev.textures[i] == obj) dev.textures[i] = 0;
}

static uint64_t now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

// D3DPRESENT_PARAMETERS: BackBufferWidth, Height, Format, Count, MultiSampleType, SwapEffect, hDeviceWindow,
// Windowed, EnableAutoDepthStencil, AutoDepthStencilFormat, Flags, FullScreen_RefreshRateInHz, PresentationInterval
static void apply_present_parameters(gaddr_t pp, const char *what) {
    dev.width = gread32(pp), dev.height = gread32(pp + 4), dev.format = gread32(pp + 8);
    dev.windowed = gread32(pp + 28);
    if (!dev.width || !dev.height) desktop_size(&dev.width, &dev.height);
    if (!dev.format) dev.format = D3DFMT_X8R8G8B8;
    LOGI("d3d8: %s: back buffer %ux%u %s x%u, multisample %u, swap effect %u, window %#x, %s, depth %s, flags %#x, %u Hz, interval %#x",
         what, dev.width, dev.height, fmt_name(dev.format), gread32(pp + 12), gread32(pp + 16), gread32(pp + 20),
         gread32(pp + 24), dev.windowed ? "windowed" : "fullscreen", gread32(pp + 32) ? fmt_name(gread32(pp + 36)) : "none",
         gread32(pp + 40), gread32(pp + 44), gread32(pp + 48));
    gwrite32(pp, dev.width), gwrite32(pp + 4, dev.height), gwrite32(pp + 8, dev.format);
    if (!gread32(pp + 12)) gwrite32(pp + 12, 1);
    dev.back_buffer = new_surface(dev.width, dev.height, dev.format, 1, 0);
    dev.depth = gread32(pp + 32) ? new_surface(dev.width, dev.height, gread32(pp + 36), 2, 0) : 0;
    dev.render_target = dev.back_buffer;
    dev.cur_depth = dev.depth;
    uint32_t vp[6] = {0, 0, dev.width, dev.height, 0, 0x3f800000};
    memcpy(dev.viewport, vp, 24);
    dev.rs[7] = dev.depth != 0; // ZENABLE follows the automatic depth buffer
    d3dm_init(dev.hwnd, dev.width, dev.height);
    dev.target_ok = true;
    d3dm_set_target(NULL, dev.depth != 0);
    if (!dev.windowed) {
        // A fullscreen device owns its window: it covers the screen (or DXH_D3D_WINDOW for tests).
        extern void win_set_fullscreen(uint32_t hwnd, int mode_w, int mode_h, int x, int y, int cw, int ch);
        extern void win_screen_size(int *w, int *h);
        int x = 0, y = 0, w, h;
        win_screen_size(&w, &h);
        const char *e = getenv("DXH_D3D_WINDOW");
        if (e && sscanf(e, "%dx%d", &w, &h) == 2) x = y = 60;
        win_set_fullscreen(dev.hwnd, (int)dev.width, (int)dev.height, x, y, w, h);
    }
}

// The values a new device starts with (the ones that are not 0).
static void default_state(void) {
    memset(dev.rs, 0, sizeof dev.rs);
    memset(dev.tss, 0, sizeof dev.tss);
    static const uint16_t rs[][2] = {{8, 3},  {9, 2},   {14, 1},  {19, 2},  {20, 1},   {22, 3},   {23, 4},  {25, 8},
                                     {26, 1}, {29, 1},  {35, 3},  {56, 8},  {53, 1},   {54, 1},   {55, 1},  {137, 1},
                                     {139, 1}, {141, 1}, {142, 1}, {143, 1}, {145, 1}, {146, 2},  {168, 15}, {171, 1}};
    for (size_t i = 0; i < sizeof rs / sizeof *rs; i++) dev.rs[rs[i][0]] = rs[i][1];
    dev.rs[58] = dev.rs[59] = dev.rs[60] = 0xffffffff; // stencil masks, texture factor
    for (int s = 0; s < 8; s++) {
        uint32_t *t = dev.tss[s];
        t[1] = s ? 1 : 4, t[4] = s ? 1 : 2; // COLOROP modulate, ALPHAOP select argument 1 (stage 0), else disabled
        t[2] = t[5] = 2, t[3] = t[6] = 1;   // arguments: texture, current
        t[11] = (uint32_t)s;                // TEXCOORDINDEX
        t[13] = t[14] = t[25] = 1;          // ADDRESSU/V/W wrap
        t[16] = t[17] = 1;                  // MAGFILTER, MINFILTER point
        t[21] = 1;                          // MAXANISOTROPY
    }
}

static void dev_release(struct guest_regs *r) {
    uint32_t n = gread32(ARG(0) + 4);
    if (n > 1) {
        gwrite32(ARG(0) + 4, --n);
        RET(n);
    }
    LOGI("d3d8: device released"); // the object stays (one device per process)
    RET(0);
}
// ShowCursor(this, show): the game's own cursor is not drawn; the system cursor stands in
// for it and is hidden (mouse captured) while the game hides its cursor.
static void dev_show_cursor(struct guest_regs *r) {
    extern void win_d3d_cursor(bool shown);
    static uint32_t shown;
    uint32_t old_ = shown;
    shown = ARG(1) != 0;
    if (shown != old_) win_d3d_cursor(shown);
    RET(old_);
}
static void dev_get_available_texture_mem(struct guest_regs *r) { RET(512u << 20); }
static void dev_get_direct3d(struct guest_regs *r) {
    add_ref(d3d_obj);
    gwrite32(ARG(1), d3d_obj);
    RET(D3D_OK);
}
static void dev_get_device_caps(struct guest_regs *r) {
    write_caps(ARG(1));
    RET(D3D_OK);
}
static void dev_get_display_mode(struct guest_regs *r) {
    uint32_t w, h;
    desktop_size(&w, &h);
    if (!dev.windowed) w = dev.width, h = dev.height;
    write_mode(ARG(1), w, h);
    RET(D3D_OK);
}
static void dev_get_creation_parameters(struct guest_regs *r) {
    gwrite32(ARG(1), dev.adapter);
    gwrite32(ARG(1) + 4, dev.type);
    gwrite32(ARG(1) + 8, dev.hwnd);
    gwrite32(ARG(1) + 12, dev.behavior);
    RET(D3D_OK);
}
static void dev_reset(struct guest_regs *r) {
    apply_present_parameters(ARG(1), "Reset");
    RET(D3D_OK);
}
// Present(this, source rect, dest rect, window, dirty region): 60 frames per second
static void dev_present(struct guest_regs *r) {
    static uint64_t next, last_report, last_frames;
    d3dm_present();
    uint64_t now = now_ns();
    if (next > now && next - now < 100000000ull) usleep((useconds_t)((next - now) / 1000));
    else next = now;
    next += 16666667;
    dev.frames++;
    if (now - last_report > 10000000000ull) {
        if (last_report)
            LOGI("d3d8: %llu frames presented (%.1f per second), %llu primitives, draws: %llu drawn, %llu not drawn, "
                 "%llu skipped (render target not handled), %u textures created (%llu MB)",
                 (unsigned long long)dev.frames, (double)(dev.frames - last_frames) * 1e9 / (double)(now - last_report),
                 (unsigned long long)dev.prims, (unsigned long long)dev.drawn, (unsigned long long)dev.skipped_shader,
                 (unsigned long long)dev.skipped_target, tex_count, (unsigned long long)(tex_bytes >> 20));
        last_report = now, last_frames = dev.frames;
    }
    RET(D3D_OK);
}
// GetBackBuffer(this, index, type, out)
static void dev_get_back_buffer(struct guest_regs *r) {
    add_ref(dev.back_buffer);
    gwrite32(ARG(3), dev.back_buffer);
    RET(D3D_OK);
}
static void dev_get_raster_status(struct guest_regs *r) {
    gwrite32(ARG(1), 0);
    gwrite32(ARG(1) + 4, (uint32_t)(now_ns() / 16000 % dev.height));
    RET(D3D_OK);
}
// SetGammaRamp(this, flags, D3DGAMMARAMP*) / GetGammaRamp(this, D3DGAMMARAMP*): 3 x 256 words
static uint16_t gamma_ramp[768];
static bool gamma_set;
static void dev_set_gamma_ramp(struct guest_regs *r) {
    memcpy(gamma_ramp, g2h(ARG(2)), sizeof gamma_ramp);
    gamma_set = true;
    // Invisible War's menu sets a ramp of 0..255: 8 bit values, which the drivers of its
    // time took as such. Scale it, or the picture would be black.
    uint16_t max = 0;
    for (int i = 0; i < 768; i++)
        if (gamma_ramp[i] > max) max = gamma_ramp[i];
    if (max && max < 256)
        for (int i = 0; i < 768; i++) gamma_ramp[i] = (uint16_t)(gamma_ramp[i] * 257);
    LOGI("d3d8: gamma ramp: %u %u %u %u %u (of 65535, at 0, 64, 128, 192, 255)", gamma_ramp[0], gamma_ramp[64], gamma_ramp[128],
         gamma_ramp[192], gamma_ramp[255]);
    d3dm_set_gamma(gamma_ramp);
    RET(D3D_OK);
}
static void dev_get_gamma_ramp(struct guest_regs *r) {
    for (uint32_t c = 0; c < 3; c++)
        for (uint32_t i = 0; i < 256; i++)
            gwrite16(ARG(1) + (c * 256 + i) * 2, gamma_set ? gamma_ramp[c * 256 + i] : (uint16_t)(i * 257));
    RET(D3D_OK);
}
// CreateTexture(this, w, h, levels, usage, format, pool, out)
static void dev_create_texture(struct guest_regs *r) {
    static int logged;
    if (logged++ < 12)
        LOGI("d3d8: CreateTexture %ux%u, %u levels, usage %#x, %s, pool %u", ARG(1), ARG(2), ARG(3), ARG(4), fmt_name(ARG(5)), ARG(6));
    gwrite32(ARG(7), new_texture(&IDirect3DTexture8, D3DRTYPE_TEXTURE, ARG(1), ARG(2), 1, ARG(3), ARG(4), ARG(5), ARG(6)));
    RET(D3D_OK);
}
// CreateVolumeTexture(this, w, h, d, levels, usage, format, pool, out)
static void dev_create_volume_texture(struct guest_regs *r) {
    LOGI("d3d8: CreateVolumeTexture %ux%ux%u, %u levels, usage %#x, %s, pool %u", ARG(1), ARG(2), ARG(3), ARG(4), ARG(5),
         fmt_name(ARG(6)), ARG(7));
    gwrite32(ARG(8), new_texture(&IDirect3DVolumeTexture8, D3DRTYPE_VOLUMETEXTURE, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7)));
    RET(D3D_OK);
}
// CreateCubeTexture(this, edge, levels, usage, format, pool, out)
static void dev_create_cube_texture(struct guest_regs *r) {
    static int logged;
    if (logged++ < 12)
        LOGI("d3d8: CreateCubeTexture %u, %u levels, usage %#x, %s, pool %u", ARG(1), ARG(2), ARG(3), fmt_name(ARG(4)), ARG(5));
    gwrite32(ARG(6), new_texture(&IDirect3DCubeTexture8, D3DRTYPE_CUBETEXTURE, ARG(1), ARG(1), 1, ARG(2), ARG(3), ARG(4), ARG(5)));
    RET(D3D_OK);
}
// CreateVertexBuffer(this, length, usage, fvf, pool, out)
static void dev_create_vertex_buffer(struct guest_regs *r) {
    static int logged;
    if (logged++ < 8) LOGI("d3d8: CreateVertexBuffer %u bytes, usage %#x, fvf %#x, pool %u", ARG(1), ARG(2), ARG(3), ARG(4));
    gwrite32(ARG(5), new_buffer(D3DRTYPE_VERTEXBUFFER, ARG(1), ARG(2), ARG(3), ARG(4)));
    RET(D3D_OK);
}
// CreateIndexBuffer(this, length, usage, format, pool, out)
static void dev_create_index_buffer(struct guest_regs *r) {
    static int logged;
    if (logged++ < 8) LOGI("d3d8: CreateIndexBuffer %u bytes, usage %#x, format %u, pool %u", ARG(1), ARG(2), ARG(3), ARG(4));
    gwrite32(ARG(5), new_buffer(D3DRTYPE_INDEXBUFFER, ARG(1), ARG(2), ARG(3), ARG(4)));
    RET(D3D_OK);
}
// CreateRenderTarget(this, w, h, format, multisample, lockable, out)
static void dev_create_render_target(struct guest_regs *r) {
    LOGI("d3d8: CreateRenderTarget %ux%u %s", ARG(1), ARG(2), fmt_name(ARG(3)));
    gwrite32(ARG(6), new_surface(ARG(1), ARG(2), ARG(3), 1, 0));
    RET(D3D_OK);
}
// CreateDepthStencilSurface(this, w, h, format, multisample, out)
static void dev_create_depth_stencil_surface(struct guest_regs *r) {
    LOGI("d3d8: CreateDepthStencilSurface %ux%u %s", ARG(1), ARG(2), fmt_name(ARG(3)));
    gwrite32(ARG(5), new_surface(ARG(1), ARG(2), ARG(3), 2, 0));
    RET(D3D_OK);
}
// CreateImageSurface(this, w, h, format, out)
static void dev_create_image_surface(struct guest_regs *r) {
    gwrite32(ARG(4), new_surface(ARG(1), ARG(2), ARG(3), 0, 2));
    RET(D3D_OK);
}
// Point the host at the current render target: the back buffer or level 0 of a render target texture.
static void apply_target(void) {
    struct d3d_surface *s = com_state(dev.render_target);
    struct d3d_texture *t = s->container ? com_state(s->container) : NULL;
    dev.target_ok = dev.render_target == dev.back_buffer || (t && t->host && (s->usage & 1) && s == &t->surf[0]);
    if (!dev.target_ok) {
        static int logged;
        if (logged++ < 8) LOGI("d3d8: render target %#x (%ux%u %s) is not handled yet, draws into it are skipped",
                               dev.render_target, s->w, s->h, fmt_name(s->fmt));
        return;
    }
    d3dm_set_target(t ? t->host : NULL, dev.cur_depth != 0);
}
// CopyRects(this, source surface, RECT*, count, destination surface, POINT*)
static void dev_copy_rects(struct guest_regs *r) {
    struct d3d_surface *a = com_state(ARG(1)), *b = com_state(ARG(4));
    static int logged;
    if (logged++ < 12)
        LOGI("d3d8: CopyRects %ux%u %s usage %#x pool %u%s -> %ux%u %s usage %#x pool %u%s, %u rects", a->w, a->h, fmt_name(a->fmt),
             a->usage, a->pool, ARG(1) == dev.back_buffer ? " (back buffer)" : a->container ? " (texture)" : "", b->w, b->h,
             fmt_name(b->fmt), b->usage, b->pool, ARG(4) == dev.back_buffer ? " (back buffer)" : b->container ? " (texture)" : "",
             ARG(3));
    RET(D3D_OK);
}
// SetRenderTarget(this, target, depth)
static void dev_set_render_target(struct guest_regs *r) {
    if (ARG(1)) dev.render_target = ARG(1);
    dev.cur_depth = ARG(2);
    apply_target();
    RET(D3D_OK);
}
static void dev_get_render_target(struct guest_regs *r) {
    add_ref(dev.render_target);
    gwrite32(ARG(1), dev.render_target);
    RET(D3D_OK);
}
static void dev_get_depth_stencil_surface(struct guest_regs *r) {
    add_ref(dev.cur_depth);
    gwrite32(ARG(1), dev.cur_depth);
    RET(dev.cur_depth ? D3D_OK : D3DERR_NOTFOUND);
}
// SetTransform(this, state, D3DMATRIX*)
static void dev_set_transform(struct guest_regs *r) {
    memcpy(dev.transform[ARG(1) & 511], g2h(ARG(2)), 64);
    RET(D3D_OK);
}
static void dev_get_transform(struct guest_regs *r) {
    memcpy(g2h(ARG(2)), dev.transform[ARG(1) & 511], 64);
    RET(D3D_OK);
}
static void dev_set_viewport(struct guest_regs *r) {
    memcpy(dev.viewport, g2h(ARG(1)), 24);
    RET(D3D_OK);
}
static void dev_get_viewport(struct guest_regs *r) {
    memcpy(g2h(ARG(1)), dev.viewport, 24);
    RET(D3D_OK);
}
static void dev_set_material(struct guest_regs *r) {
    memcpy(dev.material, g2h(ARG(1)), 68);
    RET(D3D_OK);
}
static void dev_get_material(struct guest_regs *r) {
    memcpy(g2h(ARG(1)), dev.material, 68);
    RET(D3D_OK);
}
static void dev_set_render_state(struct guest_regs *r) {
    dev.rs[ARG(1) & 255] = ARG(2);
    RET(D3D_OK);
}
static void dev_get_render_state(struct guest_regs *r) {
    gwrite32(ARG(2), dev.rs[ARG(1) & 255]);
    RET(D3D_OK);
}
// State blocks: tokens only
static void dev_end_state_block(struct guest_regs *r) {
    gwrite32(ARG(1), ++dev.next_handle);
    RET(D3D_OK);
}
static void dev_create_state_block(struct guest_regs *r) {
    gwrite32(ARG(2), ++dev.next_handle);
    RET(D3D_OK);
}
// GetTexture(this, stage, out) / SetTexture(this, stage, texture)
static void dev_get_texture(struct guest_regs *r) {
    gaddr_t t = dev.textures[ARG(1) & 7];
    add_ref(t);
    gwrite32(ARG(2), t);
    RET(D3D_OK);
}
static void dev_set_texture(struct guest_regs *r) {
    dev.textures[ARG(1) & 7] = ARG(2);
    RET(D3D_OK);
}
static void dev_get_tss(struct guest_regs *r) {
    gwrite32(ARG(3), dev.tss[ARG(1) & 7][ARG(2) & 31]);
    RET(D3D_OK);
}
static void dev_set_tss(struct guest_regs *r) {
    dev.tss[ARG(1) & 7][ARG(2) & 31] = ARG(3);
    RET(D3D_OK);
}
static void dev_validate_device(struct guest_regs *r) {
    if (ARG(1)) gwrite32(ARG(1), 1);
    RET(D3D_OK);
}
// Clear(this, count, D3DRECT*, flags, color, z, stencil)
static void dev_clear(struct guest_regs *r) {
    if (!dev.target_ok) RET(D3D_OK);
    float z;
    uint32_t zb = ARG(5);
    memcpy(&z, &zb, 4);
    d3dm_clear(ARG(3), ARG(4), z, ARG(6), (const uint32_t *)dev.viewport, ARG(1), ARG(2) ? g2h(ARG(2)) : NULL);
    RET(D3D_OK);
}

static uint32_t vertex_count(uint32_t prim, uint32_t n) {
    switch (prim) {
    case 1: return n;
    case 2: return 2 * n;
    case 3: return n + 1;
    case 4: return 3 * n;
    default: return n + 2; // strip, fan
    }
}
// Host textures of the stages, with the levels locked since the last draw uploaded.
static void stage_textures(void **out) {
    for (int s = 0; s < 4; s++) {
        out[s] = NULL;
        if (!dev.textures[s]) continue;
        struct d3d_texture *t = com_state(dev.textures[s]);
        if (!t->host) continue;
        for (uint32_t i = 0; i < t->faces * t->levels; i++) {
            struct d3d_surface *sf = &t->surf[i];
            if (!sf->dirty) continue;
            sf->dirty = false;
            d3dm_texture_upload(t->host, i / t->levels, i % t->levels, sf->w, sf->h, g2h(sf->data), sf->pitch);
        }
        out[s] = t->host;
    }
}
static void *shader_host(uint32_t handle);

// DXH_D3D_FRAME_DUMP=<frame>:<dir>[:<n>]: every draw of that frame is listed in <dir>/draws.txt
// (shaders, textures, blend, depth and stencil state); after every n-th draw (default 1) the
// render target is written to <dir>/<draw>.png.
static struct {
    int state; // 0: not read yet, 1: waiting for the frame, 2: off
    uint64_t frame;
    char dir[512];
    uint32_t every, draw;
    FILE *f;
} fdump;
static bool frame_dump_active(void) {
    if (!fdump.state) {
        const char *e = getenv("DXH_D3D_FRAME_DUMP");
        fdump.state = 2;
        fdump.every = 1;
        if (e && sscanf(e, "%llu:%511[^:]:%u", (unsigned long long *)&fdump.frame, fdump.dir, &fdump.every) >= 2) fdump.state = 1;
        if (!fdump.every) fdump.every = 1;
    }
    return fdump.state == 1 && dev.frames == fdump.frame;
}
static void frame_dump_draw(const struct d3dm_draw *d, bool drawn) {
    char path[600];
    if (!fdump.f) {
        snprintf(path, sizeof path, "%s/draws.txt", fdump.dir);
        fdump.f = fopen(path, "w");
        if (!fdump.f) return;
    }
    const uint32_t *rs = dev.rs;
    struct d3d_surface *rt = com_state(dev.render_target);
    fprintf(fdump.f, "%4u %s prim %u x%u verts %u vs %u ps %u target %ux%u%s | blend %u (%u,%u) mask %x | z %u func %u write %u bias %u | "
                     "stencil %u func %u ref %u mask %x/%x ops %u,%u,%u | cull %u alphatest %u func %u ref %u fog %u | tex",
            fdump.draw, drawn ? "ok" : "NOT DRAWN", d->prim, d->prim_count, d->nverts, d3dm_shader_uid(d->vs), d3dm_shader_uid(d->ps),
            rt->w, rt->h, dev.render_target == dev.back_buffer ? "" : " (texture)", rs[27], rs[19], rs[20], rs[168], rs[7], rs[23],
            rs[14], rs[47], rs[52], rs[56], rs[57], rs[58], rs[59], rs[53], rs[54], rs[55], rs[22], rs[15], rs[25], rs[24], rs[28]);
    for (int s = 0; s < 4; s++) {
        if (!dev.textures[s]) {
            fprintf(fdump.f, " -");
            continue;
        }
        struct d3d_texture *t = com_state(dev.textures[s]);
        fprintf(fdump.f, " %s%ux%u:%s%s%s", t->type == D3DRTYPE_CUBETEXTURE ? "cube" : "", t->surf[0].w, t->surf[0].h,
                fmt_name(t->surf[0].fmt), t->surf[0].usage & 1 ? ":rt" : "", t->host ? "" : ":NOHOST");
    }
    if (d->ps)
        fprintf(fdump.f, " | c0 %.3f %.3f %.3f %.3f c1 %.3f %.3f %.3f %.3f", dev.pconst[0][0], dev.pconst[0][1], dev.pconst[0][2],
                dev.pconst[0][3], dev.pconst[1][0], dev.pconst[1][1], dev.pconst[1][2], dev.pconst[1][3]);
    fprintf(fdump.f, "\n");
    fflush(fdump.f);
    if (fdump.draw % fdump.every == 0) {
        snprintf(path, sizeof path, "%s/%04u.png", fdump.dir, fdump.draw);
        d3dm_snapshot(path);
    }
    fdump.draw++;
}
// One draw call. Vertices first .. first + nverts - 1 of the streams are used, or nverts vertices at up.
static uint32_t draw(uint32_t prim, uint32_t count, const uint8_t *up, uint32_t up_stride, uint64_t first, uint32_t nverts,
                     const void *indices, uint32_t index_size, uint32_t index_bias) {
    dev.prims += count;
    if (!dev.target_ok) {
        dev.skipped_target++;
        return D3D_OK;
    }
    struct d3dm_draw d = {.prim = prim, .prim_count = count, .nverts = nverts, .indices = indices, .index_size = index_size,
                          .index_bias = index_bias, .rs = dev.rs, .tss = dev.tss, .transform = dev.transform,
                          .viewport = (const uint32_t *)dev.viewport, .vconst = dev.vconst, .pconst = dev.pconst};
    d.vs = dev.vshader & 1 ? shader_host(dev.vshader) : d3dm_vs_fvf(dev.vshader);
    d.ps = dev.pshader ? shader_host(dev.pshader) : NULL;
    if (up) d.stream[0] = up, d.stride[0] = up_stride;
    else
        for (int s = 0; s < 16; s++) {
            struct d3d_buffer *vb = dev.stream[s] ? com_state(dev.stream[s]) : NULL;
            uint32_t stride = dev.stream_stride[s];
            if (!vb || !stride || (first + nverts) * stride > vb->size) continue;
            d.stream[s] = (const uint8_t *)g2h(vb->data) + first * stride;
            d.stride[s] = stride;
        }
    stage_textures(d.tex);
    bool ok = d3dm_draw(&d);
    if (ok) dev.drawn++;
    else dev.skipped_shader++;
    if (frame_dump_active()) frame_dump_draw(&d, ok);
    return D3D_OK;
}
// DrawPrimitive(this, type, start vertex, count)
static void dev_draw_primitive(struct guest_regs *r) {
    RET(draw(ARG(1), ARG(3), NULL, 0, ARG(2), vertex_count(ARG(1), ARG(3)), NULL, 0, 0));
}
// DrawIndexedPrimitive(this, type, min index, vertex count, start index, count)
static void dev_draw_indexed_primitive(struct guest_regs *r) {
    struct d3d_buffer *ib = dev.indices ? com_state(dev.indices) : NULL;
    if (!ib) RET(D3DERR_INVALIDCALL);
    uint32_t isize = ib->fvf_or_fmt == D3DFMT_INDEX32 ? 4 : 2, n = vertex_count(ARG(1), ARG(5));
    if (((uint64_t)ARG(4) + n) * isize > ib->size) RET(D3DERR_INVALIDCALL);
    RET(draw(ARG(1), ARG(5), NULL, 0, (uint64_t)dev.base_vertex + ARG(2), ARG(3),
             (const uint8_t *)g2h(ib->data) + (size_t)ARG(4) * isize, isize, ARG(2)));
}
// DrawPrimitiveUP(this, type, count, vertices, stride)
static void dev_draw_primitive_up(struct guest_regs *r) {
    if (!ARG(3) || !ARG(4)) RET(D3DERR_INVALIDCALL);
    RET(draw(ARG(1), ARG(2), g2h(ARG(3)), ARG(4), 0, vertex_count(ARG(1), ARG(2)), NULL, 0, 0));
}
// DrawIndexedPrimitiveUP(this, type, min index, vertex count, count, indices, index format, vertices, stride)
static void dev_draw_indexed_primitive_up(struct guest_regs *r) {
    if (!ARG(5) || !ARG(7) || !ARG(8)) RET(D3DERR_INVALIDCALL);
    RET(draw(ARG(1), ARG(4), (const uint8_t *)g2h(ARG(7)) + (size_t)ARG(2) * ARG(8), ARG(8), 0, ARG(3), g2h(ARG(5)),
             ARG(6) == D3DFMT_INDEX32 ? 4 : 2, ARG(2)));
}

// Shader handles are odd (FVF codes are even): 0x10001 + 2 * index.
#define MAX_SHADERS 4096
static void *shader_hosts[MAX_SHADERS];
static void *shader_host(uint32_t handle) {
    uint32_t i = (handle - 0x10001) >> 1;
    return handle >= 0x10001 && i < MAX_SHADERS ? shader_hosts[i] : NULL;
}
static uint32_t shader_add(void *host) {
    for (uint32_t i = 0; i < MAX_SHADERS; i++)
        if (!shader_hosts[i]) {
            shader_hosts[i] = host;
            return 0x10001 + 2 * i;
        }
    fatal("d3d8: too many shaders");
}
static void shader_delete(uint32_t handle) {
    uint32_t i = (handle - 0x10001) >> 1;
    if (handle < 0x10001 || i >= MAX_SHADERS) return;
    d3dm_shader_free(shader_hosts[i]);
    shader_hosts[i] = NULL;
}
// DeleteVertexShader / DeletePixelShader(this, handle)
static void dev_delete_shader(struct guest_regs *r) {
    if (dev.vshader == ARG(1)) dev.vshader = 0x2;
    if (dev.pshader == ARG(1)) dev.pshader = 0;
    shader_delete(ARG(1));
    RET(D3D_OK);
}

// Shader byte code: a version token, instructions, the end token 0x0000ffff.
static uint32_t shader_tokens(gaddr_t code) {
    uint32_t n = 0;
    while (n < 65536 && gread32(code + 4 * n) != 0x0000ffff) n++;
    return n + 1;
}
static int shader_logged;
// DXH_D3D_SHADER_DUMP=<dir>: every shader the game creates is written to <dir>/<handle>.txt
// (vertex declaration and assembler listing).
static void dump_shader(uint32_t h, gaddr_t decl, gaddr_t code) {
    const char *dir = getenv("DXH_D3D_SHADER_DUMP");
    if (!dir) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/%x.txt", dir, h);
    FILE *f = fopen(path, "w");
    if (!f) return;
    if (decl) {
        struct d3d8_vdecl d;
        if (d3d8_vdecl_parse(g2h(decl), &d)) {
            char *t = d3d8_vdecl_describe(&d);
            fprintf(f, "; declaration: %s\n", t);
            free(t);
        } else
            fprintf(f, "; declaration not understood\n");
    }
    if (code) {
        char *t = d3d8_shader_disasm(g2h(code));
        fputs(t, f);
        free(t);
    }
    fclose(f);
}
// CreateVertexShader(this, declaration, function, handle*, usage)
static void dev_create_vertex_shader(struct guest_regs *r) {
    uint32_t h = shader_add(d3dm_vs_new(g2h(ARG(1)), ARG(2) ? g2h(ARG(2)) : NULL));
    if (shader_logged++ < 12) {
        if (ARG(2))
            LOGI("d3d8: CreateVertexShader %#x: version %#x, %u tokens", h, gread32(ARG(2)), shader_tokens(ARG(2)));
        else LOGI("d3d8: CreateVertexShader %#x: declaration only (fixed function)", h);
    }
    dump_shader(h, ARG(1), ARG(2));
    gwrite32(ARG(3), h);
    RET(D3D_OK);
}
static void dev_set_vertex_shader(struct guest_regs *r) {
    dev.vshader = ARG(1);
    RET(D3D_OK);
}
static void dev_get_vertex_shader(struct guest_regs *r) {
    gwrite32(ARG(1), dev.vshader);
    RET(D3D_OK);
}
// SetVertexShaderConstant(this, register, data, count)
static void dev_set_vs_constant(struct guest_regs *r) {
    if (ARG(1) < 256 && ARG(3) <= 256 - ARG(1)) memcpy(dev.vconst[ARG(1)], g2h(ARG(2)), 16 * ARG(3));
    RET(D3D_OK);
}
static void dev_get_vs_constant(struct guest_regs *r) {
    if (ARG(1) < 256 && ARG(3) <= 256 - ARG(1)) memcpy(g2h(ARG(2)), dev.vconst[ARG(1)], 16 * ARG(3));
    RET(D3D_OK);
}
// SetStreamSource(this, stream, buffer, stride)
static void dev_set_stream_source(struct guest_regs *r) {
    dev.stream[ARG(1) & 15] = ARG(2);
    dev.stream_stride[ARG(1) & 15] = ARG(3);
    RET(D3D_OK);
}
static void dev_get_stream_source(struct guest_regs *r) {
    add_ref(dev.stream[ARG(1) & 15]);
    gwrite32(ARG(2), dev.stream[ARG(1) & 15]);
    gwrite32(ARG(3), dev.stream_stride[ARG(1) & 15]);
    RET(D3D_OK);
}
// SetIndices(this, buffer, base vertex index)
static void dev_set_indices(struct guest_regs *r) {
    dev.indices = ARG(1);
    dev.base_vertex = ARG(2);
    RET(D3D_OK);
}
static void dev_get_indices(struct guest_regs *r) {
    add_ref(dev.indices);
    gwrite32(ARG(1), dev.indices);
    gwrite32(ARG(2), dev.base_vertex);
    RET(D3D_OK);
}
// CreatePixelShader(this, function, handle*)
static void dev_create_pixel_shader(struct guest_regs *r) {
    uint32_t h = shader_add(d3dm_ps_new(g2h(ARG(1))));
    if (shader_logged++ < 12)
        LOGI("d3d8: CreatePixelShader %#x: version %#x, %u tokens", h, gread32(ARG(1)), shader_tokens(ARG(1)));
    dump_shader(h, 0, ARG(1));
    gwrite32(ARG(2), h);
    RET(D3D_OK);
}
static void dev_set_pixel_shader(struct guest_regs *r) {
    dev.pshader = ARG(1);
    RET(D3D_OK);
}
static void dev_get_pixel_shader(struct guest_regs *r) {
    gwrite32(ARG(1), dev.pshader);
    RET(D3D_OK);
}
static void dev_set_ps_constant(struct guest_regs *r) {
    if (ARG(1) < 16 && ARG(3) <= 16 - ARG(1)) memcpy(dev.pconst[ARG(1)], g2h(ARG(2)), 16 * ARG(3));
    RET(D3D_OK);
}
static void dev_get_ps_constant(struct guest_regs *r) {
    if (ARG(1) < 16 && ARG(3) <= 16 - ARG(1)) memcpy(g2h(ARG(2)), dev.pconst[ARG(1)], 16 * ARG(3));
    RET(D3D_OK);
}

// Methods that return data nobody has asked for yet are fatal, so that they
// are noticed; the rest accept the call.
static const struct com_method dev_methods[] = {
    {"QueryInterface", 3, com_query_interface, 0},
    {"AddRef", 1, com_add_ref, 0},
    {"Release", 1, dev_release, 0},
    {"TestCooperativeLevel", 1, NULL, D3D_OK},
    {"GetAvailableTextureMem", 1, dev_get_available_texture_mem, 0},
    {"ResourceManagerDiscardBytes", 2, NULL, D3D_OK},
    {"GetDirect3D", 2, dev_get_direct3d, 0},
    {"GetDeviceCaps", 2, dev_get_device_caps, 0},
    {"GetDisplayMode", 2, dev_get_display_mode, 0},
    {"GetCreationParameters", 2, dev_get_creation_parameters, 0},
    {"SetCursorProperties", 4, NULL, D3D_OK},
    {"SetCursorPosition", 4, NULL, 0},
    {"ShowCursor", 2, dev_show_cursor, 0},
    {"CreateAdditionalSwapChain", 3, NULL, COM_FATAL},
    {"Reset", 2, dev_reset, 0},
    {"Present", 5, dev_present, 0},
    {"GetBackBuffer", 4, dev_get_back_buffer, 0},
    {"GetRasterStatus", 2, dev_get_raster_status, 0},
    {"SetGammaRamp", 3, dev_set_gamma_ramp, 0},
    {"GetGammaRamp", 2, dev_get_gamma_ramp, 0},
    {"CreateTexture", 8, dev_create_texture, 0},
    {"CreateVolumeTexture", 9, dev_create_volume_texture, 0},
    {"CreateCubeTexture", 7, dev_create_cube_texture, 0},
    {"CreateVertexBuffer", 6, dev_create_vertex_buffer, 0},
    {"CreateIndexBuffer", 6, dev_create_index_buffer, 0},
    {"CreateRenderTarget", 7, dev_create_render_target, 0},
    {"CreateDepthStencilSurface", 6, dev_create_depth_stencil_surface, 0},
    {"CreateImageSurface", 5, dev_create_image_surface, 0},
    {"CopyRects", 6, dev_copy_rects, 0},
    {"UpdateTexture", 3, NULL, D3D_OK},
    {"GetFrontBuffer", 2, NULL, D3D_OK},
    {"SetRenderTarget", 3, dev_set_render_target, 0},
    {"GetRenderTarget", 2, dev_get_render_target, 0},
    {"GetDepthStencilSurface", 2, dev_get_depth_stencil_surface, 0},
    {"BeginScene", 1, NULL, D3D_OK},
    {"EndScene", 1, NULL, D3D_OK},
    {"Clear", 7, dev_clear, 0},
    {"SetTransform", 3, dev_set_transform, 0},
    {"GetTransform", 3, dev_get_transform, 0},
    {"MultiplyTransform", 3, NULL, D3D_OK},
    {"SetViewport", 2, dev_set_viewport, 0},
    {"GetViewport", 2, dev_get_viewport, 0},
    {"SetMaterial", 2, dev_set_material, 0},
    {"GetMaterial", 2, dev_get_material, 0},
    {"SetLight", 3, NULL, D3D_OK},
    {"GetLight", 3, NULL, COM_FATAL},
    {"LightEnable", 3, NULL, D3D_OK},
    {"GetLightEnable", 3, NULL, COM_FATAL},
    {"SetClipPlane", 3, NULL, D3D_OK},
    {"GetClipPlane", 3, NULL, COM_FATAL},
    {"SetRenderState", 3, dev_set_render_state, 0},
    {"GetRenderState", 3, dev_get_render_state, 0},
    {"BeginStateBlock", 1, NULL, D3D_OK},
    {"EndStateBlock", 2, dev_end_state_block, 0},
    {"ApplyStateBlock", 2, NULL, D3D_OK},
    {"CaptureStateBlock", 2, NULL, D3D_OK},
    {"DeleteStateBlock", 2, NULL, D3D_OK},
    {"CreateStateBlock", 3, dev_create_state_block, 0},
    {"SetClipStatus", 2, NULL, D3D_OK},
    {"GetClipStatus", 2, NULL, COM_FATAL},
    {"GetTexture", 3, dev_get_texture, 0},
    {"SetTexture", 3, dev_set_texture, 0},
    {"GetTextureStageState", 4, dev_get_tss, 0},
    {"SetTextureStageState", 4, dev_set_tss, 0},
    {"ValidateDevice", 2, dev_validate_device, 0},
    {"GetInfo", 4, NULL, 1},
    {"SetPaletteEntries", 3, NULL, D3D_OK},
    {"GetPaletteEntries", 3, NULL, COM_FATAL},
    {"SetCurrentTexturePalette", 2, NULL, D3D_OK},
    {"GetCurrentTexturePalette", 2, NULL, COM_FATAL},
    {"DrawPrimitive", 4, dev_draw_primitive, 0},
    {"DrawIndexedPrimitive", 6, dev_draw_indexed_primitive, 0},
    {"DrawPrimitiveUP", 5, dev_draw_primitive_up, 0},
    {"DrawIndexedPrimitiveUP", 9, dev_draw_indexed_primitive_up, 0},
    {"ProcessVertices", 6, NULL, COM_FATAL},
    {"CreateVertexShader", 5, dev_create_vertex_shader, 0},
    {"SetVertexShader", 2, dev_set_vertex_shader, 0},
    {"GetVertexShader", 2, dev_get_vertex_shader, 0},
    {"DeleteVertexShader", 2, dev_delete_shader, 0},
    {"SetVertexShaderConstant", 4, dev_set_vs_constant, 0},
    {"GetVertexShaderConstant", 4, dev_get_vs_constant, 0},
    {"GetVertexShaderDeclaration", 4, NULL, COM_FATAL},
    {"GetVertexShaderFunction", 4, NULL, COM_FATAL},
    {"SetStreamSource", 4, dev_set_stream_source, 0},
    {"GetStreamSource", 4, dev_get_stream_source, 0},
    {"SetIndices", 3, dev_set_indices, 0},
    {"GetIndices", 3, dev_get_indices, 0},
    {"CreatePixelShader", 3, dev_create_pixel_shader, 0},
    {"SetPixelShader", 2, dev_set_pixel_shader, 0},
    {"GetPixelShader", 2, dev_get_pixel_shader, 0},
    {"DeletePixelShader", 2, dev_delete_shader, 0},
    {"SetPixelShaderConstant", 4, dev_set_ps_constant, 0},
    {"GetPixelShaderConstant", 4, dev_get_ps_constant, 0},
    {"GetPixelShaderFunction", 4, NULL, COM_FATAL},
    {"DrawRectPatch", 4, NULL, COM_FATAL},
    {"DrawTriPatch", 4, NULL, COM_FATAL},
    {"DeletePatch", 2, NULL, D3D_OK},
};
static COM_IFACE(IDirect3DDevice8, dev_methods);

static void *stats_thread(void *arg) {
    (void)arg;
    for (;;) {
        sleep(10);
        com_log_counts();
    }
    return NULL;
}

// CreateDevice(this, adapter, type, focus window, behavior flags, D3DPRESENT_PARAMETERS*, out)
static void d3d_create_device(struct guest_regs *r) {
    dev.adapter = ARG(1), dev.type = ARG(2), dev.hwnd = ARG(3), dev.behavior = ARG(4);
    LOGI("d3d8: CreateDevice(type %u, window %#x, behavior %#x)", ARG(2), ARG(3), ARG(4));
    if (!device_obj) device_obj = com_new(&IDirect3DDevice8, NULL);
    default_state();
    apply_present_parameters(ARG(5), "CreateDevice");
    for (int i = 0; i < 512; i++)
        for (int k = 0; k < 4; k++) dev.transform[i][k * 5] = 1.0f;
    if (com_log_first) {
        pthread_t t;
        pthread_create(&t, NULL, stats_thread, NULL);
        pthread_detach(t);
    }
    gwrite32(ARG(6), device_obj);
    RET(D3D_OK);
}

static void d3d_get_adapter_mode_count(struct guest_regs *r) { RET(NMODES); }
static void d3d_get_adapter_monitor(struct guest_regs *r) { RET(0x10001); }

static const struct com_method d3d_methods[] = {
    COM_UNKNOWN,
    {"RegisterSoftwareDevice", 2, NULL, D3DERR_INVALIDCALL},
    {"GetAdapterCount", 1, NULL, 1},
    {"GetAdapterIdentifier", 4, d3d_get_adapter_identifier, 0},
    {"GetAdapterModeCount", 2, d3d_get_adapter_mode_count, 0},
    {"EnumAdapterModes", 4, d3d_enum_adapter_modes, 0},
    {"GetAdapterDisplayMode", 3, d3d_get_adapter_display_mode, 0},
    {"CheckDeviceType", 6, d3d_check_device_type, 0},
    {"CheckDeviceFormat", 7, d3d_check_device_format, 0},
    {"CheckDeviceMultiSampleType", 6, d3d_check_multisample, 0},
    {"CheckDepthStencilMatch", 6, NULL, D3D_OK},
    {"GetDeviceCaps", 4, d3d_get_device_caps, 0},
    {"GetAdapterMonitor", 2, d3d_get_adapter_monitor, 0},
    {"CreateDevice", 7, d3d_create_device, 0},
};
static COM_IFACE(IDirect3D8, d3d_methods);

WAPI(d3d8, Direct3DCreate8, 1) {
    LOGI("d3d8: Direct3DCreate8(sdk version %u)", ARG(0));
    d3d_obj = com_new(&IDirect3D8, NULL);
    RET(d3d_obj);
}
// DebugSetMute(mute), cdecl: D3DX silences the debug runtime while it probes formats
WAPI_C(d3d8, DebugSetMute) { RET(0); }
