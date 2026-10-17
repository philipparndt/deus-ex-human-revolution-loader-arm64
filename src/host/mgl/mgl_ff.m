// Metal renderer: fixed-function state and generated programs for draws with
// the vertex and/or fragment program disabled (the game's few 2D draws).
//
// The fixed-function stages are written as ARB programs and go through
// arb2msl and the shader cache like the game's own programs: the vertex
// program transforms with the matrices passed as program.local, the fragment
// program applies the texture environments (MODULATE/REPLACE/DECAL/ADD).
#include "mgl.h"

#include <OpenGL/gl.h>
#include <OpenGL/glext.h>

static void identity(float *m) {
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1;
}

void mgl_ff_defaults(struct mgl_ctx *c) {
    c->matrix_mode = GL_MODELVIEW;
    identity(c->mv.m[0]), identity(c->proj.m[0]);
    for (int u = 0; u < MGL_FF_UNITS; u++) {
        identity(c->texm[u].m[0]);
        c->tex_env[u] = GL_MODULATE;
        c->ff_cur[MGL_FF_TEXCOORD + u][3] = 1;
    }
    for (int k = 0; k < 4; k++) c->ff_cur[MGL_FF_COLOR][k] = 1;
    c->ff_vp.target = GL_VERTEX_PROGRAM_ARB;
    c->ff_fp.target = GL_FRAGMENT_PROGRAM_ARB;
}

static void warn_ff(const char *what) {
    static const char *seen[16];
    for (int i = 0; i < 16; i++) {
        if (seen[i] == what) return;
        if (!seen[i]) {
            seen[i] = what;
            LOGE("mgl: fixed function: %s", what);
            return;
        }
    }
}

// --- matrices --------------------------------------------------------------------------------
static struct mgl_mstack *cur_stack(struct mgl_ctx *c) {
    switch (c->matrix_mode) {
    case GL_PROJECTION: return &c->proj;
    case GL_TEXTURE: return &c->texm[c->active_unit < MGL_FF_UNITS ? c->active_unit : 0];
    default: return &c->mv;
    }
}
static float *cur_matrix(struct mgl_ctx *c) {
    struct mgl_mstack *s = cur_stack(c);
    return s->m[s->top];
}

// a = a * b (column-major 4x4)
static void mul(float *a, const float *b) {
    float r[16];
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < 4; row++) {
            float v = 0;
            for (int k = 0; k < 4; k++) v += a[k * 4 + row] * b[col * 4 + k];
            r[col * 4 + row] = v;
        }
    memcpy(a, r, sizeof r);
}

MGL_THUNK(glMatrixMode) { mgl_cur()->matrix_mode = ARG(0); }
MGL_THUNK(glLoadIdentity) { identity(cur_matrix(mgl_cur())); }
MGL_THUNK(glLoadMatrixf) { memcpy(cur_matrix(mgl_cur()), ARGP(0), 64); }
MGL_THUNK(glMultMatrixf) {
    float m[16];
    memcpy(m, ARGP(0), 64);
    mul(cur_matrix(mgl_cur()), m);
}
MGL_THUNK(glPushMatrix) {
    struct mgl_mstack *s = cur_stack(mgl_cur());
    if (s->top + 1 >= 32) {
        warn_ff("matrix stack overflow");
        return;
    }
    memcpy(s->m[s->top + 1], s->m[s->top], 64);
    s->top++;
}
MGL_THUNK(glPopMatrix) {
    struct mgl_mstack *s = cur_stack(mgl_cur());
    if (s->top > 0) s->top--;
}
MGL_THUNK(glTranslatef) {
    float m[16];
    identity(m);
    m[12] = ARGF(0), m[13] = ARGF(1), m[14] = ARGF(2);
    mul(cur_matrix(mgl_cur()), m);
}
MGL_THUNK(glScalef) {
    float m[16];
    identity(m);
    m[0] = ARGF(0), m[5] = ARGF(1), m[10] = ARGF(2);
    mul(cur_matrix(mgl_cur()), m);
}

// --- texture environment -----------------------------------------------------------------------
static void tex_env(GLenum target, GLenum pname, float v) {
    struct mgl_ctx *c = mgl_cur();
    if (target == GL_TEXTURE_ENV && pname == GL_TEXTURE_ENV_MODE) {
        GLenum m = (GLenum)v;
        if (m != GL_MODULATE && m != GL_REPLACE && m != GL_DECAL && m != GL_ADD) {
            warn_ff("texture environment mode other than MODULATE/REPLACE/DECAL/ADD (using MODULATE)");
            m = GL_MODULATE;
        }
        if (c->active_unit < MGL_FF_UNITS) c->tex_env[c->active_unit] = m;
        return;
    }
    if (target == GL_TEXTURE_FILTER_CONTROL && pname == GL_TEXTURE_LOD_BIAS) return;
    warn_ff("texture environment parameter not supported");
}
MGL_THUNK(glTexEnvf) { tex_env(ARG(0), ARG(1), ARGF(2)); }
MGL_THUNK(glTexEnvi) { tex_env(ARG(0), ARG(1), (float)ARGI(2)); }
MGL_THUNK(glTexEnvfv) {
    if (ARG(1) == GL_TEXTURE_ENV_COLOR) return; // only used by GL_BLEND mode
    float v;
    memcpy(&v, ARGP(2), 4);
    tex_env(ARG(0), ARG(1), v);
}

// --- conventional arrays and current values ----------------------------------------------------
MGL_THUNK(glClientActiveTexture) { mgl_cur()->client_unit = (ARG(0) - GL_TEXTURE0) & (MGL_FF_UNITS - 1); }

static struct mgl_attrib *client_array(struct mgl_ctx *c, GLenum array) {
    switch (array) {
    case GL_VERTEX_ARRAY: return &c->ff_attr[MGL_FF_POSITION];
    case GL_COLOR_ARRAY: return &c->ff_attr[MGL_FF_COLOR];
    case GL_TEXTURE_COORD_ARRAY: return &c->ff_attr[MGL_FF_TEXCOORD + c->client_unit];
    default: return NULL; // normals, secondary color, fog coordinates: no lighting / fog here
    }
}
MGL_THUNK(glEnableClientState) {
    struct mgl_attrib *a = client_array(mgl_cur(), ARG(0));
    if (a) a->enabled = true;
}
MGL_THUNK(glDisableClientState) {
    struct mgl_attrib *a = client_array(mgl_cur(), ARG(0));
    if (a) a->enabled = false;
}

static void array_pointer(GLenum array, GLint size, GLenum type, GLsizei stride, gaddr_t ptr) {
    struct mgl_ctx *c = mgl_cur();
    struct mgl_attrib *a = client_array(c, array);
    a->size = size, a->type = type, a->stride = stride, a->ptr = ptr;
    a->norm = array == GL_COLOR_ARRAY && type != GL_FLOAT;
    a->buf = c->array_buf;
    a->divisor = 0;
}
MGL_THUNK(glVertexPointer) { array_pointer(GL_VERTEX_ARRAY, ARGI(0), ARG(1), ARGI(2), ARG(3)); }
MGL_THUNK(glColorPointer) { array_pointer(GL_COLOR_ARRAY, ARGI(0), ARG(1), ARGI(2), ARG(3)); }
MGL_THUNK(glTexCoordPointer) { array_pointer(GL_TEXTURE_COORD_ARRAY, ARGI(0), ARG(1), ARGI(2), ARG(3)); }
MGL_THUNK(glNormalPointer) {}
MGL_THUNK(glColor4f) {
    float *v = mgl_cur()->ff_cur[MGL_FF_COLOR];
    for (int k = 0; k < 4; k++) v[k] = ARGF(k);
}
MGL_THUNK(glColor4fv) { memcpy(mgl_cur()->ff_cur[MGL_FF_COLOR], ARGP(0), 16); }
MGL_THUNK(glShadeModel) {}
MGL_THUNK(glFogf) {}
MGL_THUNK(glFogi) {}
MGL_THUNK(glFogfv) {}

// --- generated programs ----------------------------------------------------------------------
// Logs each generated variant once (the per-thread caches below may meet it again).
static bool first_use(struct mgl_shader *sh) {
    static uint32_t seen[64];
    for (int i = 0; i < 64; i++) {
        if (seen[i] == sh->serial) return false;
        if (!seen[i]) {
            seen[i] = sh->serial;
            return true;
        }
    }
    return false;
}

// Texture coordinates passed on: units with texturing enabled or a coordinate array.
static unsigned texcoord_units(struct mgl_ctx *c) {
    unsigned m = c->ff_tex2d | c->ff_texcube;
    for (int u = 0; u < MGL_FF_UNITS; u++)
        if (c->ff_attr[MGL_FF_TEXCOORD + u].enabled) m |= 1u << u;
    return m & ((1u << MGL_FF_UNITS) - 1);
}

// Vertex stage: position by projection * modelview (program.local[0..3], rows),
// texture coordinates by the texture matrices (program.local[4 + 4 * unit ..]).
struct mgl_prog *mgl_ff_vertex(struct mgl_ctx *c) {
    struct mgl_prog *p = &c->ff_vp;
    if (!c->ff_attr[MGL_FF_POSITION].enabled) {
        warn_ff("draw without vertex array");
        return NULL;
    }
    unsigned units = texcoord_units(c);
    static __thread unsigned last_units = ~0u;
    static __thread struct mgl_shader *last;
    if (!last || units != last_units) {
        char text[4096];
        int n = snprintf(text, sizeof text,
                         "!!ARBvp1.0\nPARAM mvp[4] = { program.local[0..3] };\nTEMP p;\n"
                         "DP4 p.x, mvp[0], vertex.attrib[%d];\nDP4 p.y, mvp[1], vertex.attrib[%d];\n"
                         "DP4 p.z, mvp[2], vertex.attrib[%d];\nDP4 p.w, mvp[3], vertex.attrib[%d];\n"
                         "MOV result.position, p;\nMOV result.color, vertex.attrib[%d];\n",
                         MGL_FF_POSITION, MGL_FF_POSITION, MGL_FF_POSITION, MGL_FF_POSITION, MGL_FF_COLOR);
        for (int u = 0; u < MGL_FF_UNITS; u++) {
            if (!(units >> u & 1)) continue;
            int t = MGL_FF_TEXCOORD + u, l = 4 + 4 * u;
            n += snprintf(text + n, sizeof text - n,
                          "DP4 p.x, program.local[%d], vertex.attrib[%d];\nDP4 p.y, program.local[%d], vertex.attrib[%d];\n"
                          "DP4 p.z, program.local[%d], vertex.attrib[%d];\nDP4 p.w, program.local[%d], vertex.attrib[%d];\n"
                          "MOV result.texcoord[%d], p;\n",
                          l, t, l + 1, t, l + 2, t, l + 3, t, u);
        }
        n += snprintf(text + n, sizeof text - n, "END\n");
        last = mgl_shader_for(text, (uint32_t)n);
        last_units = units;
        struct mgl_attrib *pa = &c->ff_attr[MGL_FF_POSITION], *ca = &c->ff_attr[MGL_FF_COLOR];
        if (first_use(last))
            LOGI("mgl: fixed-function vertex stage (shader %u): position %d x %#x%s, color %s, texcoord units %#x", last->serial,
                 pa->size, pa->type, pa->buf ? " (buffer)" : "", ca->enabled ? "array" : "current", units);
    }
    p->sh = last;
    // matrices as rows
    float mvp[16];
    memcpy(mvp, c->proj.m[c->proj.top], 64);
    mul(mvp, c->mv.m[c->mv.top]);
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) p->local[r][k] = mvp[k * 4 + r];
    for (int u = 0; u < MGL_FF_UNITS; u++) {
        if (!(units >> u & 1)) continue;
        const float *t = c->texm[u].m[c->texm[u].top];
        for (int r = 0; r < 4; r++)
            for (int k = 0; k < 4; k++) p->local[4 + 4 * u + r][k] = t[k * 4 + r];
    }
    return p;
}

// Fragment stage: the primary color through the enabled texture units.
struct mgl_prog *mgl_ff_fragment(struct mgl_ctx *c) {
    struct mgl_prog *p = &c->ff_fp;
    if (c->fog) warn_ff("fog not supported");
    uint32_t key = c->ff_tex2d | c->ff_texcube << 8;
    for (int u = 0; u < MGL_FF_UNITS; u++)
        if ((c->ff_tex2d | c->ff_texcube) >> u & 1)
            key ^= (uint32_t)(c->tex_env[u] == GL_REPLACE ? 1 : c->tex_env[u] == GL_DECAL ? 2 : c->tex_env[u] == GL_ADD ? 3 : 0)
                   << (16 + 2 * u);
    static __thread uint32_t last_key = ~0u;
    static __thread struct mgl_shader *last;
    if (!last || key != last_key) {
        char text[4096];
        int n = snprintf(text, sizeof text, "!!ARBfp1.0\nTEMP ffr, fft;\nMOV ffr, fragment.color;\n");
        for (int u = 0; u < MGL_FF_UNITS; u++) {
            bool cube = c->ff_texcube >> u & 1;
            if (!cube && !(c->ff_tex2d >> u & 1)) continue;
            n += snprintf(text + n, sizeof text - n, "TEX fft, fragment.texcoord[%d], texture[%d], %s;\n", u, u,
                          cube ? "CUBE" : "2D");
            switch (c->tex_env[u]) {
            case GL_REPLACE: n += snprintf(text + n, sizeof text - n, "MOV ffr, fft;\n"); break;
            case GL_DECAL: n += snprintf(text + n, sizeof text - n, "LRP ffr.xyz, fft.w, fft, ffr;\n"); break;
            case GL_ADD: n += snprintf(text + n, sizeof text - n, "ADD ffr.xyz, ffr, fft;\nMUL ffr.w, ffr.w, fft.w;\n"); break;
            default: n += snprintf(text + n, sizeof text - n, "MUL ffr, ffr, fft;\n");
            }
        }
        n += snprintf(text + n, sizeof text - n, "MOV result.color, ffr;\nEND\n");
        last = mgl_shader_for(text, (uint32_t)n);
        last_key = key;
        if (first_use(last))
            LOGI("mgl: fixed-function fragment stage (shader %u): 2D units %#x, cube units %#x, env modes %#x (vertex program %s)",
                 last->serial, c->ff_tex2d, c->ff_texcube, key >> 16, c->vp_on ? "on" : "off");
    }
    p->sh = last;
    return p;
}
